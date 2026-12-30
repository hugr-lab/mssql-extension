//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// auth_strategy_factory.cpp
//
// Factory for creating authentication strategies
// Spec 031: Connection & FEDAUTH Refactoring - US7
//===----------------------------------------------------------------------===//

// Winsock MUST be included before anything that can reach <windows.h>.
//
// windows.h pulls in <winsock.h> -- Winsock 1.1 -- unless WIN32_LEAN_AND_MEAN
// is already defined, and tds/auth/winsspi_authenticator.hpp (included below
// whenever MSSQL_ENABLE_SSPI is set, i.e. every Windows build) includes
// windows.h without it. A <winsock2.h> arriving afterwards then redefines
// sockaddr, fd_set, timeval, WSAData and a dozen more -- around 40 C2011s,
// which is exactly how this file first broke the MSVC build.
//
// Including winsock2.h first also defines _WINSOCKAPI_, so the later
// windows.h skips winsock.h entirely. Same ordering tds_socket.cpp uses.
// Fenced because clang-format's SortIncludes would happily undo it.
// clang-format off
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
// clang-format on

#include "tds/auth/auth_strategy_factory.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/string_util.hpp"
#include "mssql_storage.hpp"
#include "tds/auth/integrated_auth_strategy.hpp"

#if defined(MSSQL_ENABLE_KRB5)
#include "tds/auth/krb5_authenticator.hpp"
#endif

#if defined(MSSQL_ENABLE_SSPI)
#include "tds/auth/winsspi_authenticator.hpp"
#endif

#include <cstring>
#include <mutex>
#include <string>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace duckdb {
namespace tds {

namespace {

// Spec 042 R2: derive the SPN. SQL Server SPNs in AD are registered in the
// canonical form "MSSQLSvc/<fqdn>:<port>" (or ":<instance>" for named
// instances). Passing the port-less hostbased-service form to GSSAPI -- as
// the previous implementation did -- silently strips the port and fails on
// any KDC that registered only the port-suffixed variant (which includes the
// bundled test KDC and any non-default-port production deployment).
//
// We therefore route through Krb5Authenticator in the "principal-name" form
// (slash + colon + port) whenever we know the port, and fall back to the
// hostbased-service form only when the user explicitly omitted port info.
// The authenticator's gss_import_name call picks the name type based on
// whether the SPN contains a '/' (see krb5_authenticator.cpp).
//
// service_principal_name (if supplied) is honored verbatim -- the user knows
// their AD registration. We accept all three syntaxes:
//   "MSSQLSvc/host:1433"           -> used verbatim, principal-name type
//   "MSSQLSvc/host:1433@REALM"     -> realm trimmed, principal-name type
//   "MSSQLSvc@host"                -> used verbatim, hostbased-service type
static std::string DeriveSpn(const MSSQLConnectionInfo &info, SpnHostResolver &hosts) {
	if (!info.service_principal_name.empty()) {
		const std::string &spn = info.service_principal_name;
		auto slash = spn.find('/');
		auto at = spn.find('@');
		if (slash != std::string::npos) {
			// Canonical slash form. If it ends in @REALM, strip the realm --
			// gss_import_name with GSS_KRB5_NT_PRINCIPAL_NAME does its own
			// realm lookup (and double-realm causes KRB5_PARSE_MALFORMED on
			// some MIT versions).
			if (at != std::string::npos && at > slash) {
				return spn.substr(0, at);
			}
			return spn;
		}
		// Hostbased form (@) -- pass through unchanged.
		return spn;
	}
	// No override: the canonical "MSSQLSvc/<fqdn>:<port>" form, shared with the
	// diagnostic functions so they cannot disagree about it (issue #259).
	return DeriveDefaultSpn(info.host, info.port, hosts);
}

}  // namespace

#if defined(_WIN32)
// getaddrinfo and getnameinfo are Winsock calls and need WSAStartup first.
// TdsSocket does that inside Connect(), which has NOT run when
// mssql_winsspi_auth_test() is the first thing a process does -- resolution
// would then fail with WSANOTINITIALISED, and the
// address be treated as a name, which is the unmatchable SPN issue #259 is
// about. So this path initialises Winsock itself.
static std::once_flag spn_winsock_once;
static bool spn_winsock_ready = false;
static void EnsureWinsockForResolution() {
	WSADATA wsa_data;
	if (WSAStartup(MAKEWORD(2, 2), &wsa_data) == 0) {
		spn_winsock_ready = true;
		atexit([]() { WSACleanup(); });
	}
}
#endif

namespace {

//! An IP literal's address, an IPv4-mapped IPv6 one (::ffff:10.1.2.3) as the IPv4 address it is, so that it
//! compares equal to an A record.
struct IpAddress {
	int family = AF_UNSPEC;
	in_addr v4 = {};
	in6_addr v6 = {};

