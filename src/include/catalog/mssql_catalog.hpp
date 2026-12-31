#pragma once

#include <set>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "catalog/mssql_catalog_filter.hpp"
#include "catalog/mssql_metadata_cache.hpp"
#include "catalog/mssql_statistics.hpp"
#include "catalog/mssql_table_options.hpp"
#include "dml/mssql_dml_capabilities.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "mssql_storage.hpp"
#include "query/mssql_describe_cache.hpp"
#include "query/mssql_result_stream.hpp"
#include "query/mssql_simple_query.hpp"
#include "tds/tds_connection_pool.hpp"

namespace duckdb {

//===----------------------------------------------------------------------===//
// Forward declarations
//===----------------------------------------------------------------------===//

class MSSQLSchemaEntry;
class MSSQLTableEntry;
class MSSQLStatisticsProvider;
class MSSQLTransactionMetadata;
class PhysicalPlanGenerator;
class LogicalCreateTable;
class LogicalInsert;
class LogicalDelete;
class LogicalUpdate;

namespace mssql {
struct WrittenQuery;
namespace azure {
class CatalogToken;
}  // namespace azure
}  // namespace mssql

//===----------------------------------------------------------------------===//
// MSSQLCatalog - DuckDB catalog representing an attached SQL Server database
//
// This catalog provides read and optional write access to SQL Server tables
// and views via the DuckDB catalog API. It integrates with the TDS connection
// pool and metadata cache for efficient query execution.
//
// Write access (DDL operations) can be disabled by attaching with READ_ONLY.
//===----------------------------------------------------------------------===//

//! What Initialize does with the server at ATTACH (issue #324). Passed to
//! the constructor, not set afterwards: an order-dependent setter called
//! after Initialize would be ignored without a word (review of #386).
struct MSSQLCatalogStartup {
	//! Validate the credentials now by taking the pool's first connection
	//! -- the login IS the check, and the connection stays in the pool.
	//! Off under lazy_validation.
	bool validate = false;
	//! Dial / login-read timeout for that first connection; 0 inherits
	//! mssql_connection_timeout (mssql_attach_validation_timeout).
	int validation_timeout_seconds = 0;
	//! Open mssql_min_connections up front, concurrently (Prewarm). Off
	//! under lazy_validation.
	bool prewarm = false;
	//! Spec 079 D6 (revised 2026-12-17): the `remote_pushdown` ATTACH option, 1 / 0, -1 unset -- the middle rung
	//! of MSSQLCatalog::RemotePushdownOn (the session's SET above it, SET GLOBAL below).
	int8_t remote_pushdown = -1;
	//! The `maxdop` ATTACH option, -1 unset -- the middle rung of MSSQLCatalog::Maxdop.
	int64_t maxdop = -1;
	//! Spec 092 D4: mssql_client_transcode (or the client_transcode ATTACH option,
	//! which wins) as it stood at ATTACH. One catalog must not mix the two forms:
	//! the raw-scan types and the describe cache would disagree.
	bool client_transcode = true;
	//! Spec 093 D8: mssql_datetime2_7_as (or the connection's datetime2_7_as -- the
	//! ATTACH option, a secret, a connection string, a URI -- which wins) as it stood at ATTACH -- the type this
	//! catalog's datetime2(7) columns are read as for its life (column types, keys, filters, the 079 vehicle's types).
	MSSQLDatetime2Read datetime2_read = MSSQLDatetime2Read::Nanoseconds;
	//! Spec 093 T5: the geometry_as ATTACH option -- what this catalog's geometry / geography columns are
	//! read as for its life (column types, the stream's kernel, a raw scan's types).
	tds::GeometryAs geometry_as = tds::GeometryAs::Geometry;
	//! The `native_types` ATTACH option: 1 / 0 over mssql_catalog_native_types
	//! for this catalog's life, -1 = unset (the setting decides, read where it
	//! always was). DuckLake's METADATA_PARAMETERS reaches ATTACH options, not
	//! settings, and the setting is GLOBAL: turning it off for a metadata
	//! catalog must not change the user's own catalogs.
	int8_t native_types = -1;
	//! Spec 093 T6: the spatial_validate ATTACH option, 1 / 0 over mssql_spatial_validate, -1 unset.
	int8_t spatial_validate = -1;
	//! Issue #752: the skip_on_error ATTACH option -- a listing of this catalog whose metadata cannot be read
	//! goes on without it, with a WARNING, instead of failing (MSSQLCatalog::ListGuarded).
	bool skip_on_error = false;
	//! TEST ONLY (spec 080): mssql_test_dml_platform as it stood at ATTACH --
	//! "fabric" / "synapse" / "sqlserver" make GetDmlCapabilities answer for
	//! that platform, so its DML forms run against a SQL Server; empty = the
	//! host test decides.
	string dml_platform;
	//! TEST ONLY (review of #818): mssql_test_skip_server_properties as it stood at ATTACH -- the ATTACH query's
	//! EngineEdition and ProductMajorVersion are dropped, as when it had no connection, so the read on the first
	//! connection opened after it (MSSQLServerProperties) runs against a SQL Server.
	bool skip_server_properties = false;
};

//! SERVERPROPERTY('EngineEdition') and ProductMajorVersion of the server behind a catalog, -1 each until read: by the
//! ATTACH query or, when it did not read them (no connection -- a lazy ATTACH before the server was up -- or its query
//! failed), once, on the first connection the pool opens after it (the pool's factory, `read_on_connect`), or by
//! EnsureServerProperties before a DML. Shared with the factory, which holds no pointer to the catalog (owner, review
//! of #818: no read at a statement, no retry).
struct MSSQLServerProperties {
	std::atomic<int32_t> engine_edition{-1};
	std::atomic<int32_t> product_major_version{-1};
	//! Whether the two were read.
	std::atomic<bool> read{false};
	//! Set once the ATTACH's own read is done; the first connection opened after it clears it and reads them, if
	//! they are unread.
	std::atomic<bool> read_on_connect{false};
};

class MSSQLCatalog : public Catalog {
public:
	// Constructor (spec 047: catalog owns its connection pool; sole strong ref —
	// see connection_pool_ member comment).
	// @param pool_config Pool sizing/timeout configuration translated from DuckDB settings.
	// @param fedauth_token_utf16le The manual access token (UTF-16LE); empty for every other way to
	//        authenticate (an Azure secret's token is the CatalogToken's). Captured by the pool factory.
	// @param catalog_enabled When false, catalog integration is disabled (raw query mode only via
	// mssql_scan/mssql_exec)
	MSSQLCatalog(AttachedDatabase &db, const string &context_name, shared_ptr<MSSQLConnectionInfo> connection_info,
				 tds::PoolConfiguration pool_config, std::vector<uint8_t> fedauth_token_utf16le, AccessMode access_mode,
				 bool catalog_enabled = true, MSSQLCatalogStartup startup = MSSQLCatalogStartup());

