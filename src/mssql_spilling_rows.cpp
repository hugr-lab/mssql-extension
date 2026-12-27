#include "mssql_spilling_rows.hpp"

#include "duckdb/common/vector/unified_vector_format.hpp"

namespace duckdb {
namespace mssql {

//! The string bytes of each row, a column's added to `row_bytes`: what can make a row wide. Of columns stored as
//! strings (VARCHAR, BLOB, GEOMETRY): a string inside a LIST, STRUCT or VARIANT is not counted (a sql_variant holds
//! 8,000 bytes at most).
static idx_t AddStringBytes(DataChunk &chunk, vector<idx_t> &row_bytes) {
	const idx_t rows = chunk.size();
	idx_t total = 0;
	for (auto &column : chunk.data) {
		if (column.GetType().InternalType() != PhysicalType::VARCHAR) {
			continue;
		}
		row_bytes.resize(rows, 0);
		UnifiedVectorFormat format;
		column.ToUnifiedFormat(format);
		const auto *strings = UnifiedVectorFormat::GetData<string_t>(format);
		for (idx_t r = 0; r < rows; r++) {
			const auto at = format.sel->get_index(r);
			const idx_t bytes = format.validity.RowIsValid(at) ? strings[at].GetSize() : 0;
			row_bytes[r] += bytes;
			total += bytes;
		}
	}
	return total;
}

void SpillingRows::Append(DataChunk &chunk) {
	vector<idx_t> row_bytes;
	const idx_t chunk_bytes = AddStringBytes(chunk, row_bytes);
	if (chunk_bytes < 2 * PART_BYTES) {
		AppendPart(chunk, chunk_bytes);
		return;
	}
	const idx_t rows = chunk.size();
	for (idx_t start = 0; start < rows;) {
		idx_t end = start;
		idx_t bytes = 0;
		for (; end < rows && bytes < PART_BYTES; end++) {
			bytes += row_bytes[end];
		}
		DataChunk slice;
		slice.InitializeEmpty(chunk.GetTypes());
		slice.Reference(chunk);
		slice.Slice(start, end - start);
		AppendPart(slice, bytes);
		start = end;
	}
}

void SpillingRows::AppendPart(DataChunk &chunk, idx_t string_bytes) {
	part_.Append(chunk);
	part_bytes_ += string_bytes;
	if (part_bytes_ >= PART_BYTES) {
		rows_->Combine(part_);
		part_bytes_ = 0;
	}
}

}  // namespace mssql
}  // namespace duckdb
