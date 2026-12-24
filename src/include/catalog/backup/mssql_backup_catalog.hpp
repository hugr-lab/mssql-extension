//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// catalog/backup/mssql_backup_catalog.hpp
//
// Spec 085 task 23 (PR 4b, D1): a SQL Server full backup attached as a read-only DuckDB catalog,
// `ATTACH 'x.bak' AS bk (TYPE mssql_backup)`. A second StorageExtension beside TYPE mssql, with its own
// trivial transaction manager and no pool, no remote pushdown, no MSSQLOptimizer rewrites (they ask
// for GetCatalogType() == "mssql"). One schema entry per schema of the model, one table entry per user
// table (views are not entries: T-SQL is not DuckDB SQL); a table entry's scan is mssql_backup_scan on
// the catalog's AttachedBackup. The file functions take the catalog's name in place of a path.
// Task 24b (PR 4c-2, DQ-48): the catalog has a history -- the versions of a set of backups, `history
// true`, or of the one it attached (a full, and a full with its differential) -- and AT (VERSION / TIMESTAMP)
// picks one: each version its own schema and table entries over its own AttachedBackup, built at its
// first lookup (the default one at ATTACH).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_opened.hpp"
#include "backup/backup_scan_function.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/function/macro_function.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/transaction/transaction.hpp"
#include "duckdb/transaction/transaction_manager.hpp"

#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace duckdb {

class MSSQLBackupSchemaEntry;
class MSSQLBackupTransaction;

//! The catalog of an attached backup. Each version's entries are built whole (the model, its schemas
//! and tables) at its first lookup and never changed after; a version's entries are kept by its
//! backups while the history has it (a refresh renumbers the versions), until idle past the TTL (DropIdle).
class MSSQLBackupCatalog : public Catalog {
public:
	static constexpr const char *TYPE = "mssql_backup";
	//! How a version's backup is opened for the catalog (the ATTACH's name and filters). The last argument is the
	//! strict_layout := of the call that opens it (-1 none; spec 097 D2), checked against the catalog's layout first.
	using Opener = std::function<std::shared_ptr<const mssql::backup::AttachedBackup>(
		ClientContext &, const mssql::backup::BackupHistory &, const mssql::backup::HistoryVersion &, int8_t)>;
	//! How the history is read again, from the one read last: mssql_backup_refresh, or an `automatic` check (spec 090
	//! C6); none for a backup attached without `history`.
	using Reader = std::function<std::shared_ptr<const mssql::backup::BackupHistory>(
		ClientContext &, const mssql::backup::BackupHistory &previous, bool automatic)>;

	//! The history and the version read without AT, as of now: replaced whole by a refresh.
	struct Versions {
		std::shared_ptr<const mssql::backup::BackupHistory> history;
		uint64_t default_version = 0;
		//! The state read without AT: `default_version`'s, or (spec 090 C5) the point in time snapshot_time chose,
		//! `default_version` then the last version finished by it.
		mssql::backup::HistoryVersion default_state;
	};

	//! `default_at`: the version read without AT (none: the latest), `default_backup` its backup, opened
	//! by the ATTACH.
	MSSQLBackupCatalog(AttachedDatabase &db, std::string name,
					   std::shared_ptr<const mssql::backup::BackupHistory> history, mssql::backup::BackupAt default_at,
					   mssql::backup::HistoryVersion default_state,
					   std::shared_ptr<const mssql::backup::AttachedBackup> default_backup, Opener opener,
					   Reader reader, mssql::backup::TypeFormOptions form_options);
	~MSSQLBackupCatalog() override;

	void Initialize(bool load_builtin) override;
	string GetCatalogType() override {
		return TYPE;
	}
	optional<Identifier> GetDefaultSchema() const override;
	bool SupportsTimeTravel() const override {
		return true;
	}