	// noexcept (spec 047 T046k): defaulted body destructs the per-catalog
	// pool (catalog holds the sole strong reference) and other owned members,
	// each of whose destructors is also `noexcept`. Marked explicit for
	// grep-ability and to keep the teardown contract loud: a throw here during
	// `~AttachedDatabase` unwind would invoke std::terminate.
	~MSSQLCatalog() noexcept override;

	//===----------------------------------------------------------------------===//
	// Required Catalog Overrides
	//===----------------------------------------------------------------------===//

	void Initialize(bool load_builtin) override;

	string GetCatalogType() override;

	//! SQL Server's default schema, not DuckDB's `main`.
	//!
	//! The base Catalog answers `main`, which no SQL Server database has, so
	//! anything that resolves an unqualified name through the catalog's default
	//! fails with "Schema 'main' not found in MSSQL database". ducklake hits this
	//! on ATTACH — DuckLakeTransaction::GetDefaultSchemaName() asks for it before
	//! any table exists — and issue #129 shows a user working around it by
	//! CREATEing a schema literally called `main` on the server.
	//!
	//! `dbo` unless the `default_schema` option names another (issue #322: ATTACH
	//! option > connection string / URI / secret). Not a per-login SCHEMA_NAME()
	//! lookup: that would put a round trip on ATTACH, need an answer on the
	//! lazy-validation path where no connection has been made yet, and still be
	//! wrong for such a login -- SQL Server resolves an unqualified name through
	//! the login's default schema THEN `dbo`, while DuckDB has a single default,
	//! so following the login's default would break unqualified references to
	//! `dbo` objects. Whoever wants another default says so.
	//!
	//! On the duckdb 2.0 line the return type is optional<Identifier>, and the
	//! three answers are distinct: a value means "probe this schema for
	//! unqualified names", nullopt means "this catalog HAS no default, never
	//! probe", and an empty Identifier means "unspecified" elsewhere in the
	//! catalog. We mean the first, so this returns the configured name (`dbo`
	//! by default) and neither of the empty forms. (The v0.2.x line on duckdb 1.5.5 returns a plain
	//! string; that is the only difference between the two ports.)
	optional<Identifier> GetDefaultSchema() const override;

	//! A metadata cache for one explicit transaction (issue #380), configured
	//! like the shared one -- filters, collation, timeouts -- but owned by the
	//! transaction, so what it loads on the pinned connection never reaches
	//! another connection.
	unique_ptr<MSSQLMetadataCache> CreateTransactionMetadataCache(ClientContext &context,
																  const shared_ptr<mssql::TransactionMemory> &memory);

	//! mssql_catalog_cache_ttl = -1: nothing read by one statement serves the next.
	bool MetadataPerStatement() const;
	//! Whether metadata is read into, and from, the transaction's own layer (MSSQLTransactionMetadata): in an explicit
	//! transaction, and in an autocommit statement under -1, whose layer ends with it.
	bool UsesTransactionMetadata(ClientContext &context) const;

	//! Record that the context's explicit transaction changed a table, a schema
	//! (empty table) or possibly anything (empty schema): the transaction stops
	//! trusting the shared cache for it, and its end invalidates it there. A
	//! no-op in autocommit, where the shared invalidation next to every call
	//! site is the whole story.
	void NoteTransactionChange(ClientContext &context, const string &schema = string(), const string &table = string());

	//! At COMMIT and ROLLBACK: invalidate in the shared cache what the
	//! transaction changed. Another connection may have loaded the committed
	//! state of those names while the transaction was open; after COMMIT that
	//! state is stale.
	void ForgetTransactionChanges(MSSQLTransactionMetadata &metadata);
	//! MSSQLTransactionMetadata::MarkChangedLocally for the current transaction;
	//! a no-op in autocommit.
	void NoteTransactionChangeLocally(ClientContext &context);

	//! Issue #383: at COMMIT and ROLLBACK, publish into the shared metadata
	//! cache what the transaction loaded on its pinned connection and did not
	//! change -- committed state, already in memory, so no round trip (review
	//! of #386: the reload it replaces ran a metadata query on COMMIT's path,
	//! where another session's uncommitted DDL could hold it for the metadata
	//! timeout). Not what it changed (forgotten instead, as before), nothing
	//! after a change it cannot see through, nothing under READ UNCOMMITTED
	//! (its reads may be uncommitted state), nothing the table filter hides,
	//! and nothing if the shared cache was invalidated since the transaction
	//! began loading (PublishTableMetadata) -- which any DDL through the
	//! catalog does, the transaction's own included: coarse on purpose, and a
	//! DDL-free transaction, the common one, is unaffected. The schema list it
	//! loaded goes with it (PublishSchemaNames), and each table's row count
	//! with the table. A pool of one is no
	//! exception: nothing is dialled.
	void PublishTransactionMetadata(MSSQLTransactionMetadata &metadata) noexcept;

