#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "catalog/mssql_catalog_filter.hpp"
#include "catalog/mssql_column_info.hpp"
#include "catalog/mssql_index_kind.hpp"
#include "catalog/mssql_metadata_pool.hpp"
#include "catalog/mssql_primary_key.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "mssql_counted_bytes.hpp"
#include "tds/tds_connection_pool.hpp"

namespace duckdb {

class ClientContext;

//===----------------------------------------------------------------------===//
// Forward declarations
//===----------------------------------------------------------------------===//

class MSSQLCatalog;

//===----------------------------------------------------------------------===//
// ObjectType - Table or View
//===----------------------------------------------------------------------===//

enum class MSSQLObjectType : uint8_t {
	TABLE = 0,	// 'U' in sys.objects
	VIEW = 1	// 'V' in sys.objects
};

//===----------------------------------------------------------------------===//
// CacheLoadState - Per-level loading state for incremental cache
//===----------------------------------------------------------------------===//

enum class CacheLoadState : uint8_t {
	NOT_LOADED = 0,	 // Never loaded or invalidated
	LOADING = 1,	 // Currently being loaded (by another thread)
	LOADED = 2,		 // Successfully loaded and valid
	STALE = 3		 // TTL expired, needs refresh on next access
};

//===----------------------------------------------------------------------===//
// TableMetadata - Cached table/view metadata
//===----------------------------------------------------------------------===//

//! Spec 102 D6b: what the pool may drop of a table's metadata, all it takes to read it again being one query.
struct MSSQLTableColumns {
	vector<MSSQLColumnInfo> columns;
	mssql::RowIdKeyInfo pk_info;
	mssql::CountedBytes counted;
};
//! Tables' columns held while a query lists them: each schema of a listing is a call of its own, and every one of them
//! would read the whole catalog again were the columns dropped in between (MSSQLBindAnchors, until QueryEnd).
using MSSQLMetadataPins = vector<shared_ptr<MSSQLTableColumns>>;

struct MSSQLTableMetadata {
	string name;  // Table/view name
	//! The object's own name, from the single-table load, which is looked up by the name asked
	//! for (OBJECT_ID, the database's collation). Empty from a listing, whose names are the
	//! server's spelling already.
	string server_name;
	//! False when the single-table load found an object a listing leaves out: OBJECT_ID resolves
	//! any object, a table-valued function included, and the listing takes only user tables and
	//! views (`o.type IN ('U', 'V') AND o.is_ms_shipped = 0`).
	bool listed = true;
	//! Whether a listing would show this table under this name (ShownInListing on the entry).
	bool ShownInListing() const {
		return listed && (server_name.empty() || server_name == name);
	}
	MSSQLObjectType object_type;	  // TABLE or VIEW
	vector<MSSQLColumnInfo> columns;  // Column metadata
	idx_t approx_row_count;			  // Cardinality estimate from sys.partitions

	// Physical shape of the target, from the same aggregated sys.partitions
	// subquery that produces approx_row_count — no extra round trip.
	//
	// The write path needs it: the TABLOCK decision is opposite for a heap and a
	// clustered rowstore index (a heap wants it, a clustered index is serialised
	// by it), and sorted input only pays into a clustered index. A clustered
	// index that is not a primary key is invisible to primary-key discovery,
	// which filters on kc.type = 'PK', so this is the only place the extension
	// learns of one.
	//
	// NOT a bool, deliberately. A clustered COLUMNSTORE index reports index_id 1
	// in sys.partitions exactly as a rowstore one does, and the right TABLOCK
	// answer for it is the opposite — so a `has_clustered_index` flag would be
	// accurate by its name and misleading to its only consumer. The kind comes
	// from sys.indexes.type, which separates them.
	MSSQLIndexKind index_kind = MSSQLIndexKind::HEAP;

