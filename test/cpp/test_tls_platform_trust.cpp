// test/cpp/test_tls_platform_trust.cpp
// The platform's trust with its distrust kept (tds/tls/tls_platform_trust.hpp, spec 103 D13).
//
// No server, no DuckDB, and nothing of this machine's trust settings is changed: the reading functions are given
// stores and settings made in memory, and each verdict is that of a TLS handshake in memory. Only with
// MSSQL_TEST_TRUST_STORE=1, set by ci.yml's Windows job, test CAs are put into the user's own CA and Disallowed stores,
// and taken out after; a run that crashes between leaves them there ("mssql-extension test CA, ...").

#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <iostream>
#include <string>
#include <vector>

#include "tds/tls/tls_platform_trust_internal.hpp"

using namespace duckdb::tds::tls;

static int g_failures = 0;

static void Check(bool ok, const std::string &what) {
	if (!ok) {
		++g_failures;
		std::cerr << "FAIL: " << what << std::endl;
	}
}

//! A certificate and its key, signed by `issuer`, or by itself.
struct Identity {
	EVP_PKEY *key = nullptr;
	X509 *cert = nullptr;

	//! `twin`: with that one's key.
	Identity(const std::string &name, bool ca, const Identity *issuer = nullptr, const Identity *twin = nullptr) {
		static long serial = 0;
		if (twin) {
			key = twin->key;
			EVP_PKEY_up_ref(key);
		} else {
			key = EVP_EC_gen("P-256");
		}
		cert = X509_new();
		X509_set_version(cert, 2);
		ASN1_INTEGER_set(X509_get_serialNumber(cert), ++serial);
		X509_gmtime_adj(X509_getm_notBefore(cert), -60);
		X509_gmtime_adj(X509_getm_notAfter(cert), 3600);
		X509_NAME_add_entry_by_txt(X509_get_subject_name(cert), "CN", MBSTRING_ASC,
								   reinterpret_cast<const unsigned char *>(name.c_str()), -1, -1, 0);
		X509_set_issuer_name(cert, X509_get_subject_name(issuer ? issuer->cert : cert));
		X509_set_pubkey(cert, key);
		X509_EXTENSION *ext =
			X509V3_EXT_conf_nid(nullptr, nullptr, NID_basic_constraints, ca ? "critical,CA:TRUE" : "CA:FALSE");
		X509_add_ext(cert, ext, -1);
		X509_EXTENSION_free(ext);
		if (!X509_sign(cert, issuer ? issuer->key : key, EVP_sha256())) {
			std::cerr << "could not sign a test certificate" << std::endl;
			std::exit(1);
		}
	}
	Identity(const Identity &) = delete;
	Identity &operator=(const Identity &) = delete;
	~Identity() {
		X509_free(cert);
		EVP_PKEY_free(key);
	}

	std::vector<unsigned char> Der() const {
		std::vector<unsigned char> der(static_cast<size_t>(i2d_X509(cert, nullptr)));
		unsigned char *out = der.data();
		i2d_X509(cert, &out);
		return der;
	}
};

static const char *const HOST = "sql.test.invalid";

struct Peer {
	const Identity &server;
	std::vector<const Identity *> sent;	  // its chain, without a root
	std::vector<const Identity *> paths;  // what OpenSSL's own paths hold, after the platform's
	const char *host = HOST;
};

//! What a client under this trust says of a server, in a handshake: "ok" or OpenSSL's reason.
static std::string Verify(const PlatformTrust &trust, const Peer &peer, bool roots_only = true) {
	SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
	SSL_CTX_set_verify(client_ctx, SSL_VERIFY_PEER, nullptr);
	UsePlatformTrust(client_ctx, trust, roots_only);
	for (const Identity *identity : peer.paths) {
		X509 *plain = X509_dup(identity->cert);
		X509_STORE_add_cert(SSL_CTX_get_cert_store(client_ctx), plain);
		X509_free(plain);
	}
	SSL_CTX *server_ctx = SSL_CTX_new(TLS_server_method());
	SSL_CTX_use_certificate(server_ctx, peer.server.cert);
	SSL_CTX_use_PrivateKey(server_ctx, peer.server.key);
	for (const Identity *identity : peer.sent) {
		SSL_CTX_add1_chain_cert(server_ctx, identity->cert);
	}
	SSL *client = SSL_new(client_ctx);
	SSL *server = SSL_new(server_ctx);
	X509_VERIFY_PARAM_set1_host(SSL_get0_param(client), peer.host, 0);
	BIO *client_end = nullptr;
	BIO *server_end = nullptr;
	BIO_new_bio_pair(&client_end, 0, &server_end, 0);
	SSL_set_bio(client, client_end, client_end);
	SSL_set_bio(server, server_end, server_end);
	SSL_set_connect_state(client);
	SSL_set_accept_state(server);
	int done = 0;
	for (int turn = 0; turn < 20 && done != 1; turn++) {
		done = SSL_do_handshake(client);
		if (done != 1 && SSL_get_error(client, done) != SSL_ERROR_WANT_READ) {
			break;
		}
		SSL_do_handshake(server);
	}
	const long result = SSL_get_verify_result(client);
	const std::string verdict = done == 1 && result == X509_V_OK ? "ok"
								: result != X509_V_OK			 ? X509_verify_cert_error_string(result)
																 : "the handshake failed";
	SSL_free(client);
	SSL_free(server);
	SSL_CTX_free(client_ctx);
	SSL_CTX_free(server_ctx);
	ERR_clear_error();
	return verdict;
}

