//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_record_stager.hpp
//
// Spec 085 PR 2d, task 15: a user table's records into DuckDB vectors through the codec's staging
// (codec/staging) and the live read path's family kernels, so a backup's value decodes exactly as
// TYPE mssql decodes it off the wire (D6). A page holds a value in the form TDS stages it for every
// type but four (E20): datetime and smalldatetime (the time half first, the wire's day half first),
// money (a plain i64, the wire's high half first) and bit (one bit of a byte several columns share).
// Those four are put in the wire's form as they are copied into staging, so no kernel of their own is
// needed. Each column's way in (StageArm) is resolved once; a value is located by LocateValue (spec
// 085 § Rules, records), appended by its column's arm, and a chunk is published by one kernel call per
// column (FinalizeStagedColumn, shared with RowStager). [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_catalog_model.hpp"
#include "backup/backup_cd_record.hpp"
#include "backup/backup_lob.hpp"
#include "backup/backup_record.hpp"
#include "backup/backup_system_tables.hpp"
#include "backup/backup_type_forms.hpp"
#include "codec/clr/hierarchyid_codec.hpp"
#include "codec/clr/spatial_codec.hpp"
#include "codec/json/json_codec.hpp"
#include "codec/sql_vector/vector_codec.hpp"
#include "codec/staging/column_ops.hpp"
#include "codec/staging/column_staging.hpp"
#include "codec/variant/variant_codec.hpp"
#include "codec/xml/xml_codec.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "tds/tds_column_metadata.hpp"

#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! How a column's value goes into its staging; resolved once per column.
enum class StageArm : uint8_t {
	Direct,		 // the bytes are DuckDB's own: straight into the vector (integers, real, float)
	Fixed,		 // staged as they are for a batch kernel (decimal, date, time types, uniqueidentifier, smallmoney)
	SwapHalves,	 // datetime, smalldatetime, money: the two halves exchanged into the wire's order, then staged
	Bit,		 // a bit: its bit of the byte at its offset (a default's own byte), into the vector
	Utf16,		 // nvarchar, nchar: staged for the string kernel, which splits on a delimiter it adds
	Bytes,		 // varchar, char, varbinary, binary, timestamp: staged as they are
};

//! What a row's values stored off row need before the row is appended (D17; PR 3 S4): the bytes
//! the stager stages (its own memory, reserved with DuckDB; the buffer grown to exactly them), the
//! bytes it writes straight into an output vector's heap (DuckDB accounts those when it allocates
//! them, so they are held against the call's budget only), and the row's `_mssql_lob` map.
struct OffRowNeed {
	uint64_t staged = 0;
	uint64_t direct = 0;
	uint64_t map = 0;
	uint64_t Total() const {
		return staged + direct + map;
	}
	uint64_t Ours() const {
		return staged + map;
	}
};

class RecordStager {
public:
	//! A record's in-row part at most: the most bytes of values one row stages.
	static constexpr uint32_t IN_ROW_BYTES = 8060;
	//! The columns `column_ids` of `table`, in that order, read as ReadingOf says: converted to D6's
	//! type, or a type still to be converted as its stored bytes (BLOB). A column that is not readable
	//! (no stored value, a column set), one not in the table, or one the codec would stage another
	//! way than its type says is an InvalidInputException naming it. `forms`: how a column of a kernel's
	//! type is read (backup_type_forms), as the caller typed its output.
	RecordStager(const CatalogTable &table, const std::vector<int32_t> &column_ids, const TypeForms &forms);

