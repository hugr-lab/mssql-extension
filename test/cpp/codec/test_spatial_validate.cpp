// Spec 093 T6 (DQ-51): spatial_validate's validator -- the spatial extension's ST_IsValid, found in DuckDB's
// catalog -- ANDed into each value's V bit on every way the write kernel's bytes are built: the bulk wire's column
// plan and scatter, the row path, and the statement path's literal. The spatial extension is not built for the
// development pin, so a stand-in st_isvalid(GEOMETRY) -> BOOLEAN is registered: false for a value whose first X is
// 99. And the refusal while no st_isvalid is loaded. No SQL Server.

#include <iostream>
#include <string>
#include <vector>

#include "codec/clr/spatial_codec.hpp"
#include "codec/clr/spatial_validate.hpp"
#include "copy/target_resolver.hpp"
#include "dml/insert/mssql_value_serializer.hpp"
#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/types/geometry.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

using namespace duckdb;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

//! The stand-in: a value is valid unless its first X is 99 (the WKB's first double, after the 5-byte header and,
//! for a polygon, the ring and point counts).
void StandIn(DataChunk &args, ExpressionState &, Vector &result) {
	UnaryExecutor::Execute<string_t, bool>(args.data[0], result, args.size(), [](string_t wkb) {
		const auto *data = reinterpret_cast<const uint8_t *>(wkb.GetData());
		uint32_t type;
		std::memcpy(&type, data + 1, 4);
		const size_t at = type % 1000 == 3 ? 13 : (type % 1000 == 1 ? 5 : 9);
		double x;
		std::memcpy(&x, data + at, 8);
		return x != 99;
	});
}

Value GeometryOf(const std::string &wkt) {
	return Value(wkt).DefaultCastAs(LogicalType::GEOMETRY());
}

//! The V bit (0x04 of the properties byte) of MS-SSCLRT bytes behind a PLP frame at `at`.
bool VOf(const duckdb::mssql::HookedBuffer &framed, size_t at = 12) {
	return (framed[at + 5] & 0x04) != 0;
}

}  // namespace

int main() {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;

	std::cout << "spatial_validate without st_isvalid" << std::endl;
	{
		std::string error;
		try {
			context.RunFunctionInTransaction([&]() { mssql::codec::spatial::SpatialValidator::Bind(context); });
		} catch (std::exception &e) {
			error = e.what();
		}
		Check(error.find("LOAD spatial") != std::string::npos &&
				  error.find("mssql_spatial_validate") != std::string::npos,
			  "refused by name: " + error.substr(0, 90));
	}

	context.RunFunctionInTransaction([&]() {
		ScalarFunction fn("st_isvalid", {LogicalType::GEOMETRY()}, LogicalType::BOOLEAN, StandIn);
		CreateScalarFunctionInfo info(fn);
		Catalog::GetSystemCatalog(context).CreateFunction(context, info);
	});

	std::cout << "the verdict into V" << std::endl;
	context.RunFunctionInTransaction([&]() {
		auto validator = mssql::codec::spatial::SpatialValidator::Bind(context);
		Check(validator->IsValid(GeometryOf("POLYGON((0 0, 4 0, 4 4, 0 4, 0 0))")), "IsValid: a square");
		Check(!validator->IsValid(GeometryOf("POLYGON((99 0, 4 0, 4 4, 99 0))")),
			  "IsValid: the stand-in's invalid one");

		// The column plan and scatter: the bulk wire.
		Vector column(LogicalType::GEOMETRY(), 3);
		column.SetValue(0, GeometryOf("POLYGON((0 0, 4 0, 4 4, 0 4, 0 0))"));
		column.SetValue(1, GeometryOf("POLYGON((99 0, 4 0, 4 4, 99 0))"));
		column.SetValue(2, GeometryOf("POINT(99 1)"));
		UnifiedVectorFormat fmt;
		column.ToUnifiedFormat(3, fmt);
		mssql::codec::spatial::SpatialColumnPlan plan;
		duckdb::vector<uint32_t> wire;
		mssql::codec::spatial::PlanColumn(fmt, 3, column.GetType(), 0, false, false, "g", plan, wire);
		mssql::codec::spatial::ValidateColumn(*validator, column, 3, plan);
		std::vector<size_t> cursor(3);
		size_t total = 0;
		for (idx_t r = 0; r < 3; r++) {
			cursor[r] = total;
			total += wire[r];
		}
		const auto starts = cursor;
		std::vector<uint8_t> out(total);
		mssql::codec::spatial::ScatterBlock(out.data(), cursor.data(), 0, 3, fmt, plan, wire, "g");
		duckdb::mssql::HookedBuffer row0(out.begin() + starts[0], out.begin() + starts[1]);
		duckdb::mssql::HookedBuffer row1(out.begin() + starts[1], out.begin() + starts[2]);
		duckdb::mssql::HookedBuffer row2(out.begin() + starts[2], out.end());
		Check(VOf(row0) && !VOf(row1) && !VOf(row2), "the bulk wire: V 1, 0 (GEOS), 0 (GEOS, a point)");

		// The row path.
		auto col = mssql::BCPColumnMetadata::FromServerColumn("g", "geometry", -1, 0, 0, true, "");
		col.validator = validator;
		duckdb::mssql::HookedBuffer one;
		mssql::codec::spatial::EncodeToBcp(column, fmt, 1, col, one);
		Check(!VOf(one), "the row path: GEOS's 0");
		col.validator = nullptr;
		duckdb::mssql::HookedBuffer unchecked;
		mssql::codec::spatial::EncodeToBcp(column, fmt, 1, col, unchecked);
		Check(VOf(unchecked), "the row path, spatial_validate off: the simple checks' 1");

		// The statement path's literal: CAST(0x<srid 4><version 1><properties 1>... AS geometry).
		const auto literal = MSSQLValueSerializer::SpatialLiteral(GeometryOf("POLYGON((99 0, 4 0, 4 4, 99 0))"),
																  "geometry", 0, false, "g", validator);
		const auto properties = std::stoul(literal.substr(7 + 10, 2), nullptr, 16);
		Check((properties & 0x04) == 0, "the literal: GEOS's 0 (" + literal.substr(0, 24) + "...)");
	});

	std::cout << (failures ? "FAILED: " + std::to_string(failures) : std::string("PASSED")) << std::endl;
	return failures ? 1 : 0;
}
