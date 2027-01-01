//===----------------------------------------------------------------------===//
//                         mssql extension
//
// tds/tls/tls_platform_trust_internal.hpp
//
// How tls_platform_trust.cpp judges a platform's certificate, for it and its test. Include it last: wincrypt.h
// defines macros named as OpenSSL's types (X509_NAME), which break an OpenSSL header read after it.
//===----------------------------------------------------------------------===//

#pragma once

#include "tds/tls/tls_platform_trust.hpp"

#ifdef _WIN32
#include <winsock2.h>

// After winsock2.h, which windows.h must not precede.
#include <wincrypt.h>
#endif

#ifdef __APPLE__
// After the OpenSSL headers, as cpp-httplib orders them.
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#endif

namespace duckdb {
namespace tds {
namespace tls {

//! Takes the denied out of the anchors, once every store is read: one could hide a trusted certificate of its name and
//! key, in a chain or in the store.
void DropDenied(PlatformTrust &trust);

#ifdef _WIN32
//! Every certificate of a store of distrust (Disallowed) is denied.
void ReadDisallowedStore(HCERTSTORE store, PlatformTrust &trust);

//! The certificates of Windows' ROOT or CA store, with what their properties say against them.
void ReadRootStore(HCERTSTORE store, PlatformTrust &trust);
void ReadIntermediateStore(HCERTSTORE store, PlatformTrust &trust);

//! Opens a store by its name, null when it cannot be opened. The caller closes it.
using StoreOpener = HCERTSTORE (*)(const wchar_t *name);

//! Disallowed, ROOT and CA. Without Disallowed nothing is read; ROOT or CA that does not open counts as empty.
void ReadStores(StoreOpener open, PlatformTrust &trust);
#endif

#ifdef __APPLE__
//! A certificate by its trust settings in the User and Admin domains (null: none there) and whether macOS ships it as
//! a root. A denial in either domain wins, also over the other's trust (spec 103 D13; macOS lets the user's settings
//! override the administrator's). Nor is the order of one array's entries kept: a denial that matches wins, where macOS
//! takes the first entry that matches. Both can only refuse more than macOS does.
void AddMacCertificate(SecCertificateRef cert, CFArrayRef user, CFArrayRef admin, bool system_root,
					   PlatformTrust &trust);
#endif

}  // namespace tls
}  // namespace tds
}  // namespace duckdb