	//! The output types, in `column_ids` order.
	const vector<LogicalType> &Types() const {
		return types_;
	}
	//! The records appended from now on are of `layout`'s rowset (a partition's own layout: an added
	//! column's default and the physical places can differ by partition). A column the layout does not
	//! hold where its type says, or a default of another width, is a FormatError naming it.
	void UseLayout(const RowsetLayout &layout);
	//! Where a value stored off row is read from (PR 3, backup_lob): pages through `fetch` (which must
	//! outlive the stager's use of it), on the units of the partition whose records are appended from
	//! now on -- set for every partition, since partitions sharing a layout have units of their own.
	void UseOffRow(const LobPageFetch *fetch, const LobUnits &units);
	//! Spec 088 task 6: the records appended from now on are a clustered columnstore's delta store's, whose (max) and
	//! json values carry E5§3.5's prefix byte, 0x21, before the value -- in the row, and as the first byte of the
	//! value a pointer stores off row (measured, fixture columnstore: an ordinary in-row root, kind 4, in the delta
	//! store's own LOB unit). Stripped as the value is staged. A value the row has no room for is E5's other form, 22
	//! bytes in the row: 0x11, and a pointer to a blob container in the columnstore's own LOB unit
	//! (LobUnits::columnstore; ReadOffRowEntry). Another first byte, or none, is a FormatError naming the column. `on`
	//! false: records of a rowset with no prefix again.
	void UseValuePrefix(bool on = true);
	//! Build each row's `_mssql_lob` map (LastRowLobMap): every value of the row stored off row,
	//! projected or not. Off: no map is built.
	void MapOffRow(bool on);
	//! Spec 097 task 10 (1): a value stored off row of `ahead.min_bytes` or more has its leaves read ahead of its
	//! assembling walk (LeavesReadAhead), a window at a time; none by default.
	void ReadLeavesAhead(LobLeavesAhead ahead) {
		leaves_ahead_ = std::move(ahead);
	}
	//! Spec 097 task 10 (1, step 2): a page's values off row read ahead before its rows are staged. First the pointers
	//! of `row`'s projected values stored off row, copied (`row` need not outlive them).
	void CollectOffRow(const RowRecord &row, std::vector<std::string> &pointers) const;
	//! Whether a row's projected values may lie off row (variable-length columns): else CollectOffRow finds none.
	bool HasVarColumns() const {
		return !var_columns_.empty();
	}
	//! Then the values `pointers` name, mapped side by side (RunSideBySide, each map through `fetch`, which may run on
	//! several threads at once), and the leaves of those of ReadLeavesAhead's min_bytes or more read ahead together,
	//! one window in the rows' order: the walks that stage the rows find them in DuckDB's cache, a later value past the
	//! window read ahead as its own walk reads it. Nothing without ReadLeavesAhead or with fewer than two values; a
	//! value whose map fails, or behind a 16-byte root pointer (ReadValuesLeavesAhead), is left to its walk.
	void ReadValuesAhead(const std::vector<std::string> &pointers, const LobPageFetch &fetch) const;
	//! A value stored off row on a page that became live while the backup ran (PendingPageError: its
	//! content in the log tail only) is read as NULL when on, counted in PendingValues, the row read; off,
	//! a PendingValueError is the caller's (fuzzy := 'error'). Review of #591: it failed the scan whatever the
	//! policy. The row's `_mssql_lob` still maps the value's tree as stored (MapRow reads no leaf), so a
	//! value whose leaf alone is on a Pending page is NULL beside a map that names its pages.
	void PendingValuesAsNull(bool on) {
		pending_as_null_ = on;
	}
	//! PendingValuesAsNull for FILESTREAM values and those in a data file the backup leaves out alone
	//! (UnreadableFileError, LeftOutPageError): a change listing's, which a page not read still refuses.
	void UnreadFilesAsNull(bool on) {
		files_as_null_ = on;
	}
	//! Values read as NULL so since the stager was made, and the first one's error.
	idx_t PendingValues() const {
		return pending_values_;
	}
	const std::string &FirstPending() const {
		return first_pending_;
	}
	//! Of them apart: values on a TDE page that did not verify (UnreadablePageError, review of #670) -- no
	//! fuzziness, so said whatever the policy, in their own words.
	idx_t UnreadableValues() const {
		return unreadable_values_;
	}
	const std::string &FirstUnreadable() const {
		return first_unreadable_;
	}
	//! The map of the row Append staged last (backup_lob_map's bytes); empty when the row has no value
	//! stored off row (the column is NULL) or MapOffRow is off.
	const std::string &LastRowLobMap() const {
		return row_lob_map_;
	}
	//! The longest value stored off row the stager assembles: a LOB's 2^31 - 1 bytes.
	static constexpr uint64_t MAX_OFF_ROW_BYTES = 2147483647ull;
	//! A value stored off row at least this long, of a column the binary kernel publishes (a BLOB, a
	//! UTF-8 text), is written straight into its output vector, not staged: it is in memory once.
	static constexpr uint64_t DIRECT_VALUE_BYTES = 1ull << 20;
	//! A streamed value's block (above).
	static constexpr size_t STREAM_BLOCK_BYTES = 64 * 1024;
	// A block holds more than what is carried into the next one (a surrogate unit and an odd byte, a lead
	// byte), so every flush makes room.
	static_assert(STREAM_BLOCK_BYTES > 8, "a stream block must outgrow its carry");
	//! A column's staging buffer kept past a chunk at most this large (else released: D17's "about one
	//! reservation" between calls).
	static constexpr uint64_t RETAINED_STAGING_BYTES = 16ull << 20;
	//! What `record`'s values stored off row need (reading a root record for a root pointer's length,
	//! and building the row's map when MapOffRow is on), kept for the Append of that record, which
	//! must come next. Append prepares a record itself when it was not.
	OffRowNeed PrepareRow(const RowRecord &row);
	//! A FixedVar record of the layout (its variable columns RowVarCount's).
	OffRowNeed PrepareRow(const RecordView &record);
	//! The prepared row's values stored off row, for a refusal: `table.column (size)`, comma separated.
	std::string DescribePrepared() const;
	//! Start a chunk that FinalizeChunk will publish into `targets` (one flat, empty vector of Types()
	//! per column, in order), or into `out`'s first Types().size() vectors.
	void BeginChunk(const std::vector<Vector *> &targets);
	void BeginChunk(DataChunk &out);
	//! Stage one record of the layout's rowset (a primary or a forwarded record). A value stored off
	//! row (row-overflow, a LOB tree, a text pointer) is assembled into its column's staging through
	//! UseOffRow's pages (a NULL root is NULL); a malformed one is WalkLob's FormatError naming the
	//! column. A record the layout does not fit is LocateValue's FormatError. After a throw the chunk holds part of a
	//! row: the next Append or FinalizeChunk without a BeginChunk first is an InternalException, never a row shifted.
	void Append(const RowRecord &row);
	//! The layout's columns whose values the stager reads (its columns'), set in `needed` (by layout
	//! index, sized to the layout); for CdRow::Read.
	void MarkNeeded(std::vector<bool> &needed) const;
	void Append(const RecordView &record);
	idx_t Count() const {
		return count_;
	}
	//! Spec 088 (columnstore), the columnar input: `count` values of column `column` (Types() order) at once -- a
	//! segment's, each in its record form at `values + k * StageWidth(column)`, NULL where `nulls[k]` -- staged
	//! through the column's arm as Append stages a row's, so the same kernels convert them. Every column is given
	//! `count` values, then CommitColumns(count) makes them the chunk's next rows; until then the chunk holds part of
	//! its rows (FinalizeChunk refuses it), and a chunk an Append left part of a row in is refused (InternalException).
	//! A bit is a byte, 0 or 1. A variable-width column (strings, binaries:
	//! tasks 4-5) is not staged this way yet: an InternalException.
	//! Not on a stager of a graph table's $ columns (the caller computes them: GraphIdText).
	void StageColumn(size_t column, const uint8_t *values, const bool *nulls, idx_t count);
	//! StageColumn for values of their own lengths (task 4: strings, binaries, a dictionary's entries): value k is
	//! the `sizes[k]` bytes at `data[k]` in its record form. A value read from the file that is no value of the
	//! column -- a fixed-width column's not StageWidth(column) bytes, a UTF-16 one's of an odd count, one past what a
	//! staging holds (codec::staging::MAX_STAGING_PAYLOAD_BYTES) -- is a FormatError naming the column, thrown before
	//! any value is staged (the column stays as it was: the caller may stage it again, as NULLs). The caller
	//! keeps a round under the codec's per-chunk payload budget (DictionaryColumn cuts its pieces by bytes).
	void StageColumnBytes(size_t column, const uint8_t *const *data, const uint32_t *sizes, const bool *nulls,
						  idx_t count);
	//! The bytes of a value of `column` StageColumn reads (a fixed-width column's record form); 0 for a variable one.
	uint32_t StageWidth(size_t column) const;
	//! The `count` values StageColumn gave every column become the chunk's next rows.
	void CommitColumns(idx_t count);
	//! No row may be appended to the chunk: STANDARD_VECTOR_SIZE rows, or the staged payload of its
	//! MAX columns past the codec's per-chunk budget (STAGING_CHUNK_PAYLOAD_BUDGET_BYTES), weighed as
	//! RowStager weighs it (a code-page column twice: its output heap is accounted at 3 bytes a
	//! character, #536). A bounded column's chunk is bounded by its declaration.
	//! Under LimitBytes, also when one more of the widest rows could pass the chunk's allowance.
	//! Also after a value stored off row of DIRECT_VALUE_BYTES or more was staged: its buffer was grown
	//! to exactly what it holds, and one more value would double it, unreserved (PR 3 S4).
	bool Full() const {
		return count_ == STANDARD_VECTOR_SIZE || payload_bytes_ >= codec::staging::STAGING_CHUNK_PAYLOAD_BUDGET_BYTES ||
			   large_staged_ ||
			   (allowance_ != 0 && 2 * staged_bytes_ + count_ * extra_row_ + 2 * var_row_ + extra_row_ > allowance_);
	}
	//! The rows StageColumnBytes may add before Full is asked again: under LimitBytes as many of the widest as fit, one
	//! at least.
	idx_t Room() const {
		if (Full()) {
			return 0;
		}
		const idx_t rows = STANDARD_VECTOR_SIZE - count_;
		const uint64_t widest = 2 * var_row_ + extra_row_;
		if (allowance_ == 0 || widest == 0) {
			return rows;
		}
		const uint64_t left = allowance_ - 2 * staged_bytes_ - count_ * extra_row_;	 // not Full: a widest row at least
		return std::max<idx_t>(1, std::min<idx_t>(rows, left / widest));
	}
	//! The most the staging holds, for a reservation (D17): FixedStagingBytes() for any chunk (the
	//! fixed columns' strides for a vector, the variable ones' offsets and first buffers), plus twice
	//! (buffers grow by doubling) the variable values staged -- at most VarRowBytes() a row: the
	//! declared widths, a record's in-row 8,060 bytes at most, and a UTF-16 value's delimiter.
	uint64_t FixedStagingBytes() const {
		return fixed_staging_;
	}
	uint64_t VarRowBytes() const {
		return var_row_;
	}
	//! A chunk closes before its staging -- twice its variable values, plus `extra_row` a row for the
	//! caller's own (the virtual columns) -- could pass `allowance` with one more row. 0: no limit.
	void LimitBytes(uint64_t allowance, uint64_t extra_row) {
		allowance_ = allowance;
		extra_row_ = extra_row;
	}
	//! Publish the staged rows into the vectors BeginChunk was given; the caller sets its chunk's
	//! cardinality (Count()). The DataChunk form sets it.
	void FinalizeChunk();
	void FinalizeChunk(DataChunk &out);
	//! A geometry / geography / hierarchyid / sql_variant column's decode notes since the stager was made
	//! (spec 093 T8: values read as NULL -- a curve under GEOMETRY, bytes that are not MS-SSCLRT, not a
	//! hierarchyid's or not a sql_variant's -- and a sql_variant string read as its bytes, T8b), with its
	//! `table.column` name; the caller words the WARNING (TypeWarnings, backup_scan_internal) once a column a
	//! statement.
	struct TypeNote {
		std::string name;
		std::string type;  // geometry / geography / hierarchyid / sql_variant / datetime2(7) / vector
		codec::spatial::SpatialColumnNotes spatial;
		codec::hierarchyid::HierarchyIdColumnNotes hierarchyid;
		codec::variant::VariantColumnNotes variant;
		codec::sql_vector::VectorColumnNotes vector;
		//! Spec 093 T8c: datetime2(7) values read as NULL for not fitting TIMESTAMP_NS (1677-2262), as TYPE
		//! mssql's D8 counts them; their rows read. Not Unreadable(): the value is sound, its type is the
		//! choice (datetime2_7_as 'timestamp' reads it).
		idx_t out_of_range = 0;
		//! Spec 086 PR 6: json values whose stored bytes are no json document, read as NULL.
		codec::json::JsonColumnNotes json;
		//! Spec 086 PR 4: xml values whose stored bytes are no MS-BINXML the reader takes, read as NULL.
		codec::xml::XmlColumnNotes xml;
		//! Values the column's kernel read as NULL, its rows read.
		idx_t Unreadable() const {
			return spatial.malformed + hierarchyid.malformed + variant.malformed + vector.malformed + json.malformed +
				   xml.malformed;
		}
	};
	std::vector<TypeNote> TypeNotes() const;

private:
	struct Column {
		int32_t column_id = 0;
		std::string name;  // table.column, for errors
		tds::ColumnMetadata meta;
		codec::staging::ColumnOps ops;
		StageArm arm = StageArm::Bytes;
		size_t layout_index = 0;  // in the current layout
		uint8_t bit_position = 0;
		uint8_t budget_weight = 0;		// how many times its staged bytes count toward Full(): 0, 1, 2
		uint32_t declared_bytes = 0;	// its max_length (a MAX one: a row's in-row part)
		bool binary_kernel = false;		// published as its bytes (a BLOB, a UTF-8 text): written direct when long
		bool utf16_kernel = false;		// decoded from UTF-16 (nvarchar, ntext): streamed when long
		bool code_page_kernel = false;	// decoded from its code page (varchar, text): streamed when long
		codec::spatial::SpatialColumnNotes spatial_notes;			   // the Spatial kernel's, across chunks
		codec::hierarchyid::HierarchyIdColumnNotes hierarchyid_notes;  // the HierarchyId kernel's, across chunks
		codec::variant::VariantColumnNotes variant_notes;			   // the Variant kernel's, across chunks
		codec::sql_vector::VectorColumnNotes vector_notes;			   // the Vector kernel's, across chunks
		//! A datetime2 read as TIMESTAMP_NS (spec 093 T8c): its values that did not fit, across chunks.
		bool counts_out_of_range = false;
		idx_t out_of_range = 0;
		//! Spec 086 PR 6: a json column (its stored binary form, decoded by the codec's Json kernel), and the
		//! kernel's notes across chunks.
		bool json = false;
		codec::json::JsonColumnNotes json_notes;
		//! Spec 086 PR 4: an xml column (its stored MS-BINXML form, decoded by the codec's Xml kernel), and the
		//! kernel's notes across chunks.
		bool xml = false;
		codec::xml::XmlColumnNotes xml_notes;
		//! A (max) / json column whose values carry a prefix byte (UseValuePrefix).
		bool max_column = false;
		bool value_prefix = false;
	};

