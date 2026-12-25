//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_system_tables.hpp
//
// Spec 085 PR 2b step 5 (task 11): the database's system base tables, read from the backup's pages.
//
// A rowset's physical layout -- per column its rscolid, type, fixed offset or variable index, null
// bit and bit position (sysrscols) and its name (syscolpars) -- and ONE decoder of a FixedVar record
// through it (spec 085 § Rules, records): dropped columns skipped, a column added after the record
// was written (its null bit past the record's column count) its default or NULL, the null bitmap,
// fixed bytes at an offset, a variable column by index (empty past the record's variable count),
// a complex variable column kept as its in-row bytes and marked off-row, a forwarded record's back
// pointer left out, a uniquifier left out.
//
// The five bootstrap tables -- sysallocunits, sysrowsets, sysschobjs, syscolpars, sysrscols -- cannot
// be described before they are read, so their layouts are a table of literals (the fields the reader
// takes), decoded by the same decoder. sysallocunits is read along its leaf chain from the boot page's
// dbi_firstSysIndexes, and its own row's IAM chain must list exactly those level-0 data pages; the other four
// through their IAM chains (DQ-40), found by their fixed allocation unit ids. Once read, every
// literal is checked against the tables' own description of themselves (sysrscols + syscolpars), so
// a version that moves a field is refused by name rather than misread. Measured on the lane's
// 2017-2025 sets of the samples' database in R2 (2026-11-10): the fields sit where the literals put them on all four;
// 2022 added a trailing sysrscols column (ordlock), which the literals do not take. Any other system table is read
// through its own description (ReadSystemTable). DuckDB-free (D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_boot.hpp"
#include "backup/backup_iam.hpp"
#include "backup/backup_page.hpp"
#include "backup/backup_record.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! The xtype values the record decoder knows (sys.types' system_type_id).
constexpr uint8_t XTYPE_IMAGE = 34;
constexpr uint8_t XTYPE_TEXT = 35;
constexpr uint8_t XTYPE_UNIQUEIDENTIFIER = 36;
constexpr uint8_t XTYPE_DATE = 40;
constexpr uint8_t XTYPE_TIME = 41;
constexpr uint8_t XTYPE_DATETIME2 = 42;
constexpr uint8_t XTYPE_DATETIMEOFFSET = 43;
constexpr uint8_t XTYPE_TINYINT = 48;
constexpr uint8_t XTYPE_SMALLINT = 52;
constexpr uint8_t XTYPE_INT = 56;
constexpr uint8_t XTYPE_SMALLDATETIME = 58;
constexpr uint8_t XTYPE_REAL = 59;
constexpr uint8_t XTYPE_MONEY = 60;
constexpr uint8_t XTYPE_DATETIME = 61;
constexpr uint8_t XTYPE_FLOAT = 62;
constexpr uint8_t XTYPE_SQL_VARIANT = 98;
constexpr uint8_t XTYPE_NTEXT = 99;
constexpr uint8_t XTYPE_BIT = 104;
constexpr uint8_t XTYPE_DECIMAL = 106;
constexpr uint8_t XTYPE_NUMERIC = 108;
constexpr uint8_t XTYPE_SMALLMONEY = 122;
constexpr uint8_t XTYPE_BIGINT = 127;
constexpr uint8_t XTYPE_VARBINARY = 165;
constexpr uint8_t XTYPE_VARCHAR = 167;
constexpr uint8_t XTYPE_BINARY = 173;
constexpr uint8_t XTYPE_CHAR = 175;
constexpr uint8_t XTYPE_TIMESTAMP = 189;
constexpr uint8_t XTYPE_NVARCHAR = 231;
constexpr uint8_t XTYPE_NCHAR = 239;
constexpr uint8_t XTYPE_CLR = 240;	// hierarchyid, geometry, geography, a user-defined CLR type
constexpr uint8_t XTYPE_XML = 241;

