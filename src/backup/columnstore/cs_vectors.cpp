#include "backup/columnstore/cs_vectors.hpp"

#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/selection_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

DictionaryColumn::DictionaryColumn(const CatalogTable &table, int32_t column_id, const TypeForms &forms,
								   const SegmentValues &values) {
	RecordStager stager(table, std::vector<int32_t>{column_id}, forms);
	const LogicalType type = stager.Types()[0];
	const uint32_t width = values.Form().width;
	if (width != stager.StageWidth(0)) {
		throw InternalException("backup: %s.%d: a dictionary's record form of %d bytes, its staging's %d", table.name,
								column_id, static_cast<int>(width), static_cast<int>(stager.StageWidth(0)));
	}
	size_ = values.DictionarySize();
	entry_ = DictionaryVector::CreateReusableDictionary(type, size_ + 1);
	Vector &dictionary = entry_->data;
	std::vector<uint8_t> records(STANDARD_VECTOR_SIZE * width);
	bool nulls[STANDARD_VECTOR_SIZE] = {};
	DataChunk piece;
	piece.Initialize(Allocator::DefaultAllocator(), vector<LogicalType>{type});
	for (idx_t at = 0; at < size_; at += STANDARD_VECTOR_SIZE) {
		const idx_t n = MinValue<idx_t>(STANDARD_VECTOR_SIZE, size_ - at);
		values.EntryRecords(at, n, records.data());
		piece.Reset();
		stager.BeginChunk(piece);
		stager.StageColumn(0, records.data(), nulls, n);
		stager.CommitColumns(n);
		stager.FinalizeChunk(piece);
		VectorOperations::Copy(piece.data[0], dictionary, n, 0, at);
	}
	FlatVector::SetSize(dictionary, size_ + 1);
	FlatVector::SetNull(dictionary, size_, true);
	notes_ = stager.TypeNotes();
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
