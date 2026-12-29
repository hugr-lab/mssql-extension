//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_json.hpp
//
// The few flat fields read from a token endpoint's answer. Not a JSON parser:
// the first "key" in the text, its value as it stands (escapes are kept).
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>

namespace duckdb {
namespace mssql {
namespace azure {

//! A string field's value, or "" when there is none.
std::string JsonStringField(const std::string &json, const std::string &key);

//! A whole number, written as a number or as a string of digits (the managed
//! identity endpoints send strings, Azure AD numbers); 0 when there is none.
int64_t JsonIntField(const std::string &json, const std::string &key);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