static void CheckVerdict(const std::string &what, const std::string &got, const std::string &expected) {
	Check(got == expected, what + ": '" + got + "', expected '" + expected + "'");
}

static const char *const REJECTED = "certificate rejected";
static const char *const NOT_AN_ANCHOR = "unable to get local issuer certificate";

static std::string Key(const Identity &identity) {
	return TrustKey(identity.cert);
}

//! The same certificate with its ECDSA signature in the other form, (r, n - s): valid, and made without the key.
static void RewriteSignature(Identity &identity) {
	const ASN1_BIT_STRING *signature = nullptr;
	X509_get0_signature(&signature, nullptr, identity.cert);
	const unsigned char *in = ASN1_STRING_get0_data(signature);
	ECDSA_SIG *sig = d2i_ECDSA_SIG(nullptr, &in, ASN1_STRING_length(signature));
	EC_GROUP *group = EC_GROUP_new_by_curve_name(NID_X9_62_prime256v1);
	BIGNUM *s = BN_new();
	BN_sub(s, EC_GROUP_get0_order(group), ECDSA_SIG_get0_s(sig));
	ECDSA_SIG_set0(sig, BN_dup(ECDSA_SIG_get0_r(sig)), s);
	unsigned char *der = nullptr;
	const int size = i2d_ECDSA_SIG(sig, &der);
	ASN1_STRING_set(const_cast<ASN1_BIT_STRING *>(signature), der, size);
	OPENSSL_free(der);
	EC_GROUP_free(group);
	ECDSA_SIG_free(sig);
	// Parsed again, as a client gets it.
	const auto whole = identity.Der();
	const unsigned char *bytes = whole.data();
	X509_free(identity.cert);
	identity.cert = d2i_X509(nullptr, &bytes, static_cast<long>(whole.size()));
}

static void Trust(PlatformTrust &trust, const Identity &identity) {
	trust.anchors.push_back(X509_dup(identity.cert));
}