	optional_ptr<SchemaCatalogEntry> LookupSchema(CatalogTransaction transaction, const EntryLookupInfo &schema_lookup,
												  OnEntryNotFound if_not_found) override;
	void ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) override;

	optional_ptr<CatalogEntry> CreateSchema(CatalogTransaction transaction, CreateSchemaInfo &info) override;
	void DropSchema(ClientContext &context, DropInfo &info) override;
	PhysicalOperator &PlanCreateTableAs(ClientContext &context, PhysicalPlanGenerator &planner, LogicalCreateTable &op,
										PhysicalOperator &plan) override;
	PhysicalOperator &PlanInsert(ClientContext &context, PhysicalPlanGenerator &planner, LogicalInsert &op,
								 optional_ptr<PhysicalOperator> plan) override;
	PhysicalOperator &PlanDelete(ClientContext &context, PhysicalPlanGenerator &planner, LogicalDelete &op,
								 PhysicalOperator &plan) override;
	PhysicalOperator &PlanUpdate(ClientContext &context, PhysicalPlanGenerator &planner, LogicalUpdate &op,
								 PhysicalOperator &plan) override;

	DatabaseSize GetDatabaseSize(ClientContext &context) override;
	bool InMemory() override {
		return false;
	}
	string GetDBPath() override;
	//! ATTACH OR REPLACE attaches anew: the file and the filters are read again, never the old catalog
	//! kept for the same path.
	bool HasConflictingAttachOptions(const string &path, const AttachOptions &options) override {
		return true;
	}

	//! D11's `fuzzy` ATTACH option (task 27): what its tables' scans do with a table that is not consistent;
	//! "" = the setting mssql_backup_fuzzy, read at each scan's bind.
	void SetFuzzy(std::string fuzzy) {
		fuzzy_ = std::move(fuzzy);
	}
	const std::string &Fuzzy() const {
		return fuzzy_;
	}
	//! Spec 090's `recovery` ATTACH option: its tables read in restore mode (the backup's own log tail redone and
	//! its open transactions undone), as a scan's recovery := true.
	void SetRecovery(bool recovery) {
		recovery_ = recovery;
	}
	bool Recovery() const {
		return recovery_;
	}
	//! Spec 097 D2: how every version of the backup is opened (`strict`, the ATTACH's resolved layout), and whether
	//! its ATTACH named it (`given`) or took the setting mssql_backup_strict_layout at the ATTACH.
	void SetLayout(bool strict, bool given) {
		strict_layout_ = strict;
		layout_given_ = given;
	}
	bool StrictLayout() const {
		return strict_layout_;
	}
	bool LayoutGiven() const {
		return layout_given_;
	}
	//! Spec 090 C5: the ATTACH's snapshot_time (a TIMESTAMP), read as an earlier version than the time names.
	void SetPinnedTime(Value time) {
		pinned_time_ = std::move(time);
	}
	//! Spec 090 C3's speed-ups, PR 3b: its ATTACH's validate_external_file_cache (-1 none, else 0 / 1).
	void SetValidateCache(int8_t validate) {
		validate_cache_ = validate;
	}
	int8_t ValidateCache() const {
		return validate_cache_;
	}
	//! Spec 093 T8 / T8c: the `geometry_as` and `datetime2_7_as` ATTACH options (the latter with the setting
	//! folded in at ATTACH), how its tables' geometry / geography and datetime2(7) columns are read; "" =
	//! the default. Checked at ATTACH (TypeFormsOf), given to the constructor: its first state's tables are
	//! built there.
	const mssql::backup::TypeFormOptions &FormOptions() const {
		return form_options_;
	}

	//! Spec 090 C6: the ATTACH's cache_ttl in seconds, over the setting mssql_backup_cache_ttl (-1: the setting's).
	void SetCacheTtl(int64_t seconds) {
		cache_ttl_ = seconds;
	}

	//! The ATTACH's latest version did not read: the first check tries it again.
	void RetryLatest() {
		unread_checks_ = 1;
	}

	//! The versions `context`'s transaction reads (spec 090 C6): those of its first touch of the catalog, which looks
	//! for new, changed and gone files first when the last check is older than the TTL, kept to its end -- a refresh or
	//! a check of another transaction reaches its next one, its own refresh its next statement. The latest with no
	//! transaction. A version named by number or time is resolved against them when a query is bound and pinned by its
	//! key (BackupAt::key) in the bind data, serialized with the plan.
	std::shared_ptr<const Versions> VersionsOf(optional_ptr<ClientContext> context);
	//! A query's bind: the version `at` names resolved, its state held by the query to its end, and its key
	//! (PinAttachedVersion), from one read of the versions.
	std::string Pin(ClientContext &context, const mssql::backup::BackupAt &at);
	//! The table macros every schema answers (DuckLake's `db.snapshots()` form), parsed once.
	const std::vector<std::pair<std::string, unique_ptr<MacroFunction>>> &Macros() const {
		return macros_;
	}
	const std::string &Name() const {
		return name_;
	}
	//! The backup of the version `at` names (by its key when pinned; else AT's VERSION a number, TIMESTAMP
	//! the last version finished by it or, under recovery, the state at it (ResolveState); none: the default), opened
	//! now when it was not. A BinderException naming the catalog when there is no such version; an
	//! InvalidInputException when the pinned one is no longer among the files (a refresh dropped it: the query is to
	//! run again).
	std::shared_ptr<const mssql::backup::AttachedBackup> BackupAt(optional_ptr<ClientContext> context,
																  const mssql::backup::BackupAt &at);
	//! Task 24b (owner, 2026-11-17): the files the ATTACH named read again -- the headers of new or
	//! changed files, the others kept -- and the versions renumbered; the default version's entries built
	//! now. Returns the number of versions before and after. Refused by name for a backup attached
	//! without `history`.
	std::pair<uint64_t, uint64_t> Refresh(ClientContext &context);

	//! A version's backups and their files (the backup set GUIDs of its full and differential, each
	//! file's path, size and version tag): what a state is kept by, so a file changed or moved since is a
	//! new state, opened and checked anew.
	static std::string StateKey(const mssql::backup::BackupHistory &history,
								const mssql::backup::HistoryVersion &version);
	//! The same key of an opened version's backup.
	static std::string StateKey(const mssql::backup::AttachedBackup &backup);
	//! A version's backups alone (their backup set GUIDs): what snapshot_version / snapshot_time pin.
	static std::string Identity(const mssql::backup::BackupHistory &history,
								const mssql::backup::HistoryVersion &version);

	//! A refusal of anything but a read, naming the catalog (DuckDB's read-only check comes first; this is
	//! what is left for the paths it does not cover: INSERT, UPDATE, DELETE, MERGE, TRUNCATE are planned
	//! before it).
	[[noreturn]] void RefuseWrite() const;

	//! One version's entries: shared by the catalog (states_) and every transaction that read it.
	struct State {
		std::shared_ptr<const mssql::backup::AttachedBackup> backup;
		std::map<std::string, unique_ptr<MSSQLBackupSchemaEntry>> schemas;
		//! When a query last took it; under lock_.
		std::chrono::steady_clock::time_point touched = std::chrono::steady_clock::now();
	};