	// Is the object partitioned? Spec 071 W1: this replaces a `partition_count`
	// that nothing ever read — it was written here and not even copied into
	// MSSQLTableEntry, while the COUNT(*) producing it is what forced the
	// GROUP BY over sys.partitions that made every metadata query scan
	// sys.sysrowsets. Every comment that referred to the count phrased its
	// meaning as "> 1 marks a partitioned object", which is what this is.
	//
	// Source is sys.indexes.data_space_id against sys.partition_schemes, which
	// seeks (6 logical reads) where sys.partitions cannot seek at all —
	// sysrowsets is clustered on rowsetid and object_id is derived, so a lookup
	// by object_id costs a full scan (3200 reads at 200K tables) whatever form
	// it takes. See specs/071-catalog-metadata-cost/spec.md.
	bool is_partitioned = false;

	// Incremental cache state for columns.
	// Issue #178 (D6): all fields — including these states — are guarded by the
	// cache-wide MSSQLMetadataCache::mutex_; the former per-table load_mutex is gone.
	CacheLoadState columns_load_state = CacheLoadState::NOT_LOADED;
	// Spec 076 W2 / 084 D5: the rowid key, loaded in the same batch as the
	// columns by every load that publishes them -- GetTableMetadata's third
	// result set and the bulk loads' -- so pk_loaded is true whenever
	// columns_load_state is LOADED, and MSSQLTableEntry is born with it.
	mssql::RowIdKeyInfo pk_info;
	bool pk_loaded = false;
	std::chrono::steady_clock::time_point columns_last_refresh;
	//! Spec 102 D6: this object's memory, counted while a cache holds it (MemoryBytes, set by the cache once the table
	//! is loaded). A copy handed out counts nothing.
	mssql::CountedBytes counted;
	//! What it keeps, itself included.
	idx_t MemoryBytes() const;

	//! Spec 102 D6b: in the catalog's shared cache a loaded table's `columns` and `pk_info` are here, for the pool to
	//! drop, and those two members are empty; what the cache hands out has them filled (MSSQLMetadataCache::Read).
	//! Null in a transaction's cache, which drops nothing, and in every copy handed out.
	shared_ptr<mssql::Kept<MSSQLTableColumns>> kept;

	// Default constructor
	MSSQLTableMetadata() : object_type(MSSQLObjectType::TABLE), approx_row_count(0) {}
};

//===----------------------------------------------------------------------===//
// SchemaMetadata - Cached schema metadata
//===----------------------------------------------------------------------===//

struct MSSQLSchemaMetadata {
	string name;									   // Schema name
	unordered_map<string, MSSQLTableMetadata> tables;  // Tables and views in schema

	// Incremental cache state for table list.
	// Issue #178 (D6): guarded by MSSQLMetadataCache::mutex_ (cache-wide); the
	// former per-schema load_mutex is gone — it did NOT exclude readers holding
	// the map mutex, which is exactly the race it pretended to prevent.
	CacheLoadState tables_load_state = CacheLoadState::NOT_LOADED;
	std::chrono::steady_clock::time_point tables_last_refresh;

	// Default constructor
	MSSQLSchemaMetadata() = default;

	// Explicit constructor with name
	explicit MSSQLSchemaMetadata(const string &n) : name(n) {}
};

//===----------------------------------------------------------------------===//
// CacheState - Metadata cache state machine (global cache state)
//===----------------------------------------------------------------------===//

enum class MSSQLCacheState : uint8_t {
	EMPTY = 0,	  // No metadata loaded
	LOADING = 1,  // Currently loading metadata
	LOADED = 2,	  // Metadata loaded and valid
	STALE = 3,	  // TTL expired, needs refresh
	INVALID = 4	  // Invalidated, must refresh before use
};

//===----------------------------------------------------------------------===//
// MSSQLMetadataCache - In-memory cache of schema/table/column metadata
//===----------------------------------------------------------------------===//

// What one bulk load staged before publishing: schema -> table -> metadata.
struct BulkLoadStage {
	MSSQLMetadataPins pins;		  // of every table loaded
	mssql::CountedBytes loading;  // what the rows read so far will keep, until each table counts its own
	unordered_map<string, unordered_map<string, MSSQLTableMetadata>> tables;
	idx_t table_count = 0;
	idx_t column_count = 0;
};

class MSSQLMetadataCache {
public:
	//! `datetime2_read`: the catalog's, fixed at ATTACH (spec 093 D8): the type its datetime2(7)
	//! columns and keys are read as. A cache made without a catalog (tests) reads them as TIMESTAMP_NS.
	//! `geometry_as`: the catalog's, fixed at ATTACH (spec 093 T5): what its geometry / geography
	//! columns are read as; GEOMETRY for a cache made without a catalog.
	explicit MSSQLMetadataCache(int64_t ttl_seconds = 0,
								MSSQLDatetime2Read datetime2_read = MSSQLDatetime2Read::Nanoseconds,
								tds::GeometryAs geometry_as = tds::GeometryAs::Geometry);
	~MSSQLMetadataCache() = default;

