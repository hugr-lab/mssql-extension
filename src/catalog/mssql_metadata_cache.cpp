#include "catalog/mssql_metadata_cache.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <unordered_set>
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "query/mssql_simple_query.hpp"
#include "query/mssql_sql_params.hpp"

// Debug logging for metadata cache operations
static int GetMetadataCacheDebugLevel() {
	static const int level = []() {
		const char *env = std::getenv("MSSQL_DEBUG");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

#define CACHE_DEBUG(lvl, fmt, ...)                                     \
	do {                                                               \
		if (GetMetadataCacheDebugLevel() >= lvl)                       \
			fprintf(stderr, "[MSSQL CACHE] " fmt "\n", ##__VA_ARGS__); \
	} while (0)

namespace duckdb {

//===----------------------------------------------------------------------===//
// SQL Queries for Metadata Discovery
//===----------------------------------------------------------------------===//

// PHYSICAL SHAPE COMES FROM sys.indexes, NOT sys.partitions (spec 071 W1).
//
// Every query below used to carry one pre-aggregated sys.partitions subquery that
// produced approx_rows, index_type and partition_count together. It was there for
// a real reason — sys.partitions holds one row PER PARTITION, so joining it raw
// multiplied every object and every column by the partition count, which is issue
// #85 ("Column with name <x> already exists!") — but the aggregate it was replaced
// with turned out to be the single most expensive thing in the catalog layer.
//
// sys.partitions reads sys.sysrowsets, which is clustered on rowsetid; object_id
// is derived and has no index. Measured on a 200,000-table catalog, a lookup BY
// object_id costs:
//
//     sys.partitions              sysrowsets   3200 logical reads (2 scans)
//     sys.dm_db_partition_stats   sysrowsets   1600 logical reads (1 scan)
//     sys.indexes                 sysidxstats     6 logical reads (SEEK)
//
// So the row count is O(catalog) however it is asked for and the index shape is
// O(1); they had no business sharing a subquery. Worse, what forced the GROUP BY
// was COUNT(*) AS partition_count — a value nothing in the tree ever read.
//
// The shape now comes from sys.indexes (seekable; a LEFT JOIN on index 0/1, not
// hypothetical, since spec 084), with "is this partitioned" answered by
// sys.partition_schemes rather than by counting partitions. index_id IN (0, 1) still selects the heap (0) or the
// clustered index (1); a table has exactly one of the two.
//
// Row counts come from OBJECTPROPERTYEX(object_id, 'Cardinality'), which answers
// out of object metadata and needs neither sys.partitions nor statistics to
// exist on the table. Measured against sys.partitions on the same objects it
// agrees exactly, including 0 for an empty table and NULL (-> 0) for a VIEW,
// which is the value the catalog already carried for a view. What it costs
// depends on the catalog: spec 071 measured 3 logical reads a call (84 ms for
// every count in the database) on tables without keys in one schema; spec 084
// measured ~110 a call (23 s for 200k objects) on tables with keys and
// constraints in 100 schemas. So it is called once per OBJECT, never per column
// row, and the whole-catalog load takes its counts from one pass over
// sys.dm_db_partition_stats instead (BuildBulkMetadataBatch).
//
// Issue #752: OBJECTPROPERTYEX(..., 'Cardinality') is asked of a table only. On SQL Server 2012 SP4 the call ends
// the session for any view (severity 20, "the session is in the kill state"), and of a plain view the versions that
// answer it give NULL. An indexed view's count comes from its clustered index's partitions, the same number
// (measured on 2022: 37 = 37); the subquery runs for that row alone (a table's lookup reads no sysrowsets). A plain
// view keeps 0. ROW_COUNT_EXPRESSION is that, over `o` (sys.objects) and `i` (its index 0 / 1, LEFT JOINed).
//
// Dropping the count instead was tried and rejected: it is what gives the
// planner its cardinality (MSSQLCatalogScanCardinality reads the catalog's copy
// first), and scan_cardinality.test catches its loss. sys.sysindexes is equally
// cheap and was rejected as deprecated; sys.dm_db_stats_properties is cheap but
// returns nothing for a table with no statistics — which is exactly a table this
// extension has just created by CTAS or COPY.
//
// See specs/071-catalog-metadata-cost/spec.md.

// Query to discover all user schemas (including empty ones)
// Excludes system schemas: INFORMATION_SCHEMA (3), sys (4), and other built-in schemas
// Note: ORDER BY is appended dynamically after optional filter clauses
static const char *SCHEMA_DISCOVERY_SQL = R"(
SELECT s.name AS schema_name
FROM sys.schemas s
WHERE s.schema_id NOT IN (3, 4)
  AND s.principal_id != 0
  AND s.name NOT IN ('guest', 'INFORMATION_SCHEMA', 'sys', 'db_owner', 'db_accessadmin',
                     'db_securityadmin', 'db_ddladmin', 'db_backupoperator', 'db_datareader',
                     'db_datawriter', 'db_denydatareader', 'db_denydatawriter'))";

// Issue #412: the names of every schema's tables and views, nothing else -- for
// DuckDB's "did you mean" hint, which reads entry names only.
//
// The schema's name by a join, not SCHEMA_NAME() per object: the query passes
// over every object in the database, and the per-row call is most of its CPU
// (measured on 200k objects in 100 schemas: 680-700 ms -> 297 ms; the result
// is identical, compared row by row on 7.5k objects).
static const char *TABLE_NAMES_SQL = R"(
SELECT s.name AS schema_name, o.name AS object_name
FROM sys.objects o
INNER JOIN sys.schemas s ON s.schema_id = o.schema_id
WHERE o.type IN ('U', 'V')
  AND o.is_ms_shipped = 0)";

// Single-table metadata, first statement of the batch: the OBJECT row -- type,
// row count, physical shape -- for ONE table. Its columns are the second
// statement (ColumnDiscoverySql) and its keys the third.
//
// Spec 084 F2/F5: the row count used to sit in the same SELECT list as the
// columns, and the server ran OBJECTPROPERTYEX once per COLUMN row, ~110 logical
// reads a call on a catalog with keys and constraints: 1.86 ms / 986 reads for
// one table of a 200k-object catalog, against 0.18 + 0.21 ms / 42 + 8 reads as
// two statements.
#define ROW_COUNT_EXPRESSION                                                                      \
	"CAST(CASE WHEN o.type = 'U' THEN ISNULL(OBJECTPROPERTYEX(o.object_id, 'Cardinality'), 0) "   \
	"WHEN o.type = 'V' AND i.index_id = 1 THEN ISNULL((SELECT SUM(p.rows) FROM sys.partitions p " \
	"WHERE p.object_id = o.object_id AND p.index_id = 1), 0) ELSE 0 END AS BIGINT)"

static const char *SINGLE_TABLE_OBJECT_SQL_TEMPLATE = R"(
SELECT
    o.type AS object_type,
    )" ROW_COUNT_EXPRESSION R"( AS approx_rows,
    ISNULL(i.type, 0) AS index_type,
    CASE WHEN ps.data_space_id IS NULL THEN 0 ELSE 1 END AS is_partitioned,
    o.name AS object_name,
    o.is_ms_shipped
FROM sys.objects o
LEFT JOIN sys.indexes i ON i.object_id = o.object_id AND i.index_id IN (0, 1) AND i.is_hypothetical = 0
LEFT JOIN sys.partition_schemes ps ON ps.data_space_id = i.data_space_id
WHERE o.object_id = OBJECT_ID(QUOTENAME(@s) + N'.' + QUOTENAME(@t))
)";

// The bulk loads (spec 071 W2, spec 084 D1/D5): one batch, three result sets --
// the OBJECTS (one row each: object_id, schema, name, type, row count, shape)
// and their COLUMNS (object_id, then the column fields) -- grouped on object_id
// client-side. Two things this shape is for:
// - the row count is computed once per object. Beside the columns, the server
//   ran OBJECTPROPERTYEX once per COLUMN row: a schema of 2,000 tables in a
//   200k-object catalog took 1.8 s, the whole catalog 170 s;
// - the object fields are not repeated on every column row.
// No ORDER BY: rows are grouped by object_id in a hash map and each table's
// columns sorted by column_id before publishing (sorting millions of rows on
// the server overran the memory grant -- the reason the per-schema loop
// existed, spec 071 W2).
//
// `scope` is appended to all three statements' WHERE: the one schema
// (`s.schema_id = SCHEMA_ID(@s)`, not a per-object SCHEMA_NAME(), spec 084 F3)
// and the LIKE forms of schema_filter / table_filter.
//
// `rc_pass`: the row counts of the whole catalog from ONE pass over
// sys.dm_db_partition_stats into @rc (4.3 s at 200k objects against 23 s of
// per-object OBJECTPROPERTYEX, ~110 logical reads a call on a catalog with keys
// and constraints). Only for a whole-catalog load the server does not narrow
// -- the pass covers the whole database whatever the filters say -- and only
// where it is allowed (not Fabric / Synapse). The DMV needs VIEW DATABASE
// STATE, which OBJECTPROPERTYEX does not: without it, or on any error, @rc
// stays empty and every object takes ROW_COUNT_EXPRESSION, so a
// db_datareader-only login keeps its catalog. A plain view has no partition rows and takes it too (0); an
// indexed view's count agrees either way (measured), a memory-optimized table has no
// index 0/1 row and reads 0 from OBJECTPROPERTYEX as it always did. A deadlock
// victim (1205) and a held lock (1222, MetadataRequest) are rethrown, for
// RunMetadataQuerySets to rerun the batch.
static const char *BULK_SCHEMA_EXCLUSIONS = R"(s.schema_id NOT IN (3, 4)
  AND s.principal_id != 0
  AND s.name NOT IN ('guest', 'INFORMATION_SCHEMA', 'sys', 'db_owner', 'db_accessadmin',
                     'db_securityadmin', 'db_ddladmin', 'db_backupoperator', 'db_datareader',
                     'db_datawriter', 'db_denydatareader', 'db_denydatawriter')
  AND o.type IN ('U', 'V')
  AND o.is_ms_shipped = 0)";

