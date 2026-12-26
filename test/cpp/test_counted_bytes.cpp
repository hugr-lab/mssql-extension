// Spec 102 D6: CountedBytes -- what the metadata cache keeps, counted in DuckDB's pool while the object lives, copied
// for nothing, moved with it. No SQL Server.
#include "catalog/mssql_metadata_cache.hpp"
#include "duckdb.hpp"
#include "duckdb/common/enums/memory_tag.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/storage/buffer/buffer_pool.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "mssql_counted_bytes.hpp"

#include <cstdio>

using namespace duckdb;

#define CHECK(x)                                                         \
	do {                                                                 \
		if (!(x)) {                                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
			return 1;                                                    \
		}                                                                \
	} while (0)

static idx_t ExtensionBytes(DatabaseInstance &db) {
	for (const auto &usage : BufferManager::GetBufferManager(db).GetMemoryUsageInfo()) {
		if (usage.tag == MemoryTag::EXTENSION) {
			return usage.size;
		}
	}
	return 0;
}

int main() {
	DuckDB duck(nullptr);
	auto &db = *duck.instance;
	db.GetBufferPool().SetLimit(1ull << 30, "");
	auto pool = mssql::CountedPool::Get(db);
	CHECK(pool == mssql::CountedPool::Get(db));	 // one an instance
	const idx_t MB = 1 << 20;
	const idx_t base = ExtensionBytes(db);
	{
		mssql::CountedBytes one;
		one.Count(pool, 3 * MB);
		CHECK(ExtensionBytes(db) == base + 3 * MB);
		one.Count(pool, 2 * MB);  // in place of the 3
		CHECK(ExtensionBytes(db) == base + 2 * MB);

		mssql::CountedBytes copy(one);	// another object: nothing until told
		CHECK(copy.Bytes() == 0 && ExtensionBytes(db) == base + 2 * MB);

		mssql::CountedBytes moved(std::move(one));
		CHECK(moved.Bytes() == 2 * MB && one.Bytes() == 0 && ExtensionBytes(db) == base + 2 * MB);

		copy.Count(pool, 5 * MB);
		copy = std::move(moved);  // its own 5 go
		CHECK(copy.Bytes() == 2 * MB && ExtensionBytes(db) == base + 2 * MB);

		auto &itself = copy;
		copy = itself;
		CHECK(copy.Bytes() == 2 * MB);
		copy = one;	 // its content replaced by a copy: nothing of it is left
		CHECK(copy.Bytes() == 0 && ExtensionBytes(db) == base);
	}
	// A table's metadata, as the cache keeps, hands out and drops it.
	{
		MSSQLTableMetadata table;
		table.name = string(100, 't');
		for (idx_t i = 0; i < 4000; i++) {
			table.columns.emplace_back("a column with a name that is not short " + to_string(i), int32_t(i + 1),
									   "varchar", int16_t(50), uint8_t(0), uint8_t(0), true,
									   "SQL_Latin1_General_CP1_CI_AS", "SQL_Latin1_General_CP1_CI_AS",
									   MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
		}
		const idx_t bytes = table.MemoryBytes();
		CHECK(bytes > 4000 * (sizeof(MSSQLColumnInfo) + 40));
		table.counted.Count(pool, bytes);
		CHECK(ExtensionBytes(db) == base + bytes);
		const MSSQLTableMetadata handed_out = table;
		CHECK(ExtensionBytes(db) == base + bytes);
		table = MSSQLTableMetadata();
		CHECK(ExtensionBytes(db) == base);
	}
	CHECK(ExtensionBytes(db) == base);

	// Up to a quarter of memory_limit, the rest uncounted; what was counted is what goes back.
	{
		db.GetBufferPool().SetLimit(40 * MB, "");
		mssql::CountedBytes first, second, third;
		first.Count(pool, 7 * MB);
		second.Count(pool, 7 * MB);
		CHECK(second.Bytes() == 3 * MB);
		third.Count(pool, 7 * MB);
		CHECK(third.Bytes() == 0 && ExtensionBytes(db) == base + 10 * MB);
		first = mssql::CountedBytes();	// room again
		third.Count(pool, 7 * MB);
		CHECK(third.Bytes() == 7 * MB && ExtensionBytes(db) == base + 10 * MB);
	}
	CHECK(ExtensionBytes(db) == base);

	CHECK(mssql::HeapBytes(string("short")) == 0);
	CHECK(mssql::HeapBytes(string(1000, 'x')) > 1000);
	CHECK(mssql::HeapBytes(LogicalType::VARCHAR) == 0);
	printf("ok\n");
	return 0;
}
