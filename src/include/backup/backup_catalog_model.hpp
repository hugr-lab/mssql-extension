//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_catalog_model.hpp
//
// Spec 085 PR 2b step 6 (task 12): the database's catalog as the backup holds it -- schemas, every
// table (user, system base and internal ones: owner, 2026-11-22; their columns, rowsets, allocation
// units, layout and the defaults of columns added after rows were written) and views (their
// definitions) -- derived from the system base tables (backup_system_tables). What
// mssql_backup_tables / _views report, and what the scan binds.
//
// Pinned on the catalog fixture (2022; spec 085 § Rules, catalog, lists them):
//  - a table is a sysschobjs row of type 'U ', 'S ' or 'IT' with an id >= 0 (the trace_xe_* tables every
//    database lists are the resource database's: a negative id, no rowset), status bit 0x1 when
//    MS-shipped; a view one of type 'V ', bit
//    0x10000 when WITH ENCRYPTION;
//  - syscolpars.status: 0x1 NOT NULL, 0x4 identity, 0x8 ROWGUIDCOL, 0x10 computed, 0x40 persisted,
//    0x1000000 sparse, 0x2000000 a column set; a type's name is its sysscalartypes row (by utype:
//    the system types are listed there too);
//  - schemas are sysclsobjs class 50;
//  - a base rowset's owner type: 1 the rowset of a partition (a heap's, a clustered index's, a
//    clustered columnstore's compressed rowgroups), 2 and 3 a columnstore's other two (its delta
//    store holds rcrows of the rows not yet compressed);
//  - a module's text (sysobjvalues valclass 1 by object, valclass 2 by (table, column) for a computed
//    column) is stored as Latin-1 bytes when sysobjvalues.value (a sql_variant int) has 0x2 -- every
//    character in U+0000-U+00FF: a definition with a euro sign is UTF-16 --, else as UTF-16LE;
//  - a metadata-only ADD COLUMN's default is sysseobjvalues valclass 1 by (rowset, hbcolid), a
//    sql_variant whose value is in the column's record form.
// DuckDB-free (D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_graph.hpp"
#include "backup/backup_sql_variant.hpp"
#include "backup/backup_system_tables.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

struct CatalogSchema {
	int32_t id = 0;
	std::string name;
};

//! sysschobjs.status / syscolpars.status bits the catalog reads (pinned on the catalog fixture, 2022).
static constexpr int32_t OBJECT_MS_SHIPPED = 0x1;
static constexpr int32_t VIEW_ENCRYPTED = 0x10000;
static constexpr int32_t COLUMN_NOT_NULL = 0x1;
static constexpr int32_t COLUMN_ANSI_PADDED = 0x2;	// sys.columns.is_ansi_padded (E22)
static constexpr int32_t COLUMN_IDENTITY = 0x4;
static constexpr int32_t COLUMN_ROWGUIDCOL = 0x8;
static constexpr int32_t COLUMN_COMPUTED = 0x10;
static constexpr int32_t COLUMN_FILESTREAM = 0x20;	// sys.columns.is_filestream (spec 101 E8)
static constexpr int32_t COLUMN_PERSISTED = 0x40;
static constexpr int32_t COLUMN_SPARSE = 0x1000000;
static constexpr int32_t COLUMN_SET = 0x2000000;
static constexpr int32_t COLUMN_HIDDEN = 0x2000;  // sys.columns.is_hidden

//! A table of the database, whoever made it (sys.objects.type): a user table ('U ', MS-shipped or not), a
//! system base table ('S ', the catalog's own) or an internal table ('IT', a feature's: Query Store, a
//! queue's messages, change tracking, ...). Every one is described and read alike (owner, 2026-11-22: no
//! table is refused).
bool IsTable(const SysObject &o);
//! A view, not MS-shipped (encrypted or not: VIEW_ENCRYPTED tells).
bool IsUserView(const SysObject &o);
//! A view whose definition may be read: a user view not WITH ENCRYPTION.
bool IsReadableView(const SysObject &o);
//! A default constraint (type 'D '), not MS-shipped.
bool IsUserDefault(const SysObject &o);

