// Spec 103 PR 1: a value is written at its vector's width. The catalog types the vector, the server the
// bytes; where the two can disagree (INSERT ... RETURNING, a composite rowid, a malformed stream) the
// disagreement is refused by name before anything is written. No SQL Server.

#include <cstdint>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "catalog/mssql_column_info.hpp"
#include "catalog/mssql_primary_key.hpp"
#include "codec/boolean_codec.hpp"
#include "codec/datetime_codec.hpp"
#include "codec/float_codec.hpp"
#include "codec/integer_codec.hpp"
#include "codec/money_codec.hpp"
#include "codec/staging/column_ops.hpp"
#include "codec/staging/column_staging.hpp"
#include "codec/uuid_codec.hpp"
#include "copy/target_resolver.hpp"
#include "dml/insert/mssql_returning_parser.hpp"
#include "duckdb.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "tds/encoding/type_converter.hpp"
#include "tds/tds_types.hpp"

using namespace duckdb;
using mssql::codec::staging::RequireWritableTarget;
using tds::ColumnMetadata;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

//! "OK", or the error's text.
std::string Answer(const std::function<void()> &run) {
	try {
		run();
		return "OK";
	} catch (const std::exception &e) {
		return ErrorData(e).Message();
	}
}

bool Has(const std::string &text, const std::string &part) {
	return text.find(part) != std::string::npos;
}

ColumnMetadata Column(uint8_t type_id, uint16_t max_length = 0, uint8_t precision = 0, uint8_t scale = 0) {
	ColumnMetadata col{};
	col.name = "wide";
	col.type_id = type_id;
	col.max_length = max_length;
	col.precision = precision;
	col.scale = scale;
	return col;
}

void TestTargets() {
	std::cout << "[1] what the per-value path may write into" << std::endl;
	auto answer = [](const ColumnMetadata &col, const LogicalType &type) {
		return Answer([&]() { RequireWritableTarget(col, type, "here"); });
	};
	Check(answer(Column(tds::TDS_TYPE_INTN, 4), LogicalType::INTEGER) == "OK", "int into INTEGER");
	Check(answer(Column(tds::TDS_TYPE_DATETIME2, 0, 0, 3), LogicalType::TIMESTAMP_NS) == "OK",
		  "datetime2 into any TIMESTAMP");
	Check(answer(Column(tds::TDS_TYPE_BIGVARBINARY, 8), LogicalType::BLOB) == "OK", "varbinary into BLOB");
	Check(answer(Column(tds::TDS_TYPE_INTN, 8), LogicalType::VARCHAR) == "OK", "bigint into VARCHAR: as text (#89)");
	Check(answer(Column(tds::TDS_TYPE_VECTOR, 20), LogicalType::ARRAY(LogicalType::FLOAT, 3)) == "OK",
		  "a vector into FLOAT[3]");

	const std::string wider = answer(Column(tds::TDS_TYPE_INTN, 8), LogicalType::INTEGER);
	Check(Has(wider, "here: column 'wide' is declared INTEGER in the catalog, and SQL Server sent bigint") &&
			  Has(wider, "mssql_invalidate_cache()"),
		  "bigint into INTEGER: refused, with what to do");
	Check(Has(answer(Column(tds::TDS_TYPE_DECIMAL, 17, 38, 0), LogicalType::BOOLEAN), "sent decimal(38, 0)"),
		  "decimal(38,0) into BOOLEAN");
	Check(Has(answer(Column(tds::TDS_TYPE_DECIMAL, 9, 12, 4), LogicalType::DECIMAL(12, 2)), "sent decimal(12, 4)"),
		  "a decimal of another scale");
	Check(Has(answer(Column(tds::TDS_TYPE_UNIQUEIDENTIFIER, 16), LogicalType::BLOB), "sent uniqueidentifier"),
		  "uniqueidentifier into BLOB");
	Check(Has(answer(Column(0x01), LogicalType::INTEGER), "column 'wide'"), "a wire type nobody knows");
}

