//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_identity_hosts.hpp
//
// Spec 096 § D1: the hosts a managed identity's request may go to over plain
// HTTP. The request carries a header that is worth a token, so the address is
// checked before a socket is opened, and no DNS answer decides it.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace azure {

//! mssql_azure_identity_hosts' default: Container Apps and Functions on Windows
//! give a loopback endpoint, App Service and Functions on Linux a link-local one
//! that changes from one start to the next (measured/M5.md).
constexpr const char *DEFAULT_IDENTITY_HOSTS = "localhost, 169.254.0.0/16";

class IdentityHosts {
public:
	//! A list with commas: `localhost` (the name, 127.0.0.0/8 and ::1), IPv4
	//! addresses and IPv4 subnets. False with `error` for anything else; an
	//! empty list allows nothing.
	static bool Parse(const std::string &text, IdentityHosts &hosts, std::string &error);
	//! What the VM's metadata service may be: 169.254.169.254, or loopback.
	static const IdentityHosts &VirtualMachine();

	//! This machine: what Azure Arc's agent listens on, whatever the setting allows.
	static const IdentityHosts &Loopback();

	//! Whether a request may be sent to this address. An address, never a name:
	//! `localhost` is not one, its caller dials 127.0.0.1 and ::1.
	bool AllowsAddress(const std::string &address) const;
	//! The same for a URL's host, where `localhost` may stand.
	bool AllowsHost(const std::string &host) const;

private:
	struct Subnet {
		uint32_t address;
		uint32_t mask;
	};
	bool loopback_ = false;
	std::vector<Subnet> subnets_;
};

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
