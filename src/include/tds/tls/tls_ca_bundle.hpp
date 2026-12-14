//===----------------------------------------------------------------------===//
//                         mssql extension
//
// tds/tls/tls_ca_bundle.hpp
//
// The distribution's CA bundle on Linux. OpenSSL's default paths are the OPENSSLDIR it was built with (/etc/ssl on
// the vcpkg build): `cert.pem` there, or the hashed links of `certs/`. A distribution that keeps neither -- Azure
// Linux (the `azure-cli` image of Container Apps and AKS jobs), the RHEL family -- left every certificate unverified
// ("unable to get local issuer certificate", measured in spec 096's lab, 2026-12-14). The bundle files Go's
// crypto/x509 reads on Linux (root_linux.go) are looked for as well, the first one found used: by the TDS tunnel beside
// the default paths, by the Azure AD token requests as their CA file. SSL_CERT_FILE / SSL_CERT_DIR, when set, stay
// the user's choice: nothing is added then. DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <vector>

namespace duckdb {
namespace tds {
namespace tls {

//! The bundle files looked for on Linux, in order (Go's list).
const std::vector<std::string> &LinuxCaBundleCandidates();

//! The first of `candidates` that is a regular, non-empty file this process can read; empty when none is, or when
//! SSL_CERT_FILE or SSL_CERT_DIR is set.
std::string FindCaBundle(const std::vector<std::string> &candidates);

//! FindCaBundle(LinuxCaBundleCandidates()) on Linux; empty elsewhere (Windows and macOS read their system stores).
std::string SystemCaBundle();

}  // namespace tls
}  // namespace tds
}  // namespace duckdb