// A graph node's / edge's internal columns -- graph_id, from / to id and object id (graph_type 1, 3, 4, 6, 7) -- which
// no query may name (13908, "Cannot access internal graph column"): left out, as SELECT * leaves them. Its $node_id /
// $edge_id / $from_id / $to_id (2, 5, 8), the JSON the server computes from them, stay. Only where sys.columns has
// graph_type (DmlCapabilities::graph_tables).
static const char *GRAPH_INTERNAL_COLUMNS_FILTER =
	"\n  AND (c.graph_type IS NULL OR c.graph_type NOT IN (1, 3, 4, 6, 7))";

static string BuildBulkMetadataBatch(const string &scope, bool rc_pass, bool graph_columns) {
	string batch;
	string row_count = ROW_COUNT_EXPRESSION;  // issue #752: OBJECTPROPERTYEX of a table only
	string rc_join;
	if (rc_pass) {
		batch += R"(DECLARE @rc TABLE (object_id int PRIMARY KEY, rows_ bigint);
IF HAS_PERMS_BY_NAME(DB_NAME(), 'DATABASE', 'VIEW DATABASE STATE') = 1
BEGIN TRY
    INSERT INTO @rc (object_id, rows_)
    SELECT ps.object_id, SUM(ps.row_count)
    FROM sys.dm_db_partition_stats ps
    WHERE ps.index_id IN (0, 1)
    GROUP BY ps.object_id;
END TRY
BEGIN CATCH
    IF ERROR_NUMBER() IN (1205, 1222) THROW;
END CATCH;
)";
		row_count = "CASE WHEN rc.object_id IS NOT NULL THEN rc.rows_ ELSE " + row_count + " END";
		rc_join = "LEFT JOIN @rc rc ON rc.object_id = o.object_id\n";
	}
	batch += "SELECT o.object_id, s.name AS schema_name, o.name AS object_name, o.type AS object_type,\n    " +
			 row_count +
			 " AS approx_rows,\n"
			 "    ISNULL(i.type, 0) AS index_type,\n"
			 "    CASE WHEN ps.data_space_id IS NULL THEN 0 ELSE 1 END AS is_partitioned\n"
			 "FROM sys.schemas s\n"
			 "INNER JOIN sys.objects o ON o.schema_id = s.schema_id\n" +
			 rc_join +
			 "LEFT JOIN sys.indexes i ON i.object_id = o.object_id AND i.index_id IN (0, 1) AND i.is_hypothetical = 0\n"
			 "LEFT JOIN sys.partition_schemes ps ON ps.data_space_id = i.data_space_id\n"
			 "WHERE " +
			 string(BULK_SCHEMA_EXCLUSIONS) + scope + ";\n";
	batch += R"(SELECT c.object_id,
    c.name AS column_name,
    c.column_id,
    CASE WHEN c.user_type_id = 255 THEN N'vector' ELSE ISNULL(TYPE_NAME(c.system_type_id), TYPE_NAME(c.user_type_id)) END AS type_name,
    c.max_length,
    c.precision,
    c.scale,
    c.is_nullable,
    ISNULL(c.collation_name, '') AS collation_name,
    c.is_identity,
    CAST(COLLATIONPROPERTY(c.collation_name, 'CodePage') AS INT) AS code_page
FROM sys.schemas s
INNER JOIN sys.objects o ON o.schema_id = s.schema_id
INNER JOIN sys.columns c ON c.object_id = o.object_id
WHERE )" + string(BULK_SCHEMA_EXCLUSIONS) +
			 scope + (graph_columns ? GRAPH_INTERNAL_COLUMNS_FILTER : "") + ";\n";
	// Spec 084 D5: every object's usable unique keys, so a table a bulk load
	// published carries its rowid key (pk_loaded) and a transaction does not
	// discover it again per table on the pinned connection (measured: 22 key
	// queries over 15 transactions after a preload, 2 without). 3.1-3.4 s over a
	// 200k-object catalog, 57 ms for one schema of 2,000.
	batch += mssql::RowIdKeyInfo::BulkDiscoverySql(
		"FROM sys.schemas s\n"
		"INNER JOIN sys.objects o ON o.schema_id = s.schema_id\n"
		"INNER JOIN sys.indexes i ON i.object_id = o.object_id",
		string(BULK_SCHEMA_EXCLUSIONS) + scope);
	return batch;
}

// Query to discover columns in a table/view
// Note: ISNULL is used for collation_name to avoid NBCROW parsing issues with NULL values
static string ColumnDiscoverySql(bool graph_columns) {
	return string(R"(
SELECT
    c.name AS column_name,
    c.column_id,
    CASE WHEN c.user_type_id = 255 THEN N'vector' ELSE ISNULL(TYPE_NAME(c.system_type_id), TYPE_NAME(c.user_type_id)) END AS type_name,
    c.max_length,
    c.precision,
    c.scale,
    c.is_nullable,
    ISNULL(c.collation_name, '') AS collation_name,
    c.is_identity,
    CAST(COLLATIONPROPERTY(c.collation_name, 'CodePage') AS INT) AS code_page
FROM sys.columns c
WHERE c.object_id = OBJECT_ID(QUOTENAME(@s) + N'.' + QUOTENAME(@t)))") +
		   (graph_columns ? GRAPH_INTERNAL_COLUMNS_FILTER : "") + R"(
ORDER BY c.column_id
)";
}

// COLLATIONPROPERTY(name, 'CodePage') as the server sends it: an int, NULL for a
// non-text column (and for a collation the server has no page for, which
// then declares as nvarchar — the safe side).
static int32_t ParseCodePage(const vector<string> &values, idx_t idx) {
	if (values.size() <= idx || values[idx].empty()) {
		return 0;
	}
	try {
		return static_cast<int32_t>(std::stoi(values[idx]));
	} catch (...) {
		return 0;
	}
}

// A bit column as the simple-query layer renders it.
static bool FlagIsSet(const string &value) {
	return value == "1" || value == "true" || value == "True";
}

// One column out of a metadata row: column_name, column_id, type_name,
// max_length, precision, scale, is_nullable, collation_name at values[base] ..
// values[base + 7], and is_identity / code_page where the query puts them (the
// bulk queries carry the table's shape between collation_name and is_identity).
static MSSQLColumnInfo ColumnFromRow(const string &table, const vector<string> &values, idx_t base, idx_t identity_idx,
									 idx_t code_page_idx, const string &database_collation, int32_t database_code_page,
									 MSSQLDatetime2Read datetime2_read, tds::GeometryAs geometry_as) {
	int32_t col_id = 0;
	try {
		col_id = static_cast<int32_t>(std::stoi(values[base + 1]));
	} catch (...) {
	}
	int16_t max_len = 0;
	try {
		max_len = static_cast<int16_t>(std::stoi(values[base + 3]));
	} catch (...) {
	}
	int32_t precision = 0;
	try {
		precision = std::stoi(values[base + 4]);
	} catch (...) {
	}
	int32_t scale = 0;
	try {
		scale = std::stoi(values[base + 5]);
	} catch (...) {
	}
	MSSQLColumnInfo::RequireDecimalShape(values[base + 2], precision, scale, values[base], table);
	const uint8_t prec = static_cast<uint8_t>(precision);
	const uint8_t scl = static_cast<uint8_t>(scale);
	MSSQLColumnInfo col_info(values[base], col_id, values[base + 2], max_len, prec, scl, FlagIsSet(values[base + 6]),
							 values[base + 7], database_collation, datetime2_read, geometry_as);
	// sys.columns.is_identity (spec 062 W4, issue #327): what the INSERT planner
	// needs to keep an explicit identity value on the statement path.
	col_info.is_identity = values.size() > identity_idx && FlagIsSet(values[identity_idx]);
	// COLLATIONPROPERTY(collation_name, 'CodePage') (issue #361): the page a
	// varchar parameter is converted to; 0 when the server cannot say.
	col_info.code_page = ParseCodePage(values, code_page_idx);
	col_info.database_code_page = database_code_page;
	return col_info;
}

//===----------------------------------------------------------------------===//
// Physical shape of the object, parsed out of the correlated sys.indexes lookup.
// index_type and is_partitioned sit after the per-column fields in every
// SELECT list (is_identity follows them since spec 062 W4), so each caller
// passes their own indices.
//
// The two values are parsed into locals and published together: a malformed
// is_partitioned must not discard an index_type that parsed fine.
//===----------------------------------------------------------------------===//

static void ParseTableShape(const vector<string> &values, idx_t index_type_idx, idx_t is_partitioned_idx,
							MSSQLTableMetadata &table_meta) {
	const MSSQLIndexKind kind = MSSQLIndexKindFromSysIndexesType(values[index_type_idx]);
	// The server sends the CASE result, so anything but "1" is "not partitioned"
	// — including a value that is missing or unparseable, which is the honest
	// answer when the shape lookup produced nothing.
	const bool partitioned = values[is_partitioned_idx] == "1";
	table_meta.index_kind = kind;
	table_meta.is_partitioned = partitioned;
}

//===----------------------------------------------------------------------===//
// TTL Helper
//===----------------------------------------------------------------------===//

static bool IsTTLExpired(const std::chrono::steady_clock::time_point &last_refresh, int64_t ttl_seconds) {
	if (ttl_seconds <= 0) {
		return false;  // TTL disabled
	}
	auto now = std::chrono::steady_clock::now();
	auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - last_refresh).count();
	return elapsed >= ttl_seconds;
}

//===----------------------------------------------------------------------===//
// Helper: Execute metadata query using MSSQLSimpleQuery
//===----------------------------------------------------------------------===//

using MetadataRowCallback = std::function<void(const vector<string> &values)>;

using MetadataSetRowCallback = std::function<void(idx_t result_set, const vector<string> &values)>;

static void RunMetadataQuerySets(optional_ptr<ClientContext> context, tds::TdsConnection &connection,
								 const tds::Request &sql, MetadataSetRowCallback callback, int timeout_ms,
								 const std::function<void()> &reset);