//! One physical column of a rowset (a sysrscols row, named by syscolpars).
struct PhysicalColumn {
	std::string name;
	int32_t rscolid = 0;
	int32_t hbcolid = 0;
	uint8_t xtype = 0;
	//! Bytes, for binary / char / nchar and the variable types; 0 for a MAX type. sysrscols.ti carries
	//! it above the xtype, where a decimal / numeric has its precision and scale instead (one byte
	//! each) and a time / datetime2 / datetimeoffset its scale (E20): those are in `precision` /
	//! `scale`, and `length` is 0.
	uint16_t length = 0;
	uint8_t precision = 0;
	uint8_t scale = 0;
	uint32_t collation = 0;	 // a CollationId
	uint32_t status =
		0;	// 0x2 dropped, 0x10 uniquifier, 0x80 NOT NULL, 0x100 sparse, 0x200 has a default, 0x800 encrypted
	int16_t offset = 0;		// > 0 a fixed offset in the record, -n the n-th variable column; 0 sparse
	uint16_t null_bit = 0;	// 1-based, in the null bitmap; 0 for a sparse column (E24)
	uint8_t bit_position = 0;
	int16_t ordkey = 0;	 // its place in the clustered index key, 1-based; 0 when not a key column
	//! A nullable char / binary declared under ANSI_PADDING OFF (syscolpars.status lacks 0x2): read as
	//! the server returns it, its trailing spaces / zero bytes left out -- trimmed from a fixed column of
	//! an uncompressed rowset (LocateValue), as stored in a CD one (E22). The model's to set.
	bool unpadded = false;
	//! The value of a column added after a record was written (sysseobjvalues; the model's to give).
	bool has_default = false;
	std::string default_bytes;

	bool Dropped() const {
		return (status & 0x2) != 0;
	}
	bool Uniquifier() const {
		return (status & 0x10) != 0;
	}
	bool HasDefaultStatus() const {
		return (status & 0x200) != 0;
	}
	//! A sparse column (spec 086 PR 3, E24): its value is the entry of its hbcolid in the record's sparse
	//! vector, not in the fixed part or a variable column of its own.
	bool Sparse() const {
		return (status & 0x100) != 0;
	}
	//! A column under Always Encrypted (spec 101, E10): its value is the ciphertext, a varbinary whatever type it is
	//! declared as (LayoutOf describes it so).
	bool Encrypted() const {
		return (status & 0x800) != 0;
	}
	//! `size` bytes of this column's value without the padding an `unpadded` column's server leaves out
	//! (trailing spaces of a char, zero bytes of a binary), one byte kept: the server reads '' and 0x as one
	//! space / one zero byte (measured 2026-11-24, DATALENGTH 1, sparse or not); `size` as it is otherwise.
	uint32_t Unpadded(const uint8_t *data, uint32_t size) const {
		if (unpadded) {
			const uint8_t pad = xtype == XTYPE_CHAR ? 0x20 : 0x00;
			while (size > 1 && data[size - 1] == pad) {
				size--;
			}
		}
		return size;
	}
	//! Bytes the column takes in the fixed part: its type's width, or for a type the reader does not
	//! know the length sysrscols gives it (read as its bytes); a FormatError when neither says.
	uint16_t FixedLength(const std::string &table) const;
	//! A decimal stored as a variable column of an uncompressed rowset: the vardecimal storage format
	//! (sp_tableoption, sysrowsets.status 0x1000; measured on 2017 and 2025). Its value is in the form a ROW-compressed
	//! one is in (E22), empty for zero; RowRecord::Locate gives it in the uncompressed form.
	//! True for a compressed rowset's decimals too, which are stored variable whatever the table option: the
	//! compression is the rowset's, not the column's. A caller to whom it matters asks RowsetLayout::compression.
	bool Vardecimal() const {
		return offset < 0 && (xtype == 106 || xtype == 108);
	}
};

//! `xtype` is a fixed-width type the reader knows (FixedLength computes its width from the type).
bool KnownFixedXtype(uint8_t xtype);
//! The variable storage types the record decoder reads (varbinary, varchar, nvarchar, text, ntext,
//! image, sql_variant, xml, a CLR type's 240).
bool KnownVariableXtype(uint8_t xtype);

//! The column's fields sysrscols.ti carries: the xtype in its low byte, then the length, or a decimal's
//! precision and scale, or a time type's scale (E20: 0x0412 is decimal(18, 4), 0x07 datetime2(7)).
void SetTypeInfo(PhysicalColumn &column, uint32_t ti);

//! The longest ciphertext Always Encrypted makes of a value of a type declared `max_length` bytes long (E10): a
//! version byte, a 32-byte MAC, a 16-byte IV and the value in whole 16-byte blocks, padded by at least a byte. 0 where
//! a varbinary(n) does not hold it (a (max) type's, one of char(8000)): it may be stored off row.
uint16_t CiphertextLength(int32_t max_length);