//! The sysobjvalues rows the model describes (a view's, a default's, a computed column's definition; a
//! partition boundary), each checked against the object it belongs to: valclass 1 of a readable view or a default, with
//! subobjid and valnum 0; valclass 2 (a computed column's definition) of a computed column of a user table -- not by
//! the class alone, since a multi-statement function's return table can have a computed column and its
//! definition is a valclass 2 row of the function (measured: an encrypted TVF's); valclass 30 of a
//! partition function (sysclsobjs class 30). Any other row is not the model's (mssql_backup_catalog
//! gives the table whole: spec 085 § Security, revised 2026-11-21).
class ObjectValueFilter {
public:
	ObjectValueFilter(const BootstrapTables &tables, std::set<int32_t> partition_functions);
	bool Keep(int64_t valclass, int32_t object_id, int64_t sub_id, int64_t valnum) const;

private:
	std::set<int32_t> definitions_;
	std::set<std::pair<int32_t, int32_t>> computed_;
	std::set<int32_t> partition_functions_;
};

//! A module's text (a view's definition, a computed column's): read when in row; an off-row one is
//! kept as its LOB root and read on demand (ReadModuleDefinition), so listing a catalog never reads
//! every long definition, and one that cannot be read is named on its object alone (D13).
struct ModuleDefinition {
	enum class State : uint8_t { Absent, Ready, Deferred, Unreadable };
	State state = State::Absent;
	std::string text;	 // Ready: UTF-8
	std::string reason;	 // Unreadable
	std::string root;	 // Deferred: the in-row LOB root
	int64_t flags = 0;	 // Deferred: sysobjvalues.value
	uint64_t lob_unit = 0;
};

//! The text of `definition` (`what` names it): a Ready one's, a Deferred one read through `store`
//! (at most MAX_MODULE_TEXT_BYTES); a FormatError naming the reason for an Unreadable or Absent one.
std::string ReadModuleDefinition(const PageStore &store, const ModuleDefinition &definition, const std::string &what);

//! sys.columns.encryption_type: whether equal values of a column have equal ciphertext. Unknown: marked encrypted by
//! sysrscols alone (sysobjvalues not readable).
enum class ColumnEncryption : uint8_t { Unknown = 0, Deterministic = 1, Randomized = 2 };

//! A column's type as syscolpars declares it.
struct ColumnType {
	uint8_t system_type_id = 0;
	int32_t user_type_id = 0;
	std::string type_name;
	std::string system_type_name;
	int16_t max_length = 0;
	uint8_t precision = 0;
	uint8_t scale = 0;
	uint32_t collation_id = 0;
};

struct CatalogColumn {
	int32_t column_id = 0;
	std::string name;
	//! The name DuckDB reads it under (spec 085 PR 4b): `name`, but for a column whose name repeats an
	//! earlier one's but for case (a case-sensitive database: `Id`, `ID`), which no DuckDB table can hold
	//! -- `ID_1`, the first suffix no column of the table is named (AssignDuckDBNames).
	std::string duckdb_name;
	//! duckdb_name, or `name` for a column not built by the model (a test's).
	const std::string &DuckDBName() const {
		return duckdb_name.empty() ? name : duckdb_name;
	}
	uint8_t system_type_id = 0;
	int32_t user_type_id = 0;
	std::string type_name;	// TYPE_NAME(user_type_id): an alias type's own name
	//! SCHEMA_NAME of the type's schema (sys.types.schema_id): `sys` for a system type and sysname, the
	//! schema an alias or CLR type was created in; "" when the type has no sysscalartypes row.
	std::string type_schema;
	//! The system type underneath: sysscalartypes' row of id system_type_id (a CLR type's by its
	//! user type: hierarchyid, geometry, geography; "" for a user-defined CLR type).
	std::string system_type_name;
	int16_t max_length = 0;	 // bytes; -1 MAX
	uint8_t precision = 0;
	uint8_t scale = 0;
	uint32_t collation_id = 0;	// 0 for a type without one
	bool is_nullable = false;
	bool is_ansi_padded = false;  // syscolpars.status 0x2 (sys.columns.is_ansi_padded)
	bool is_identity = false;
	bool is_computed = false;
	bool is_persisted = false;
	bool is_sparse = false;
	bool is_column_set = false;
	bool is_rowguidcol = false;
	//! Under Always Encrypted (spec 101, E10): every type field above is of the varbinary its ciphertext is stored as,
	//! so that whatever decodes a value reads that, and `declared` the type sys.columns lists, which only a listing
	//! shows (Declared).
	bool is_encrypted = false;
	ColumnEncryption encryption = ColumnEncryption::Unknown;
	ColumnType declared;
	//! The type the column is declared as: the fields above, or an encrypted column's own.
	ColumnType Declared() const;
	bool is_filestream = false;
	//! A graph table's column of the engine's (backup_graph). Its $ columns are flagged computed in syscolpars and not
	//! in sys.columns: `is_computed` says as sys.columns does, false.
	GraphRole graph = GraphRole::None;
	//! A computed column's definition (sysobjvalues valclass 2).
	ModuleDefinition definition;
};