	// Non-copyable
	MSSQLMetadataCache(const MSSQLMetadataCache &) = delete;
	MSSQLMetadataCache &operator=(const MSSQLMetadataCache &) = delete;

	//===----------------------------------------------------------------------===//
	// Cache Access (with lazy loading)
	//===----------------------------------------------------------------------===//

	// Get all schema names (triggers lazy loading of schema list)
	vector<string> GetSchemaNames(optional_ptr<ClientContext> context, tds::TdsConnection &connection);

	// Get table metadata: loads schemas (fast) + the table's object row, columns and keys in one batch.
	// Does NOT load all tables in the schema. Returns false if the table doesn't exist.
	//
	// Issue #178 review: copies the metadata into out_meta UNDER the cache mutex.
	// The previous raw-pointer return escaped the lock and was dereferenced by
	// LoadSingleEntry while a concurrent Refresh / LoadAllTableMetadata /
	// TTL-expired reload freed the map node — a residual use-after-free of the
	// same class this cache's single-mutex rework eliminated.
	bool GetTableMetadata(optional_ptr<ClientContext> context, tds::TdsConnection &connection,
						  const string &schema_name, const string &table_name, MSSQLTableMetadata &out_meta);

	//! One table's metadata when the cache holds it -- columns loaded, not
	//! expired -- without a round trip (issue #383). A miss says nothing about
	//! whether the table exists: a table-list verdict would be one autocommit
	//! does not give (it re-queries a name the list lacks), so the transaction
	//! path would refuse a table the same SELECT finds outside it (review of
	//! #386).
	bool TryGetLoadedTableMetadata(const string &schema_name, const string &table_name, MSSQLTableMetadata &out_meta);

	//! Bumped by every invalidation -- a table, a schema, everything, a refresh.
	//! A transaction reads it when it first loads metadata of its own, so that
	//! at its end it can tell whether anything was invalidated since (issue
	//! #383, PublishTableMetadata).
	uint64_t GetInvalidationEpoch() const {
		return invalidation_epoch_.load();
	}
	//! Issue #383, review of #386: put one table's metadata, loaded by a
	//! transaction on its pinned connection, into this (the shared) cache -- no
	//! round trip. Only when nothing was invalidated since `epoch` (a DDL through
	//! this catalog may have forgotten a name the transaction read before it),
	//! the schema is known here, and the cache does not already hold the table.
	//! The row count travels with it: MSSQLCatalogScanCardinality and the
	//! listing's storage info read it, and 0 would plan every later scan
	//! estimate-less (review of #386). It is a count read under the
	//! transaction, as stale as one an autocommit load takes -- refreshed by
	//! invalidation or TTL, like that one. Returns whether it was published.
	bool PublishTableMetadata(const string &schema_name, const MSSQLTableMetadata &meta, uint64_t epoch);
	//! The schema list, when this cache has it loaded (not expired), and when
	//! it was loaded -- a transaction's list, for PublishSchemaNames.
	bool TryGetLoadedSchemaNames(vector<string> &out_names, std::chrono::steady_clock::time_point &out_loaded_at);
	//! The schema list a transaction loaded, published here when this cache
	//! has none (never over a loaded one), under the same epoch rule as
	//! PublishTableMetadata. It marks the shared list LOADED from the
	//! transaction's with no round trip: without it the first autocommit lookup
	//! after COMMIT would read the list from the server again.
	bool PublishSchemaNames(const vector<string> &names, std::chrono::steady_clock::time_point loaded_at,
							uint64_t epoch);