// What a metadata load sends: `SET LOCK_TIMEOUT 0` inside sp_executesql, where the SET ends with
// the call (measured: 0 inside, -1 after, whichever way the load ends). A load that never queues
// for a lock cannot be in a deadlock cycle, so it cannot be the victim that rolls back the user's
// transaction, nor make another session's DROP one. On a row another session's uncommitted DDL
// holds it gets 1222, which ends the statement and leaves the transaction (measured: XACT_STATE 1),
// holds nothing while it is away, and RunMetadataQuerySets reads again. Measured over 3 interleaved
// runs of the suite on 12 workers: 63 deadlocks waiting, 0 this way.
//
// The other way not to wait, READ UNCOMMITTED, is not one (measured): it shows a table another
// session has not committed, hides a live one that session has not finished dropping, and for a
// login with only db_datareader it waits all the same. LOCK_TIMEOUT needs no permission.
//
// Off on Fabric Warehouse and Synapse (`no_lock_wait`), unverified there.
// A retry's pause, in slices that ask whether the statement was interrupted (Ctrl-C), as
// ExecuteDmlBatch waits: at mssql_metadata_timeout = 0 the lock retry has no end of its own,
// and only the user ends it (review of #539). Without a context -- a schema lookup DuckDB
// makes with none -- it is a plain sleep.
static void PauseUnlessInterrupted(optional_ptr<ClientContext> context, int ms) {
	constexpr int SLICE_MS = 50;
	for (int waited = 0; waited < ms; waited += SLICE_MS) {
		if (context && context->IsInterrupted()) {
			throw InterruptException();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(std::min(SLICE_MS, ms - waited)));
	}
	if (context && context->IsInterrupted()) {
		throw InterruptException();
	}
}

static tds::Request MetadataRequest(bool no_lock_wait, const string &statement, const string &declarations = string(),
									const std::vector<std::pair<std::string, std::string>> &values = {}) {
	if (no_lock_wait) {
		return mssql::BuildExecuteSqlRequest("SET LOCK_TIMEOUT 0;\n" + statement, declarations, values);
	}
	return declarations.empty() ? tds::Request(statement)
								: mssql::BuildExecuteSqlRequest(statement, declarations, values);
}

static void RunMetadataQuery(optional_ptr<ClientContext> context, tds::TdsConnection &connection,
							 const tds::Request &sql, MetadataRowCallback callback, int timeout_ms,
							 const std::function<void()> &reset) {
	RunMetadataQuerySets(
		context, connection, sql, [&callback](idx_t, const vector<string> &values) { callback(values); }, timeout_ms,
		reset);
}

static void RunMetadataQuerySets(optional_ptr<ClientContext> context, tds::TdsConnection &connection,
								 const tds::Request &sql, MetadataSetRowCallback callback, int timeout_ms,
								 const std::function<void()> &reset) {
	// Log the query being executed (truncated for readability)
	CACHE_DEBUG(1, "RunMetadataQuery: timeout=%dms, sql=%.120s%s", timeout_ms, sql.sql.c_str(),
				sql.sql.size() > 120 ? "..." : "");

	// Deadlock victim (server error 1205) is retried: metadata queries are pure
	// reads and the server's own message says "Rerun the transaction". DuckDB
	// 2.0's higher scan/sink parallelism overlaps a test's DDL (Sch-M) with
	// catalog loads on sibling pooled connections often enough to make 1205 a
	// per-run event (PR #267 review).
	//
	// The rerun used to be allowed ONLY before the first row, because after it
	// the callback holds state a second pass would duplicate ("Column with name
	// x already exists!"). That guard made the retry useless exactly where 1205
	// actually lands: the bulk catalog query streams one row per COLUMN of every
	// table, so by the time two sessions collide it has almost always delivered
	// rows. `reset` closes that — the caller undoes its partial accumulation and
	// the query is re-run from the top.
	//
	// The cycle is between our multi-table catalog join (holding a key in
	// sys.sysschobjs, wanting sys.sysrowsets) and a concurrent DROP TABLE holding
	// the reverse. MetadataRequest keeps a load out of it, where the server takes
	// LOCK_TIMEOUT; this makes losing the race recoverable where it does not.
	//
	// Not in a transaction: 1205 has rolled it back on the server, so a rerun
	// carries a dead descriptor and answers "The server failed to resume the
	// transaction", which names neither the deadlock nor the rollback.
	//
	// 1222 (MetadataRequest) is the same wait, spent outside the lock: read again
	// until mssql_metadata_timeout, 0 meaning as long as it takes, which Ctrl-C ends
	// (PauseUnlessInterrupted). The rerun is why every caller passes `reset`. What it gives up: the server's deadlock
	// monitor sees no cycle through a load, so where the load's own transaction holds what the other session needs --
	// two transactions with uncommitted DDL, each listing the catalog -- neither gets a victim, and both wait out the
	// timeout and fail. A cycle used to end in seconds, by rolling one of them back. A CTAS, DDL or a table's first
	// read needs no listing (concurrent_ctas_ddl_transactions.test).
	const bool in_transaction = connection.HasTransactionDescriptor();
	constexpr int MAX_ATTEMPTS = 6;
	constexpr int MIN_LOCK_RETRY_MS = 20;
	constexpr int MAX_LOCK_RETRY_MS = 500;
	int lock_retry_ms = MIN_LOCK_RETRY_MS;
	auto start = std::chrono::steady_clock::now();
	for (int attempt = 1;; attempt++) {
		idx_t rows_delivered = 0;
		std::exception_ptr failed;
		auto result = MSSQLSimpleQuery::ExecuteWithSetCallback(
			connection, sql,
			[&callback, &rows_delivered, &failed](idx_t result_set, const std::vector<std::string> &row) {
				// Convert std::vector to duckdb::vector
				vector<string> duckdb_row;
				duckdb_row.reserve(row.size());
				for (const auto &val : row) {
					duckdb_row.push_back(val);
				}
				rows_delivered++;
				// Thrown out of here it would leave the response half read, and with it a transaction's pinned
				// connection unusable: the query is cancelled and the error thrown after.
				try {
					callback(result_set, duckdb_row);
				} catch (...) {
					failed = std::current_exception();
					return false;
				}
				return true;  // continue processing
			},
			timeout_ms);
		if (failed) {
			std::rethrow_exception(failed);
		}

		auto elapsed =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();

		if (!result.HasError()) {
			CACHE_DEBUG(1, "RunMetadataQuery: completed in %lldms", (long long)elapsed);
			return;
		}
		if (result.error_number == 1222) {
			if (rows_delivered > 0 && !reset) {
				throw IOException(
					"Metadata query failed: the catalog is locked by another session's uncommitted "
					"schema change, and this load cannot be read again from the start");
			}
			if (timeout_ms > 0 && elapsed >= timeout_ms) {
				throw IOException(
					"Metadata query failed: the catalog stayed locked by another session's uncommitted "
					"schema change for %lld ms (mssql_metadata_timeout)",
					(long long)elapsed);
			}
			if (rows_delivered > 0) {
				reset();
			}
			PauseUnlessInterrupted(context, lock_retry_ms);
			lock_retry_ms = std::min(lock_retry_ms * 2, MAX_LOCK_RETRY_MS);
			attempt--;	// MAX_ATTEMPTS counts deadlocks
			continue;
		}
		if (result.error_number == 1205 && in_transaction) {
			throw IOException("Metadata query failed: %s The server has rolled the open transaction back.",
							  result.error_message);
		}
		if (result.error_number == 1205 && attempt < MAX_ATTEMPTS && (rows_delivered == 0 || reset)) {
			CACHE_DEBUG(1, "RunMetadataQuery: deadlock victim (1205) after %llu row(s), attempt %d/%d — rerunning",
						(unsigned long long)rows_delivered, attempt, MAX_ATTEMPTS);
			if (rows_delivered > 0) {
				reset();
			}
			PauseUnlessInterrupted(context, 150 * attempt);
			continue;
		}
		CACHE_DEBUG(1, "RunMetadataQuery: FAILED after %lldms — %s", (long long)elapsed, result.error_message.c_str());
		throw IOException("Metadata query failed: %s", result.error_message);
	}
}

//===----------------------------------------------------------------------===//
// Constructor
//===----------------------------------------------------------------------===//

MSSQLMetadataCache::MSSQLMetadataCache(int64_t ttl_seconds, MSSQLDatetime2Read datetime2_read,
									   tds::GeometryAs geometry_as)
	: state_(MSSQLCacheState::EMPTY),
	  datetime2_read_(datetime2_read),
	  geometry_as_(geometry_as),
	  ttl_seconds_(ttl_seconds),
	  // Pre-ATTACH placeholder only: EnsureCacheLoaded / RefreshCache overwrite
	  // this from the mssql_metadata_timeout setting on every catalog lookup.
	  metadata_timeout_ms_(tds::DEFAULT_METADATA_TIMEOUT * 1000) {}

//===----------------------------------------------------------------------===//
// Cache Access (with lazy loading) - T016, T017, T018
//===----------------------------------------------------------------------===//

//! What a node of an unordered_map adds to its pair: the link, the hash and its share of the buckets.
static constexpr idx_t MAP_NODE_BYTES = 4 * sizeof(void *);

idx_t MSSQLTableMetadata::MemoryBytes() const {
	// The map's key is the name again.
	idx_t bytes = sizeof(MSSQLTableMetadata) + sizeof(string) + MAP_NODE_BYTES;
	if (kept) {
		bytes += sizeof(*kept) + 3 * sizeof(void *);  // and its place in the pool's list
	}
	bytes += 2 * mssql::HeapBytes(name) + mssql::HeapBytes(server_name);
	bytes += MSSQLColumnInfo::MemoryBytes(columns) + pk_info.MemoryBytes();
	return bytes;
}

