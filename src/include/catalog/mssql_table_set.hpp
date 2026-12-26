#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include "catalog/mssql_metadata_cache.hpp"
#include "catalog/mssql_metadata_pool.hpp"
#include "duckdb/catalog/catalog_entry.hpp"

namespace duckdb {

//===----------------------------------------------------------------------===//
// Forward declarations
//===----------------------------------------------------------------------===//

class MSSQLSchemaEntry;
class MSSQLTableEntry;

//===----------------------------------------------------------------------===//
// MSSQLTableSet - Lazy-loaded set of tables/views in a schema
//
// Uses two-level loading to avoid eagerly loading column metadata:
// Level 1 (Names): EnsureNamesLoaded() loads only table names (fast, no column queries)
// Level 2 (Entries): GetEntry() creates entries on-demand with full columns
//
// This enables fast queries on specific tables in large databases (65K+ tables)
// while still supporting SHOW TABLES and information_schema queries.
//===----------------------------------------------------------------------===//

class MSSQLTableSet {
public:
	// Constructor
	explicit MSSQLTableSet(MSSQLSchemaEntry &schema);

	~MSSQLTableSet() = default;

	// Non-copyable
	MSSQLTableSet(const MSSQLTableSet &) = delete;
	MSSQLTableSet &operator=(const MSSQLTableSet &) = delete;

	//===----------------------------------------------------------------------===//
	// Entry Access
	//===----------------------------------------------------------------------===//

	// Get table/view entry by name (loads only the requested table if not cached)
	optional_ptr<CatalogEntry> GetEntry(ClientContext &context, const string &name);

	// Scan all entries (loads all tables if not already fully loaded)
	void Scan(ClientContext &context, const std::function<void(CatalogEntry &)> &callback);

	// The entries built before (an oid filter's answer, MSSQLSchemaEntry::Scan), loading nothing unless the
	// pool dropped some: then the whole listing, which gives them their oids again
	void ScanBuilt(ClientContext &context, const std::function<void(CatalogEntry &)> &callback);

	//===----------------------------------------------------------------------===//
	// Entry Loading
	//===----------------------------------------------------------------------===//

	// Load a single table entry by name (for GetEntry operations).
	// Returns true if the table exists.
	//
	// Issue #178 review: when an Invalidate() races the fetch, the entry is NOT
	// published into entries_ (see the epoch guard in the implementation); it is
	// handed back via out_entry instead so the calling query still gets a
	// consistent entry (kept alive by MSSQLBindAnchors). out_entry is set only
	// on the owner path — singleflight waiters find the entry in entries_.
	bool LoadSingleEntry(ClientContext &context, const string &name, shared_ptr<MSSQLTableEntry> *out_entry = nullptr);

	// Check if ALL entries are loaded
	bool IsLoaded() const;

	// Invalidate cached entries (force reload on next access)
	void Invalidate();

	// Invalidate a single cached entry by name: drop its bound MSSQLTableEntry and force the
	// (cheap) table-name list to be re-checked on next access, while keeping every OTHER
	// table's cached metadata. Used for per-table cache invalidation.
	void InvalidateEntry(const string &name);

private:
	//===----------------------------------------------------------------------===//
	// Internal Methods
	//===----------------------------------------------------------------------===//

	// Issue #380: the explicit-transaction halves of GetEntry and Scan. They read
	// the shared entries (committed state) unless the transaction changed the
	// table or schema, and never write them: a miss loads on the transaction's
	// pinned connection into MSSQLTransactionMetadata, which dies with the
	// transaction.
	optional_ptr<CatalogEntry> GetEntryInTransaction(ClientContext &context, const string &name);
	void ScanInTransaction(ClientContext &context, const std::function<void(CatalogEntry &)> &callback);