	using TableCallback = std::function<void(const string &, const MSSQLTableMetadata &)>;
	//! A schema's tables, loaded if any is missing, dropped or expired (then the whole catalog in one batch,
	//! LoadAllSchemasMetadataLocked) and given to `callback` as the cache keeps them (Read gives a table's columns)
	//! under the one lock: no other load or drop comes between. `pins` hold every column until the caller lets go.
	//! `loaded`: this call asked the server. Returns when the listing was read from it.
	std::chrono::steady_clock::time_point ListTables(optional_ptr<ClientContext> context,
													 tds::TdsConnection &connection, const string &schema_name,
													 MSSQLMetadataPins &pins, bool &loaded,
													 const TableCallback &callback);
	//! A kept table as it was loaded; false when its columns are not loaded or were dropped: they are read again, as
	//! after an invalidation, and the invalidation epoch does not move, for nothing changed. mutex_ held.
	static bool Read(const MSSQLTableMetadata &kept, MSSQLTableMetadata &out);
	//! Past the TTL.
	bool Expired(std::chrono::steady_clock::time_point loaded_at) const;

	// Check if schema exists (reads cached state only, no lazy loading)
	bool HasSchema(const string &schema_name);

	// Check if table exists (reads cached state only, no lazy loading)
	bool HasTable(const string &schema_name, const string &table_name);

	// T036: Get schema names without connection if already loaded
	// Returns true if schemas are loaded and names were populated, false otherwise
	bool TryGetCachedSchemaNames(vector<string> &out_names);

	//===----------------------------------------------------------------------===//
	// Bulk Catalog Preload (Spec 033: US5)
	//===----------------------------------------------------------------------===//

	// Load all metadata in a single SQL Server round trip
	// @param connection TDS connection to use
	// @param schema_name If non-empty, limit bulk load to this schema only
	// @param schema_count Output: number of schemas loaded
	// @param table_count Output: number of tables loaded
	// @param column_count Output: number of columns loaded
	void BulkLoadAll(optional_ptr<ClientContext> context, tds::TdsConnection &connection, const string &schema_name,
					 idx_t &schema_count, idx_t &table_count, idx_t &column_count);

	//===----------------------------------------------------------------------===//
	// Cache Management
	//===----------------------------------------------------------------------===//

	// Full cache refresh from SQL Server
	void Refresh(optional_ptr<ClientContext> context, tds::TdsConnection &connection, const string &database_collation);

	// Check if cache is expired (TTL > 0 and time exceeded)
	bool IsExpired() const;

	// Check if cache needs loading (empty or stale)
	bool NeedsRefresh() const;

	// Invalidate cache (marks as requiring refresh)
	void Invalidate();

	// Get cache state
	MSSQLCacheState GetState() const;

	// Set catalog filter (applied to schema/table discovery results)
	void SetFilter(const MSSQLCatalogFilter *filter);

	// Get catalog filter
	const MSSQLCatalogFilter *GetFilter() const;

	// Set TTL (0 = manual refresh only, -1 = this cache is not used: MSSQLCatalog::MetadataPerStatement); the one
	// before
	int64_t SetTTL(int64_t ttl_seconds);

	// Get TTL
	int64_t GetTTL() const;

	// Set metadata query timeout in seconds (0 = no timeout)
	void SetMetadataTimeout(int timeout_seconds);

	//! TEST ONLY (issue #317). Make the NEXT metadata query throw once it has
	//! parsed this many rows, so the partial-load path can be reached
	//! deliberately. 0 disables it, and disabled costs nothing: the row callback
	//! is passed through unwrapped.
	void SetTestFailAfterRows(int64_t rows);

	// Get metadata query timeout in milliseconds
	int GetMetadataTimeoutMs() const;

	// Set database default collation
	void SetDatabaseCollation(const string &collation, int32_t code_page);

	//! DmlCapabilities::graph_tables, asked as a metadata query is built -- on a connection, whose open read the
	//! server's version (under lazy validation, or after the plain collation query, not read at ATTACH): sys.columns
	//! has graph_type, and a graph node's / edge's internal columns are left out of its columns (no query may name
	//! them, 13908). Set once, by the catalog that owns the cache, before any load.
	void SetGraphColumnsSource(std::function<bool()> source) {
		graph_columns_source_ = std::move(source);
	}