//! A rowset's physical columns, in rscolid order.
struct RowsetLayout {
	std::string table;	// for errors
	uint64_t rowset_id = 0;
	//! sysrowsets.cmprlevel: 0 none (FixedVar records), 1 ROW (CD records: every column a CD index,
	//! -offset - 1; spec 086 PR 1).
	uint8_t compression = 0;
	std::vector<PhysicalColumn> columns;
	//! Spec 086 PR 3 (E24), set by IndexSparse: a column of the layout is sparse, live or dropped, so a
	//! record may end in a sparse vector; and the null bit of the column at each variable index (0 for the uniquifier,
	//! none), which says whether a tagged column there could still be a regular column (FindSparseVector).
	bool sparse = false;
	std::vector<uint16_t> var_null_bits;
	//! The hbcolids of its sparse columns, live or dropped, ascending.
	std::vector<int32_t> sparse_hbcolids;
	//! A column the engine adds to the table's rows, which no syscolpars row names (rscolid 0x08000000 and up: change
	//! tracking's, a bigint it rewrites on every UPDATE, a value's change or none), is among `columns`, unnamed.
	bool engine_columns = false;

	//! The column named `name`, or null.
	const PhysicalColumn *Find(const std::string &name) const;
	//! Its index in `columns`; a FormatError naming it when the layout has none.
	size_t IndexOf(const std::string &name) const;
};

//! Sets `layout.sparse`, `layout.var_null_bits` and `layout.sparse_hbcolids` from its columns (LayoutOf's last step; a
//! layout built by hand calls it when it has a sparse column).
void IndexSparse(RowsetLayout &layout);

//! One column's value in a decoded record.
struct SystemValue {
	bool is_null = true;
	bool off_row = false;  // a complex column: `bytes` is its in-row pointer, not the value
	std::string bytes;	   // fixed bytes, a variable column's bytes; a bit as one byte 0 / 1
};

//! A record's values, one per column of its layout (dropped and uniquifier columns stay null).
struct SystemRow {
	std::vector<SystemValue> values;
	PagePointer page;
	uint16_t slot = 0;
};

//! Where one column's value lies in a record: no copy. The scan's staging and DecodeRecord read it.
enum class ValueState : uint8_t {
	Null,	  // the null bitmap's NULL, or a dropped column
	Inline,	  // `data` in the record: the fixed bytes (a bit's whole byte), or a variable column's
	OffRow,	  // a complex variable column: `data` is its in-row pointer (row-overflow, LOB root)
	Default,  // added after the record was written: `data` is the layout's default_bytes
};
struct ValueRef {
	ValueState state = ValueState::Null;
	const uint8_t *data = nullptr;
	uint32_t size = 0;
};

//! The variable columns of `record` that belong to the table: all of them for a primary record, all
//! but the last for a forwarded one, whose last is the back pointer (checked: complex, 10 bytes, tag
//! 0x0400; else a FormatError naming `table`).
size_t RowVarCount(const RecordView &record, const std::string &table);

//! A forwarded record's place before it moved (its back pointer): the row's identity (`_mssql_rid`).
struct RowLocation {
	PagePointer page;
	uint16_t slot = 0;
};
RowLocation ForwardedFrom(const RecordView &record, const std::string &table);

//! A record's sparse vector (spec 086 PR 3, E24): u16 0x0005, u16 n, n ascending hbcolids, n ascending
//! u16 end offsets from the vector's start (bit 15: the value is an off-row pointer), the values from
//! 4 + 4n. An absent column is NULL; an entry of length 0 an empty value.
struct SparseVector {
	const uint8_t *data = nullptr;	// the vector's first byte, in its page; null for a record without one
	uint16_t size = 0;
	uint16_t count = 0;

	//! The entry of `hbcolid`: Inline / OffRow, or Null when the vector has none.
	ValueRef Find(int32_t hbcolid) const;
};

//! The sparse vector of `record`, whose table variable columns are `var_count` (RowVarCount): its last
//! one, when `layout` has a sparse column and that column is complex and starts with 0x0005 (the vector follows
//! the regular variable columns stored; trailing NULL and empty ones are left out before it), whatever the null
//! bitmap says (review of #626). Past every regular column it must be one. Every part checked: a FormatError
//! naming the table and the record's offset -- except where the bitmap says the regular column at that index
//! holds a value: the vector must then also pass stricter checks (every id a sparse column's, the last value
//! ending at its end), else it is that column when it has a LOB root pointer's 16 bytes, and
//! a FormatError otherwise. None (data null) otherwise.
SparseVector FindSparseVector(const RecordView &record, size_t var_count, const RowsetLayout &layout);

