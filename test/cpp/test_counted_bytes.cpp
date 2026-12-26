// Spec 102 D6 / D6b: CountedBytes -- what the metadata cache keeps, counted in DuckDB's pool while the object lives --,
// and MetadataPool, which drops it past mssql_catalog_cache_limit or once expired. No SQL Server.
#include "catalog/mssql_metadata_cache.hpp"
#include "catalog/mssql_metadata_pool.hpp"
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

static const idx_t MB = 1 << 20;

struct Value1 {
	mssql::CountedBytes counted;
};
using Kept1 = mssql::Kept<Value1>;
using std::chrono::steady_clock;

static unique_ptr<Kept1> Keep(const shared_ptr<mssql::MetadataPool> &pool, idx_t bytes, int age_seconds = 0) {
	auto value = make_shared_ptr<Value1>();
	value->counted.Count(pool, bytes);
	return make_uniq<Kept1>(pool, std::move(value), bytes, steady_clock::now() - std::chrono::seconds(age_seconds));
}

static bool Refused(const shared_ptr<mssql::MetadataPool> &pool, idx_t bytes, const char *says) {
	mssql::CountedBytes counted;
	try {
		counted.Count(pool, bytes);
	} catch (OutOfMemoryException &e) {
		return string(e.what()).find(says) != string::npos && counted.Bytes() == 0;
	}
	return false;
}

int main() {
	DuckDB duck(nullptr);
	auto &db = *duck.instance;
	db.GetBufferPool().SetLimit(1ull << 30, "");
	auto pool = mssql::MetadataPool::Get(db);
	CHECK(pool == mssql::MetadataPool::Get(db));  // one an instance
	const idx_t base = ExtensionBytes(db);
	{
		mssql::CountedBytes one;
		one.Count(pool, 3 * MB);
		CHECK(ExtensionBytes(db) == base + 3 * MB && pool->Held() == 3 * MB);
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

	// Unset: nothing goes, and what memory_limit has no room for is refused, what was held kept.
	{
		db.GetBufferPool().SetLimit(40 * MB, "");
		auto first = Keep(pool, 20 * MB);
		CHECK(pool->Trim());
		CHECK(Refused(pool, 30 * MB, "Set mssql_catalog_cache_limit"));
		CHECK(first->Get() && pool->Held() == 20 * MB && ExtensionBytes(db) == base + 20 * MB);
		// But an expired one gives way.
		pool->Configure("", 60);
		auto expired = Keep(pool, 10 * MB, 61);
		mssql::CountedBytes more;
		more.Count(pool, 15 * MB);
		CHECK(first->Get() && !expired->Get() && pool->Held() == 35 * MB);
		pool->Configure("", 0);
	}
	CHECK(ExtensionBytes(db) == base && pool->Held() == 0);

	// A limit: the least recently used goes, the expired before it, what is in use stays.
	{
		auto a = Keep(pool, 4 * MB), b = Keep(pool, 4 * MB), c = Keep(pool, 4 * MB, 100), d = Keep(pool, 4 * MB);
		CHECK(a->Get() && c->Get());  // b is the least recently used, then d
		pool->SetLimit("12MiB");
		CHECK(a->Get() && !b->Get() && c->Get() && d->Get() && pool->Held() == 12 * MB);
		pool->Configure("8MiB", 60);  // c has expired, though d was used before it
		CHECK(a->Get() && !c->Get() && d->Get());
		{
			auto in_use = a->Get();
			CHECK(d->Get());
			pool->SetLimit("0%");
			CHECK(!d->Get() && a->Get() && pool->Held() == 4 * MB && !pool->Trim());
		}
		CHECK(pool->Trim() && !a->Get() && pool->Held() == 0);
		pool->Configure("", 0);
	}
	// A value whose slot is gone stays counted while a query holds it.
	{
		auto kept = Keep(pool, 4 * MB);
		auto held = kept->Get();
		kept.reset();
		CHECK(pool->Held() == 4 * MB);
		held.reset();
		CHECK(pool->Held() == 0);
	}
	// Dropped by another query's refused listing: gone for who comes next, still there for a listing that has pinned
	// it.
	{
		auto kept = Keep(pool, 4 * MB), other = Keep(pool, 4 * MB);
		auto pinned = kept->Get();
		pool->Drop({pinned.get(), other->Get().get()});
		CHECK(kept->Get() == pinned && !other->Get() && pool->Held() == 4 * MB);
		CHECK(pool->Trim() && kept->Get() == pinned);  // no longer the pool's to drop
		pinned.reset();
		CHECK(!kept->Get() && pool->Held() == 0);
	}
	// A percentage follows memory_limit; and under a limit memory_limit still refuses: reserving drops the expired
	// alone.
	{
		pool->SetLimit("100%");
		CHECK(pool->Trim());
		pool->SetLimit("50%");
		auto a = Keep(pool, 9 * MB), b = Keep(pool, 9 * MB);
		CHECK(pool->Trim() && a->Get());
		db.GetBufferPool().SetLimit(20 * MB, "");
		CHECK(pool->Trim() && a->Get() && !b->Get());
		CHECK(Refused(pool, 30 * MB, "Lower mssql_catalog_cache_limit") && a->Get());
		pool->SetLimit("");
	}
	for (const char *bad : {"%", "101%", "-1%", "x%", "ten", "-1", "none", "10"}) {
		bool refused = false;
		try {
			pool->SetLimit(bad);
		} catch (InvalidInputException &) {
			refused = true;
		}
		CHECK(refused);
	}
	CHECK(ExtensionBytes(db) == base);

	CHECK(mssql::HeapBytes(string("short")) == 0);
	CHECK(mssql::HeapBytes(string(1000, 'x')) > 1000);
	CHECK(mssql::HeapBytes(LogicalType::VARCHAR) == 0);
	printf("ok\n");
	return 0;
}