//! The rules over a chain, on every platform.
static void TestRules() {
	Identity ca("a test CA", true);
	Identity middle("an intermediate", true, &ca);
	Identity server(HOST, false, &middle);
	Identity other_ca("another CA", true);
	const Peer peer{server, {&middle}, {}};
	{
		PlatformTrust trust;
		CheckVerdict("no anchor", Verify(trust, peer), NOT_AN_ANCHOR);
		Trust(trust, ca);
		CheckVerdict("trusted", Verify(trust, peer), "ok");
		trust.rules[Key(other_ca)].denied = true;
		CheckVerdict("another one denied", Verify(trust, peer), "ok");
	}
	// Denied anywhere in the chain, whoever supplied it: the anchors, OpenSSL's paths, or the server.
	for (const Identity *denied : {&ca, &middle, &server}) {
		PlatformTrust trust;
		Trust(trust, ca);
		trust.rules[Key(*denied)].denied = true;
		CheckVerdict("denied", Verify(trust, peer), REJECTED);
		PlatformTrust from_paths;
		from_paths.rules[Key(*denied)].denied = true;
		CheckVerdict("denied, the root from OpenSSL's paths", Verify(from_paths, {server, {&middle}, {&ca}}), REJECTED);
	}
	// A denied certificate with a trusted twin, of its name and key, does not stand in the twin's way. The cross-
	// certificate is what the rules for US government machines keep in Disallowed.
	{
		Identity cross("a test CA", true, &other_ca, &ca);
		PlatformTrust trust;
		Trust(trust, ca);
		trust.rules[Key(cross)].denied = true;
		CheckVerdict("a denied cross-certificate", Verify(trust, peer), "ok");
		CheckVerdict("a denied cross-certificate the server sends", Verify(trust, {server, {&middle, &cross}, {}}),
					 "ok");
		Trust(trust, other_ca);
		CheckVerdict("a denied cross-certificate, its root trusted", Verify(trust, {server, {&middle, &cross}, {}}),
					 "ok");
	}
	{
		Identity renewed("a test CA", true, nullptr, &ca);
		PlatformTrust trust;
		Trust(trust, renewed);
		trust.rules[Key(ca)].denied = true;
		CheckVerdict("a denied root, renewed with its key", Verify(trust, peer), "ok");
	}
	{
		Identity renewed("an intermediate", true, &ca, &middle);
		PlatformTrust trust;
		Trust(trust, ca);
		trust.rules[Key(middle)].denied = true;
		CheckVerdict("a denied intermediate, the server sends the renewed one", Verify(trust, {server, {&renewed}, {}}),
					 "ok");
	}
	// The denied one is in a store of trust as well (Windows: in Disallowed and still in CA).
	{
		Identity renewed("an intermediate", true, &ca, &middle);
		PlatformTrust trust;
		Trust(trust, middle);
		Trust(trust, ca);
		trust.intermediate_self_signed.push_back(X509_dup(other_ca.cert));
		trust.rules[Key(middle)].denied = true;
		trust.rules[Key(other_ca)].denied = true;
		CheckVerdict("before it is dropped", Verify(trust, {server, {&renewed}, {}}), REJECTED);
		DropDenied(trust);
		Check(trust.anchors.size() == 1 && trust.intermediate_self_signed.empty(), "the denied are dropped");
		CheckVerdict("a denied intermediate of the store, renewed", Verify(trust, {server, {&renewed}, {}}), "ok");
		CheckVerdict("a denied intermediate of the store, sent", Verify(trust, peer), REJECTED);
	}
	// Denied, and sent with its signature rewritten.
	{
		Identity stolen(HOST, false, &middle);
		PlatformTrust trust;
		Trust(trust, ca);
		trust.rules[Key(stolen)].denied = true;
		const auto before = stolen.Der();
		RewriteSignature(stolen);
		Check(before != stolen.Der(), "the signature is rewritten");
		CheckVerdict("denied, its signature rewritten", Verify(trust, {stolen, {&middle}, {}}), REJECTED);
		trust.rules.clear();
		CheckVerdict("its signature rewritten", Verify(trust, {stolen, {&middle}, {}}), "ok");
	}
	Check(CanonicalHost("FD00:0:0:0:0:0:0:1") == CanonicalHost("fd00::1"), "one IPv6 address, two spellings");
	Check(CanonicalHost("fd00::1") != CanonicalHost("fd00::2"), "two IPv6 addresses");
	Check(CanonicalHost("SQL.Test.Invalid") == HOST, "a name in lower case");
	// Trusted for what it issued until a date; the test's certificates begin a minute ago.
	for (const int minutes : {-60, 60}) {
		PlatformTrust trust;
		Trust(trust, ca);
		auto &rule = trust.rules[Key(ca)];
		rule.until_set = true;
		rule.issued_until = std::time(nullptr) + minutes * 60;
		CheckVerdict("issued until " + std::to_string(minutes) + " minutes", Verify(trust, peer),
					 minutes > 0 ? "ok" : REJECTED);
	}
	// Denied from a date on, which comes while the process runs: the rule is the same, and still not dropped.
	for (const int minutes : {-1, 60}) {
		PlatformTrust trust;
		Trust(trust, ca);
		auto &rule = trust.rules[Key(ca)];
		rule.denied_from_set = true;
		rule.denied_from = std::time(nullptr) + minutes * 60;
		DropDenied(trust);
		CheckVerdict("denied from " + std::to_string(minutes) + " minutes", Verify(trust, peer),
					 minutes > 0 ? "ok" : REJECTED);
	}
	// An anchor for some hosts, and one denied for some.
	{
		PlatformTrust trust;
		Trust(trust, ca);
		auto &rule = trust.rules[Key(ca)];
		rule.limited = true;
		rule.hosts = {"other.test.invalid"};
		CheckVerdict("an anchor for another host", Verify(trust, peer), REJECTED);
		rule.hosts.push_back(CanonicalHost("SQL.test.invalid"));
		CheckVerdict("an anchor for this host", Verify(trust, peer), "ok");
		rule.denied_hosts = {HOST};
		CheckVerdict("denied for this host", Verify(trust, peer), REJECTED);
	}
	// A self-signed certificate of Windows' intermediate store (mssql_windows_roots_only).
	{
		PlatformTrust trust;
		trust.intermediate_self_signed.push_back(X509_dup(ca.cert));
		CheckVerdict("self-signed, not in ROOT", Verify(trust, peer), NOT_AN_ANCHOR);
		CheckVerdict("the same, the setting off", Verify(trust, peer, false), "ok");
		trust.rules[Key(ca)].denied = true;
		CheckVerdict("the same, denied", Verify(trust, peer, false), REJECTED);
	}
	// The host's name is still checked.
	{
		PlatformTrust trust;
		Trust(trust, ca);
		trust.rules[Key(other_ca)].denied = true;
		CheckVerdict("another name", Verify(trust, {server, {&middle}, {}, "other.test.invalid"}), "hostname mismatch");
	}
}

static std::vector<X509 *> CertificatesOf(SSL_CTX *ssl_ctx) {
	std::vector<X509 *> certs;
	STACK_OF(X509_OBJECT) *objects = X509_STORE_get0_objects(SSL_CTX_get_cert_store(ssl_ctx));
	for (int i = 0; i < sk_X509_OBJECT_num(objects); i++) {
		certs.push_back(X509_OBJECT_get0_X509(sk_X509_OBJECT_value(objects, i)));
	}
	std::sort(certs.begin(), certs.end());
	return certs;
}

