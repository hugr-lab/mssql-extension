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
};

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
