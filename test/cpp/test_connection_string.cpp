// test/cpp/test_connection_string.cpp
//
// MSSQLConnectionInfo's connection-string and URI parsers (ValidateConnectionString,
// FromConnectionString), with no server and no DuckDB instance: they are pure functions of the string.
//
// Two regressions are pinned here, both found reading the parser:
//   * TrustServerCertificate read every value but no / false / 0 as yes, so `TrustServerCertificate=off`,
//     an empty value or a typo turned certificate verification OFF without a word;
//   * the port was read with stoi, which takes the digits it finds: `Server=host,1433x` dialled 1433.
// The rest pins what the parsers already did, which had no test of its own.
//
// Part of STANDALONE_TEST_SOURCES (`make test-cpp`), which CI runs.

#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#include "mssql_storage.hpp"

using namespace duckdb;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

const std::string BASE = "Server=db.example.com,1433;Database=sales;User Id=u;Password=p";

//! The connection info of a string that must parse.
shared_ptr<MSSQLConnectionInfo> Parse(const std::string &connection_string, bool azure = false) {
	try {
		return MSSQLConnectionInfo::FromConnectionString(connection_string, azure);
	} catch (std::exception &e) {
		std::cout << "  FAIL " << connection_string << " was refused: " << e.what() << std::endl;
		failures++;
		return make_shared_ptr<MSSQLConnectionInfo>();
	}
}

//! What a string is refused with; empty when it is taken.
std::string Refusal(const std::string &connection_string, bool azure = false) {
	return MSSQLConnectionInfo::ValidateConnectionString(connection_string, azure);
}

