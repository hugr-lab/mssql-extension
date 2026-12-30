// test/cpp/test_spn_host_resolution.cpp
// issue: 259
// Unit tests for SpnHostResolver (issue #259, spec 103 D11).
//
// Active Directory registers SQL Server SPNs against the host's FQDN. Building
// the SPN by pasting the connection string's host into "MSSQLSvc/<host>:<port>"
// therefore produces something unmatchable the moment a user connects by IP --
// and the resulting KDC failure ("server not found in Kerberos database") says
// nothing about the address form being the cause.
//
// And the name reverse DNS gives is only taken if it resolves back to the
// address (spec 103 D11): the name picks the service a ticket is asked for.
//
// DNS is a stub (StubDns) but for 127.0.0.1, which the local hosts database
// resolves both ways on every platform CI runs on.
//
// Build + run: make test-cpp (this file is in STANDALONE_TEST_SOURCES).

#include <iostream>
#include <map>
#include <string>

#include "tds/auth/auth_strategy_factory.hpp"

using namespace duckdb;
using namespace duckdb::tds;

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

// PTR and A / AAAA records, and the questions asked of them.
class StubDns : public SpnHostResolver {
public:
	std::map<std::string, std::string> ptr;		   // address -> name
	std::map<std::string, std::string> addresses;  // name -> address
	bool reverse_down = false;
	bool forward_down = false;
	int asked = 0;

	std::string Resolve(const std::string &host) {
		return SpnHostResolver::Resolve(host, reason);
	}
	std::string reason;

protected:
	Lookup ReverseName(const std::string &ip, std::string &name, std::string &cause) override {
		asked++;
		if (reverse_down) {
			cause = "try again";
			return Lookup::Unknown;
		}
		auto it = ptr.find(ip);
		if (it == ptr.end()) {
			return Lookup::No;
		}
		name = it->second;
		return Lookup::Yes;
	}
	Lookup NameHasAddress(const std::string &name, const std::string &ip, std::string &cause) override {
		asked++;
		if (forward_down) {
			cause = "try again";
			return Lookup::Unknown;
		}
		auto it = addresses.find(name);
		return it != addresses.end() && it->second == ip ? Lookup::Yes : Lookup::No;
	}
};

// The two real lookups, one at a time.
class RealDns : public SpnHostResolver {
public:
	static bool HasAddress(const std::string &name, const std::string &ip) {
		RealDns dns;
		std::string cause;
		return dns.NameHasAddress(name, ip, cause) == Lookup::Yes;
	}
};

// A hostname is what AD registers against, so it must pass through untouched --
// and, importantly, without a lookup: resolving a name could follow a CNAME to
// a different canonical name and change an SPN that was already correct.
void TestHostnamePassesThroughUnchanged() {
	StubDns dns;
	CHECK(dns.Resolve("sqlhost.corp.example.com") == "sqlhost.corp.example.com");
	CHECK(dns.Resolve("sqlhost") == "sqlhost");
	CHECK(dns.Resolve("SQLHOST.CORP.EXAMPLE.COM") == "SQLHOST.CORP.EXAMPLE.COM");
	CHECK(dns.asked == 0);
	std::cout << "  [ok] a hostname passes through unchanged, unresolved" << std::endl;
}

// Short single-label hostnames -- the NetBIOS-style names a Windows shop
// actually uses, and the deployment integrated auth exists for.
//
// These are here because a "does this look like an address?" heuristic was
// briefly added to this function that refused any host made only of hex
// digits, dots and colons. db01, dc01, ad01 and cafe all match that, so
// ATTACH 'Server=db01;Trusted_Connection=yes' failed with "Cannot derive a
// Kerberos SPN from the IP address 'db01'" -- wrong about the input and the
// cause. Nothing else in the suite used a hex-only name, so nothing caught it.
void TestShortHexLookingHostnamesArePassedThrough() {
	StubDns dns;
	for (const char *name : {"db01", "dc01", "ad01", "cafe", "abe", "db", "feed"}) {
		CHECK(dns.Resolve(name) == name);
	}
	CHECK(dns.asked == 0);
	std::cout << "  [ok] short hex-looking hostnames (db01, dc01, ad01, ...) pass through as names" << std::endl;
}

