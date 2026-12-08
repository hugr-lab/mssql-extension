#include "backup/columnstore/cs_vectors.hpp"

#include <cstring>

#include "backup/columnstore/cs_container.hpp"
#include "codec/staging/column_staging.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/selection_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

idx_t ValueEntries::Entries(idx_t first, idx_t count, uint64_t max_bytes, const uint8_t **data, uint32_t *sizes) {
	const uint32_t width = values_.Form().width;
	count = MaxValue<idx_t>(1, MinValue<idx_t>(count, max_bytes / width));
	buffer_.resize(static_cast<size_t>(count) * width);
	values_.EntryRecords(first, count, buffer_.data());
	for (idx_t k = 0; k < count; k++) {
		data[k] = buffer_.data() + k * width;
		sizes[k] = width;
	}
	return count;
}

StringEntries::StringEntries(const StringDictionary *primary, const StringDictionary *secondary, bool max_column,
							 const PageStore *store, uint64_t lob_unit, std::string what)
	: primary_(primary),
	  secondary_(secondary),
	  max_column_(max_column),
	  store_(store),
	  lob_unit_(lob_unit),
	  what_(std::move(what)) {}

idx_t StringEntries::Size() const {
	return (primary_ ? primary_->Size() : 0) + (secondary_ ? secondary_->Size() : 0);
}

idx_t StringEntries::Entries(idx_t first, idx_t count, uint64_t max_bytes, const uint8_t **data, uint32_t *sizes) {
	const idx_t primary = primary_ ? primary_->Size() : 0;
	off_row_.clear();
	off_row_.reserve(static_cast<size_t>(count));  // no reallocation: the pointers handed out stay valid
	uint64_t bytes = 0;
	idx_t k = 0;
	for (; k < count; k++) {
		const idx_t e = first + k;
		const StringDictionary &d = e < primary ? *primary_ : *secondary_;
		const size_t at = static_cast<size_t>(e < primary ? e : e - primary);
		const uint8_t *entry = d.Data(at);
		uint32_t size = d.Length(at);
		MaxEntry value;
		if (max_column_) {
			value = ParseMaxEntry(entry, size, what_);
			entry = value.data;
			size = value.off_row ? value.length : value.size;
		}
		if (k > 0 && bytes + size > max_bytes) {
			break;	// not taken: an off-row value is not read
		}
		bytes += size;
		if (max_column_ && value.off_row) {
			if (!store_) {
				throw InternalException("backup: %s holds a value off row and no page store was given", what_);
			}
			off_row_.push_back(ReadOffRowEntry(*store_, lob_unit_, value.pointer, value.length,
											   what_ + " entry " + std::to_string(e)));
			entry = reinterpret_cast<const uint8_t *>(off_row_.back().data());
		}
		data[k] = entry;
		sizes[k] = size;
	}
	return k;
}

DictionaryColumn::DictionaryColumn(const CatalogTable &table, int32_t column_id, const TypeForms &forms,
								   DictionaryEntries &entries, bool empty_slot) {
	Decode(table, column_id, forms, entries, empty_slot);
}

DictionaryColumn::DictionaryColumn(const CatalogTable &table, int32_t column_id, const TypeForms &forms,
								   const SegmentValues &values) {
	ValueEntries entries(values);
	Decode(table, column_id, forms, entries, false);
}

DictionaryColumn::DictionaryColumn(const DictionaryColumn &primary, const CatalogTable &table, int32_t column_id,
								   const TypeForms &forms, DictionaryEntries &entries, bool empty_slot) {
	Decode(table, column_id, forms, entries, empty_slot, &primary);
}

DictionaryColumn::DictionaryColumn(const DictionaryColumn &primary, const CatalogTable &table, int32_t column_id,
								   const TypeForms &forms, const SegmentValues &values) {
	ValueEntries entries(values);
	Decode(table, column_id, forms, entries, false, &primary);
}