void TestTrustServerCertificate() {
	std::cout << "TrustServerCertificate" << std::endl;
	Check(!Parse(BASE)->trust_server_certificate, "absent: the certificate is verified");
	for (const char *yes : {"yes", "YES", "true", "True", "1"}) {
		Check(Parse(BASE + ";TrustServerCertificate=" + yes)->trust_server_certificate,
			  std::string("TrustServerCertificate=") + yes + " trusts");
	}
	for (const char *no : {"no", "No", "false", "FALSE", "0"}) {
		Check(!Parse(BASE + ";TrustServerCertificate=" + no)->trust_server_certificate,
			  std::string("TrustServerCertificate=") + no + " verifies");
	}
	// Regression: each of these read as yes.
	for (const char *other : {"off", "", "disabled", "n", "f", "nope", "ture", "2"}) {
		const auto refusal = Refusal(BASE + ";TrustServerCertificate=" + other);
		Check(refusal == "TrustServerCertificate must be yes or no (also true / false, 1 / 0).",
			  std::string("TrustServerCertificate=") + other + " is refused (" + refusal + ")");
	}
	Check(Refusal("mssql://u:p@h:1433/d?trustservercertificate=off").find("TrustServerCertificate must be") == 0,
		  "in a URI too");
	Check(Parse("mssql://u:p@h:1433/d?trustservercertificate=true")->trust_server_certificate &&
			  !Parse("mssql://u:p@h:1433/d?TrustServerCertificate=false")->trust_server_certificate,
		  "and a URI's yes and no are read");
	bool threw = false;
	try {
		MSSQLConnectionInfo::FromConnectionString(BASE + ";TrustServerCertificate=off");
	} catch (std::exception &e) {
		threw = std::string(e.what()).find("TrustServerCertificate must be yes or no") != std::string::npos;
	}
	Check(threw, "FromConnectionString refuses it as ValidateConnectionString words it");
	// Encrypt's words, and nothing else (it used to read every unknown word as mandatory).
	Check(Parse(BASE + ";Encrypt=yes")->UsesTls() && Parse(BASE + ";Encrypt=strict")->UsesTls() &&
			  !Parse(BASE + ";Encrypt=no")->UsesTls() && !Parse(BASE + ";Encrypt=false")->UsesTls() &&
			  !Parse(BASE + ";Encrypt=0")->UsesTls(),
		  "Encrypt: no / false / 0 turn it off, yes and strict keep it on");
	for (const char *word : {"Strct", "stric", "strict8", "on", "off", "required", "2", "tru", "{}", "NULL"}) {
		const auto refusal = Refusal(BASE + ";Encrypt=" + word);
		Check(refusal.find("Encrypt must be true, false or strict") == 0,
			  std::string("Encrypt=") + word + " is refused (" + refusal + ")");
	}
	Check(Refusal("Server=h,1433;Database=d;User Id=u;Encrypt=;Password=p").find("Encrypt must be") == 0,
		  "an empty Encrypt is refused");
	// A missing ';' makes what follows part of the value: it must not come back in the message.
	{
		// Refused for its Encrypt value, which a missing ';' has run into a password: so the check below is
		// about that value's message (an accepted string would answer "", which contains no password either).
		// A Password of its own keeps the missing-field check from answering first.
		const auto refusal = Refusal("Server=h,1433;Database=d;User Id=u;Password=p;Encrypt=strict Password=hunter2");
		Check(refusal.find("Encrypt must be") == 0 && refusal.find("hunter2") == std::string::npos,
			  "a missing ';' is refused, and the refusal does not quote the value (" + refusal + ")");
	}
	for (const char *key : {"encrypt", "ssl", "use_ssl"}) {
		Check(Refusal(std::string("mssql://u:p@h:1433/d?") + key + "=strct")
					  .find("Encrypt must be true, false or strict") == 0,
			  std::string("the URI's ") + key + " refuses an unknown word too");
		Check(Parse(std::string("mssql://u:p@h:1433/d?") + key + "=strict")->encrypt == tds::EncryptMode::Strict &&
				  !Parse(std::string("mssql://u:p@h:1433/d?") + key + "=0")->UsesTls(),
			  std::string("and takes the known ones: ") + key);
	}
	{
		bool refused = false;
		try {
			MSSQLConnectionInfo::FromConnectionString(BASE + ";Encrypt=off");
		} catch (std::exception &e) {
			refused = std::string(e.what()).find("Encrypt must be true, false or strict") != std::string::npos;
		}
		Check(refused, "FromConnectionString refuses it as ValidateConnectionString words it");
	}
	// Spec 098 D1: the three modes, and the two refusals.
	Check(Parse(BASE + ";Encrypt=Strict")->encrypt == tds::EncryptMode::Strict &&
			  Parse(BASE + ";Encrypt=true")->encrypt == tds::EncryptMode::Mandatory &&
			  Parse(BASE + ";Encrypt=mandatory")->encrypt == tds::EncryptMode::Mandatory &&
			  Parse(BASE + ";Encrypt= YES ")->encrypt == tds::EncryptMode::Mandatory &&
			  Parse(BASE + ";Encrypt=1")->encrypt == tds::EncryptMode::Mandatory &&
			  Parse(BASE + ";Encrypt=no")->encrypt == tds::EncryptMode::Off &&
			  Parse(BASE)->encrypt == tds::EncryptMode::Mandatory,
		  "Encrypt: strict is TDS 8.0, no is off, true / yes / 1 / mandatory and the default mandatory");
	Check(Parse(BASE + ";Encrypt=Strict")->GetSecurity().encrypt == tds::EncryptMode::Strict &&
			  Parse(BASE + ";Encrypt=Strict")->GetSecurity().tls.verify_certificate,
		  "a strict connection's security: the mode, the certificate verified");
	Check(MSSQLConnectionInfo::ValidateConnectionString(BASE + ";Encrypt=Optional", false)
				  .find("Encrypt=Optional is not supported") == 0,
		  "Encrypt=Optional is refused: it is not the drivers' Optional");
	Check(MSSQLConnectionInfo::ValidateConnectionString(BASE + ";Encrypt=Strict;TrustServerCertificate=yes", false)
					  .find("cannot be combined with TrustServerCertificate=true") != std::string::npos &&
			  MSSQLConnectionInfo::ValidateConnectionString(BASE + ";TrustServerCertificate=true;Encrypt=strict", false)
					  .find("cannot be combined") != std::string::npos,
		  "Encrypt=Strict with TrustServerCertificate=true is refused, in either order");
	Check(MSSQLConnectionInfo::ValidateConnectionString(BASE + ";Encrypt=Strict;TrustServerCertificate=no", false)
				  .empty() &&
			  MSSQLConnectionInfo::ValidateConnectionString(
				  BASE + ";Encrypt=Strict;HostNameInCertificate=sql.example.com", false)
				  .empty(),
		  "Encrypt=Strict with TrustServerCertificate=no, or with HostNameInCertificate, is taken");
	{
		// Spec 103: mssql_windows_roots_only, which ATTACH puts here.
		auto info = Parse(BASE);
		const bool by_default = info->GetTlsOptions().windows_roots_only;
		info->windows_roots_only = false;
		Check(by_default && !info->GetSecurity().tls.windows_roots_only, "windows_roots_only reaches the TLS options");
	}
	// Spec 098 D6: TlsKeyExchange, beside the Encrypt it is given with.
	Check(Parse(BASE + ";Encrypt=Strict;TlsKeyExchange=pq")->tls_key_exchange == "pq" &&
			  Parse(BASE + ";Encrypt=Strict;TlsKeyExchange=pq")->GetTlsOptions().require_tls13 &&
			  Parse(BASE + ";Encrypt=Strict;TlsKeyExchange=pq")->GetTlsOptions().required_groups ==
				  tds::PQ_KEY_EXCHANGE_GROUPS,
		  "TlsKeyExchange=pq with Encrypt=Strict: TLS 1.3 at least and the ML-KEM groups required");
	Check(!Parse(BASE)->GetTlsOptions().require_tls13 && Parse(BASE)->GetTlsOptions().groups.empty() &&
			  !Parse(BASE + ";TlsKeyExchange=any")->GetTlsOptions().require_tls13,
		  "unset and 'any' leave the TLS options as they were");
	Check(Parse(BASE + ";TlsKeyExchange=x25519:secp384r1")->GetTlsOptions().groups == "x25519:secp384r1" &&
			  Parse(BASE + ";TlsKeyExchange=x25519:secp384r1")->GetTlsOptions().required_groups == "x25519:secp384r1" &&
			  !Parse(BASE + ";TlsKeyExchange=x25519:secp384r1")->GetTlsOptions().require_tls13,
		  "a group list is offered as given, with Encrypt=true too, and the negotiated group must be one of it");
	Check(MSSQLConnectionInfo::ValidateConnectionString(BASE + ";TlsKeyExchange=pq", false)
					  .find("needs Encrypt=Strict") != std::string::npos &&
			  MSSQLConnectionInfo::ValidateConnectionString(BASE + ";Encrypt=true;TlsKeyExchange=pq", false)
					  .find("needs Encrypt=Strict") != std::string::npos,
		  "TlsKeyExchange=pq without Encrypt=Strict is refused when parsed");
	Check(MSSQLConnectionInfo::ValidateConnectionString(BASE + ";Encrypt=false;TlsKeyExchange=pq", false)
					  .find("needs TLS") != std::string::npos &&
			  MSSQLConnectionInfo::ValidateConnectionString(BASE + ";TlsKeyExchange=x25519;Encrypt=no", false)
					  .find("needs TLS") != std::string::npos,
		  "any TlsKeyExchange with Encrypt=false is refused, in either order");
	Check(MSSQLConnectionInfo::ValidateConnectionString(BASE + ";TlsKeyExchange=x25519,secp384r1", false)
				  .find("must be 'any', 'pq' or a colon-separated list") != std::string::npos,
		  "a value that is no word and no group list is refused");
	Check(MSSQLConnectionInfo::ValidateConnectionString(BASE + ";TlsKeyExchange=x25519:no-such-group", false)
					  .find("were not accepted by this build's OpenSSL") != std::string::npos &&
			  MSSQLConnectionInfo::ValidateConnectionString(BASE + ";TlsKeyExchange=x25519:secp384r1", false).empty(),
		  "a group name OpenSSL does not know is refused when the options are read, a known list taken");
	// Spec 098 D3: ServerCertificate, beside the options it can and cannot stand with. (The file is read when
	// the info is built; these are the refusals made before that.)
	Check(MSSQLConnectionInfo::ValidateConnectionString(BASE + ";Encrypt=false;ServerCertificate=/tmp/c.pem", false)
				  .find("ServerCertificate needs TLS") != std::string::npos,
		  "ServerCertificate with Encrypt=false is refused: there is no certificate");
	Check(MSSQLConnectionInfo::ValidateConnectionString(
			  BASE + ";TrustServerCertificate=yes;ServerCertificate=/tmp/c.pem", false)
				  .find("contradict each other") != std::string::npos,
		  "ServerCertificate with TrustServerCertificate=true is refused: one certificate, or any");
	Check(MSSQLConnectionInfo::ValidateConnectionString(BASE + ";Encrypt=Strict;ServerCertificate=/tmp/c.pem", false)
				  .empty() &&
			  MSSQLConnectionInfo::ValidateConnectionString(BASE + ";ServerCertificate=/tmp/c.pem", false).empty() &&
			  MSSQLConnectionInfo::ValidateConnectionString(
				  BASE + ";Encrypt=Strict;TlsKeyExchange=pq;ServerCertificate=/tmp/c.pem", false)
				  .empty(),
		  "ServerCertificate is taken with Encrypt=Strict, with Encrypt=true, and beside TlsKeyExchange");
	{
		// The whole way from the option to what the TLS layer compares: lose the read of the file, or the
		// two assignments in GetTlsOptions, and a server with a CA-signed certificate would connect with the
		// pin silently not enforced (review 2832).
		const char *const pem =
			"-----BEGIN CERTIFICATE-----\n"
			"MIIBajCCARCgAwIBAgIUCLt4z7sGth3ZoT25/B8c5OG9kyIwCgYIKoZIzj0EAwIw\n"
			"GzEZMBcGA1UEAwwQcGluLnRlc3QuaW52YWxpZDAeFw0yNjEyMDQxNzAxMzZaFw0z\n"
			"NjEyMDExNzAxMzZaMBsxGTAXBgNVBAMMEHBpbi50ZXN0LmludmFsaWQwWTATBgcq\n"
			"hkjOPQIBBggqhkjOPQMBBwNCAATT00BHSi/NiSdNBlEH3i05Qj5iF02qga01Hd5A\n"
			"Cq8HsKnEum+ZsR+4pVidRi4xjiwUB19JeNLghZt8DzRr6cbJozIwMDAdBgNVHQ4E\n"
			"FgQUqI63rUw2HoF1jFB1le0CS92wf30wDwYDVR0TAQH/BAUwAwEB/zAKBggqhkjO\n"
			"PQQDAgNIADBFAiBy9sABn+7zfbE8LQNL/5JkzgKgiYulC25rgL0HPNp0NgIhAJLH\n"
			"qDhCZaJ/M4JLGdLwyC553llpKefl8pL5bXK7j03U\n"
			"-----END CERTIFICATE-----\n";
		char path[] = "/tmp/mssql_pin_cs_XXXXXX";
		const int fd = mkstemp(path);
		const bool written = fd >= 0 && ::write(fd, pem, std::strlen(pem)) == static_cast<ssize_t>(std::strlen(pem));
		if (fd >= 0) {
			::close(fd);
		}
		Check(written, "a certificate file for the pin");
		std::string expected_der, sha, error;
		Check(tds::LoadCertificateFile(path, expected_der, sha, error) && !expected_der.empty(), "it is a certificate");
		const std::string file = path;
		const auto by_string = Parse(BASE + ";Encrypt=Strict;ServerCertificate=" + file);
		Check(by_string->server_certificate == file &&
				  by_string->GetTlsOptions().pinned_certificate_der == expected_der &&
				  by_string->GetTlsOptions().pinned_certificate_source == file,
			  "ServerCertificate in a connection string reaches the TLS options: the file's certificate, and its path");
		Check(by_string->GetSecurity().tls.pinned_certificate_der == expected_der &&
				  by_string->GetSecurity().encrypt == tds::EncryptMode::Strict,
			  "and the connection's security, which is what the pool factories hand over");
		const auto by_uri = MSSQLConnectionInfo::FromConnectionString(
			"mssql://sa:pw@localhost:1433/db?encrypt=strict&servercertificate=" + file);
		Check(by_uri->GetTlsOptions().pinned_certificate_der == expected_der, "and so does servercertificate in a URI");
		Check(Parse(BASE)->GetTlsOptions().pinned_certificate_der.empty(),
			  "with no ServerCertificate nothing is pinned");
		// Review of #734: SqlClient's own spellings. An unknown key is kept and ignored, so these dropped the pin
		// (and the name) without a word.
		const auto spaced =
			Parse(BASE + ";Encrypt=Strict;Server Certificate=" + file + ";Host Name In Certificate=n.example.com");
		Check(spaced->GetTlsOptions().pinned_certificate_der == expected_der &&
				  spaced->host_name_in_certificate == "n.example.com",
			  "'Server Certificate' and 'Host Name In Certificate', as SqlClient spells them, are the same options");
		for (const char *relative : {"server.pem", "./server.pem", "~/server.pem", "certs/server.pem"}) {
			const auto refusal = Refusal(BASE + ";ServerCertificate=" + relative);
			Check(refusal.find("ServerCertificate must be an absolute path") == 0,
				  std::string("a relative path is refused: ") + relative + " (" + refusal + ")");
		}
#ifndef _WIN32
		// What is absolute is the platform's rule: a drive path and a UNC name are relative names here.
		for (const char *windows_form :
			 {"C:/certs/server.pem", "C:\\certs\\server.pem", "\\\\host\\share\\server.pem"}) {
			const auto refusal = Refusal(BASE + ";ServerCertificate={" + windows_form + "}");
			Check(refusal.find("ServerCertificate must be an absolute path") == 0,
				  std::string("a Windows form is not absolute on POSIX: ") + windows_form + " (" + refusal + ")");
		}
#endif
		Check(Refusal("mssql://sa:pw@localhost:1433/db?servercertificate=server.pem")
					  .find("ServerCertificate must be an absolute path") == 0,
			  "in a URI too");
		::unlink(path);
	}
	{
		std::string thrown;
		try {
			MSSQLConnectionInfo::FromConnectionString(BASE + ";ServerCertificate=/nonexistent/dir/server.pem");
		} catch (std::exception &e) {
			thrown = e.what();
		}
		Check(thrown.find("ServerCertificate") != std::string::npos &&
				  thrown.find("cannot be opened") != std::string::npos &&
				  thrown.find("/nonexistent/dir/server.pem") != std::string::npos,
			  "a certificate file that is not there fails when the options are read, naming it (" + thrown + ")");
	}
}