	//! Spec 096 § D0b: the catalog's own Azure AD token, made by ATTACH; set
	//! before Initialize, whose pool factory asks it for every login's token.
	void SetCatalogToken(std::shared_ptr<mssql::azure::CatalogToken> token) {
		catalog_token_ = std::move(token);
	}
	const std::shared_ptr<mssql::azure::CatalogToken> &GetCatalogToken() const {
		return catalog_token_;
	}

	//! Why the ATTACH-time Prewarm opened fewer than mssql_min_connections, or
	//! "" -- for the ATTACH to log; the pool itself stays healthy.
	const string &GetPrewarmShortfall() const {
		return prewarm_shortfall_;
	}
	//! The `native_types` ATTACH option (1 / 0), or -1 when the ATTACH did not
	//! give one. Read through MSSQLReportsNativeTypes, never directly.
	int8_t GetNativeTypesOption() const {
		return startup_.native_types;
	}
	//! mssql_preload_catalog's body, and the `preload` ATTACH option's (issue
	//! #324: run by the ATTACH itself, where DuckLake's METADATA_PARAMETERS can
	//! reach it and a function call cannot) -- ONE implementation, so both keep
	//! the #380 refusal inside a transaction and the session's cache settings
	//! (review of #386: the ATTACH copy had dropped both). `caller` names the
	//! entry point in the errors. Throws on failure: it was asked for.
	void Preload(ClientContext &context, const string &schema_name, const char *caller, idx_t &schema_count,
				 idx_t &table_count, idx_t &column_count);

	//! The pool's connection limit, fixed at ATTACH.
	idx_t GetConnectionLimit() const;

	//! The statement sent before BEGIN TRANSACTION on the connection a DuckDB
	//! transaction pins (issue #331), or "" to send none -- the server's own
	//! default, which is what every transaction ran at before the option.
	//! `transaction_isolation` decides; `auto` means SNAPSHOT when this database
	//! has ALLOW_SNAPSHOT_ISOLATION ON (probed at ATTACH, in the same query as
	//! the collation) and nothing otherwise, including when the probe could not
	//! say. A Fabric Warehouse gets nothing whatever was asked: it enforces
	//! snapshot isolation on every transaction and ignores the SET. `auto` on
	//! Synapse gets nothing: its only settable level is READ UNCOMMITTED.
	string TransactionIsolationStatement() const;

	//! The statement that puts a fresh session's level back once the
	//! transaction has ended -- "SET TRANSACTION ISOLATION LEVEL READ COMMITTED"
	//! when TransactionIsolationStatement is not empty, else "". SQL Server keeps
	//! the level across the pool's RESET_CONNECTION (issue #331), so the
	//! transaction manager sends it before the connection goes back to the pool.
	string TransactionIsolationRestoreStatement() const;

	//! Refuses at ATTACH what the server would refuse only later: an explicit
	//! `snapshot` against a database the probe found with
	//! ALLOW_SNAPSHOT_ISOLATION OFF. BEGIN succeeds there and the first read of
	//! a user table inside the transaction fails (error 3952), so without this
	//! the error would surface in the middle of the user's first transaction.
	void CheckTransactionIsolation() const;

	//! Serializes materialized catalog scans against each other (issue #239).
	//!
	//! R2 drains a scan inside InitGlobal so the pinned connection is Idle again
	//! before the next scan starts — which is enough at threads = 1, where DuckDB
	//! initializes the two sources in sequence. With threads > 1 the two
	//! InitGlobals run CONCURRENTLY and the drain has not happened yet when the
	//! second one sends its batch: the failure becomes a torn stream
	//! ("Connection closed while waiting for COLMETADATA") instead of the clean
	//! "not in Idle state". Materialization alone cannot fix that, because the
	//! race is between the initializations, not inside them.
	//!
	//! So a materialized scan holds a lock from before its batch until after its
	//! drain, and a sink takes it before it uses the connection. The lock is
	//! the one of the connection they share (MaterializeMutexFor): inside a
	//! transaction the transaction's own -- its pinned connection is shared by
	//! nothing else, so scans of other DuckDB connections, each on its own
	//! pinned connection, never wait for it (issue #409: one lock per catalog
	//! serialised every transaction in the process); in autocommit this one, the
	//! catalog's, for the pool of one connection every statement shares.
	std::mutex &MaterializeMutexFor(ClientContext &context);

	optional_ptr<SchemaCatalogEntry> LookupSchema(CatalogTransaction transaction, const EntryLookupInfo &schema_lookup,
												  OnEntryNotFound if_not_found) override;

	void ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) override;
	//! DuckDB's own pruning, and the count of what survives kept for the query, so a lookup by
	//! name budgets across every schema it will be asked about (MSSQLSchemaEntry::Scan).
	vector<reference<SchemaCatalogEntry>> GetSchemasForScan(ClientContext &context,
															const SchemaScanFilters &filters) override;