void MSSQLMetadataCache::Keep(MSSQLTableMetadata &table, optional_ptr<MSSQLMetadataPins> pins) {
	if (pool_) {
		auto columns = make_shared_ptr<MSSQLTableColumns>();
		columns->columns = std::move(table.columns);
		columns->pk_info = std::move(table.pk_info);
		table.columns = vector<MSSQLColumnInfo>();
		table.pk_info = mssql::RowIdKeyInfo();
		const idx_t bytes =
			sizeof(MSSQLTableColumns) + MSSQLColumnInfo::MemoryBytes(columns->columns) + columns->pk_info.MemoryBytes();
		columns->counted.Count(account_, bytes);
		if (pins) {
			pins->push_back(columns);
		}
		table.kept = make_shared_ptr<mssql::Kept<MSSQLTableColumns>>(pool_, std::move(columns), bytes,
																	 table.columns_last_refresh);
	}
	if (account_) {
		table.counted.Count(account_, table.MemoryBytes());
	}
}

bool MSSQLMetadataCache::Read(const MSSQLTableMetadata &kept, MSSQLTableMetadata &out) {
	if (kept.columns_load_state != CacheLoadState::LOADED) {
		return false;
	}
	shared_ptr<MSSQLTableColumns> columns;
	if (kept.kept) {
		columns = kept.kept->Get();
		if (!columns) {
			return false;
		}
	}
	out = kept;
	if (columns) {
		out.columns = columns->columns;
		out.pk_info = columns->pk_info;
		out.kept.reset();
	}
	return true;
}

void MSSQLMetadataCache::SetFilter(const MSSQLCatalogFilter *filter) {
	filter_ = filter;
}

const MSSQLCatalogFilter *MSSQLMetadataCache::GetFilter() const {
	return filter_;
}

vector<string> MSSQLMetadataCache::GetSchemaNames(optional_ptr<ClientContext> context, tds::TdsConnection &connection) {
	// Trigger lazy loading of schema list
	EnsureSchemasLoaded(context, connection);

	std::lock_guard<std::mutex> lock(mutex_);
	vector<string> names;
	for (const auto &pair : schemas_) {
		// Apply schema filter if set
		if (filter_ && !filter_->MatchesSchema(pair.first)) {
			continue;
		}
		names.push_back(pair.first);
	}
	return names;
}

bool MSSQLMetadataCache::GetTableMetadata(optional_ptr<ClientContext> context, tds::TdsConnection &connection,
										  const string &schema_name, const string &table_name,
										  MSSQLTableMetadata &out_meta) {
	// Only load schemas (fast — just schema names, no tables)
	EnsureSchemasLoaded(context, connection);

	std::lock_guard<std::mutex> lock(mutex_);

	// Ensure schema entry exists
	auto schema_it = schemas_.find(schema_name);
	if (schema_it == schemas_.end()) {
		CACHE_DEBUG(1, "GetTableMetadata('%s.%s') — schema not found", schema_name.c_str(), table_name.c_str());
		return false;
	}

	auto &schema = schema_it->second;

	// Check if table already cached with columns loaded
	auto table_it = schema.tables.find(table_name);
	if (table_it != schema.tables.end() && IsColumnsFreshLocked(table_it->second) &&
		Read(table_it->second, out_meta)) {	 // copied under mutex_ — see header contract
		CACHE_DEBUG(2, "GetTableMetadata('%s.%s') — cache hit (%zu columns)", schema_name.c_str(), table_name.c_str(),
					out_meta.columns.size());
		return true;
	}

	// Single-table batch: object row, columns and keys in one round trip
	CACHE_DEBUG(1, "GetTableMetadata('%s.%s') — loading from SQL Server (one batch)", schema_name.c_str(),
				table_name.c_str());

	// Spec 075 W4 (#334): the names travel as sp_executesql parameters, so the
	// text -- and the server's cached plan -- is the same for every table.
	// Spec 076 W2: the primary key in the same batch, off the same @s / @t, so a
	// fresh table pays one round trip. Spec 084 D1: three result sets -- the
	// object row, its columns, its keys -- so the row count is computed once,
	// not once per column.
	const tds::Request query_request =
		MetadataRequest(no_lock_wait_,
						string(SINGLE_TABLE_OBJECT_SQL_TEMPLATE) + ";\n" + ColumnDiscoverySql(GraphColumns()) + ";\n" +
							mssql::RowIdKeyInfo::DiscoverySqlTemplate(),
						"@s sysname, @t sysname", {{"s", schema_name}, {"t", table_name}});

	// Built aside and put in place once whole: a load that fails leaves the slot as it was, so a table whose columns
	// the pool dropped is not forgotten by a listing, and no listing sees a half-filled one.
	MSSQLTableMetadata table_meta;
	table_meta.name = table_name;

	bool have_object = false;
	// Restartable: back to how it began.
	auto reset_table = [&table_meta, &table_name, &have_object]() {
		table_meta = MSSQLTableMetadata();
		table_meta.name = table_name;
		have_object = false;
	};
	ExecuteMetadataQuerySets(
		context, connection, query_request,
		[this, &table_meta, &have_object](idx_t result_set, const vector<string> &values) {
			// Routed by which statement of the batch produced the row, never by
			// its width (review of #345 -- a column added to one query must not
			// silently land in another's parser).
			if (result_set == 0) {
				// The object row: object_type, approx_rows, index_type,
				// is_partitioned. approx_rows has to stay --
				// MSSQLCatalogScanCardinality reads the catalog's copy before
				// anything else, so removing it plans every direct query at ~1 row.
				if (values.size() < 4) {
					return;
				}
				have_object = true;
				table_meta.object_type =
					(!values[0].empty() && values[0][0] == 'V') ? MSSQLObjectType::VIEW : MSSQLObjectType::TABLE;
				try {
					table_meta.approx_row_count = static_cast<idx_t>(std::stoll(values[1]));
				} catch (...) {
					table_meta.approx_row_count = 0;
				}
				// values[2] is sys.indexes.type -- 1 clustered rowstore, 5 clustered
				// COLUMNSTORE, 0 heap -- and values[3] says whether the object sits
				// on a partition scheme. Both drive the write path's TABLOCK and
				// sort decisions.
				ParseTableShape(values, 2, 3, table_meta);
				if (values.size() >= 6) {
					table_meta.server_name = values[4];
					string type = values[0];
					StringUtil::Trim(type);
					table_meta.listed = (type == "U" || type == "V") && !FlagIsSet(values[5]);
				}
				CACHE_DEBUG(2, "table shape: %s kind=%d partitioned=%d", table_meta.name.c_str(),
							(int)table_meta.index_kind, (int)table_meta.is_partitioned);
				return;
			}
			if (result_set == 1) {
				// ColumnDiscoverySql: the eight column fields, then
				// is_identity and code_page.
				if (values.size() >= 8) {
					table_meta.columns.push_back(ColumnFromRow(table_meta.name, values, 0, 8, 9, database_collation_,
															   database_code_page_, datetime2_read_, geometry_as_));
				}
				return;
			}
			if (result_set == 2) {
				mssql::RowIdKeyInfo::AppendCandidateRow(table_meta.pk_info, values, 0, table_meta.name);
			}
		},
		reset_table);

	// Found means an object row AND at least one column, as when the columns were
	// a join on the object: OBJECT_ID also resolves a synonym, a procedure or a
	// scalar function, which have no columns and are not tables.
	if (!have_object || table_meta.columns.empty()) {
		schema.tables.erase(table_name);
		CACHE_DEBUG(1, "GetTableMetadata('%s.%s') — table not found on SQL Server", schema_name.c_str(),
					table_name.c_str());
		return false;
	}

	// Spec 077 W1: the key result set was every unique index; choose now.
	table_meta.pk_info.FinalizeChoice(database_collation_, datetime2_read_, &table_meta.columns);
	table_meta.pk_loaded = true;
	table_meta.columns_load_state = CacheLoadState::LOADED;
	table_meta.columns_last_refresh = std::chrono::steady_clock::now();
	CACHE_DEBUG(1, "GetTableMetadata('%s.%s') — loaded %zu columns, PK with %zu column(s)", schema_name.c_str(),
				table_name.c_str(), table_meta.columns.size(), table_meta.pk_info.columns.size());

	out_meta = table_meta;	// copy under mutex_ — see header contract
	Keep(table_meta);
	schema.tables[table_name] = std::move(table_meta);
	if (pool_) {
		pool_->Trim();
	}
	return true;
}

bool MSSQLMetadataCache::HasSchema(const string &schema_name) {
	std::lock_guard<std::mutex> lock(mutex_);
	return schemas_.find(schema_name) != schemas_.end();
}

bool MSSQLMetadataCache::HasTable(const string &schema_name, const string &table_name) {
	std::lock_guard<std::mutex> lock(mutex_);
	auto schema_it = schemas_.find(schema_name);
	if (schema_it == schemas_.end()) {
		return false;
	}
	return schema_it->second.tables.find(table_name) != schema_it->second.tables.end();
}

bool MSSQLMetadataCache::TryGetCachedSchemaNames(vector<string> &out_names) {
	std::lock_guard<std::mutex> lock(mutex_);

	// T036: Return cached schema names only if schemas are loaded and not expired
	if (schemas_load_state_ != CacheLoadState::LOADED) {
		return false;
	}

	// Check TTL expiration
	if (ttl_seconds_ > 0) {
		auto now = std::chrono::steady_clock::now();
		auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - schemas_last_refresh_).count();
		if (elapsed >= ttl_seconds_) {
			return false;  // Expired, need to reload
		}
	}

	// Populate output with cached schema names (apply filter)
	out_names.clear();
	out_names.reserve(schemas_.size());
	for (const auto &pair : schemas_) {
		if (filter_ && !filter_->MatchesSchema(pair.first)) {
			continue;
		}
		out_names.push_back(pair.first);
	}
	return true;
}

bool MSSQLMetadataCache::HasAllTablesLocked(const MSSQLSchemaMetadata &schema, MSSQLMetadataPins &pins) {
	if (schema.tables_load_state != CacheLoadState::LOADED || IsTTLExpired(schema.tables_last_refresh, ttl_seconds_)) {
		return false;
	}
	// An EMPTY schema counts too (issue #412): the whole-catalog load marks it LOADED for exactly this, and every Scan
	// of it -- DuckDB's "did you mean" walks every schema on a missing table -- reloaded the whole catalog. A failed
	// load publishes nothing (issue #317), so an empty LOADED schema is a genuinely empty one.
	for (const auto &table_pair : schema.tables) {
		const auto &table = table_pair.second;
		if (!IsColumnsFreshLocked(table)) {
			return false;
		}
		if (table.kept) {
			pins.push_back(table.kept->Get());
			if (!pins.back()) {
				pins.pop_back();
				return false;
			}
		}
	}
	return true;
}

