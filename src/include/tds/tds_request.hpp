#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace duckdb {
namespace tds {

//! What one request to the server carries (spec 083): T-SQL text sent as a
//! SQL_BATCH, or the body of an RPC request -- a procedure call such as
//! sp_executesql with its parameters bound, without ALL_HEADERS. Implicit from
//! text, so every caller that sends a batch is unchanged.
struct Request {
	//! The batch text; for an RPC, the call written out as T-SQL, for logs and
	//! error messages only (it is not sent).
	std::string sql;
	//! RPCReqBatch: proc id or name, option flags, parameters. Empty for a batch.
	std::vector<uint8_t> rpc_body;
	//! Spec 094 P1: the same call with its float32 vector(n) parameters as VECTORTYPE (0xF5), their bytes. A session
	//! sends it only when the server acknowledged VECTORSUPPORT (TdsConnection::ExecuteRequest); `rpc_body` sends them
	//! as their JSON text, which the server converts to the declared type. Empty when there is no such parameter.
	std::vector<uint8_t> rpc_body_vector;

	Request() = default;
	Request(std::string sql_p) : sql(std::move(sql_p)) {}  // NOLINT: implicit by design
	Request(const char *sql_p) : sql(sql_p) {}			   // NOLINT: implicit by design

	static Request Rpc(std::vector<uint8_t> body, std::string description) {
		Request request(std::move(description));
		request.rpc_body = std::move(body);
		return request;
	}

	bool IsRpc() const {
		return !rpc_body.empty();
	}

	//! The RPC body a session sends, given the VECTORSUPPORT version its server acknowledged (0: none):
	//! `rpc_body_vector` where there is one and the feature was granted, else `rpc_body`; nullptr for a batch.
	const std::vector<uint8_t> *BodyFor(uint8_t vector_support_version) const {
		if (!rpc_body_vector.empty() && vector_support_version > 0) {
			return &rpc_body_vector;
		}
		return IsRpc() ? &rpc_body : nullptr;
	}

	bool operator==(const Request &other) const {
		return sql == other.sql && rpc_body == other.rpc_body && rpc_body_vector == other.rpc_body_vector;
	}
};

}  // namespace tds
}  // namespace duckdb
