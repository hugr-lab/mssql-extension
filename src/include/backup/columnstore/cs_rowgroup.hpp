//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/columnstore/cs_rowgroup.hpp
//
// Spec 088 task 6 [DuckDB]: a clustered columnstore's rows (E5§3.7), a chunk at a time. Each partition's rowgroups
// in id order:
//   COMPRESSED   tuple t is position t of every segment, less the (rowgroup, t) its partition's delete bitmap holds;
//                its columns read as tasks 2-5 do -- encodings 1 / 4 staged through RecordStager's columnar input,
//                2 and 3 as dictionary vectors (DictionaryColumn), 5 by value (VldReader, a (max) value resolved);
//   OPEN, CLOSED its delta store, a rowstore B-tree of the table's columns (rscolid k the column of colid k, rscolid 0
//                a hidden key), read as a rowstore table is (RecordStager::Append over the layout the catalog model
//                checked, CatalogRowgroup::layout; its slot array by CheckedSlotOffsets; its (max) / json values'
//                prefix byte dropped, UseValuePrefix); deletes there are physical;
//   TOMBSTONE    skipped: its rows are in the rowgroup that replaced it (E11: kept until a REORGANIZE's cleanup).
// The delete bitmap (ownertype 2, PAGE compressed) holds CD records of two int columns, (rowgroup, tuple).
//
// What the decoder cannot read is NULL, never the table refused (D5): a column with no segment in a rowgroup, a
// segment of another encoding or one that fails its checks (invariants 1-3) is NULL in that rowgroup from the chunk
// where it failed, said once in Notes() for the scan's WARNING. A page that fails its checks -- a delete bitmap's, a
// delta store's -- is the backup's error, as a rowstore page's is (FormatError); the reader is then done.
// A chunk of a compressed rowgroup is a vector's rows, fewer where its encoding-5 values would pass half the codec's
// payload budget (one row at least). Memory and DuckDB's tasks are task 7's (units, reservations, a segment read a
// chunk at a time from its pages); here a rowgroup's blobs are read whole.
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_lob.hpp"
#include "backup/backup_page.hpp"
#include "backup/backup_record_stager.hpp"
#include "backup/backup_system_tables.hpp"
#include "backup/backup_type_forms.hpp"
#include "backup/columnstore/cs_catalog.hpp"
#include "duckdb/common/types/data_chunk.hpp"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

//! A partition's delete bitmap: its deleted tuples, by rowgroup.
class DeleteBitmap {
public:
	//! Rowset `rowset_id` of object `object_id` (ownertype 2), read whole; 0 an empty bitmap. A FormatError naming
	//! `what` for a record not of two int columns or of a tuple below 0.
	static DeleteBitmap Read(const PageStore &store, const BootstrapTables &tables, int32_t object_id,
							 uint64_t rowset_id, const std::string &what);
	//! The deleted tuples of rowgroup `rowgroup`, ascending, each once.
	const std::vector<uint32_t> &Of(int32_t rowgroup) const;
	size_t Count() const {
		return count_;
	}

private:
	std::map<int32_t, std::vector<uint32_t>> deleted_;
	size_t count_ = 0;
};

class ColumnstoreRows {
public:
	//! The rows of columnstore `index` of `table`, its columns `column_ids` in that order, read as `forms` reads
	//! them (the rowstore's types: ReadingOf).
	ColumnstoreRows(const PageStore &store, const BootstrapTables &tables, const CatalogTable &table,
					const ColumnstoreIndex &index, std::vector<int32_t> column_ids, const TypeForms &forms);
	~ColumnstoreRows();

	const vector<LogicalType> &Types() const {
		return types_;
	}
	//! The next chunk of rows into `out` (initialized with Types()); false, `out` empty, when none is left. After it
	//! has thrown, a call is a FormatError: a unit read part-way is not resumed (its rest would be lost, silently).
	bool Next(DataChunk &out);
	//! What was read as NULL for what the decoder could not read (D5), once per column and rowgroup.
	const std::vector<std::string> &Notes() const {
		return notes_;
	}
	//! The kernels' notes (RecordStager::TypeNotes, DictionaryColumn::TypeNotes) of every rowgroup read so far, one
	//! entry per rowgroup and column that noted something; the scan's TypeWarnings says each once.
	const std::vector<RecordStager::TypeNote> &TypeNotes() const {
		return type_notes_;
	}
	//! Rows so far: compressed ones returned, compressed ones dropped as deleted, delta store ones returned.
	uint64_t compressed_rows = 0, deleted_rows = 0, delta_rows = 0;

private:
	struct Unit {
		size_t partition;
		size_t rowgroup;
	};
	struct Compressed;
	struct Delta;
	bool Open();
	void Close();
	bool NextCompressed(DataChunk &out);
	bool NextDelta(DataChunk &out);
	void Note(const std::string &what);

	const PageStore &store_;
	const BootstrapTables &tables_;
	const CatalogTable &table_;
	const ColumnstoreIndex &index_;
	std::vector<int32_t> column_ids_;
	TypeForms forms_;
	vector<LogicalType> types_;
	std::vector<Unit> units_;
	size_t next_unit_ = 0;
	std::map<size_t, DeleteBitmap> bitmaps_;  // by partition, read at its first compressed rowgroup
	std::unique_ptr<Compressed> compressed_;
	std::unique_ptr<Delta> delta_;
	std::vector<std::string> notes_;
	std::vector<RecordStager::TypeNote> type_notes_;
	bool failed_ = false;
	std::string failed_why_;
	LobPageFetch fetch_;
};

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