	//! Spec 102 D6 / D6b: where what the cache keeps is counted. The catalog's shared one gives the instance's pool,
	//! which then holds the columns and keys and may drop them; a transaction's gives its own account, and keeps
	//! them. Set once, before any load; a cache with neither (tests) counts nothing.
	void SetPool(shared_ptr<mssql::MetadataPool> pool) {
		pool_ = pool;
		account_ = std::move(pool);
	}
	void SetAccount(shared_ptr<mssql::MemoryAccount> account) {
		account_ = std::move(account);
	}

	// Spec 084 D1: whether the whole-catalog load may take its row counts from one
	// pass over sys.dm_db_partition_stats. Off on Fabric / Synapse, where the DMV
	// and table variables are unverified. Set once at catalog init.
	void SetRowCountPass(bool allowed) {
		row_count_pass_ = allowed;
	}

	//! Whether a load takes SET LOCK_TIMEOUT 0 (MetadataRequest). Not on Fabric Warehouse or Synapse.
	void SetNoLockWait(bool allowed) {
		no_lock_wait_ = allowed;
	}

	// Get database default collation.
	// Returns by VALUE: a reference would outlive the internal lock and race
	// with Refresh() overwriting the string (issue #178 D6 audit).
	string GetDatabaseCollation() const;

	//===----------------------------------------------------------------------===//
	// Incremental Cache Loading (Lazy Loading)
	//===----------------------------------------------------------------------===//

	// Ensure schema list is loaded (lazy loading with double-checked locking)
	void EnsureSchemasLoaded(optional_ptr<ClientContext> context, tds::TdsConnection &connection);

	//===----------------------------------------------------------------------===//
	// Point Invalidation
	//===----------------------------------------------------------------------===//

	// Invalidate schema's table list (for CREATE/DROP TABLE)
	void InvalidateSchema(const string &schema_name);

	// Invalidate ONLY the schema's table list (existence), keeping every table's cached
	// column metadata. Used by per-table invalidation so a CREATE/DROP is reflected without
	// re-fetching the columns of every other table in the schema. A schema the cache has
	// not listed marks the schema LIST stale instead (it may have been created since).
	void InvalidateSchemaTableList(const string &schema_name);

	// Invalidate table's column metadata (for ALTER TABLE)
	void InvalidateTable(const string &schema_name, const string &table_name);

	// Invalidate all cache (schema list, all tables, all columns)
	void InvalidateAll();

	//===----------------------------------------------------------------------===//
	// Cache State Queries (for testing/debugging)
	//===----------------------------------------------------------------------===//

	// Get schema list load state
	CacheLoadState GetSchemasState() const;

	// Get table list load state for schema
	CacheLoadState GetTablesState(const string &schema_name) const;

	// Iterate all loaded tables, calling callback(schema_name, table_name, approx_row_count)
	void ForEachTable(const std::function<void(const string &, const string &, idx_t)> &callback) const;

	// Get column metadata load state for table
	CacheLoadState GetColumnsState(const string &schema_name, const string &table_name) const;