private:
	//! The versions read last, whatever a transaction keeps.
	std::shared_ptr<const Versions> CurrentVersions() const;
	//! The transaction `context` has on this catalog, begun now when it has none; null outside a transaction, and where
	//! its transaction used another database of this name (detached since).
	optional_ptr<MSSQLBackupTransaction> TransactionOf(optional_ptr<ClientContext> context);
	//! Spec 090 C6: the files read again when the last check is older than the TTL and no one else is reading them. A
	//! failure keeps the versions as they are, with a WARNING.
	void CheckIfDue(ClientContext &context);
	bool CheckDue(int64_t ttl) const;
	//! The files read again and the versions swapped; under refresh_lock_. The numbers of versions before and after.
	std::pair<uint64_t, uint64_t> ReadAgain(ClientContext &context, bool automatic);
	//! The newest version of `refreshed` below its default, which does not read, that does: made its default, and its
	//! entries. `before`: the versions until now, whose default is known to read. Null when none is found.
	std::shared_ptr<State> NewestReadable(ClientContext &context, Versions &refreshed, const Versions &before);
	//! The state `at` names in `versions` (its default when none): a version, or a point in time (spec 090 C5), the
	//! latest of which are kept by their time, so that a statement's lookups search the log once.
	mssql::backup::HistoryVersion Resolve(const std::shared_ptr<const Versions> &versions,
										  optional_ptr<ClientContext> context, const mssql::backup::BackupAt &at);
	//! The entries of `version` of `versions`: the ones `context`'s query read, else the catalog's, else
	//! built now -- opened outside the lock (two lookups may open one version together; the first kept). A
	//! query keeps what it reads to its end (MSSQLBackupQueryStates), so the entries its plan holds outlive
	//! a refresh that drops them from the catalog (review of #579). `call_layout`: the strict_layout := of the call
	//! that asks (-1 none), for the Opener.
	std::shared_ptr<State> StateOf(optional_ptr<ClientContext> context, const Versions &versions,
								   const mssql::backup::HistoryVersion &version, int8_t call_layout = -1);
	//! The points past MAX_POINTS go, with their states; under lock_.
	void DropOldPoints();
	unique_ptr<State> MakeState(std::shared_ptr<const mssql::backup::AttachedBackup> backup);
	//! Spec 090 C6: the states no lookup took for `ttl` seconds and no query or transaction holds go, each built again
	//! at its next read. The default's stays: every lookup takes it, a listing of the versions too, which must answer
	//! while its files are out of reach. The opened files stay the ObjectCache's, evicted under memory, which a state
	//! here holds on to.
	void DropIdle(ClientContext &context, int64_t ttl);

	std::string name_;
	//! dbo, as SQL Server resolves a one-part name; the first schema the filters kept at the ATTACH where they hid
	//! it. Fixed: DuckDB asks for it with no context, so another transaction's check must not change it.
	std::string default_schema_ = "dbo";
	std::string fuzzy_;
	bool recovery_ = false;
	bool strict_layout_ = false;
	bool layout_given_ = false;
	int8_t validate_cache_ = -1;
	mssql::backup::TypeFormOptions form_options_;
	//! The version snapshot_version / snapshot_time chose at ATTACH, by its backups; empty: the latest.
	std::string pinned_;
	Opener opener_;
	Reader reader_;
	std::vector<std::pair<std::string, unique_ptr<MacroFunction>>> macros_;
	int64_t cache_ttl_ = -1;
	//! One refresh or check at a time, across its read and its swap.
	std::mutex refresh_lock_;
	//! The history the last refresh or check read, what the next one starts from: a check that finds no change swaps
	//! nothing, but its sightings and what it left out are kept here. Null: the ATTACH's. Under refresh_lock_.
	std::shared_ptr<const mssql::backup::BackupHistory> last_read_;
	//! What was warned of already: the last failed check's error; the version chosen at ATTACH being gone; the
	//! latest version not read.
	std::string failed_check_;
	std::string unread_latest_;
	//! Checks until a latest version that did not read (or a read none of whose versions was) is tried again (0: it
	//! read), and the gap to double.
	int64_t unread_checks_ = 0;
	int64_t unread_gap_ = 1;
	bool pinned_lost_ = false;
	//! When the files were read last; under lock_.
	std::chrono::steady_clock::time_point checked_ = std::chrono::steady_clock::now();
	mutable std::mutex lock_;
	std::shared_ptr<const Versions> versions_;
	//! By StateKey. A refresh drops the states of versions the history no longer has; a query that read one
	//! keeps it (MSSQLBackupQueryStates) to its end (review of #579). A check drops those idle past the TTL (DropIdle).
	std::map<std::string, std::shared_ptr<State>> states_;
	//! Spec 090 C5: the points in time read last, the newest at the back, each of `points_of_`'s history; MAX_POINTS of
	//! them, and their states in states_, are kept (a history has as many versions as files, but any number of times).
	struct Point {
		std::string time;
		std::string key;
		mssql::backup::HistoryVersion state;
	};
	static constexpr size_t MAX_POINTS = 4;
	//! The point snapshot_time chose, of the history the ATTACH read: every refresh looks for it anew, so one whose
	//! files were away for a while is the default again once they are back. Null: none.
	std::shared_ptr<const mssql::backup::BackupHistory> pinned_history_;
	mssql::backup::HistoryVersion pinned_point_;
	//! snapshot_time, while the files do not reach it: every refresh asks for it again.
	Value pinned_time_;
	std::deque<Point> points_;
	std::shared_ptr<const Versions> points_of_;
};

