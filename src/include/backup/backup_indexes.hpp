//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_indexes.hpp
//
// Spec 089 PR 1b (task 3): a table's indexes as sys.indexes and sys.index_columns give them, read from the
// base tables sysidxstats and sysiscols, and the key spec 089 D4 picks to match its rows by in an import.
// Read when asked for -- mssql_backup_indexes, the key-change events -- not with the catalog model, which
// every scan builds. DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_catalog_model.hpp"
#include "backup/backup_system_tables.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! A column of an index: one of its keys (key_ordinal from 1) or an included column (sys.index_columns).
struct CatalogIndexColumn {
	int32_t column_id = 0;
	int32_t key_ordinal = 0;  // 0: an included column
	bool is_descending = false;
};

//! A table's index or heap (sys.indexes): a row of sysidxstats that is an index -- not a statistic -- and not a
//! resumable build's, its flags those sys.indexes reads from its status.
struct CatalogIndex {
	int32_t object_id = 0;
	int32_t index_id = 0;
	std::string name;  // empty for a heap
	//! 0 heap, 1 clustered, 2 nonclustered, 3 xml, 4 spatial, 5 clustered columnstore, 6 nonclustered columnstore,
	//! 7 nonclustered hash (IndexTypeName).
	uint8_t type = 0;
	bool is_unique = false;
	bool is_primary_key = false;
	bool is_unique_constraint = false;
	bool has_filter = false;
	bool is_disabled = false;
	bool is_hypothetical = false;
	std::vector<CatalogIndexColumn> key_columns;	   // by key ordinal
	std::vector<CatalogIndexColumn> included_columns;  // by index column id
};

//! The indexes of a database's tables, each table's by index id.
struct IndexCatalog {
	std::unordered_map<int32_t, std::vector<CatalogIndex>> by_object;
	//! Tables whose rows the copy holds twice -- an index of sysidxstats, or a column of sysiscols, on two pages of a
	//! copy taken under writes (a page split while it was read) --, and which: the first row listed, the table's key
	//! not judged (PickRowKey). One table's doubt is no other's refusal (owner: read the maximum).
	std::map<int32_t, std::string> doubtful;
	//! Table `object_id`'s indexes; none when the catalog lists none of it.
	const std::vector<CatalogIndex> &Of(int32_t object_id) const;
};

//! sys.indexes' type_desc in lower case: "heap", "clustered", "nonclustered", "xml", "spatial", "clustered
//! columnstore", "nonclustered columnstore", "nonclustered hash"; "type N" for another.
std::string IndexTypeName(uint8_t type);

//! The indexes of the tables `objects` names (every table's when null), read from sysidxstats and sysiscols
//! through `store` and `tables`: a copy's, or a recovered state's (an index made or dropped in the tail); the rows
//! of other tables, and the statistics', passed over as they are read, not held. The
//! rows and flags are those sys.indexes and sys.index_columns read (their definitions, 2017-2025): an index is a
//! sysidxstats row with status 0x1 and not 0x04000000 (a resumable build); unique 0x8, primary key 0x20, unique
//! constraint 0x40, disabled 0x80, hypothetical 0x100, filtered 0x20000; its columns the sysiscols rows with
//! status 0x2, descending 0x4, included 0x10, the key ordinal tinyprop1. A partitioning column an index carries
//! for its scheme alone (no key ordinal, not included) is in neither list.
IndexCatalog ReadIndexCatalog(const PageStore &store, const BootstrapTables &tables,
							  const std::unordered_set<int32_t> *objects = nullptr);

//! Spec 089 D4: the key whose values identify a table's rows in an import, or none -- a keyless table, its rows
//! matched by _mssql_rid. A candidate is a unique B-tree index (clustered or nonclustered) that is not filtered,
//! disabled or hypothetical, every key column of which is stored (not a computed column that is not persisted,
//! which the reader does not read, nor a column set), NOT NULL (a unique index admits one NULL key, which a match
//! by key never finds) and read one to one: the TYPE mssql path's IsRoundTripExactForKey (spec 077 W1) over
//! the column's type -- a time(7) or datetimeoffset(7) read rounded to the microsecond, xml / text / spatial and
//! the types compared unlike their read (sql_variant, hierarchyid, a CLR type, json) refused --, and a
//! datetime2(7), which reads rounded as TIMESTAMP and NULL past 2262 as TIMESTAMP_NS, refused in either form.
//! The pick: (a) the clustered index, when it is a candidate; (b) else the primary key, when it is one; else the
//! candidate the TYPE mssql path's rowid choice orders first (a single identity column, then the fewest columns,
//! the narrowest, the lowest index id).
struct RowKey {
	int32_t index_id = -1;	// -1: none
	std::string index_name;
	std::string kind;			   // "clustered primary key", "clustered index", "primary key" or "unique index"
	std::vector<int32_t> columns;  // column ids, by key ordinal
	//! Each unique B-tree index that cannot be the key, and why, by index id.
	std::map<int32_t, std::string> unusable;
	bool Found() const {
		return index_id >= 0;
	}
};
//! `doubt`: why the table's index rows are not to be trusted (IndexCatalog::doubtful): no key picked, each unique
//! B-tree index unusable for it.
//! `kept`: a key's column ids, in any order -- the one the importer matches the table by (keys :=, review of #816).
//! While a candidate is keyed on exactly those columns, the key is kept -- that candidate, the first in the order
//! above when several are --, however the order ranks the others: a unique index added or made again under another
//! index id moves no key. Else the pick above.
RowKey PickRowKey(const CatalogTable &table, const std::vector<CatalogIndex> &indexes,
				  const std::string &doubt = std::string(), const std::vector<int32_t> *kept = nullptr);

//! The key an importer matches each table's rows by (spec 089 D4, review of #816; the change listings' `keys :=`):
//! by the older state's object id, the key's column ids -- none for a keyless table, matched by _mssql_rid.
typedef std::map<int32_t, std::vector<int32_t>> KeptKeys;

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
