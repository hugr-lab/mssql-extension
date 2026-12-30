//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_json.cpp
//===----------------------------------------------------------------------===//

#include "azure/azure_json.hpp"

#include <cstring>

namespace duckdb {
namespace mssql {
namespace azure {

//! Where the value of `key` begins, spaces skipped, or npos.
static size_t ValueStart(const std::string &json, const std::string &key) {
	const std::string quoted = "\"" + key + "\"";
	const size_t key_pos = json.find(quoted);
	if (key_pos == std::string::npos) {
		return std::string::npos;
	}
	const size_t colon = json.find_first_not_of(" \t\r\n", key_pos + quoted.size());
	if (colon == std::string::npos || json[colon] != ':') {
		return std::string::npos;
	}
	return json.find_first_not_of(" \t\r\n", colon + 1);
}

std::string JsonStringField(const std::string &json, const std::string &key) {
	const size_t start = ValueStart(json, key);
	if (start == std::string::npos || json[start] != '"') {
		return "";
	}
	size_t end = start + 1;
	while (end < json.size() && json[end] != '"') {
		end += json[end] == '\\' ? 2 : 1;
	}
	if (end >= json.size()) {
		return "";
	}
	return json.substr(start + 1, end - start - 1);
}

int64_t JsonIntField(const std::string &json, const std::string &key) {
	size_t pos = ValueStart(json, key);
	if (pos == std::string::npos) {
		return 0;
	}
	const bool quoted = json[pos] == '"';
	if (quoted) {
		pos++;
	}
	int64_t value = 0;
	// 15 digits: past any time in seconds, and no overflow
	for (int digits = 0; pos < json.size() && json[pos] >= '0' && json[pos] <= '9'; digits++, pos++) {
		if (digits < 15) {
			value = value * 10 + (json[pos] - '0');
		}
	}
	// "12abc" is no number, and neither is one cut short
	const char *const ends = quoted ? "\"" : ",} \t\r\n";
	return pos < json.size() && std::strchr(ends, json[pos]) && json[pos] != '\0' ? value : 0;
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