// The reported case: an IPv4 literal must be turned into a name.
void TestIPv4LiteralIsReverseResolved() {
	SpnHostResolver dns;
	std::string reason;
	const std::string resolved = dns.Resolve("127.0.0.1", reason);
	CHECK(reason.empty());
	CHECK(!resolved.empty());
	CHECK(resolved != "127.0.0.1");					 // the whole point: no longer an address
	CHECK(resolved.find('/') == std::string::npos);	 // characters that would be
	CHECK(resolved.find(':') == std::string::npos);	 // invalid inside the derived
	CHECK(resolved.find('@') == std::string::npos);	 // "MSSQLSvc/<host>:<port>" SPN
	CHECK(resolved.back() != '.');					 // trailing DNS dot stripped
	std::cout << "  [ok] 127.0.0.1 reverse-resolves to '" << resolved << "' instead of staying an address" << std::endl;
}

// The real forward lookup compares addresses, an IPv4-mapped one as IPv4.
void TestForwardLookupComparesAddresses() {
	CHECK(RealDns::HasAddress("localhost", "127.0.0.1"));
	CHECK(RealDns::HasAddress("localhost", "::ffff:127.0.0.1"));
	CHECK(!RealDns::HasAddress("localhost", "192.0.2.111"));
	CHECK(!RealDns::HasAddress("localhost", "db01"));  // not an address
	std::cout << "  [ok] localhost has 127.0.0.1, mapped into IPv6 too, and not 192.0.2.111" << std::endl;
}

// What the dial takes for an address is one here too, whatever its spelling.
void TestNumericSpellingsAreAddresses() {
	StubDns dns;
	for (const char *ip : {"10.1.2.3", "167838211", "2001:db8::1"}) {
		CHECK(dns.Resolve(ip).empty());
		CHECK(dns.reason.find("no reverse DNS record") != std::string::npos);
	}
	CHECK(dns.asked == 3);
	std::cout << "  [ok] every numeric spelling is looked up as an address" << std::endl;
}

void TestConfirmedNameIsUsed() {
	for (const char *ip : {"10.1.2.3", "2001:db8::1"}) {
		StubDns dns;
		dns.ptr[ip] = "sql.corp.example.com";
		dns.addresses["sql.corp.example.com"] = ip;
		CHECK(DeriveDefaultSpn(ip, 1433, dns) == "MSSQLSvc/sql.corp.example.com:1433");
		CHECK(dns.asked == 2);
		CHECK(DeriveDefaultSpn(ip, 1434, dns) == "MSSQLSvc/sql.corp.example.com:1434");
		CHECK(dns.asked == 2);	// held
	}
	std::cout << "  [ok] a PTR name that resolves back to the address is the SPN's host, asked once" << std::endl;
}

// The error an address without a confirmed name is refused with.
std::string RefusalOf(SpnHostResolver &dns, const std::string &ip) {
	std::string spn, error;
	CHECK(!TryDeriveDefaultSpn(ip, 1433, dns, spn, error));
	CHECK(spn.empty());
	CHECK(error.find(ip) != std::string::npos);
	CHECK(error.find("service_principal_name") != std::string::npos);
	return error;
}