//! Two connections share one list: the same objects, not two parses of the platform's store.
static void TestOneListPerProcess() {
	Check(&ReadPlatformTrust() == &ReadPlatformTrust(), "one list");
	SSL_CTX *first = SSL_CTX_new(TLS_client_method());
	SSL_CTX *second = SSL_CTX_new(TLS_client_method());
	UsePlatformTrust(first, ReadPlatformTrust());
	UsePlatformTrust(second, ReadPlatformTrust());
	const auto certs = CertificatesOf(first);
	Check(certs == CertificatesOf(second), "two contexts hold the same certificates");
#if defined(_WIN32) || defined(__APPLE__)
	Check(!certs.empty(), "the platform's store has anchors");
#else
	Check(certs.empty(), "no platform store on Linux");
#endif
	SSL_CTX_free(first);
	Check(certs == CertificatesOf(second), "a context that ends takes none of them along");
	SSL_CTX_free(second);
	std::cout << "platform anchors: " << ReadPlatformTrust().anchors.size()
			  << ", rules: " << ReadPlatformTrust().rules.size() << std::endl;
}

#ifdef _WIN32

static PCCERT_CONTEXT AddTo(HCERTSTORE store, const Identity &identity) {
	const auto der = identity.Der();
	PCCERT_CONTEXT added = nullptr;
	Check(CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, der.data(), static_cast<DWORD>(der.size()),
										   CERT_STORE_ADD_ALWAYS, &added) != 0,
		  "added to a store, error " + std::to_string(GetLastError()));
	return added;
}

static void SetProperty(PCCERT_CONTEXT cert, DWORD id, std::vector<BYTE> value) {
	CRYPT_DATA_BLOB blob;
	blob.cbData = static_cast<DWORD>(value.size());
	blob.pbData = value.data();
	Check(CertSetCertificateContextProperty(cert, id, 0, &blob) != 0,
		  "property " + std::to_string(id) + " set, error " + std::to_string(GetLastError()));
}

static std::vector<BYTE> Usages(std::vector<const char *> oids) {
	CERT_ENHKEY_USAGE usage;
	usage.cUsageIdentifier = static_cast<DWORD>(oids.size());
	usage.rgpszUsageIdentifier = const_cast<LPSTR *>(oids.data());
	DWORD size = 0;
	CryptEncodeObject(X509_ASN_ENCODING, X509_ENHANCED_KEY_USAGE, &usage, nullptr, &size);
	std::vector<BYTE> encoded(size);
	Check(CryptEncodeObject(X509_ASN_ENCODING, X509_ENHANCED_KEY_USAGE, &usage, encoded.data(), &size) != 0,
		  "usages encoded");
	encoded.resize(size);
	return encoded;
}

//! Now, moved by so many hours.
static std::vector<BYTE> Date(int hours) {
	FILETIME now;
	GetSystemTimeAsFileTime(&now);
	ULARGE_INTEGER ticks;
	ticks.LowPart = now.dwLowDateTime;
	ticks.HighPart = now.dwHighDateTime;
	ticks.QuadPart += static_cast<LONGLONG>(hours) * 3600 * 10000000;
	now.dwLowDateTime = ticks.LowPart;
	now.dwHighDateTime = ticks.HighPart;
	std::vector<BYTE> value(sizeof(now));
	std::memcpy(value.data(), &now, sizeof(now));
	return value;
}

static const char *const SERVER = "1.3.6.1.5.5.7.3.1";
static const char *const CODE_SIGNING = "1.3.6.1.5.5.7.3.3";
static const DWORD ENABLED_USAGES = 9;	   // CERT_ENHKEY_USAGE_PROP_ID
static const DWORD DISABLED_SINCE = 104;   // CERT_DISALLOWED_FILETIME_PROP_ID
static const DWORD ISSUED_UNTIL = 126;	   // CERT_NOT_BEFORE_FILETIME_PROP_ID
static const DWORD ISSUED_USAGES = 127;	   // CERT_NOT_BEFORE_ENHKEY_USAGE_PROP_ID
static const DWORD DISABLED_USAGES = 122;  // CERT_DISALLOWED_ENHKEY_USAGE_PROP_ID

struct Property {
	DWORD id;
	std::vector<BYTE> value;
};

static void CheckRoot(const std::string &what, const std::vector<Property> &properties, const std::string &expected) {
	Identity ca("a test CA", true);
	Identity leaf(HOST, false, &ca);
	HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
	PCCERT_CONTEXT cert = AddTo(store, ca);
	for (const auto &property : properties) {
		SetProperty(cert, property.id, property.value);
	}
	CertFreeCertificateContext(cert);
	PlatformTrust trust;
	ReadRootStore(store, trust);
	DropDenied(trust);
	CheckVerdict(what, Verify(trust, {leaf, {}, {}}),
				 expected == REJECTED && trust.anchors.empty() ? NOT_AN_ANCHOR : expected);
	CheckVerdict(what + ", and in OpenSSL's paths", Verify(trust, {leaf, {}, {&ca}}), expected);
	CertCloseStore(store, 0);
}