//! Column `k` of `layout` in `record`, whose table variable columns are `var_count`
//! (RowVarCount), by spec 085 § Rules, records, in its order: dropped -> Null; a sparse column -> its
//! entry in `sparse` (FindSparseVector; spec 086 PR 3), Null without one; null bit past the
//! record's column count -> Default when the layout gives one (a FormatError when the column has
//! the default status and none was given, which would read NULL where the server reads the
//! default; else Null); NULL bit -> Null; a fixed offset -> Inline, bounded by the fixed part (a bit
//! column's whole byte; its bit is `bit_position`; an `unpadded` char / binary without its trailing
//! spaces / zero bytes); a variable column -> Inline / OffRow, empty past
//! the record's count. The uniquifier is a variable column like the others (empty = 0).
ValueRef LocateValue(const RecordView &record, size_t var_count, const SparseVector &sparse, const RowsetLayout &layout,
					 size_t k);

//! The record `record` through `layout`: one value per column (dropped and uniquifier columns NULL,
//! a bit as one byte 0 / 1, LocateValue's rules and errors).
std::vector<SystemValue> DecodeRecord(const RecordView &record, const RowsetLayout &layout);
struct RowRecord;
//! The same over a row as a reader takes it (backup_cd_record.hpp): a FixedVar record, or a ROW / PAGE-compressed
//! one whose values CdRow has put in the uncompressed form (a bit in its byte at bit_position, as either holds it).
std::vector<SystemValue> DecodeRow(const RowRecord &row, const RowsetLayout &layout);

//! Value `value` of column `column` of `layout` as an integer (tinyint / smallint / int / bigint /
//! bit; tinyint and bit unsigned, the others sign-extended), a string (nvarchar / nchar as UTF-16, every unit kept;
//! char / varchar bytes as they are), a binary(6) page pointer. NULL is `null_value`, "" and the null pointer. A value
//! of another type, or of another size than its type's, is a FormatError naming the column.
int64_t ValueInt(const RowsetLayout &layout, size_t column, const SystemValue &value, int64_t null_value = 0);
std::string ValueText(const RowsetLayout &layout, size_t column, const SystemValue &value);
PagePointer ValuePointer(const RowsetLayout &layout, size_t column, const SystemValue &value);

//! A table's rows and the layout they were decoded through.
struct SystemTable {
	RowsetLayout layout;
	std::vector<SystemRow> rows;

	//! Column `name`'s index (IndexOf).
	size_t Column(const std::string &name) const {
		return layout.IndexOf(name);
	}
	//! ValueInt / ValueText / ValuePointer of row `row`'s column `column`.
	int64_t Int(size_t row, size_t column, int64_t null_value = 0) const {
		return ValueInt(layout, column, rows[row].values[column], null_value);
	}
	std::string Text(size_t row, size_t column) const {
		return ValueText(layout, column, rows[row].values[column]);
	}
	PagePointer Pointer(size_t row, size_t column) const {
		return ValuePointer(layout, column, rows[row].values[column]);
	}
	bool IsNull(size_t row, size_t column) const {
		return rows[row].values[column].is_null;
	}
};

struct SysAllocUnit {
	uint64_t auid = 0;
	uint8_t type = 0;		// 1 IN_ROW_DATA, 2 LOB_DATA, 3 ROW_OVERFLOW_DATA; 0 a deferred drop
	uint64_t owner_id = 0;	// the rowset
	int32_t status = 0;
	int16_t filegroup_id = 0;
	PagePointer first_page;
	PagePointer root_page;
	PagePointer first_iam;
};

struct SysRowset {
	uint64_t rowset_id = 0;
	uint8_t owner_type = 0;
	int32_t object_id = 0;		   // idmajor
	int32_t index_id = 0;		   // idminor: 0 heap, 1 clustered
	int32_t partition_number = 0;  // numpart
	int32_t status = 0;
	int64_t rows = 0;		  // rcrows
	uint8_t compression = 0;  // cmprlevel: 0 none, 1 row, 2 page, 3 columnstore
};