//! One DecodeFromTds: a value of the declared width is taken, any other refused before the vector is touched.
void CheckDecoder(const std::string &name, const LogicalType &type, uint8_t type_id, uint16_t width,
				  void (*decode)(const std::vector<uint8_t> &, const ColumnMetadata &, Vector &, idx_t)) {
	const auto col = Column(type_id, width);
	const idx_t slot = GetTypeIdSize(type.InternalType());
	std::string wrong;
	for (idx_t size = 0; size <= 17; size++) {
		Vector vec(type, 32);
		auto bytes = FlatVector::GetDataMutable(vec);
		for (idx_t i = 0; i < 32 * slot; i++) {
			bytes[i] = data_t(0xAA);
		}
		const std::string answer = Answer([&]() { decode(std::vector<uint8_t>(size, 0), col, vec, 1); });
		bool untouched = true;
		for (idx_t i = 0; i < 32 * slot; i++) {
			// Row 1 is the one the call writes; its neighbours stay in every case.
			const bool own = i >= slot && i < 2 * slot;
			untouched = untouched && (bytes[i] == data_t(0xAA) || (own && size == width));
		}
		if ((size == width) != (answer == "OK") || !untouched) {
			wrong += " " + std::to_string(size);
		}
	}
	Check(wrong.empty(), name + " of " + std::to_string(width) + " bytes: no other length" + wrong);
}

void TestDecoders() {
	std::cout << "[2] a value is as wide as its column (D3)" << std::endl;
	namespace codec = mssql::codec;
	CheckDecoder("INTN", LogicalType::UTINYINT, tds::TDS_TYPE_INTN, 1, codec::integer::DecodeFromTds);
	CheckDecoder("INTN", LogicalType::SMALLINT, tds::TDS_TYPE_INTN, 2, codec::integer::DecodeFromTds);
	CheckDecoder("INTN", LogicalType::INTEGER, tds::TDS_TYPE_INTN, 4, codec::integer::DecodeFromTds);
	CheckDecoder("INTN", LogicalType::BIGINT, tds::TDS_TYPE_INTN, 8, codec::integer::DecodeFromTds);
	CheckDecoder("BITN", LogicalType::BOOLEAN, tds::TDS_TYPE_BITN, 1, codec::boolean::DecodeFromTds);
	CheckDecoder("FLOATN", LogicalType::FLOAT, tds::TDS_TYPE_FLOATN, 4, codec::float_family::DecodeFromTds);
	CheckDecoder("FLOATN", LogicalType::DOUBLE, tds::TDS_TYPE_FLOATN, 8, codec::float_family::DecodeFromTds);
	CheckDecoder("MONEYN", LogicalType::DECIMAL(10, 4), tds::TDS_TYPE_MONEYN, 4, codec::money::DecodeFromTds);
	CheckDecoder("MONEYN", LogicalType::DECIMAL(19, 4), tds::TDS_TYPE_MONEYN, 8, codec::money::DecodeFromTds);
	CheckDecoder("DATETIMEN", LogicalType::TIMESTAMP, tds::TDS_TYPE_DATETIMEN, 4, codec::datetime::DecodeFromTds);
	CheckDecoder("DATETIMEN", LogicalType::TIMESTAMP, tds::TDS_TYPE_DATETIMEN, 8, codec::datetime::DecodeFromTds);
	CheckDecoder("UNIQUEIDENTIFIER", LogicalType::UUID, tds::TDS_TYPE_UNIQUEIDENTIFIER, 16, codec::uuid::DecodeFromTds);
	// Into VARCHAR a value is rendered as text (issue #89), by its length again.
	for (idx_t size : {idx_t(4), idx_t(8)}) {
		Vector text(LogicalType::VARCHAR, 1);
		const std::string answer = Answer([&]() {
			tds::encoding::TypeConverter::ConvertValue(std::vector<uint8_t>(size, 0), false,
													   Column(tds::TDS_TYPE_INTN, 4), text, 0, nullptr, nullptr);
		});
		Check(size == 4 ? answer == "OK" : Has(answer, "column 'wide' is declared 4 bytes wide"),
			  "INTN(4) as text, a value of " + std::to_string(size) + " bytes");
	}
}

void TestKernels() {
	std::cout << "[3] the staged kernels refuse a stride they would read past (D2)" << std::endl;
	for (uint32_t stride : {1u, 2u, 3u, 4u, 5u, 8u}) {
		mssql::codec::staging::ColumnStaging st;
		st.Configure(mssql::codec::staging::StagingKind::Fixed, stride, 0);
		st.BeginChunk(nullptr);
		Vector money(stride == 8 ? LogicalType::DECIMAL(19, 4) : LogicalType::DECIMAL(10, 4));
		Vector stamp(LogicalType::TIMESTAMP);
		const bool fits = stride == 4 || stride == 8;
		const std::string a = Answer(
			[&]() { mssql::codec::money::DecodeChunkFromStaging(st, 0, Column(tds::TDS_TYPE_MONEYN, stride), money); });
		const std::string b = Answer([&]() {
			mssql::codec::datetime::DecodeChunkFromStaging(st, 0, Column(tds::TDS_TYPE_DATETIMEN, stride), stamp);
		});
		Check(fits ? a == "OK" && b == "OK" : Has(a, "'wide'") && Has(b, "'wide'"),
			  "a stride of " + std::to_string(stride));
	}
}