void DictionaryColumn::Decode(const CatalogTable &table, int32_t column_id, const TypeForms &forms,
							  DictionaryEntries &entries, bool empty_slot, const DictionaryColumn *primary) {
	RecordStager stager(table, std::vector<int32_t>{column_id}, forms);
	const LogicalType type = stager.Types()[0];
	size_ = entries.Size();
	null_slot_ = size_ + (empty_slot ? 1 : 0);
	entry_ = DictionaryVector::CreateReusableDictionary(type, null_slot_ + 1);
	Vector &dictionary = entry_->data;
	// Spec 088 task 7 (D4): a shared primary's entries come first, as decoded for it: a flat value's slots copied (a
	// string's bytes left in the primary's heap, which this vector references), a nested one copied whole.
	const idx_t from = primary ? MinValue<idx_t>(primary->Size(), size_) : 0;
	if (from > 0) {
		const Vector &shared = primary->entry_->data;
		const PhysicalType physical = type.InternalType();
		if (physical == PhysicalType::VARCHAR || TypeIsConstantSize(physical)) {
			std::memcpy(FlatVector::GetDataMutable(dictionary), FlatVector::GetData(shared),
						from * GetTypeIdSize(physical));
			auto &validity = FlatVector::ValidityMutable(dictionary);
			const auto &valid = FlatVector::Validity(shared);
			for (idx_t i = 0; i < from; i++) {
				if (!valid.RowIsValid(i)) {
					validity.SetInvalid(i);
				}
			}
			if (physical == PhysicalType::VARCHAR) {
				StringVector::AddHeapReference(dictionary, shared);
			}
		} else {
			VectorOperations::Copy(shared, dictionary, from, 0, 0);
		}
	}
	DataChunk piece;
	piece.Initialize(Allocator::DefaultAllocator(), vector<LogicalType>{type});
	// A piece's values weigh at most a quarter of the codec's budget (a UTF-16 value counts twice there, its
	// delimiter beside it): a chunk of long entries is cut short, one entry at least.
	const uint64_t cap = codec::staging::STAGING_CHUNK_PAYLOAD_BUDGET_BYTES / 4;
	bool nulls[STANDARD_VECTOR_SIZE] = {};
	auto decode = [&](const uint8_t *const *data, const uint32_t *sizes, const bool *null, idx_t count, idx_t at) {
		piece.Reset();
		stager.BeginChunk(piece);
		stager.StageColumnBytes(0, data, sizes, null, count);
		stager.CommitColumns(count);
		stager.FinalizeChunk(piece);
		VectorOperations::Copy(piece.data[0], dictionary, count, 0, at);
	};
	const uint8_t *data[STANDARD_VECTOR_SIZE];
	uint32_t sizes[STANDARD_VECTOR_SIZE];
	for (idx_t at = from; at < size_;) {
		const idx_t n = entries.Entries(at, MinValue<idx_t>(STANDARD_VECTOR_SIZE, size_ - at), cap, data, sizes);
		decode(data, sizes, nulls, n, at);
		at += n;
	}
	if (empty_slot) {
		// The empty value through the kernel as any; a fixed-width column (a uniqueidentifier) has none: NULL.
		const uint8_t *none[1] = {nullptr};
		const uint32_t zero[1] = {0};
		const bool fixed[1] = {stager.StageWidth(0) != 0};
		static const uint8_t empty = 0;
		none[0] = &empty;
		decode(none, zero, fixed, 1, size_);
	}
	FlatVector::SetSize(dictionary, null_slot_ + 1);
	FlatVector::SetNull(dictionary, null_slot_, true);
	notes_ = stager.TypeNotes();
	if (primary) {
		// The primary's entries were decoded for it: what its kernel noted is this column's too (the review).
		notes_.insert(notes_.begin(), primary->notes_.begin(), primary->notes_.end());
	}
	bytes_ = (null_slot_ + 1) * GetTypeIdSize(type.InternalType());
	if (type.InternalType() == PhysicalType::VARCHAR) {
		const auto *values = FlatVector::GetData<string_t>(dictionary);
		for (idx_t i = from; i < null_slot_; i++) {
			bytes_ += values[i].IsInlined() ? 0 : values[i].GetSize();
		}
	}
}

void DictionaryColumn::Slice(const uint32_t *slots, idx_t count, Vector &out) const {
	SelectionVector sel(count);
	for (idx_t k = 0; k < count; k++) {
		sel.set_index(k, slots[k]);
	}
	out.Dictionary(entry_, sel, count);
}

void DictionaryColumn::Slice(const SegmentValues &values, const int64_t *ids, idx_t count, Vector &out) const {
	SelectionVector sel(count);
	values.Slots(ids, count, reinterpret_cast<uint32_t *>(sel.data()));
	out.Dictionary(entry_, sel, count);
}

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