//! A schema of one version of the backup: its user tables the ATTACH's filters keep, and the file
//! functions on the catalog's name as table macros, DuckLake's form: `FROM bk.snapshots()` is
//! `mssql_backup_snapshots('bk')`; `refresh()`, and `info()` / `schemas()` / `tables()` / `views()` /
//! `columns()` with `version :=` / `as_of :=`.
class MSSQLBackupSchemaEntry : public SchemaCatalogEntry {
public:
	MSSQLBackupSchemaEntry(MSSQLBackupCatalog &catalog, CreateSchemaInfo &info,
						   std::shared_ptr<const mssql::backup::AttachedBackup> backup);

	//! The backup of the version this schema is of.
	const std::shared_ptr<const mssql::backup::AttachedBackup> &Backup() const {
		return backup_;
	}

	void AddTable(const mssql::backup::CatalogTable &table);

	optional_ptr<CatalogEntry> LookupEntry(CatalogTransaction transaction, const EntryLookupInfo &lookup_info) override;
	void Scan(ClientContext &context, CatalogType type, const std::function<void(CatalogEntry &)> &callback) override;
	void Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) override;

	optional_ptr<CatalogEntry> CreateTable(CatalogTransaction transaction, BoundCreateTableInfo &info) override;
	optional_ptr<CatalogEntry> CreateFunction(CatalogTransaction transaction, CreateFunctionInfo &info) override;
	optional_ptr<CatalogEntry> CreateIndex(CatalogTransaction transaction, CreateIndexInfo &info,
										   TableCatalogEntry &table) override;
	optional_ptr<CatalogEntry> CreateView(CatalogTransaction transaction, CreateViewInfo &info) override;
	optional_ptr<CatalogEntry> CreateSequence(CatalogTransaction transaction, CreateSequenceInfo &info) override;
	optional_ptr<CatalogEntry> CreateTableFunction(CatalogTransaction transaction,
												   CreateTableFunctionInfo &info) override;
	optional_ptr<CatalogEntry> CreateCopyFunction(CatalogTransaction transaction,
												  CreateCopyFunctionInfo &info) override;
	optional_ptr<CatalogEntry> CreatePragmaFunction(CatalogTransaction transaction,
													CreatePragmaFunctionInfo &info) override;
	optional_ptr<CatalogEntry> CreateCollation(CatalogTransaction transaction, CreateCollationInfo &info) override;
	optional_ptr<CatalogEntry> CreateType(CatalogTransaction transaction, CreateTypeInfo &info) override;
	void Alter(CatalogTransaction transaction, AlterInfo &info) override;
	void DropEntry(ClientContext &context, DropInfo &info) override;