	//! Issue #752: runs `list`, a listing of this catalog (its schemas, a schema's tables). DuckDB's listings of
	//! every catalog -- duckdb_tables(), SHOW ALL TABLES, information_schema, a binder's "did you mean" -- walk
	//! them in one loop that one failure ends, so a catalog whose metadata could not be read (a server out of
	//! reach, a lost connection, a metadata query that failed: an IO or connection error) failed all of them.
	//! Such a failure is rethrown naming the ways out -- DETACH, or the skip_on_error ATTACH option --, or under
	//! skip_on_error logged as a WARNING and the rest of the catalog's listing skipped for the query: what was
	//! listed before it stays. Statements that list this catalog alone (SHOW TABLES FROM it, EXPORT DATABASE,
	//! COPY FROM DATABASE) cannot be told from the others here and are skipped alike. Anything else passes as it
	//! is: an interrupt, an internal error, and any failure in a transaction on this catalog's pinned connection
	//! (which it may have cost the transaction).
	void ListGuarded(ClientContext &context, const std::function<void()> &list);
	//! ScanSchemas' body, under ListGuarded.
	void ScanSchemasUnguarded(ClientContext &context, const std::function<void(SchemaCatalogEntry &)> &callback);

	optional_ptr<CatalogEntry> CreateSchema(CatalogTransaction transaction, CreateSchemaInfo &info) override;

	//===----------------------------------------------------------------------===//
	// DML Planning (all throw - writes not supported)
	//===----------------------------------------------------------------------===//

	PhysicalOperator &PlanInsert(ClientContext &context, PhysicalPlanGenerator &planner, LogicalInsert &op,
								 optional_ptr<PhysicalOperator> plan) override;

	PhysicalOperator &PlanCreateTableAs(ClientContext &context, PhysicalPlanGenerator &planner, LogicalCreateTable &op,
										PhysicalOperator &plan) override;

	PhysicalOperator &PlanDelete(ClientContext &context, PhysicalPlanGenerator &planner, LogicalDelete &op,
								 PhysicalOperator &plan) override;

	PhysicalOperator &PlanUpdate(ClientContext &context, PhysicalPlanGenerator &planner, LogicalUpdate &op,
								 PhysicalOperator &plan) override;

	//! A refusal by name (spec 080 D4): a MERGE into a catalog table is pushed
	//! whole (PR 4a) or staged through #src by MSSQLOptimizer's pre-optimize
	//! hook (PR 4b, dml/merge/), so a LogicalMergeInto reaches planning only
	//! when DuckDB skipped the extension's optimizer.
	PhysicalOperator &PlanMergeInto(ClientContext &context, PhysicalPlanGenerator &planner, LogicalMergeInto &op,
									PhysicalOperator &plan) override;

	unique_ptr<LogicalOperator> BindCreateIndex(Binder &binder, CreateStatement &stmt, TableCatalogEntry &table,
												unique_ptr<LogicalOperator> plan) override;

	//===----------------------------------------------------------------------===//
	// Catalog Information
	//===----------------------------------------------------------------------===//

	DatabaseSize GetDatabaseSize(ClientContext &context) override;

	bool InMemory() override;

	string GetDBPath() override;

	//===----------------------------------------------------------------------===//
	// Detach Hook
	//===----------------------------------------------------------------------===//

	void OnDetach(ClientContext &context) override;

	//===----------------------------------------------------------------------===//
	// MSSQL-specific Accessors
	//===----------------------------------------------------------------------===//

	// Get connection pool for this catalog
	tds::ConnectionPool &GetConnectionPool();

	// Weak handle to the pool for result streams (issue #178 review). Lets
	// ~MSSQLResultStream release its connection without dereferencing the
	// catalog: lock() failure (catalog torn down) degrades to dropping the
	// connection — a safe failure mode instead of UB on a dangling pointer.
	weak_ptr<tds::ConnectionPool> GetConnectionPoolHandle() const;

	// Get metadata cache
	MSSQLMetadataCache &GetMetadataCache();

	//! Spec 102 D6b: what keeps the cache's columns and the table entries, and counts them; the instance's.
	const shared_ptr<mssql::MetadataPool> &GetMetadataPool() const {
		return metadata_pool_;
	}

	// Get statistics provider
	MSSQLStatisticsProvider &GetStatisticsProvider();
	//! Spec 081: the declared types of `columns :=` this catalog's unsafe scans
	//! parsed (mssql_functions.cpp's ParseDeclaredType decides what may be kept).
	//! Per catalog, never per process: nothing is shared between database
	//! instances, and a DETACH drops it.
	bool TryGetDeclaredType(const string &text, LogicalType &out) {
		std::lock_guard<std::mutex> lock(declared_types_mutex_);
		auto it = declared_types_.find(text);
		if (it == declared_types_.end()) {
			return false;
		}
		out = it->second;
		return true;
	}
	void StoreDeclaredType(const string &text, const LogicalType &type) {
		std::lock_guard<std::mutex> lock(declared_types_mutex_);
		if (declared_types_.size() >= 1024) {
			declared_types_.clear();
		}
		declared_types_.emplace(text, type);
	}

	mssql::DescribeCache &GetDescribeCache() {
		return describe_cache_;
	}

	// Get database default collation
	const string &GetDatabaseCollation() const;

	//! Spec 080 D0: the DML forms this server takes. The platform is the host
	//! test's; EngineEdition / ProductMajorVersion (read at ATTACH with the
	//! collation, -1 when unread) decide only IS NOT DISTINCT FROM.
	mssql::DmlCapabilities GetDmlCapabilities() const;

	//! Issue #437: EngineEdition 6 is what tells a Synapse dedicated pool
	//! behind a foreign host name, and an UPDATE / DELETE there must be
	//! refused (its keys are NOT ENFORCED). When the ATTACH query did not read
	//! the properties, read them now, once, on the statement's connection; if
	//! they cannot be read, refuse rather than take the server for SQL Server.
	void EnsureServerProperties(ClientContext &context, const char *verb);