static void TestJudging() {
	CheckRoot("a root with no properties", {}, "ok");
	CheckRoot("enabled for servers", {{ENABLED_USAGES, Usages({CODE_SIGNING, SERVER})}}, "ok");
	CheckRoot("enabled for any usage", {{ENABLED_USAGES, Usages({"2.5.29.37.0"})}}, "ok");
	CheckRoot("enabled for code signing alone", {{ENABLED_USAGES, Usages({CODE_SIGNING})}}, REJECTED);
	CheckRoot("all purposes disabled", {{ENABLED_USAGES, Usages({})}}, REJECTED);
	CheckRoot("disabled", {{DISABLED_SINCE, Date(-1)}}, REJECTED);
	CheckRoot("disabled with no date", {{DISABLED_SINCE, std::vector<BYTE>(sizeof(FILETIME))}}, REJECTED);
	CheckRoot("to be disabled", {{DISABLED_SINCE, Date(1)}}, "ok");
	// The date is kept, from each store, the earlier of the two.
	{
		Identity ca("a test CA", true);
		PlatformTrust trust;
		for (const int hours : {2, 1, 3}) {
			HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
			PCCERT_CONTEXT cert = AddTo(store, ca);
			SetProperty(cert, DISABLED_SINCE, Date(hours));
			CertFreeCertificateContext(cert);
			ReadRootStore(store, trust);
			CertCloseStore(store, 0);
		}
		const TrustRule &rule = trust.rules[Key(ca)];
		const time_t left = rule.denied_from - std::time(nullptr);
		Check(!rule.denied && rule.denied_from_set && left > 3500 && left <= 3600, "to be disabled: the date is kept");
	}
	CheckRoot("disabled for servers", {{DISABLED_USAGES, Usages({SERVER})}}, REJECTED);
	CheckRoot("disabled for servers since", {{DISABLED_SINCE, Date(-1)}, {DISABLED_USAGES, Usages({SERVER})}},
			  REJECTED);
	// Microsoft's root program does this to roots that go on serving TLS.
	CheckRoot("disabled for code signing alone",
			  {{DISABLED_SINCE, Date(-1)}, {DISABLED_USAGES, Usages({CODE_SIGNING})}}, "ok");
	CheckRoot("nothing it issues from now on", {{ISSUED_UNTIL, Date(1)}}, "ok");
	CheckRoot("nothing it issued since", {{ISSUED_UNTIL, Date(-1)}}, REJECTED);
	CheckRoot("nothing it issued since, for servers", {{ISSUED_UNTIL, Date(-1)}, {ISSUED_USAGES, Usages({SERVER})}},
			  REJECTED);
	CheckRoot("nothing it issued since, for code signing alone",
			  {{ISSUED_UNTIL, Date(-1)}, {ISSUED_USAGES, Usages({CODE_SIGNING})}}, "ok");
	CheckRoot("a list that cannot be read", {{DISABLED_USAGES, {0xFF, 0x01}}}, REJECTED);

	// Disallowed: a root that is trusted elsewhere too, an intermediate, the server's own certificate.
	Identity ca("a test CA", true);
	Identity middle("an intermediate", true, &ca);
	Identity leaf(HOST, false, &middle);
	for (const Identity *distrusted : {&ca, &middle, &leaf}) {
		HCERTSTORE disallowed = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
		HCERTSTORE root = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
		CertFreeCertificateContext(AddTo(root, ca));
		CertFreeCertificateContext(AddTo(disallowed, *distrusted));
		PlatformTrust trust;
		ReadRootStore(root, trust);
		CheckVerdict("before it is disallowed", Verify(trust, {leaf, {&middle}, {}}), "ok");
		ReadDisallowedStore(disallowed, trust);
		CheckVerdict("in Disallowed", Verify(trust, {leaf, {&middle}, {}}), REJECTED);
		CertCloseStore(root, 0);
		CertCloseStore(disallowed, 0);
	}

	// In Disallowed and still in CA, read in ReadStores' order; the server sends the renewed one.
	{
		Identity renewed("an intermediate", true, &ca, &middle);
		Identity server(HOST, false, &renewed);
		HCERTSTORE disallowed = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
		HCERTSTORE root = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
		HCERTSTORE old = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
		CertFreeCertificateContext(AddTo(disallowed, middle));
		CertFreeCertificateContext(AddTo(root, ca));
		CertFreeCertificateContext(AddTo(old, middle));
		PlatformTrust trust;
		ReadDisallowedStore(disallowed, trust);
		ReadRootStore(root, trust);
		ReadIntermediateStore(old, trust);
		DropDenied(trust);
		CheckVerdict("in Disallowed and in CA, renewed", Verify(trust, {server, {&renewed}, {}}), "ok");
		CheckVerdict("in Disallowed and in CA, sent", Verify(trust, {server, {&middle}, {}}), REJECTED);
		CertCloseStore(disallowed, 0);
		CertCloseStore(root, 0);
		CertCloseStore(old, 0);
	}

	// The CA store: a self-signed certificate is no root, one with an issuer completes a chain.
	HCERTSTORE intermediates = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
	CertFreeCertificateContext(AddTo(intermediates, ca));
	CertFreeCertificateContext(AddTo(intermediates, middle));
	PlatformTrust trust;
	ReadIntermediateStore(intermediates, trust);
	CheckVerdict("a root in the CA store alone", Verify(trust, {leaf, {}, {}}), "unable to get issuer certificate");
	CheckVerdict("the same, the setting off", Verify(trust, {leaf, {}, {}}, false), "ok");
	CheckVerdict("an intermediate the server leaves out", Verify(trust, {leaf, {}, {&ca}}), "ok");
	CertCloseStore(intermediates, 0);
}

