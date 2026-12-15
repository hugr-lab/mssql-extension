#pragma once

#include <memory>
#include <mutex>
#include <vector>
#include "dml/mssql_dml_config.hpp"
#include "dml/mssql_dml_result.hpp"
#include "dml/mssql_statement_connection.hpp"
#include "dml/update/mssql_update_target.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/main/client_context.hpp"
#include "mssql_reserved_bytes.hpp"

namespace duckdb {

// Forward declarations
namespace tds {
class ConnectionPool;
}

//===----------------------------------------------------------------------===//
// MSSQLUpdateExecutor - Orchestrates UPDATE batch execution
//
// Responsibilities:
// - Accumulate rows from Sink() calls
// - Build batches when threshold reached
// - Execute batches via TDS connection
// - Track total rows updated
//===----------------------------------------------------------------------===//

class MSSQLUpdateExecutor {
public:
	//===----------------------------------------------------------------------===//
	// Construction
	//===----------------------------------------------------------------------===//

	MSSQLUpdateExecutor(ClientContext &context, const MSSQLUpdateTarget &target, const MSSQLDMLConfig &config);

	~MSSQLUpdateExecutor();

	//===----------------------------------------------------------------------===//
	// Row Processing
	//===----------------------------------------------------------------------===//

	// Process a chunk of rows from the UPDATE operator
	// Accumulates rows and executes batches as needed
	// @param chunk DataChunk with columns: [rowid, update_col1, update_col2, ...]
	// @return Total rows updated so far
	idx_t Execute(DataChunk &chunk);

	// Finalize: flush any pending batch and return total
	// @return Final result with total rows updated
	MSSQLDMLResult Finalize();

	//===----------------------------------------------------------------------===//
	// Statistics
	//===----------------------------------------------------------------------===//

	// Get total rows updated (across all batches)
	idx_t GetTotalRowsUpdated() const {
		return total_rows_updated_;
	}

	// Get number of batches executed
	idx_t GetBatchCount() const {
		return batch_count_;
	}

private:
	// Context and configuration
	ClientContext &context_;
	const MSSQLUpdateTarget &target_;
	MSSQLDMLConfig config_;

	// Connection pool (lazy initialized)
	tds::ConnectionPool *connection_pool_ = nullptr;

	// Effective batch size (computed from config and params per row)
	idx_t effective_batch_size_;

	// Accumulated PK values for pending batch [row][pk_col]
	vector<vector<Value>> pending_pk_values_;

	// Accumulated update values for pending batch [row][update_col]
	vector<vector<Value>> pending_update_values_;

	//! Spec 099 D10 (e): the pending rows reserved with DuckDB -- as they are held, Values (RowBytes' `held`), and one
	//! batch of their statement text (`text`) three times more, the statement and its UTF-16 (HoldPending); a batch
	//! closes at its share of the operator budget as well as at its row count. Held rows are charged at their own size,
	//! not their text's (review of #790: an UPDATE of a million rows held until Finalize was refused at twice that).
	std::unique_ptr<mssql::BatchTextMemory> memory_;
	vector<idx_t> pending_row_bytes_;  // each pending row's text
	vector<idx_t> pending_row_held_;   // each pending row's Values
	idx_t pending_bytes_ = 0;		   // their text
	idx_t pending_held_ = 0;		   // their Values
	idx_t largest_row_ = 0;			   // the largest pending row's text: a batch is at least it (D11's floor)
	//! The text a batch's VALUES hold at most whatever the budget: INSERT's default mssql_insert_max_sql_bytes.
	static constexpr idx_t MAX_BATCH_TEXT_BYTES = 8 * 1024 * 1024;

	// Statistics
	idx_t total_rows_updated_ = 0;
	idx_t batch_count_ = 0;

	//! The statement's one connection and its server transaction (spec 062
	//! W1c, issue #344): acquired on the first batch, committed in Finalize.
	MSSQLStatementConnection stmt_conn_;

	// Has Finalize() been called?
	bool finalized_ = false;

	//===----------------------------------------------------------------------===//
	// Internal Methods
	//===----------------------------------------------------------------------===//

	// Get or initialize connection pool
	tds::ConnectionPool &GetConnectionPool();

	// Flush pending batch to SQL Server: at most `row_cap` rows (and the batch size, and the text's share)
	MSSQLDMLResult FlushBatch(idx_t row_cap = NumericLimits<idx_t>::Maximum());

	//! Spec 099 D10: the pending text reserved (BatchTextMemory::TryHold); false with DuckDB's reason.
	bool HoldPending(std::string &why);

	// Execute SQL batch and return rows affected
	idx_t ExecuteBatch(const string &sql);

	// Extract row data from chunk and add to pending
	void AccumulateRow(DataChunk &chunk, idx_t row_idx);

	//! A row's sizes, about. `text`: the statement text its values take -- a string or binary at twice its bytes
	//! (escaped, or hex) and its quotes; a nested value (a vector, a sql_variant's STRUCT) at twice its text and a
	//! CAST; any other a literal of 64 bytes (a uuid's, a datetimeoffset's CAST); plus the row's punctuation. `held`:
	//! what its Values hold -- each one, and a string's or a nested value's bytes once.
	static void RowBytes(const vector<Value> &key, const vector<Value> &values, idx_t &text, idx_t &held);
};

}  // namespace duckdb
