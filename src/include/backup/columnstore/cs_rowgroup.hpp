//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/columnstore/cs_rowgroup.hpp
//
// Spec 088 tasks 6-7 [DuckDB]: a clustered columnstore's COMPRESSED rowgroup read a chunk at a time (E5§3.7): tuple t
// is position t of every segment, less the (rowgroup, t) its partition's delete bitmap holds. Its columns are read as
// tasks 2-5 do -- encodings 1 / 4 staged through RecordStager's columnar input, 2 and 3 as dictionary vectors
// (DictionaryColumn), 5 by value (VldReader, a (max) value resolved) -- only those asked for (D4: projection). The
// delete bitmap (ownertype 2, PAGE compressed) holds CD records of two int columns, (rowgroup, tuple).
//
// The other states are the scan's (D4): an OPEN / CLOSED rowgroup's delta store is a rowstore unit, read by 085's
// scan on the layout the catalog model checked (CatalogRowgroup::layout); TOMBSTONE and INVISIBLE are skipped.
//
// What the decoder cannot read is NULL, never the table refused (D5): a column with no segment in a rowgroup, a
// segment of another encoding or one that fails its checks (invariants 1-3) is NULL in that rowgroup from the chunk
// where it failed, said in Notes() for the scan's WARNING (one per column per scan). A page that fails its checks --
// a delete bitmap's -- is the backup's error, as a rowstore page's is (FormatError).
// A chunk is a vector's rows, fewer where its encoding-5 values would pass half the codec's payload budget (one row
// at least). A rowgroup's blobs are read whole when it opens (HeldBytes); task 7b reads them a window at a time.
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_page.hpp"
#include "backup/backup_record_stager.hpp"
#include "backup/backup_system_tables.hpp"
#include "backup/backup_type_forms.hpp"
#include "backup/columnstore/cs_catalog.hpp"
#include "backup/columnstore/cs_container.hpp"
#include "backup/columnstore/cs_dictionary.hpp"
#include "backup/columnstore/cs_values.hpp"
#include "backup/columnstore/cs_vectors.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

//! A partition's delete bitmap: its deleted tuples, by rowgroup.
class DeleteBitmap {
public:
	//! How a page of the bitmap's unit is read into `out`: false passes it over (a page that is not live, or one the
	//! scan's fuzzy policy passes over). Empty: ReadUnitDataPage.
	typedef std::function<bool(const SysAllocUnit &unit, const PagePointer &at, Page &out)> PageReader;
	//! Rowset `rowset_id` of object `object_id` (ownertype 2), read whole, each page's rows as a system table's are
	//! (ForEachPageRow); 0 an empty bitmap. A FormatError naming `what` for a record not of two int columns or of a
	//! tuple below 0.
	static DeleteBitmap Read(const PageStore &store, const BootstrapTables &tables, int32_t object_id,
							 uint64_t rowset_id, const std::string &what, const PageReader &read_page = nullptr);
	//! Its records one by one, none held: (rowgroup, tuple), in its pages' order, one twice where
	//! a page split while the backup copied it (Read keeps it once). As Read otherwise.
	static void ForEach(const PageStore &store, const BootstrapTables &tables, int32_t object_id, uint64_t rowset_id,
						const std::string &what, const PageReader &read_page,
						const std::function<void(int32_t rowgroup, uint32_t tuple)> &tuple_of);
	//! The deleted tuples of rowgroup `rowgroup`, ascending, each once.
	const std::vector<uint32_t> &Of(int32_t rowgroup) const;
	size_t Count() const {
		return count_;
	}

private:
	std::map<int32_t, std::vector<uint32_t>> deleted_;
	size_t count_ = 0;
};

//! What a rowgroup's reader could not read (D5): `column` the column's name, empty for the rowgroup's own (a bitmap
//! tuple past its rows); `text` the case, naming the rowgroup.
struct RowgroupNote {
	std::string column;
	std::string text;
};

//! Runs every job, side by side, each with a page source of its own, and returns when all are done (the scan's:
//! DuckDB's ASYNC pool, each job's thread bound to the statement's files). A job keeps its own errors.
typedef std::function<void(std::vector<std::function<void(const BlobPageFetch &)>> &jobs)> BlobReadRunner;

//! Spec 088 task 7 (D4): a partition's column's primary dictionary -- the one its rowgroups share -- read and decoded
//! once, held by the readers that use it.
struct SharedPrimary {
	std::unique_ptr<StringDictionary> strings;	// encoding 3's
	std::unique_ptr<ValueDictionary> values;	// encoding 2's
	int64_t last_id = 0;
	std::unique_ptr<DictionaryColumn> column;  // decoded alone: a segment with no secondary slices it as it is
	//! Its stored bytes and its decoded ones: each reader holding it counts them (D17: reserved by each, so the scan
	//! never holds more than it reserved, though it reserves more than it holds).
	uint64_t bytes = 0;
};