//! A clustered columnstore's rowgroup (spec 088: syscsrowgroups, columnstore/cs_catalog).
struct CatalogRowgroup {
	static constexpr size_t NO_LAYOUT = static_cast<size_t>(-1);
	int32_t id = 0;
	uint8_t state = 0;		   // status & 0xFF: 0 invisible, 1 open, 2 closed, 3 compressed, 4 tombstone
	int64_t rows = 0;		   // a compressed one's rows, its delta store's rcrows for one that has one
	uint64_t delta_store = 0;  // ds_hobtid: an OPEN / CLOSED / TOMBSTONE one's delta store rowset, 0 none
	//! An OPEN / CLOSED one's delta store layout (spec 088 task 6), an index into CatalogTable::layouts, checked as a
	//! partition's is (declared types, unpadded columns, added columns' defaults); NO_LAYOUT for any other, and for
	//! one whose layout failed its checks (the table's reason says why).
	size_t layout = NO_LAYOUT;
	//! A compressed rowgroup a REORGANIZE replaced (merged into another, or all of it deleted): a tombstone that was no
	//! delta store. The partition's delete bitmap still holds its deleted tuples.
	bool Replaced() const {
		return state == 4 && delta_store == 0;
	}
};

struct CatalogPartition {
	uint64_t rowset_id = 0;
	int32_t partition_number = 0;
	//! rcrows of the partition's rowsets of owner types 1 and 3 (a columnstore's delta stores), -1 unknown.
	//! A clustered columnstore's delta stores include those a REORGANIZE left as tombstones until the
	//! tuple mover drops them, which sysrowsets cannot tell from an open one: the sum is what
	//! sys.partitions.rows says up to SQL Server 2022 (measured on 2019 and 2022; 2025's leaves
	//! tombstones out, the live count); spec 088 reads the rowgroup metadata that makes it exact (#551).
	int64_t rows = 0;
	uint8_t compression = 0;   // sysrowsets.cmprlevel: 0 none, 1 row, 2 page, 3 columnstore, 4 archive
	int16_t filegroup_id = 0;  // its in-row unit's (= the scheme's destination, E7)
	std::string filegroup;	   // its name (sysclsobjs class 31), "" when not listed
	//! Spec 101 E11: the data file its rows' first IAM page is in, in words, when the backup leaves that file out (a
	//! partial, file or filegroup backup): its rows are not here. Empty otherwise -- a partition with no page too.
	std::string left_out;
	//! Its layout, an index into CatalogTable::layouts (CatalogTable::Layout); only when the table is
	//! decodable. Rows are decoded per rowset: partitions may differ (in compression, after a SWITCH). A clustered
	//! columnstore's partition has none (its rowset is no rowstore: CatalogTable::Layout refuses it), its delta
	//! stores theirs (CatalogRowgroup::layout).
	size_t layout = 0;
	//! A clustered columnstore's rowgroups, by id (spec 088); empty for any other table.
	std::vector<CatalogRowgroup> rowgroups;
	//! A clustered columnstore's delete bitmap (sysrowsets ownertype 2, 0 none) and its layout, an index into
	//! CatalogTable::layouts: its own two int columns, (rowgroup, tuple), its key (spec 090 PR 4: restore mode redoes
	//! and undoes its PAGE-compressed records by it). CatalogRowgroup::NO_LAYOUT for none, or one whose layout could
	//! not be had -- not the table's reason: the scan reads the bitmap as it always has; restore mode guards it.
	uint64_t delete_bitmap = 0;
	size_t delete_bitmap_layout = CatalogRowgroup::NO_LAYOUT;
};

