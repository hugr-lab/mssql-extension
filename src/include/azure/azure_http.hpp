//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_http.hpp
//
// HTTP client wrapper using DuckDB's bundled cpp-httplib with OpenSSL
//===----------------------------------------------------------------------===//

#pragma once

#include <chrono>
#include <map>
#include <string>

namespace duckdb {
namespace mssql {
namespace azure {

//! Result of an HTTP request
struct HttpResponse {
	int status;
	std::string body;
	std::string error;	//! Non-empty on network/connection failure

	bool Success() const {
		return error.empty() && status >= 200 && status < 300;
	}
};

//! Spec 096 § D1: a request is given a deadline, not a timeout. What is left of
//! it bounds each phase (connect, write, read); none left and the request is
//! not sent. The device code's calls, which the token's budget does not bound,
//! pass now + HTTP_FIXED_TIMEOUT_SECONDS, today's fixed 30 s per call.
constexpr int HTTP_FIXED_TIMEOUT_SECONDS = 30;
std::chrono::steady_clock::time_point HttpFixedDeadline();

//! POST with form-encoded parameters (auto URL-encodes values)
HttpResponse HttpPost(const std::string &host, const std::string &path,
					  const std::map<std::string, std::string> &params, std::chrono::steady_clock::time_point deadline);

//! POST with raw body string
HttpResponse HttpPost(const std::string &host, const std::string &path, const std::string &body,
					  const std::string &content_type, std::chrono::steady_clock::time_point deadline);

//! URL-encode a single string value
std::string UrlEncode(const std::string &value);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