void TestPort() {
	std::cout << "Port" << std::endl;
	auto with_port = Parse(BASE);
	Check(with_port->host == "db.example.com" && with_port->port == 1433 && with_port->port_specified,
		  "host,port is split, the port noted as given");
	auto without = Parse("Server=h;Database=d;User Id=u;Password=p");
	Check(without->port == 1433 && !without->port_specified, "no port: 1433, noted as not given");
	Check(Parse("Server= h , 1433 ;Database=d;User Id=u;Password=p")->port == 1433, "blanks around the port are taken");
	// Regression: stoi took "1433" and left the rest.
	for (const char *bad : {"1433x", "14 33", "1433.5", "1433;"}) {
		const auto refusal = Refusal(std::string("Server={h,") + bad + "};Database=d;User Id=u;Password=p");
		Check(refusal.find("Invalid port in Server parameter") == 0,
			  std::string("port '") + bad + "' is refused (" + refusal + ")");
	}
	Check(Refusal("mssql://u:p@h:1433x/d").find("Invalid port in Server parameter") == 0, "in a URI too");
	// An IPv6 literal with no port is split at its last ':' -- "[:" and "1]" -- and used to dial host "[:" on
	// port 1. Refused now. With a port it parses, the brackets left in the host: not a form that is supported.
	Check(Refusal("mssql://u:p@[::1]/d").find("Invalid port in Server parameter") == 0 &&
			  Parse("mssql://u:p@[::1]:1433/d")->host == "[::1]",
		  "a bracketed IPv6 literal with no port is refused; with one, the brackets stay in the host");
	Check(Refusal("Server=h,0;Database=d;User Id=u;Password=p") == "Port must be between 1 and 65535." &&
			  Refusal("Server=h,70000;Database=d;User Id=u;Password=p") == "Port must be between 1 and 65535." &&
			  Refusal("Server=h,-1;Database=d;User Id=u;Password=p") == "Port must be between 1 and 65535.",
		  "a number outside 1-65535 is refused by its range");
	Check(Refusal("Server=h,abc;Database=d;User Id=u;Password=p").find("Invalid port in Server parameter") == 0 &&
			  Refusal("Server=h,;Database=d;User Id=u;Password=p").find("Invalid port in Server parameter") == 0,
		  "no number at all is refused");
}

