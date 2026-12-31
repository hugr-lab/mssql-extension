//===----------------------------------------------------------------------===//
//                         mssql extension
//
// tls_platform_trust.cpp
//===----------------------------------------------------------------------===//

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>

#include "tds/tls/tls_platform_trust_internal.hpp"

namespace duckdb {
namespace tds {
namespace tls {

PlatformTrust::~PlatformTrust() {
	for (X509 *cert : anchors) {
		X509_free(cert);
	}
	for (X509 *cert : intermediate_self_signed) {
		X509_free(cert);
	}
}

std::string TrustKey(const X509 *cert) {
	unsigned char *der = nullptr;
	const int size = i2d_X509(cert, &der);
	if (size <= 0) {
		ERR_clear_error();
		return std::string();
	}
	// Certificate ::= SEQUENCE { tbsCertificate SEQUENCE, ... }
	std::string key;
	const unsigned char *signed_part = der;
	long length = 0;
	int tag = 0;
	int tag_class = 0;
	// Exactly "constructed": not an error (0x80), nor BER's indefinite length (0x01), which gives none to hash.
	if (ASN1_get_object(&signed_part, &length, &tag, &tag_class, size) == V_ASN1_CONSTRUCTED) {
		const unsigned char *content = signed_part;
		if (ASN1_get_object(&content, &length, &tag, &tag_class, length) == V_ASN1_CONSTRUCTED) {
			unsigned char digest[EVP_MAX_MD_SIZE];
			unsigned int digest_size = 0;
			if (EVP_Digest(signed_part, static_cast<size_t>(content + length - signed_part), digest, &digest_size,
						   EVP_sha256(), nullptr) == 1) {
				key.assign(reinterpret_cast<char *>(digest), digest_size);
			}
		}
	}
	OPENSSL_free(der);
	ERR_clear_error();
	return key;
}

std::string CanonicalHost(const std::string &host) {
	ASN1_OCTET_STRING *address = a2i_IPADDRESS(host.c_str());
	if (address) {
		// An IPv6 address has many spellings. No name has a NUL.
		std::string bytes(1, '\0');
		bytes.append(reinterpret_cast<const char *>(ASN1_STRING_get0_data(address)),
					 static_cast<size_t>(ASN1_STRING_length(address)));
		ASN1_OCTET_STRING_free(address);
		return bytes;
	}
	ERR_clear_error();
	std::string name = host;
	for (char &c : name) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	return name;
}

static bool HasHost(const std::vector<std::string> &hosts, const std::string &host) {
	return std::find(hosts.begin(), hosts.end(), host) != hosts.end();
}

//! The name or address the certificate is checked against (TlsImpl sets it), canonical; empty for none.
static std::string ExpectedHost(X509_STORE_CTX *ctx) {
	X509_VERIFY_PARAM *param = X509_STORE_CTX_get0_param(ctx);
	const char *name = X509_VERIFY_PARAM_get0_host(param, 0);
	if (name) {
		return CanonicalHost(name);
	}
	char *address = X509_VERIFY_PARAM_get1_ip_asc(param);
	std::string host = address ? address : "";
	OPENSSL_free(address);
	return CanonicalHost(host);
}

//! Whether the platform lets the certificate at `depth` stand in a chain of `size` that serves `leaf`.
static bool Allows(const TrustRule &rule, int depth, int size, const X509 *leaf, const std::string &host) {
	if (rule.denied || HasHost(rule.denied_hosts, host)) {
		return false;
	}
	if (rule.denied_from_set && std::time(nullptr) >= rule.denied_from) {
		return false;
	}
	if (rule.limited && depth == size - 1 && !HasHost(rule.hosts, host)) {
		return false;
	}
	if (rule.until_set && depth > 0) {
		// 1: later. -2: a date that cannot be read.
		const int order = ASN1_TIME_cmp_time_t(X509_get0_notBefore(leaf), rule.issued_until);
		return order != 1 && order != -2;
	}
	return true;
}

//! OpenSSL's own verification, then the platform's rules.
static int VerifyChain(X509_STORE_CTX *ctx, void *arg) {
	const int verified = X509_verify_cert(ctx);
	if (verified != 1) {
		return verified;
	}
	int depth = 0;
	try {
		const auto &rules = reinterpret_cast<const PlatformTrust *>(arg)->rules;
		STACK_OF(X509) *chain = X509_STORE_CTX_get0_chain(ctx);
		const int size = sk_X509_num(chain);
		const std::string host = ExpectedHost(ctx);
		for (; depth < size; depth++) {
			const std::string key = TrustKey(sk_X509_value(chain, depth));
			const auto rule = rules.find(key);
			if (key.empty() ||
				(rule != rules.end() && !Allows(rule->second, depth, size, sk_X509_value(chain, 0), host))) {
				break;
			}
		}
		if (depth == size) {
			return 1;
		}
	} catch (...) {
		// Out of memory: not verified. No exception goes through OpenSSL.
	}
	X509_STORE_CTX_set_error_depth(ctx, depth);
	X509_STORE_CTX_set_error(ctx, X509_V_ERR_CERT_REJECTED);
	return 0;
}

void UsePlatformTrust(SSL_CTX *ssl_ctx, const PlatformTrust &trust, bool roots_only) {
	X509_STORE *store = SSL_CTX_get_cert_store(ssl_ctx);
	if (!store) {
		return;
	}
	for (X509 *cert : trust.anchors) {
		X509_STORE_add_cert(store, cert);  // a reference, not a copy; a duplicate is no error that matters
	}
	if (!roots_only) {
		for (X509 *cert : trust.intermediate_self_signed) {
			X509_STORE_add_cert(store, cert);
		}
	}
	ERR_clear_error();
	if (!trust.rules.empty()) {
		SSL_CTX_set_cert_verify_callback(ssl_ctx, VerifyChain, const_cast<PlatformTrust *>(&trust));
	}
}

void DropDenied(PlatformTrust &trust) {
	for (auto *list : {&trust.anchors, &trust.intermediate_self_signed}) {
		// The denied go to the end first: TrustKey can throw, and every certificate must then be in the list once.
		size_t kept = 0;
		for (size_t i = 0; i < list->size(); i++) {
			const auto rule = trust.rules.find(TrustKey((*list)[i]));
			if (rule == trust.rules.end() || !rule->second.denied) {
				std::swap((*list)[kept++], (*list)[i]);
			}
		}
		for (size_t i = kept; i < list->size(); i++) {
			X509_free((*list)[i]);
		}
		list->resize(kept);
	}
}

#if defined(_WIN32) || defined(__APPLE__)

//! Null for one OpenSSL cannot read, which then can stand in no chain either.
static X509 *ParseDer(const unsigned char *der, long size) {
	X509 *cert = d2i_X509(nullptr, &der, size);
	ERR_clear_error();
	return cert;
}

#endif

#ifdef _WIN32

// Not in the headers of every toolchain (Rtools 4.2's MinGW).
#ifndef CERT_DISALLOWED_FILETIME_PROP_ID
#define CERT_DISALLOWED_FILETIME_PROP_ID 104
#endif
#ifndef CERT_DISALLOWED_ENHKEY_USAGE_PROP_ID
#define CERT_DISALLOWED_ENHKEY_USAGE_PROP_ID 122
#endif
#ifndef CERT_NOT_BEFORE_FILETIME_PROP_ID
#define CERT_NOT_BEFORE_FILETIME_PROP_ID 126
#endif
#ifndef CERT_NOT_BEFORE_ENHKEY_USAGE_PROP_ID
#define CERT_NOT_BEFORE_ENHKEY_USAGE_PROP_ID 127
#endif

//! False when it is not there. One that is there and cannot be read gives an empty value, which every caller takes
//! against the certificate.
static bool ReadProperty(PCCERT_CONTEXT cert, DWORD id, std::vector<BYTE> &value) {
	value.clear();
	DWORD size = 0;
	if (!CertGetCertificateContextProperty(cert, id, nullptr, &size)) {
		return false;
	}
	value.resize(size);
	if (size == 0 || !CertGetCertificateContextProperty(cert, id, value.data(), &size)) {
		size = 0;
	}
	value.resize(size);
	return true;
}

enum class UsageList { Unreadable, Empty, WithServerAuth, WithoutServerAuth };

//! An encoded list of enhanced key usages.
static UsageList ReadUsages(const std::vector<BYTE> &encoded) {
	if (encoded.empty()) {
		return UsageList::Unreadable;
	}
	DWORD size = 0;
	if (!CryptDecodeObject(X509_ASN_ENCODING, X509_ENHANCED_KEY_USAGE, encoded.data(),
						   static_cast<DWORD>(encoded.size()), 0, nullptr, &size)) {
		return UsageList::Unreadable;
	}
	// The structure points into its own memory: pointers must be aligned.
	std::vector<void *> memory(size / sizeof(void *) + 1);
	auto usages = reinterpret_cast<CERT_ENHKEY_USAGE *>(memory.data());
	if (!CryptDecodeObject(X509_ASN_ENCODING, X509_ENHANCED_KEY_USAGE, encoded.data(),
						   static_cast<DWORD>(encoded.size()), 0, usages, &size)) {
		return UsageList::Unreadable;
	}
	if (usages->cUsageIdentifier == 0) {
		return UsageList::Empty;
	}
	for (DWORD i = 0; i < usages->cUsageIdentifier; i++) {
		const char *oid = usages->rgpszUsageIdentifier[i];
		if (std::strcmp(oid, szOID_PKIX_KP_SERVER_AUTH) == 0 || std::strcmp(oid, "2.5.29.37.0") == 0) {
			return UsageList::WithServerAuth;
		}
	}
	return UsageList::WithoutServerAuth;
}

//! 100 ns since 1601. False for a value that is no date.
static bool ReadTicks(const std::vector<BYTE> &value, ULONGLONG &ticks) {
	FILETIME time;
	if (value.size() != sizeof(time)) {
		return false;
	}
	std::memcpy(&time, value.data(), sizeof(time));
	ticks = (static_cast<ULONGLONG>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
	return true;
}

//! Ticks as seconds since 1970, 0 for what is before.
static time_t ToTime(ULONGLONG ticks) {
	const ULONGLONG seconds = ticks / 10000000;
	const ULONGLONG epoch = 11644473600ULL;	 // 1970, in seconds since 1601
	return seconds > epoch ? static_cast<time_t>(seconds - epoch) : 0;
}

//! Keeps the earlier of two dates.
static void KeepEarlier(bool &set, time_t &kept, time_t date) {
	kept = set && kept < date ? kept : date;
	set = true;
}

//! What a certificate's properties in a store say against it. A restriction comes as a date and the usages it is
//! for, without which it is for all of them: Microsoft's root program restricts some roots for code signing alone,
//! and those stay good for TLS servers.
static void ReadProperties(PCCERT_CONTEXT cert, TrustRule &rule) {
	std::vector<BYTE> value;
	const auto applies = [&](DWORD usages_id) {
		return !ReadProperty(cert, usages_id, value) || ReadUsages(value) != UsageList::WithoutServerAuth;
	};
	ULONGLONG ticks = 0;

	// The usages it is enabled for, when they are restricted; an empty list is "disable all purposes".
	if (ReadProperty(cert, CERT_ENHKEY_USAGE_PROP_ID, value) && ReadUsages(value) != UsageList::WithServerAuth) {
		rule.denied = true;
	}
	// Disabled: since a date, or, by usages with no date, always.
	const bool dated = ReadProperty(cert, CERT_DISALLOWED_FILETIME_PROP_ID, value);
	const bool date_read = dated && ReadTicks(value, ticks);
	const bool by_usage = ReadProperty(cert, CERT_DISALLOWED_ENHKEY_USAGE_PROP_ID, value);
	if ((dated || by_usage) && applies(CERT_DISALLOWED_ENHKEY_USAGE_PROP_ID)) {
		if (!date_read || ToTime(ticks) <= std::time(nullptr)) {
			rule.denied = true;
		} else {
			// The rules are read once: the date may come while the process runs.
			KeepEarlier(rule.denied_from_set, rule.denied_from, ToTime(ticks));
		}
	}
	// Not trusted for what it issues after a date.
	if (ReadProperty(cert, CERT_NOT_BEFORE_FILETIME_PROP_ID, value)) {
		const bool read = ReadTicks(value, ticks);
		if (applies(CERT_NOT_BEFORE_ENHKEY_USAGE_PROP_ID)) {
			KeepEarlier(rule.until_set, rule.issued_until, read ? ToTime(ticks) : 0);
		}
	}
}

void ReadDisallowedStore(HCERTSTORE store, PlatformTrust &trust) {
	PCCERT_CONTEXT cert = nullptr;
	while ((cert = CertEnumCertificatesInStore(store, cert)) != nullptr) {
		X509 *x509 = ParseDer(cert->pbCertEncoded, static_cast<long>(cert->cbCertEncoded));
		if (x509) {
			trust.rules[TrustKey(x509)].denied = true;
			X509_free(x509);
		}
	}
}

static void ReadTrustedStore(HCERTSTORE store, bool intermediate, PlatformTrust &trust) {
	PCCERT_CONTEXT cert = nullptr;
	while ((cert = CertEnumCertificatesInStore(store, cert)) != nullptr) {
		X509 *x509 = ParseDer(cert->pbCertEncoded, static_cast<long>(cert->cbCertEncoded));
		if (!x509) {
			continue;
		}
		TrustRule rule;
		ReadProperties(cert, rule);
		if (rule.denied || rule.denied_from_set || rule.until_set) {
			auto &kept = trust.rules[TrustKey(x509)];
			kept.denied = kept.denied || rule.denied;
			if (rule.denied_from_set) {
				KeepEarlier(kept.denied_from_set, kept.denied_from, rule.denied_from);
			}
			if (rule.until_set) {
				KeepEarlier(kept.until_set, kept.issued_until, rule.issued_until);
			}
		}
		if (intermediate && X509_self_signed(x509, 0) == 1) {
			trust.intermediate_self_signed.push_back(x509);
		} else {
			// One that is not self-signed ends no chain: OpenSSL goes on to its root.
			trust.anchors.push_back(x509);
		}
	}
}

void ReadRootStore(HCERTSTORE store, PlatformTrust &trust) {
	ReadTrustedStore(store, false, trust);
}

void ReadIntermediateStore(HCERTSTORE store, PlatformTrust &trust) {
	ReadTrustedStore(store, true, trust);
}

void ReadStores(StoreOpener open, PlatformTrust &trust) {
	HCERTSTORE disallowed = open(L"Disallowed");
	if (!disallowed) {
		return;	 // what Windows distrusts is not known: no anchors, rather than one of those
	}
	ReadDisallowedStore(disallowed, trust);
	CertCloseStore(disallowed, 0);
	if (HCERTSTORE root = open(L"ROOT")) {
		ReadRootStore(root, trust);
		CertCloseStore(root, 0);
	}
	if (HCERTSTORE intermediate = open(L"CA")) {
		ReadIntermediateStore(intermediate, trust);
		CertCloseStore(intermediate, 0);
	}
}

//! Read-only: CertOpenSystemStoreW asks for write access too, which App Service's sandbox denies.
static HCERTSTORE OpenUserStore(const wchar_t *name) {
	return CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER | CERT_STORE_READONLY_FLAG,
						 name);
}

static void ReadPlatform(PlatformTrust &trust) {
	ReadStores(OpenUserStore, trust);
}

#elif defined(__APPLE__)

//! What the trust settings of a certificate say about TLS servers.
struct MacSettings {
	bool trusted = false;
	bool denied = false;
	std::vector<std::string> hosts;
	std::vector<std::string> denied_hosts;
};

static bool IsServerPolicy(CFTypeRef policy) {
	if (!policy || CFGetTypeID(policy) != SecPolicyGetTypeID()) {
		return false;
	}
	CFDictionaryRef properties = SecPolicyCopyProperties(reinterpret_cast<SecPolicyRef>(const_cast<void *>(policy)));
	if (!properties) {
		return false;
	}
	CFTypeRef oid = CFDictionaryGetValue(properties, kSecPolicyOid);
	const bool ssl = oid && CFEqual(oid, kSecPolicyAppleSSL);
	CFRelease(properties);
	return ssl;
}

//! False when the key is absent or no number.
static bool ReadNumber(CFDictionaryRef setting, CFStringRef key, SInt32 &number) {
	CFTypeRef value = CFDictionaryGetValue(setting, key);
	return value && CFGetTypeID(value) == CFNumberGetTypeID() &&
		   CFNumberGetValue(reinterpret_cast<CFNumberRef>(value), kCFNumberSInt32Type, &number);
}

//! Empty for what is no text or longer than a host name can be; it then matches no host.
static std::string ReadText(CFDictionaryRef setting, CFStringRef key) {
	CFTypeRef value = CFDictionaryGetValue(setting, key);
	char text[1024];
	if (!value || CFGetTypeID(value) != CFStringGetTypeID() ||
		!CFStringGetCString(reinterpret_cast<CFStringRef>(value), text, sizeof(text), kCFStringEncodingUTF8)) {
		return std::string();
	}
	return text;
}

static void ReadSettings(CFArrayRef settings, bool self_signed, MacSettings &read) {
	if (!settings) {
		return;
	}
	const CFIndex count = CFArrayGetCount(settings);
	if (count == 0) {
		// "An empty Trust Settings array means always trust this cert", as a root.
		read.trusted = read.trusted || self_signed;
	}
	for (CFIndex i = 0; i < count; i++) {
		auto setting = reinterpret_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(settings, i));
		if (CFDictionaryContainsKey(setting, kSecTrustSettingsPolicy) &&
			!IsServerPolicy(CFDictionaryGetValue(setting, kSecTrustSettingsPolicy))) {
			continue;
		}
		if (CFDictionaryContainsKey(setting, kSecTrustSettingsApplication)) {
			continue;
		}
		const bool one_host = CFDictionaryContainsKey(setting, kSecTrustSettingsPolicyString);
		const std::string host = one_host ? ReadText(setting, kSecTrustSettingsPolicyString) : std::string();
		SInt32 result = kSecTrustSettingsResultTrustRoot;  // the default of an absent one
		ReadNumber(setting, kSecTrustSettingsResult, result);
		if (result == kSecTrustSettingsResultDeny) {
			if (!host.empty()) {
				read.denied_hosts.push_back(CanonicalHost(host));
			} else {
				read.denied = true;	 // for every host, or for one that cannot be read
			}
			continue;
		}
		SInt32 usage = 0;
		if (ReadNumber(setting, kSecTrustSettingsKeyUsage, usage) && !(usage & kSecTrustSettingsKeyUseSignCert)) {
			continue;  // not trusted to sign certificates
		}
		// One is for roots alone, the other for the rest alone.
		if (result != (self_signed ? kSecTrustSettingsResultTrustRoot : kSecTrustSettingsResultTrustAsRoot)) {
			continue;
		}
		if (one_host) {
			read.hosts.push_back(CanonicalHost(host));
		} else {
			read.trusted = true;
		}
	}
}

void AddMacCertificate(SecCertificateRef cert, CFArrayRef user, CFArrayRef admin, bool system_root,
					   PlatformTrust &trust) {
	CFDataRef der = SecCertificateCopyData(cert);
	if (!der) {
		return;
	}
	X509 *x509 = ParseDer(CFDataGetBytePtr(der), static_cast<long>(CFDataGetLength(der)));
	CFRelease(der);
	if (!x509) {
		return;
	}
	const bool self_signed = X509_self_signed(x509, 0) == 1;
	const std::string key = TrustKey(x509);
	MacSettings read;
	ReadSettings(user, self_signed, read);
	ReadSettings(admin, self_signed, read);
	const bool trusted = system_root || read.trusted;

	const auto known = trust.rules.find(key);
	if (read.denied || (known != trust.rules.end() && known->second.denied)) {
		trust.rules[key].denied = true;
		X509_free(x509);  // no anchor: it could hide a trusted one of its name and key
		return;
	}
	if (!read.denied_hosts.empty()) {
		trust.rules[key].denied_hosts = read.denied_hosts;
	}
	if (self_signed && !trusted && read.hosts.empty()) {
		X509_free(x509);
		return;
	}
	if (self_signed && !trusted) {
		// An anchor for the hosts it was accepted for ("always trust" in a browser's dialog).
		auto &rule = trust.rules[key];
		rule.limited = true;
		rule.hosts = read.hosts;
	} else if (self_signed && known != trust.rules.end()) {
		known->second.limited = false;	// a root of macOS as well
	}
	if (!self_signed && trusted) {
		// OpenSSL ends a chain at a certificate that is not self-signed only when it is trusted by name. One that is
		// not trusted, or for some hosts alone, is of use still, between a server's certificate and its root.
		X509_add1_trust_object(x509, OBJ_nid2obj(NID_server_auth));
	}
	trust.anchors.push_back(x509);
}

//! Null for none in the domain. `readable` turns false when they are there and cannot be read.
static CFArrayRef CopySettings(SecCertificateRef cert, SecTrustSettingsDomain domain, bool &readable) {
	CFArrayRef settings = nullptr;
	const OSStatus status = SecTrustSettingsCopyTrustSettings(cert, domain, &settings);
	if (status == errSecSuccess) {
		return settings;
	}
	if (settings) {
		CFRelease(settings);
	}
	if (status != errSecItemNotFound && status != errSecNoTrustSettings) {
		readable = false;
	}
	return nullptr;
}

static void ReadListed(SecCertificateRef cert, PlatformTrust &trust) {
	bool readable = true;
	CFArrayRef user = CopySettings(cert, kSecTrustSettingsDomainUser, readable);
	CFArrayRef admin = CopySettings(cert, kSecTrustSettingsDomainAdmin, readable);
	if (!readable) {
		// It has settings, and they may be a denial.
		CFMutableDictionaryRef deny =
			CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		const SInt32 result = kSecTrustSettingsResultDeny;
		CFNumberRef value = CFNumberCreate(nullptr, kCFNumberSInt32Type, &result);
		CFDictionarySetValue(deny, kSecTrustSettingsResult, value);
		CFRelease(value);
		const void *entries[] = {deny};
		CFArrayRef denial = CFArrayCreate(nullptr, entries, 1, &kCFTypeArrayCallBacks);
		CFRelease(deny);
		AddMacCertificate(cert, denial, nullptr, false, trust);
		CFRelease(denial);
	} else {
		AddMacCertificate(cert, user, admin, false, trust);
	}
	if (user) {
		CFRelease(user);
	}
	if (admin) {
		CFRelease(admin);
	}
}

static void ReadPlatform(PlatformTrust &trust) {
	// The System domain last: what macOS ships, read-only, each "always trust" (an empty array; asking for every one
	// takes 66 ms). What the other two say of such a root is known by then.
	for (SecTrustSettingsDomain domain :
		 {kSecTrustSettingsDomainUser, kSecTrustSettingsDomainAdmin, kSecTrustSettingsDomainSystem}) {
		CFArrayRef certs = nullptr;
		if (SecTrustSettingsCopyCertificates(domain, &certs) == errSecSuccess && certs) {
			const CFIndex count = CFArrayGetCount(certs);
			for (CFIndex i = 0; i < count; i++) {
				auto cert = reinterpret_cast<SecCertificateRef>(const_cast<void *>(CFArrayGetValueAtIndex(certs, i)));
				if (domain == kSecTrustSettingsDomainSystem) {
					AddMacCertificate(cert, nullptr, nullptr, true, trust);
				} else {
					ReadListed(cert, trust);
				}
			}
		}
		if (certs) {
			CFRelease(certs);
		}
	}
}

#else

static void ReadPlatform(PlatformTrust &) {}

#endif

const PlatformTrust &ReadPlatformTrust() {
	static std::once_flag once;
	static const PlatformTrust *trust = nullptr;  // never freed: a connection may outlive the static objects
	std::call_once(once, []() {
		std::unique_ptr<PlatformTrust> read(new PlatformTrust());
		ReadPlatform(*read);
		DropDenied(*read);
		trust = read.release();
	});
	return *trust;
}

}  // namespace tls
}  // namespace tds
}  // namespace duckdb
