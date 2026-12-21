//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_schema_changes.hpp
//
// Spec 085 task 24c (PR 4c-3, DQ-47): the schema changes between two states of a database -- two catalog
// models -- by object id and column id, so a rename is a rename. What an importer applies before the
// rows. DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_catalog_model.hpp"
#include "backup/backup_indexes.hpp"
#include "backup/backup_log_truncates.hpp"

#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! One change. `object_type` is "table" or "view"; a column's change carries its table's names and the
//! column's. Old and new describe the object (or column) before and after; empty where it has none.
struct SchemaChange {
	std::string change_type;  // table_created, table_dropped, table_renamed, table_reload, table_truncated,
							  // partition_switched_out, column_added,
							  // column_dropped, column_renamed, column_type_changed,
							  // column_nullability_changed, table_key_changed, view_created, view_dropped,
							  // view_renamed, view_definition_changed, view_indexed, view_unindexed
	std::string object_type;
	//! sys.objects' type of the object -- a table's `U`, `S` or `IT`, a view's `V` -- and is_ms_shipped, so a
	//! consumer that mirrors only the user's objects filters the system and internal tables out (review of #612:
	//! every table is compared, and a history break reloads ~115 tables of schema sys).
	std::string type;
	bool is_ms_shipped = false;
	int32_t object_id = 0;	// the new state's; the old state's for a drop
	int32_t old_object_id = 0;
	std::string schema_name, name;
	std::string old_schema_name, old_name;
	int32_t column_id = 0;	// 0: not a column's
	std::string column_name, old_column_name;
	std::string sql_type, old_sql_type;
	int8_t is_nullable = -1, old_is_nullable = -1;	// -1: not a column's
	//! A view's T-SQL, read only for its definition events: `has_definition` false leaves it NULL.
	bool has_definition = false, has_old_definition = false;
	std::string definition, old_definition;
	std::string reason;	 // table_reload's, and a definition that could not be read
	//! table_truncated's / partition_switched_out's partitions (by number: the older state's for a switch out); a
	//! table_reload's of a clustered columnstore REBUILD (spec 088 acceptance 8): the newer state's numbers of the
	//! partitions whose rows got new keys -- advisory, since the row changes read any reload's newer state whole
	//! (IsReload); empty (the function's NULL) for a reload of the whole table and every other event.
	std::vector<int32_t> partitions;
	//! A key column of table_key_changed: its id and, in its state's table, its stored name and the name the scan
	//! reads it under (CatalogColumn::DuckDBName: a case-insensitive clash renamed), which the lake's column has.
	//! An id the table does not hold (a key given by the caller) has no names.
	struct KeyColumn {
		int32_t column_id = 0;
		std::string name, duckdb_name;
	};
	//! table_key_changed's (spec 089 PR 1b): the columns of the key in each state, in key order (none: keyless),
	//! and in `reason` which index each is. A state whose index rows the copy holds twice is not judged
	//! (IndexCatalog::doubtful): its list NULL, not empty -- no key is known there, which is not "keyless".
	bool has_keys = false;
	bool key_judged = true, old_key_judged = true;
	std::vector<KeyColumn> key_columns, old_key_columns;
};

//! The text of a view's definition in the old (`old_state`) or new state, or a FormatError's reason.
using ViewDefinition = std::function<std::string(bool old_state, const CatalogView &view)>;

