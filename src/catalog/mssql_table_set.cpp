#include "catalog/mssql_table_set.hpp"
#include <cstdio>
#include <cstdlib>
#include "catalog/mssql_bind_anchors.hpp"
#include "catalog/mssql_catalog.hpp"
#include "catalog/mssql_catalog_filter.hpp"
#include "catalog/mssql_schema_entry.hpp"
#include "catalog/mssql_statistics.hpp"
#include "catalog/mssql_table_entry.hpp"
#include "catalog/mssql_transaction.hpp"
#include "connection/mssql_connection_provider.hpp"
#include "connection/mssql_login_retry.hpp"
#include "duckdb/common/exception.hpp"
#include "pushdown/mssql_pushdown_resolution.hpp"

// Debug logging for catalog operations
static int GetCatalogDebugLevel() {
	static const int level = []() {
		const char *env = std::getenv("MSSQL_DEBUG");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

#define CATALOG_DEBUG(lvl, fmt, ...)                                     \
	do {                                                                 \
		if (GetCatalogDebugLevel() >= lvl)                               \
			fprintf(stderr, "[MSSQL CATALOG] " fmt "\n", ##__VA_ARGS__); \
	} while (0)

namespace duckdb {

MSSQLTableSet::MSSQLTableSet(MSSQLSchemaEntry &schema)
	: schema_(schema), names_loaded_(false), is_fully_loaded_(false) {}

//===----------------------------------------------------------------------===//
// Entry Access
//===----------------------------------------------------------------------===//

shared_ptr<MSSQLTableEntry> MSSQLTableSet::LiveEntry(EntrySlot &slot) const {
	return schema_.GetMSSQLCatalog().GetMetadataCache().Expired(slot.loaded_at) ? nullptr : slot.entry->Get();
}

bool MSSQLTableSet::ListingHolds(const std::atomic<bool> &flag) const {
	using clock = std::chrono::steady_clock;
	return flag.load() &&
		   !schema_.GetMSSQLCatalog().GetMetadataCache().Expired(clock::time_point(clock::duration(listed_at_.load())));
}

bool MSSQLTableSet::KnownAbsentLocked(const string &name) const {
	auto it = absent_tables_.find(name);
	return it != absent_tables_.end() && !schema_.GetMSSQLCatalog().GetMetadataCache().Expired(it->second);
}

optional_ptr<CatalogEntry> MSSQLTableSet::GetEntry(ClientContext &context, const string &name) {
	CATALOG_DEBUG(2, "GetEntry('%s.%s')", schema_.name.c_str(), name.c_str());
	if (schema_.GetMSSQLCatalog().UsesTransactionMetadata(context)) {
		return GetEntryInTransaction(context, name);
	}

	// Spec 052 Option D: stash a copy of the shared_ptr in the per-context
	// MSSQLBindAnchors; it's released at QueryEnd. This keeps the entry alive
	// from LookupEntry's return through any binder dereferences AND through
	// GetScanFunction (no separate bind_data anchor needed). If a concurrent
	// Invalidate moves entries_ to nothing, our anchor still holds the entry
	// for the rest of this query.
	shared_ptr<MSSQLTableEntry> anchored;
	bool known = false;	 // a table we know, its entry dropped or expired: built again below, whatever the lists say

	// 1. Check cached entries (fast path)
	{
		std::lock_guard<std::mutex> lock(entry_mutex_);
		auto it = entries_.find(name);
		if (it != entries_.end()) {
			anchored = LiveEntry(it->second);  // shared_ptr copy under lock — refcount inc
			known = !anchored;
			CATALOG_DEBUG(2, "  -> %s '%s'", known ? "dropped or expired:" : "cache hit for", name.c_str());
		} else if (KnownAbsentLocked(name)) {
			CATALOG_DEBUG(2, "  -> already attempted, not found");
			return nullptr;
		}
	}
	if (anchored) {
		MSSQLBindAnchors::For(context, schema_.GetMSSQLCatalog()).AnchorTable(anchored);
		if (schema_.GetMSSQLCatalog().Supports(RemoteCapability::EXECUTE_QUERY_NODE)) {
			mssql::NoteResolvedTable(context, schema_.GetMSSQLCatalog(), anchored);
		}
		return anchored.get();
	}

	// 2. If fully loaded and not found, table doesn't exist
	if (!known && ListingHolds(is_fully_loaded_)) {
		CATALOG_DEBUG(2, "  -> fully loaded, table not found");
		return nullptr;
	}

	// 3. Check table filter — filtered-out tables return not found
	if (!known) {
		auto &catalog = schema_.GetMSSQLCatalog();
		auto &filter = catalog.GetCatalogFilter();
		if (filter.HasTableFilter() && !filter.MatchesTable(name)) {
			CATALOG_DEBUG(2, "  -> filtered out by table_filter");
			std::lock_guard<std::mutex> elock(entry_mutex_);
			absent_tables_[name] = std::chrono::steady_clock::now();
			return nullptr;
		}
	}

	// 4. Check names list — if names loaded and name not in list, table doesn't exist
	//    This avoids an expensive round trip to SQL Server for nonexistent tables
	if (!known && ListingHolds(names_loaded_)) {
		std::lock_guard<std::mutex> nlock(names_mutex_);
		// Issue #178 review: RE-CHECK the flag under the lock. The unlocked read
		// above can see TRUE while a concurrent Invalidate() (flag already
		// stored false, names clear pending on this mutex) is about to empty
		// the set — treating "flag true + empty set" as authoritative would
		// poison absent_tables_ with a permanent negative for an existing
		// table. Invalidate stores the flag BEFORE clearing, so a false read
		// here reliably routes us to the load path instead.
		if (names_loaded_.load() && known_table_names_.find(name) == known_table_names_.end()) {
			CATALOG_DEBUG(2, "  -> not in known_table_names_ (%zu names loaded)", known_table_names_.size());
			std::lock_guard<std::mutex> elock(entry_mutex_);
			using clock = std::chrono::steady_clock;
			absent_tables_[name] = clock::time_point(clock::duration(listed_at_.load()));  // as old as the listing
			return nullptr;
		}
	}

	// 5. Load single entry with full metadata (columns included). LoadSingleEntry
	// hands the freshly built entry back via out param when it skipped publishing
	// it into entries_ (an Invalidate raced the fetch) — this query still gets a
	// consistent entry; the next bind reloads fresh metadata.
	CATALOG_DEBUG(1, "  -> loading columns for '%s.%s' (single table)", schema_.name.c_str(), name.c_str());
	shared_ptr<MSSQLTableEntry> loaded;
	if (LoadSingleEntry(context, name, &loaded)) {
		anchored = std::move(loaded);
	}
	if (anchored) {
		MSSQLBindAnchors::For(context, schema_.GetMSSQLCatalog()).AnchorTable(anchored);
		if (schema_.GetMSSQLCatalog().Supports(RemoteCapability::EXECUTE_QUERY_NODE)) {
			mssql::NoteResolvedTable(context, schema_.GetMSSQLCatalog(), anchored);
		}
		return anchored.get();
	}
	return nullptr;
}

void MSSQLTableSet::ScanBuilt(ClientContext &context, const std::function<void(CatalogEntry &)> &callback) {
	vector<shared_ptr<MSSQLTableEntry>> snapshot;
	bool dropped = false;
	{
		std::lock_guard<std::mutex> lock(entry_mutex_);
		for (auto &pair : entries_) {
			if (pair.second.shown) {  // else a listing never shows it, so no oid filter has seen its oid
				snapshot.push_back(LiveEntry(pair.second));
				dropped = dropped || !snapshot.back();
			}
		}
	}
	if (dropped) {
		Scan(context, callback);
		return;
	}
	// Anchored as Scan anchors them: the catalog walker reads them after this returns.
	auto &bind_anchors = MSSQLBindAnchors::For(context, schema_.GetMSSQLCatalog());
	auto &stats_provider = schema_.GetMSSQLCatalog().GetStatisticsProvider();
	const string schema_name = schema_.name.GetIdentifierName();
	for (auto &entry_ptr : snapshot) {
		// As the listing does, so the storage info does not ask the server per table.
		stats_provider.PreloadRowCount(schema_name, entry_ptr->name.GetIdentifierName(),
									   entry_ptr->GetApproxRowCount());
		bind_anchors.AnchorTable(entry_ptr);
		callback(*entry_ptr);
	}
}

void MSSQLTableSet::Scan(ClientContext &context, const std::function<void(CatalogEntry &)> &callback) {
	CATALOG_DEBUG(1, "Scan('%s') — bulk loading all table metadata", schema_.name.c_str());
	if (schema_.GetMSSQLCatalog().UsesTransactionMetadata(context)) {
		ScanInTransaction(context, callback);
		return;
	}

	// Issue #178: snapshot the invalidation epoch BEFORE loading; the trailing
	// names_loaded_/is_fully_loaded_ publication is skipped if it changed.
	const uint64_t epoch_at_start = invalidation_epoch_.load();

	auto &catalog = schema_.GetMSSQLCatalog();
	auto &cache = catalog.GetMetadataCache();
	auto &pool = catalog.GetConnectionPool();
	catalog.EnsureCacheLoaded(context);

	// Issue #178 review: three passes so the table-set locks (names_mutex_ /
	// entry_mutex_) are NEVER held while blocking on the cache-wide mutex —
	// another thread can hold that across a metadata round trip, and nesting
	// them stalled GetEntry's fast path (SELECTs on already-cached tables) for
	// the full round trip.

	// Pass A: snapshot which entries already exist (brief entry_mutex_ hold).
	// Held from here, so that none is dropped between the passes.
	unordered_map<string, shared_ptr<MSSQLTableEntry>> have_entries;
	{
		std::lock_guard<std::mutex> lock(entry_mutex_);
		for (auto &pair : entries_) {
			auto entry = LiveEntry(pair.second);
			if (entry) {
				have_entries.emplace(pair.first, std::move(entry));
			}
		}
	}

	std::string why;
	mssql::LoginContextScope login_scope(&context);	 // issue #481
	auto connection = pool.Acquire(-1, &why);
	if (!connection) {
		throw IOException("Failed to acquire connection for table scan: " + why);
	}

	// Pass B: all tables + columns for this schema in one bulk query, or from the cache, walked under ONLY the cache
	// mutex. Collect the name list, preload statistics (which avoids 200K+ individual DMV queries when
	// duckdb_tables() calls GetStorageInfo() on each table entry), and COPY metadata for tables that need new entries
	// (CreateTableEntry copies it anyway, so this adds no asymptotic cost).
	auto &stats_provider = catalog.GetStatisticsProvider();
	const string schema_name = schema_.name.GetIdentifierName();
	vector<string> names_list;
	vector<MSSQLTableMetadata> to_create;
	MSSQLMetadataPins pins;
	bool loaded = false;
	std::chrono::steady_clock::time_point listed_at;
	try {
		listed_at = cache.ListTables(context, *connection, schema_name, pins, loaded,
									 [&](const string &table_name, const MSSQLTableMetadata &kept) {
										 // A slot a lookup by another spelling of the name, or of a function's name,
										 // left in the shared map: the listing's own slot for the object is there too,
										 // or will be.
										 if (!kept.ShownInListing()) {
											 return;
										 }
										 stats_provider.PreloadRowCount(schema_name, table_name, kept.approx_row_count);
										 names_list.push_back(table_name);
										 if (have_entries.find(table_name) == have_entries.end()) {
											 to_create.emplace_back();
											 MSSQLMetadataCache::Read(kept, to_create.back());
										 }
									 });
	} catch (...) {
		pool.Release(std::move(connection));
		throw;
	}
	pool.Release(std::move(connection));
	auto &bind_anchors = MSSQLBindAnchors::For(context, catalog);
	bind_anchors.AnchorColumns(std::move(pins), loaded);

	// Pass C: fill entries_/known_table_names_ under names_mutex_ + entry_mutex_
	// (taken in GetEntry's step-4 nesting order: names before entry). We collect
	// shared_ptr refs rather than invoking callback() here so the locks are
	// released before user code runs — callbacks frequently re-enter
	// LoadSingleEntry paths that need entry_mutex_ (spec 052 singleflight).
	//
	// Issue #178 review: the persistent inserts are epoch-guarded too. If an
	// Invalidate() landed after our metadata load, emplacing here would
	// resurrect pre-invalidation entries that GetEntry's step-1 fast path then
	// serves indefinitely. On a dirty epoch we still build entries for THIS
	// call's callback (anchored, stale-but-consistent listing) but persist
	// nothing — the next bind reloads fresh metadata.
	vector<shared_ptr<MSSQLTableEntry>> snapshot;
	vector<shared_ptr<MSSQLTableEntry>> added;	// of the snapshot, those the pool has from here
	bool complete = true;						// every table listed has its slot
	try {
		{
			std::lock_guard<std::mutex> nlock(names_mutex_);
			std::lock_guard<std::mutex> lock(entry_mutex_);
			const bool epoch_clean = invalidation_epoch_.load() == epoch_at_start;

			for (auto &table_meta : to_create) {
				auto entry = CreateTableEntry(table_meta, catalog.GetMetadataPool());
				if (!entry) {
					complete = false;
					continue;
				}
				if (epoch_clean) {
					// Spec 052 T007: emplace-only (winner wins on race vs
					// LoadSingleEntry). C++11-compatible pair access (CLAUDE.md
					// ODR rule: no structured bindings).
					const auto created = entry.get();
					snapshot.push_back(PublishEntryLocked(std::move(entry), table_meta.columns_last_refresh));
					if (snapshot.back().get() == created) {
						added.push_back(snapshot.back());
					}
				} else {
					snapshot.push_back(std::move(entry));
				}
			}
			for (const auto &table_name : names_list) {
				auto had = have_entries.find(table_name);
				if (had != have_entries.end()) {
					// Invalidated between the passes or not: the table is in the listing just read, and the
					// epoch guard below keeps the flags unpublished.
					snapshot.push_back(had->second);
				}
			}
			if (epoch_clean) {
				known_table_names_.clear();	 // a listing read again after the TTL may have lost some
				known_table_names_.insert(names_list.begin(), names_list.end());
				// A slot with no entry whose table the listing has not: dropped on the server. Left, it would never be
				// filled, and every listing would find it wanting and read the catalog again. Not one found since the
				// listing was read: a table created meanwhile.
				for (auto it = entries_.begin(); it != entries_.end();) {
					const bool gone = it->second.shown && it->second.loaded_at <= listed_at &&
									  known_table_names_.find(it->first) == known_table_names_.end() &&
									  !LiveEntry(it->second);
					it = gone ? entries_.erase(it) : std::next(it);
				}
			}
		}
	} catch (const OutOfMemoryException &) {
		// Spec 102 D6b: a listing that does not fit gives back what it added, and nothing that was there before. Kept,
		// it would leave the next statement, however small, no memory either.
		bind_anchors.NoteAdded(added);
		bind_anchors.DropAdded();
		throw;
	}

	// Spec 052 (Option D): anchor each entry in the per-ClientContext
	// MSSQLBindAnchors BEFORE calling the user callback. The local snapshot
	// only keeps entries alive for the duration of this Scan call, but
	// DuckDB's catalog walkers (duckdb_tables, duckdb_schemas, etc.) collect
	// raw pointers via callback in PHASE 1, then read columns / properties
	// from those pointers in PHASE 2 after Scan returns. Without anchoring
	// into BindAnchors, a concurrent Invalidate between phase 1 and phase 2
	// turns those pointers into UAFs (ASan-caught in CI scenario 6 against
	// duckdb_tables.cpp:111).
	bind_anchors.NoteAdded(added);

	// Phase 2: callback runs outside entry_mutex_. Snapshot holds shared_ptr
	// so entries cannot disappear even if Invalidate() retires them mid-loop;
	// BindAnchors then keeps them alive for the rest of the query (= until
	// QueryEnd).
	for (auto &entry_ptr : snapshot) {
		bind_anchors.AnchorTable(entry_ptr);
		callback(*entry_ptr);
	}

	// Issue #178: publish the loaded flags ONLY if no Invalidate() landed since
	// we started filling. An unconditional store here stomped a concurrent
	// invalidation: flags TRUE over just-cleared containers made GetEntry
	// answer "not found" for existing tables. load_mutex_ excludes
	// Invalidate/InvalidateEntry while we compare-and-publish.
	{
		std::lock_guard<std::mutex> llock(load_mutex_);
		if (invalidation_epoch_.load() == epoch_at_start) {
			listed_at_.store(listed_at.time_since_epoch().count());
			names_loaded_.store(true);
			// A table listed without a slot is found by its name and loaded; under this flag it would not exist.
			is_fully_loaded_.store(complete);
		}
	}
}

//===----------------------------------------------------------------------===//
// Entry Loading
//===----------------------------------------------------------------------===//

bool MSSQLTableSet::LoadSingleEntry(ClientContext &context, const string &name,
									shared_ptr<MSSQLTableEntry> *out_entry) {
	auto &catalog = schema_.GetMSSQLCatalog();
	auto &cache = catalog.GetMetadataCache();
	auto &pool = catalog.GetConnectionPool();

	// Ensure cache settings are loaded (sets TTL)
	catalog.EnsureCacheLoaded(context);

	// Spec 052 singleflight (FR-007): coordinate concurrent first-loads of the
	// same table so only ONE thread issues the SQL Server round trip. Waiters
	// re-check the cache after the owner finishes; on cache hit they return
	// the owner's entry without a redundant fetch.
	uint64_t epoch_at_start;
	bool known = false;
	{
		std::unique_lock<std::mutex> lock(entry_mutex_);
		load_cv_.wait(lock, [this, &name]() { return loads_in_progress_.find(name) == loads_in_progress_.end(); });
		// Owner-before-us may have already loaded or confirmed not-exists. The entry is handed
		// back here, under the lock: GetEntry looking it up again after we return found nothing
		// when an Invalidate cleared entries_ in between, and answered "does not exist".
		auto loaded_it = entries_.find(name);
		if (loaded_it != entries_.end()) {
			auto live = LiveEntry(loaded_it->second);
			if (live) {
				if (out_entry) {
					*out_entry = std::move(live);
				}
				return true;
			}
			known = true;
		}
		if (!known && KnownAbsentLocked(name)) {
			return false;
		}
		// Take the load slot. From here we are the sole fetcher for `name`.
		loads_in_progress_.insert(name);
		// Issue #178 review: snapshot the invalidation epoch for the
		// publication guard below. Captured under entry_mutex_ so any
		// invalidation whose clears already ran is reflected here.
		epoch_at_start = invalidation_epoch_.load();
	}

	// Owner of the load slot. The SQL Server round trip happens with no mutex
	// held so different tables can load in parallel. The slot is released at
	// the end (success, table-not-exists, or exception) under entry_mutex_,
	// followed by notify_all() on load_cv_ to wake any waiters.
	std::exception_ptr propagated;
	shared_ptr<MSSQLTableEntry> fetched_entry;
	bool table_exists = false;
	std::chrono::steady_clock::time_point loaded_at;

	try {
		// Issue #178 review: metadata is COPIED out of the cache under its
		// mutex (see GetTableMetadata contract) — the old raw-pointer return
		// was dereferenced here after the lock was released, racing
		// Refresh/LoadAllTableMetadata/TTL reloads that free the map node.
		MSSQLTableMetadata table_meta;
		// Spec 102 D6b: a dropped entry whose columns are still here takes no connection.
		bool found = known && cache.TryGetLoadedTableMetadata(schema_.name.GetIdentifierName(), name, table_meta);
		if (!found) {
			std::string why;
			mssql::LoginContextScope login_scope(&context);	 // issue #481
			auto connection = pool.Acquire(-1, &why);
			if (!connection) {
				throw IOException("Failed to acquire connection for table loading: " + why);
			}
			try {
				found =
					cache.GetTableMetadata(context, *connection, schema_.name.GetIdentifierName(), name, table_meta);
			} catch (...) {
				pool.Release(std::move(connection));
				throw;
			}
			pool.Release(std::move(connection));
		}

		if (found) {
			table_exists = true;
			loaded_at = table_meta.columns_last_refresh;
			fetched_entry = CreateTableEntry(table_meta, catalog.GetMetadataPool());
		}
	} catch (...) {
		propagated = std::current_exception();
	}

	// Publish results + release the load slot. absent_tables_ is set on
	// confirmed-not-exists; on exception it is NOT set so the next caller
	// retries the fetch.
	//
	// Issue #178 review: publication is epoch-guarded. If an Invalidate()
	// landed after our snapshot, emplacing would resurrect a pre-invalidation
	// entry (and a stale not-exists verdict would poison absent_tables_).
	// On a dirty epoch nothing is persisted; the fetched entry is still handed
	// to THIS caller via out_entry, and the next bind reloads fresh metadata.
	{
		std::unique_lock<std::mutex> lock(entry_mutex_);
		const bool epoch_clean = invalidation_epoch_.load() == epoch_at_start;
		if (epoch_clean && table_exists && fetched_entry) {
			try {
				fetched_entry = PublishEntryLocked(std::move(fetched_entry), loaded_at);
				absent_tables_.erase(name);
			} catch (...) {
				propagated = std::current_exception();	// no memory for the slot; the load slot goes back all the same
			}
		} else if (epoch_clean && !propagated && !table_exists) {
			entries_.erase(name);  // one we knew, dropped on the server since
			absent_tables_[name] = std::chrono::steady_clock::now();
		}
		loads_in_progress_.erase(name);
	}
	load_cv_.notify_all();

	if (propagated) {
		std::rethrow_exception(propagated);
	}
	if (out_entry && fetched_entry) {
		*out_entry = std::move(fetched_entry);
	}
	return table_exists;
}

shared_ptr<MSSQLTableEntry> MSSQLTableSet::PublishEntryLocked(shared_ptr<MSSQLTableEntry> entry,
															  std::chrono::steady_clock::time_point loaded_at) {
	const string name = entry->name.GetIdentifierName();
	auto &pool = schema_.GetMSSQLCatalog().GetMetadataPool();
	auto it = entries_.find(name);
	if (it != entries_.end()) {
		auto live = LiveEntry(it->second);
		if (live) {
			return live;
		}
		entry->oid = it->second.oid;
	}
	EntrySlot slot;
	slot.oid = entry->oid;
	slot.shown = entry->ShownInListing();
	slot.loaded_at = loaded_at;
	slot.counted.Count(pool, sizeof(EntrySlot) + sizeof(string) + mssql::HeapBytes(name) +
								 sizeof(mssql::Kept<MSSQLTableEntry>) + 8 * sizeof(void *));
	slot.entry = make_uniq<mssql::Kept<MSSQLTableEntry>>(pool, entry, entry->MemoryBytes(), loaded_at);
	entries_[name] = std::move(slot);
	return entry;
}

bool MSSQLTableSet::IsLoaded() const {
	return is_fully_loaded_.load();
}

void MSSQLTableSet::Invalidate() {
	std::lock_guard<std::mutex> lock(load_mutex_);
	invalidation_epoch_.fetch_add(1);  // Issue #178: defeats a concurrent Scan's trailing flag publication
	is_fully_loaded_.store(false);
	names_loaded_.store(false);
	// Spec 052 (Option D): just clear entries_. In-flight binders that
	// looked up an entry BEFORE this Invalidate are already anchored in
	// their ClientContext's MSSQLBindAnchors (per the LookupEntry / GetEntry
	// path that auto-anchors). Dropping our shared_ptr here decrements
	// refcount, but the anchor's shared_ptr keeps the underlying entry alive
	// until QueryEnd. New binds resolve fresh metadata (FR-006).
	{
		std::lock_guard<std::mutex> elock(entry_mutex_);
		entries_.clear();
		absent_tables_.clear();
	}
	{
		std::lock_guard<std::mutex> nlock(names_mutex_);
		known_table_names_.clear();
	}
	// Again once the containers are empty. A Scan that read the epoch between the increment
	// above and the clears snapshotted entries still there (its pass A), and its publication,
	// finding the epoch unchanged, set is_fully_loaded_ over the emptied entries_: GetEntry then
	// answered "does not exist" for those tables until the next invalidation (the concurrency
	// lane's sibling-cache scenario, all four readers at once; reproduced with a delay before the
	// clears). The first increment stays for the publications made without load_mutex_ --
	// LoadSingleEntry's and Scan's pass C --, which could otherwise land between the clears and
	// this one with the epoch unchanged and persist what was read before the invalidation.
	invalidation_epoch_.fetch_add(1);
}

void MSSQLTableSet::InvalidateEntry(const string &name) {
	// Mirrors Invalidate()'s lock order (load_mutex_ -> entry_mutex_ -> names_mutex_) but
	// evicts only `name`. Force the (cheap) name list to be re-checked so a CREATE/DROP/RENAME
	// of this table is reflected on next access; every OTHER table's entry (and its cached
	// column metadata) is preserved, so the expensive per-table metadata is not re-fetched.
	std::lock_guard<std::mutex> lock(load_mutex_);
	invalidation_epoch_.fetch_add(1);  // Issue #178: same guard as Invalidate()
	is_fully_loaded_.store(false);
	names_loaded_.store(false);
	{
		std::lock_guard<std::mutex> elock(entry_mutex_);
		entries_.erase(name);
		absent_tables_.erase(name);
	}
	{
		std::lock_guard<std::mutex> nlock(names_mutex_);
		known_table_names_.erase(name);
	}
	invalidation_epoch_.fetch_add(1);  // as in Invalidate(): a Scan that read the epoch before the erase
}

//===----------------------------------------------------------------------===//
// Internal Methods
//===----------------------------------------------------------------------===//

//===----------------------------------------------------------------------===//
// Explicit transaction (issue #380)
//===----------------------------------------------------------------------===//
//
// A metadata load on a POOL connection runs outside the transaction: it cannot
// see a table the transaction created (COPY, mssql_exec) and waits on that
// table's schema lock until mssql_metadata_timeout; with the pool at its limit
// it cannot even get a connection, the pinned one being the transaction's. So
// inside a transaction loads go on the pinned connection -- and, because that
// connection sees uncommitted state, into the transaction's own
// MSSQLTransactionMetadata, never into entries_ or the shared metadata cache
// that every other connection reads.

optional_ptr<CatalogEntry> MSSQLTableSet::GetEntryInTransaction(ClientContext &context, const string &name) {
	auto &catalog = schema_.GetMSSQLCatalog();
	const string schema_name = schema_.name.GetIdentifierName();
	auto &metadata = MSSQLTransaction::Get(context, catalog).Metadata(context);
	auto anchor = [&](const shared_ptr<MSSQLTableEntry> &entry) -> optional_ptr<CatalogEntry> {
		MSSQLBindAnchors::For(context, catalog).AnchorTable(entry);
		if (catalog.Supports(RemoteCapability::EXECUTE_QUERY_NODE)) {
			mssql::NoteResolvedTable(context, catalog, entry);
		}
		return entry.get();
	};

	// 1. What this transaction loaded itself.
	auto own = metadata.FindEntry(schema_name, name);
	if (own) {
		return anchor(own);
	}
	if (metadata.IsAbsent(schema_name, name)) {
		return nullptr;
	}

	// 2. The shared entries -- committed state -- unless this transaction
	//    changed the table: then they describe what it replaced. Not under
	//    mssql_catalog_cache_ttl = -1, which trusts nothing an earlier statement read.
	const bool use_shared = !catalog.MetadataPerStatement() && !metadata.IsChanged(schema_name, name);
	if (use_shared) {
		shared_ptr<MSSQLTableEntry> shared;
		bool known_absent = false;
		bool known = false;	 // it exists, as in GetEntry
		{
			std::lock_guard<std::mutex> lock(entry_mutex_);
			auto it = entries_.find(name);
			if (it != entries_.end()) {
				shared = LiveEntry(it->second);
				known = !shared;
			} else {
				known_absent = KnownAbsentLocked(name);
			}
		}
		if (shared) {
			return anchor(shared);
		}
		if (known_absent || (!known && ListingHolds(is_fully_loaded_))) {
			return nullptr;
		}
		if (!known && ListingHolds(names_loaded_)) {
			std::lock_guard<std::mutex> nlock(names_mutex_);
			if (names_loaded_.load() && known_table_names_.find(name) == known_table_names_.end()) {
				return nullptr;
			}
		}
	}

	// 3. The table filter hides it.
	auto &filter = catalog.GetCatalogFilter();
	if (filter.HasTableFilter() && !filter.MatchesTable(name)) {
		metadata.MarkAbsent(schema_name, name);
		return nullptr;
	}
	catalog.EnsureCacheLoaded(context);

	// 4. The shared METADATA cache: committed state, filled by an autocommit
	//    load, a preload, or what an earlier transaction published at its end
	//    (issue #383) -- served without a round trip. The entry built from it goes
	//    into THIS transaction's layer, not entries_ (review of #386): an
	//    entry built inside a transaction lives and dies with it.
	if (use_shared) {
		MSSQLTableMetadata cached_meta;
		if (catalog.GetMetadataCache().TryGetLoadedTableMetadata(schema_name, name, cached_meta)) {
			auto entry = CreateTableEntry(cached_meta, metadata.Memory());
			if (entry) {
				return anchor(metadata.AddEntry(schema_name, name, std::move(entry)));
			}
		}
	}

	// 5. Load it on the pinned connection, for this transaction only.
	CATALOG_DEBUG(1, "  -> loading '%s.%s' on the transaction's connection", schema_name.c_str(), name.c_str());
	auto connection = ConnectionProvider::GetConnection(context, catalog);
	MSSQLTableMetadata table_meta;
	bool found = false;
	try {
		found = metadata.Cache().GetTableMetadata(context, *connection, schema_name, name, table_meta);
	} catch (...) {
		ConnectionProvider::ReleaseConnection(context, catalog, std::move(connection));
		throw;
	}
	ConnectionProvider::ReleaseConnection(context, catalog, std::move(connection));
	if (!found) {
		metadata.MarkAbsent(schema_name, name);
		return nullptr;
	}
	auto entry = CreateTableEntry(table_meta, metadata.Memory());
	if (!entry) {
		return nullptr;
	}
	return anchor(metadata.AddEntry(schema_name, name, std::move(entry)));
}

void MSSQLTableSet::ScanInTransaction(ClientContext &context, const std::function<void(CatalogEntry &)> &callback) {
	auto &catalog = schema_.GetMSSQLCatalog();
	const string schema_name = schema_.name.GetIdentifierName();
	auto &metadata = MSSQLTransaction::Get(context, catalog).Metadata(context);
	auto &anchors = MSSQLBindAnchors::For(context, catalog);

	// The shared listing, when it is complete and this transaction changed
	// nothing in the schema. Re-checked after the snapshot: an Invalidate
	// racing it may have cleared entries_ half-way, and then the listing is the
	// transaction's own below.
	if (!catalog.MetadataPerStatement() && !metadata.IsSchemaChanged(schema_name) && ListingHolds(is_fully_loaded_)) {
		vector<shared_ptr<MSSQLTableEntry>> snapshot;
		bool dropped = false;
		{
			std::lock_guard<std::mutex> lock(entry_mutex_);
			for (auto &pair : entries_) {
				if (pair.second.shown) {
					snapshot.push_back(LiveEntry(pair.second));
					dropped = dropped || !snapshot.back();
				}
			}
		}
		if (!dropped && is_fully_loaded_.load()) {
			for (auto &entry : snapshot) {
				anchors.AnchorTable(entry);
				callback(*entry);
			}
			return;
		}
	}

	// The transaction's own listing, on its pinned connection.
	catalog.EnsureCacheLoaded(context);
	vector<MSSQLTableMetadata> tables;
	MSSQLMetadataPins pins;	 // none: its cache keeps every column
	bool loaded = false;
	auto connection = ConnectionProvider::GetConnection(context, catalog);
	try {
		metadata.Cache().ListTables(context, *connection, schema_name, pins, loaded,
									[&](const string &, const MSSQLTableMetadata &table_meta) {
										if (table_meta.ShownInListing()) {	// as MSSQLTableSet::Scan
											tables.push_back(table_meta);
										}
									});
	} catch (...) {
		ConnectionProvider::ReleaseConnection(context, catalog, std::move(connection));
		throw;
	}
	ConnectionProvider::ReleaseConnection(context, catalog, std::move(connection));
	for (auto &table_meta : tables) {
		auto entry = metadata.FindEntry(schema_name, table_meta.name);
		if (!entry) {
			shared_ptr<MSSQLTableEntry> created;
			try {
				created = CreateTableEntry(table_meta, metadata.Memory());
			} catch (const OutOfMemoryException &) {
				metadata.Cache().Invalidate();	// as in Scan; the entries stay, for the transaction binds to them
				throw;
			}
			if (!created) {
				continue;
			}
			entry = metadata.AddEntry(schema_name, table_meta.name, std::move(created));
		}
		anchors.AnchorTable(entry);
		callback(*entry);
	}
}

shared_ptr<MSSQLTableEntry> MSSQLTableSet::CreateTableEntry(const MSSQLTableMetadata &metadata,
															const shared_ptr<mssql::MemoryAccount> &account) {
	// An entry is built only from metadata whose columns AND key are loaded
	// (spec 084 D5): a listing can copy a slot another thread's single-table
	// load has emptied and not refilled yet. Every caller treats null as "not
	// here".
	if (metadata.columns_load_state != CacheLoadState::LOADED || !metadata.pk_loaded) {
		return nullptr;
	}
	// Spec 052: make_shared_ptr (DuckDB's shared_ptr wrapper) so the entry is
	// owned via shared_ptr from the moment of construction. Required for
	// enable_shared_from_this to work in MSSQLTableEntry::GetScanFunction's
	// bind-data anchor (shared_from_this()).
	auto entry = make_shared_ptr<MSSQLTableEntry>(schema_.catalog, schema_, metadata);
	entry->CountMemory(account);
	return entry;
}

}  // namespace duckdb
