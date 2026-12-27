// VARIANT writer microbenchmark (review of #628): codec::variant::EncodeToBcp per value over VARIANT vectors of one
// type each -- the write path of every sql_variant value a bulk load sends. Each type's values are built by a DuckDB
// query, then encoded VALUES times, best of RUNS; ns/value is reported. A codec refactor is checked by building this
// against two versions of variant_write.cpp (VARIANT_WRITE_SRC, `make bench-variant-write`) and running the two
// binaries interleaved, the order alternating (test/cpp/bench_variant_write_ab.sh).
//
//   build/test/bench_variant_write [values] [runs]

#include "codec/variant/variant_write.hpp"
#include "copy/target_resolver.hpp"
#include "duckdb.hpp"
#include "duckdb/common/types/variant.hpp"
#include "duckdb/function/scalar/variant_utils.hpp"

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
	const char *expr;  // over i, a BIGINT from range(values)
};

const Case CASES[] = {
	{"int", "(i % 100000)::INTEGER"},
	{"bigint", "i * 7919"},
	{"double", "i / 3.0"},
	{"decimal", "(i / 100.0)::DECIMAL(18, 2)"},
	{"date", "DATE '2000-01-01' + (i % 10000)::INTEGER"},
	{"timestamp", "TIMESTAMP '2000-01-01' + to_microseconds(i * 1000)"},
	{"uuid", "uuid()"},
	{"varchar", "'value ' || i"},
	{"blob", "('blob ' || i)::BLOB"},
	{"mixed",
	 "CASE i % 5 WHEN 0 THEN (i)::VARIANT WHEN 1 THEN (i / 3.0)::VARIANT WHEN 2 THEN ('s' || i)::VARIANT "
	 "WHEN 3 THEN (DATE '2000-01-01' + (i % 1000)::INTEGER)::VARIANT ELSE (i::INTEGER)::VARIANT END"},
};

}  // namespace

int main(int argc, char **argv) {
	const idx_t values = argc > 1 ? static_cast<idx_t>(std::atoll(argv[1])) : 2000000;
	const int runs = argc > 2 ? std::atoi(argv[2]) : 5;
	DuckDB db(nullptr);
	Connection con(db);
	con.Query("SET threads = 1");
	const auto col = mssql::BCPColumnMetadata::FromServerColumn("v", "sql_variant", 8016, 0, 0, true, "");
	std::printf("type|ns_per_value\n");
	for (const auto &c : CASES) {
		auto result = con.Query(std::string("SELECT (") + c.expr + ")::VARIANT AS v FROM range(" +
								std::to_string(values) + ") t(i)");
		if (result->HasError()) {
			std::fprintf(stderr, "%s: %s\n", c.name, result->GetError().c_str());
			return 1;
		}
		std::vector<unique_ptr<DataChunk>> chunks;
		while (auto chunk = result->Fetch()) {
			chunks.push_back(std::move(chunk));
		}
		duckdb::mssql::HookedBuffer out;
		out.reserve(64);
		double best = 1e30;
		uint64_t sink = 0;
		for (int r = 0; r < runs; r++) {
			const auto start = std::chrono::steady_clock::now();
			for (auto &chunk : chunks) {
				RecursiveUnifiedVectorFormat format;
				Vector::RecursiveToUnifiedFormat(chunk->data[0], format);
				const UnifiedVariantVectorData data(format);
				for (idx_t row = 0; row < chunk->size(); row++) {
					out.clear();
					mssql::codec::variant::EncodeToBcp(data, row, col, out);
					sink += out.size();
				}
			}
			const double ns =
				std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / values;
			best = std::min(best, ns);
		}
		std::printf("%s|%.2f\n", c.name, best);
		if (sink == 0) {
			std::fprintf(stderr, "%s: encoded nothing\n", c.name);
		}
	}
	return 0;
}