//! A partition function's boundary as sysobjvalues holds it: a sql_variant, or NULL (a legal
//! boundary, the lowest value: sys.partition_range_values shows it so).
struct PartitionBoundary {
	bool is_null = false;
	std::string bytes;
};

//! A partitioned table's partitioning (E7; spec 085 § Rules, catalog, partitioning).
struct CatalogPartitioning {
	int32_t function_id = 0;
	std::string function_name;
	int32_t scheme_id = 0;
	std::string scheme_name;
	int32_t column_id = 0;	// the partitioning column (sysiscols' partition ordinal 1)
	std::string column_name;
	//! The function's parameter (systypedsubobjs class 30): its type as a column's (TYPE_NAME by utype).
	uint8_t parameter_xtype = 0;
	std::string parameter_type_name;
	std::string parameter_system_type_name;
	int16_t parameter_length = 0;
	uint8_t parameter_precision = 0;
	uint8_t parameter_scale = 0;
	uint32_t parameter_collation = 0;
	bool range_right = false;
	int32_t fanout = 0;	 // partitions; boundaries = fanout - 1
	//! The boundaries, by boundary id 1..fanout-1 (positional: SPLIT / MERGE renumber them): each a
	//! sql_variant in the parameter's own type (a varbinary one without its trailing zero bytes, as
	//! the server stores and prints it).
	std::vector<PartitionBoundary> boundaries;
	std::vector<std::string> destinations;	// filegroup names by destination (= partition number) 1..fanout
	std::string next_used;					// the destination past the fanout, "" when none
	//! Why the partitioning cannot be given exactly (D13: named, never a guess); empty otherwise. With a
	//! reason the boundaries are empty (never a partial list); the destinations and NEXT USED are given
	//! when only the boundaries could not be (they do not depend on the values), empty otherwise. The
	//! rows are read either way: partitioning is reference only.
	std::string reason;
};

//! An allocation unit of one of the table's rowsets (any index), with its rowset's fields.
struct CatalogUnit {
	SysAllocUnit unit;
	int32_t index_id = 0;
	int32_t partition_number = 0;
	uint8_t compression = 0;
};

enum class TableShape : uint8_t { Heap, Clustered, Columnstore };

//! Spec 101 E11: a data file the backup `store` reads leaves out that pages of `unit` are in (its first IAM page's), or
//! may be in (another of its filegroup's); null when there is none, or the unit has no page.
const AllocationMap::LeftOutFile *LeftOutFileOf(const PageStore &store, const SysAllocUnit &unit);