	//! Whether this catalog's platform comes from its EngineEdition: no mssql_test_dml_platform emulation, and a host
	//! the host test does not place as Fabric or Synapse (DmlCapabilities::Resolve then decides by 6 / 11).
	bool PlatformFromEngineEdition() const {
		return startup_.dml_platform.empty() && connection_info_ && !connection_info_->IsFabricEndpoint() &&
			   !connection_info_->IsSynapseEndpoint();
	}

	//! Did this server grant the LOGIN7 UTF8SUPPORT feature (issue #225)?
	//! Every connection in the pool asks for the same thing, so one observation
	//! answers for all of them; it is taken from an already-logged-in pooled
	//! connection and cached, never by opening one for the question.
	//!
	//! Tri-state on purpose. Callers that pick a column's collation from this
	//! must not read a failure to observe as "declined": that answer creates a
	//! code-page column, which loses data silently and permanently, so a
	//! transient pool timeout would become table corruption.
	enum class Utf8Support : uint8_t { Unknown, Declined, Granted };
	Utf8Support UTF8SupportState();
	//! The answer a login has already given, or Unknown -- never borrows a
	//! connection (a scan on a pool of one in a transaction would wait out
	//! the acquire timeout for it). For a choice whose safe side is "not
	//! granted": how a char(n) column is read (issue #405).
	Utf8Support UTF8SupportObserved() const;
	//! Are this catalog's code-page columns read as bytes and transcoded on the
	//! client (spec 092 D4)? Fixed at ATTACH.
	bool ClientTranscode() const {
		return startup_.client_transcode;
	}
	//! How this catalog reads datetime2(7) (spec 093 D8). Fixed at ATTACH.
	MSSQLDatetime2Read Datetime2Read() const {
		return startup_.datetime2_read;
	}
	//! What this catalog reads geometry / geography as (spec 093 T5). Fixed at ATTACH.
	//! Spec 093 T6: the spatial_validate ATTACH option (1 / 0), -1 when unset (the setting decides).
	int8_t SpatialValidateOption() const {
		return startup_.spatial_validate;
	}
	tds::GeometryAs GeometryAs() const {
		return startup_.geometry_as;
	}
	//! Records a logged-in connection's answer when none is cached yet -- a
	//! lazily validated ATTACH learns it from its first connection (#405).
	void NoteUtf8Support(bool acked) {
		if (utf8_support_acked_.load(std::memory_order_relaxed) < 0) {
			utf8_support_acked_.store(acked ? 1 : 0, std::memory_order_relaxed);
		}
	}
	//! Spec 094 P1 (review of #770): does this catalog read a float32 vector(n) as the bytes it is stored in --
	//! every login so far granted VECTORSUPPORT? Without it a float32 vector arrives as JSON text of 8 significant
	//! digits, about 1.5 % of its elements one ulp from the stored value (V2), so DuckDB's distance is not
	//! computed from the server's inputs and D2's bounds do not cover the two. False before any login and after
	//! one that was not granted it (mssql_vector_support false at ATTACH, a server that does not grant it).
	bool ReadsVectorBytes() const {
		return vector_support_seen_->load(std::memory_order_relaxed) == 1;
	}

	//! Spec 098: true for the FIRST caller, false ever after. A login's warning (a strict login the server
	//! acknowledged as another TDS version than 8.0) is logged once for the catalog, not once per pooled
	//! connection: they all say the same thing.
	bool ClaimLoginWarning() {
		return !login_warning_logged_.exchange(true, std::memory_order_relaxed);
	}

	//! Spec 060: the collation to give varchar columns a statement is about to
	//! create, or empty for "emit no COLLATE clause". Every path that creates a
	//! table — CREATE TABLE, CTAS, COPY — must reach the same answer, so the rule
	//! lives here rather than three times over: an empty mssql_utf8_collation is
	//! the documented opt-out, a database default that is already UTF-8 (Fabric)
	//! is inherited rather than overridden, and a server that declined
	//! UTF8SUPPORT gets an error instead of a silently lossy column.
	//! @param wants_varchar false short-circuits to empty — the overwhelmingly
	//!        common case, where nothing asked for a single-byte column.
	//! @param target_is_temp a #temp table lives in tempdb and inherits TEMPDB's
	//!        collation, not the database's, so the "already UTF-8, inherit"
	//!        shortcut does not hold for it.
	string ResolveVarcharCollation(ClientContext &context, bool wants_varchar, bool target_is_temp = false);

	//! Does this endpoint have no NVARCHAR at all? True on Fabric Data Warehouse,
	//! which stores tables as Delta Parquet and has no UTF-16 type to map onto:
	//! its own documentation says to use char/varchar instead, and `CREATE TABLE
	//! (v nvarchar(50))` is refused with "not supported in this edition".
	//! Verified against a live warehouse, not inferred from the docs.
	bool RequiresSingleByteText() const;

	//! Spec 060 / issue #225 (write side): the collation to name in the INSERT
	//! BULK column list for a single-byte column, or empty for "keep it on the
	//! UTF-16 wire". A DIFFERENT question from ResolveVarcharCollation, which
	//! answers what goes in the DDL: there, empty means "inherit the database's",
	//! which is right and cheap. On the wire nothing is inherited — the server
	//! reads the payload by the collation in the statement text, so sending UTF-8
	//! needs a UTF-8 name, and the database's own is the one to use when the DDL
	//! did not need to say anything. Empty when the database is a code page,
	//! which keeps such a target on the transcoding path where it belongs.
	string WireVarcharCollation(const string &ddl_collation) const;

