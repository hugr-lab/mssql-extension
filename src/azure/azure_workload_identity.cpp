//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_workload_identity.cpp
//===----------------------------------------------------------------------===//

#include "azure/azure_workload_identity.hpp"
#include "azure/azure_token.hpp"
#include "azure/azure_url.hpp"

#include <cerrno>
#include <fstream>
#include <system_error>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace duckdb {
namespace mssql {
namespace azure {

static std::string Variable(const Environment &environment, const char *name) {
	std::string value;
	return environment.Get(name, value) ? value : std::string();
}

bool HasFederatedToken(const Environment &environment) {
	return !Variable(environment, "AZURE_FEDERATED_TOKEN_FILE").empty();
}

static bool ReadTokenFile(const std::string &path, std::string &token, std::string &error) {
	const std::string whose = "the federated token file '" + ForMessage(path) + "' (AZURE_FEDERATED_TOKEN_FILE) ";
#ifndef _WIN32
	// The projected token is a link to a file; opening a pipe nobody writes to would wait for ever.
	struct stat info;
	if (stat(path.c_str(), &info) == 0 && !S_ISREG(info.st_mode)) {
		error = whose + "is not a file";
		return false;
	}
#endif
	errno = 0;
	std::ifstream file(path, std::ios::binary);
	if (!file) {
		const int reason = errno;
		error = whose + "cannot be opened" + (reason ? ": " + std::generic_category().message(reason) : "");
		return false;
	}
	token.resize(FEDERATED_TOKEN_MAX_BYTES + 1);
	file.read(&token[0], static_cast<std::streamsize>(token.size()));
	if (file.bad()) {
		error = whose + "cannot be read";
		return false;
	}
	token.resize(static_cast<size_t>(file.gcount()));
	if (token.size() > FEDERATED_TOKEN_MAX_BYTES) {
		error = whose + "is larger than 16 KiB: not a token";
		return false;
	}
	const size_t start = token.find_first_not_of(" \t\r\n");
	if (start == std::string::npos) {
		error = whose + "is empty";
		return false;
	}
	token = token.substr(start, token.find_last_not_of(" \t\r\n") - start + 1);
	return true;
}

//! AZURE_AUTHORITY_HOST: https, a host and a port at most.
static bool ParseAuthority(const std::string &value, std::string &authority) {
	std::string host, path;
	int port;
	// An IPv6 literal is not HttpPost's to take, and `user@host` is no host.
	if (!ParseUrl(value, "https://", 443, host, port, path) || (!path.empty() && path != "/") ||
		host.find_first_of(":@") != std::string::npos) {
		return false;
	}
	authority = port == 443 ? host : host + ":" + std::to_string(port);
	return true;
}

bool BuildFederatedTokenRequest(const Environment &environment, const std::string &tenant_id,
								FederatedTokenRequest &request, std::string &error) {
	const std::string tenant = tenant_id.empty() ? Variable(environment, "AZURE_TENANT_ID") : tenant_id;
	const std::string client_id = Variable(environment, "AZURE_CLIENT_ID");
	if (tenant.empty() || client_id.empty()) {
		error = std::string("AZURE_FEDERATED_TOKEN_FILE is set and ") +
				(!tenant.empty()	  ? "AZURE_CLIENT_ID is"
				 : !client_id.empty() ? "AZURE_TENANT_ID is"
									  : "AZURE_TENANT_ID and AZURE_CLIENT_ID are") +
				" not: a pod with a workload identity has all three";
		return false;
	}
	// It becomes a part of the request's path: a GUID or a domain name.
	if (tenant[0] == '.' ||
		tenant.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._") !=
			std::string::npos) {
		error = "the tenant '" + ForMessage(tenant) + "' is neither an id nor a domain name";
		return false;
	}
	request.host = AZURE_AD_BASE_URL;
	const std::string authority = Variable(environment, "AZURE_AUTHORITY_HOST");
	if (!authority.empty() && !ParseAuthority(authority, request.host)) {
		error =
			"AZURE_AUTHORITY_HOST is not usable: it must be https:// with a host and a port at most, as "
			"https://login.microsoftonline.com/";
		return false;
	}
	// The pod's token goes to no one else, who could sign in with it; and a sovereign cloud's authority gives no token
	// for AZURE_SQL_SCOPE, the public cloud's. 127.0.0.1 is the tests' server.
	if (request.host != AZURE_AD_BASE_URL && request.host.compare(0, 10, "127.0.0.1:") != 0) {
		error = "AZURE_AUTHORITY_HOST names '" + ForMessage(request.host) + "'; only " + AZURE_AD_BASE_URL +
				", the public Azure cloud's, is supported";
		return false;
	}
	request.path = "/" + tenant + "/oauth2/v2.0/token";
	request.params.clear();
	request.params["grant_type"] = "client_credentials";
	request.params["client_id"] = client_id;
	request.params["scope"] = AZURE_SQL_SCOPE;
	request.params["client_assertion_type"] = "urn:ietf:params:oauth:client-assertion-type:jwt-bearer";
	return ReadTokenFile(Variable(environment, "AZURE_FEDERATED_TOKEN_FILE"), request.params["client_assertion"],
						 error);
}

std::string FederatedRefusalHint(const Environment &environment, const std::string &refusal) {
	if (!Variable(environment, "AZURE_KUBERNETES_TOKEN_PROXY").empty()) {
		return "this pod's cluster uses identity bindings (AZURE_KUBERNETES_TOKEN_PROXY is set), which are not "
			   "supported";
	}
	if (refusal.find("AADSTS70025") != std::string::npos) {
		return "the identity AZURE_CLIENT_ID names has no federated credential, or there is no such identity";
	}
	return "";
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