struct CatalogTable {
	int32_t object_id = 0;
	int32_t schema_id = 0;
	std::string schema_name;
	std::string name;
	//! sys.objects.type, trimmed: "U" a user table, "S" a system base table, "IT" an internal table.
	std::string type = "U";
	//! sys.objects.is_ms_shipped: made by SQL Server (every S and IT table, and a U table a feature creates).
	bool is_ms_shipped = false;
	//! sysschobjs.pid: an internal table's parent (a queue's, an XML index's table), else 0.
	int32_t parent_object_id = 0;
	std::string created;  // datetime, 8 bytes in record form (ticks, then days)
	std::string modified;
	TableShape shape = TableShape::Heap;
	std::vector<CatalogPartition> partitions;  // owner type 1, by partition number
	//! Its base index's data space is a partition scheme; `partitioning` then describes it.
	bool partitioned = false;
	CatalogPartitioning partitioning;
	int64_t row_count = 0;	// the partitions' rows summed (CatalogPartition::rows: tombstones too)
	//! False: a count negative, or the sum past int64 (row_count is 0); or a clustered columnstore's sum below 0 (kept
	//! in row_count), its counts of different times, which the log's changes after them settle (RecoveredRowCount).
	bool row_count_known = true;
	//! False: row_count is an estimate (a scan's cardinality), not a count to list -- a clustered columnstore's delete
	//! bitmap may have tuples of rowgroups a REORGANIZE replaced (CatalogRowgroup::Replaced), none of its tuples taken
	//! off: LiveDeletedRows counts those to take.
	bool row_count_exact = true;
	std::vector<CatalogColumn> columns;	 // by column id
	//! A graph table's: the database's nodes and edges by object id, shared by its graph tables; else null.
	std::shared_ptr<const GraphNames> graph_names;
	std::vector<CatalogUnit> units;
	//! Spec 101 part 2: a memory-optimized table, by its object's flag (sysschobjs.status2 0x8) or a rowset in an FX
	//! filegroup (a clustered columnstore index's are not in one) -- its rows In-Memory OLTP's checkpoint files and
	//! LOP_HK records, not pages. Not decodable until part 2's step B; its counts unknown.
	bool memory_optimized = false;
	//! Whether the scan can read the table; `reason` names what it cannot when not (spec 085 D13).
	bool decodable = false;
	std::string reason;
	//! Spec 101 E11: rows of it, or values its rows store off row, are or may be in data files the backup leaves out: a
	//! scan gives what the backup has, with a WARNING, so no state to bring another copy of the table to.
	bool rows_left_out = false;
	//! The layouts of its partitions, each distinct one once (a table of 15000 partitions has one
	//! layout, not 15000 copies of it, review of #551); only when decodable. A shared layout's
	//! `rowset_id` is 0: a partition's own is CatalogPartition::rowset_id (a unit looked up by the
	//! layout's would be the first partition's for every partition).
	std::vector<RowsetLayout> layouts;
	const RowsetLayout &Layout(const CatalogPartition &p) const {
		if (p.layout >= layouts.size()) {
			throw FormatError("backup: " + schema_name + "." + name + " has no layout: it is not decodable");
		}
		return layouts[p.layout];
	}
};

struct CatalogView {
	int32_t object_id = 0;
	int32_t schema_id = 0;
	std::string schema_name;
	std::string name;
	std::string created;
	std::string modified;
	bool is_encrypted = false;
	//! sys.objects' is_ms_shipped. False for every view listed today: IsUserView leaves the MS-shipped ones out.
	bool is_ms_shipped = false;
	//! The T-SQL text; Absent for an encrypted view (its bytes are obfuscated, never read).
	ModuleDefinition definition;
	//! Why the view's own row cannot be trusted (its schema is not one); empty otherwise.
	std::string reason;
	//! A unique clustered index stores its rows (task 16f): CatalogModel::FindIndexedView has them.
	bool indexed = false;
};

struct CatalogModel {
	std::vector<CatalogSchema> schemas;	 // by id
	std::vector<CatalogTable> tables;	 // by schema name, then name (bytes)
	std::vector<CatalogView> views;		 // by schema name, then name (bytes)
	//! The indexed views' stored rows, described as a clustered table's (by schema name, then name).
	std::vector<CatalogTable> indexed_views;

	//! The table `name` of schema `schema`, or null (a binary search).
	const CatalogTable *FindTable(const std::string &schema, const std::string &name) const;
	//! The view `name` of schema `schema`, or null; and its stored rows when it is indexed.
	const CatalogView *FindView(const std::string &schema, const std::string &name) const;
	const CatalogTable *FindIndexedView(const std::string &schema, const std::string &name) const;
	//! The schema `id`'s name, or "" when the catalog has none (a binary search).
	std::string SchemaName(int32_t id) const;
};

