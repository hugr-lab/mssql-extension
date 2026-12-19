// test/cpp/test_connection_error_translation.cpp
// issue: 164, 262
// Unit tests for TranslateConnectionError (issue #262).
//
// The bug this pins: the translator used to decide "this is a credential
// problem" by looking for the substring "authentication" in the error text --
// but the text it was handed is OUR OWN wrapper, and every login failure this
// extension produces begins "Authentication failed (error N, state S): ...".
// So the arm matched unconditionally and every login-time server error, of any
// cause, was reported as "check username and password". A paused Azure
// serverless database resuming (error 40613) told the user to go check a
// password that was never wrong, and the State byte that issue #164 added to
// disambiguate 18456 was discarded on the way.
//
// These cases run without a server: they call the classifier directly.
//
// Build + run: make test-cpp (this file is in STANDALONE_TEST_SOURCES).

#include <iostream>
#include <string>

#include "mssql_storage.hpp"

using namespace duckdb;

namespace {

int g_checks = 0;

#define CHECK(cond)                                                                                             \
	do {                                                                                                        \
		g_checks++;                                                                                             \
		if (!(cond)) {                                                                                          \
			std::cerr << "ASSERT FAILED: " << #cond << " (" << __FILE__ << ":" << __LINE__ << ")" << std::endl; \
			std::exit(1);                                                                                       \
		}                                                                                                       \
	} while (0)

bool Contains(const string &haystack, const string &needle) {
	return haystack.find(needle) != string::npos;
}

// The reported case. Azure SQL 40613 arrives wrapped in our own "Authentication
// failed (error ...)" prefix, which is exactly why the old substring test
// misfired. Classification must come from the number.
void TestResumingAzureDatabaseIsNotACredentialProblem() {
	// Raw carrying neither the number nor the database name: this arm echoes the
	// raw after "Server said: ", so a raw containing them satisfies the
	// assertions below even with the interpolations deleted.
	const string raw = "Database is not currently available. Please retry the connection later.";
	const string out = MSSQLTranslateConnectionError(raw, "x.database.windows.net", 1433, "azure_sql_admin", "sales",
													 /*server_error=*/40613, /*server_state=*/1);

	CHECK(!Contains(out, "check username and password"));  // the whole point
	CHECK(Contains(out, "not available yet"));
	CHECK(Contains(out, "40613"));
	CHECK(Contains(out, "retry"));
	CHECK(Contains(out, "sales"));
	CHECK(Contains(out, "not currently available"));  // the server's own words survive
	std::cout << "  [ok] 40613 (database resuming) is reported as retryable, not as bad credentials" << std::endl;
}

// 40197 / 40501 / 49918 are the same family: transient Azure conditions.
void TestOtherTransientAzureErrorsAreRetryable() {
	for (uint32_t code : {40197u, 40501u, 49918u}) {
		const string out = MSSQLTranslateConnectionError(
			"Authentication failed (error " + std::to_string(code) + ", state 1): transient", "h", 1433, "u", "db",
			code, 1);
		CHECK(!Contains(out, "check username and password"));
		CHECK(Contains(out, "retry"));
	}
	std::cout << "  [ok] 40197 / 40501 / 49918 also classified as retryable" << std::endl;
}

// 18456 IS a credential-family failure, and the State byte must survive to the
// user -- that is the whole point of issue #164, and the old code threw it away.
void TestLoginFailedKeepsStateByte() {
	// Same trap: no number in the raw, so "18456" can only come from the format.
	const string raw = "Login failed for user 'app_user'.";
	const string out = MSSQLTranslateConnectionError(raw, "sql1", 1433, "app_user", "reporting", 18456, 40);

	CHECK(Contains(out, "app_user"));
	CHECK(Contains(out, "18456"));
	CHECK(Contains(out, "state 40"));		   // issue #164's byte, preserved
	CHECK(Contains(out, "initial database"));  // and explained
	CHECK(Contains(out, "Login failed for user"));
	std::cout << "  [ok] 18456 keeps the State byte and explains what it means (issue #164)" << std::endl;
}

// A wrong password is state 8 -- same number, different cause, and the message
// must not read identically to the state-40 case above.
void TestWrongPasswordAndInaccessibleDatabaseDiffer() {
	const string a = MSSQLTranslateConnectionError("Authentication failed (error 18456, state 8): Login failed.", "s",
												   1433, "u", "db", 18456, 8);
	const string b = MSSQLTranslateConnectionError("Authentication failed (error 18456, state 40): Login failed.", "s",
												   1433, "u", "db", 18456, 40);
	CHECK(a != b);
	// "state 8" and "state 38/40" both occur in the branch's own static
	// explanation, so asserting on them cannot fail even if server_state were
	// dropped from the format. Assert on states the static text never names.
	// The raw error deliberately does NOT mention a state: the 18456 branch
	// echoes the raw text back ("Server said: %s"), so an assertion on a state
	// that appears in the input is satisfied by the echo alone and cannot fail
	// however the format string changes. Same trap as asserting on the branch's
	// static explanation, one layer along.
	const string c = MSSQLTranslateConnectionError("Login failed for user 'u'.", "s", 1433, "u", "db", 18456, 5);
	const string d = MSSQLTranslateConnectionError("Login failed for user 'u'.", "s", 1433, "u", "db", 18456, 11);
	CHECK(Contains(c, "state 5"));
	CHECK(Contains(d, "state 11"));
	CHECK(c != d);
	std::cout << "  [ok] the State byte reaches the message and distinguishes causes" << std::endl;
}

// 4060 is a database-access failure, not a credential one.
void TestCannotOpenDatabase() {
	const string out = MSSQLTranslateConnectionError(
		"Authentication failed (error 4060, state 1): Cannot open database", "s", 1433, "u", "missing_db", 4060, 1);
	CHECK(Contains(out, "missing_db"));
	CHECK(Contains(out, "check database name and permissions"));
	CHECK(!Contains(out, "check username and password"));
	std::cout << "  [ok] 4060 points at the database, not the password" << std::endl;
}

// An unrecognised server error must still surface its number, state and text
// rather than being flattened into a guess.
void TestUnknownServerErrorSurfacesVerbatim() {
	// Raw text carrying neither the number nor the state: the default arm
	// echoes the raw verbatim, so feeding it "error 12345 ... state 7" would
	// satisfy these checks even with server_error/server_state dropped.
	const string out = MSSQLTranslateConnectionError("something specific", "s", 1433, "u", "db", 12345, 7);
	CHECK(Contains(out, "12345"));
	CHECK(Contains(out, "state 7"));
	CHECK(Contains(out, "something specific"));
	CHECK(!Contains(out, "check username and password"));
	std::cout << "  [ok] an unknown server error keeps its number, state and text" << std::endl;
}

// Failures that never reached a login carry no number, and the string
// heuristics still have to work.
void TestNonLoginFailuresStillClassified() {
	const string refused = MSSQLTranslateConnectionError("connect: connection refused", "s", 1433, "u", "db");
	CHECK(Contains(refused, "Connection refused"));

	// The socket's own words for a refused port (TdsSocket::Connect, test_tds_socket.cpp). It used to word
	// a refusal "Connection timed out", which this function then turned into advice about firewalls.
	const string socket_refused =
		MSSQLTranslateConnectionError("Connection failed: Connection refused", "s", 1433, "u", "db");
	CHECK(Contains(socket_refused, "check if SQL Server is running"));
	CHECK(!Contains(socket_refused, "check network connectivity"));

	// An unreachable server is a network problem, not a name that does not resolve (review of #610: the DNS
	// arm's bare "host" caught "No route to host"). A name that does not resolve keeps the DNS advice.
	for (const char *unreachable : {"Connection failed: No route to host", "Connection failed: Host is down",
									"Connection failed: Network is unreachable"}) {
		const string out = MSSQLTranslateConnectionError(unreachable, "s", 1433, "u", "db");
		CHECK(Contains(out, "Cannot reach s:1433"));
		CHECK(Contains(out, "check network connectivity"));
		CHECK(!Contains(out, "Cannot resolve hostname"));
	}
	// An integrated-auth login whose KDC cannot be reached has reached SQL Server already: the hint's
	// "unreachable" is the KDC's, not the server's (review of the fix above, job 2574).
	for (const char *kdc : {"Kerberos authentication failed: Cannot contact any KDC for realm 'EXAMPLE.COM' (Hint: "
							"KDC unreachable. Check /etc/krb5.conf and network path to the AD domain controllers.)",
							"SSPI authentication failed: SEC_E_NO_AUTHENTICATING_AUTHORITY (Hint: KDC / domain "
							"controller unreachable. Verify network connectivity and DNS resolution for the target "
							"realm.)"}) {
		const string out = MSSQLTranslateConnectionError(kdc, "s", 1433, "u", "db");
		CHECK(!Contains(out, "Cannot reach s:1433"));
	}
	const string unresolved = MSSQLTranslateConnectionError(
		"Failed to resolve hostname: nodename nor servname provided, or not known", "s", 1433, "u", "db");
	CHECK(Contains(unresolved, "Cannot resolve hostname 's'"));

	const string tls = MSSQLTranslateConnectionError("TLS handshake failed: bad record", "s", 1433, "u", "db");
	// "TLS negotiation failed" is this branch's own wording -- the raw input says
	// "handshake", so asserting on that would pass from the echo alone even if
	// classification fell through to the generic arm.
	CHECK(Contains(tls, "TLS negotiation failed"));

	const string timeout = MSSQLTranslateConnectionError("connect timed out", "s", 1433, "u", "db");
	// Same: "timed out" is in the raw. This fragment is only in the branch.
	CHECK(Contains(timeout, "check network connectivity"));
	std::cout << "  [ok] socket / TLS / timeout failures still classified without a server number" << std::endl;
}

// The server's own "Login failed for user" phrase, with no number available,
// should still give the credential hint -- but the word "authentication" alone
// must never trigger it, since our own wrapper always contains it.
void TestServerPhraseWithoutNumber() {
	const string out = MSSQLTranslateConnectionError("Login failed for user 'sa'.", "s", 1433, "sa", "db");
	CHECK(Contains(out, "check username and password"));

	// This is the shape that used to swallow everything: our wrapper's word,
	// no server number. It must NOT be called a credential problem.
	const string wrapper_only =
		MSSQLTranslateConnectionError("Azure AD authentication failed: token audience rejected", "s", 1433, "u", "db");
	CHECK(!Contains(wrapper_only, "check username and password"));
	CHECK(Contains(wrapper_only, "token audience rejected"));
	std::cout << "  [ok] the server's phrase hints at credentials; our own wrapper's word does not" << std::endl;
}

// The heuristic branches (no server error number) used to return a canned
// sentence and DISCARD the original text. These are the messages a login
// actually sets, and the reason it mattered: two of them describe a failure
// BEFORE any handshake, so "TLS handshake failed" was not merely lossy but
// wrong. Since spec 098 PR 0b the two are tds::DecideEncryption's, the same
// for every authentication (the Azure AD path used to word its own: "TLS
// required for Azure AD but ..."); the strings below are that function's.
//
// Note the shape of the old assertion this replaces: checking for "TLS
// handshake failed" passed both before and after the fix, because the canned
// string contained it. These assert on the part that was being thrown away.
void TestPreHandshakeAzureFailuresKeepTheirText() {
	const tds::EncryptionDecision refused_not_sup =
		tds::DecideEncryption(tds::EncryptMode::Mandatory, tds::EncryptionOption::ENCRYPT_NOT_SUP);
	const tds::EncryptionDecision refused_off =
		tds::DecideEncryption(tds::EncryptMode::Mandatory, tds::EncryptionOption::ENCRYPT_OFF);
	CHECK(refused_not_sup.action == tds::EncryptionAction::Refuse && refused_not_sup.reason);
	CHECK(refused_off.action == tds::EncryptionAction::Refuse && refused_off.reason);

	const string not_sup =
		MSSQLTranslateConnectionError(refused_not_sup.reason, "az.database.windows.net", 1433, "", "db");
	CHECK(Contains(not_sup, "does not support encryption"));
	CHECK(Contains(not_sup, "ENCRYPT_NOT_SUP"));

	const string declined =
		MSSQLTranslateConnectionError(refused_off.reason, "az.database.windows.net", 1433, "", "db");
	CHECK(Contains(declined, "declined encryption"));
	CHECK(Contains(declined, "ENCRYPT_OFF"));

	// A real handshake failure must keep the OpenSSL reason, which is the only
	// part that says what to change.
	const string handshake = MSSQLTranslateConnectionError("TLS handshake failed: sslv3 alert handshake failure",
														   "az.database.windows.net", 1433, "", "db");
	CHECK(Contains(handshake, "sslv3 alert handshake failure"));

	std::cout << "  [ok] pre-handshake and handshake failures keep the server/OpenSSL text" << std::endl;
}

// Every other heuristic branch had the same defect.
void TestOtherHeuristicBranchesKeepTheirText() {
	CHECK(Contains(MSSQLTranslateConnectionError("connect: connection refused", "s", 1433, "u", "db"),
				   "connection refused"));
	CHECK(Contains(MSSQLTranslateConnectionError("cannot resolve host: no such host", "nope", 1433, "u", "db"),
				   "no such host"));
	CHECK(Contains(MSSQLTranslateConnectionError("connect timed out after 30s", "s", 1433, "u", "db"), "after 30s"));
	CHECK(Contains(MSSQLTranslateConnectionError("certificate verify failed: self signed", "s", 1433, "u", "db"),
				   "self signed"));

	// The ENCRYPT_REQ arm. Its text carries no tls/ssl/handshake substring, so
	// it correctly misses the TLS branch above and lands in its own -- which
	// used to name neither the server nor the cause. With several ATTACHes in
	// flight, "server requires encryption" without a host is unactionable.
	const string enc = MSSQLTranslateConnectionError("Server requires encryption (ENCRYPT_REQ) but use_encrypt=false",
													 "sql1", 1433, "u", "db");
	CHECK(Contains(enc, "sql1:1433"));	// which server
	// Assert on the JOIN, not on either side of it: the raw producer string is
	// word-for-word a subset of this branch's own sentence, so every fragment
	// of it is satisfied by the static text alone. Only the "Details: " marker
	// followed by the echo proves the raw error survived.
	CHECK(Contains(enc, "Details: Server requires encryption"));
	// Disjoint from the above: the raw says use_encrypt=FALSE, so this needle
	// comes only from the branch's remediation clause -- it catches that clause
	// being deleted, which the join assertion does not.
	CHECK(Contains(enc, "Set use_encrypt=true"));
	std::cout << "  [ok] refused / DNS / timeout / certificate / ENCRYPT_REQ branches keep the original text"
			  << std::endl;
}

// On the token-authenticated paths the identity comes from the token, so
// info.user is empty and "for user ''" is less informative than nothing.
void TestEmptyUserOmitsTheClause() {
	const string out = MSSQLTranslateConnectionError("Login failed for user '<token-identified principal>'.",
													 "az.database.windows.net", 1433, /*user=*/"", "db", 18456, 5);

	CHECK(!Contains(out, "for user ''"));
	CHECK(Contains(out, "state 5"));					 // the byte still surfaces
	CHECK(Contains(out, "token-identified principal"));	 // and the server's own text
	// A named user still gets the clause.
	const string named = MSSQLTranslateConnectionError("Authentication failed (error 18456, state 8): Login failed.",
													   "s", 1433, "app_user", "db", 18456, 8);
	CHECK(Contains(named, "for user 'app_user'"));
	std::cout << "  [ok] the \"for user\" clause is omitted when the identity came from a token" << std::endl;
}

}  // namespace

int main() {
	std::cout << "test_connection_error_translation (issue #262)" << std::endl;

	TestResumingAzureDatabaseIsNotACredentialProblem();
	TestOtherTransientAzureErrorsAreRetryable();
	TestLoginFailedKeepsStateByte();
	TestWrongPasswordAndInaccessibleDatabaseDiffer();
	TestCannotOpenDatabase();
	TestUnknownServerErrorSurfacesVerbatim();
	TestNonLoginFailuresStillClassified();
	TestServerPhraseWithoutNumber();
	TestPreHandshakeAzureFailuresKeepTheirText();
	TestOtherHeuristicBranchesKeepTheirText();
	TestEmptyUserOmitsTheClause();

	std::cout << "All " << g_checks << " checks passed." << std::endl;
	return 0;
}