std::chrono::steady_clock::time_point MSSQLMetadataCache::ListTables(optional_ptr<ClientContext> context,
																	 tds::TdsConnection &connection,
																	 const string &schema_name, MSSQLMetadataPins &pins,
																	 bool &loaded, const TableCallback &callback) {
	loaded = false;
	std::lock_guard<std::mutex> lock(mutex_);
	EnsureSchemasLoadedLocked(context, connection);
	auto schema_it = schemas_.find(schema_name);
	if (schema_it == schemas_.end()) {
		CACHE_DEBUG(1, "ListTables('%s') — schema not found", schema_name.c_str());
		return schemas_last_refresh_;
	}
	if (HasAllTablesLocked(schema_it->second, pins)) {
		CACHE_DEBUG(1, "ListTables('%s') — all %zu tables already loaded", schema_name.c_str(),
					schema_it->second.tables.size());
	} else {
		// Not cached: load the WHOLE catalog, not just this schema (spec 071 W2).
		//
		// Counter-intuitive only until the cost is measured. Listing one schema costs
		// a full pass over sys.objects whatever the predicate says, because metadata
		// visibility is filtered per object in the DATABASE — an EMPTY schema measured
		// 484 ms of server CPU at 200K objects. DuckDB drives this once per schema, so
		// the per-schema shape is O(schemas x objects); one query for all of them
		// measured 1917 ms total. Break-even is under five schemas.
		//
		// The plain `SELECT * FROM db.sch.tbl` path does NOT come here — it goes to
		// GetTableMetadata, one table, one seek — so ordinary queries stay lazy.
		CACHE_DEBUG(1, "ListTables('%s') — loading every schema in one query", schema_name.c_str());
		pins.clear();
		loaded = true;
		idx_t all_schemas = 0, all_tables = 0, all_columns = 0;
		LoadAllSchemasMetadataLocked(context, connection, all_schemas, all_tables, all_columns, &pins);
		schema_it = schemas_.find(schema_name);
	}
	for (const auto &table_pair : schema_it->second.tables) {
		callback(table_pair.first, table_pair.second);
	}
	return schema_it->second.tables_last_refresh;
}

bool MSSQLMetadataCache::Expired(std::chrono::steady_clock::time_point loaded_at) const {
	return IsTTLExpired(loaded_at, ttl_seconds_);
}

//===----------------------------------------------------------------------===//
// Bulk Catalog Preload (Spec 033: US5)
//===----------------------------------------------------------------------===//

//===----------------------------------------------------------------------===//
// Whole-catalog metadata load (spec 071 W2)
//===----------------------------------------------------------------------===//

void MSSQLMetadataCache::LoadAllSchemasMetadataLocked(optional_ptr<ClientContext> context,
													  tds::TdsConnection &connection, idx_t &schema_count,
													  idx_t &table_count, idx_t &column_count,
													  optional_ptr<MSSQLMetadataPins> pins) {
	schema_count = 0;
	table_count = 0;
	column_count = 0;

	// Nothing is written into schemas_ until the query has RETURNED. Issue #317:
	// this used to clear each schema's table map from inside the row callback and
	// only re-publish tables_load_state afterwards, so a non-retryable throw
	// mid-query -- a metadata timeout, a reset connection, any TDS error -- left
	// every schema the callback had already touched EMPTIED while still carrying
	// its previous load state. The reset lambda covered the 1205 retry only.
	//
	// It is the same shape the issue #178 review fixed for Refresh(), and spec
	// 071 widened the blast radius from one schema to every schema in the catalog
	// by replacing the per-schema loop with a single query.
	//
	// It was LATENT rather than live, recorded so nobody "simplifies" this back
	// after finding the same reassurance. Two things hid it, neither of them
	// here: the publication of each table's columns_load_state is ALSO deferred
	// to after the query, so a touched schema comes out of a failed load either
	// empty or holding tables whose columns say NOT_LOADED -- and
	// LoadAllTableMetadata (ListTables now) rejected both (`all_columns_loaded &&
	// !tables.empty()`) and reloaded. The emptiness half of that test is gone
	// (issue #412: it reloaded the whole catalog on every Scan of an empty
	// schema); the staging below is what keeps a failed load from publishing.
	// (The one reader that would have trusted the broken state,
	// EnsureTablesLoaded, had no callers and was deleted in spec 084.)
	//
	// So the old code was safe by three deferrals happening to line up, on
	// layers that do not know about each other. This one is safe because this
	// function does not publish until it has an answer.
	//
	// The cost is one extra copy of the table metadata for the duration of a
	// load, PROPORTIONAL TO THE CATALOG and held while mutex_ is held. Measured
	// +~2 MB peak RSS on a warm reload of 2039 tables / 16202 columns -- which is
	// ~1% of the scale this file is written for (the 200K-object figures at the
	// top and on LoadAllTableMetadata), so read it as a rate, not a ceiling.
	//
	// Staging the TABLE MAPS rather than whole MSSQLSchemaMetadata values keeps
	// each schema's other fields (its name, and any state a future field adds)
	// instead of rebuilding them from nothing.
	BulkLoadStage stage;
	LoadObjectsAndColumnsLocked(context, connection, nullptr, stage);
	auto &staged = stage.tables;
	if (pins) {
		pins->insert(pins->end(), stage.pins.begin(), stage.pins.end());
	}
	table_count = stage.table_count;
	column_count = stage.column_count;
	const auto now = std::chrono::steady_clock::now();

	// Publish. A schema's old table map is replaced, not merged, so the query's
	// answer is the whole answer. Every schema in the answer counts, as its tables
	// and columns do (issue #375) -- not only the schemas new to the cache, which
	// is none of them once BulkLoadAll has loaded the schema list first (#376).
	schema_count = staged.size();
	for (auto &pair : staged) {
		auto schema_it = schemas_.find(pair.first);
		if (schema_it == schemas_.end()) {
			schema_it = schemas_.emplace(pair.first, MSSQLSchemaMetadata(pair.first)).first;
		}
		auto &schema = schema_it->second;
		schema.tables = std::move(pair.second);
		schema.tables_load_state = CacheLoadState::LOADED;
		schema.tables_last_refresh = now;
	}
	// A schema the query returned NO rows for is still loaded — it is empty, and
	// saying so is what stops the next Scan from asking again.
	for (auto &pair : schemas_) {
		if (filter_ && !filter_->MatchesSchema(pair.first)) {
			continue;
		}
		if (staged.find(pair.first) == staged.end()) {
			pair.second.tables.clear();
			pair.second.tables_load_state = CacheLoadState::LOADED;
			pair.second.tables_last_refresh = now;
		}
	}

	CACHE_DEBUG(1, "LoadAllSchemasMetadata — %llu schema(s), %llu table(s), %llu column(s) in ONE query",
				(unsigned long long)staged.size(), (unsigned long long)table_count, (unsigned long long)column_count);
}

void MSSQLMetadataCache::BulkLoadAll(optional_ptr<ClientContext> context, tds::TdsConnection &connection,
									 const string &schema_name, idx_t &schema_count, idx_t &table_count,
									 idx_t &column_count) {
	schema_count = 0;
	table_count = 0;
	column_count = 0;

	// The schema LIST first, on both paths (issue #376) -- one light query, and a
	// no-op when it is already loaded. Neither path below loads it: the
	// per-schema one used to mark it LOADED holding only the schema it had been
	// given, so every other schema of the database stopped existing for the rest
	// of the session; the whole-catalog one left it NOT_LOADED, so the first
	// catalog access after the preload ran EnsureSchemasLoaded, which then
	// cleared schemas_ (it merges since #408), and loaded the whole catalog a
	// second time.
	//
	// ONE lock across the list and the load (review of #377): released in
	// between, an invalidation could clear the list the load then relies on.
	std::lock_guard<std::mutex> lock(mutex_);
	EnsureSchemasLoadedLocked(context, connection);

	// With no schema named, ONE query covers the catalog (spec 071 W2).
	//
	// This used to iterate per schema, and the reason recorded here was the sort:
	// "ORDER BY s.name, o.name, c.column_id on millions of rows exceeds the memory
	// grant and causes non-linear performance degradation". True, and the sort was
	// only ever there so a STREAMING parse could see table boundaries. Grouping on
	// object_id in a hash map removes the sort, and with it the reason to loop —
	// which was also the reason mssql_preload_catalog() was O(schemas x objects)
	// and could not rescue issue #86 however often it was recommended.
	if (schema_name.empty()) {
		LoadAllSchemasMetadataLocked(context, connection, schema_count, table_count, column_count);
		if (pool_) {
			pool_->Trim();	// no query holds what was loaded
		}
		return;
	}

	// One schema: the exact name, else the ONE schema whose name matches it
	// ignoring case. Before #376 the name went to the server as @s, which under
	// the usual case-insensitive collation found `dbo` for 'DBO' (review of
	// #377). Several matches -- names that differ only in case, under a
	// case-sensitive collation -- need the exact name. A schema that is not in
	// the list is absent from the database or hidden by schema_filter; it is
	// refused by name rather than reported as an empty schema, and gets no
	// phantom entry.
	auto schema_it = schemas_.find(schema_name);
	if (schema_it == schemas_.end()) {
		idx_t matches = 0;
		for (auto it = schemas_.begin(); it != schemas_.end(); ++it) {
			if (StringUtil::CIEquals(it->first, schema_name)) {
				schema_it = it;
				matches++;
			}
		}
		if (matches > 1) {
			throw InvalidInputException(
				"mssql_preload_catalog: schema name '%s' matches %llu schemas that differ only "
				"in case; give the exact name",
				schema_name, (unsigned long long)matches);
		}
	}
	if (schema_it == schemas_.end() || (filter_ && !filter_->MatchesSchema(schema_it->first))) {
		throw InvalidInputException(
			"mssql_preload_catalog: schema '%s' does not exist in this catalog, or schema_filter hides it",
			schema_name);
	}
	auto &schema = schema_it->second;
	const string &target_schema = schema_it->first;

	// The schema's objects and columns, staged (issue #317: nothing reaches the
	// cache until the query has returned, so a failure mid-load leaves it as it
	// was).
	BulkLoadStage stage;
	LoadObjectsAndColumnsLocked(context, connection, &target_schema, stage);

	// Publish per table rather than wholesale: this query may not cover every
	// table the schema legitimately holds -- one excluded by table_filter, or
	// loaded singly and not matched here -- and replacing the map would drop
	// those. Every table in the answer counts, as every column does (#375).
	const auto now = std::chrono::steady_clock::now();
	for (auto &staged_schema : stage.tables) {
		for (auto &staged : staged_schema.second) {
			schema.tables[staged.first] = std::move(staged.second);
		}
	}
	table_count = stage.table_count;
	column_count = stage.column_count;

	CACHE_DEBUG(1, "BulkLoadAll: schema '%s' — %llu tables, %llu columns", target_schema.c_str(),
				(unsigned long long)table_count, (unsigned long long)column_count);

	// Only what this call loaded is marked (issue #376): the target schema's
	// table list, and the columns of the tables in its answer. This used to mark
	// EVERY schema's table list and EVERY table's columns LOADED, so a schema or
	// a table this query never touched turned up empty and claiming to be
	// complete.
	schema.tables_load_state = CacheLoadState::LOADED;
	schema.tables_last_refresh = now;
	schema_count = 1;
	stage.pins.clear();
	if (pool_) {
		pool_->Trim();
	}
}