//! Stores that do not open. ROOT holds a root, CA the intermediate it issued, Disallowed nothing.
static void TestStoresThatDoNotOpen() {
	static HCERTSTORE disallowed, root, intermediates;
	disallowed = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
	root = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
	intermediates = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
	Identity ca("a test CA", true);
	Identity middle("an intermediate", true, &ca);
	Identity by_ca(HOST, false, &ca);
	Identity by_middle(HOST, false, &middle);
	CertFreeCertificateContext(AddTo(root, ca));
	CertFreeCertificateContext(AddTo(intermediates, middle));

	static const wchar_t *closed;
	const StoreOpener open = [](const wchar_t *name) -> HCERTSTORE {
		if (closed && std::wcscmp(name, closed) == 0) {
			return nullptr;
		}
		// Another handle of the store, for the reader to close.
		return CertDuplicateStore(std::wcscmp(name, L"Disallowed") == 0 ? disallowed
								  : std::wcscmp(name, L"ROOT") == 0		? root
																		: intermediates);
	};
	const struct {
		const wchar_t *closed;
		const char *what;
		size_t anchors;
		const char *directly;
		const char *through_middle;
	} cases[] = {{nullptr, "every store opens", 2, "ok", "ok"},
				 {L"Disallowed", "Disallowed does not open", 0, NOT_AN_ANCHOR, NOT_AN_ANCHOR},
				 {L"ROOT", "ROOT does not open", 1, NOT_AN_ANCHOR, "unable to get issuer certificate"},
				 {L"CA", "CA does not open", 1, "ok", NOT_AN_ANCHOR}};
	for (const auto &c : cases) {
		closed = c.closed;
		PlatformTrust trust;
		ReadStores(open, trust);
		Check(trust.anchors.size() == c.anchors, std::string(c.what) + ": " + std::to_string(trust.anchors.size()));
		CheckVerdict(c.what, Verify(trust, {by_ca, {}, {}}), c.directly);
		CheckVerdict(std::string(c.what) + ", an intermediate left out", Verify(trust, {by_middle, {}, {}}),
					 c.through_middle);
	}
	CertCloseStore(disallowed, 0);
	CertCloseStore(root, 0);
	CertCloseStore(intermediates, 0);
}

//! The user's real stores, by their names. ReadPlatformTrust reads once, so this runs before anything reads it.
static void TestRealStores() {
	const char *asked = std::getenv("MSSQL_TEST_TRUST_STORE");
	if (!asked || std::string(asked) != "1") {
		std::cout << "SKIPPED: the user's real stores (MSSQL_TEST_TRUST_STORE=1)" << std::endl;
		return;
	}
	Identity ca("mssql-extension test CA, disallowed", true);
	Identity disabled("mssql-extension test CA, disabled", true);
	Identity leaf(HOST, false, &ca);
	Identity other(HOST, false, &disabled);
	// CA, not ROOT: Windows asks the person at the screen before it adds a root. Each store is closed before the next
	// one is opened, which writes it.
	struct Entry {
		const wchar_t *store;
		const Identity *identity;
		bool disable;
	};
	const Entry entries[] = {{L"CA", &ca, false}, {L"Disallowed", &ca, false}, {L"CA", &disabled, true}};
	for (const auto &entry : entries) {
		HCERTSTORE store = CertOpenSystemStoreW(0, entry.store);
		PCCERT_CONTEXT cert = AddTo(store, *entry.identity);
		if (entry.disable) {
			SetProperty(cert, DISABLED_SINCE, Date(-1));
		}
		CertFreeCertificateContext(cert);
		CertCloseStore(store, 0);
	}
	ReadPlatformTrust();
	for (const auto &entry : entries) {
		HCERTSTORE store = CertOpenSystemStoreW(0, entry.store);
		const auto der = entry.identity->Der();
		PCCERT_CONTEXT wanted =
			CertCreateCertificateContext(X509_ASN_ENCODING, der.data(), static_cast<DWORD>(der.size()));
		PCCERT_CONTEXT found =
			CertFindCertificateInStore(store, X509_ASN_ENCODING, 0, CERT_FIND_EXISTING, wanted, nullptr);
		Check(found && CertDeleteCertificateFromStore(found), "taken out of the store");
		CertFreeCertificateContext(wanted);
		CertCloseStore(store, 0);
	}
	CheckVerdict("in the user's Disallowed store", Verify(ReadPlatformTrust(), {leaf, {}, {&ca}}), REJECTED);
	CheckVerdict("disabled in the user's CA store", Verify(ReadPlatformTrust(), {other, {}, {&disabled}}), REJECTED);
}

