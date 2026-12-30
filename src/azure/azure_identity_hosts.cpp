//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_identity_hosts.cpp
//
// Spec 096 § D1: the hosts a managed identity's request may go to.
//===----------------------------------------------------------------------===//

#include "azure/azure_identity_hosts.hpp"

namespace duckdb {
namespace mssql {
namespace azure {

//! A number of at most `digits` digits, no sign, no leading zero, up to `most`.
static bool ParseNumber(const std::string &text, size_t digits, uint32_t most, uint32_t &value) {
	if (text.empty() || text.size() > digits || (text.size() > 1 && text[0] == '0') ||
		text.find_first_not_of("0123456789") != std::string::npos) {
		return false;
	}
	value = static_cast<uint32_t>(std::stoul(text));
	return value <= most;
}

//! a.b.c.d, four plain decimal numbers: the short and octal forms a resolver may take are not.
static bool ParseAddress(const std::string &text, uint32_t &address) {
	address = 0;
	size_t start = 0;
	for (int part = 0; part < 4; part++) {
		const size_t dot = text.find('.', start);
		if ((dot == std::string::npos) != (part == 3)) {
			return false;
		}
		uint32_t value;
		if (!ParseNumber(text.substr(start, part == 3 ? dot : dot - start), 3, 255, value)) {
			return false;
		}
		address = (address << 8) | value;
		start = dot + 1;
	}
	return true;
}

bool IdentityHosts::Parse(const std::string &text, IdentityHosts &hosts, std::string &error) {
	hosts = IdentityHosts();
	if (text.find_first_not_of(" \t") == std::string::npos) {
		return true;
	}
	size_t start = 0;
	while (true) {
		const size_t comma = text.find(',', start);
		std::string item = text.substr(start, comma == std::string::npos ? comma : comma - start);
		const size_t first = item.find_first_not_of(" \t");
		item = first == std::string::npos ? "" : item.substr(first, item.find_last_not_of(" \t") - first + 1);
		if (item == "localhost") {
			hosts.loopback_ = true;
		} else {
			const size_t slash = item.find('/');
			Subnet subnet;
			uint32_t bits = 32;
			if (!ParseAddress(item.substr(0, slash), subnet.address) ||
				(slash != std::string::npos && !ParseNumber(item.substr(slash + 1), 2, 32, bits))) {
				error = "'" + item + "' is not localhost, an IPv4 address or an IPv4 subnet (169.254.0.0/16)";
				return false;
			}
			subnet.mask = bits == 0 ? 0 : UINT32_MAX << (32 - bits);
			if ((subnet.address & ~subnet.mask) != 0) {
				error =
					"'" + item + "' is not a subnet: its address has bits set past the first " + std::to_string(bits);
				return false;
			}
			hosts.subnets_.push_back(subnet);
		}
		if (comma == std::string::npos) {
			return true;
		}
		start = comma + 1;
	}
}

const IdentityHosts &IdentityHosts::VirtualMachine() {
	static const IdentityHosts HOSTS = []() {
		IdentityHosts hosts;
		std::string error;
		Parse("localhost, 169.254.169.254", hosts, error);
		return hosts;
	}();
	return HOSTS;
}

const IdentityHosts &IdentityHosts::Loopback() {
	static const IdentityHosts HOSTS = []() {
		IdentityHosts hosts;
		hosts.loopback_ = true;
		return hosts;
	}();
	return HOSTS;
}

bool IdentityHosts::AllowsAddress(const std::string &address) const {
	if (address == "::1") {
		return loopback_;
	}
	uint32_t value;
	if (!ParseAddress(address, value)) {
		return false;
	}
	if (loopback_ && (value >> 24) == 127) {
		return true;
	}
	for (const auto &subnet : subnets_) {
		if ((value & subnet.mask) == subnet.address) {
			return true;
		}
	}
	return false;
}

bool IdentityHosts::AllowsHost(const std::string &host) const {
	return host == "localhost" ? loopback_ : AllowsAddress(host);
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
