//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// mssql_counted_bytes.hpp
//
// Spec 102 D6: memory an object of the extension's keeps, counted in DuckDB's buffer pool for as long as the object
// lives, so that DuckDB's operators see less room and spill sooner. It never refuses, unlike ReservedBytes: what is
// counted is there already. Nor can DuckDB evict it, so an instance's objects count up to a share of memory_limit and
// the rest goes uncounted: past the limit every statement would fail, a refresh of the cache among them.
// A member of the object it counts, so that whatever drops the object gives the bytes back. A copy of the object counts
// nothing until it is told to: it is another object, and most copies live for one call. Not thread-safe; released on
// any thread.
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <string>
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/typedefs.hpp"
#include "duckdb/storage/object_cache.hpp"

namespace duckdb {

class BufferPool;
class DatabaseInstance;
struct LogicalType;

namespace mssql {

//! What the objects of one DuckDB instance count, all attached catalogs together; kept in its ObjectCache.
class CountedPool : public ObjectCacheEntry {
public:
	//! The part of memory_limit they may count: a quarter.
	static constexpr idx_t LIMIT_SHARE = 4;

	explicit CountedPool(BufferPool &pool) : pool_(pool) {}
	static shared_ptr<CountedPool> Get(DatabaseInstance &db);

	//! Counts what of `bytes` still fits the share, and says how much that was: what Release is to give back.
	idx_t Count(idx_t bytes);
	void Release(idx_t bytes);

	static string ObjectType() {
		return "mssql_counted_pool";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	//! Not to be evicted: it is the count.
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}

private:
	//! The instance's own, never a connection's: it outlives every catalog, and what a statement holds of one.
	BufferPool &pool_;
	std::atomic<idx_t> counted_{0};
};

class CountedBytes {
public:
	CountedBytes() = default;
	CountedBytes(const CountedBytes &) {}
	CountedBytes(CountedBytes &&other) noexcept;
	CountedBytes &operator=(const CountedBytes &other);
	CountedBytes &operator=(CountedBytes &&other) noexcept;
	~CountedBytes();

	//! `bytes` counted in `pool`, as far as they fit it, in place of what this counted before.
	void Count(const shared_ptr<CountedPool> &pool, idx_t bytes);
	idx_t Bytes() const {
		return bytes_;
	}

private:
	void Release();

	shared_ptr<CountedPool> pool_;
	idx_t bytes_ = 0;
};

//! What a string keeps on the heap: nothing for one short enough to be held in the object itself.
idx_t HeapBytes(const std::string &value);
//! What a type of its own keeps: its alias and modifiers (MSSQL_VARCHAR(n)); 0 for a plain one.
idx_t HeapBytes(const LogicalType &type);

}  // namespace mssql
}  // namespace duckdb