#elif defined(__APPLE__)

struct Setting {
	CFStringRef policy = nullptr;  // null: every policy
	int result = 0;				   // 0: no such key
	const char *host = nullptr;
	bool one_application = false;
	int key_usage = 0;
};

static CFArrayRef MakeSettings(const std::vector<Setting> &settings) {
	CFMutableArrayRef array = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
	for (const auto &setting : settings) {
		CFMutableDictionaryRef entry =
			CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		if (setting.policy) {
			SecPolicyRef policy = SecPolicyCreateWithProperties(setting.policy, nullptr);
			CFDictionarySetValue(entry, kSecTrustSettingsPolicy, policy);
			CFRelease(policy);
		}
		const std::pair<CFStringRef, int> numbers[] = {{kSecTrustSettingsResult, setting.result},
													   {kSecTrustSettingsKeyUsage, setting.key_usage}};
		for (const auto &number : numbers) {
			if (number.second) {
				CFNumberRef value = CFNumberCreate(nullptr, kCFNumberIntType, &number.second);
				CFDictionarySetValue(entry, number.first, value);
				CFRelease(value);
			}
		}
		if (setting.host) {
			CFStringRef host = CFStringCreateWithCString(nullptr, setting.host, kCFStringEncodingUTF8);
			CFDictionarySetValue(entry, kSecTrustSettingsPolicyString, host);
			CFRelease(host);
		}
		if (setting.one_application) {
			CFDictionarySetValue(entry, kSecTrustSettingsApplication, CFSTR("an application"));
		}
		CFArrayAppendValue(array, entry);
		CFRelease(entry);
	}
	return array;
}

struct MacCase {
	const char *what;
	const std::vector<Setting> *user;  // null: no settings in the domain
	const std::vector<Setting> *admin;
	bool system_root;
	const char *expected;
};

static void Judge(const Identity &identity, const MacCase &c, PlatformTrust &trust) {
	const auto der = identity.Der();
	CFDataRef data = CFDataCreate(nullptr, der.data(), static_cast<CFIndex>(der.size()));
	SecCertificateRef cert = SecCertificateCreateWithData(nullptr, data);
	CFArrayRef user = c.user ? MakeSettings(*c.user) : nullptr;
	CFArrayRef admin = c.admin ? MakeSettings(*c.admin) : nullptr;
	AddMacCertificate(cert, user, admin, c.system_root, trust);
	for (CFTypeRef owned : {static_cast<CFTypeRef>(user), static_cast<CFTypeRef>(admin), static_cast<CFTypeRef>(cert),
							static_cast<CFTypeRef>(data)}) {
		if (owned) {
			CFRelease(owned);
		}
	}
}