private:
	MSSQLBackupCatalog &BackupCatalog() const;

	std::shared_ptr<const mssql::backup::AttachedBackup> backup_;
	std::map<std::string, unique_ptr<CatalogEntry>> tables_;
	std::map<std::string, unique_ptr<CatalogEntry>> functions_;	 // the table macros, by lower-case name
};

//! A user table of the backup: its columns as mssql_backup_scan reads them, D8's virtual columns, and
//! the scan bound on the catalog's opened backup.
class MSSQLBackupTableEntry : public TableCatalogEntry {
public:
	MSSQLBackupTableEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateTableInfo &info,
						  const mssql::backup::CatalogTable &table, mssql::backup::ScanColumns columns);

	const ColumnList &GetColumns() const override {
		return columns_;
	}
	unique_ptr<BaseStatistics> GetStatistics(ClientContext &context, column_t column_id) override;
	TableFunction GetScanFunction(ClientContext &context, unique_ptr<FunctionData> &bind_data) override;
	TableStorageInfo GetStorageInfo(ClientContext &context) override;
	virtual_column_map_t GetVirtualColumns() const override;
	//! None: a backup has no row id DuckDB could write through.
	vector<column_t> GetRowIdColumns() const override {
		return {};
	}

private:
	ColumnList columns_;
	std::vector<mssql::backup::UnreadColumn> unread_;
	std::string schema_name_;  // as the backup spells them
	std::string table_name_;
	int64_t row_count_ = -1;  // the catalog's, -1 unknown
};

