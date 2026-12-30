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
	std::string error;		  //! Non-empty on network/connection failure
	std::string retry_after;  //! HttpGet: the Retry-After header, or ""
	bool too_large = false;	  //! HttpGet: the answer was past the cap and was not read; error says so

	bool Success() const {
		return error.empty() && status >= 200 && status < 300;
	}
};

//! Spec 096 § D1: a request is given a deadline, not a timeout; none left and it
//! is not sent. The wait for the answer ends at the deadline, however slowly
//! the answer comes, and `error` then says "timed out". What can outlast it:
//! - the dial and the TLS handshake, each given what was left when the request
//!   was made, and both made once more when the peer closes the new connection;
//! - a peer that trickles its handshake or the inside of one TLS record;
//! - the DNS lookup, and on Windows the system's check of the certificate, which
//!   may ask the network whether it was revoked.
//! The device code's calls, which the token's budget does not bound, pass
//! now + HTTP_FIXED_TIMEOUT_SECONDS: 30 s a call.
//!
//! `host` is a name, or name:port (the tests' servers); 443 without one. Not an IPv6
//! literal: its last group would be taken for a port.
constexpr int HTTP_FIXED_TIMEOUT_SECONDS = 30;
std::chrono::steady_clock::time_point HttpFixedDeadline();

//! POST with form-encoded parameters (auto URL-encodes values)
HttpResponse HttpPost(const std::string &host, const std::string &path,
					  const std::map<std::string, std::string> &params, std::chrono::steady_clock::time_point deadline);

//! POST with raw body string
HttpResponse HttpPost(const std::string &host, const std::string &path, const std::string &body,
					  const std::string &content_type, std::chrono::steady_clock::time_point deadline);

//! Spec 096 § D1: whether a request may go to `host` over plain HTTP. A loopback
//! literal (127.0.0.0/8, ::1) or the VM's metadata service, 169.254.169.254: no
//! name, whose address a DNS answer would decide, and no other link-local host,
//! which off Azure can be a neighbour.
bool PlainHttpAllowed(const std::string &host);

//! GET over plain HTTP, for a managed identity's endpoint. `host` as
//! PlainHttpAllowed takes it, else it is refused before a socket is opened;
//! `path` with its query, already encoded. Never through a proxy, never follows
//! a redirect. One request: the retries are the caller's.
HttpResponse HttpGet(const std::string &host, int port, const std::string &path,
					 const std::map<std::string, std::string> &headers, std::chrono::steady_clock::time_point deadline);

//! URL-encode a single string value
std::string UrlEncode(const std::string &value);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
