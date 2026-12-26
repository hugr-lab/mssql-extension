//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// mssql_spilling_rows.hpp
//
// Spec 102 PR 3: rows held for the statement -- a materialised scan, the rows of an UPDATE until its source is read --
// in a ColumnDataCollection that DuckDB can spill however long the rows' strings are. Append fills a collection's last
// chunk up to STANDARD_VECTOR_SIZE rows and pins every block of it while it does, whatever the size of the chunks it is
// given: 64 values of 1 MB, one chunk, ran out of a memory_limit of 32 MB, and nothing could be spilled. So the rows go
// into a part of their own, joined to the rest every PART_BYTES: a chunk ends there, and what reads the rows back gets
// chunks of about that size too. A chunk of wider rows than that is appended in slices.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/types/column/column_data_collection.hpp"

namespace duckdb {
namespace mssql {

class SpillingRows {
public:
	SpillingRows(ClientContext &context, const vector<LogicalType> &types) : part_(context, types) {
		rows_ = make_uniq<ColumnDataCollection>(context, types);
	}
	void Append(DataChunk &chunk);
	idx_t Count() const {
		return rows_->Count() + part_.Count();
	}
	//! The rows, in the order they were appended. Nothing is appended after it.
	unique_ptr<ColumnDataCollection> Finish() {
		rows_->Combine(part_);
		return std::move(rows_);
	}

private:
	void AppendPart(DataChunk &chunk, idx_t string_bytes);

	//! Of strings, not of the collection's allocation: a chunk of it has room for 2048 rows of every column whatever it
	//! holds, 4 MB at 128 string columns, so by that a part would end at every small chunk appended.
	static constexpr idx_t PART_BYTES = 4ULL << 20;
	unique_ptr<ColumnDataCollection> rows_;
	ColumnDataCollection part_;
	idx_t part_bytes_ = 0;
};

}  // namespace mssql
}  // namespace duckdb