void MSSQLMetadataCache::LoadObjectsAndColumnsLocked(optional_ptr<ClientContext> context,
													 tds::TdsConnection &connection, const string *one_schema,
													 BulkLoadStage &stage) {
	// Both filters push to the server where they convert to LIKE -- the schema
	// one is the only thing that can make a whole-catalog load smaller than the
	// catalog. They go into all three statements; the regex is applied client-side
	// after, as before.
	string scope;
	if (one_schema) {
		scope += "\n  AND s.schema_id = SCHEMA_ID(@s)";
	}
	// The row-count pass is for a load that reads the whole catalog: a filter
	// the server applies makes it read less, while one that does not convert to
	// LIKE (`.*_prod$`) still lists every object and keeps the pass, which
	// costs the same whatever is listed (review of #417).
	bool narrowed = false;
	if (filter_ && filter_->HasSchemaFilter()) {
		string like_clause = NamePrefilterLocked(filter_->GetSchemaPattern(), "s.name");
		if (!like_clause.empty()) {
			scope += " AND " + like_clause;
			narrowed = true;
		}
	}
	if (filter_ && filter_->HasTableFilter()) {
		string like_clause = NamePrefilterLocked(filter_->GetTablePattern(), "o.name");
		if (!like_clause.empty()) {
			scope += " AND " + like_clause;
			narrowed = true;
		}
	}
	const bool rc_pass = !one_schema && !narrowed && row_count_pass_;
	const string batch = BuildBulkMetadataBatch(scope, rc_pass, GraphColumns());
	const tds::Request request = one_schema ? MetadataRequest(no_lock_wait_, batch, "@s sysname", {{"s", *one_schema}})
											: MetadataRequest(no_lock_wait_, batch);

	// object_id -> the entry it owns, pointing into stage.tables. Valid across
	// insertion because both containers are node-based unordered_maps.
	unordered_map<string, MSSQLTableMetadata *> by_object_id;
	// Spec 102 D6b: the memory is reserved as the rows come, before anything is kept, so a catalog that does not fit is
	// refused with what is cached left as it was; what the limit has to give up goes right after. Not asked again once
	// that is not enough: the rest is in use.
	constexpr idx_t LOADING_STEP = 256 * 1024;
	idx_t loaded_bytes = 0;
	bool make_room = pool_ != nullptr;
	const auto charge = [&](idx_t bytes) {
		loaded_bytes += bytes;
		if (!account_ || loaded_bytes <= stage.loading.Bytes()) {
			return;
		}
		stage.loading.Count(account_, loaded_bytes + LOADING_STEP);
		make_room = make_room && pool_->Trim();
	};
	ExecuteMetadataQuerySets(
		context, connection, request,
		[&](idx_t result_set, const vector<string> &values) {
			if (result_set == 0) {
				// The objects: object_id, schema, name, type, approx_rows,
				// index_type, is_partitioned.
				if (values.size() < 7) {
					return;
				}
				const string &schema_name = values[1];
				const string &table_name = values[2];
				if (filter_ && (!filter_->MatchesSchema(schema_name) || !filter_->MatchesTable(table_name))) {
					return;
				}
				auto &slot = stage.tables[schema_name][table_name];
				slot = MSSQLTableMetadata();
				slot.name = table_name;
				slot.object_type =
					(!values[3].empty() && values[3][0] == 'V') ? MSSQLObjectType::VIEW : MSSQLObjectType::TABLE;
				try {
					slot.approx_row_count = static_cast<idx_t>(std::stoll(values[4]));
				} catch (...) {
					slot.approx_row_count = 0;
				}
				// values[5] is sys.indexes.type -- 1 clustered rowstore, 5 clustered
				// COLUMNSTORE, 0 heap -- and values[6] whether the object sits on a
				// partition scheme: the write path's TABLOCK and sort decisions.
				ParseTableShape(values, 5, 6, slot);
				by_object_id[values[0]] = &slot;
				charge(slot.MemoryBytes());
				return;
			}
			if (result_set == 1) {
				// The columns: object_id, then the eight column fields,
				// is_identity and code_page. A column of an object the first
				// statement did not return (filtered out, or created between the
				// two statements) is dropped.
				if (values.size() < 9) {
					return;
				}
				auto found = by_object_id.find(values[0]);
				if (found == by_object_id.end()) {
					return;
				}
				found->second->columns.push_back(ColumnFromRow(found->second->name, values, 1, 9, 10,
															   database_collation_, database_code_page_,
															   datetime2_read_, geometry_as_));
				charge(sizeof(MSSQLColumnInfo) + mssql::HeapBytes(values[1]));
				stage.column_count++;
				return;
			}
			if (result_set == 2) {
				// The keys: object_id, then the key discovery's 17 columns.
				auto found = by_object_id.find(values.empty() ? string() : values[0]);
				if (found != by_object_id.end()) {
					mssql::RowIdKeyInfo::AppendCandidateRow(found->second->pk_info, values, 1, found->second->name);
				}
			}
		},
		[&]() {
			// Restartable (PR #308): a deadlock victim reruns from the top, so the
			// grouping state goes back. Nothing is published yet (issue #317).
			stage.tables.clear();
			stage.pins.clear();
			stage.loading = mssql::CountedBytes();
			loaded_bytes = 0;
			stage.table_count = 0;
			stage.column_count = 0;
			by_object_id.clear();
		});
	by_object_id.clear();

	// Columns arrive in no particular order: put each table's list into
	// column_id order, since every consumer indexes by position. An object with
	// no columns is not published -- the two statements can disagree under
	// concurrent DDL (dropped between them), and the old single join could not
	// produce such a table either.
	const auto now = std::chrono::steady_clock::now();
	for (auto &staged_schema : stage.tables) {
		auto &tables = staged_schema.second;
		for (auto it = tables.begin(); it != tables.end();) {
			auto &columns = it->second.columns;
			if (columns.empty()) {
				it = tables.erase(it);
				continue;
			}
			std::sort(columns.begin(), columns.end(),
					  [](const MSSQLColumnInfo &a, const MSSQLColumnInfo &b) { return a.column_id < b.column_id; });
			// Spec 077 W1's choice over the unique indexes the third result set
			// listed -- "no usable key" is an answer too, so every table is
			// pk_loaded (MSSQLTableEntry seeds its key from it).
			it->second.pk_info.FinalizeChoice(database_collation_, datetime2_read_, &columns);
			it->second.pk_loaded = true;
			it->second.columns_load_state = CacheLoadState::LOADED;
			it->second.columns_last_refresh = now;
			// The table's own count in place of its part of the loading's.
			const idx_t bytes = it->second.MemoryBytes();
			if (account_) {
				stage.loading.Count(account_, stage.loading.Bytes() - MinValue(bytes, stage.loading.Bytes()));
			}
			Keep(it->second, stage.pins);
			stage.table_count++;
			++it;
		}
	}
	stage.loading = mssql::CountedBytes();
}

void MSSQLMetadataCache::ForEachTable(
	const std::function<void(const string &, const string &, idx_t)> &callback) const {
	std::lock_guard<std::mutex> lock(mutex_);
	for (const auto &schema_pair : schemas_) {
		for (const auto &table_pair : schema_pair.second.tables) {
			callback(schema_pair.first, table_pair.first, table_pair.second.approx_row_count);
		}
	}
}

//===----------------------------------------------------------------------===//
// Cache Management
//===----------------------------------------------------------------------===//

void MSSQLMetadataCache::Refresh(optional_ptr<ClientContext> context, tds::TdsConnection &connection,
								 const string &database_collation) {
	std::lock_guard<std::mutex> lock(mutex_);

	// Mark as loading
	state_ = MSSQLCacheState::LOADING;
	invalidation_epoch_++;

	// Clear existing data
	schemas_.clear();
	database_collation_ = database_collation;

	try {
		// Load schemas
		LoadSchemas(context, connection);

		// Spec 084 D6: the whole catalog in one batch -- objects, columns, keys --
		// instead of one listing per schema and one columns query PER TABLE
		// (200k round trips on a 200k-object catalog, and no keys).
		idx_t schema_count = 0, table_count = 0, column_count = 0;
		LoadAllSchemasMetadataLocked(context, connection, schema_count, table_count, column_count);

		if (pool_) {
			pool_->Trim();
		}

		// Update state and timestamp (backward-compat)
		state_ = MSSQLCacheState::LOADED;
		last_refresh_ = std::chrono::steady_clock::now();

		// Update incremental cache timestamps for all levels
		auto now = std::chrono::steady_clock::now();
		schemas_load_state_ = CacheLoadState::LOADED;
		schemas_last_refresh_ = now;

		for (auto &schema_pair : schemas_) {
			schema_pair.second.tables_load_state = CacheLoadState::LOADED;
			schema_pair.second.tables_last_refresh = now;

			for (auto &table_pair : schema_pair.second.tables) {
				table_pair.second.columns_load_state = CacheLoadState::LOADED;
				table_pair.second.columns_last_refresh = now;
			}
		}
	} catch (...) {
		state_ = MSSQLCacheState::INVALID;
		// Issue #178 review: schemas_ was cleared at the top of Refresh; if the
		// reload threw, schemas_load_state_ must NOT remain LOADED (a stale
		// LOADED over the emptied map made every later lookup report existing
		// tables as missing until a manual invalidation).
		schemas_load_state_ = CacheLoadState::NOT_LOADED;
		throw;
	}
}