//! Review of #625 (spec 047, T028a): an ATTACH error never echoes a password, and what a refusal quotes
//! can be one. A URI whose password holds an unencoded '?' is cut there, so the password's start is read as
//! the port; with the ';' after a value missing, what follows is part of that value.
void TestNothingOfThePasswordIsQuoted() {
	std::cout << "A refusal quotes nothing that can be a password" << std::endl;
	struct Case {
		const char *connection_string;
		const char *secret;
		const char *what;
	};
	const Case cases[] = {
		{"mssql://u:12ab?cd@host/db", "12ab", "a URI password's start, read as a port that is no number"},
		{"mssql://u:Zx9!?cd@host/db", "Zx9", "a URI password that starts with no digit"},
		{"mssql://u:99999?cd@host/db", "99999", "a URI password's digits, read as a port out of range"},
		{"mssql://u:0?cd@host/db", "Got", "a port of 0: no value is said at all"},
		{"Server=h;Database=d;User Id=u;TrustServerCertificate=yes Password=hunter2", "hunter2",
		 "a Password after a TrustServerCertificate with no ';'"},
		{"Server=h,1433 Password=hunter2;Database=d;User Id=u;Password=p", "hunter2",
		 "a Password after a port with no ';'"}};
	for (const auto &c : cases) {
		const auto refusal = Refusal(c.connection_string, true);
		Check(!refusal.empty() && refusal.find(c.secret) == std::string::npos,
			  std::string(c.what) + " is refused without it (" + refusal + ")");
		std::string thrown;
		try {
			MSSQLConnectionInfo::FromConnectionString(c.connection_string, true);
		} catch (std::exception &e) {
			thrown = e.what();
		}
		Check(!thrown.empty() && thrown.find(c.secret) == std::string::npos, "and so is what ATTACH throws");
	}
}

