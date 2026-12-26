#include "catalog/mssql_table_entry.hpp"
#include <cstdlib>
#include "catalog/mssql_catalog.hpp"
#include "catalog/mssql_column_names.hpp"
#include "catalog/mssql_keyless_key.hpp"
#include "catalog/mssql_primary_key.hpp"
#include "catalog/mssql_rowid_key_choice.hpp"
#include "catalog/mssql_schema_entry.hpp"
#include "catalog/mssql_statistics.hpp"
#include "connection/mssql_connection_provider.hpp"
#include "connection/mssql_login_retry.hpp"
#include "connection/mssql_settings.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/common.hpp"	 // For COLUMN_IDENTIFIER_ROW_ID
#include "duckdb/common/exception.hpp"
#include "duckdb/common/table_column.hpp"  // For TableColumn, virtual_column_map_t
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/storage/table_storage_info.hpp"
#include "mssql_functions.hpp"
#include "pushdown/mssql_session_zone.hpp"
#include "table_scan/table_scan.hpp"

// Debug logging
static int GetTableEntryDebugLevel() {
	static const int level = []() {
		const char *env = std::getenv("MSSQL_DEBUG");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

#define MSSQL_TE_DEBUG(fmt, ...)                                    \
	do {                                                            \
		if (GetTableEntryDebugLevel() >= 1) {                       \
			fprintf(stderr, "[MSSQL TE] " fmt "\n", ##__VA_ARGS__); \
		}                                                           \
	} while (0)

namespace duckdb {

//===----------------------------------------------------------------------===//
// Helper: Create a CreateTableInfo from MSSQL metadata
//===----------------------------------------------------------------------===//

bool MSSQLReportsNativeTypes(Catalog &catalog) {
	// The catalog's own `native_types` ATTACH option wins over the setting.
	if (catalog.GetCatalogType() == "mssql") {
		const auto option = catalog.Cast<MSSQLCatalog>().GetNativeTypesOption();
		if (option >= 0) {
			return option == 1;
		}
	}
	return MSSQLSettingBool(DBConfig::GetConfig(catalog.GetDatabase()), "mssql_catalog_native_types");
}

//! The columns with their DuckDB names set (issue #572).
static vector<MSSQLColumnInfo> WithDuckDBNames(vector<MSSQLColumnInfo> columns) {
	std::vector<std::string> names;
	for (const auto &col : columns) {
		names.push_back(col.name);
	}
	const auto duckdb_names = mssql::DuckDBColumnNames(names);
	for (idx_t i = 0; i < columns.size(); i++) {
		columns[i].duckdb_name = duckdb_names[i];
	}
	return columns;
}

static ColumnList MakeColumnList(const vector<MSSQLColumnInfo> &mssql_columns, bool native_types) {
	ColumnList columns;
	for (const auto &col : mssql_columns) {
		ColumnDefinition column_def(Identifier(col.DuckDBName()),
									native_types ? col.NativeDuckDBType() : col.duckdb_type);
		columns.AddColumn(std::move(column_def));
	}
	return columns;
}

//! Everything the base constructor still reads out of a CreateTableInfo, which
//! since duckdb 888cd17bee is the name and nothing else this entry sets — the
//! columns moved to MakeColumnList / columns_, and MSSQL tables carry no
//! DuckDB-side constraints. Deliberately does NOT fill info.columns: the base
//! no longer looks at them, so populating the list here would build every
//! table's columns twice and leave a copy nobody reads.
static CreateTableInfo MakeTableInfo(const MSSQLTableMetadata &metadata) {
	CreateTableInfo info;
	info.SetTableName(Identifier(metadata.name));
	return info;
}

//===----------------------------------------------------------------------===//
// Constructor / Destructor
//===----------------------------------------------------------------------===//

MSSQLTableEntry::MSSQLTableEntry(Catalog &catalog, SchemaCatalogEntry &schema, const MSSQLTableMetadata &metadata)
	// The base takes a non-const lvalue reference, so a temporary cannot bind;
	// the thread_local is the storage that outlives the argument expression.
	: TableCatalogEntry(catalog, schema,
						[&]() -> CreateTableInfo & {
							static thread_local CreateTableInfo info;
							info = MakeTableInfo(metadata);
							return info;
						}()),
	  columns_(MakeColumnList(WithDuckDBNames(metadata.columns), MSSQLReportsNativeTypes(catalog))),
	  mssql_columns_(WithDuckDBNames(metadata.columns)),
	  object_type_(metadata.object_type),
	  approx_row_count_(metadata.approx_row_count),
	  index_kind_(metadata.index_kind),
	  shown_in_listing_(metadata.ShownInListing()) {
	// Spec 076 W2 / 084 D5: every load that publishes a table's columns carries
	// its key, so the entry is born with it.
	D_ASSERT(metadata.pk_loaded);
	if (metadata.pk_loaded) {
		pk_info_ = metadata.pk_info;
		// A composite rowid's fields are named as its columns read (issue #572: a key of `Id` and `ID`
		// is {Id, ID_1}), so `rowid.ID_1` is the column "ID_1".
		if (pk_info_.exists && pk_info_.columns.size() > 1 && pk_info_.rowid_type.id() == LogicalTypeId::STRUCT) {
			child_list_t<LogicalType> children;
			for (const auto &key : pk_info_.columns) {
				string field = key.name;
				for (const auto &col : mssql_columns_) {
					if (col.column_id == key.column_id) {
						field = col.DuckDBName();
						break;
					}
				}
				children.push_back({Identifier(field), key.duckdb_type});
			}
			pk_info_.rowid_type = LogicalType::STRUCT(std::move(children));
		}
		pk_loaded_.store(true, std::memory_order_release);
	}
}

void MSSQLTableEntry::CountMemory(const shared_ptr<mssql::MemoryAccount> &account) {
	counted_.Count(account, MemoryBytes());
}

idx_t MSSQLTableEntry::MemoryBytes() const {
	idx_t bytes = sizeof(MSSQLTableEntry) + MSSQLColumnInfo::MemoryBytes(mssql_columns_) + pk_info_.MemoryBytes();
	// The column list: DuckDB's definitions in a vector it grew by doubling, and for each its name in a map and its
	// place among the physical ones.
	const idx_t count = columns_.LogicalColumnCount();
	bytes += NextPowerOfTwo(count) * (sizeof(ColumnDefinition) + sizeof(idx_t));
	for (const auto &col : columns_.Logical()) {
		bytes += sizeof(Identifier) + sizeof(column_t) + 4 * sizeof(void *);
		bytes += 2 * mssql::HeapBytes(col.Name().GetIdentifierName()) + mssql::HeapBytes(col.Type());
	}
	return bytes;
}

MSSQLTableEntry::~MSSQLTableEntry() = default;

const ColumnList &MSSQLTableEntry::GetColumns() const {
	return columns_;
}

//===----------------------------------------------------------------------===//
// Required Overrides
//===----------------------------------------------------------------------===//

TableFunction MSSQLTableEntry::GetScanFunction(ClientContext &context, unique_ptr<FunctionData> &bind_data) {
	auto &mssql_catalog = GetMSSQLCatalog();
	auto &mssql_schema = GetMSSQLSchema();

	// Create bind data with table info
	// Note: Don't generate the query here - it will be generated in InitGlobal
	// based on the column_ids from projection pushdown
	auto catalog_bind_data = make_uniq<MSSQLCatalogScanBindData>();
	catalog_bind_data->context_name = mssql_catalog.GetContextName();
	catalog_bind_data->schema_name = mssql_schema.name.GetIdentifierName();
	catalog_bind_data->table_name = name.GetIdentifierName();

	// Store pointer to this table entry for the get_table_entry callback.
	// Spec 052 (Option D): lifetime guaranteed by MSSQLBindAnchors set in
	// MSSQLTableSet::GetEntry (per-ClientContext, released at QueryEnd) —
	// no per-bind-data anchor needed here.
	catalog_bind_data->table_entry = this;

	// Store ALL column information - the query will use only projected columns.
	// Spec 060: these must be the same types the entry declared above, or the
	// scan's output disagrees with the column list DuckDB resolved names against.
	// So they ARE the entry's (issue #415): re-reading mssql_catalog_native_types
	// here gave plain VARCHAR after a SET while the cached entry still said
	// MSSQL_NVARCHAR(n) -- a setting change applies through invalidation, as
	// its documentation says.
	bool has_timestamp_tz = false;
	for (idx_t i = 0; i < mssql_columns_.size(); i++) {
		catalog_bind_data->all_column_names.push_back(mssql_columns_[i].name);
		catalog_bind_data->all_types.push_back(columns_.GetColumn(LogicalIndex(i)).Type());
		has_timestamp_tz = has_timestamp_tz || catalog_bind_data->all_types.back().id() == LogicalTypeId::TIMESTAMP_TZ;
	}
	// A datetimeoffset's local time is ICU's: loaded here, before any expression over the column is bound (a cast
	// bound before ICU is UTC), so what is pushed over it is computed as DuckDB computes it (mssql_session_zone).
	if (has_timestamp_tz) {
		mssql::RequireIcuForTimestampTz(context,
										mssql_schema.name.GetIdentifierName() + "." + name.GetIdentifierName());
	}

	// Store extended column metadata for VARCHAR→NVARCHAR conversion (Spec 026)
	catalog_bind_data->mssql_columns = mssql_columns_;

	//===----------------------------------------------------------------------===//
	// Primary Key / RowId Support (Spec 001-pk-rowid-semantics)
	//===----------------------------------------------------------------------===//
	// The rowid key came with the entry's metadata (spec 084 D5); views have none.

	if (object_type_ == MSSQLObjectType::VIEW) {
		// Views cannot have rowid - mark as not available
		catalog_bind_data->rowid_requested = false;
		MSSQL_TE_DEBUG("GetScanFunction: %s.%s is a VIEW (rowid not supported)", mssql_schema.name.c_str(),
					   name.c_str());
	} else {
		if (pk_info_.exists) {
			// Table has a PK - populate rowid support fields
			catalog_bind_data->rowid_requested = true;	// Mark as available for InitGlobal
			catalog_bind_data->pk_is_composite = pk_info_.IsComposite();
			catalog_bind_data->rowid_type = pk_info_.rowid_type;

			// Store PK column names and types
			for (const auto &pk_col : pk_info_.columns) {
				catalog_bind_data->pk_column_names.push_back(pk_col.name);
				catalog_bind_data->pk_column_types.push_back(pk_col.duckdb_type);
			}

			MSSQL_TE_DEBUG("GetScanFunction: %s.%s has %zu PK column(s), composite=%s, rowid_type=%s",
						   mssql_schema.name.c_str(), name.c_str(), pk_info_.columns.size(),
						   pk_info_.IsComposite() ? "true" : "false", pk_info_.rowid_type.ToString().c_str());
		} else {
			// Table has no PK - rowid not supported; rung 3 keys it by every column
			catalog_bind_data->rowid_requested = false;
			catalog_bind_data->keyless_key = UsesKeylessKey();
			MSSQL_TE_DEBUG("GetScanFunction: %s.%s has no PK (rowid not supported)", mssql_schema.name.c_str(),
						   name.c_str());
		}
	}

	MSSQL_TE_DEBUG("GetScanFunction: table=%s.%s with %zu columns (projection deferred to InitGlobal)",
				   mssql_schema.name.c_str(), name.c_str(), mssql_columns_.size());

	bind_data = std::move(catalog_bind_data);

	return mssql::GetCatalogScanFunction();
}

unique_ptr<BaseStatistics> MSSQLTableEntry::GetStatistics(ClientContext &context, column_t column_id) {
	// We don't have detailed column-level statistics from SQL Server
	// Table-level cardinality is provided via GetStorageInfo
	return nullptr;
}

TableStorageInfo MSSQLTableEntry::GetStorageInfo(ClientContext &context) {
	TableStorageInfo info;

	auto &mssql_catalog = GetMSSQLCatalog();
	auto &mssql_schema = GetMSSQLSchema();

	// Under mssql_catalog_cache_ttl = -1 the entry is this statement's own, and so is its count; a cached one is older.
	if (mssql_catalog.MetadataPerStatement()) {
		info.cardinality = approx_row_count_.load(std::memory_order_relaxed);
		return info;
	}

	// Fast path: use cached approx_row_count if available (e.g. from BulkLoadAll / preload)
	// This avoids acquiring a connection + DMV query per table during SHOW ALL TABLES
	auto &stats_provider = mssql_catalog.GetStatisticsProvider();
	idx_t cached_row_count = 0;
	// The CALLER's session TTL, passed in — never SetCacheTTL (job 1216). The
	// provider is one object per catalog; setting its field from a session hands
	// every other session a window it never chose.
	const int64_t stats_ttl = LoadStatisticsCacheTTL(context);
	if (stats_provider.TryGetCachedRowCount(mssql_schema.name.GetIdentifierName(), name.GetIdentifierName(), stats_ttl,
											cached_row_count, /*exempt_catalog_sourced=*/true)) {
		info.cardinality = cached_row_count;
		MSSQL_TE_DEBUG("GetStorageInfo: table=%s.%s cardinality=%llu (stats cache hit)", mssql_schema.name.c_str(),
					   name.c_str(), (unsigned long long)cached_row_count);
		return info;
	}

	// Inside a transaction, the count loaded with this entry's metadata. A DMV
	// query would take a POOL connection -- on a pool of one, every table of a
	// duckdb_tables() listing waited mssql_acquire_timeout for it (issue #380) --
	// and write the shared statistics cache from inside a transaction.
	if (!context.transaction.IsAutoCommit()) {
		info.cardinality = approx_row_count_.load(std::memory_order_relaxed);
		return info;
	}

	// Slow path: acquire connection and query DMV for fresh statistics
	try {
		auto &pool = mssql_catalog.GetConnectionPool();
		// Best effort (the cached count is the fallback): a login is tried once (issue #481).
		mssql::LoginRetryOffScope one_login;
		auto connection = pool.Acquire();

		if (connection) {
			// Spec 052 PR #127: nested try so the connection is returned to the
			// pool BEFORE the outer catch swallows the exception. Without this
			// inner release, a DMV-query throw under stress leaks the
			// connection into `active_connections_` — ~ConnectionPool then
			// fires its quiescence warning on teardown and the D_ASSERT aborts
			// the debug build.
			try {
				idx_t row_count = stats_provider.GetRowCount(*connection, mssql_schema.name.GetIdentifierName(),
															 name.GetIdentifierName(), stats_ttl);
				info.cardinality = row_count;
				MSSQL_TE_DEBUG("GetStorageInfo: table=%s.%s cardinality=%llu (from server)", mssql_schema.name.c_str(),
							   name.c_str(), (unsigned long long)row_count);
			} catch (...) {
				pool.Release(std::move(connection));
				throw;
			}
			pool.Release(std::move(connection));
		} else {
			info.cardinality = approx_row_count_.load(std::memory_order_relaxed);
			MSSQL_TE_DEBUG("GetStorageInfo: table=%s.%s cardinality=%llu (cached, no connection)",
						   mssql_schema.name.c_str(), name.c_str(),
						   (unsigned long long)approx_row_count_.load(std::memory_order_relaxed));
		}
	} catch (...) {
		info.cardinality = approx_row_count_.load(std::memory_order_relaxed);
		MSSQL_TE_DEBUG("GetStorageInfo: table=%s.%s cardinality=%llu (cached, exception)", mssql_schema.name.c_str(),
					   name.c_str(), (unsigned long long)approx_row_count_.load(std::memory_order_relaxed));
	}

	return info;
}

void MSSQLTableEntry::BindUpdateConstraints(Binder &binder, LogicalGet &get, LogicalProjection &proj,
											LogicalUpdate &update, ClientContext &context) {
	// MSSQL tables don't have DuckDB constraints to bind, but we need to ensure
	// PK info is loaded so that GetVirtualColumns() can expose the rowid column
	// when BindRowIdColumns() is called later in the UPDATE binding flow.
	//
	// Flow: BindUpdateConstraints -> BindRowIdColumns -> GetVirtualColumns
	//
	MSSQL_TE_DEBUG("BindUpdateConstraints: ensuring PK loaded for %s.%s", schema.name.c_str(), name.c_str());

	// A table with no usable key, not keyable by every column, binds: an
	// UPDATE is refused by name when it is planned (PlanKeylessDml), and a
	// MERGE needs no key -- it runs on the server through #src (spec 080 D4).

	MSSQL_TE_DEBUG("BindUpdateConstraints: PK loaded, %zu columns, type=%s", pk_info_.columns.size(),
				   pk_info_.rowid_type.ToString().c_str());
}

//===----------------------------------------------------------------------===//
// MSSQL-specific Accessors
//===----------------------------------------------------------------------===//

const vector<MSSQLColumnInfo> &MSSQLTableEntry::GetMSSQLColumns() const {
	return mssql_columns_;
}

MSSQLObjectType MSSQLTableEntry::GetObjectType() const {
	return object_type_;
}

void MSSQLTableEntry::NoteRowsDeleted(idx_t rows) {
	if (rows == 0) {
		return;
	}
	auto &statistics = GetMSSQLCatalog().GetStatisticsProvider();
	auto current = approx_row_count_.load(std::memory_order_relaxed);
	if (current == 0) {
		// 0 is "unknown" (a view, Fabric, no VIEW DATABASE STATE): the planner
		// then asks the statistics cache, whose count is stale now too.
		statistics.InvalidateTable(schema.name.GetIdentifierName(), name.GetIdentifierName());
		return;
	}
	idx_t next;
	do {
		next = current > rows + 1 ? current - rows : 1;
	} while (!approx_row_count_.compare_exchange_weak(current, next, std::memory_order_relaxed));
	statistics.InvalidateTable(schema.name.GetIdentifierName(), name.GetIdentifierName());
}

idx_t MSSQLTableEntry::GetApproxRowCount() const {
	return approx_row_count_.load(std::memory_order_relaxed);
}

MSSQLCatalog &MSSQLTableEntry::GetMSSQLCatalog() {
	return catalog.Cast<MSSQLCatalog>();
}

MSSQLSchemaEntry &MSSQLTableEntry::GetMSSQLSchema() {
	return schema.Cast<MSSQLSchemaEntry>();
}

//===----------------------------------------------------------------------===//
// Primary Key / RowId Support
//===----------------------------------------------------------------------===//

LogicalType MSSQLTableEntry::GetRowIdType(ClientContext &context) {
	// Views don't support rowid
	if (object_type_ == MSSQLObjectType::VIEW) {
		throw BinderException("MSSQL: rowid not supported for views");
	}

	// Check if table has a usable key
	if (!pk_info_.exists) {
		throw BinderException(pk_info_.RowIdRefusal(schema.name.GetIdentifierName(), name.GetIdentifierName(), "rowid",
													catalog.GetName().GetIdentifierName()));
	}

	return pk_info_.rowid_type;
}

bool MSSQLTableEntry::HasPrimaryKey(ClientContext &context) {
	// Views don't have primary keys
	if (object_type_ == MSSQLObjectType::VIEW) {
		return false;
	}

	return pk_info_.exists;
}

const mssql::RowIdKeyInfo &MSSQLTableEntry::GetPrimaryKeyInfo(ClientContext &context) {
	// Every load that publishes columns carries the key (spec 084 D5); an entry
	// without it would answer "no key" here (review of #423: the assertion
	// lived in EnsurePKLoaded, removed in spec 080 PR 1).
	D_ASSERT(pk_loaded_.load(std::memory_order_acquire));
	return pk_info_;
}

virtual_column_map_t MSSQLTableEntry::GetVirtualColumns() const {
	virtual_column_map_t result;

	// Spec 052: acquire-load pairs with the constructor's release-store so
	// reading pk_info_.exists / pk_info_.rowid_type below is safe whenever
	// this load returns true.
	const bool pk_loaded = pk_loaded_.load(std::memory_order_acquire);

	MSSQL_TE_DEBUG("GetVirtualColumns: table=%s, pk_loaded=%s, pk_exists=%s", name.c_str(),
				   pk_loaded ? "true" : "false", (pk_loaded && pk_info_.exists) ? "true" : "false");

	// Views don't support rowid
	if (object_type_ == MSSQLObjectType::VIEW) {
		MSSQL_TE_DEBUG("GetVirtualColumns: %s is a VIEW, not exposing rowid", name.c_str());
		return result;
	}

	// Check if PK info is loaded and has a primary key
	// The constructor published it (spec 084 D5); without it, no rowid.
	if (!pk_loaded) {
		MSSQL_TE_DEBUG("GetVirtualColumns: PK info not loaded for %s, not exposing rowid", name.c_str());
		return result;
	}

	if (!pk_info_.exists) {
		// Spec 080 D3, rung 3: no rowid, but the hidden key columns
		// GetRowIdColumns names, one per physical column, typed as the scan reads
		// them (the entry's own column types, spec 060).
		if (UsesKeylessKey()) {
			for (auto &col : columns_.Physical()) {
				result.insert(
					make_pair(mssql::KeylessKeyColumn(col.Physical().index), TableColumn(col.Name(), col.Type())));
			}
		}
		MSSQL_TE_DEBUG("GetVirtualColumns: %s has no PK, not exposing rowid", name.c_str());
		return result;
	}

	// Expose rowid with the correct type based on PK structure
	result.insert(make_pair(COLUMN_IDENTIFIER_ROW_ID, TableColumn("rowid", pk_info_.rowid_type)));
	MSSQL_TE_DEBUG("GetVirtualColumns: exposing rowid with type %s for %s", pk_info_.rowid_type.ToString().c_str(),
				   name.c_str());

	return result;
}

vector<column_t> MSSQLTableEntry::GetRowIdColumns() const {
	// Called by DuckDB's Binder::BindRowIdColumns() on the UPDATE/DELETE/MERGE bind paths.
	//
	// rowid is only available for base tables that have a primary key. Without this guard,
	// DELETE binding (which, unlike UPDATE, never calls BindUpdateConstraints()) reaches
	// BindRowIdColumns(), fails to find the rowid in GetVirtualColumns(), and raises an
	// INTERNAL assertion failure (issue #141). Surface the same clean, user-facing error
	// that UPDATE produces via BindUpdateConstraints() (issue #140) so both DML paths behave
	// consistently.
	//
	// pk_info_ was published by the constructor (spec 084 D5). Read pk_loaded_
	// with acquire ordering, matching GetVirtualColumns().
	if (object_type_ == MSSQLObjectType::VIEW) {
		throw BinderException("MSSQL: UPDATE/DELETE/MERGE is not supported on views. '%s.%s' is a view.",
							  schema.name.c_str(), name.c_str());
	}

	// pk_info_ is read only once pk_loaded_ is observed true (spec 052); the
	// constructor publishes it (spec 084 D5), so the unloaded branch is not
	// expected -- but it must not read.
	if (!pk_loaded_.load(std::memory_order_acquire)) {
		throw BinderException("MSSQL: UPDATE/DELETE on '%s.%s': its rowid key has not been read yet",
							  schema.name.c_str(), name.c_str());
	}
	if (!pk_info_.exists) {
		if (!UsesKeylessKey()) {
			// No row id: an UPDATE / DELETE is refused by name when it is planned
			// (PlanKeylessDml, the same words this used to throw at bind), and a
			// MERGE needs none -- it runs on the server through #src (spec 080 D4).
			return {};
		}
		// Rung 3: every column, in table order, as hidden virtual columns
		// (catalog/mssql_keyless_key.hpp); the operator finds them as the last
		// columns of its chunk.
		vector<column_t> key_columns;
		for (auto &col : columns_.Physical()) {
			key_columns.push_back(mssql::KeylessKeyColumn(col.Physical().index));
		}
		return key_columns;
	}

	return TableCatalogEntry::GetRowIdColumns();
}

string MSSQLTableEntry::KeylessKeyRefusal() const {
	if (object_type_ == MSSQLObjectType::VIEW) {
		return "A view has no key.";
	}
	if (!pk_loaded_.load(std::memory_order_acquire) || pk_info_.exists) {
		return "";
	}
	const auto caps = catalog.Cast<MSSQLCatalog>().GetDmlCapabilities();
	if (caps.IsSynapse()) {
		// Issue #437: Synapse's own reason, as RefuseKeyedDmlOnSynapse gives it.
		return "Azure Synapse refuses UPDATE / DELETE through the catalog: its PRIMARY KEY and UNIQUE constraints "
			   "are NOT ENFORCED, so a key can match rows the statement did not select. Use mssql_exec() to run the "
			   "statement on the server.";
	}
	if (!caps.keyless_dml) {
		return caps.platform == mssql::DmlPlatform::Fabric
				   ? "Keying a table by all its columns is not available on Fabric Warehouse yet."
				   : "Keying a table by all its columns is not available on this platform.";
	}
	for (const auto &col : mssql_columns_) {
		switch (mssql::IsRoundTripExactForKey(col.sql_type_name, col.scale, col.comparison_differs,
											  col.ReadsDatetime2Truncated())) {
		case mssql::KeyFidelity::Exact:
			break;
		case mssql::KeyFidelity::NotRead:
			return "It cannot be keyed by all its columns either: column '" + col.name + "' has type " +
				   col.sql_type_name + ", which the catalog does not read in a form that identifies a row.";
		case mssql::KeyFidelity::NotRoundTrip:
			return "It cannot be keyed by all its columns either: column '" + col.name + "' has type " +
				   mssql::SpelledKeyType(col.sql_type_name, col.scale, col.ReadsDatetime2Truncated()) +
				   ", whose value does not survive the round trip through DuckDB (see issue #358).";
		}
	}
	return "";
}

string MSSQLTableEntry::KeylessSuffix() const {
	const auto why = KeylessKeyRefusal();
	return why.empty() ? string() : " " + why;
}

string MSSQLTableEntry::NoKeyRefusal(const string &verb) const {
	// On Synapse the platform is the reason, not the missing key: "add a
	// primary key" would be advice that does not help (review of the Fabric
	// DML work).
	if (catalog.Cast<MSSQLCatalog>().GetDmlCapabilities().IsSynapse()) {
		return "MSSQL: " + verb + " on '" + schema.name.GetIdentifierName() + "." + name.GetIdentifierName() +
			   "': " + KeylessKeyRefusal();
	}
	return pk_info_.RowIdRefusal(schema.name.GetIdentifierName(), name.GetIdentifierName(), verb,
								 catalog.GetName().GetIdentifierName()) +
		   KeylessSuffix();
}

bool MSSQLTableEntry::UsesKeylessKey() const {
	return object_type_ != MSSQLObjectType::VIEW && pk_loaded_.load(std::memory_order_acquire) && !pk_info_.exists &&
		   KeylessKeyRefusal().empty();
}

}  // namespace duckdb
