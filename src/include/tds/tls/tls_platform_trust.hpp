//===----------------------------------------------------------------------===//
//                         mssql extension
//
// tds/tls/tls_platform_trust.hpp
//
// The platform's trust anchors (Windows, macOS) with its distrust kept (spec 103 D13). DuckDB-free.
//
// OpenSSL is given the anchors, and what the platform says against a certificate is held beside them and asked of the
// chain OpenSSL has built and accepted. A distrusted certificate is not merely left out of the anchors: the same root
// can come from OpenSSL's own paths (macOS keeps /etc/ssl/cert.pem), an intermediate or the server's own certificate
// from the server. Nor is it put into the store with a reject object: OpenSSL takes the first issuer of a name and
// key and looks no further, so a distrusted cross-certificate would hide the trusted root of the same name and key.
//
// Not covered:
//  - Microsoft's automatic disallowed list (disallowedcert.stl), a list of thumbprints and no certificate store, and
//    what Apple blocks inside macOS;
//  - a Windows ROOT or CA store that does not open, which is taken for an empty one (without Disallowed there are no
//    anchors here at all; httplib still adds its own to a token request, which Windows then checks itself);
//  - macOS settings bound to one application, and a whole domain of settings that macOS fails to read;
//  - two issuers of one name and key, one trusted and one restricted (for some hosts, until a date) or, in a file of
//    OpenSSL's own, distrusted: OpenSSL takes either, and the server can be refused;
//  - the same authority under another certificate: a rule is about one certificate, as in Windows' stores.
//===----------------------------------------------------------------------===//

#pragma once

#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <ctime>
#include <map>
#include <string>
#include <vector>

namespace duckdb {
namespace tds {
namespace tls {

//! What the platform says against one certificate, for TLS servers.
struct TrustRule {
	//! Not trusted, wherever it stands in a chain.
	bool denied = false;
	//! Windows: denied from this moment on, one still to come when the store was read.
	bool denied_from_set = false;
	time_t denied_from = 0;
	//! Windows, "NotBefore": what it issued after this moment is not trusted.
	bool until_set = false;
	time_t issued_until = 0;
	//! macOS: the hosts (CanonicalHost) it is denied for; and, when `limited`, the only ones it is an anchor for.
	std::vector<std::string> denied_hosts;
	bool limited = false;
	std::vector<std::string> hosts;
};

struct PlatformTrust {
	std::vector<X509 *> anchors;  // owned, as the next
	//! Windows: the self-signed ones of its CA store, which it does not take for roots.
	std::vector<X509 *> intermediate_self_signed;
	std::map<std::string, TrustRule> rules;	 // by TrustKey; those with something to say

	PlatformTrust() = default;
	PlatformTrust(const PlatformTrust &) = delete;
	PlatformTrust &operator=(const PlatformTrust &) = delete;
	~PlatformTrust();
};

//! What a certificate is known by: the SHA-256 of its signed part. Not of the whole, whose signature anyone can write
//! in a second form when it is ECDSA's: (r, n - s) for (r, s). Empty when it cannot be computed.
std::string TrustKey(const X509 *cert);

//! A host name in lower case, or an address by its bytes.
std::string CanonicalHost(const std::string &host);

//! Read once per process and shared by every connection: a change of the platform's settings is seen after a restart.
//! Empty on Linux, whose certificates are files (tls_ca_bundle.hpp).
const PlatformTrust &ReadPlatformTrust();

//! Adds the anchors to a context's store, by reference, and has the rules asked of every chain it verifies. `trust`
//! must outlive the context. Without `roots_only` (mssql_windows_roots_only) `intermediate_self_signed` are anchors
//! too.
void UsePlatformTrust(SSL_CTX *ssl_ctx, const PlatformTrust &trust, bool roots_only = true);

}  // namespace tls
}  // namespace tds
}  // namespace duckdb
