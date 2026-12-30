#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>
#include "tds/tds_column_metadata.hpp"
#include "tds/tds_connection.hpp"
#include "tds/tds_token_parser.hpp"

namespace duckdb {

//===----------------------------------------------------------------------===//
// MSSQLSimpleQuery - Simple query execution for metadata operations
//
// Provides a clean API for executing queries and getting string results.
// Used by catalog operations where full DataChunk streaming is not needed.
//
// Usage:
//   // Get all rows as strings
//   auto result = MSSQLSimpleQuery::Execute(connection, "SELECT name FROM sys.schemas");
//   for (const auto& row : result.rows) {
//       std::string schema_name = row[0];
//   }
//
//   // Get single value
//   std::string collation = MSSQLSimpleQuery::ExecuteScalar(connection, "SELECT ...");
//
//   // Process rows with callback (for large results)
//   MSSQLSimpleQuery::ExecuteWithCallback(connection, sql, [](const std::vector<std::string>& row) {
//       // process row
//       return true; // continue
//   });
//===----------------------------------------------------------------------===//

struct SimpleQueryResult {
	bool success = true;
	std::string error_message;
	uint32_t error_number = 0;

	std::vector<std::string> column_names;
	//! The COLMETADATA of every result set the batch produced, in order
	//! (spec 075): a T-SQL sp_prepare batch answers with the prepared
	//! statement's shape as a zero-row result set before the handle's row.
	std::vector<std::vector<tds::ColumnMetadata>> result_sets;
	std::vector<std::vector<std::string>> rows;

	// Affected row count from DONE token (for DML operations)
	int64_t rows_affected = 0;

	bool HasError() const {
		return !success;
	}

	//! The failure for a human, naming the server only when it spoke:
	//! "SQL Server error 18456: Login failed for user 'sa'." -- or, when
	//! error_number is 0 (a query timeout, a socket failure, and since issue
	//! #323 a TDS parse error), just the message. Two callers used to format
	//! this independently, and when #323 taught one of them not to blame the
	//! server for the client's own parser, the other kept doing it (PR #332
	//! review).
	std::string DescribeError() const {
		if (error_number == 0) {
			return error_message;
		}
		return "SQL Server error " + std::to_string(error_number) + ": " + error_message;
	}
	bool HasRows() const {
		return !rows.empty();
	}
	size_t RowCount() const {
		return rows.size();
	}
};

//! What it keeps of an answer is bounded (spec 103 D15): TDS_HELD_ANSWER_MAX, or for ExecuteControl
//! TDS_CONTROL_MESSAGE_MAX of the whole answer. Past it the query fails (error_number 0) and the connection is
//! Disconnected, the rest of the answer unread.
class MSSQLSimpleQuery {
public:
	// Callback type for streaming row processing
	// Return false to stop processing
	using RowCallback = std::function<bool(const std::vector<std::string> &values)>;

	// Execute a query and return all results as strings
	static SimpleQueryResult Execute(tds::TdsConnection &connection, const tds::Request &sql, int timeout_ms = 30000);

	//! A statement whose answer is a few tokens: COMMIT, ROLLBACK, SET, SELECT @@TRANCOUNT.
	static SimpleQueryResult ExecuteControl(tds::TdsConnection &connection, const tds::Request &sql,
											int timeout_ms = 30000);

	//! PRINT output, RAISERROR below severity 11, a procedure's progress notices.
	using InfoCallback = std::function<void(const tds::TdsInfo &info)>;

	//! What mssql_exec gives ExecuteForCount beside the statement.
	struct CountOptions {
		int timeout_ms = 30000;
		//! Given each INFO as it comes.
		InfoCallback on_info;
		//! Called with every packet and at least once a second between them. What it throws cancels the statement.
		std::function<void()> on_wait;
		//! What holds a row that has not ended, bounded by it alone; it outlives the call. Null: TDS_HELD_ANSWER_MAX.
		mssql::MemoryHook *memory = nullptr;
	};

	//! For a statement whose rows nobody reads (mssql_exec, DDL, the staged DML): rows_affected and the error. The rows
	//! a SELECT or a trigger returns are passed over, no result set is kept.
	static SimpleQueryResult ExecuteForCount(tds::TdsConnection &connection, const tds::Request &sql,
											 const CountOptions &options);
	static SimpleQueryResult ExecuteForCount(tds::TdsConnection &connection, const tds::Request &sql,
											 int timeout_ms = 30000);

	// Execute a query with row callback (for large results)
	static SimpleQueryResult ExecuteWithCallback(tds::TdsConnection &connection, const tds::Request &sql,
												 RowCallback callback, int timeout_ms = 30000);

	//! The same, with the ordinal of the result set each row belongs to (0 for
	//! the first COLMETADATA of the batch). A batch of several statements is
	//! read off this: rows are routed by which statement produced them, never
	//! by their width (spec 076 W2, review of #345).
	using RowSetCallback = std::function<bool(size_t result_set, const std::vector<std::string> &values)>;
	static SimpleQueryResult ExecuteWithSetCallback(tds::TdsConnection &connection, const tds::Request &sql,
													RowSetCallback callback, int timeout_ms = 30000);

	// Execute a query and return single scalar value
	static std::string ExecuteScalar(tds::TdsConnection &connection, const tds::Request &sql, int timeout_ms = 30000);

private:
	struct Options : CountOptions {
		//! Bytes of the whole answer, whatever is kept of it.
		size_t answer_max = static_cast<size_t>(-1);
		//! Rows go to `on_row`; without it they are kept in the result, or passed over under `count_only`.
		RowSetCallback on_row;
		bool count_only = false;
	};
	static SimpleQueryResult Run(tds::TdsConnection &connection, const tds::Request &sql, const Options &options);
	static void ReadAnswer(tds::TdsConnection &connection, const Options &options, SimpleQueryResult &result);
};

}  // namespace duckdb
