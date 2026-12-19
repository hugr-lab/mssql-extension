//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/columnstore/cs_vectors.hpp
//
// Spec 088 tasks 3-4 [DuckDB]: a segment's values as DuckDB vectors. A dictionary vector (D2): a segment's
// dictionaries decoded once -- each entry in its record form through a RecordStager of its one column
// (StageColumnBytes), so the codec's kernels convert it as they convert a rowstore value -- into one vector; a chunk's
// values are a dictionary vector over it, by slot. Encoding 2's entries are SegmentValues' (ValueEntries), encoding
// 3's the string dictionaries' (StringEntries: a (max) / json entry resolved, inline or off row). A dictionary of
// 50,000 entries under a rowgroup of a million rows is converted 50,000 times, and DuckDB's operators see it.
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_page.hpp"
#include "backup/backup_record_stager.hpp"
#include "backup/backup_type_forms.hpp"
#include "backup/columnstore/cs_dictionary.hpp"
#include "backup/columnstore/cs_values.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"

#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

//! A dictionary's entries in their record form, in order.
class DictionaryEntries {
public:
	virtual ~DictionaryEntries() = default;
	virtual idx_t Size() const = 0;
	//! Entries from `first`, at most `count` and no more than `max_bytes` of them in all (one at least, whatever its
	//! length): `data[k]` / `sizes[k]`, valid until the next call. Returns how many. A value off row is read only
	//! when it is taken -- its length is its pointer's -- so a call holds at most `max_bytes` of them.
	virtual idx_t Entries(idx_t first, idx_t count, uint64_t max_bytes, const uint8_t **data, uint32_t *sizes) = 0;
};

//! Encoding 2's: an encoding 2 segment's dictionaries' entries (SegmentValues::EntryRecords).
class ValueEntries : public DictionaryEntries {
public:
	explicit ValueEntries(const SegmentValues &values) : values_(values) {}
	idx_t Size() const override {
		return values_.DictionarySize();
	}
	idx_t Entries(idx_t first, idx_t count, uint64_t max_bytes, const uint8_t **data, uint32_t *sizes) override;

private:
	const SegmentValues &values_;
	std::vector<uint8_t> buffer_;
};

//! Encoding 3's: the primary's entries then the secondary's (either null); a (max) / json column's (`max_column`)
//! entry as its value -- inline, or off row through `store`'s pages of `lob_unit` (ReadOffRowEntry).
class StringEntries : public DictionaryEntries {
public:
	StringEntries(const StringDictionary *primary, const StringDictionary *secondary, bool max_column,
				  const PageStore *store, uint64_t lob_unit, std::string what);
	idx_t Size() const override;
	idx_t Entries(idx_t first, idx_t count, uint64_t max_bytes, const uint8_t **data, uint32_t *sizes) override;

private:
	const StringDictionary *primary_;
	const StringDictionary *secondary_;
	bool max_column_;
	const PageStore *store_;
	uint64_t lob_unit_;
	std::string what_;
	std::vector<std::string> off_row_;	// this call's values read off row
};

class DictionaryColumn {
public:
	//! `entries` decoded as `forms` reads column `column_id` of `table`, into slots [0, Size()); with `empty_slot`, the
	//! empty value at Size() (encoding 3's id 3; NULL for a fixed-width column, which never has it); the NULL slot
	//! last. A chunk is decoded under the codec's payload budget whatever its entries' lengths.
	DictionaryColumn(const CatalogTable &table, int32_t column_id, const TypeForms &forms, DictionaryEntries &entries,
					 bool empty_slot);
	//! Encoding 2 (task 3): `values`' dictionaries, no empty slot.
	DictionaryColumn(const CatalogTable &table, int32_t column_id, const TypeForms &forms, const SegmentValues &values);
	//! Spec 088 task 7 (D4): `primary` -- the same column's primary dictionary decoded alone, shared by the rowgroups
	//! -- then `entries` from primary.Size() on (the segment's secondary): the primary's values not decoded again (a
	//! string's bytes stay in its vector's heap, referenced; a nested type's copied), the secondary's decoded. Its
	//! slots as the constructors above give them; DecodedBytes counts its slots and the secondary's bytes, not the
	//! primary's.
	DictionaryColumn(const DictionaryColumn &primary, const CatalogTable &table, int32_t column_id,
					 const TypeForms &forms, DictionaryEntries &entries, bool empty_slot);
	DictionaryColumn(const DictionaryColumn &primary, const CatalogTable &table, int32_t column_id,
					 const TypeForms &forms, const SegmentValues &values);

	//! `count` slots as a dictionary vector into `out`, of Type().
	void Slice(const uint32_t *slots, idx_t count, Vector &out) const;
	//! Encoding 2: `count` data ids of `values` (the segment the dictionary was decoded for); an id in no dictionary
	//! is a FormatError (invariant 3).
	void Slice(const SegmentValues &values, const int64_t *ids, idx_t count, Vector &out) const;

	const LogicalType &Type() const {
		return entry_->data.GetType();
	}
	//! Entries, the empty and NULL slots aside.
	idx_t Size() const {
		return size_;
	}
	idx_t NullSlot() const {
		return null_slot_;
	}
	//! The bytes its decoded entries take: a slot's width each, and a string's bytes past what a slot holds inline
	//! (D17: a rowgroup's reader holds it).
	uint64_t DecodedBytes() const {
		return bytes_;
	}
	//! What the column's kernel noted decoding the entries (a datetime2(7) outside TIMESTAMP_NS's range read as
	//! NULL, D8; a code page's ...), for the scan's WARNING as RecordStager's -- counted by entry, not by row.
	const std::vector<RecordStager::TypeNote> &TypeNotes() const {
		return notes_;
	}

private:
	void Decode(const CatalogTable &table, int32_t column_id, const TypeForms &forms, DictionaryEntries &entries,
				bool empty_slot, const DictionaryColumn *primary = nullptr);

	buffer_ptr<DictionaryEntry> entry_;
	idx_t size_ = 0;
	idx_t null_slot_ = 0;
	uint64_t bytes_ = 0;
	std::vector<RecordStager::TypeNote> notes_;
};

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