	void SetV6(const in6_addr &address) {
		static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
		if (std::memcmp(&address, mapped, sizeof(mapped)) == 0) {
			family = AF_INET;
			std::memcpy(&v4, reinterpret_cast<const uint8_t *>(&address) + sizeof(mapped), sizeof(v4));
			return;
		}
		family = AF_INET6;
		v6 = address;
	}

	//! False: neither IPv4 nor IPv6.
	bool Set(const addrinfo &entry) {
		if (entry.ai_family == AF_INET) {
			family = AF_INET;
			v4 = reinterpret_cast<const sockaddr_in *>(entry.ai_addr)->sin_addr;
			return true;
		}
		if (entry.ai_family == AF_INET6) {
			SetV6(reinterpret_cast<const sockaddr_in6 *>(entry.ai_addr)->sin6_addr);
			return true;
		}
		return false;
	}

	bool operator==(const IpAddress &other) const {
		if (family != other.family) {
			return false;
		}
		return family == AF_INET ? std::memcmp(&v4, &other.v4, sizeof(v4)) == 0
								 : std::memcmp(&v6, &other.v6, sizeof(v6)) == 0;
	}
};

//! False: not an address, so it is a name. getaddrinfo's own answer, as the dial and IsNumericAddress
//! (tds_socket.hpp) have it: 010.1.2.3 and 167838211 are dialled as addresses, so they are looked up as ones.
//!
//! There is deliberately NO "does this look like an address anyway" heuristic
//! here. One was tried, refusing any host made only of hex digits, dots and
//! colons -- which is every short hostname a Windows shop uses: db01, dc01,
//! ad01 all match, and integrated auth against them broke outright. The case it
//! guarded against (Winsock never started) is handled by the readiness gate in
//! SpnHostResolver::Resolve.
bool ParseIp(const std::string &host, IpAddress &ip) {
	addrinfo hints = {};
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_NUMERICHOST;
	addrinfo *found = nullptr;
	if (getaddrinfo(host.c_str(), nullptr, &hints, &found) != 0) {
		return false;
	}
	const bool is_ip = ip.Set(*found);
	freeaddrinfo(found);
	return is_ip;
}

//! Did a failed getnameinfo / getaddrinfo answer "there is no such record",
//! rather than fail to ask? It words the refusal and nothing more: macOS says
//! EAI_NONAME of a resolver it cannot reach too, so no refusal is held.
bool IsNoSuchRecord(int rc) {
#if defined(_WIN32)
	// The two calls document "nonzero on failure", the code from
	// WSAGetLastError. WSANO_DATA is "the name exists but has no record of this
	// type".
	(void)rc;
	const int wsa_err = WSAGetLastError();
	return wsa_err == WSAHOST_NOT_FOUND || wsa_err == WSANO_DATA;
#else
	// EAI_NODATA is deprecated/absent on some libcs, hence the guard.
#if defined(EAI_NODATA)
	if (rc == EAI_NODATA) {
		return true;
	}
#endif
	return rc == EAI_NONAME;
#endif
}

//! What a failed getnameinfo / getaddrinfo says for itself.
std::string LookupCause(int rc) {
#if defined(_WIN32)
	(void)rc;
	return "Windows socket error " + std::to_string(WSAGetLastError());
#else
	return gai_strerror(rc);
#endif
}

}  // namespace

SpnHostResolver::Lookup SpnHostResolver::ReverseName(const std::string &host, std::string &name, std::string &cause) {
	IpAddress ip;
	if (!ParseIp(host, ip)) {
		return Lookup::No;
	}
	sockaddr_in v4 = {};
	sockaddr_in6 v6 = {};
	const sockaddr *addr = nullptr;
	socklen_t addr_len = 0;
	if (ip.family == AF_INET) {
		v4.sin_family = AF_INET;
		v4.sin_addr = ip.v4;
		addr = reinterpret_cast<const sockaddr *>(&v4);
		addr_len = sizeof(v4);
	} else {
		v6.sin6_family = AF_INET6;
		v6.sin6_addr = ip.v6;
		addr = reinterpret_cast<const sockaddr *>(&v6);
		addr_len = sizeof(v6);
	}
	char fqdn[NI_MAXHOST] = {0};
	// NI_NAMEREQD: fail rather than hand back the numeric form, which is what
	// getnameinfo does by default and would silently reproduce issue #259.
	const int rc = getnameinfo(addr, addr_len, fqdn, sizeof(fqdn), nullptr, 0, NI_NAMEREQD);
	if (rc != 0) {
		if (IsNoSuchRecord(rc)) {
			return Lookup::No;
		}
		cause = LookupCause(rc);
		return Lookup::Unknown;
	}
	name = fqdn;
	// A trailing dot is legal in DNS and not wanted in an SPN.
	if (!name.empty() && name.back() == '.') {
		name.pop_back();
	}
	return name.empty() ? Lookup::No : Lookup::Yes;
}

SpnHostResolver::Lookup SpnHostResolver::NameHasAddress(const std::string &name, const std::string &host,
														std::string &cause) {
	IpAddress ip;
	if (!ParseIp(host, ip)) {
		return Lookup::No;
	}
	// The name itself, not one the resolver makes of it: a search list would confirm `sql01` by the address of
	// sql01.corp.example. So an answer counts only if the resolver says that this is the name it found; an alias
	// (CNAME) says another too, and is asked again with the trailing dot, which keeps the search list out. In this
	// order: a name of /etc/hosts alone is not found with the dot (glibc), and must not wait for a DNS that is down.
	addrinfo hints = {};
	hints.ai_family = ip.family;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_CANONNAME;
	Lookup result = Lookup::No;
	for (const bool absolute : {false, true}) {
		addrinfo *found = nullptr;
		const int rc = getaddrinfo((absolute ? name + "." : name).c_str(), nullptr, &hints, &found);
		if (rc != 0) {
			if (!IsNoSuchRecord(rc)) {
				cause = LookupCause(rc);
				result = Lookup::Unknown;
			}
			continue;
		}
		bool same = absolute || (found->ai_canonname && StringUtil::CIEquals(found->ai_canonname, name));
		bool has_address = false;
		for (const addrinfo *entry = found; entry && !has_address; entry = entry->ai_next) {
			IpAddress candidate;
			has_address = candidate.Set(*entry) && candidate == ip;
		}
		freeaddrinfo(found);
		if (same && has_address) {
			return Lookup::Yes;
		}
	}
	return result;
}

std::string SpnHostResolver::Resolve(const std::string &host, std::string &reason) {
	reason.clear();
	if (host.empty()) {
		return host;
	}
#if defined(_WIN32)
	std::call_once(spn_winsock_once, EnsureWinsockForResolution);
	if (!spn_winsock_ready) {
		// Without Winsock an address cannot be told from a name. Answering
		// empty would have DeriveDefaultSpn report every host -- plain names
		// too -- as "an IP address with no reverse DNS record". The host as
		// given: a name then behaves as always, and an IP gets the SPN of its
		// own address, academic anyway, since nothing opens a socket in this
		// state either.
		return host;
	}
#endif
	// Only IP literals need resolving. A name is already what AD registers
	// against, and looking it up would risk turning a working SPN into a
	// different one (a CNAME resolving to some other canonical name).
	IpAddress ip;
	if (!ParseIp(host, ip)) {
		return host;
	}

	// Held because this sits on the pool-refill path: a fresh strategy is built
	// per login, and the two lookups block. Only a confirmed name is held: a
	// refusal may be a resolver that is down -- routine while a container stack
	// is coming up, which is what lazy_validation is for --, and the next login
	// asks again.
	{
		std::lock_guard<std::mutex> guard(mutex_);
		auto it = held_.find(host);
		if (it != held_.end()) {
			return it->second;
		}
	}

	std::string name;
	std::string cause;
	Lookup outcome = ReverseName(host, name, cause);
	if (outcome == Lookup::No) {
		reason = "no reverse DNS record was found for it";
	} else if (outcome == Lookup::Unknown) {
		reason = "its reverse DNS lookup failed (" + cause + ")";
	} else {
		outcome = NameHasAddress(name, host, cause);
		if (outcome == Lookup::No) {
			reason = "its reverse DNS name '" + name + "' does not resolve back to it";
		} else if (outcome == Lookup::Unknown) {
			reason = "the lookup that would confirm its reverse DNS name '" + name + "' failed (" + cause + ")";
		}
	}
	if (outcome != Lookup::Yes) {
		return std::string();
	}
	std::lock_guard<std::mutex> guard(mutex_);
	held_[host] = name;
	return name;
}

std::string DeriveDefaultSpn(const std::string &host, uint16_t port, SpnHostResolver &hosts) {
	std::string reason;
	const std::string spn_host = hosts.Resolve(host, reason);
	if (spn_host.empty()) {
		if (host.empty()) {
			throw InvalidInputException("Cannot derive a Kerberos SPN: no host was supplied.");
		}
		throw InvalidInputException(
			"Cannot derive a Kerberos SPN from the IP address '%s': Active Directory registers SQL Server SPNs "
			"against the host's FQDN, and %s. Connect by name, correct the reverse DNS record, or pass the SPN "
			"explicitly: service_principal_name=MSSQLSvc/<fqdn>:%d",
			host, reason, port);
	}
	return std::string("MSSQLSvc/") + spn_host + ":" + std::to_string(port);
}

bool TryDeriveDefaultSpn(const std::string &host, uint16_t port, SpnHostResolver &hosts, std::string &spn,
						 std::string &error) {
	try {
		spn = DeriveDefaultSpn(host, port, hosts);
		return true;
	} catch (const std::exception &e) {
		error = ErrorData(e).RawMessage();
		return false;
	}
}

AuthStrategyPtr AuthStrategyFactory::Create(const MSSQLConnectionInfo &conn_info, SpnHostResolver &hosts) {
	// Spec 047 FR-014 / T065: single resolution point for LOGIN7 program_name.
	// 128-char clamp + default fallback inside ResolveAppName; the resolved
	// value is forwarded to every concrete strategy below so the wire format
	// is consistent across SQL / FEDAUTH / manual-token / integrated auth.
	std::string app_name = ResolveAppName(conn_info);

	// Spec 042: Integrated Authentication (Kerberos / SSPI) takes precedence
	// over the other paths only when explicitly requested.
	if (conn_info.auth_method == AuthMethod::KRB5) {
#if defined(MSSQL_ENABLE_KRB5)
		Krb5Config kc;
		kc.spn = DeriveSpn(conn_info, hosts);
		kc.configfile = conn_info.krb5_configfile;
		kc.keytabfile = conn_info.krb5_keytabfile;
		kc.credcachefile = conn_info.krb5_credcachefile;
		kc.realm = conn_info.krb5_realm;
		// raw_username / raw_password are populated for keytab-mode principal
		// (User Id is the AD principal) and for raw-credentials mode (Password
		// is the AD password). Raw mode is SECRET-ONLY: the validator in
		// mssql_storage.cpp rejects Password in any connection string for
		// integrated auth, so this path is only reachable when info came from
		// an MSSQL secret. Per spec 042 ultrareview bug_004 the goal is to
		// keep cleartext passwords out of connection-string logs.
		kc.raw_username = conn_info.user;
		kc.raw_password = conn_info.password;
		auto authn = std::make_shared<Krb5Authenticator>(std::move(kc));
		return std::make_shared<IntegratedAuthStrategy>(std::move(authn), conn_info.database, "IntegratedAuth(krb5)",
														conn_info.UsesTls(), app_name);
#else
		throw std::runtime_error(
			"MSSQL Error: This build of the mssql extension was compiled without Kerberos support. "
			"Rebuild with -DENABLE_KRB5=ON or use SQL authentication.");
#endif
	}
	if (conn_info.auth_method == AuthMethod::WINSSPI) {
#if defined(MSSQL_ENABLE_SSPI)
		WinSspiConfig wc;
		wc.spn = DeriveSpn(conn_info, hosts);
		auto authn = std::make_shared<WinSspiAuthenticator>(std::move(wc));
		return std::make_shared<IntegratedAuthStrategy>(std::move(authn), conn_info.database, "IntegratedAuth(winsspi)",
														conn_info.UsesTls(), app_name);
#else
		throw std::runtime_error(
			"MSSQL Error: Windows SSPI authentication requires a Windows build of the extension. "
			"On POSIX hosts, use 'authenticator=krb5' (or 'Trusted_Connection=yes' which auto-resolves "
			"to krb5 on POSIX) after running 'kinit'.");
#endif
	}

	// Priority for non-integrated paths: access_token > azure_secret > SQL auth (Spec 032)
	if (!conn_info.access_token.empty()) {
		// Manual token authentication (Spec 032)
		return CreateManualToken(conn_info.access_token, conn_info.database, app_name);
	} else if (conn_info.use_azure_auth) {
		// An Azure secret's token is acquired by the catalog's pool factory
		// (azure::CatalogToken::Get), never through a strategy built here. Spec 096
		// PR 0 removed the strategy this branch used to build: its one caller
		// (the integrated-auth routing hop in mssql_catalog.cpp) passes no
		// ClientContext, so it was never reached.
		throw std::runtime_error(
			"AuthStrategyFactory: Azure authentication is not built here; its token is acquired by "
			"the catalog's connection pool");
	} else {
		// SQL Server authentication
		return CreateSqlAuth(conn_info.user, conn_info.password, conn_info.database, conn_info.UsesTls(), app_name);
	}
}

AuthStrategyPtr AuthStrategyFactory::CreateSqlAuth(const std::string &username, const std::string &password,
												   const std::string &database, bool use_encrypt,
												   const std::string &app_name) {
	return std::make_shared<SqlServerAuthStrategy>(username, password, database, use_encrypt, app_name);
}

AuthStrategyPtr AuthStrategyFactory::CreateManualToken(const std::string &access_token, const std::string &database,
													   const std::string &app_name) {
	// Spec 032: Create ManualTokenAuthStrategy with pre-provided token
	// Token validation (JWT format, audience, expiration) is done in the constructor
	return std::make_shared<ManualTokenAuthStrategy>(access_token, database, app_name);
}

}  // namespace tds
}  // namespace duckdb