//! A type as T-SQL declares it: a system type with its length, precision or scale (nchar / nvarchar
//! counted in characters); an alias or a CLR type by its own name. `user_type_id` tells SQL Server 2025's
//! vector (255), written `vector(n)`, from an alias type that is only named vector (review of #652): no
//! default, so a caller says which type it describes (0: a system type, or a type that cannot be a vector).
std::string SqlTypeText(const std::string &type_name, const std::string &system_type_name, uint8_t system_type_id,
						int16_t max_length, uint8_t precision, uint8_t scale, int32_t user_type_id);

//! `c`'s declared type (Declared): an encrypted column's too.
std::string SqlTypeText(const CatalogColumn &c);

//! The most bytes of one module's text the catalog reads (a view's definition is nvarchar(max)).
static constexpr uint64_t MAX_MODULE_TEXT_BYTES = 64ull << 20;
//! The most bytes of off-row values one call of a catalog function reads in all (each within
//! MAX_MODULE_TEXT_BYTES): a crafted file whose rows all point to one large LOB must not cost its size
//! once per row.
static constexpr uint64_t MAX_CALL_OFF_ROW_BYTES = 1ull << 30;

//! Refuses a value the reader cannot give (a FormatError naming `what`), or returns: how the model
//! asks whether a partition boundary decodes, so that the model's `reason` and the value
//! mssql_backup_tables gives are one verdict (review of #551). The extension passes the DuckDB-side
//! decoder (SqlVariantValue); without one, a boundary is checked against its parameter only.
using BoundaryCheck = std::function<void(const SqlVariant &value, const std::string &what)>;

//! The base tables partitioning is read from (E7), each read through its own description. A key listed
//! twice is kept in a `*_twice` set and refuses only what uses it (D13).
struct PartitionCatalog {
	struct Function {
		std::string name;
		bool range_right = false;
		int32_t fanout = 0;
	};
	struct Parameter {
		uint8_t xtype = 0;
		int32_t user_type = 0;
		int16_t length = 0;
		uint8_t precision = 0, scale = 0;
		uint32_t collation = 0;
	};
	std::map<int32_t, Function> functions;								 // sysclsobjs class 30
	std::map<int32_t, Parameter> parameters;							 // systypedsubobjs class 30, subid 1
	std::map<int32_t, std::map<int32_t, PartitionBoundary>> boundaries;	 // sysobjvalues valclass 30
	std::set<std::pair<int32_t, int32_t>> boundaries_twice;				 // (function, boundary id)
	std::map<int32_t, std::string> filegroups, schemes;					 // sysclsobjs class 31
	std::set<int32_t> memory_optimized;							 // class 31's filegroups of type FX (spec 101 part 2)
	std::map<int32_t, int32_t> scheme_function;					 // syssingleobjrefs class 31
	std::map<int32_t, std::map<int32_t, int32_t>> destinations;	 // class 30: scheme -> dest -> fg
	std::map<std::pair<int32_t, int32_t>, int32_t> data_space;	 // class 7: (object, index) -> space
	std::map<std::pair<int32_t, int32_t>, int32_t> partition_column;  // sysiscols, partition ordinal 1
	std::set<int32_t> functions_twice, data_spaces_twice, parameters_twice, schemes_twice;
	std::set<std::pair<int32_t, int32_t>> destinations_twice, data_space_twice, partition_column_twice;
	std::set<int32_t> boundaries_off_row;  // functions with a boundary stored off-row
	//! A table of these could not be read: the partitioning of a table it leaves unknown is named so.
	std::string reason;
	//! syssingleobjrefs was read whole: a table with no data-space row is then on the default one,
	//! whatever table failed after it.
	bool data_spaces_read = false;
};

//! The partitioning catalog: `classes` is sysclsobjs, read already by the model; the other tables are
//! read only when it lists a partition scheme (a database without one reads none of them).
PartitionCatalog ReadPartitionCatalog(const PageStore &store, const BootstrapTables &tables,
									  const SystemTable &classes);

//! Table `t`'s partitioning from `pc` into t.partitioned / t.partitioning, or its reason (D13): named,
//! never a guess and never a partial list. `base_index` is its heap's 0 or clustered 1; `check`, when
//! given, decides whether each boundary decodes. `type_names` is sysscalartypes by id.
void DescribePartitioning(const PartitionCatalog &pc, const std::unordered_map<int32_t, std::string> &type_names,
						  int32_t base_index, const BoundaryCheck &check, CatalogTable &t);