//! The version states one query read of the backup catalogs, by catalog and StateKey (registered on its
//! ClientContext once per connection, whatever catalogs it reads, and cleared when a query begins and
//! ends): the entries its plan holds live to its end though a refresh drops them from the catalog -- the
//! anchors TYPE mssql's catalog keeps for its entries (MSSQLBindAnchors). No version is chosen here: the
//! bind data pins it (BackupAt::key). It used to be one registration per alias name, never unregistered,
//! paid for on every later query of the connection (#584). By the catalog itself, not its name: two
//! aliases of one backup (another filter each) share a StateKey, and a state's entries are its catalog's.
class MSSQLBackupQueryStates : public ClientContextState {
public:
	void QueryBegin(ClientContext &context) override;
	void QueryEnd(ClientContext &context) override;
	//! The one in `context` (registered as "mssql_backup_states").
	static MSSQLBackupQueryStates &For(ClientContext &context);

	std::mutex lock;
	//! By catalog, then StateKey.
	std::map<const MSSQLBackupCatalog *, std::map<std::string, std::shared_ptr<MSSQLBackupCatalog::State>>> states;
};

//! A backup is read, never written: a transaction holds what it reads -- the versions its first touch saw (spec 090
//! C6), and their states, which another transaction's refresh may drop from the catalog.
class MSSQLBackupTransaction : public Transaction {
public:
	MSSQLBackupTransaction(TransactionManager &manager, ClientContext &context) : Transaction(manager, context) {}

	//! Held across the first touch's check, which may look the catalog up again.
	std::recursive_mutex lock;
	std::shared_ptr<const MSSQLBackupCatalog::Versions> versions;
	//! By StateKey; of the points in time (a transaction may name any number of them) the default state's only.
	std::map<std::string, std::shared_ptr<MSSQLBackupCatalog::State>> states;
};

class MSSQLBackupTransactionManager : public TransactionManager {
public:
	explicit MSSQLBackupTransactionManager(AttachedDatabase &db) : TransactionManager(db) {}
	Transaction &StartTransaction(ClientContext &context) override;
	ErrorData CommitTransaction(ClientContext &context, Transaction &transaction) override;
	void RollbackTransaction(Transaction &transaction) override;
	void Checkpoint(ClientContext &context, bool force = false) override {}

private:
	std::mutex lock_;
	reference_map_t<Transaction, unique_ptr<Transaction>> transactions_;
};

void RegisterMSSQLBackupStorageExtension(ExtensionLoader &loader);

}  // namespace duckdb