	//! The constructor's steps: a projected column resolved to its staging (its arm chosen by ArmOf and
	//! checked by CheckArm), the arena configured, the staging's bound measured.
	static Column ResolveColumn(const std::string &table, const CatalogColumn &c, const TypeForms &forms,
								LogicalType &type);
	static StageArm ArmOf(const CatalogColumn &c, const codec::staging::ColumnOps &ops);
	static void CheckArm(const Column &col, const CatalogColumn &c);
	void ConfigureArena();
	void MeasureStaging();

	void AppendValue(Column &c, codec::staging::ColumnStaging &st, const ValueRef &v);
	//! What a staged value weighs toward Full(): its bytes, or the size a compressed xml value unwraps to, which can be
	//! many times them (XML_COMPRESSION).
	static uint64_t Rendered(const Column &c, const uint8_t *data, uint64_t size);
	struct PreparedValue {
		bool off_row = false;
		OffRowPointer pointer;
		uint64_t length = 0;
		bool is_null = false;
		bool direct = false;		// written straight into the vector as its bytes (a BLOB, a UTF-8 text)
		bool stream = false;		// decoded block by block straight into the vector (UTF-16, a code page)
		uint64_t output = 0;		// what a direct or streamed value allocates in the vector's heap
		bool oversized = false;		// a sql_variant longer than any, a vector not its shape's length: NULL and
									// counted, its tree not read
		bool prefixed = false;		// its tree's first byte is UseValuePrefix's, not the value's (`length` without it)
		bool entry = false;			// a value in the columnstore's LOB unit (UseValuePrefix's 0x11), `length` bytes
		std::string entry_pointer;	// its blob container's root pointer
	};
	void AppendEntry(Column &c, codec::staging::ColumnStaging &st, const PreparedValue &p);
	void AppendOffRow(Column &c, codec::staging::ColumnStaging &st, const PreparedValue &p);
	void AppendDirect(size_t column, Column &c, codec::staging::ColumnStaging &st, const PreparedValue &p);
	void AppendStream(size_t column, Column &c, codec::staging::ColumnStaging &st, const PreparedValue &p);
	void MapRow(const RowRecord &row);
	//! `walk` run; a PendingPageError from it, when PendingValuesAsNull is on, counted and answered false.
	template <class WALK>
	bool UnlessPending(WALK &&walk);
	const LobPageFetch &Fetch(const std::string &what) const;
	//! The pages an assembling walk of `p` reads: Fetch's itself (no copy), or with its leaves read ahead where
	//! ReadLeavesAhead says (kept until the next value's).
	const LobPageFetch &AssembleFetch(const std::string &what, const PreparedValue &p);