//! Which objects a model is built for (task 16e: the names a catalog function's filter or a scan
//! asks for), by name as stored. A kind not narrowed is every object of it; one narrowed to an empty
//! set is none. The schemas themselves are never narrowed; mssql_backup_schemas narrows tables and
//! views by schema only, so its counts stay whole.
struct CatalogScope {
	bool by_schema = false;
	std::set<std::string> schemas;
	bool by_table = false;
	std::set<std::string> tables;  // table names
	bool no_tables = false;
	bool by_view = false;
	std::set<std::string> views;  // view names
	bool no_views = false;
	//! Task 23: an ATTACH's filters and exclusions, over the schema and the table's or view's name;
	//! none: every object.
	std::shared_ptr<const std::function<bool(const std::string &schema, const std::string &name)>> objects;

	bool WantsTable(const std::string &schema, const std::string &name) const {
		return !no_tables && (!by_schema || schemas.count(schema)) && (!by_table || tables.count(name)) &&
			   (!objects || (*objects)(schema, name));
	}
	//! Whether every table is wanted, whatever its schema and name (views aside): a model built for it holds every
	//! table of its catalog (CopiedModel, review of #840).
	bool EveryTable() const {
		return !no_tables && !by_schema && !by_table && !objects;
	}
	bool WantsView(const std::string &schema, const std::string &name) const {
		return !no_views && (!by_schema || schemas.count(schema)) && (!by_view || views.count(name)) &&
			   (!objects || (*objects)(schema, name));
	}
	bool operator==(const CatalogScope &o) const {
		return by_schema == o.by_schema && schemas == o.schemas && by_table == o.by_table && tables == o.tables &&
			   no_tables == o.no_tables && by_view == o.by_view && views == o.views && no_views == o.no_views &&
			   objects == o.objects;
	}
};

//! Sets each column's duckdb_name (CatalogColumn), in the table's order.
void AssignDuckDBNames(std::vector<CatalogColumn> &columns);

//! Spec 097 task 5 (the second review of #725): the base tables the model warms in one round before it reads them --
//! sysobjvalues where the scope needs the modules' texts, syscsrowgroups where it describes a columnstore, and where
//! `classes` (sysclsobjs) lists a partition scheme the partitioning tables ReadPartitionCatalog reads then
//! (sysobjvalues, systypedsubobjs, syssingleobjrefs, sysiscols).
std::vector<std::string> ModelWarmTables(const SystemTable &classes, bool texts_needed, bool columnstore_needed);

//! The catalog model of the database whose base tables are `tables`, its other system tables read
//! through `store`. What one object's rows get wrong is named on that object (D13): a table the scan
//! cannot read -- its schema or a column's type not in the catalog, an added column's default it
//! cannot use, a feature not read yet -- is listed with `decodable` false and its reason; a
//! definition that cannot be read is Unreadable with its reason. Coarser than D13 for now: an unusable
//! default refuses the table, not the column. A FormatError only for what the model as a whole rests on (a system table
//! missing, a malformed row of sysclsobjs or sysscalartypes). Only the tables and views `scope` asks for are described
//! and listed: their columns, layouts, defaults, partitioning and definitions are the per-object cost; the system
//! tables are read whole.
CatalogModel BuildCatalogModel(const PageStore &store, const BootstrapTables &tables,
							   const BoundaryCheck &check = BoundaryCheck(),
							   const CatalogScope &scope = CatalogScope());

//! The flag of a module's sysobjvalues `value` that says its text is Latin-1, not UTF-16LE.
constexpr int64_t MODULE_TEXT_LATIN1 = 0x2;

//! A module's text from its sysobjvalues bytes and flags (`value`, a sql_variant int): Latin-1 bytes
//! when the flags have MODULE_TEXT_LATIN1, else UTF-16LE; UTF-8 either way.
std::string ModuleText(const std::string &bytes, int64_t flags, const std::string &what);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