//! The primaries a statement's readers share (the scan's, one a scan; the change listing's, one a state): built by the
//! first reader that needs one, kept while some reader holds it -- the rowgroups are claimed in partition order, so a
//! partition's readers hold it while they run -- and built again only after none did. A primary is known by its blob
//! (`data_ptr`, the dictionary row's) beside its rowset, column and id (review of spec 089 PR 1d: an id alone assumed
//! one content).
class PrimaryDictionaries {
public:
	//! The primary `id` of column `hbcolid` of columnstore rowset `rowset`, stored in blob `data_ptr`, read as a string
	//! dictionary (`strings`, an encoding 3 segment's) or a value one: held, or `build`'s (one builder at a time a
	//! primary). One whose build met a FormatError is refused with it from then on, not read again; any other error
	//! (an I/O error, an interrupt, and the FormatErrors a later read may not meet: a pending page, a zero copy, a
	//! changed file) builds nothing and the next caller tries again.
	std::shared_ptr<const SharedPrimary> Get(uint64_t rowset, int32_t hbcolid, int32_t id, const std::string &data_ptr,
											 bool strings,
											 const std::function<std::shared_ptr<SharedPrimary>()> &build);
	//! Whether some reader holds it now.
	bool Holds(uint64_t rowset, int32_t hbcolid, int32_t id, const std::string &data_ptr, bool strings);
	//! Primaries built (decoded), for the tests.
	std::atomic<uint64_t> builds{0};

private:
	struct Slot {
		std::mutex lock;
		std::weak_ptr<const SharedPrimary> value;
		std::string failed;	 // a FormatError a build met
	};
	std::shared_ptr<Slot> SlotOf(uint64_t rowset, int32_t hbcolid, int32_t id, const std::string &data_ptr,
								 bool strings);
	std::mutex lock_;
	std::map<std::tuple<uint64_t, int32_t, int32_t, std::string, bool>, std::shared_ptr<Slot>> slots_;
};

//! The stored columns `requested` of `table` are read from: themselves, and the internal columns a graph table's $ ones
//! are computed from (backup_graph), each once -- what a rowgroup reader opens, so what its open is reserved for.
std::vector<int32_t> StoredColumnsOf(const CatalogTable &table, const std::vector<int32_t> &requested);

class RowgroupReader {
public:
	//! COMPRESSED rowgroup `rowgroup` of `partition` (a partition of `table`'s columnstore, its segments and
	//! dictionaries read: ColumnstoreMetadata::Read's `segments`), its columns `column_ids` in that order read as
	//! `forms` reads them (the rowstore's types: ReadingOf); `bitmap` its partition's (null: none). Its projected
	//! columns' blobs are read here.
	//! `fetch` (spec 088 task 7b) its blobs' pages: the scan's, each extent read once a chunk; null: the store's.
	//! `run` (7b) its projected columns' blobs read side by side before they are decoded; null: one after another.
	//! `ahead` (spec 097 task 10, 1) a blob's leaves read ahead of its walk -- its segments, its dictionaries, its
	//! values off row (ReadBlob, ReadOffRowEntry); none by default.
	//! `primaries` (spec 088 task 7) the statement's shared primary dictionaries; null: each read and decoded here.
	RowgroupReader(const PageStore &store, const BootstrapTables &tables, const CatalogTable &table,
				   const ColumnstorePartition &partition, const Rowgroup &rowgroup, std::vector<int32_t> column_ids,
				   const TypeForms &forms, std::shared_ptr<const DeleteBitmap> bitmap,
				   BlobPageFetch fetch = BlobPageFetch(), BlobReadRunner run = BlobReadRunner(),
				   LobLeavesAhead ahead = LobLeavesAhead(), PrimaryDictionaries *primaries = nullptr);
	~RowgroupReader();