//! The changes from `old_model` to `new_model`, in the order an importer applies them: the tables'
//! reloads and drops, then each kept table's rename, reload, truncation, switch out and columns (renames,
//! drops, additions, type and nullability changes), then the tables created; the views after the tables.
//! Not events: a column's collation, identity, computed definition, sparseness or alias type schema
//! alone; a table recreated under another case of its name (names compare as bytes). A clustered columnstore whose
//! rows moved to rowsets of their own (a REBUILD; spec 088 acceptance 8) is a `table_reload` naming the partitions
//! (`partitions`, advisory) where the numbers pair, of the whole table where they do not; a table made a clustered
//! columnstore or no longer one is a `table_reload` of the whole table.
//! `history_break`: the two states are of a database restored or recreated between them -- object ids compare as
//! nothing, so every table of the new state is a `table_reload` and one the old state alone has is dropped, by name.
//! `old_owners` / `new_owners`: the models a rowset's owner is found in, every object's where the models compared are
//! narrowed by an ATTACH's filters (review of #580: a partition switched in from a table they leave out
//! is still a reload); none: the models compared.
//! `old_indexes` / `new_indexes` (spec 089 PR 1b): the states' indexes (ReadIndexCatalog); with both, a table both
//! states hold gets a `table_key_changed`, after its column events, when its key in the newer state is another set of
//! columns, or the same columns, one of another type (the lake's key values may not match the newer ones): the
//! importer re-keys the table and compares it by key (089 D4, D7). `kept_keys` gives the key the importer matches a
//! table by: the newer state keeps it while a usable candidate is keyed on exactly its columns (review of #816: a
//! unique index added or made again moves no key), else its D4 pick. A table it does not give is compared by each
//! state's D4 pick (PickRowKey). An index replaced by another on the same columns, or renamed, is none. A state whose
//! index rows the copy holds twice is not judged: one such state is an event with that side unknown, both none --
//! but the older state's key is known when `kept_keys` gives it. A table reloaded under a new object id, and every
//! table across a history break, has no key event: a reload re-picks its key anyway.
//! `logged` (spec 089 PR 1c, review of #823): the TRUNCATEs the logs between the states hold (LoggedTruncates); a
//! rowset both states hold that one of them emptied is `table_truncated` whatever its units say (a reload that took
//! back the first page the TRUNCATE freed leaves them as they were).
std::vector<SchemaChange> CompareCatalogs(const CatalogModel &old_model, const CatalogModel &new_model,
										  bool history_break, const ViewDefinition &definition,
										  const CatalogModel *old_owners = nullptr,
										  const CatalogModel *new_owners = nullptr,
										  const IndexCatalog *old_indexes = nullptr,
										  const IndexCatalog *new_indexes = nullptr,
										  const KeptKeys *kept_keys = nullptr, const LoggedTruncates *logged = nullptr);

//! Spec 089 PR 1c (D3): a table's rowsets its change listing reads whole, by rowset id, by the rule CompareCatalogs
//! reports table_truncated and partition_switched_out by -- a rowset both states hold whose units a TRUNCATE started
//! anew (its older rows deleted, its newer ones inserted, none paired with another: a reload may take the freed pages),
//! and one of the older state's that another table holds in the newer (a SWITCH OUT: its rows deleted). The owners from
//! `old_whole` / `new_whole`, the states' whole models (a switch to a table an ATTACH's filters leave out is one too).
struct WholeRowsets {
	std::set<uint64_t> truncated;
	std::set<uint64_t> switched_out;
};
WholeRowsets WholeRowsetsOf(const CatalogTable &old_table, const CatalogTable &new_table, const CatalogModel &old_whole,
							const CatalogModel &new_whole, const LoggedTruncates *logged = nullptr);

//! #826 (with spec 090 C3's speed-ups): whether only the logs between the two states can tell a TRUNCATE of a table
//! both hold -- the rowsets ComparePartitions asks LoggedTruncates::Emptied of: a partition's rowset gone in the step
//! (rebuilt, merged, or switched out: a TRUNCATE before it went empties it), or one kept that Truncated does not
//! decide whose unit keeps its first page while the step may have written that page and its first IAM page is another
//! or may have been written too (`maybe_written`, `allocation` for the IAM page): a reload that took back the first
//! page a TRUNCATE freed formats it again, and allocates a new IAM chain -- the one TRUNCATE the units do not show. A
//! unit whose first page went (none in the newer state) asks too. None of these: the logs are not read for the table.
bool AsksLoggedTruncates(const CatalogTable &old_table, const CatalogTable &new_table,
						 const std::function<bool(const PagePointer &, bool allocation)> &maybe_written);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