void TestUnconfirmedNameIsRefused() {
	StubDns dns;
	dns.ptr["10.1.2.3"] = "other.corp.example.com";
	dns.addresses["other.corp.example.com"] = "10.9.9.9";
	const std::string error = RefusalOf(dns, "10.1.2.3");
	CHECK(error.find("'other.corp.example.com' does not resolve back to it") != std::string::npos);
	// Not held: the record corrected, the next login is let in.
	dns.addresses["other.corp.example.com"] = "10.1.2.3";
	CHECK(dns.Resolve("10.1.2.3") == "other.corp.example.com");

	StubDns nowhere;  // the PTR name has no address at all
	nowhere.ptr["10.1.2.3"] = "gone.corp.example.com";
	CHECK(RefusalOf(nowhere, "10.1.2.3").find("'gone.corp.example.com' does not resolve back") != std::string::npos);
	std::cout << "  [ok] an address whose PTR name leads elsewhere is refused, naming both" << std::endl;
}

// A resolver that is down says nothing about the host: this login is refused with
// the cause, and the next one asks again.
void TestNoAnswerIsNotHeld() {
	StubDns dns;
	dns.ptr["10.1.2.3"] = "sql.corp.example.com";
	dns.addresses["sql.corp.example.com"] = "10.1.2.3";
	dns.reverse_down = true;
	CHECK(RefusalOf(dns, "10.1.2.3").find("reverse DNS lookup failed (try again)") != std::string::npos);
	dns.reverse_down = false;
	dns.forward_down = true;
	CHECK(RefusalOf(dns, "10.1.2.3").find("'sql.corp.example.com' failed (try again)") != std::string::npos);
	dns.forward_down = false;
	CHECK(dns.Resolve("10.1.2.3") == "sql.corp.example.com");
	CHECK(dns.reason.empty());
	std::cout << "  [ok] a lookup that failed refuses the login with its cause, and is asked again" << std::endl;
}

// An IP with no PTR record: an error that says what to do about it, rather than
// an SPN that cannot match.
void TestNoReverseRecordIsAnError() {
	StubDns dns;
	CHECK(dns.Resolve("192.0.2.111").empty());
	dns.ptr["192.0.2.111"] = "late.example.com";
	dns.addresses["late.example.com"] = "192.0.2.111";
	CHECK(dns.Resolve("192.0.2.111") ==
		  "late.example.com");	// asked again: macOS says the same of a DNS it cannot reach
	CHECK(RefusalOf(dns, "2001:db8::1").find("no reverse DNS record") != std::string::npos);
	std::cout << "  [ok] an address with no PTR record is refused, naming service_principal_name" << std::endl;
}

// Two catalogs, two resolvers: what one learned the other asks for itself.
void TestResolversShareNothing() {
	StubDns first, second;
	first.ptr["10.1.2.3"] = "a.example.com";
	first.addresses["a.example.com"] = "10.1.2.3";
	second.ptr["10.1.2.3"] = "b.example.com";
	second.addresses["b.example.com"] = "10.1.2.3";
	CHECK(first.Resolve("10.1.2.3") == "a.example.com");
	CHECK(second.Resolve("10.1.2.3") == "b.example.com");
	CHECK(second.asked == 2);
	std::cout << "  [ok] two resolvers share no answer" << std::endl;
}

void TestEmptyHostIsNotTouched() {
	StubDns dns;
	CHECK(dns.Resolve("").empty());
	CHECK(dns.asked == 0);
	std::cout << "  [ok] an empty host stays empty" << std::endl;
}

}  // namespace

int main() {
	std::cout << "test_spn_host_resolution (issue #259, spec 103 D11)" << std::endl;

	TestHostnamePassesThroughUnchanged();
	TestShortHexLookingHostnamesArePassedThrough();
	TestIPv4LiteralIsReverseResolved();
	TestForwardLookupComparesAddresses();
	TestNumericSpellingsAreAddresses();
	TestConfirmedNameIsUsed();
	TestUnconfirmedNameIsRefused();
	TestNoAnswerIsNotHeld();
	TestNoReverseRecordIsAnError();
	TestResolversShareNothing();
	TestEmptyHostIsNotTouched();

	std::cout << "All " << g_checks << " checks passed." << std::endl;
	return 0;
}
