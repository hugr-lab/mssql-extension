#include "dml/insert/mssql_batch_builder.hpp"
#include "catalog/mssql_column_info.hpp"
#include "dml/insert/mssql_insert_statement.hpp"
#include "dml/insert/mssql_value_serializer.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"

namespace duckdb {

MSSQLBatchBuilder::MSSQLBatchBuilder(const MSSQLInsertTarget &target, const MSSQLInsertConfig &config,
									 bool include_output_clause)
	: target_(target),
	  config_(config),
	  include_output_clause_(include_output_clause),
	  current_sql_bytes_(0),
	  pending_row_count_(0),
	  current_row_offset_(0),
	  batch_count_(0),
	  byte_limit_(config.max_sql_bytes),
	  base_sql_size_(0),
	  rows_per_statement_(config.RowsPerStatement(target.insert_column_indices.size())) {
	// Pre-allocate for typical batch sizes
	row_literals_.reserve(rows_per_statement_);

	// Calculate base SQL size
	CalculateBaseSQLSize();
	current_sql_bytes_ = base_sql_size_;
}

//===----------------------------------------------------------------------===//
// Base SQL Size Calculation
//===----------------------------------------------------------------------===//

void MSSQLBatchBuilder::CalculateBaseSQLSize() {
	// Build a dummy statement to measure the prefix size
	MSSQLInsertStatement stmt(target_, include_output_clause_, output_into_);

	// "INSERT INTO [schema].[table] ([col1], [col2])"
	base_sql_size_ = 12;  // "INSERT INTO "
	base_sql_size_ += stmt.GetTableName().size();
	base_sql_size_ += 2;  // " ("
	base_sql_size_ += stmt.GetColumnList().size();
	base_sql_size_ += 1;  // ")"

	// OUTPUT clause
	auto output_clause = stmt.GetOutputClause();
	if (!output_clause.empty()) {
		base_sql_size_ += 1;  // "\n"
		base_sql_size_ += output_clause.size();
		base_sql_size_ += stmt.GetOutputFramingSize();
	}

	// "\nVALUES"
	base_sql_size_ += 7;

	// ";" at end
	base_sql_size_ += 1;
}

//===----------------------------------------------------------------------===//
// Row Serialization
//===----------------------------------------------------------------------===//

vector<string> MSSQLBatchBuilder::SerializeRow(DataChunk &chunk, idx_t row_index) {
	vector<string> literals;
	literals.reserve(target_.insert_column_indices.size());

	for (idx_t i = 0; i < target_.insert_column_indices.size(); i++) {
		auto col_idx = target_.insert_column_indices[i];
		const auto &col = target_.columns[col_idx];

		// The 2.0 insert child is always full-width in table order (the binder
		// resolves defaults into the projection), so the chunk column for a
		// table column IS its ordinal — including when insert_column_indices
		// skips unnamed columns.
		auto &vector = chunk.data[col_idx];
		auto literal = MSSQLValueSerializer::SerializeFromVector(vector, row_index, col.duckdb_type, col.name);

		// Spec 093 T6: a spatial target takes the write kernel's bytes, CAST to the column's type -- the same bytes
		// the bulk wire sends, so a row is stored alike on either side of the threshold.
		if (MSSQLColumnInfo::IsSpatialType(col.mssql_type)) {
			literal = MSSQLValueSerializer::SpatialLiteral(vector.GetValue(row_index), col.mssql_type, col.srid,
														   col.spatial_native, col.name, col.validator);
		}

		// XML columns: reject if serialized literal exceeds SQL Server's TDS buffer limit
		if (col.mssql_type == "xml" && literal.size() > 4096) {
			throw InvalidInputException(
				"MSSQL Error: XML column '%s' value is too large for INSERT via SQL literals "
				"(%zu bytes, limit 4096). Use COPY TO with BCP protocol instead (FORMAT bcp).",
				col.name.c_str(), literal.size());
		}

		literals.push_back(std::move(literal));
	}

	return literals;
}

idx_t MSSQLBatchBuilder::EstimateRowSize(const vector<string> &literals) const {
	// "  (" + literals joined with ", " + ")"
	idx_t size = 4;	 // "  (" and ")"
	for (size_t i = 0; i < literals.size(); i++) {
		if (i > 0) {
			size += 2;	// ", "
		}
		size += literals[i].size();
	}
	// ",\n" for row separator (except last row, but we account for it)
	size += 2;
	return size;
}

//===----------------------------------------------------------------------===//
// Row Operations
//===----------------------------------------------------------------------===//

bool MSSQLBatchBuilder::AddRow(DataChunk &chunk, idx_t row_index) {
	// Serialize the row
	auto literals = SerializeRow(chunk, row_index);

	// Estimate size this row will add
	idx_t row_sql_size = EstimateRowSize(literals);

	// Check if single row exceeds limit
	if (row_sql_size > config_.max_sql_bytes) {
		throw InvalidInputException("Row at offset %llu exceeds maximum SQL size (%llu bytes)",
									static_cast<unsigned long long>(current_row_offset_),
									static_cast<unsigned long long>(config_.max_sql_bytes));
	}

	// Check if adding this row would exceed byte limit (max_sql_bytes, or the operator budget's share: spec 099 D10)
	if (current_sql_bytes_ + row_sql_size > byte_limit_ && pending_row_count_ > 0) {
		return false;  // Batch full, caller should flush
	}

	// Check if we've hit the row count limit -- the configured one, or the
	// 1000-constant line past which the server compiles every statement on its
	// own and keeps the plan (spec 062 W1b).
	if (pending_row_count_ >= rows_per_statement_) {
		return false;  // Batch full, caller should flush
	}

	// Spec 099 D10 (e): the batch's text with this row reserved -- a new batch's first row gives the last batch's
	// back. Refused with rows pending, the batch closes here; the first row alone is the floor (D11).
	if (memory_) {
		std::string why;
		const idx_t text = current_sql_bytes_ + row_sql_size;
		if (!memory_->TryHold(text, text, why)) {
			if (pending_row_count_ > 0) {
				return false;
			}
			throw OutOfMemoryException(
				"MSSQL: INSERT into %s.%s: the row at offset %llu needs %s of statement text in "
				"flight, more than DuckDB's memory_limit leaves: %s",
				target_.schema_name, target_.table_name, static_cast<unsigned long long>(current_row_offset_),
				StringUtil::BytesToHumanReadableString(text * mssql::BatchTextMemory::COPIES), why);
		}
	}

	// Add row to current batch
	row_literals_.push_back(std::move(literals));
	current_sql_bytes_ += row_sql_size;
	pending_row_count_++;
	current_row_offset_++;

	return true;
}

bool MSSQLBatchBuilder::HasPendingRows() const {
	return pending_row_count_ > 0;
}

idx_t MSSQLBatchBuilder::GetPendingRowCount() const {
	return pending_row_count_;
}

//===----------------------------------------------------------------------===//
// Batch Flushing
//===----------------------------------------------------------------------===//

void MSSQLBatchBuilder::AccountMemory(BufferManager &buffers, uint64_t budget, uint64_t threads) {
	memory_.reset(new mssql::BatchTextMemory(buffers, budget, threads, config_.max_sql_bytes,
											 "MSSQL: an INSERT's statement text in flight"));
	byte_limit_ = memory_->Limit();
}

void MSSQLBatchBuilder::UseOutputInto() {
	output_into_ = true;
	// The table's creation, read and DROP travel with every batch from here on.
	const idx_t pending = current_sql_bytes_ - base_sql_size_;
	CalculateBaseSQLSize();
	current_sql_bytes_ = base_sql_size_ + pending;
}

MSSQLInsertBatch MSSQLBatchBuilder::FlushBatch() {
	MSSQLInsertBatch batch;

	// Set row range
	batch.row_offset_start = current_row_offset_ - pending_row_count_;
	batch.row_offset_end = current_row_offset_;
	batch.row_count = pending_row_count_;

	// Generate SQL
	MSSQLInsertStatement stmt(target_, include_output_clause_, output_into_);
	batch.sql_statement = stmt.Build(row_literals_);
	batch.sql_bytes = batch.sql_statement.size();
	batch.state = MSSQLInsertBatch::State::READY;

	// Update tracking
	batch_count_++;

	// Reset for next batch. A bare-OUTPUT batch that may yet need the
	// OUTPUT ... INTO form keeps its literals (#471).
	if (include_output_clause_ && !output_into_ && target_.output_into_table) {
		batch.row_literals = std::move(row_literals_);
		row_literals_ = vector<vector<string>>();
	} else {
		row_literals_.clear();
	}
	row_literals_.reserve(rows_per_statement_);
	current_sql_bytes_ = base_sql_size_;
	pending_row_count_ = 0;

	return batch;
}

//===----------------------------------------------------------------------===//
// Progress Tracking
//===----------------------------------------------------------------------===//

idx_t MSSQLBatchBuilder::GetCurrentRowOffset() const {
	return current_row_offset_;
}

idx_t MSSQLBatchBuilder::GetBatchCount() const {
	return batch_count_;
}

}  // namespace duckdb
