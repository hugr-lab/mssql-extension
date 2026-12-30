//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// auth_strategy_factory.hpp
//
// Factory for creating authentication strategies
// Spec 031: Connection & FEDAUTH Refactoring - US7
//===----------------------------------------------------------------------===//

#pragma once

#include "tds/auth/auth_strategy.hpp"
#include "tds/auth/manual_token_strategy.hpp"
#include "tds/auth/sql_auth_strategy.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>

namespace duckdb {

// Forward declarations
struct MSSQLConnectionInfo;

namespace tds {

//===----------------------------------------------------------------------===//
// AuthStrategyFactory - Creates appropriate auth strategy based on connection
//===----------------------------------------------------------------------===//

// The host an SPN is made of (issue #259, spec 103 D11).
//
// Active Directory registers SQL Server SPNs against the FQDN, so a connection
// made by IP -- Server=10.1.2.3,1433 -- yields "MSSQLSvc/10.1.2.3:1433", which
// matches nothing and fails with a KDC "server not found in Kerberos database"
// that says nothing about the address form being the problem. An IP literal is
// therefore looked up in reverse DNS -- and the name found there is taken only
// if it resolves back to the address: whoever may write the PTR record of an
// address may put any name there, and the name picks the service a ticket is
// asked for. (A spoofer on the path forges both answers; this does not stop it.)
//
// One per catalog: what it learned is the ATTACH's, not the process's. Shared by
// the pool's connection factory across threads. The diagnostic functions use one
// of their own for each call, so they report DNS as it is now.
class SpnHostResolver {
public:
	// `warn` gets the message of an address whose PTR name does not lead back to
	// it, once for as long as that answer is held.
	explicit SpnHostResolver(std::function<void(const std::string &)> warn = nullptr) : warn_(std::move(warn)) {}
	virtual ~SpnHostResolver() = default;

	// `host` unchanged when it is a name (the overwhelmingly common case; no
	// lookup). For an IP literal: its confirmed PTR name; the literal itself,
	// with a warning, when the PTR name does not resolve back to it; empty when
	// it has no PTR record, which the caller turns into an error naming the fix.
	std::string Resolve(const std::string &host);

protected:
	enum class Lookup : uint8_t {
		Yes,	 // a PTR name was found / the name has the address
		No,		 // DNS answered: no such record / the name has other addresses or none
		Unknown	 // no answer this time (a resolver that is down): not held
	};
	// The two DNS questions, virtual for the tests' stub. `ip` is an IP literal.
	virtual Lookup ReverseName(const std::string &ip, std::string &name);
	virtual Lookup NameHasAddress(const std::string &name, const std::string &ip);

private:
	std::function<void(const std::string &)> warn_;
	std::mutex mutex_;
	std::map<std::string, std::string> held_;  // IP literal -> what Resolve answers
};

// The canonical default SPN, "MSSQLSvc/<fqdn>:<port>", with `host` run through
// `hosts` first. Throws when `host` is an IP literal with no PTR record,
// because a silently-unmatchable SPN is worse than a clear refusal.
//
// Shared deliberately: mssql_kerberos_auth_test / mssql_winsspi_auth_test are
// the tools users are pointed at when a Kerberos login fails, and each used to
// carry its own copy of this formatting. A diagnostic that reports a different
// SPN than the connection would actually request sends the reader in the wrong
// direction -- exactly the situation issue #259 is about.
std::string DeriveDefaultSpn(const std::string &host, uint16_t port, SpnHostResolver &hosts);

// Non-throwing form for the diagnostic functions, whose contract is to RETURN a
// status string rather than abort the query -- an unresolvable IP is exactly
// what a user runs them to diagnose. Returns false and fills `error` with the
// explanation; the caller decides how to prefix it.
bool TryDeriveDefaultSpn(const std::string &host, uint16_t port, SpnHostResolver &hosts, std::string &spn,
						 std::string &error);

class AuthStrategyFactory {
public:
	// Create strategy from connection info. An Azure secret is refused here:
	// its token is acquired by the catalog's pool factory (spec 096 PR 0).
	// `hosts` derives the SPN of an integrated login, unless one was given.
	static AuthStrategyPtr Create(const MSSQLConnectionInfo &conn_info, SpnHostResolver &hosts);

	// Create SQL Server auth strategy directly
	// `app_name` is the resolved LOGIN7 program_name (spec 047 FR-014; pass
	// `ResolveAppName(info)` from the caller, or "" for the default).
	static AuthStrategyPtr CreateSqlAuth(const std::string &username, const std::string &password,
										 const std::string &database, bool use_encrypt = true,
										 const std::string &app_name = "");

	// Create manual token strategy from pre-provided JWT (Spec 032)
	// Token is validated for format and audience at creation time
	static AuthStrategyPtr CreateManualToken(const std::string &access_token, const std::string &database,
											 const std::string &app_name = "");
};

}  // namespace tds
}  // namespace duckdb