	//! Issue #412: the names of a schema's tables and views, for DuckDB's "did
	//! you mean" hint on a missing table -- from the schema's loaded table list,
	//! else from the names-only list LoadAllTableNames read (until any
	//! invalidation, or past the TTL). False when neither holds them.
	bool TryGetTableNames(const string &schema_name, vector<string> &out_names);
	//! Issue #412: every schema's table and view names in one query, no columns
	//! -- what the hint needs, where a Scan loads every column of the catalog.
	//! Kept apart from the table lists, which carry row counts and shapes this
	//! query does not read.
	void LoadAllTableNames(optional_ptr<ClientContext> context, tds::TdsConnection &connection);

private:
	//! The body of EnsureSchemasLoaded, for a caller that already holds mutex_. BulkLoadAll holds ONE lock across the
	//! schema list and the load that follows it (review of #377): taken apart, a concurrent invalidation between the
	//! two could clear the list the load then relies on, and bring back the #376 state -- tables published into a list
	//! still marked NOT_LOADED, cleared and reloaded by the next access.
	void EnsureSchemasLoadedLocked(optional_ptr<ClientContext> context, tds::TdsConnection &connection);
	// Spec 084 D1/D5: the objects, their columns and keys in one batch, three result sets,
	// staged (nothing published): every schema, or the one named. Shared by
	// LoadAllSchemasMetadataLocked and BulkLoadAll's per-schema path.
	void LoadObjectsAndColumnsLocked(optional_ptr<ClientContext> context, tds::TdsConnection &connection,
									 const string *one_schema, BulkLoadStage &stage);
	//! Load EVERY schema's tables and columns in one query (spec 071 W2).
	//!
	//! Both the listing path and mssql_preload_catalog() go through here. It costs
	//! one pass over the catalog; asking per schema costs one pass EACH, because
	//! sys.objects filters metadata visibility per object in the database and no
	//! predicate turns that scan into a seek. Break-even is under five schemas.
	//!
	//! Rows arrive UNORDERED and are grouped on object_id in a hash map — dropping
	//! the ORDER BY is what makes the single query possible at all, since sorting
	//! millions of rows is what forced the per-schema loop this replaces.
	void LoadAllSchemasMetadataLocked(optional_ptr<ClientContext> context, tds::TdsConnection &connection,
									  idx_t &schema_count, idx_t &table_count, idx_t &column_count,
									  optional_ptr<MSSQLMetadataPins> pins = nullptr);

	//===----------------------------------------------------------------------===//
	// Internal Loading Methods
	//===----------------------------------------------------------------------===//

	// Load schemas from sys.schemas
	void LoadSchemas(optional_ptr<ClientContext> context, tds::TdsConnection &connection);
	//! Issue #696: the catalog filter's `pattern` as a LIKE / IN on `column` for the server to narrow a listing
	//! with, or empty: when the pattern does not convert, or the database's collation is not known to fold ASCII
	//! case (MSSQLCatalogFilter::CollationFoldsAsciiCase). mutex_ held (database_collation_).
	string NamePrefilterLocked(const string &pattern, const char *column) const;

	// Execute metadata query with configured timeout (metadata_timeout_ms_)
	using MetadataRowCallback = std::function<void(const vector<string> &values)>;
	//! Called before a retried attempt re-runs the query, to discard whatever the
	//! previous attempt's row callback had already accumulated.
	//!
	//! A deadlock-victim (1205) rerun is only safe if the caller's accumulation
	//! can be taken back to its pre-query state; without that, a query that died
	//! after delivering rows had to be fatal, because rerunning it appended the
	//! same rows twice ("Column with name x already exists!"). Passing this makes
	//! the mid-stream case recoverable — and passing it is how a call site states
	//! that it has thought about restartability. Every call site supplies one,
	//! including the ones whose accumulation is already idempotent, which say so.
	using MetadataResetCallback = std::function<void()>;
	void ExecuteMetadataQuery(optional_ptr<ClientContext> context, tds::TdsConnection &connection,
							  const tds::Request &sql, MetadataRowCallback callback, MetadataResetCallback reset);
	//! The same for a batch of several statements: the callback gets the
	//! ordinal of the result set a row came from (spec 076 W2 sends the table
	//! metadata and the primary key as one batch; three result sets since spec 084).
	using MetadataSetRowCallback = std::function<void(idx_t result_set, const vector<string> &values)>;
	void ExecuteMetadataQuerySets(optional_ptr<ClientContext> context, tds::TdsConnection &connection,
								  const tds::Request &sql, MetadataSetRowCallback callback,
								  MetadataResetCallback reset);

	//===----------------------------------------------------------------------===//
	// Member Variables
	//===----------------------------------------------------------------------===//