	//! Spec 060: refuse a string type this server cannot store, before it reaches
	//! the DDL. On Fabric that is any NVARCHAR annotation, and any collation
	//! outside the two it supports — both UTF-8, and fixed when the warehouse was
	//! created. Everywhere else this is a no-op.
	void ValidateStringTargets(const vector<LogicalType> &types);
	//! The type a CTAS or a creating COPY makes a column of, for its source's type. As it
	//! is, but on Fabric, where it may name what a warehouse does not have
	//! (codec::FabricStringType). CREATE TABLE states its types and is validated instead.
	LogicalType CreatedColumnType(const LogicalType &type) const;

	//! Spec 060: refuse table properties this server cannot apply. A Fabric
	//! warehouse stores tables as Delta Parquet: it has no indexes of any kind
	//! and no page compression, so table_kind, clustered_index and
	//! data_compression all fail there — with server messages that name neither
	//! the option the user wrote nor the reason. Elsewhere this is a no-op.
	void ValidateTableOptions(const MSSQLTableOptions &options);

	//! Spec 060 D5: accept `CREATE TABLE ... WITH (...)`. DuckDB parses the
	//! clause into CreateTableInfo::options for every catalog and the base
	//! implementation rejects it; SQL Server has real table properties to put
	//! there — the table's shape and its compression. The option NAMES are
	//! validated where they are applied, so an unsupported one is still an error
	//! rather than a silently ignored request.
	ErrorData SupportsCreateTable(BoundCreateTableInfo &info) override;