void TestForms() {
	std::cout << "Keys, quoting and the URI form" << std::endl;
	auto aliases = Parse(
		"Data Source=h\\INST;Initial Catalog=d;UID=u;PWD=p;Application Name=My App;Default Schema=s;"
		"SchemaFilter=^a;TableFilter=b;Transaction Isolation=snapshot;HostNameInCertificate=c.example.com");
	Check(aliases->host == "h" && aliases->instance_name == "INST" && aliases->database == "d" &&
			  aliases->user == "u" && aliases->password == "p" && aliases->application_name == "My App" &&
			  aliases->default_schema == "s" && aliases->schema_filter == "^a" && aliases->table_filter == "b" &&
			  aliases->transaction_isolation == "snapshot" && aliases->host_name_in_certificate == "c.example.com",
		  "the ADO.NET spellings land in their fields, a named instance split off the host");
	auto quoted = Parse("Server=h;Database=d;User Id=u;Password={p;w=}}x}");
	Check(quoted->password == "p;w=}x", "a brace-quoted value keeps its ';' and '=', '}}' is a '}'");
	auto uri = Parse(
		"mssql://us%40er:p%3Aw@host%5CINST:1500/my%20db?encrypt=false&applicationname=a%20b&schema_filter=%5Edbo");
	Check(uri->user == "us@er" && uri->password == "p:w" && uri->host == "host" && uri->instance_name == "INST" &&
			  uri->port == 1500 && uri->database == "my db" && !uri->UsesTls() && uri->application_name == "a b" &&
			  uri->schema_filter == "^dbo",
		  "a URI's parts are URL-decoded and its parameters read");
	Check(Parse("mssql://u:p@ss@h/d")->password == "p@ss", "a URI's password may hold an unencoded '@'");
	Check(Refusal("") == "Connection string cannot be empty." &&
			  Refusal("Database=d;User Id=u;Password=p").find("Missing 'Server'") == 0 &&
			  Refusal("Server=h;User Id=u;Password=p") == "Missing 'Database' in connection string." &&
			  Refusal("Server=h;Database=d;Password=p") == "Missing 'User Id' in connection string." &&
			  Refusal("Server=h;Database=d;User Id=u") == "Missing 'Password' in connection string.",
		  "what is missing is named");
	Check(Refusal("Server=h;Database=d", true).empty(), "with Azure AD authentication no user or password is needed");
	Check(Parse("Server=h;Database=d;Trusted_Connection=yes")->auth_method != AuthMethod::SQL &&
			  Refusal("Server=h;Database=d;Trusted_Connection=yes;Password=p").find("'Password' cannot be combined") ==
				  0 &&
			  Refusal("Server=h;Database=d;authenticator=bogus").empty(),
		  "integrated authentication needs no password and refuses one");
	bool threw = false;
	try {
		MSSQLConnectionInfo::FromConnectionString("Server=h;Database=d;authenticator=bogus");
	} catch (std::exception &e) {
		threw = std::string(e.what()).find("Unsupported authenticator 'bogus'") != std::string::npos;
	}
	Check(threw, "an authenticator that is neither krb5 nor winsspi is refused by name");
}

}  // namespace

int main() {
	TestTrustServerCertificate();
	TestPort();
	TestNothingOfThePasswordIsQuoted();
	TestForms();
	std::cout << (failures ? "FAILED" : "all passed") << std::endl;
	return failures ? 1 : 0;
}