//! sysschobjs.status2's memory-optimized bit (OBJTAB2_HEKATON).
static constexpr int32_t OBJECT_MEMORY_OPTIMIZED = 0x8;

struct SysObject {
	int32_t id = 0;
	std::string name;
	int32_t schema_id = 0;	// nsid
	int32_t status = 0;
	std::string type;  // char(2): 'U ', 'S ', 'V ', ...
	int32_t parent_id = 0;
	std::string created;  // datetime, 8 raw bytes
	std::string modified;
	//! sysschobjs.status2: 0x8 a memory-optimized table (OBJTAB2_HEKATON, sys.tables.is_memory_optimized; spec 101
	//! part 2).
	int32_t status2 = 0;
};

struct SysColumn {
	int32_t object_id = 0;
	int16_t number = 0;	 // 0 a table's column
	int32_t column_id = 0;
	std::string name;
	uint8_t xtype = 0;
	int32_t user_type = 0;
	int16_t length = 0;	 // -1 MAX
	uint8_t precision = 0;
	uint8_t scale = 0;
	uint32_t collation_id = 0;
	int32_t status = 0;	 // bit 0: NOT NULL
};

struct SysRsCol {
	uint64_t rowset_id = 0;
	int32_t rscolid = 0;
	int32_t hbcolid = 0;
	uint32_t ti = 0;  // low byte the xtype, then the length, or precision and scale
	uint32_t collation = 0;
	int16_t ordkey = 0;
	uint32_t status = 0;
	int16_t offset = 0;
	uint16_t null_bit = 0;
	uint8_t bit_position = 0;
};

//! The five bootstrap tables, decoded, with the indexes every lookup goes through (BuildIndexes).
struct BootstrapTables {
	std::vector<SysAllocUnit> allocation_units;
	std::vector<SysRowset> rowsets;
	std::vector<SysObject> objects;
	std::vector<SysColumn> columns;
	std::vector<SysRsCol> rscols;

	//! Builds the lookups over the five vectors (ReadBootstrapTables does), and refuses by name what
	//! a database cannot hold twice: an allocation unit, an object id, a system table's name, a
	//! table's column (number 0) by colid, a rowset's physical column by rscolid, two in-row units of
	//! one rowset. Call it again after changing a vector's membership; positions are indexed, so an
	//! element changed in place is seen.
	//! `copies` (PageStore::LogVersionCopy): the rows are of pages copied at different times, so one a page split
	//! moved between two copies is in both: one of each is kept, for the database recovered over them is what is
	//! read, and checked. Two in-row units of one rowset are of two times too: the first is its unit.
	void BuildIndexes(bool copies = false);

	//! The allocation unit `auid`, or null.
	const SysAllocUnit *AllocationUnit(uint64_t auid) const;
	//! The object `id`, or null.
	const SysObject *Object(int32_t id) const;
	//! The system base table (type 'S ') named `name`, or null.
	const SysObject *SystemObject(const std::string &name) const;
	//! The layout of object `object_id`'s base rowset (index 0 heap or 1 clustered; one partition),
	//! from sysrscols and syscolpars: rscolid names the column syscolpars lists as colid. A base
	//! rowset with no in-row unit (a deferred drop, spec 085 § Rules) is not counted. A FormatError
	//! naming the object when it has no live base rowset, more than one (a partitioned table or a
	//! columnstore: the model takes each partition's rowset with LayoutOf), a physical column syscolpars does not name
	//! but the unnamed ones LayoutOf keeps, or more physical columns than a null bit can number.
	RowsetLayout BaseLayout(int32_t object_id) const;
	//! The layout of rowset `rowset` of object `object_id` (BaseLayout's, for any rowset of it). Columns syscolpars
	//! does not name are unnamed, no column of the table: a columnstore's delete bitmap's (ownertype 2) and a delta
	//! store's (ownertype 3) -- its hidden key (rscolid 0), a TOMBSTONE's column dropped since --, and a column the
	//! engine adds to any rowset's rows (rscolid 0x08000000 and up: change tracking's; `engine_columns`). Any other
	//! live column syscolpars does not name is a FormatError naming it.
	RowsetLayout LayoutOf(int32_t object_id, const SysRowset &rowset) const;
	//! Every sysrowsets row of object `object_id`, in sysrowsets' order.
	std::vector<const SysRowset *> RowsetsOf(int32_t object_id) const;
	//! Every allocation unit rowset `rowset_id` owns, in sysallocunits' order.
	std::vector<const SysAllocUnit *> UnitsOf(uint64_t rowset_id) const;
	//! A rowset's live columns by rscolid that Always Encrypted may hold: those sysrscols marks (`marked`,
	//! PhysicalColumn::Encrypted), and those it describes as varbinary with their length (`varbinary`), as it does an
	//! encrypted one up to SQL Server 2017.
	void EncryptedColumns(uint64_t rowset_id, std::set<int32_t> &marked, std::map<int32_t, uint16_t> &varbinary) const;
	//! The in-row allocation unit (type 1) of rowset `rowset_id`, or null.
	const SysAllocUnit *FindInRowUnit(uint64_t rowset_id) const;
	//! The LOB_DATA allocation unit (type 2) of rowset `rowset_id`, or null.
	const SysAllocUnit *FindLobUnit(uint64_t rowset_id) const;
	//! FindInRowUnit, with none a FormatError naming `table`.
	const SysAllocUnit &InRowUnit(uint64_t rowset_id, const std::string &table) const;

private:
	std::unordered_map<uint64_t, size_t> au_index_;
	std::unordered_map<int32_t, size_t> object_index_;
	std::unordered_map<std::string, size_t> system_object_index_;
	std::unordered_map<int32_t, std::vector<size_t>> rowsets_by_object_;
	std::map<std::pair<int32_t, int32_t>, size_t> column_index_;  // (object, colid), number 0
	std::vector<size_t> rscol_order_;							  // by (rowset, rscolid)
	std::unordered_map<uint64_t, size_t> in_row_index_;			  // rowset -> its in-row unit
	std::unordered_map<uint64_t, std::vector<size_t>> units_by_owner_;
};