	//===--------------------------------------------------------------------===//
	// Remote pushdown (spec 079)
	//===--------------------------------------------------------------------===//
	//! IS_REMOTE and EXECUTE_QUERY_NODE always (D6, revised 2026-12-17: a session can turn pushdown on over the
	//! ATTACH option, so the catalog is one the rewriter asks; RemotePushdownOn declines per statement in the dry
	//! run); never EXECUTE_STATEMENT or CONNECT.
	bool Supports(RemoteCapability capability) const override;
	//! Whether a statement of this session goes to the rewriter (owner, 2026-12-17): the session's own
	//! `SET mssql_remote_pushdown`, else the `remote_pushdown` ATTACH option, else SET GLOBAL.
	bool RemotePushdownOn(ClientContext &context) const;
	//! `OPTION (MAXDOP n)` for the statements this catalog writes, 0 for none (mssql::WithMaxdop): the session's
	//! own `SET mssql_maxdop`, else the `maxdop` ATTACH option, else SET GLOBAL. Only on a server documented to take
	//! the hint (mssql::MaxdopSupportOf: SQL Server, Azure SQL Database, Managed Instance, a SQL database in Fabric,
	//! by EngineEdition): never on Fabric's Warehouse / SQL analytics endpoint or Synapse, by the host test or
	//! EngineEdition -- a SET for a SQL Server catalog must not reach one attached beside it. An EngineEdition not
	//! read (MSSQLServerProperties) takes no hint. A hint not sent is a WARNING, once per catalog, claimed only where
	//! the log takes it (a log turned on later still says it).
	int64_t Maxdop(ClientContext &context);
	//! The rewriter's dry run (D1). RemoteExecute cannot decline, so every
	//! refusal happens here. The base class answers `true` to all four, which
	//! would hand the rewriter statements this catalog cannot render.
	bool SupportsPushdown(const ParsedExpression &expression) override;
	bool SupportsPushdown(const TableRef &ref) override;
	bool SupportsPushdown(const QueryNode &node) override;
	bool SupportsPushdown(const SQLStatement &statement) override;
	//! The schema a pushed statement's base table is in: the default schema
	//! when it names none; `stripped` once the rewriter removed the catalog.
	string PushdownSchemaOf(const BaseTableRef &ref, bool stripped) const;
	//! Whether every search-path entry of this catalog is its default schema,
	//! so an unqualified name binds where the rewriter looked it up.
	bool SearchPathIsDefaultSchema(ClientContext &context) const;
	//! The query wrote `ref` without a schema (`t` or `db.t`), by the name
	//! noted before the rewriter's strip.
	bool WrittenWithoutSchema(const BaseTableRef &ref) const;
	struct PushdownTable {
		MSSQLTableEntry *entry = nullptr;
		ClientContext *context = nullptr;
		shared_ptr<MSSQLTableEntry> keep_entry;	 // held while the writer runs
		shared_ptr<ClientContext> keep_context;
	};
	//! The table a pushed base-table reference names: looked up with
	//! `context` when there is one, else the entry this thread noted.
	PushdownTable ResolvePushdownTable(const BaseTableRef &ref, optional_ptr<ClientContext> context);
	//! Spec 079: the writer's run over `node` -- the dry run and the kept one.
	bool WritePushdown(const QueryNode &node, mssql::WrittenQuery &out, string &why,
					   optional_ptr<ClientContext> context = nullptr);
	//! The writer over `node` with every base table it names resolved: a
	//! SELECT's (SQLWriter::Write) or, `dml`, an UPDATE / DELETE's (WriteDml).
	bool WriteResolved(const QueryNode &node, mssql::WrittenQuery &out, string &why,
					   optional_ptr<ClientContext> context, bool dml);
	//! Spec 080 D1: an UPDATE / DELETE written whole for the server, or false
	//! -- read-only, Synapse, mssql_dml_pushdown off, or no exact form. The dry
	//! run and RemoteExecute's run; RemoteExecute cannot hand a DML back.
	bool WriteDmlPushdown(const QueryNode &node, mssql::WrittenQuery &out, string &why,
						  optional_ptr<ClientContext> context = nullptr);
	//! Spec 080 D1: `mssql_dml(…)` for a written UPDATE / DELETE.
	unique_ptr<TableRef> DmlVehicleFor(mssql::WrittenQuery &written);
	//! D3: the node as a call of mssql_scan_params / mssql_scan; lazy.
	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) override;
	//! PR E1: the vehicle (`mssql_scan_params(…)`, a cast projection over it
	//! where a type is cast back) for a written statement.
	unique_ptr<TableRef> VehicleFor(mssql::WrittenQuery &written);
	//! A node that renders AND gains over the catalog scan, written.
	bool WritePushablePart(const QueryNode &node, mssql::WrittenQuery &written, optional_ptr<ClientContext> context,
						   const vector<string> &scope, bool nested);
	//! Whether a node nested in `node` would be pushed; `scope` holds the CTE
	//! names visible from outside it.
	//! `keep`: `node` is a set operation whose children an enclosing set
	//! operation's ORDER BY / DISTINCT ON binds against -- they stay.
	bool HasPushablePart(const QueryNode &node, const vector<string> &scope, bool keep = false);
	//! Push every nested part that renders and gains, in place.
	void PushNestedParts(ClientContext &context, QueryNode &node, const vector<string> &scope, bool keep = false);

	// Get connection info
	const MSSQLConnectionInfo &GetConnectionInfo() const;

	// Get catalog filter
	const MSSQLCatalogFilter &GetCatalogFilter() const;

	// Ensure cache is loaded (refresh if needed)
	void EnsureCacheLoaded(ClientContext &context);

	// Get context name
	const string &GetContextName() const;

	//===----------------------------------------------------------------------===//
	// Result Stream Registry (spec 047 / US3 — replaces process-wide
	// MSSQLResultStreamRegistry singleton; stream lifetime is now bounded by
	// the catalog's lifetime, so DETACH or per-instance teardown drops orphans
	// automatically.)
	//===----------------------------------------------------------------------===//

	// Register a result stream produced at Bind time and return a UUID handle
	// that survives Bind→InitGlobal copies of MSSQLScanBindData (DuckDB
	// BindData must be serializable; we store the UUID string, not the raw
	// pointer).
	std::string RegisterStream(std::unique_ptr<MSSQLResultStream> stream);

	// Retrieve and remove the stream registered under `uuid`. Returns nullptr
	// when the handle is absent (already retrieved, or never registered).
	// find+erase is atomic under one lock.
	std::unique_ptr<MSSQLResultStream> RetrieveStream(const std::string &uuid);

	//===----------------------------------------------------------------------===//
	// Access Mode (READ_ONLY Support)
	//===----------------------------------------------------------------------===//

	// Check if catalog is attached in read-only mode
	bool IsReadOnly() const;

	// Check write access and throw if read-only
	// Call this at the start of any DDL operation or mssql_exec
	// @param operation_name Optional operation name for error message
	void CheckWriteAccess(const char *operation_name = nullptr) const;

	// Get access mode
	AccessMode GetAccessMode() const;

	// Check if catalog integration is enabled
	// When false, only mssql_scan() and mssql_exec() can be used
	bool IsCatalogEnabled() const;

	//===----------------------------------------------------------------------===//
	// DDL Execution
	//===----------------------------------------------------------------------===//

	// Execute a DDL statement on SQL Server
	// @param context Client context
	// @param tsql T-SQL statement to execute
	// @param on_transaction_connection run it on the transaction's pinned
	//        connection, inside the transaction, whatever the pool size -- a
	//        CTAS that runs whole in the transaction (mssql_ctas_use_bcp =
	//        false, issue #451). Otherwise only on a pool of one (issue #419).
	// @throws on SQL Server error or connection failure
	void ExecuteDDL(ClientContext &context, const string &tsql, bool on_transaction_connection = false);
	//! A query on the connection ExecuteDDL would run a DDL on (issue #577: an ALTER COLUMN reads the
	//! column's declaration there first). A CatalogException with the server's error.
	SimpleQueryResult ExecuteCatalogQuery(ClientContext &context, const string &tsql);

	// Invalidate the metadata cache (forces refresh on next access)
	void InvalidateMetadataCache();

	// Invalidate a specific schema's table set (point invalidation)
	void InvalidateSchemaTableSet(const string &schema_name);

	// Invalidate a single table (point invalidation): re-fetch this table's columns and
	// re-check its existence, while keeping every other table's cached column metadata.
	void InvalidateTableEntry(const string &schema_name, const string &table_name);

	// Perform full cache refresh (for mssql_refresh_cache())
	// Unlike EnsureCacheLoaded() which only sets TTL, this does eager full refresh
	void RefreshCache(ClientContext &context);

protected:
	//===----------------------------------------------------------------------===//
	// Protected Override (required by Catalog)
	//===----------------------------------------------------------------------===//

	void DropSchema(ClientContext &context, DropInfo &info) override;

