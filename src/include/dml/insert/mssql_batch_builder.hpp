#pragma once

#include <memory>
#include <string>
#include <vector>
#include "dml/insert/mssql_insert_batch.hpp"
#include "dml/insert/mssql_insert_config.hpp"
#include "dml/insert/mssql_insert_target.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "mssql_reserved_bytes.hpp"

namespace duckdb {

//===----------------------------------------------------------------------===//
// MSSQLBatchBuilder - Accumulates rows and produces batched INSERT statements
//
// This class handles the batching logic for INSERT operations:
// - Tracks row count against max_rows_per_statement limit
// - Tracks SQL byte size against max_sql_bytes limit
// - Produces MSSQLInsertBatch objects ready for execution
//
// Usage:
//   MSSQLBatchBuilder builder(target, config, false);
//   for each row in chunk:
//     if (!builder.AddRow(chunk, row_idx)) {
//       batch = builder.FlushBatch();
//       execute(batch);
//     }
//   if (builder.HasPendingRows()) {
//     batch = builder.FlushBatch();
//     execute(batch);
//   }
//===----------------------------------------------------------------------===//

class MSSQLBatchBuilder {
public:
	// Constructor
	// @param target Insert target metadata
	// @param config Insert configuration (batch size, limits)
	// @param include_output_clause Whether to include OUTPUT clause
	MSSQLBatchBuilder(const MSSQLInsertTarget &target, const MSSQLInsertConfig &config, bool include_output_clause);

	//===----------------------------------------------------------------------===//
	// Row Operations
	//===----------------------------------------------------------------------===//

	// Add a row to the current batch
	// @param chunk DataChunk containing source data
	// @param row_index Row index within the chunk
	// @return true if row was added, false if batch is full (caller should flush)
	// @throws InvalidInputException if single row exceeds max_sql_bytes
	bool AddRow(DataChunk &chunk, idx_t row_index);

	// Check if there are pending rows in the current batch
	bool HasPendingRows() const;

	// Get number of pending rows
	idx_t GetPendingRowCount() const;

	// Generate SQL for current batch and reset
	// @return Complete MSSQLInsertBatch ready for execution
	MSSQLInsertBatch FlushBatch();

	//===----------------------------------------------------------------------===//
	// Progress Tracking
	//===----------------------------------------------------------------------===//

	// Get cumulative row offset (for error reporting)
	idx_t GetCurrentRowOffset() const;

	// Get number of batches flushed so far
	idx_t GetBatchCount() const;

	// Build the OUTPUT through a session table from here on (issue #471): the
	// server refused the bare OUTPUT beside an enabled trigger (334).
	void UseOutputInto();
	bool UsesOutputInto() const {
		return output_into_;
	}

	// Spec 099 D10 (e): the batch's text reserved with DuckDB as rows are added, and a batch closed at the
	// statement's share of `budget` (its operator budget) as well as at max_sql_bytes; a batch whose text the pool
	// cannot hold closed earlier. Not called: max_sql_bytes alone, nothing reserved.
	void AccountMemory(BufferManager &buffers, uint64_t budget, uint64_t threads);
	// The statement text a batch closes at (max_sql_bytes, or AccountMemory's share).
	idx_t ByteLimit() const {
		return byte_limit_;
	}

private:
	const MSSQLInsertTarget &target_;
	const MSSQLInsertConfig &config_;
	bool include_output_clause_;
	bool output_into_ = false;

	// Spec 099 D10 (e) (AccountMemory): the text's reservation, and where a batch closes by bytes
	std::unique_ptr<mssql::BatchTextMemory> memory_;
	idx_t byte_limit_;

	// Current batch state
	vector<vector<string>> row_literals_;  // Serialized values per row
	idx_t current_sql_bytes_;			   // Estimated SQL size
	idx_t pending_row_count_;			   // Rows in current batch

	// Progress tracking
	idx_t current_row_offset_;	// Global row offset
	idx_t batch_count_;			// Number of batches flushed

	// Pre-calculated values for efficiency
	idx_t base_sql_size_;		// INSERT INTO ... VALUES prefix size
	idx_t rows_per_statement_;	// config cap, then the 1000-constant cap (spec 062 W1b)

	// Serialize a row from DataChunk
	// @return vector of serialized literals for each column
	// @throws InvalidInputException on serialization errors
	vector<string> SerializeRow(DataChunk &chunk, idx_t row_index);

	// Estimate SQL size for a row
	idx_t EstimateRowSize(const vector<string> &literals) const;

	// Calculate base SQL size (everything except VALUES rows)
	void CalculateBaseSQLSize();
};

}  // namespace duckdb
