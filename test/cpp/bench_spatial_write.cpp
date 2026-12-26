// Spatial write microbenchmark (spec 093 T6): BCPRowEncoder::EncodeChunk over GEOMETRY chunks into a geometry
// column (the write kernel, then varbinary(max) PLP) against the same values' WKB into a varbinary(max) column (PLP
// alone) -- the bulk wire's client cost, no server. Each case's values are built by a DuckDB query; every chunk is
// encoded RUNS times, best of RUNS reported in ns/value.
//
//   build/test/bench_spatial_write [values] [runs]

#include "codec/clr/spatial_codec.hpp"
#include "copy/target_resolver.hpp"
#include "duckdb.hpp"
#include "tds/encoding/bcp_row_encoder.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace duckdb;

namespace {

struct Case {
	const char *name;
	const char *expr;  // over i, a BIGINT from range(values): a GEOMETRY
};

const Case CASES[] = {
	{"point", "('POINT(' || (i % 1000) || '.25 ' || (i // 1000) || '.5)')::GEOMETRY"},
	{"line 10",
	 "('LINESTRING(' || (SELECT string_agg((i % 97 + k) || ' ' || (k * 2), ', ') FROM range(10) r(k)) || "
	 "')')::GEOMETRY"},
	{"polygon 5",
	 "('POLYGON((' || (i % 1000) || ' 0, ' || (i % 1000 + 1) || ' 0, ' || (i % 1000 + 1) || ' 1, ' || "
	 "(i % 1000) || ' 1, ' || (i % 1000) || ' 0))')::GEOMETRY"},
	{"polygon 100",
	 "ST_GeomFromWKB(ST_AsWKB(('POLYGON((' || (SELECT string_agg((cos(k / 100 * 6.283185307179586) * 10 + i % 7) || ' "
	 "' || "
	 "(sin(k / 100 * 6.283185307179586) * 10), ', ') FROM range(100) r(k)) || ', ' || (10 + i % 7) || ' "
	 "0))')::GEOMETRY))"},
};

double EncodeAll(const std::vector<unique_ptr<DataChunk>> &chunks, const vector<mssql::BCPColumnMetadata> &columns,
				 int runs, idx_t values) {
	double best = 1e30;
	duckdb::mssql::HookedBuffer buffer;
	for (int run = 0; run < runs; run++) {
		const auto t0 = std::chrono::steady_clock::now();
		for (const auto &chunk : chunks) {
			buffer.clear();
			tds::encoding::BCPRowEncoder::EncodeChunk(buffer, *chunk, columns, nullptr);
		}
		const auto t1 = std::chrono::steady_clock::now();
		best = std::min(best, std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(values));
	}
	return best;
}

//! The two passes alone, plan then scatter, into a buffer laid out as the wire's (PLP frames included).
void PassesAll(const std::vector<unique_ptr<DataChunk>> &chunks, int runs, idx_t values, double &plan_ns,
			   double &scatter_ns) {
	plan_ns = scatter_ns = 1e30;
	mssql::codec::spatial::SpatialColumnPlan plan;
	duckdb::vector<uint32_t> wire;
	std::vector<uint8_t> out;
	std::vector<size_t> cursor;
	for (int run = 0; run < runs; run++) {
		double p = 0, q = 0;
		for (const auto &chunk : chunks) {
			UnifiedVectorFormat fmt;
			chunk->data[0].ToUnifiedFormat(chunk->size(), fmt);
			const auto t0 = std::chrono::steady_clock::now();
			mssql::codec::spatial::PlanColumn(fmt, chunk->size(), chunk->data[0].GetType(), 0, false, false, "v", plan,
											  wire);
			const auto t1 = std::chrono::steady_clock::now();
			cursor.resize(chunk->size());
			size_t total = 0;
			for (idx_t r = 0; r < chunk->size(); r++) {
				cursor[r] = total;
				total += wire[r];
			}
			out.resize(total);
			const auto t2 = std::chrono::steady_clock::now();
			mssql::codec::spatial::ScatterBlock(out.data(), cursor.data(), 0, chunk->size(), fmt, plan, wire, "v");
			const auto t3 = std::chrono::steady_clock::now();
			p += std::chrono::duration<double, std::nano>(t1 - t0).count();
			q += std::chrono::duration<double, std::nano>(t3 - t2).count();
		}
		plan_ns = std::min(plan_ns, p / static_cast<double>(values));
		scatter_ns = std::min(scatter_ns, q / static_cast<double>(values));
	}
}

}  // namespace

int main(int argc, char **argv) {
	const idx_t values = argc > 1 ? static_cast<idx_t>(std::atoll(argv[1])) : 1000000;
	const int runs = argc > 2 ? std::atoi(argv[2]) : 5;
	DuckDB db(nullptr);
	Connection con(db);
	con.Query("SET threads = 1");
	vector<mssql::BCPColumnMetadata> geometry{
		mssql::BCPColumnMetadata::FromServerColumn("v", "geometry", -1, 0, 0, true, "")};
	vector<mssql::BCPColumnMetadata> varbinary{
		mssql::BCPColumnMetadata::FromServerColumn("v", "varbinary", -1, 0, 0, true, "")};
	std::printf("case|wkb_bytes|geometry_ns|plan_ns|scatter_ns|varbinary_ns\n");
	for (const auto &c : CASES) {
		auto made = con.Query(std::string("CREATE OR REPLACE TABLE g AS SELECT (") + c.expr + ") AS v FROM range(" +
							  std::to_string(values) + ") t(i)");
		if (made->HasError()) {
			std::fprintf(stderr, "%s: %s\n", c.name, made->GetError().c_str());
			return 1;
		}
		std::vector<unique_ptr<DataChunk>> as_geometry, as_blob;
		for (auto *target : {&as_geometry, &as_blob}) {
			auto result = con.Query(target == &as_geometry ? "SELECT v FROM g" : "SELECT ST_AsWKB(v) FROM g");
			while (auto chunk = result->Fetch()) {
				target->push_back(std::move(chunk));
			}
		}
		auto bytes = con.Query("SELECT avg(octet_length(ST_AsWKB(v)))::BIGINT FROM g")->Fetch();
		const double g_ns = EncodeAll(as_geometry, geometry, runs, values);
		double p_ns, s_ns;
		PassesAll(as_geometry, runs, values, p_ns, s_ns);
		const double b_ns = EncodeAll(as_blob, varbinary, runs, values);
		std::printf("%s|%s|%.1f|%.1f|%.1f|%.1f\n", c.name, bytes->GetValue(0, 0).ToString().c_str(), g_ns, p_ns, s_ns,
					b_ns);
	}
	return 0;
}
