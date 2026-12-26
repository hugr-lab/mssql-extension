// test/cpp/test_spilling_rows.cpp
//
// Spec 102 PR 3: mssql::SpillingRows -- the rows in the order they were appended, long strings spilled under a limit
// their chunk does not fit, and a table of many columns fed a row at a time packed into full chunks.

#include "duckdb.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "mssql_spilling_rows.hpp"

#include <cstdio>

using namespace duckdb;

#define CHECK(c)                                                \
	do {                                                        \
		if (!(c)) {                                             \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
			return 1;                                           \
		}                                                       \
	} while (0)

int main() {
	DuckDB duck(nullptr);
	Connection con(duck);
	auto &context = *con.context;
	{
		// 130 string columns, 3000 chunks of one row: two chunks, not 3000.
		const vector<LogicalType> types(130, LogicalType::VARCHAR);
		mssql::SpillingRows rows(context, types);
		DataChunk chunk;
		chunk.Initialize(Allocator::DefaultAllocator(), types);
		for (idx_t i = 0; i < 3000; i++) {
			chunk.Reset();
			for (auto &column : chunk.data) {
				FlatVector::GetDataMutable<string_t>(column)[0] = string_t("abc");
			}
			chunk.SetChildCardinality(1);
			rows.Append(chunk);
		}
		CHECK(rows.Count() == 3000);
		const auto held = rows.Finish();
		CHECK(held->Count() == 3000 && held->ChunkCount() == 2);
	}
	{
		// Chunks of ten rows of 1 MB under 32 MB; every third string NULL.
		CHECK(!con.Query("SET memory_limit = '32MB'")->HasError());
		const vector<LogicalType> types{LogicalType::BIGINT, LogicalType::VARCHAR};
		mssql::SpillingRows rows(context, types);
		const string wide(1 << 20, 'x');
		int64_t next = 0;
		for (idx_t c = 0; c < 10; c++) {
			DataChunk chunk;
			chunk.Initialize(Allocator::DefaultAllocator(), types);
			for (idx_t r = 0; r < 10; r++, next++) {
				FlatVector::GetDataMutable<int64_t>(chunk.data[0])[r] = next;
				if (next % 3 == 0) {
					FlatVector::SetNull(chunk.data[1], r, true);
				} else {
					FlatVector::GetDataMutable<string_t>(chunk.data[1])[r] =
						StringVector::AddString(chunk.data[1], to_string(next) + wide);
				}
			}
			chunk.SetChildCardinality(10);
			rows.Append(chunk);
		}
		const auto held = rows.Finish();
		int64_t read = 0;
		bool same = true;
		for (auto &chunk : held->Chunks()) {
			for (idx_t r = 0; r < chunk.size(); r++, read++) {
				same &= FlatVector::GetData<int64_t>(chunk.data[0])[r] == read;
				const bool null = FlatVector::IsNull(chunk.data[1], r);
				same &= null == (read % 3 == 0);
				if (!null) {
					same &= FlatVector::GetData<string_t>(chunk.data[1])[r].GetString() == to_string(read) + wide;
				}
			}
		}
		CHECK(read == 100 && same);
	}
	printf("ok\n");
	return 0;
}