	// Create table entry from metadata
	// Spec 052: returns shared_ptr — entries co-owned by entries_ map and the
	// anchors of the queries bound to them (MSSQLBindAnchors).
	// Its memory is counted in `account` (spec 102 D6), refused with an error that says what to do.
	shared_ptr<MSSQLTableEntry> CreateTableEntry(const MSSQLTableMetadata &metadata,
												 const shared_ptr<mssql::MemoryAccount> &account);

	//===----------------------------------------------------------------------===//
	// Member Variables
	//===----------------------------------------------------------------------===//

	MSSQLSchemaEntry &schema_;	// Parent schema

	// Level 1: Table names only (fast, no column queries)
	std::unordered_set<string> known_table_names_;	// Names of all tables in schema
	std::atomic<bool> names_loaded_;				// True when table names are loaded
	std::mutex names_mutex_;						// Names loading synchronization

	// Level 2: Full entries with columns (created on demand)
	std::atomic<bool> is_fully_loaded_;	 // True when ALL tables are loaded
	std::mutex load_mutex_;				 // Loading synchronization
	std::mutex entry_mutex_;			 // Entry access synchronization

	// Issue #178: invalidation generation counter. Invalidate()/InvalidateEntry()
	// increment it (under load_mutex_); Scan() snapshots it on entry and only
	// publishes names_loaded_/is_fully_loaded_ = true at the end if no
	// invalidation landed in between. Without this guard, an Invalidate racing
	// between Scan's fill phase and its trailing flag stores left the flags
	// TRUE over freshly-cleared containers — GetEntry then answered
	// "table does not exist" for tables that exist (seen in harness scenario 6).
	std::atomic<uint64_t> invalidation_epoch_{0};
	// Spec 052: shared_ptr (was unique_ptr) so retired entries can flow into
	// MSSQLCatalog::table_graveyard_ on Invalidate() while in-flight binders
	// retain validity. Insertion is emplace-only (winner wins on race).
	//
	// Spec 102 D6b: the instance's pool holds the entries and may drop one. Its slot stays: the table is known to
	// exist, and the entry built again keeps the oid duckdb_tables() showed. (Its row count is the metadata's again:
	// what NoteRowsDeleted took off the estimate is lost.) An entry past the cache TTL is built again the same way.
	struct EntrySlot {
		unique_ptr<mssql::Kept<MSSQLTableEntry>> entry;
		idx_t oid = 0;
		bool shown = true;	// MSSQLTableEntry::ShownInListing
		std::chrono::steady_clock::time_point loaded_at;
		mssql::CountedBytes counted;
	};
	//! The slot's entry; null when it was dropped or is past the TTL.
	shared_ptr<MSSQLTableEntry> LiveEntry(EntrySlot &slot) const;
	//! Puts a built entry in its slot, unless a live one is there; the entry to use. entry_mutex_ held.
	shared_ptr<MSSQLTableEntry> PublishEntryLocked(shared_ptr<MSSQLTableEntry> entry,
												   std::chrono::steady_clock::time_point loaded_at);
	//! Whether the last full listing still answers for what is not in it: `flag` (names_loaded_, is_fully_loaded_), and
	//! the TTL.
	bool ListingHolds(const std::atomic<bool> &flag) const;
	//! A name looked up and not found, within the TTL. entry_mutex_ held.
	bool KnownAbsentLocked(const string &name) const;
	unordered_map<string, EntrySlot> entries_;
	std::atomic<std::chrono::steady_clock::rep> listed_at_{0};	// when the listing the flags stand for was read
	unordered_map<string, std::chrono::steady_clock::time_point> absent_tables_;  // looked up and not found, and when

	// Spec 052 singleflight: per-table load coordination so concurrent
	// first-loads of the same table issue only ONE SQL Server round trip.
	// Owner thread inserts `name` into loads_in_progress_, releases entry_mutex_
	// for the fetch, then re-acquires and erases on completion. Waiters block
	// on load_cv_ (over entry_mutex_) and re-check the cache after wake-up.
	// Different tables can still load in parallel.
	std::condition_variable load_cv_;
	std::unordered_set<string> loads_in_progress_;
};

}  // namespace duckdb