void TestReturning() {
	std::cout << "[4] INSERT ... RETURNING compares the types before the rows" << std::endl;
	DuckDB db(nullptr);
	Connection con(db);
	MSSQLInsertTarget target;
	target.schema_name = "dbo";
	target.table_name = "t";
	MSSQLInsertColumn insert_col;
	insert_col.name = "wide";
	insert_col.duckdb_type = LogicalType::INTEGER;
	target.columns.push_back(insert_col);
	auto run = [&](uint16_t width, int64_t &first, int64_t &second) {
		return Answer([&]() {
			MSSQLReturningParser parser(target, {0}, false, tds::GeometryAs::Geometry);
			mssql::DmlBatchOptions options;
			parser.Attach(options);
			const std::vector<ColumnMetadata> columns = {Column(tds::TDS_TYPE_INTN, width)};
			options.on_metadata(columns);
			for (uint8_t value : {uint8_t(101), uint8_t(102)}) {
				tds::RowData row;
				row.Prepare(1);
				row.values[0].assign(width, 0);
				row.values[0][0] = value;
				options.on_row(row, columns);
			}
			MSSQLReturningWarned warned;
			auto chunk = parser.TakeResult(*con.context, warned);
			first = chunk->GetValue(0, 0).GetValue<int64_t>();
			second = chunk->GetValue(0, 1).GetValue<int64_t>();
		});
	};
	int64_t first = 0, second = 0;
	Check(run(4, first, second) == "OK" && first == 101 && second == 102, "the catalog's type: read as before");
	const std::string answer = run(8, first, second);
	Check(Has(answer,
			  "INSERT ... RETURNING on 'dbo.t': column 'wide' is declared INTEGER in the catalog, and SQL "
			  "Server sent bigint"),
		  "a wider one: refused, naming the table and the column");
}

void TestDecimalShapes() {
	std::cout << "[5] a decimal's shape from the server's catalog (D9)" << std::endl;
	const struct {
		int64_t precision, scale;
		bool ok;
	} SHAPES[] = {{1, 0, true},	   {18, 2, true},	{38, 38, true}, {0, 0, false},	{39, 0, false},
				  {10, 11, false}, {300, 0, false}, {-1, 0, false}, {10, -1, false}};
	for (auto &shape : SHAPES) {
		const std::string text = std::to_string(shape.precision) + ", " + std::to_string(shape.scale);
		const std::string answer = Answer(
			[&]() { MSSQLColumnInfo::RequireDecimalShape("DECIMAL", shape.precision, shape.scale, "wide", "t"); });
		Check(shape.ok ? answer == "OK" : Has(answer, "column 'wide' of 't' is described as decimal(" + text + ")"),
			  "decimal(" + text + ")");
	}
	Check(Answer([]() { MSSQLColumnInfo::RequireDecimalShape("datetime2", 0, 7, "wide"); }) == "OK",
		  "another type is not asked");
	auto invalid = [](const std::function<void()> &run) {
		try {
			run();
		} catch (const InvalidInputException &) {
			return true;
		} catch (const std::exception &) {
		}
		return false;
	};
	Check(invalid([]() {
			  MSSQLColumnInfo::MapSQLServerTypeToDuckDB("numeric", 17, 39, 0, MSSQLDatetime2Read::Nanoseconds);
		  }),
		  "the type map: no InternalException, which would invalidate the instance");
	Check(invalid([]() { mssql::BCPColumnMetadata::FromServerColumn("wide", "decimal", 17, 10, 11, true, ""); }),
		  "a COPY target's column");
	mssql::RowIdKeyInfo info;
	Check(invalid([&]() {
			  mssql::RowIdKeyInfo::AppendCandidateRow(info, {"1", "pk", "1", "1", "0", "0", "0", "wide", "1", "1",
															 "decimal", "17", "300", "0", "", "0", "0"});
		  }),
		  "a key column: checked before 300 becomes 44");
}

}  // namespace

int main() {
	TestTargets();
	TestDecoders();
	TestKernels();
	TestReturning();
	TestDecimalShapes();
	std::cout << (failures ? "FAILED: " + std::to_string(failures) : std::string("all passed")) << std::endl;
	return failures ? 1 : 0;
}