//! The bootstrap tables of the database whose boot page is `boot`, every page through `store`.
//! FormatError naming the table and the page when a page is not one of the table's, a chain loops,
//! the IAM chain of sysallocunits lists other level-0 data pages than its leaf chain, a table's allocation unit
//! is missing, or a literal layout disagrees with the tables' own description (CheckBootstrapLayouts).
BootstrapTables ReadBootstrapTables(const PageStore &store, const BootPage &boot);

//! One row of bootstrap table `table` (decoded through BootstrapLayout(table)) appended to `out`'s
//! vector of it; a NOT NULL field that is NULL, or a value of the wrong size, is a FormatError naming
//! it. ReadBootstrapTables' own conversion (the fuzz harness drives it over synthetic pages); call
//! BuildIndexes after.
void AddBootstrapRow(BootstrapTables &out, const std::string &table, const SystemRow &row);

//! The reader's literal layouts of the five against their description in `tables`: per field the
//! name, type, fixed offset or variable index, null bit, and a fixed type's length.
void CheckBootstrapLayouts(const BootstrapTables &tables);

//! The literal layout the reader decodes bootstrap table `name` with (the fields it takes).
const RowsetLayout &BootstrapLayout(const std::string &name);

//! The system base table `name` (sysclsobjs, sysseobjvalues, sysobjvalues, ...), read through its
//! own description: its base rowset's in-row unit's IAM chain, every live level-0 data page of it,
//! records of types 0 and 1. A FormatError when the database has no such system table.
SystemTable ReadSystemTable(const PageStore &store, const BootstrapTables &tables, const std::string &name);

//! The most physical columns a table has (SQL Server's limit for a table that is not wide): a description of more
//! is damaged, a FormatError, not a table refused. The system-table decoder keeps a value per column of every row,
//! so a crafted description of a million columns must not multiply into every record.
static constexpr size_t MAX_SYSTEM_TABLE_COLUMNS = 1024;

//! Calls `row` for each record of the rowset whose in-row allocation unit is `unit`, through
//! `layout`: the unit's IAM chain, its live data pages of level 0 (each naming the unit in its
//! header), records of types 0 and 1 (freed slots, ghosts, stubs and index records skipped; two
//! slots of one page at one offset refused). A page's error names the table. A layout of more than
//! MAX_SYSTEM_TABLE_COLUMNS columns is a FormatError (a damaged description).
void ForEachRowsetRow(const PageStore &store, const SysAllocUnit &unit, const RowsetLayout &layout,
					  const std::function<void(const SystemRow &)> &row);
