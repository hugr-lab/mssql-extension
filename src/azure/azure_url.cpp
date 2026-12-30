//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_url.cpp
//===----------------------------------------------------------------------===//

#include "azure/azure_url.hpp"

namespace duckdb {
namespace mssql {
namespace azure {

static constexpr size_t LONGEST_DESCRIPTION = 500;

bool IsVisibleAscii(const std::string &text) {
	for (char c : text) {
		if (c <= 0x20 || c > 0x7e) {
			return false;
		}
	}
	return true;
}

std::string ForMessage(std::string text) {
	if (text.size() > LONGEST_DESCRIPTION) {
		text.resize(LONGEST_DESCRIPTION);
	}
	for (char &c : text) {
		if (c < 0x20 || c > 0x7e) {
			c = '?';
		}
	}
	return text;
}

bool ParseUrl(const std::string &value, const std::string &scheme, int default_port, std::string &host, int &port,
			  std::string &path) {
	if (value.compare(0, scheme.size(), scheme) != 0 || !IsVisibleAscii(value) ||
		value.find_first_of("?#") != std::string::npos) {
		return false;
	}
	std::string rest = value.substr(scheme.size());
	const size_t slash = rest.find('/');
	path = slash == std::string::npos ? "" : rest.substr(slash);
	rest = rest.substr(0, slash);
	std::string port_text;
	bool has_port = false;
	if (!rest.empty() && rest[0] == '[') {
		const size_t close = rest.find(']');
		if (close == std::string::npos) {
			return false;
		}
		host = rest.substr(1, close - 1);
		rest = rest.substr(close + 1);
		if (host.find(':') == std::string::npos || (!rest.empty() && rest[0] != ':')) {
			return false;
		}
		has_port = !rest.empty();
		port_text = has_port ? rest.substr(1) : "";
	} else {
		const size_t colon = rest.find(':');
		has_port = colon != std::string::npos;
		host = rest.substr(0, colon);
		port_text = has_port ? rest.substr(colon + 1) : "";
	}
	port = default_port;
	if (has_port) {
		if (port_text.empty() || port_text.size() > 5 ||
			port_text.find_first_not_of("0123456789") != std::string::npos) {
			return false;
		}
		port = std::stoi(port_text);
		if (port < 1 || port > 65535) {
			return false;
		}
	}
	return !host.empty();
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
