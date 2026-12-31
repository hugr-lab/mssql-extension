#include "query/mssql_simple_query.hpp"
#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include "tds/encoding/utf16.hpp"
#include "tds/tds_packet.hpp"
#include "tds/tds_socket.hpp"
#include "tds/tds_token_parser.hpp"
#include "tds/tds_types.hpp"

// Debug logging
static int GetSimpleQueryDebugLevel() {
	static const int level = []() {
		const char *env = std::getenv("MSSQL_DEBUG");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

#define SIMPLE_QUERY_DEBUG(lvl, fmt, ...)                                     \
	do {                                                                      \
		if (GetSimpleQueryDebugLevel() >= lvl)                                \
			fprintf(stderr, "[MSSQL SIMPLE_QUERY] " fmt "\n", ##__VA_ARGS__); \
	} while (0)

namespace duckdb {

//===----------------------------------------------------------------------===//
// Value Conversion Helper
//===----------------------------------------------------------------------===//

static std::string ConvertValueToString(const std::vector<uint8_t> &value, const tds::ColumnMetadata &column) {
	if (value.empty()) {
		return "";
	}

	uint8_t type_id = column.type_id;

	// Unicode string types (NVARCHAR, NCHAR, NTEXT)
	if (type_id == tds::TDS_TYPE_NVARCHAR || type_id == tds::TDS_TYPE_NCHAR || type_id == tds::TDS_TYPE_NTEXT) {
		return tds::encoding::Utf16LEDecode(value.data(), value.size());
	}

	// ASCII/single-byte string types (VARCHAR, CHAR, TEXT)
	if (type_id == tds::TDS_TYPE_BIGVARCHAR || type_id == tds::TDS_TYPE_BIGCHAR || type_id == tds::TDS_TYPE_TEXT) {
		return std::string(reinterpret_cast<const char *>(value.data()), value.size());
	}

	// Integer types
	if (type_id == tds::TDS_TYPE_INTN || type_id == tds::TDS_TYPE_TINYINT || type_id == tds::TDS_TYPE_SMALLINT ||
		type_id == tds::TDS_TYPE_INT || type_id == tds::TDS_TYPE_BIGINT) {
		if (value.size() == 1) {
			return std::to_string(static_cast<int32_t>(value[0]));
		} else if (value.size() == 2) {
			int16_t v;
			std::memcpy(&v, value.data(), 2);
			return std::to_string(v);
		} else if (value.size() == 4) {
			int32_t v;
			std::memcpy(&v, value.data(), 4);
			return std::to_string(v);
		} else if (value.size() == 8) {
			int64_t v;
			std::memcpy(&v, value.data(), 8);
			return std::to_string(v);
		}
	}

	// BIT type
	if (type_id == tds::TDS_TYPE_BIT || type_id == tds::TDS_TYPE_BITN) {
		return (value.size() > 0 && value[0] != 0) ? "1" : "0";
	}

	// Float types
	if (type_id == tds::TDS_TYPE_FLOATN || type_id == tds::TDS_TYPE_REAL || type_id == tds::TDS_TYPE_FLOAT) {
		if (value.size() == 4) {
			float v;
			std::memcpy(&v, value.data(), 4);
			return std::to_string(v);
		} else if (value.size() == 8) {
			double v;
			std::memcpy(&v, value.data(), 8);
			return std::to_string(v);
		}
	}

	// For other types, return empty (can be extended as needed)
	return "";
}

//===----------------------------------------------------------------------===//
// MSSQLSimpleQuery Implementation
//===----------------------------------------------------------------------===//

SimpleQueryResult MSSQLSimpleQuery::Execute(tds::TdsConnection &connection, const tds::Request &sql, int timeout_ms) {
	Options options;
	options.timeout_ms = timeout_ms;
	return Run(connection, sql, options);
}

SimpleQueryResult MSSQLSimpleQuery::ExecuteControl(tds::TdsConnection &connection, const tds::Request &sql,
												   int timeout_ms) {
	Options options;
	options.timeout_ms = timeout_ms;
	options.answer_max = tds::TDS_CONTROL_MESSAGE_MAX;
	return Run(connection, sql, options);
}

SimpleQueryResult MSSQLSimpleQuery::ExecuteForCount(tds::TdsConnection &connection, const tds::Request &sql,
													const CountOptions &count_options) {
	Options options;
	static_cast<CountOptions &>(options) = count_options;
	options.count_only = true;
	return Run(connection, sql, options);
}

SimpleQueryResult MSSQLSimpleQuery::ExecuteForCount(tds::TdsConnection &connection, const tds::Request &sql,
													int timeout_ms) {
	CountOptions options;
	options.timeout_ms = timeout_ms;
	return ExecuteForCount(connection, sql, options);
}

std::string MSSQLSimpleQuery::ExecuteScalar(tds::TdsConnection &connection, const tds::Request &sql, int timeout_ms) {
	SimpleQueryResult result = Execute(connection, sql, timeout_ms);
	if (result.HasError() || result.rows.empty() || result.rows[0].empty()) {
		return "";
	}
	return result.rows[0][0];
}

SimpleQueryResult MSSQLSimpleQuery::ExecuteWithCallback(tds::TdsConnection &connection, const tds::Request &sql,
														RowCallback callback, int timeout_ms) {
	return ExecuteWithSetCallback(
		connection, sql, [&callback](size_t, const std::vector<std::string> &values) { return callback(values); },
		timeout_ms);
}

SimpleQueryResult MSSQLSimpleQuery::ExecuteWithSetCallback(tds::TdsConnection &connection, const tds::Request &sql,
														   RowSetCallback callback, int timeout_ms) {
	Options options;
	options.timeout_ms = timeout_ms;
	options.on_row = std::move(callback);
	return Run(connection, sql, options);
}

//! Cancels the statement and reads what was still to come; a connection that gives no acknowledgement is Disconnected.
static void Cancel(tds::TdsConnection &connection) {
	connection.SendAttention();
	connection.WaitForAttentionAck(5000);
	if (connection.GetState() == tds::ConnectionState::Executing) {
		connection.TransitionState(tds::ConnectionState::Executing, tds::ConnectionState::Disconnected);
	}
}

//! The answer was not read to its end. An error the server had sent does not say how the statement ended, so it is
//! kept in the message alone: error_number 0 is what a COMMIT's caller reads as "may have committed".
static void FailUnfinished(SimpleQueryResult &result, std::string why) {
	if (!result.success) {
		why += "; before that: " + result.DescribeError();
	}
	result.success = false;
	result.error_number = 0;
	result.error_message = std::move(why);
}

//! TryParseNext, with a row whose lengths cannot be read as the parse error it is: a row passed over is measured
//! outside the parser's own handling, and throws.
static tds::ParsedTokenType NextToken(tds::TokenParser &parser) {
	try {
		return parser.TryParseNext();
	} catch (const std::runtime_error &e) {
		parser.InjectParseError(std::string("ROW parse error: ") + e.what());
		return tds::ParsedTokenType::NeedMoreData;
	}
}

//! What a kept row holds.
static size_t HeldBytes(const std::vector<std::string> &row) {
	size_t bytes = sizeof(row) + row.size() * sizeof(std::string);
	for (const auto &value : row) {
		bytes += value.size();
	}
	return bytes;
}

//! What a kept result set's description holds.
static size_t HeldBytes(const std::vector<tds::ColumnMetadata> &columns) {
	size_t bytes = sizeof(columns) + columns.size() * sizeof(tds::ColumnMetadata);
	for (const auto &column : columns) {
		bytes += column.name.size();
	}
	return bytes;
}

SimpleQueryResult MSSQLSimpleQuery::Run(tds::TdsConnection &connection, const tds::Request &sql,
										const Options &options) {
	SimpleQueryResult result;

	SIMPLE_QUERY_DEBUG(2, "Run: starting, timeout=%dms", options.timeout_ms);

	// Check connection state
	if (connection.GetState() != tds::ConnectionState::Idle) {
		result.success = false;
		result.error_message = "Connection is not in idle state";
		return result;
	}

	// Get socket for packet-based reading
	auto *socket = connection.GetSocket();
	if (!socket) {
		result.success = false;
		result.error_message = "Connection socket is null";
		return result;
	}

	// Clear any leftover data in receive buffer before starting new query
	// This ensures we don't try to parse stale data from a previous operation
	socket->ClearReceiveBuffer();

	// Send the SQL batch
	if (!connection.ExecuteRequest(sql, "simple query (metadata/DDL)")) {
		result.success = false;
		result.error_message = "Failed to send SQL batch: " + connection.GetLastError();
		return result;
	}

	try {
		ReadAnswer(connection, options, result);
	} catch (...) {
		// A callback's error, or memory refused: the answer is half read.
		if (connection.GetState() == tds::ConnectionState::Executing) {
			Cancel(connection);
		}
		throw;
	}
	return result;
}

void MSSQLSimpleQuery::ReadAnswer(tds::TdsConnection &connection, const Options &options, SimpleQueryResult &result) {
	auto *socket = connection.GetSocket();
	const int timeout_ms = options.timeout_ms;

	// Create parser for reading response
	tds::TokenParser parser;
	parser.SetMemoryHook(options.memory);
	parser.SetSkipMode(options.count_only);
	size_t received = 0;  // the whole answer so far
	size_t held = 0;	  // of the rows and the descriptions in `result`
	size_t unparsed = 0;  // since the last whole token: one that has not ended is in the parser's buffer
	std::vector<tds::ColumnMetadata> columns;

	// timeout_ms <= 0 means no timeout (wait indefinitely)
	bool has_timeout = (timeout_ms > 0);
	auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(has_timeout ? timeout_ms : 0);

	// Read and parse response using proper TDS packet framing
	bool done = false;
	while (!done) {
		if (options.on_wait) {
			options.on_wait();
		}
		// Check timeout (only if timeout is configured)
		if (has_timeout) {
			auto now = std::chrono::steady_clock::now();
			if (now >= deadline) {
				FailUnfinished(result, "Query timeout");
				SIMPLE_QUERY_DEBUG(1, "Run: TIMEOUT after %dms", timeout_ms);
				Cancel(connection);
				return;
			}
		}

		// Calculate remaining time for socket receive
		int recv_timeout;
		if (has_timeout) {
			auto now = std::chrono::steady_clock::now();
			auto remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
			recv_timeout = static_cast<int>(std::min<long long>(remaining_ms, timeout_ms));
		} else {
			// No timeout configured (mssql_query_timeout = 0): wait effectively forever
			// for each packet, matching mssql_scan's result-stream behavior
			// (read_timeout_ms_ = INT_MAX). Previously this used a 30s value and then
			// aborted on the first recv timeout below, which dropped long-running
			// server-side queries issued via mssql_exec (#90/#145).
			recv_timeout = INT_MAX;
		}
		if (options.on_wait) {
			recv_timeout = std::min(recv_timeout, 1000);
		}

		// Read TDS packet (properly framed with 8-byte header)
		tds::TdsPacket packet;
		if (!socket->ReceivePacket(packet, recv_timeout)) {
			// ReceivePacket() returns false on either a read timeout (Receive() == 0,
			// socket stays connected) or a hard error (Receive() == -1, socket marked
			// disconnected). A finite mssql_query_timeout that elapses surfaces here
			// rather than in the deadline check above, because recv_timeout == the
			// remaining budget, so the socket read times out right at the deadline.
			// When the socket is still alive, treat it as a clean query timeout: cancel
			// the server-side statement with ATTENTION and keep the connection reusable,
			// instead of reporting a hard "Failed to receive TDS packet" and dropping the
			// connection (#90/#145).
			if (options.on_wait && socket->IsConnected() &&
				!(has_timeout && std::chrono::steady_clock::now() >= deadline)) {
				continue;  // a slice of the wait
			}
			if (has_timeout && socket->IsConnected()) {
				FailUnfinished(result, "Query timeout");
				SIMPLE_QUERY_DEBUG(1, "Run: query TIMEOUT after %dms", timeout_ms);
				Cancel(connection);
				return;
			}
			FailUnfinished(result, "Failed to receive TDS packet: " + socket->GetLastError());
			// Mark connection as disconnected since we can't trust it after a receive error
			connection.TransitionState(tds::ConnectionState::Executing, tds::ConnectionState::Disconnected);
			return;
		}

		bool is_eom = packet.IsEndOfMessage();

		// Feed packet payload to parser (without header) -- unless the parser is
		// already in Error. Feed() only appends; the buffer is compacted from
		// ConsumeBytes(), which a parser that has stopped consuming never calls,
		// so the drain to EOM below would otherwise hold the whole remaining
		// response in memory for nothing. The packets are still READ: that is
		// what leaves the socket clean for the next statement.
		const auto &payload = packet.GetPayload();
		received += payload.size();
		if (!payload.empty() && parser.GetState() != tds::ParserState::Error) {
			unparsed += payload.size();
			parser.Feed(payload);
		}

		// Parse tokens
		tds::ParsedTokenType token;
		while ((token = NextToken(parser)) != tds::ParsedTokenType::NeedMoreData) {
			unparsed = 0;
			switch (token) {
			case tds::ParsedTokenType::ColMetadata:
				if (options.count_only) {
					break;
				}
				// Store column metadata
				columns = parser.GetColumnMetadata();
				held += HeldBytes(columns);
				result.result_sets.push_back(columns);
				result.column_names.clear();
				for (const auto &col : columns) {
					result.column_names.push_back(col.name);
				}
				break;

			case tds::ParsedTokenType::Row: {
				if (options.count_only) {
					break;
				}
				// Get row data from parser
				const tds::RowData &row = parser.GetRow();

				// Convert values to strings
				std::vector<std::string> row_values;
				row_values.reserve(row.values.size());

				for (size_t i = 0; i < row.values.size(); i++) {
					if (i < row.null_mask.size() && row.null_mask[i]) {
						// NULL value
						row_values.push_back("");
					} else if (i < columns.size()) {
						// Convert to string based on column type
						row_values.push_back(ConvertValueToString(row.values[i], columns[i]));
					} else {
						row_values.push_back("");
					}
				}

				if (!options.on_row) {
					held += HeldBytes(row_values);
					result.rows.push_back(std::move(row_values));
					break;
				}
				// Call callback
				if (!options.on_row(result.result_sets.empty() ? 0 : result.result_sets.size() - 1, row_values)) {
					// Callback requested stop - cancel query
					Cancel(connection);
					return;
				}
				break;
			}

			case tds::ParsedTokenType::Done: {
				const tds::DoneToken &done_token = parser.GetDone();
				// Capture rows_affected from DONE token (for DML operations)
				if (done_token.HasRowCount()) {
					result.rows_affected = static_cast<int64_t>(done_token.row_count);
					SIMPLE_QUERY_DEBUG(2, "Run: DONE token rows_affected=%lld", (long long)result.rows_affected);
				}
				if (done_token.IsFinal()) {
					done = true;
					// Transition connection back to Idle
					connection.TransitionState(tds::ConnectionState::Executing, tds::ConnectionState::Idle);
				}
				break;
			}

			case tds::ParsedTokenType::Error: {
				const tds::TdsError &error = parser.GetError();
				if (result.success) {
					// The first error is the cause; the server's later ones follow
					// from it (sp_describe_first_result_set's 11529 "see previous
					// error" after the 208 naming the missing object, spec 079 E2).
					result.error_number = error.number;
					result.error_message = error.message;
				}
				result.success = false;
				// Continue reading to drain the response
				break;
			}

			case tds::ParsedTokenType::Info:
				if (options.on_info) {
					options.on_info(parser.GetInfo());
				}
				break;

			default:
				// Skip other tokens (EnvChange, etc.)
				break;
			}
		}

		// A parser in the Error state answers NeedMoreData forever, so the loop
		// above has exited and will exit at once for every later packet. Until
		// issue #323 that was indistinguishable from "waiting for the next
		// packet": the code below forced done and RETURNED SUCCESS, with every
		// token after the desync dropped -- later result sets, later row counts,
		// and a SQL Server ERROR token following a stored-procedure call, which
		// is exactly the one a caller most needs. Record it as the failure it is.
		// The drain to EOM still happens below, on purpose: that is what leaves
		// the socket clean for the next statement on this connection, so the
		// connection can go back to Idle rather than be discarded. A SQL Server
		// error already recorded keeps precedence -- it says more than this does.
		if (parser.GetState() == tds::ParserState::Error && result.success) {
			result.success = false;
			result.error_number = 0;
			result.error_message = "TDS parse error: " + parser.GetParseError();
			SIMPLE_QUERY_DEBUG(1, "Run: %s", result.error_message.c_str());
		}

		// Spec 103 D15: a server that goes on without end must not take the memory with it, nor, for a control
		// statement, the time. A row in DuckDB's memory is bounded by memory_limit instead: a value may be 2 GB.
		// Not cancelled: the drain would read on.
		const bool too_long = received > options.answer_max;
		if (!done && (too_long || (!options.memory && held + unparsed > tds::TDS_HELD_ANSWER_MAX))) {
			FailUnfinished(result, "The server's answer is longer than " +
									   std::to_string(too_long ? options.answer_max : tds::TDS_HELD_ANSWER_MAX) +
									   " bytes");
			connection.TransitionState(tds::ConnectionState::Executing, tds::ConnectionState::Disconnected);
			return;
		}

		// If EOM was set and we're not done, there's no more data coming
		// This handles the case where the parser needs more data but EOM indicates complete response
		if (is_eom && !done) {
			// Force done - the server has sent all data it's going to send
			done = true;
			connection.TransitionState(tds::ConnectionState::Executing, tds::ConnectionState::Idle);
		}
	}
}

}  // namespace duckdb