//! Spec 097 task 5: the system tables `units` (an open about to read them one after another) warmed in two rounds:
//! their IAM chains with the extents of each unit's first and root pages, then the first WARM_EXTENTS other extents of
//! each, read side by side (RunSideBySide) and dropped -- what stays is the file layer's cache, where the reads that
//! follow find them (over a remote file two rounds of fetches where each table took its own, measured 0.22 s each at
//! 100 ms). Only where that pays (WarmUpsPay: side by side, and a cache keeping the reads); else nothing is read. A
//! null unit is skipped. Nothing fails here but an interrupt the sweep raises (below): every range read here the reads
//! that follow read again (a wrong id's aside, which none needs), and an error is theirs to raise.
//! Spec 097 task 6: between the rounds, the extents the chains list asked of the index (SweepWhenWanted): where they
//! and what was read cover half a searched pass's cache blocks -- a catalog that grew with its data, spread over the
//! file --, the pass is swept first; the second round runs all the same (the review of #736), for the extents in a
//! pass no sweep read. `max_extents`: of each unit, the extents warmed (WARM_EXTENTS: ForEachDataPage's window; a
//! table read along its leaf chain wants them all).
static constexpr size_t WARM_EXTENTS = 32;
void WarmUnits(const PageStore &store, const std::vector<const SysAllocUnit *> &units,
			   size_t max_extents = WARM_EXTENTS);
//! WarmUnits of the system base tables `names`: a name the database has no table of skipped, and one the bootstrap
//! warmed already by its object id (once an opened backup; the model that calls this is built every statement).
void WarmSystemTables(const PageStore &store, const BootstrapTables &tables, const std::vector<std::string> &names);
//! The pages the IAM chain of `unit` lists, in chain order (its single pages, then every page of its
//! extents): each may hold none of the unit's rows (not live, an IAM page, an upper index level).
std::vector<PagePointer> UnitPages(const PageStore &store, const SysAllocUnit &unit);
//! In the FormatError of a catalog table recovery left inexact, so in the reason of a table it describes: without
//! recovery the copy may read (spec 089 D2, the applier's 'as_read').
constexpr const char *CATALOG_NOT_RECOVERED = "could not be recovered";
//! UnitPages' two halves, for a caller that reserves the list's memory before it is made (spec 089's
//! mssql_backup_changed_tables, review of #811): the IAM chain of `unit`, its page count checked against what the
//! backup carries and the tail laid out (a FormatError, nothing made); the most pages UnitPages lists from it; the
//! list.
AuPages ReadUnitChain(const PageStore &store, const SysAllocUnit &unit);
uint64_t UnitPagesBound(const PageStore &store, const SysAllocUnit &unit, const AuPages &chain);
std::vector<PagePointer> UnitPages(const PageStore &store, const SysAllocUnit &unit, const AuPages &chain);
//! Page `at` into `out` when it is a live level-0 data page (false otherwise); one naming another unit
//! than `unit` is a FormatError naming `table`, as is a page the store refuses.
bool ReadUnitDataPage(const PageStore &store, const SysAllocUnit &unit, const PagePointer &at, const std::string &table,
					  Page &out);
//! ReadUnitDataPage of page `at` from `extent`, the copy of its extent read once (PageStore::LoadExtent, spec 097 D8).
bool ReadUnitDataPageIn(const PageStore &store, const ExtentCopy &extent, const SysAllocUnit &unit,
						const PagePointer &at, const std::string &table, Page &out);
//! The records of types 0 and 1 of `page` through `layout`, each handed to `row` (ForEachRowsetRow's
//! rules for one page: freed slots, ghosts, stubs and index records skipped; two slots at one record
//! and a layout past MAX_SYSTEM_TABLE_COLUMNS refused).
void ForEachPageRow(const Page &page, const RowsetLayout &layout, const std::function<void(const SystemRow &)> &row);
//! The record offsets of `page`'s slots, by slot (0 for a freed one), checked as every reader of a page's records
//! checks them: the page whole, its slot array within it, no two slots at one record, and -- for FixedVar records
//! (`cd_records` false; a CD record's end is checked as it is read) -- no record running past the next one's start.
//! A FormatError naming `what`.
std::vector<uint16_t> CheckedSlotOffsets(const Page &page, const std::string &what, bool cd_records);
//! ForEachRowsetRow's rows, kept.
std::vector<SystemRow> ReadRowsetRows(const PageStore &store, const SysAllocUnit &unit, const RowsetLayout &layout);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