bool MSSQLMetadataCache::IsExpired() const {
	if (ttl_seconds_ <= 0) {
		return false;  // TTL disabled, never auto-expires
	}

	std::lock_guard<std::mutex> lock(mutex_);
	if (state_ != MSSQLCacheState::LOADED) {
		return true;
	}

	auto now = std::chrono::steady_clock::now();
	auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - last_refresh_).count();
	return elapsed >= ttl_seconds_;
}

bool MSSQLMetadataCache::NeedsRefresh() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return state_ == MSSQLCacheState::EMPTY || state_ == MSSQLCacheState::STALE || state_ == MSSQLCacheState::INVALID;
}

void MSSQLMetadataCache::Invalidate() {
	// Use InvalidateAll() to reset both backward-compat state and incremental cache states
	InvalidateAll();
}

MSSQLCacheState MSSQLMetadataCache::GetState() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return state_;
}

int64_t MSSQLMetadataCache::SetTTL(int64_t ttl_seconds) {
	return ttl_seconds_.exchange(ttl_seconds);
}

int64_t MSSQLMetadataCache::GetTTL() const {
	return ttl_seconds_;
}

void MSSQLMetadataCache::SetDatabaseCollation(const string &collation, int32_t code_page) {
	std::lock_guard<std::mutex> lock(mutex_);
	database_collation_ = collation;
	database_code_page_ = code_page;
}

string MSSQLMetadataCache::GetDatabaseCollation() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return database_collation_;
}

void MSSQLMetadataCache::SetMetadataTimeout(int timeout_seconds) {
	metadata_timeout_ms_ = timeout_seconds > 0 ? timeout_seconds * 1000 : 0;
}

int MSSQLMetadataCache::GetMetadataTimeoutMs() const {
	return metadata_timeout_ms_;
}

void MSSQLMetadataCache::SetTestFailAfterRows(int64_t rows) {
	test_fail_after_rows_ = rows;
}

void MSSQLMetadataCache::ExecuteMetadataQuery(optional_ptr<ClientContext> context, tds::TdsConnection &connection,
											  const tds::Request &sql, MSSQLMetadataCache::MetadataRowCallback callback,
											  MSSQLMetadataCache::MetadataResetCallback reset) {
	// Issue #317: the only deliberate way to a mid-query failure. Everything
	// that causes one in the wild — a metadata timeout, a reset connection, a
	// killed session — arrives from outside and cannot be asked for from SQL.
	// Off is the normal case and is free: the callback goes through unwrapped,
	// so the row loop carries no test.
	const int64_t fail_after = test_fail_after_rows_;
	if (fail_after > 0) {
		auto seen = make_shared_ptr<int64_t>(0);
		auto inner = std::move(callback);
		// Throw ON row N, not after it: `> fail_after` needed N+1 rows, so a
		// fixture returning exactly N made the whole lever a no-op that still
		// passed every non-error assertion written around it.
		callback = [inner, seen, fail_after](const vector<string> &values) {
			inner(values);
			if (++(*seen) >= fail_after) {
				throw IOException("mssql: injected metadata failure at row %lld (mssql_test_fail_metadata_after_rows)",
								  (long long)fail_after);
			}
		};
		// The reset lambda has to zero the counter too. RunMetadataQuery reruns
		// the query from the top on a deadlock victim (PR #308), and a count
		// carried over from attempt 1 would fire immediately on attempt 2 -- so
		// the lever would behave differently on exactly the retry path a
		// partial-load bug is most likely to be reasoned about.
		auto inner_reset = std::move(reset);
		reset = [inner_reset, seen]() {
			*seen = 0;
			if (inner_reset) {
				inner_reset();
			}
		};
	}
	RunMetadataQuery(context, connection, sql, std::move(callback), metadata_timeout_ms_, reset);
}

void MSSQLMetadataCache::ExecuteMetadataQuerySets(optional_ptr<ClientContext> context, tds::TdsConnection &connection,
												  const tds::Request &sql,
												  MSSQLMetadataCache::MetadataSetRowCallback callback,
												  MSSQLMetadataCache::MetadataResetCallback reset) {
	// The #317 lever, as in ExecuteMetadataQuery: counts rows across every
	// result set of the batch.
	const int64_t fail_after = test_fail_after_rows_;
	if (fail_after > 0) {
		auto seen = make_shared_ptr<int64_t>(0);
		auto inner = std::move(callback);
		callback = [inner, seen, fail_after](idx_t result_set, const vector<string> &values) {
			inner(result_set, values);
			if (++(*seen) >= fail_after) {
				throw IOException("mssql: injected metadata failure at row %lld (mssql_test_fail_metadata_after_rows)",
								  (long long)fail_after);
			}
		};
		auto inner_reset = std::move(reset);
		reset = [inner_reset, seen]() {
			*seen = 0;
			if (inner_reset) {
				inner_reset();
			}
		};
	}
	RunMetadataQuerySets(context, connection, sql, std::move(callback), metadata_timeout_ms_, reset);
}

//===----------------------------------------------------------------------===//
//===----------------------------------------------------------------------===//
// Incremental Cache Loading - Lazy Loading (T010-T012)
//===----------------------------------------------------------------------===//

void MSSQLMetadataCache::EnsureSchemasLoaded(optional_ptr<ClientContext> context, tds::TdsConnection &connection) {
	// Issue #178 (D4): no unlocked fast path — the old pre-lock check read
	// schemas_load_state_ / schemas_last_refresh_ racily. The mutex is cheap
	// next to everything around it (a catalog lookup already did a settings
	// read and a pool interaction to get here).
	std::lock_guard<std::mutex> lock(mutex_);
	EnsureSchemasLoadedLocked(context, connection);
}

void MSSQLMetadataCache::EnsureSchemasLoadedLocked(optional_ptr<ClientContext> context,
												   tds::TdsConnection &connection) {
	if (schemas_load_state_ == CacheLoadState::LOADED && !IsTTLExpired(schemas_last_refresh_, ttl_seconds_)) {
		CACHE_DEBUG(2, "EnsureSchemasLoaded — already loaded (%zu schemas)", schemas_.size());
		return;
	}
	CACHE_DEBUG(1, "EnsureSchemasLoaded — loading schemas from SQL Server");

	// Mark as loading
	schemas_load_state_ = CacheLoadState::LOADING;

	try {
		// Load schema names only (no tables/columns). Merged into schemas_ below,
		// not loaded over a cleared map: a re-read of the list (a schema created
		// behind the catalog, `mssql_invalidate_cache(ctx, schema)` naming one it
		// had not seen) must not drop what is cached for the schemas it keeps.
		string schema_sql = SCHEMA_DISCOVERY_SQL;
		// Push schema filter to SQL Server if convertible to LIKE
		if (filter_ && filter_->HasSchemaFilter()) {
			string like_clause = NamePrefilterLocked(filter_->GetSchemaPattern(), "s.name");
			if (!like_clause.empty()) {
				schema_sql += " AND " + like_clause;
				CACHE_DEBUG(1, "EnsureSchemasLoaded — server-side schema filter: %s", like_clause.c_str());
			}
		}
		schema_sql += "\nORDER BY s.name";

		vector<string> names;
		ExecuteMetadataQuery(
			context, connection, MetadataRequest(no_lock_wait_, schema_sql),
			[&names](const vector<string> &values) {
				if (!values.empty()) {
					names.push_back(values[0]);
				}
			},
			[&names]() { names.clear(); });

		std::unordered_set<string> listed(names.begin(), names.end());
		for (auto it = schemas_.begin(); it != schemas_.end();) {
			it = listed.count(it->first) ? std::next(it) : schemas_.erase(it);
		}
		for (const auto &name : names) {
			// A new schema starts with its tables NOT_LOADED; a kept one keeps its state.
			schemas_.emplace(name, MSSQLSchemaMetadata(name));
		}

		// Update state
		CACHE_DEBUG(1, "EnsureSchemasLoaded — loaded %zu schemas", schemas_.size());
		schemas_load_state_ = CacheLoadState::LOADED;
		schemas_last_refresh_ = std::chrono::steady_clock::now();

		// Update backward-compat state
		state_ = MSSQLCacheState::LOADED;
		last_refresh_ = schemas_last_refresh_;
	} catch (...) {
		schemas_load_state_ = CacheLoadState::NOT_LOADED;
		throw;
	}
}

//===----------------------------------------------------------------------===//
// Point Invalidation (T034, T040, T043)
//===----------------------------------------------------------------------===//

void MSSQLMetadataCache::InvalidateSchema(const string &schema_name) {
	std::lock_guard<std::mutex> lock(mutex_);
	invalidation_epoch_++;
	auto it = schemas_.find(schema_name);
	if (it == schemas_.end()) {
		// A schema the cache has not listed -- created behind the catalog after the
		// list was read: re-read the list, which keeps every schema already cached.
		schemas_load_state_ = CacheLoadState::NOT_LOADED;
		return;
	}
	it->second.tables_load_state = CacheLoadState::NOT_LOADED;
	// Also invalidate all cached table column metadata in this schema
	// so that GetTableMetadata re-fetches columns from SQL Server
	for (auto &table_pair : it->second.tables) {
		table_pair.second.columns_load_state = CacheLoadState::NOT_LOADED;
	}
}

