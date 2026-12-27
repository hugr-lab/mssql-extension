//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// catalog/mssql_metadata_pool.hpp
//
// Spec 102 D6b: the memory of the metadata every attached SQL Server catalog of one DuckDB instance keeps for later
// statements, reserved within memory_limit, and what of it goes first.
//
// With mssql_catalog_cache_limit set, what passes it is dropped: the expired (mssql_catalog_cache_ttl) first, then the
// least recently used. Unset, only the expired are. Reserving
// drops nothing else: what memory_limit has no room for without them is refused.
// What a query holds is never evicted (a refused listing gives up what it added, Drop): it would free nothing and be
// read again. So a listing larger than the limit stays whole until its query ends, and is trimmed then
// (MSSQLBindAnchors::QueryEnd).
//
// Lock order: any lock of ours, then the pool's. The pool destroys nothing under its own.
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <chrono>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "mssql_counted_bytes.hpp"

namespace duckdb {

class BufferManager;
class BufferPool;
class ClientContext;
class DatabaseInstance;

namespace mssql {

class MetadataPool;

//! A value of the pool, as the pool sees it.
class KeptItem {
protected:
	using time_point = std::chrono::steady_clock::time_point;
	KeptItem(idx_t bytes, time_point loaded_at) : bytes_(bytes), loaded_at_(loaded_at) {}
	virtual ~KeptItem() = default;
	//! Somebody besides the pool holds the value.
	virtual bool InUse() const = 0;
	virtual const void *Value() const = 0;
	//! The value moved out, for the pool to destroy once its lock is released.
	virtual std::shared_ptr<void> TakeValue() = 0;

private:
	friend class MetadataPool;
	const idx_t bytes_;
	const time_point loaded_at_;
	bool listed_ = false;
	std::list<KeptItem *>::iterator place_;
};

class MetadataPool : public ObjectCacheEntry, public MemoryAccount {
public:
	explicit MetadataPool(DatabaseInstance &db);
	//! The instance's one.
	static shared_ptr<MetadataPool> Get(DatabaseInstance &db);

	//! mssql_catalog_cache_limit ('10%' of memory_limit, '256MB'; empty: none) and mssql_catalog_cache_ttl, both
	//! GLOBAL: applied by every catalog lookup, and by SET itself.
	void Configure(const std::string &limit, int64_t ttl_seconds);
	//! Trims when the limit, or memory_limit under a percentage, changed: a load and a query's end trim themselves.
	void SetLimit(const std::string &limit);
	//! Throws for a value that is neither.
	static void CheckLimit(const std::string &limit);

	void Take(idx_t bytes) override;
	void Give(idx_t bytes) override;
	//! Drops the expired and what passes the limit; false when what is left still does (in use, or names, which stay).
	bool Trim();
	//! Drops these values, in use or not: what a refused listing had added. Who holds one reads it on (Kept::Get).
	void Drop(const std::unordered_set<const void *> &values);
	idx_t Held() const {
		return held_.load();
	}

	static string ObjectType() {
		return "mssql_metadata_pool";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	//! DuckDB's ObjectCache does not evict it: it is the count.
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}

private:
	template <class T>
	friend class Kept;

	struct ParsedLimit {
		bool set = false;
		bool percent = false;
		double share = 0;
		idx_t bytes = 0;
	};
	static ParsedLimit ParseLimit(const std::string &limit);
	//! The limit in bytes now: a percentage follows memory_limit.
	optional_idx Limit();
	optional_idx LimitLocked() const;
	//! Drops every expired value, then the least recently used until `need` bytes are gone; whether
	//! anything was.
	bool Evict(idx_t need);

	void Add(KeptItem &item);
	void Remove(KeptItem &item);
	void TouchLocked(KeptItem &item);

	BufferManager &buffers_;
	BufferPool &buffer_pool_;
	std::atomic<idx_t> held_{0};
	std::atomic<int64_t> ttl_seconds_{0};

	std::mutex lock_;
	std::string limit_text_;
	ParsedLimit limit_;
	optional_idx applied_limit_;   // in bytes, as last trimmed to by SetLimit
	std::list<KeptItem *> items_;  // the most recently used first
	//! No value was loaded before this: the expired are looked for only once it has expired.
	KeptItem::time_point oldest_ = KeptItem::time_point::max();
};

//! A value kept in the pool until dropped. The value counts its own memory (CountedBytes), so what a query still holds
//! after its slot is gone stays counted.
template <class T>
class Kept : private KeptItem {
public:
	Kept(const shared_ptr<MetadataPool> &pool, shared_ptr<T> value, idx_t bytes, time_point loaded_at)
		: KeptItem(bytes, loaded_at), pool_(pool), value_(std::move(value)) {
		pool_->Add(*this);
	}
	~Kept() override {
		pool_->Remove(*this);
	}
	Kept(const Kept &) = delete;
	Kept &operator=(const Kept &) = delete;

	//! The value, now the most recently used; null once dropped, unless somebody holds it still: a listing that has
	//! pinned its tables reads every one, whatever another query's refused listing drops meanwhile
	//! (MetadataPool::Drop).
	shared_ptr<T> Get() {
		std::lock_guard<std::mutex> guard(pool_->lock_);
		if (value_) {
			pool_->TouchLocked(*this);
			return value_;
		}
		auto held = dropped_.lock();
		if (!held) {
			dropped_.reset();
		}
		return held;
	}

private:
	bool InUse() const override {
		return value_.use_count() > 1;
	}
	const void *Value() const override {
		return value_.get();
	}
	std::shared_ptr<void> TakeValue() override {
		// Only of one in use: the object's memory is not freed while a weak_ptr names it (make_shared_ptr), and an
		// evicted one's is to be. What stays then, uncounted, until the next Get or the slot's end is the object alone:
		// its strings and vectors go with the last holder.
		if (InUse()) {
			dropped_ = value_;
		}
		return std::make_shared<shared_ptr<T>>(std::move(value_));
	}

	const shared_ptr<MetadataPool> pool_;
	shared_ptr<T> value_;
	weak_ptr<T> dropped_;  // value_, when dropped in use
};

//! What one transaction read for itself of one catalog -- an explicit one, or a statement under mssql_catalog_cache_ttl
//! = -1 --: never dropped, for the transaction binds to it, and held within the operator budget (operator_memory_limit,
//! memory_limit when unset).
class TransactionMemory : public MemoryAccount {
public:
	TransactionMemory(ClientContext &context, std::string catalog);
	//! The budget as the connection has it now.
	void Refresh(ClientContext &context);
	void Take(idx_t bytes) override;
	void Give(idx_t bytes) override;

private:
	BufferManager &buffers_;
	const std::string catalog_;
	std::atomic<idx_t> budget_;
	std::atomic<idx_t> held_{0};
};

}  // namespace mssql
}  // namespace duckdb
