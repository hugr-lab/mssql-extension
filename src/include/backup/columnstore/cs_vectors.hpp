//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/columnstore/cs_vectors.hpp
//
// Spec 088 task 3 [DuckDB]: a segment's values as DuckDB vectors. Encoding 2's dictionary vector (D2): the segment's
// dictionaries decoded once -- each entry in its record form (SegmentValues::EntryRecords) through a RecordStager of
// its one column, so the codec's kernels convert it as they convert a rowstore value -- into one vector, the last
// slot NULL; a chunk's values are a dictionary vector over it (Slots). A dictionary of 50,000 entries under a
// rowgroup of a million rows is converted 50,000 times, and DuckDB's operators see the dictionary.
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_record_stager.hpp"
#include "backup/backup_type_forms.hpp"
#include "backup/columnstore/cs_values.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"

#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

class DictionaryColumn {
public:
	//! `values`' dictionaries (an encoding 2 segment of column `column_id` of `table`) decoded as `forms` reads the
	//! column. An InternalException when the column's staging is not `values`' record form.
	DictionaryColumn(const CatalogTable &table, int32_t column_id, const TypeForms &forms, const SegmentValues &values);

	//! `count` data ids of `values` (the segment the dictionary was decoded for) as a dictionary vector into `out`,
	//! of Type(). An id in no dictionary is a FormatError (invariant 3).
	void Slice(const SegmentValues &values, const int64_t *ids, idx_t count, Vector &out) const;

	const LogicalType &Type() const {
		return entry_->data.GetType();
	}
	//! Entries, the NULL slot aside.
	idx_t Size() const {
		return size_;
	}
	//! What the column's kernel noted decoding the entries (a datetime2(7) outside TIMESTAMP_NS's range read as
	//! NULL, D8), for the scan's WARNING as RecordStager's.
	const std::vector<RecordStager::TypeNote> &TypeNotes() const {
		return notes_;
	}

private:
	buffer_ptr<DictionaryEntry> entry_;
	idx_t size_ = 0;
	std::vector<RecordStager::TypeNote> notes_;
};

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