	// Issue #178 (D6): ONE cache-wide mutex. It guards state_, schemas_ (the map
	// AND everything reachable through it: tables, columns, load states),
	// last_refresh_, database_collation_, schemas_load_state_ and
	// schemas_last_refresh_. The previous split (`mutex_` for "global ops",
	// `schemas_mutex_` for the map) had Refresh() freeing the whole map under
	// one mutex while every reader iterated it under the other — a TSan-confirmed
	// use-after-free. Loads intentionally hold this mutex across their SQL round
	// trip so partial state is never visible; that also serialises concurrent
	// metadata loads (correctness over parallel-load throughput).
	mutable std::mutex mutex_;
	std::atomic<uint64_t> invalidation_epoch_{0};
	//! THE cache-hit test for one table: columns loaded and not expired. One
	//! definition, read by GetTableMetadata, TryGetLoadedTableMetadata and
	//! PublishTableMetadata (review of #386: three copies of "fresh"). mutex_
	//! held.
	bool IsColumnsFreshLocked(const MSSQLTableMetadata &table) const;
	//! Spec 102 D6 / D6b: a loaded table about to be kept, not in schemas_ yet, for the memory may be refused: its
	//! columns and key given to the pool, what stays counted. The pin, when asked for, keeps the columns in use.
	void Keep(MSSQLTableMetadata &table, optional_ptr<MSSQLMetadataPins> pins = nullptr);
	//! Whether a schema's listing and every column of it are here and current, the columns pinned.
	bool HasAllTablesLocked(const MSSQLSchemaMetadata &schema, MSSQLMetadataPins &pins);
	shared_ptr<mssql::MetadataPool> pool_;				  // SetPool; set once at catalog init
	shared_ptr<mssql::MemoryAccount> account_;			  // SetPool / SetAccount
	MSSQLCacheState state_;								  // Current cache state (backward compat)
	bool row_count_pass_ = true;						  // SetRowCountPass; set once at catalog init
	bool no_lock_wait_ = false;							  // SetNoLockWait; set once at catalog init
	const MSSQLCatalogFilter *filter_ = nullptr;		  // Set once at catalog init, before any concurrency
	unordered_map<string, MSSQLSchemaMetadata> schemas_;  // Cached schemas
	std::chrono::steady_clock::time_point last_refresh_;  // Last refresh timestamp (backward compat)
	int32_t database_code_page_ = 0;			  // COLLATIONPROPERTY(database collation, 'CodePage'), issue #361
	string database_collation_;					  // Database default collation
	const MSSQLDatetime2Read datetime2_read_;	  // The catalog's, fixed at ATTACH (spec 093 D8)
	const tds::GeometryAs geometry_as_;			  // The catalog's, fixed at ATTACH (spec 093 T5)
	std::function<bool()> graph_columns_source_;  // SetGraphColumnsSource
	bool GraphColumns() const {
		return graph_columns_source_ && graph_columns_source_();
	}

	// Atomics, NOT guarded by mutex_ (issue #178 D4): written by EnsureCacheLoaded
	// on every catalog lookup while loaders concurrently read them mid-query
	// (ExecuteMetadataQuery runs WITH mutex_ held, so these must be lock-free).
	std::atomic<int64_t> ttl_seconds_;	// Cache TTL (0 = manual only, -1 = see SetTTL)

public:
	int64_t GetTTLSeconds() const {
		return ttl_seconds_.load();
	}

private:
	std::atomic<int> metadata_timeout_ms_;			// Metadata query timeout in ms (default 5 min)
	std::atomic<int64_t> test_fail_after_rows_{0};	// TEST ONLY, issue #317

	// Incremental cache state for schema list (catalog-level) — guarded by mutex_
	CacheLoadState schemas_load_state_ = CacheLoadState::NOT_LOADED;
	std::chrono::steady_clock::time_point schemas_last_refresh_;

	// Issue #412: LoadAllTableNames' answer, valid while invalidation_epoch_ is
	// table_names_epoch_ (any invalidation ends it) -- guarded by mutex_.
	unordered_map<string, vector<string>> table_names_;
	mssql::CountedBytes table_names_counted_;  // spec 102 D6
	bool table_names_loaded_ = false;
	uint64_t table_names_epoch_ = 0;
	std::chrono::steady_clock::time_point table_names_loaded_at_;
};

}  // namespace duckdb