	const vector<LogicalType> &Types() const {
		return types_;
	}
	//! The next chunk of rows into `out` (initialized with Types()); false, `out` empty, when the rowgroup is read. A
	//! chunk whose every row was deleted is empty (true, no rows). A page the backup took into use while it ran, a
	//! zero copy, a changed file (PendingPageError, ZeroCopyError, FileChangedError) are thrown on: the scan's policy.
	bool Next(DataChunk &out);
	//! The bytes of the encoding-5 values the next chunk stages (their stored lengths, a (max) value's off row
	//! included): what the scan reserves before Next (D17); 0 when none is left. Reads the next window of values when
	//! the last is used up -- pointers into the segments held, no copy.
	uint64_t PeekChunkBytes();
	//! Where a chunk is cut by its encoding-5 values' bytes (one row at least); by default half the codec's per-chunk
	//! payload budget, the scan's chunk allowance where a vector of the table's widest rows passes it.
	void LimitBytes(uint64_t bytes) {
		limit_ = bytes;
	}
	//! The tuple of each row of the last chunk (for _mssql_rid, D3).
	const std::vector<uint32_t> &Tuples() const {
		return tuples_;
	}
	//! What the reader holds (D17: reserved by the scan with each chunk): its segments' heads, maps, windows and
	//! frames (spec 088 task 7: a segment past SmallSegmentBytes is read a window at a time, a smaller one held whole),
	//! its readers' runs and a VLD reader's pages, and its dictionaries decoded.
	uint64_t HeldBytes() const;
	//! What opening the rowgroup holds, columns `hbcolids` (D17: reserved before it): each dictionary read whole and
	//! decoded (a slot an entry and its stored bytes, a string one's three times; a Huffman or wrapped one's past that
	//! counted from the next chunk, HeldBytes), each segment's head and first windows (its stored
	//! size, at most OPEN_SEGMENT_BYTES: a head past it -- an RLE array of more than 100,000 runs -- is held beyond the
	//! open's reservation until the next chunk's counts it). `blobs`, when given, their number; `dictionaries` their
	//! stored bytes (what reading them side by side holds twice).
	static uint64_t OpenBytes(const ColumnstorePartition &partition, const Rowgroup &rowgroup,
							  const std::vector<int32_t> &hbcolids, size_t *blobs = nullptr,
							  uint64_t *dictionaries = nullptr);
	static constexpr uint64_t OPEN_SEGMENT_BYTES = 1ull << 20;
	//! What it could not read (D5), each once.
	const std::vector<RowgroupNote> &Notes() const {
		return notes_;
	}
	//! The kernels' notes (the stager's and the dictionaries', DictionaryColumn::TypeNotes).
	std::vector<RecordStager::TypeNote> TypeNotes() const;
	//! Rows so far: returned, and dropped as deleted; blobs read (segments and dictionaries: D4's projection).
	uint64_t returned_rows = 0, deleted_rows = 0, blobs_read = 0;

private:
	struct Column;
	//! A graph table's $ column (backup_graph), computed from the stored columns `id_at` and `object_at` of stored_.
	struct GraphOutput {
		size_t output = 0;
		size_t id_at = 0;
		size_t object_at = DConstants::INVALID_INDEX;  // the table's own id: none
	};
	//! Next's rows of column_ids_.
	bool NextStored(DataChunk &out);
	void Note(const std::string &column, const std::string &text);
	//! The next chunk's rows and bytes decided (planned_), reading a window of encoding-5 values when needed.
	void Plan();
	void ReadWindow();
	void Fail(Column &k, const std::string &why);

	const PageStore &store_;
	BlobPageFetch fetch_;			  // its blobs' pages (the constructor's, else the store's)
	PrimaryDictionaries *primaries_;  // the statement's shared primaries (the constructor's), or none
	LobLeavesAhead ahead_;			  // its blobs' leaves read ahead (the constructor's)
	const CatalogTable &table_;
	std::vector<GraphOutput> graph_;	// none but for a graph table's $ columns
	std::vector<size_t> requested_at_;	// each requested column's place in column_ids_ (a $ one: none)
	std::vector<int32_t> column_ids_;	// the columns read
	vector<LogicalType> types_;			// the requested ones'
	DataChunk stored_;					// column_ids_' rows, when some are computed
	std::shared_ptr<const DeleteBitmap> bitmap_;
	const std::vector<uint32_t> *deleted_ = nullptr;
	size_t next_deleted_ = 0;
	int32_t rowgroup_ = 0;
	uint64_t lob_unit_ = 0;
	uint64_t rows_ = 0;
	uint64_t position_ = 0;
	//! Rows of the encoding-5 columns read ahead of the chunks: a chunk is cut by their bytes, and the next one begins
	//! with the rest of the window, read once.
	idx_t window_at_ = 0, window_end_ = 0;
	uint64_t limit_;
	bool planned_ = false;
	idx_t planned_rows_ = 0;
	uint64_t planned_bytes_ = 0;
	std::vector<std::unique_ptr<Column>> columns_;
	std::unique_ptr<RecordStager> stager_;
	std::vector<uint32_t> tuples_;
	std::vector<RowgroupNote> notes_;
	uint64_t held_bytes_ = 0;
};

//! Spec 088 task 7c: a column's segments' values as statistics of the column read as `forms` reads it (the scan's
//! type). Made once for a scan's filter on the column, asked for each rowgroup's segment: its stager and chunk built at
//! the first segment that has bounds, then reused (the review of #763: they were built for every rowgroup and filter).
class SegmentBounds {
public:
	SegmentBounds(const CatalogTable &table, int32_t column_id, const TypeForms &forms);

	//! Segment `s`'s: its min and max (`min_data_id` / `max_data_id`, in the values' domain under encodings 1, 2 and 4:
	//! E5's) put in the column's record form and staged through its kernel, as its values are; NULLs where it has
	//! them. None under encodings 3 and 5 (the ids; none), for a column of no canonical form or of a type whose
	//! statistics hold no min and max, or where a bound reads as NULL (outside the type's range: D8).
	unique_ptr<BaseStatistics> Statistics(const Segment &s);

private:
	const CatalogTable &table_;
	const int32_t column_id_;
	const TypeForms forms_;
	RecordForm form_;
	bool usable_ = false;  // a column of the table, of a canonical form; until the stager says its type
	unique_ptr<RecordStager> stager_;
	LogicalType type_;
	DataChunk bounds_;
	std::vector<uint8_t> records_;
};

//! The hbcolid each column id of `columnstore` (a partition's columnstore rowset) is stored under.
std::map<int32_t, int32_t> HbColIds(const BootstrapTables &tables, int32_t object_id, uint64_t columnstore);

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
