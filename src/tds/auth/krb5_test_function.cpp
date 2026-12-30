//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// krb5_test_function.cpp
//
// mssql_kerberos_auth_test() scalar function -- exercises the POSIX
// Kerberos authentication path without actually connecting to SQL Server.
// Spec 042.
//===----------------------------------------------------------------------===//

#include "tds/auth/krb5_test_function.hpp"
#include "connection/mssql_settings.hpp"
#include "mssql_function_docs.hpp"
#include "tds/auth/auth_strategy_factory.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/common/vector_operations/generic_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "mssql_storage.hpp"

#include <string>

#if defined(MSSQL_ENABLE_KRB5)
#include "tds/auth/gssapi_runtime.hpp"	// spec 053 (#161): lazy GSSAPI/krb5 loader
#include "tds/auth/krb5_authenticator.hpp"

// Pulled in for the principal-name lookup on success. Same headers
// krb5_authenticator.cpp already uses.
#include <gssapi/gssapi.h>
#if !defined(__APPLE__)
#include <krb5.h>
#endif
#endif

namespace duckdb {
namespace mssql {
namespace krb5 {

#if defined(MSSQL_ENABLE_KRB5)

//===----------------------------------------------------------------------===//
// LookupCcachePrincipal - read the default ccache's client principal name.
//
// Best-effort: returns "<unknown>" on any failure since we don't want a
// principal-name lookup failure to mask the actual auth result.
//===----------------------------------------------------------------------===//
static std::string LookupCcachePrincipal() {
#if !defined(__APPLE__)
	// Best-effort. If libkrb5 cannot be loaded, fall back to "<unknown>" --
	// the auth result itself (from RunKrb5Test) already carries the real
	// runtime-unavailable message (spec 053 FR-006).
	const tds::Krb5Fns *kp = nullptr;
	try {
		kp = &tds::GetKrb5();
	} catch (const std::exception &) {
		return "<unknown>";
	}
	const tds::Krb5Fns &k = *kp;
	krb5_context kctx = nullptr;
	if (k.init_context(&kctx) != 0) {
		return "<unknown>";
	}
	krb5_ccache cc = nullptr;
	if (k.cc_default(kctx, &cc) != 0) {
		k.free_context(kctx);
		return "<unknown>";
	}
	krb5_principal client = nullptr;
	if (k.cc_get_principal(kctx, cc, &client) != 0) {
		k.cc_close(kctx, cc);
		k.free_context(kctx);
		return "<no ticket>";
	}
	char *name = nullptr;
	std::string result = "<unknown>";
	if (k.unparse_name(kctx, client, &name) == 0 && name) {
		result.assign(name);
		k.free_unparsed_name(kctx, name);
	}
	k.free_principal(kctx, client);
	k.cc_close(kctx, cc);
	k.free_context(kctx);
	return result;
#else
	// macOS GSS framework lacks the krb5_cc_* extensions in the public SDK.
	// On macOS the user can run `klist` from the shell to see the principal.
	return "<macOS: run klist>";
#endif
}

//===----------------------------------------------------------------------===//
// RunKrb5Test - the shared core
//
// Constructs a Krb5Authenticator with the supplied config, runs InitialBytes()
// (which acquires creds + imports SPN + calls gss_init_sec_context), returns
// a one-line status string. Catches std::exception so the verbatim "MSSQL
// Kerberos auth failed: ..." message from Krb5Authenticator surfaces to the
// caller verbatim instead of being thrown as a DuckDB error.
//===----------------------------------------------------------------------===//
static std::string RunKrb5Test(tds::Krb5Config config) {
	try {
		tds::Krb5Authenticator authn(std::move(config));
		auto blob = authn.InitialBytes();
		std::string principal = LookupCcachePrincipal();
		return "OK: principal=" + principal + ", spn=" + authn.GetSpn() +
			   ", mech=SPNEGO, token_size=" + std::to_string(blob.size()) + " bytes";
	} catch (const std::exception &e) {
		return std::string(e.what());
	}
}

//===----------------------------------------------------------------------===//
// SPN derivation comes from auth_strategy_factory.hpp (tds::DeriveDefaultSpn),
// NOT from a local copy. This function exists to tell a user why a Kerberos
// login is failing; reporting an SPN the connection path would not actually
// request is worse than reporting nothing. Issue #259 made them diverge for IP
// literals -- the real path reverse-resolves, the local copy did not.
//===----------------------------------------------------------------------===//

//===----------------------------------------------------------------------===//
// Krb5TestHost - mssql_kerberos_auth_test(host VARCHAR) -> VARCHAR
//===----------------------------------------------------------------------===//
static void Krb5TestHost(DataChunk &args, ExpressionState &state, Vector &result) {
	MSSQLRequireExternalAccess(state.GetContext(), "mssql_kerberos_auth_test",
							   "asks the Kerberos KDC for a service ticket");
	auto &host_vec = args.data[0];
	UnaryExecutor::Execute<string_t, string_t>(host_vec, result, args.size(), [&](string_t host) {
		std::string h = host.GetString();
		tds::Krb5Config cfg;
		std::string spn_error;
		std::string note;
		tds::SpnHostResolver hosts([&note](const std::string &message) { note = "; " + message; });
		if (!tds::TryDeriveDefaultSpn(h, 1433, hosts, cfg.spn, spn_error)) {
			return StringVector::AddString(result, std::string("MSSQL Kerberos auth test: ") + spn_error);
		}
		return StringVector::AddString(result, RunKrb5Test(std::move(cfg)) + note);
	});
}

//===----------------------------------------------------------------------===//
// Krb5TestHostPort - mssql_kerberos_auth_test(host VARCHAR, port INTEGER) -> VARCHAR
//===----------------------------------------------------------------------===//
static void Krb5TestHostPort(DataChunk &args, ExpressionState &state, Vector &result) {
	MSSQLRequireExternalAccess(state.GetContext(), "mssql_kerberos_auth_test",
							   "asks the Kerberos KDC for a service ticket");
	auto &host_vec = args.data[0];
	auto &port_vec = args.data[1];
	BinaryExecutor::Execute<string_t, int32_t, string_t>(
		host_vec, port_vec, result, args.size(), [&](string_t host, int32_t port) {
			std::string h = host.GetString();
			tds::Krb5Config cfg;
			std::string spn_error;
			std::string note;
			tds::SpnHostResolver hosts([&note](const std::string &message) { note = "; " + message; });
			if (!tds::TryDeriveDefaultSpn(h, static_cast<uint16_t>(port), hosts, cfg.spn, spn_error)) {
				return StringVector::AddString(result, std::string("MSSQL Kerberos auth test: ") + spn_error);
			}
			return StringVector::AddString(result, RunKrb5Test(std::move(cfg)) + note);
		});
}

//===----------------------------------------------------------------------===//
// Krb5TestSecret - mssql_kerberos_auth_test_secret(secret_name VARCHAR) -> VARCHAR
//
// Reads host / port / authenticator / krb5_* / service_principal_name from
// the MSSQL secret. Exercises the same Krb5Config that ATTACH would build.
//===----------------------------------------------------------------------===//
static void Krb5TestSecret(DataChunk &args, ExpressionState &state, Vector &result) {
	MSSQLRequireExternalAccess(state.GetContext(), "mssql_kerberos_auth_test_secret",
							   "asks the Kerberos KDC for a service ticket");
	auto &secret_vec = args.data[0];
	UnaryExecutor::Execute<string_t, string_t>(secret_vec, result, args.size(), [&](string_t secret_name) {
		auto &context = state.GetContext();
		std::string name = secret_name.GetString();

		// Build a MSSQLConnectionInfo from the secret (same path ATTACH uses)
		// then construct Krb5Config like AuthStrategyFactory::Create does.
		// (Uses duckdb::shared_ptr, exposed via the FromSecret return type.)
		decltype(MSSQLConnectionInfo::FromSecret(context, name)) info;
		try {
			info = MSSQLConnectionInfo::FromSecret(context, name);
		} catch (const std::exception &e) {
			return StringVector::AddString(result,
										   std::string("MSSQL Kerberos auth test: ") + ErrorData(e).RawMessage());
		}
		if (info->auth_method != AuthMethod::KRB5) {
			return StringVector::AddString(result, std::string("MSSQL Kerberos auth test: secret '") + name +
													   "' is not configured for Kerberos (authenticator != 'krb5'). "
													   "Add authenticator 'krb5' to the secret.");
		}

		tds::Krb5Config cfg;
		std::string note;
		// Honor service_principal_name override exactly the way the factory does.
		if (!info->service_principal_name.empty()) {
			const std::string &spn = info->service_principal_name;
			auto slash = spn.find('/');
			auto at = spn.find('@');
			if (slash != std::string::npos && at != std::string::npos && at > slash) {
				cfg.spn = spn.substr(0, at);  // strip @REALM
			} else {
				cfg.spn = spn;
			}
		} else {
			std::string spn_error;
			tds::SpnHostResolver hosts([&note](const std::string &message) { note = "; " + message; });
			if (!tds::TryDeriveDefaultSpn(info->host, info->port, hosts, cfg.spn, spn_error)) {
				return StringVector::AddString(result, std::string("MSSQL Kerberos auth test: ") + spn_error);
			}
		}
		cfg.configfile = info->krb5_configfile;
		cfg.keytabfile = info->krb5_keytabfile;
		cfg.credcachefile = info->krb5_credcachefile;
		cfg.realm = info->krb5_realm;
		cfg.raw_username = info->user;
		cfg.raw_password = info->password;

		return StringVector::AddString(result, RunKrb5Test(std::move(cfg)) + note);
	});
}

#else  // !MSSQL_ENABLE_KRB5

//===----------------------------------------------------------------------===//
// Stub implementations when the extension was built without Kerberos
//===----------------------------------------------------------------------===//

static const char *kNoKrb5Msg =
	"MSSQL Kerberos auth test: this build of the mssql extension was compiled without "
	"Kerberos support (MSSQL_ENABLE_KRB5 was not defined). Rebuild with -DENABLE_KRB5=ON.";

static void Krb5TestHost(DataChunk &args, ExpressionState & /*state*/, Vector &result) {
	auto &host_vec = args.data[0];
	UnaryExecutor::Execute<string_t, string_t>(host_vec, result, args.size(),
											   [&](string_t) { return StringVector::AddString(result, kNoKrb5Msg); });
}
static void Krb5TestHostPort(DataChunk &args, ExpressionState & /*state*/, Vector &result) {
	auto &host_vec = args.data[0];
	auto &port_vec = args.data[1];
	BinaryExecutor::Execute<string_t, int32_t, string_t>(
		host_vec, port_vec, result, args.size(),
		[&](string_t, int32_t) { return StringVector::AddString(result, kNoKrb5Msg); });
}
static void Krb5TestSecret(DataChunk &args, ExpressionState & /*state*/, Vector &result) {
	auto &secret_vec = args.data[0];
	UnaryExecutor::Execute<string_t, string_t>(secret_vec, result, args.size(),
											   [&](string_t) { return StringVector::AddString(result, kNoKrb5Msg); });
}

#endif	// MSSQL_ENABLE_KRB5

void RegisterKrb5TestFunction(ExtensionLoader &loader) {
	// All variants perform GSSAPI/network work and are non-deterministic:
	// VOLATILE prevents plan-time constant folding (issue #178 D1).

	// mssql_kerberos_auth_test(host)
	ScalarFunction func1("mssql_kerberos_auth_test", {LogicalType::VARCHAR}, LogicalType::VARCHAR, Krb5TestHost);
	func1.SetVolatile();
	func1.SetFallible();

	// mssql_kerberos_auth_test(host, port)
	ScalarFunction func2("mssql_kerberos_auth_test", {LogicalType::VARCHAR, LogicalType::INTEGER}, LogicalType::VARCHAR,
						 Krb5TestHostPort);
	func2.SetVolatile();
	func2.SetFallible();
	RegisterDocumentedFunction(
		loader, {func1, func2},
		{{"host", "port"},
		 "Builds the Kerberos (GSSAPI) token for the SQL Server at host and port (default 1433) without connecting "
		 "to it, and returns the principal, SPN and token size, or the GSSAPI error.",
		 {"mssql_kerberos_auth_test('sql.example.com', 1433)"},
		 {"authentication"}});

	// mssql_kerberos_auth_test_secret(secret_name)
	ScalarFunction func3("mssql_kerberos_auth_test_secret", {LogicalType::VARCHAR}, LogicalType::VARCHAR,
						 Krb5TestSecret);
	func3.SetVolatile();
	func3.SetFallible();
	RegisterDocumentedFunction(
		loader, {func3},
		{{"secret"},
		 "mssql_kerberos_auth_test driven by the named MSSQL secret: host, port and the Kerberos options (krb5.conf, "
		 "keytab, credential cache, realm, SPN override) are read from it, as ATTACH would read them.",
		 {"mssql_kerberos_auth_test_secret('my_mssql_secret')"},
		 {"authentication"}});
}

}  // namespace krb5
}  // namespace mssql
}  // namespace duckdb