	//! A graph table's $ column (backup_graph): stored nowhere, written into its vector row by row from the record's
	//! internal columns, so every reader of records -- the scan, a delta store, the changes, a log's row image -- gives
	//! it alike.
	struct GraphColumn {
		size_t output = 0;	// in Types()
		int32_t id_column = 0;
		int32_t object_column = 0;				// 0: this table's own id
		const std::string *own = nullptr;		// this table's prefix, for its own id
		size_t id_index = 0, object_index = 0;	// in the current layout
		std::string name;						// table.column, for errors
	};
	void AppendGraph(const GraphColumn &g, const RowRecord &row);

	std::string table_;
	std::vector<GraphColumn> graph_;
	std::shared_ptr<const GraphNames> graph_names_;
	std::vector<Vector *> graph_targets_;
	std::vector<size_t> outputs_;  // columns_' places in Types()
	std::vector<Column> columns_;
	vector<LogicalType> types_;
	codec::staging::StagingArena arena_;
	std::vector<Vector *> targets_;
	const RowsetLayout *layout_ = nullptr;
	const LobPageFetch *fetch_ = nullptr;
	LobUnits units_;
	LobLeavesAhead leaves_ahead_;
	LobPageFetch ahead_fetch_;	// AssembleFetch's, for one value's walk
	bool map_off_row_ = false;
	//! The layout's variable columns, for the map, ascending catalog column id.
	struct MapColumn {
		size_t layout_index;
		int32_t column_id;
		std::string name;  // table.column, for errors
	};
	std::vector<MapColumn> map_columns_;
	std::string row_lob_map_;
	//! PrepareRow's answer for the record Append takes next (columns_ order); valid until that Append.
	std::vector<PreparedValue> prepared_;  // sized once; only var_columns_' entries are ever set
	bool prepared_valid_ = false;
	const uint8_t *prepared_record_ = nullptr;	// the record PrepareRow was given
	std::vector<size_t> var_columns_;			// the columns a value stored off row can be in
	//! The chunk's values written straight into their output vectors, set over their staged
	//! placeholders (empty values) once the kernels have run.
	struct DirectValue {
		size_t column;
		idx_t row;
		string_t value;
	};
	std::vector<DirectValue> direct_values_;
	//! The block a streamed value is decoded through: its fragments gathered to STREAM_BLOCK_BYTES, then
	//! decoded into the vector, a cut character carried into the next block.
	std::vector<uint8_t> stream_block_;
	bool large_staged_ = false;	 // a value of DIRECT_VALUE_BYTES or more staged in this chunk
	idx_t count_ = 0;
	idx_t payload_bytes_ = 0;
	//! The variable values staged in this chunk, as staged (a UTF-16 one with its delimiter).
	uint64_t staged_bytes_ = 0;
	uint64_t fixed_staging_ = 0;
	uint64_t var_row_ = 0;
	uint64_t allowance_ = 0;
	uint64_t extra_row_ = 0;
	//! An Append threw after staging part of a row; cleared by BeginChunk.
	bool spoiled_ = false;
	bool pending_as_null_ = false;
	bool files_as_null_ = false;
	idx_t pending_values_ = 0;
	std::string first_pending_;
	idx_t unreadable_values_ = 0;
	std::string first_unreadable_;
	//! BeginChunk ran and FinalizeChunk has not: Append and FinalizeChunk need it.
	bool begun_ = false;
	//! StageColumn's values per column since the last CommitColumns.
	std::vector<idx_t> column_staged_;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