void MSSQLMetadataCache::InvalidateSchemaTableList(const string &schema_name) {
	std::lock_guard<std::mutex> lock(mutex_);
	invalidation_epoch_++;
	auto it = schemas_.find(schema_name);
	if (it == schemas_.end()) {
		// A schema the cache has not listed: re-read the list, as InvalidateSchema
		// does -- the table it names may be in a schema created behind the catalog
		// (review of #408).
		schemas_load_state_ = CacheLoadState::NOT_LOADED;
		return;
	}
	// Existence only — re-fetch the table list, but keep every table's cached
	// column metadata (the expensive part). Used by per-table invalidation.
	it->second.tables_load_state = CacheLoadState::NOT_LOADED;
}

void MSSQLMetadataCache::InvalidateTable(const string &schema_name, const string &table_name) {
	std::lock_guard<std::mutex> lock(mutex_);
	invalidation_epoch_++;
	auto schema_it = schemas_.find(schema_name);
	if (schema_it == schemas_.end()) {
		return;
	}

	auto table_it = schema_it->second.tables.find(table_name);
	if (table_it != schema_it->second.tables.end()) {
		table_it->second.columns_load_state = CacheLoadState::NOT_LOADED;
	}
}

void MSSQLMetadataCache::InvalidateAll() {
	std::lock_guard<std::mutex> lock(mutex_);
	invalidation_epoch_++;
	schemas_load_state_ = CacheLoadState::NOT_LOADED;
	// Everything goes: nothing here is still usable, and a table list kept past
	// a whole-catalog invalidate would outlive the re-read of the schema list
	// (which merges since the list is re-read for a single unknown schema too) --
	// a per-schema preload publishes table by table and would keep a table
	// dropped on the server, with its old row count.
	schemas_.clear();
	// Update backward-compat state
	state_ = MSSQLCacheState::INVALID;
}

//===----------------------------------------------------------------------===//
// Cache State Queries (T015)
//===----------------------------------------------------------------------===//

CacheLoadState MSSQLMetadataCache::GetSchemasState() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return schemas_load_state_;
}

CacheLoadState MSSQLMetadataCache::GetTablesState(const string &schema_name) const {
	std::lock_guard<std::mutex> lock(mutex_);
	auto it = schemas_.find(schema_name);
	if (it == schemas_.end()) {
		return CacheLoadState::NOT_LOADED;
	}
	return it->second.tables_load_state;
}

bool MSSQLMetadataCache::IsColumnsFreshLocked(const MSSQLTableMetadata &table) const {
	return table.columns_load_state == CacheLoadState::LOADED &&
		   !IsTTLExpired(table.columns_last_refresh, ttl_seconds_);
}

bool MSSQLMetadataCache::TryGetLoadedTableMetadata(const string &schema_name, const string &table_name,
												   MSSQLTableMetadata &out_meta) {
	std::lock_guard<std::mutex> lock(mutex_);
	auto schema_it = schemas_.find(schema_name);
	if (schema_it == schemas_.end()) {
		return false;
	}
	auto table_it = schema_it->second.tables.find(table_name);
	if (table_it == schema_it->second.tables.end() || !IsColumnsFreshLocked(table_it->second)) {
		return false;
	}
	return Read(table_it->second, out_meta);
}

bool MSSQLMetadataCache::PublishTableMetadata(const string &schema_name, const MSSQLTableMetadata &meta,
											  uint64_t epoch) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (invalidation_epoch_.load() != epoch || meta.columns_load_state != CacheLoadState::LOADED) {
		return false;
	}
	auto schema_it = schemas_.find(schema_name);
	if (schema_it == schemas_.end()) {
		return false;
	}
	auto &tables = schema_it->second.tables;
	auto table_it = tables.find(meta.name);
	if (table_it != tables.end() && IsColumnsFreshLocked(table_it->second) &&
		(!table_it->second.kept || table_it->second.kept->Get())) {
		return false;
	}
	MSSQLTableMetadata published = meta;
	Keep(published);
	tables[meta.name] = std::move(published);
	return true;
}

bool MSSQLMetadataCache::TryGetLoadedSchemaNames(vector<string> &out_names,
												 std::chrono::steady_clock::time_point &out_loaded_at) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (schemas_load_state_ != CacheLoadState::LOADED || IsTTLExpired(schemas_last_refresh_, ttl_seconds_)) {
		return false;
	}
	out_names.clear();
	for (const auto &entry : schemas_) {
		out_names.push_back(entry.first);
	}
	out_loaded_at = schemas_last_refresh_;
	return true;
}

bool MSSQLMetadataCache::PublishSchemaNames(const vector<string> &names,
											std::chrono::steady_clock::time_point loaded_at, uint64_t epoch) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (invalidation_epoch_.load() != epoch) {
		return false;
	}
	if (schemas_load_state_ == CacheLoadState::LOADED && !IsTTLExpired(schemas_last_refresh_, ttl_seconds_)) {
		return false;
	}
	std::unordered_set<string> listed(names.begin(), names.end());
	for (auto it = schemas_.begin(); it != schemas_.end();) {
		it = listed.count(it->first) ? std::next(it) : schemas_.erase(it);
	}
	for (const auto &name : names) {
		schemas_.emplace(name, MSSQLSchemaMetadata(name));
	}
	schemas_load_state_ = CacheLoadState::LOADED;
	schemas_last_refresh_ = loaded_at;
	return true;
}

CacheLoadState MSSQLMetadataCache::GetColumnsState(const string &schema_name, const string &table_name) const {
	std::lock_guard<std::mutex> lock(mutex_);
	auto schema_it = schemas_.find(schema_name);
	if (schema_it == schemas_.end()) {
		return CacheLoadState::NOT_LOADED;
	}
	auto table_it = schema_it->second.tables.find(table_name);
	if (table_it == schema_it->second.tables.end()) {
		return CacheLoadState::NOT_LOADED;
	}
	return table_it->second.columns_load_state;
}

//===----------------------------------------------------------------------===//
// Internal Loading Methods
//===----------------------------------------------------------------------===//

string MSSQLMetadataCache::NamePrefilterLocked(const string &pattern, const char *column) const {
	// Issue #696: the regex is case-insensitive on the client; the LIKE / IN that narrows the server's list
	// compares under the database's collation. Sent only where that folds ASCII case, so it is never narrower than
	// the regex: on a case-sensitive or binary database (or one whose collation is unknown) the catalog is listed
	// whole and the regex alone filters it, slower but every matching name kept.
	if (!MSSQLCatalogFilter::CollationFoldsAsciiCase(database_collation_)) {
		return string();
	}
	return MSSQLCatalogFilter::TryRegexToSQLLike(pattern, column);
}

void MSSQLMetadataCache::LoadSchemas(optional_ptr<ClientContext> context, tds::TdsConnection &connection) {
	string sql = SCHEMA_DISCOVERY_SQL;
	// Push schema filter to SQL Server if convertible to LIKE
	if (filter_ && filter_->HasSchemaFilter()) {
		string like_clause = NamePrefilterLocked(filter_->GetSchemaPattern(), "s.name");
		if (!like_clause.empty()) {
			sql += " AND " + like_clause;
		}
	}
	sql += "\nORDER BY s.name";

	ExecuteMetadataQuery(
		context, connection, MetadataRequest(no_lock_wait_, sql),
		[this](const vector<string> &values) {
			if (!values.empty()) {
				string schema_name = values[0];
				MSSQLSchemaMetadata schema_meta;
				schema_meta.name = schema_name;
				schemas_[schema_name] = std::move(schema_meta);
			}
		},
		[this]() {
			// schemas_[name] = ... overwrites, so re-running only rewrites the same
			// entries. Not cleared: schemas_ may hold tables loaded earlier that
			// this query does not re-report.
		});
}

bool MSSQLMetadataCache::TryGetTableNames(const string &schema_name, vector<string> &out_names) {
	std::lock_guard<std::mutex> lock(mutex_);
	out_names.clear();
	auto schema_it = schemas_.find(schema_name);
	if (schema_it != schemas_.end() && schema_it->second.tables_load_state == CacheLoadState::LOADED &&
		!IsTTLExpired(schema_it->second.tables_last_refresh, ttl_seconds_)) {
		for (const auto &pair : schema_it->second.tables) {
			out_names.push_back(pair.first);
		}
		return true;
	}
	if (!table_names_loaded_ || table_names_epoch_ != invalidation_epoch_.load() ||
		IsTTLExpired(table_names_loaded_at_, ttl_seconds_)) {
		return false;
	}
	auto names_it = table_names_.find(schema_name);
	if (names_it != table_names_.end()) {
		out_names = names_it->second;
	}
	return true;
}

void MSSQLMetadataCache::LoadAllTableNames(optional_ptr<ClientContext> context, tds::TdsConnection &connection) {
	std::lock_guard<std::mutex> lock(mutex_);
	unordered_map<string, vector<string>> staged;
	ExecuteMetadataQuery(
		context, connection, MetadataRequest(no_lock_wait_, TABLE_NAMES_SQL),
		[&](const vector<string> &values) {
			if (values.size() < 2) {
				return;
			}
			if (filter_ && (!filter_->MatchesSchema(values[0]) || !filter_->MatchesTable(values[1]))) {
				return;
			}
			staged[values[0]].push_back(values[1]);
		},
		[&]() { staged.clear(); });
	if (account_) {
		idx_t bytes = 0;
		for (const auto &schema : staged) {
			bytes += schema.second.capacity() * sizeof(string);
			for (const auto &name : schema.second) {
				bytes += mssql::HeapBytes(name);
			}
		}
		table_names_counted_.Count(account_, bytes);
	}
	table_names_ = std::move(staged);
	table_names_loaded_ = true;
	table_names_epoch_ = invalidation_epoch_.load();
	table_names_loaded_at_ = std::chrono::steady_clock::now();
	CACHE_DEBUG(1, "LoadAllTableNames — %zu schema(s) with tables", table_names_.size());
}

}  // namespace duckdb