static void TestJudging() {
	const CFStringRef ssl = kSecPolicyAppleSSL;
	const CFStringRef mail = kSecPolicyAppleSMIME;
	const int root = kSecTrustSettingsResultTrustRoot;
	const int as_root = kSecTrustSettingsResultTrustAsRoot;
	const int deny = kSecTrustSettingsResultDeny;
	const int unspecified = kSecTrustSettingsResultUnspecified;

	const std::vector<Setting> always, trust_ssl{{ssl, root}}, trust_default{{ssl}}, trust_mail{{mail, root}},
		deny_ssl{{ssl, deny}}, deny_all{{nullptr, deny}}, deny_mail{{mail, deny}}, neither{{ssl, unspecified}},
		this_host{{ssl, root, HOST}}, other_host{{ssl, root, "other.test.invalid"}}, deny_this_host{{ssl, deny, HOST}},
		deny_other_host{{ssl, deny, "other.test.invalid"}}, one_application{{ssl, root, nullptr, true}},
		encrypts{{ssl, root, nullptr, false, kSecTrustSettingsKeyUseEnDecryptData}},
		signs{{ssl, root, nullptr, false, kSecTrustSettingsKeyUseSignCert}}, both{{nullptr, root}, {ssl, deny}},
		trust_as_root{{ssl, as_root}};

	const std::vector<MacCase> roots = {
		{"a root of macOS", nullptr, nullptr, true, "ok"},
		{"no settings", nullptr, nullptr, false, NOT_AN_ANCHOR},
		{"always trusted", &always, nullptr, false, "ok"},
		{"trusted for servers", &trust_ssl, nullptr, false, "ok"},
		{"trusted for servers by the administrator", nullptr, &trust_ssl, false, "ok"},
		{"trusted for servers, no result given", &trust_default, nullptr, false, "ok"},
		{"trusted for mail alone", &trust_mail, nullptr, false, NOT_AN_ANCHOR},
		{"neither trusted nor denied", &neither, nullptr, false, NOT_AN_ANCHOR},
		{"trusted for this host", &this_host, nullptr, false, "ok"},
		{"trusted for another host", &other_host, nullptr, false, REJECTED},
		{"trusted for another host, a root of macOS", &other_host, nullptr, true, "ok"},
		{"denied for this host, a root of macOS", &deny_this_host, nullptr, true, REJECTED},
		{"denied for another host, a root of macOS", &deny_other_host, nullptr, true, "ok"},
		{"trusted for one application", &one_application, nullptr, false, NOT_AN_ANCHOR},
		{"trusted to encrypt alone", &encrypts, nullptr, false, NOT_AN_ANCHOR},
		{"trusted to sign certificates", &signs, nullptr, false, "ok"},
		{"trusted as a non-root", &trust_as_root, nullptr, false, NOT_AN_ANCHOR},
		{"denied for servers", &deny_ssl, nullptr, false, REJECTED},
		{"denied for everything", &deny_all, nullptr, false, REJECTED},
		{"denied for mail alone, a root of macOS", &deny_mail, nullptr, true, "ok"},
		{"denied beside a trust for everything", &both, nullptr, false, REJECTED},
		{"denied by the administrator, trusted by the user", &trust_ssl, &deny_ssl, false, REJECTED},
		{"denied by the user, trusted by the administrator", &deny_ssl, &trust_ssl, false, REJECTED},
		{"a root of macOS the user denies", &deny_ssl, nullptr, true, REJECTED},
	};
	Identity ca("a test CA", true);
	Identity leaf(HOST, false, &ca);
	for (const auto &c : roots) {
		// As ReadPlatform does it: the certificate's settings first, then, if macOS ships it, as one of its roots.
		PlatformTrust trust;
		if (c.user || c.admin || !c.system_root) {
			Judge(ca, {c.what, c.user, c.admin, false, nullptr}, trust);
		}
		if (c.system_root) {
			Judge(ca, {c.what, nullptr, nullptr, true, nullptr}, trust);
		}
		const bool denied = std::string(c.expected) == REJECTED;
		CheckVerdict(c.what, Verify(trust, {leaf, {}, {}}),
					 denied && trust.anchors.empty() ? NOT_AN_ANCHOR : c.expected);
		if (denied) {
			// macOS ships its roots a second time in /etc/ssl/cert.pem.
			CheckVerdict(std::string(c.what) + ", and in OpenSSL's paths", Verify(trust, {leaf, {}, {&ca}}), REJECTED);
		}
	}

	// A server's own self-signed certificate, accepted for its host.
	Identity self(HOST, false);
	{
		PlatformTrust trust;
		Judge(self, {"", &this_host, nullptr, false, nullptr}, trust);
		CheckVerdict("a self-signed server trusted for its host", Verify(trust, {self, {}, {}}), "ok");
	}

	Identity middle("an intermediate", true, &ca);
	Identity server(HOST, false, &middle);
	{
		PlatformTrust trust;
		Judge(middle, {"", &trust_as_root, nullptr, false, nullptr}, trust);
		CheckVerdict("an intermediate trusted as a root", Verify(trust, {server, {}, {}}), "ok");
	}
	{
		PlatformTrust trust;
		Judge(middle, {"", &neither, nullptr, false, nullptr}, trust);
		CheckVerdict("an intermediate with neutral settings is no anchor", Verify(trust, {server, {}, {}}),
					 "unable to get issuer certificate");
		Judge(ca, {"", nullptr, nullptr, true, nullptr}, trust);
		CheckVerdict("an intermediate the server leaves out", Verify(trust, {server, {}, {}}), "ok");
	}
	{
		PlatformTrust trust;
		Judge(middle, {"", &deny_ssl, nullptr, false, nullptr}, trust);
		Judge(ca, {"", nullptr, nullptr, true, nullptr}, trust);
		CheckVerdict("a denied intermediate", Verify(trust, {server, {&middle}, {}}), REJECTED);
	}
}

static void TestRealStores() {}

#else

static void TestJudging() {}
static void TestRealStores() {}

#endif

int main() {
	TestRealStores();
	TestRules();
	TestJudging();
#ifdef _WIN32
	TestStoresThatDoNotOpen();
#endif
	TestOneListPerProcess();
	std::cout << (g_failures ? "FAILED" : "All tests passed") << std::endl;
	return g_failures ? 1 : 0;
}
