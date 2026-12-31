//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_http.hpp
//
// HTTP client wrapper using DuckDB's bundled cpp-httplib with OpenSSL
//===----------------------------------------------------------------------===//

#pragma once

#include "azure/azure_identity_hosts.hpp"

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
	std::string error;				 //! Non-empty on network/connection failure
	std::string retry_after;		 //! HttpGet: the Retry-After header, or ""
	std::string challenge;			 //! HttpGet: the WWW-Authenticate header, or ""
	bool too_large = false;			 //! HttpGet: the answer was past the cap and was not read; error says so
	bool not_connected = false;		 //! HttpGet: no connection was made, so nothing was sent; error says why
	bool wrong_certificate = false;	 //! HttpPinnedGet: another certificate, so nothing was sent; error says so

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

//! GET over plain HTTP, for a managed identity's endpoint (spec 096 § D1). `address`
//! is an IP literal `allowed` takes, else the request is refused before a socket is
//! opened: no name, whose address a DNS answer would decide. `path` with its query,
//! already encoded. Never through a proxy, never follows a redirect. One request:
//! the retries are the caller's. `connect_limit`, when above 0, cuts the wait for the
//! connection alone, shorter than the deadline.
HttpResponse HttpGet(const std::string &address, int port, const std::string &path,
					 const std::map<std::string, std::string> &headers, const IdentityHosts &allowed,
					 std::chrono::steady_clock::time_point deadline,
					 std::chrono::milliseconds connect_limit = std::chrono::milliseconds(0));

//! The same as a POST of `form`, already encoded: Cloud Shell's (§ D1).
HttpResponse HttpPlainPost(const std::string &address, int port, const std::string &path, const std::string &form,
						   const std::map<std::string, std::string> &headers, const IdentityHosts &allowed,
						   std::chrono::steady_clock::time_point deadline);

//! GET over HTTPS from the server whose certificate has the SHA-1 fingerprint `thumbprint`, 40 hex digits in either
//! case: Service Fabric's (§ D1). That replaces the checks of the chain and of the name, which its certificate cannot
//! pass, and is made before the request is sent. A `thumbprint` of another form is an error, and nothing is dialled.
//! Otherwise as HttpGet, but `host` may be any.
HttpResponse HttpPinnedGet(const std::string &host, int port, const std::string &path,
						   const std::map<std::string, std::string> &headers, const std::string &thumbprint,
						   std::chrono::steady_clock::time_point deadline);

//! URL-encode a single string value
std::string UrlEncode(const std::string &value);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