private:
	//! ExecuteDDL's choice of connection (the transaction's on a pool of one, else a pool connection), the
	//! batch run on it. Without keep_rows, what a DDL trigger returns is passed over.
	SimpleQueryResult RunOnDDLConnection(ClientContext &context, const string &tsql, bool on_transaction_connection,
										 bool keep_rows);
	//! The cache whose schema list a lookup reads and loads: the shared one, or
	//! inside a transaction the transaction's own when the shared list is not
	//! loaded or the transaction changed everything (issue #380).
	MSSQLMetadataCache &SchemaListCache(ClientContext *context);
	//! The session's mssql_catalog_cache_ttl and mssql_catalog_cache_limit put to use.
	void ApplyCacheSettings(ClientContext &context);

	//! See MaterializeMutexFor(): autocommit's lock. Not the transaction's
	//! connection_mutex_: that one guards the pinned-connection member accessors and is taken and released
	//! inside them, where this must span a whole batch-and-drain.
	std::mutex materialize_mutex_;

	// Issue #225: -1 = not observed yet, 0 = declined, 1 = granted.
	std::atomic<int8_t> utf8_support_acked_{-1};
	std::atomic<bool> login_warning_logged_{false};	 // see ClaimLoginWarning()
	//! Maxdop's WARNINGs, once per catalog for each reason (MaxdopWarning): a bit per reason logged.
	std::atomic<uint8_t> maxdop_warnings_logged_{0};

	//===----------------------------------------------------------------------===//
	// Internal Methods
	//===----------------------------------------------------------------------===//

	// Get or create schema entry.
	// Spec 052 (Option D): shared variant returns the shared_ptr (used by
	// LookupSchema/ScanSchemas to anchor in MSSQLBindAnchors); reference
	// variant wraps for callers that don't need to anchor.
	shared_ptr<MSSQLSchemaEntry> GetOrCreateSchemaEntryShared(const string &schema_name);
	MSSQLSchemaEntry &GetOrCreateSchemaEntry(const string &schema_name);

	// Query database default collation
	void QueryDatabaseCollation();
	//! Startup::validate: take the pool's first connection (the login is the
	//! check), prove the TLS data path with SELECT 1, give it back to the pool.
	void ValidateThroughPool();

	//===----------------------------------------------------------------------===//
	// Member Variables
	//===----------------------------------------------------------------------===//

	string context_name_;										 // Attached context name
	shared_ptr<MSSQLConnectionInfo> connection_info_;			 // Connection parameters
	tds::PoolConfiguration pool_config_;						 // Pool config (spec 047)
	std::vector<uint8_t> fedauth_token_utf16le_;				 // FEDAUTH token (spec 047)
	std::shared_ptr<mssql::azure::CatalogToken> catalog_token_;	 // spec 096 § D0b; Azure secrets only
	AccessMode access_mode_;									 // READ_ONLY enforced
	MSSQLCatalogStartup startup_;
	string prewarm_shortfall_;
	// The dial and login-read timeout every factory reads per login. Shared so
	// the ATTACH-time validation can give the pool's FIRST login
	// mssql_attach_validation_timeout without a second factory (review of #386:
	// validation goes through the pool).
	std::shared_ptr<std::atomic<int>> connect_timeout_;
	// ReadsVectorBytes: -1 no login yet, 1 every login granted VECTORSUPPORT, 0 one was not. Written by the
	// factory every login goes through (the ATTACH's validation and prewarm included), so shared with it.
	std::shared_ptr<std::atomic<int8_t>> vector_support_seen_;
	bool catalog_enabled_;				 // Catalog integration enabled
	MSSQLCatalogFilter catalog_filter_;	 // Regex visibility filter
	// Connection pool (per-catalog, spec 047). shared_ptr, but the catalog holds
	// the ONLY strong reference — teardown stays deterministic at ~MSSQLCatalog.
	// Result streams hold weak_ptr handles (issue #178 review); a transient
	// lock() during a racing teardown at most defers ~ConnectionPool to that
	// release call, never past it.
	shared_ptr<tds::ConnectionPool> connection_pool_;
	shared_ptr<mssql::MetadataPool> metadata_pool_;			   // GetMetadataPool; set by the constructor
	unique_ptr<MSSQLMetadataCache> metadata_cache_;			   // Metadata cache
	unique_ptr<MSSQLStatisticsProvider> statistics_provider_;  // Statistics provider
	//! Spec 079 PR E2: the shapes of the statements remote pushdown sends.
	mssql::DescribeCache describe_cache_;
	std::mutex declared_types_mutex_;
	unordered_map<string, LogicalType> declared_types_;
	int32_t database_code_page_ = 0;  // COLLATIONPROPERTY(database collation, 'CodePage'), issue #361
	//! sys.databases.snapshot_isolation_state for this database, probed at ATTACH
	//! (issue #331): 0 OFF, 1 ON, 2/3 in transition; -1 when the probe did not
	//! run (catalog false, no connection) or the row was not visible.
	int32_t snapshot_isolation_state_ = -1;
	//! SERVERPROPERTY('EngineEdition') / ('ProductMajorVersion'), read with the collation at ATTACH (spec 080 D0),
	//! else on the first connection after it; shared with the pool's factory.
	std::shared_ptr<MSSQLServerProperties> server_properties_ = std::make_shared<MSSQLServerProperties>();
	std::mutex server_properties_mutex_;
	string database_collation_;	 // Database default collation
	string default_schema_;		 // Default schema: `default_schema` option, else "dbo"
	// Spec 052 (Option D): shared_ptr ownership for schema entries. The bind-
	// time anchor (MSSQLBindAnchors, per ClientContext, released at QueryEnd)
	// keeps entries alive across concurrent Invalidate / OnDetach. emplace-
	// only insertion guards against concurrent first-load.
	unordered_map<string, shared_ptr<MSSQLSchemaEntry>> schema_entries_;
	mutable std::mutex schema_mutex_;  // Thread-safety for schema access

	// Spec 047 / US3: per-catalog result stream registry (replaces process-wide
	// MSSQLResultStreamRegistry singleton). Streams are produced at mssql_scan
	// Bind time and consumed at InitGlobal time; the UUID handle bridges the
	// two via the serializable BindData.
	mutable std::mutex streams_mutex_;
	std::unordered_map<std::string, std::unique_ptr<MSSQLResultStream>> active_streams_;
};

}  // namespace duckdb
