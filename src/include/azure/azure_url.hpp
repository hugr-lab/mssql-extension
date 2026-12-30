//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_url.hpp
//
// Spec 096: the URLs a platform hands a process in its environment, and text of
// theirs in a message. DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include <string>

namespace duckdb {
namespace mssql {
namespace azure {

//! No space, no control character and nothing outside ASCII.
bool IsVisibleAscii(const std::string &text);

//! Text of a service's or of the environment's for a message: cut at a length, and what is not printable ASCII as '?'.
std::string ForMessage(std::string text);

//! <scheme><host>[:port][/path], `scheme` ("http://", "https://") in lower case; an IPv6 host in brackets, given
//! back without them. No query, no fragment, and nothing but visible ASCII. Whether the host may be asked is the
//! caller's to check.
bool ParseUrl(const std::string &value, const std::string &scheme, int default_port, std::string &host, int &port,
			  std::string &path);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
