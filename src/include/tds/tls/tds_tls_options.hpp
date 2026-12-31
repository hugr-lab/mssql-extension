//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// tds_tls_options.hpp
//
// What the TLS layer checks about the server's certificate (spec 074). Shared
// by the OpenSSL implementation and the wrapper that hides it, so it carries
// no OpenSSL types.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>

namespace duckdb {
namespace tds {

// How the TLS handshake's bytes travel (spec 098 D2a).
//   PreloginWrapped  TDS 7.x: inside TDS packets of type PRELOGIN, after the cleartext PRELOGIN exchange
//   Direct           TDS 8.0 (Encrypt=Strict): on the socket, before any TDS byte
// After the handshake both are the same: TLS records on the socket, TDS packets inside them.
enum class TlsFraming : uint8_t { PreloginWrapped, Direct };

struct TlsOptions {
	// TrustServerCertificate=false, the default: the server's certificate chain
	// must validate against the platform trust store and its subject must match
	// expected_host. TrustServerCertificate=true: any certificate is accepted;
	// the channel is still encrypted, what is given up is knowing who is at the
	// other end.
	bool verify_certificate = true;

	// HostNameInCertificate. Empty means the host the socket dialled -- after a
	// login-time routing hop, the routed host, exactly as SNI already does. An IP
	// literal is matched against iPAddress SANs. Ignored when not verifying.
	std::string expected_host;

	// Spec 098: the one ALPN protocol to offer, empty for none. TDS 8.0 (Encrypt=Strict) offers "tds/8.0".
	// A server that selects another protocol fails the handshake; one that selects none does not (SQL
	// Server 2025 completes the handshake either way, measured in E2).
	std::string alpn;

	// Spec 098 D6, TlsKeyExchange. Plain data: the TLS layer knows no policy name.
	//   require_tls13    refuse anything below TLS 1.3. A group list alone is no post-quantum policy: it does
	//                    not bind a TLS 1.2 key exchange that names no group (finite-field DHE, RSA key
	//                    transport), and a client offering only ML-KEM groups completed a TLS 1.2 handshake
	//                    on DHE-RSA (measured).
	//   groups           the key exchange groups to offer, OpenSSL's list syntax; empty = OpenSSL's default
	//   required_groups  colon-separated; when not empty the handshake fails unless the negotiated group is
	//                    one of them. Checked inside Handshake, before it reports success, so no caller can
	//                    send a login after a handshake that did not meet the policy.
	bool require_tls13 = false;
	std::string groups;
	std::string required_groups;

	// Spec 098 D3, ServerCertificate: the one certificate the server may present, in DER; empty for none.
	// When set it REPLACES the chain and name checks (verify_certificate and expected_host are not
	// consulted): an exact match of the certificate is a stronger statement of who the server is than a
	// chain to some CA, and it is the way to a server whose certificate has no CA at all. The file is read
	// once, when the connection's options are built (LoadCertificateFile), not at every login: the pool
	// must not go on reading a path that may since have been replaced. `pinned_certificate_source` is what
	// the user wrote, for messages.
	std::string pinned_certificate_der;
	std::string pinned_certificate_source;

	// mssql_windows_roots_only (spec 103): a self-signed certificate that is only in Windows' store of
	// intermediate certificates (CA) is no root, as for Windows itself. No effect elsewhere.
	bool windows_roots_only = true;
};

// Read a certificate file -- PEM, or DER (.cer / .der) -- for TlsOptions::pinned_certificate_der. False with
// `error` set when the file cannot be read (the system's reason is given) or does not hold exactly one
// certificate: a file of several PEM blocks (a chain, a bundle, a key beside it) is refused, not read for
// its first. `sha256` is its fingerprint in hex, for
// messages. Implemented beside the OpenSSL code (tds_tls_impl.cpp); it reads the local file through the C
// runtime and touches no network.
bool LoadCertificateFile(const std::string &path, std::string &der, std::string &sha256, std::string &error);

// Whether this build's OpenSSL takes `groups` as a key exchange group list (TlsOptions::groups). Asked when the
// connection's options are parsed, on a throwaway context and with no socket, so a mistyped name -- and
// TlsKeyExchange=pq on a build whose OpenSSL has no ML-KEM -- is refused before anything is dialled.
// TlsImpl::Initialize asks OpenSSL again for the connection itself. An empty list is taken.
bool CheckKeyExchangeGroups(const std::string &groups, std::string &error);

// What a connection's TLS handshake agreed on (spec 098 D5), for reporting: mssql_pool_stats shows the pool's
// most recent login's. `encrypted` false means the session runs without TLS (Encrypt=false) and the rest
// is empty. `key_exchange` is the group's name ("x25519", "X25519MLKEM768"), empty when the key exchange
// used none.
struct TlsSessionInfo {
	bool encrypted = false;
	std::string version;
	std::string cipher;
	std::string key_exchange;
};

}  // namespace tds
}  // namespace duckdb
