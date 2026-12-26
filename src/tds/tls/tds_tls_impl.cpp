//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// tds_tls_impl.cpp
//
// TLS implementation using OpenSSL. This file is compiled into a static
// library (mssql_tls) which is linked into the loadable extension with
// all OpenSSL symbols hidden to avoid conflicts.
//===----------------------------------------------------------------------===//

#include "tds/tls/tds_tls_impl.hpp"
#include "tds/tls/tls_ca_bundle.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>

// After winsock2.h (the blank line keeps clang-format from sorting it first):
// wincrypt.h is where the ROOT / CA store enumeration for spec 074 lives.
#include <wincrypt.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
// MSG_NOSIGNAL prevents SIGPIPE on Linux; macOS uses SO_NOSIGPIPE instead
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#endif

#ifdef __APPLE__
// After the OpenSSL headers, as cpp-httplib orders them.
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#endif

namespace duckdb {
namespace tds {

// Debug logging controlled by MSSQL_DEBUG environment variable
static int GetMssqlDebugLevel() {
	static const int level = []() {
		const char *env = std::getenv("MSSQL_DEBUG");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

#define MSSQL_TLS_DEBUG_LOG(lvl, fmt, ...)                           \
	do {                                                             \
		if (GetMssqlDebugLevel() >= lvl)                             \
			fprintf(stderr, "[MSSQL TLS] " fmt "\n", ##__VA_ARGS__); \
	} while (0)

// =============================================================================
// Internal implementation structure - must be defined before BIO callbacks
// =============================================================================

struct TlsImplContext {
	SSL_CTX *ssl_ctx;
	SSL *ssl;
	BIO *bio;

	bool initialized;
	bool handshake_complete;
	int socket_fd;
	std::string last_error;
	int last_error_code;

	// Custom I/O callbacks for TDS-wrapped TLS
	TlsSendCallback send_callback;
	TlsRecvCallback recv_callback;
	int current_timeout_ms;	 // Timeout for current operation
	//! The direct socket read saw end-of-stream (recv() == 0): the peer is gone.
	//! Recorded by the BIO itself because errno says nothing about it -- recv()
	//! returning 0 does not set errno, and a 1 s read slice that timed out just
	//! before leaves EAGAIN there, which Receive read as one more timeout and
	//! the caller waited forever (issue #456).
	bool peer_eof = false;
	//! The SO_RCVTIMEO the socket was last given, in ms; -1 for none yet. A scan reads every packet with
	//! the same timeout, and setting it again each time was 8-9% of a read's CPU (profiled 2026-12-24).
	//! Nothing else sets the option on this socket; a new socket (WrapSocket) and Close forget it.
	int socket_recv_timeout_ms = -1;

	// Spec 074: the certificate policy Initialize() was given, and the name the
	// certificate is matched against (resolved in WrapSocket, kept for messages).
	bool verify_certificate;
	std::string expected_host;

	// Spec 098: the ALPN protocol offered ("" for none).
	std::string alpn;

	// Spec 098 D6: the groups the negotiated key exchange must be one of, colon-separated ("" for any).
	std::string required_groups;

	// Spec 098 D3: the pinned certificate (DER) and what the user called it; empty for none.
	std::string pinned_certificate_der;
	std::string pinned_certificate_source;

	// Spec 098: set while Handshake runs on the socket itself (no callbacks: TDS 8.0's framing). The socket
	// is a blocking one, so the BIO's read waits for it to be readable up to this deadline first; without
	// that a server that never answers held recv() until it hung up, whatever the handshake's timeout said.
	bool direct_handshake = false;
	std::chrono::steady_clock::time_point handshake_deadline;

	TlsImplContext()
		: ssl_ctx(nullptr),
		  ssl(nullptr),
		  bio(nullptr),
		  initialized(false),
		  handshake_complete(false),
		  socket_fd(-1),
		  last_error_code(0),
		  current_timeout_ms(30000),
		  verify_certificate(true) {}

	~TlsImplContext() {
		if (ssl) {
			SSL_free(ssl);	// This also frees the BIO attached to SSL
			ssl = nullptr;
			bio = nullptr;	// BIO is freed by SSL_free
		}
		if (ssl_ctx) {
			SSL_CTX_free(ssl_ctx);
			ssl_ctx = nullptr;
		}
	}
};

// =============================================================================
// Custom BIO for TDS-wrapped TLS handshake
// =============================================================================
// OpenSSL uses BIO (Basic I/O) abstraction. For TDS-wrapped TLS we need
// custom BIO methods that route through our callbacks.

// Custom BIO write callback
static int CustomBioWrite(BIO *bio, const char *data, int len) {
	auto *impl = static_cast<TlsImplContext *>(BIO_get_data(bio));
	if (!impl) {
		return -1;
	}

	// Check if custom callback is set (for TDS-wrapped TLS handshake)
	if (impl->send_callback) {
		MSSQL_TLS_DEBUG_LOG(3, "CustomBioWrite: using custom callback, len=%d", len);
		int ret = impl->send_callback(reinterpret_cast<const uint8_t *>(data), static_cast<size_t>(len));
		if (ret < 0) {
			return -1;
		}
		if (ret == 0) {
			BIO_set_retry_write(bio);
			return -1;
		}
		return ret;
	}

	// Direct socket I/O
	int fd = impl->socket_fd;
	MSSQL_TLS_DEBUG_LOG(3, "CustomBioWrite: direct socket fd=%d, len=%d", fd, len);

#ifdef _WIN32
	int ret = send(fd, data, len, 0);
	if (ret < 0) {
		int err = WSAGetLastError();
		if (err == WSAEWOULDBLOCK) {
			BIO_set_retry_write(bio);
		}
		return -1;
	}
#else
	ssize_t ret = send(fd, data, static_cast<size_t>(len), MSG_NOSIGNAL);
	if (ret < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
			BIO_set_retry_write(bio);
		}
		return -1;
	}
#endif

	return static_cast<int>(ret);
}

// The read through the caller's callback (the TDS-wrapped TLS handshake). 0 from it is "nothing yet".
static int ReadThroughCallback(BIO *bio, TlsImplContext &impl, char *buf, int len) {
	MSSQL_TLS_DEBUG_LOG(3, "CustomBioRead: using custom callback, len=%d, timeout=%d", len, impl.current_timeout_ms);
	int ret = impl.recv_callback(reinterpret_cast<uint8_t *>(buf), static_cast<size_t>(len), impl.current_timeout_ms);
	if (ret < 0) {
		return -1;
	}
	if (ret == 0) {
		BIO_set_retry_read(bio);
		return -1;
	}
	return ret;
}

// A handshake on the socket itself (TDS 8.0): the socket is a blocking one, so wait for it to be readable
// up to the handshake's deadline before the recv. False when it is not readable by then (or the wait was
// cut short): Handshake's loop looks at the clock.
static bool ReadableBeforeHandshakeDeadline(const TlsImplContext &impl) {
	const int fd = impl.socket_fd;
	const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(impl.handshake_deadline -
																			std::chrono::steady_clock::now())
						  .count();
	const int wait_ms = left > 0 ? static_cast<int>(left) : 0;
#ifdef _WIN32
	fd_set fds;
	FD_ZERO(&fds);
	FD_SET(fd, &fds);
	struct timeval tv;
	tv.tv_sec = wait_ms / 1000;
	tv.tv_usec = (wait_ms % 1000) * 1000;
	return select(fd + 1, &fds, nullptr, nullptr, &tv) > 0;
#else
	struct pollfd pfd;
	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	return poll(&pfd, 1, wait_ms) > 0;
#endif
}

// One recv on the socket. Below zero on an error, with the BIO told to retry when the socket only had
// nothing to give yet.
static int ReceiveFromSocket(BIO *bio, int fd, char *buf, int len) {
#ifdef _WIN32
	int ret = recv(fd, buf, len, 0);
	if (ret < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
		BIO_set_retry_read(bio);
	}
	return ret < 0 ? -1 : ret;
#else
	ssize_t ret = recv(fd, buf, static_cast<size_t>(len), 0);
	if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
		BIO_set_retry_read(bio);
	}
	return ret < 0 ? -1 : static_cast<int>(ret);
#endif
}

// Custom BIO read callback
static int CustomBioRead(BIO *bio, char *buf, int len) {
	auto *impl = static_cast<TlsImplContext *>(BIO_get_data(bio));
	if (!impl) {
		return -1;
	}

	// Check if custom callback is set (for TDS-wrapped TLS handshake)
	if (impl->recv_callback) {
		return ReadThroughCallback(bio, *impl, buf, len);
	}

	// Direct socket I/O
	int fd = impl->socket_fd;
	MSSQL_TLS_DEBUG_LOG(3, "CustomBioRead: direct socket fd=%d, len=%d", fd, len);
	if (impl->direct_handshake && !ReadableBeforeHandshakeDeadline(*impl)) {
		BIO_set_retry_read(bio);
		return -1;
	}
	const int ret = ReceiveFromSocket(bio, fd, buf, len);
	if (ret == 0 && len > 0) {
		impl->peer_eof = true;
	}
	return ret;
}

// Custom BIO ctrl callback (handles BIO_flush, etc.)
static long CustomBioCtrl(BIO *bio, int cmd, long num, void *ptr) {
	(void)bio;
	(void)num;
	(void)ptr;

	switch (cmd) {
	case BIO_CTRL_FLUSH:
		return 1;
	case BIO_CTRL_PUSH:
	case BIO_CTRL_POP:
		return 0;
	default:
		return 0;
	}
}

// Custom BIO create callback
static int CustomBioCreate(BIO *bio) {
	BIO_set_init(bio, 1);
	return 1;
}

// Custom BIO destroy callback
static int CustomBioDestroy(BIO *bio) {
	if (!bio) {
		return 0;
	}
	BIO_set_data(bio, nullptr);
	BIO_set_init(bio, 0);
	return 1;
}

// Create custom BIO method (thread-safe singleton)
// Built once, under std::call_once: ConnectionPool::Prewarm runs several TLS
// handshakes at once on raw threads (issue #324), and a plain lazy `if
// (!method)` let a racing thread see the pointer before its five callbacks
// were set, or build a second method (review of #386).
static BIO_METHOD *GetCustomBioMethod() {
	static std::once_flag once;
	static BIO_METHOD *method = nullptr;
	std::call_once(once, []() {
		BIO_METHOD *built = BIO_meth_new(BIO_TYPE_SOURCE_SINK | BIO_get_new_index(), "mssql_tds");
		if (!built) {
			return;
		}
		BIO_meth_set_write(built, CustomBioWrite);
		BIO_meth_set_read(built, CustomBioRead);
		BIO_meth_set_ctrl(built, CustomBioCtrl);
		BIO_meth_set_create(built, CustomBioCreate);
		BIO_meth_set_destroy(built, CustomBioDestroy);
		method = built;
	});
	return method;
}

// =============================================================================
// Helper functions
// =============================================================================

// The name of the group the handshake's key exchange used, or nullptr when it used none (RSA key transport, a
// resumed TLS 1.2 session). SSL_get0_group_name is OpenSSL 3.2's; the Kerberos test image and the Linux unit-test
// lane compile this file against the distribution's OpenSSL, which may be 3.0 (roborev 2805).
static const char *NegotiatedGroupName(SSL *ssl) {
#if OPENSSL_VERSION_NUMBER >= 0x30200000L
	return SSL_get0_group_name(ssl);
#else
	const long id = SSL_get_negotiated_group(ssl);
	return id > 0 ? SSL_group_to_name(ssl, static_cast<int>(id)) : nullptr;
#endif
}

// The SHA-256 of `bytes`, in lower-case hex: a certificate's fingerprint as `openssl x509 -fingerprint -sha256`
// gives it, less the colons.
static std::string Sha256Hex(const std::string &bytes) {
	unsigned char digest[EVP_MAX_MD_SIZE];
	unsigned int length = 0;
	if (EVP_Digest(bytes.data(), bytes.size(), digest, &length, EVP_sha256(), nullptr) != 1) {
		return "(unavailable)";
	}
	static const char *const digits = "0123456789abcdef";
	std::string hex;
	for (unsigned int i = 0; i < length; i++) {
		hex += digits[digest[i] >> 4];
		hex += digits[digest[i] & 0xF];
	}
	return hex;
}

// Whether two group names are the same, ignoring ASCII case.
static bool SameNameIgnoreCase(const std::string &a, const std::string &b) {
	if (a.size() != b.size()) {
		return false;
	}
	for (size_t i = 0; i < a.size(); i++) {
		if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
			return false;
		}
	}
	return true;
}

// OpenSSL takes several names for the NIST curves in a group list (P-256, prime256v1, secp256r1) and reports
// the negotiated one under one of them: they are the same group.
static std::string CanonicalGroupName(const std::string &name) {
	static const char *const ALIASES[][2] = {
		{"p-256", "secp256r1"}, {"prime256v1", "secp256r1"}, {"p-384", "secp384r1"}, {"p-521", "secp521r1"}};
	for (const auto &alias : ALIASES) {
		if (SameNameIgnoreCase(name, alias[0])) {
			return alias[1];
		}
	}
	return name;
}

// Whether `group` is one of the colon-separated names in `list`, ignoring case (spec 098 D6).
static bool GroupIsOneOf(const std::string &group, const std::string &list) {
	if (group.empty()) {
		return false;  // no named group is in no list, an empty entry of it included
	}
	const std::string negotiated = CanonicalGroupName(group);
	size_t start = 0;
	while (start <= list.size()) {
		const size_t colon = list.find(':', start);
		const size_t end = colon == std::string::npos ? list.size() : colon;
		if (SameNameIgnoreCase(negotiated, CanonicalGroupName(list.substr(start, end - start)))) {
			return true;
		}
		start = end + 1;
	}
	return false;
}

// Helper to format OpenSSL error
static std::string FormatOpenSSLError() {
	unsigned long err = ERR_get_error();
	if (err == 0) {
		return "Unknown error";
	}
	char buf[256];
	ERR_error_string_n(err, buf, sizeof(buf));
	return std::string(buf);
}

// Clear OpenSSL error queue
static void ClearOpenSSLErrors() {
	ERR_clear_error();
}

// =============================================================================
// Platform trust store (spec 074 D4)
// =============================================================================
// The routine cpp-httplib uses for the Azure OAuth client, so the TDS tunnel
// trusts what the token request trusts: the Windows ROOT + CA system stores,
// the macOS keychain trust settings, and OpenSSL's own default paths -- on
// macOS in ADDITION to the keychain, so SSL_CERT_FILE / SSL_CERT_DIR are
// honoured there too (httplib skips the paths once the keychain yields
// anything). Nothing is reported from here: an empty store is not an error at
// this point, and the handshake's "unable to get local issuer certificate"
// names the problem better than a failure here could.

// Only the Windows and macOS stores hand us DER; elsewhere OpenSSL's default
// paths do the loading and GCC would flag this as unused.
#if defined(_WIN32) || defined(__APPLE__)
static void AddDerCertificate(X509_STORE *store, const unsigned char *der, long der_len) {
	const unsigned char *p = der;
	X509 *x509 = d2i_X509(nullptr, &p, der_len);
	if (!x509) {
		ERR_clear_error();
		return;
	}
	// The same root can sit in more than one store or domain. OpenSSL 1.x
	// reported the duplicate as an error and 3.x accepts it; neither matters.
	X509_STORE_add_cert(store, x509);
	ERR_clear_error();
	X509_free(x509);
}
#endif

// The bundle's certificates, parsed once per process (a context per connection would parse its ~140 roots again:
// measured 2.7 ms and 0.75 MB each) and shared by every context's store. Kept for the process's life; a bundle at
// another path than the first one asked (not seen: the candidates are fixed) is read but not kept.
static std::vector<X509 *> ReadBundle(const std::string &path) {
	std::vector<X509 *> certs;
	BIO *bio = BIO_new_file(path.c_str(), "r");
	if (!bio) {
		ERR_clear_error();
		return certs;
	}
	while (X509 *cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr)) {
		certs.push_back(cert);
	}
	ERR_clear_error();	// the end of the file reads as an error
	BIO_free(bio);
	return certs;
}

static const std::vector<X509 *> &BundleCertificates(const std::string &path) {
	static std::once_flag once;
	static std::string kept_path;
	static std::vector<X509 *> kept;
	std::call_once(once, [&]() {
		kept_path = path;
		kept = ReadBundle(path);
	});
	if (path == kept_path) {
		return kept;
	}
	static thread_local std::vector<X509 *> other;
	for (X509 *cert : other) {
		X509_free(cert);
	}
	other = ReadBundle(path);
	return other;
}

static void LoadPlatformTrustStore(SSL_CTX *ssl_ctx) {
	X509_STORE *store = SSL_CTX_get_cert_store(ssl_ctx);
	if (!store) {
		return;
	}
#ifdef _WIN32
	static const wchar_t *store_names[] = {L"ROOT", L"CA"};
	for (const wchar_t *store_name : store_names) {
		HCERTSTORE system_store = CertOpenSystemStoreW(0, store_name);
		if (!system_store) {
			continue;
		}
		PCCERT_CONTEXT cert = nullptr;
		while ((cert = CertEnumCertificatesInStore(system_store, cert)) != nullptr) {
			AddDerCertificate(store, cert->pbCertEncoded, static_cast<long>(cert->cbCertEncoded));
		}
		CertCloseStore(system_store, 0);
	}
#endif
#ifdef __APPLE__
	const SecTrustSettingsDomain domains[] = {kSecTrustSettingsDomainSystem, kSecTrustSettingsDomainAdmin,
											  kSecTrustSettingsDomainUser};
	for (SecTrustSettingsDomain domain : domains) {
		CFArrayRef certs = nullptr;
		if (SecTrustSettingsCopyCertificates(domain, &certs) != errSecSuccess || !certs) {
			if (certs) {
				CFRelease(certs);
			}
			continue;
		}
		const CFIndex count = CFArrayGetCount(certs);
		for (CFIndex i = 0; i < count; i++) {
			auto cert = reinterpret_cast<SecCertificateRef>(const_cast<void *>(CFArrayGetValueAtIndex(certs, i)));
			CFDataRef der = SecCertificateCopyData(cert);
			if (!der) {
				continue;
			}
			AddDerCertificate(store, CFDataGetBytePtr(der), static_cast<long>(CFDataGetLength(der)));
			CFRelease(der);
		}
		CFRelease(certs);
	}
#endif
	// OpenSSL's own paths on every platform: the OPENSSLDIR the library was
	// built with (/etc/ssl on the vcpkg build), or SSL_CERT_FILE / SSL_CERT_DIR.
	if (SSL_CTX_set_default_verify_paths(ssl_ctx) != 1) {
		ERR_clear_error();
	}
	// On Linux the distribution's bundle beside them: one that keeps neither
	// /etc/ssl/cert.pem nor hashed links (Azure Linux, the RHEL family) left the
	// default paths empty (spec 096's lab). Not when SSL_CERT_FILE / _DIR is set.
	const std::string bundle = tls::SystemCaBundle();
	if (!bundle.empty()) {
		for (X509 *cert : BundleCertificates(bundle)) {
			X509_STORE_add_cert(store, cert);  // a reference, not a copy; a duplicate is no error that matters
		}
		ERR_clear_error();
	}
}

// An expected name that is an IP literal is matched against iPAddress SANs
// (X509_VERIFY_PARAM_set1_ip_asc), a DNS name against dNSName / CN
// (X509_VERIFY_PARAM_set1_host). OpenSSL does not decide this by itself, but
// its own address parser is the one to ask -- not inet_pton, which MinGW gates
// behind _WIN32_WINNT.
static bool IsIpLiteral(const std::string &name) {
	ASN1_OCTET_STRING *ip = a2i_IPADDRESS(name.c_str());
	if (!ip) {
		ERR_clear_error();
		return false;
	}
	ASN1_OCTET_STRING_free(ip);
	return true;
}

// =============================================================================
// TlsImpl class implementation
// =============================================================================

TlsImpl::TlsImpl() : ctx_(new TlsImplContext()) {}

TlsImpl::~TlsImpl() noexcept {
	try {
		Close();
	} catch (const std::exception &e) {
		// PR #118 review M1: debug-gated stderr surfaces the swallow.
		MSSQL_TLS_DEBUG_LOG(1, "~TlsImpl: swallowed exception during Close: %s", e.what());
	} catch (...) {
		MSSQL_TLS_DEBUG_LOG(1, "~TlsImpl: swallowed unknown exception during Close");
	}
}

// Initialize's failures: one code, the message, the debug line. Always false.
static bool InitializeFailed(TlsImplContext &ctx, const std::string &message) {
	ctx.last_error_code = 1;  // INIT_FAILED
	ctx.last_error = message;
	MSSQL_TLS_DEBUG_LOG(1, "Initialize: FAILED - %s", ctx.last_error.c_str());
	return false;
}

// Spec 074 D2: TrustServerCertificate=false verifies the chain against the
// platform store and (in WrapSocket) the name; =true accepts any certificate.
// Spec 098 D3: a pinned certificate replaces both -- the exact match is made in Handshake.
static void ApplyCertificatePolicy(TlsImplContext &ctx, const TlsOptions &options) {
	ctx.pinned_certificate_der = options.pinned_certificate_der;
	ctx.pinned_certificate_source = options.pinned_certificate_source;
	ctx.verify_certificate = options.verify_certificate && options.pinned_certificate_der.empty();
	ctx.expected_host = options.expected_host;
	if (ctx.verify_certificate) {
		SSL_CTX_set_verify(ctx.ssl_ctx, SSL_VERIFY_PEER, nullptr);
		LoadPlatformTrustStore(ctx.ssl_ctx);
	} else {
		SSL_CTX_set_verify(ctx.ssl_ctx, SSL_VERIFY_NONE, nullptr);
	}
}

// Spec 098 D6: the key exchange groups to offer. A name this OpenSSL does not know fails here: after the
// TCP connection (and, under TDS 7.x, the cleartext PRELOGIN), before any TLS byte or credential is sent.
// The options' parsing has asked the same question already (CheckKeyExchangeGroups), so this is the
// backstop for a TlsOptions built another way.
static bool ApplyKeyExchangeGroups(TlsImplContext &ctx, const TlsOptions &options) {
	ctx.required_groups = options.required_groups;
	if (options.groups.empty() || SSL_set1_groups_list(ctx.ssl, options.groups.c_str()) == 1) {
		return true;
	}
	return InitializeFailed(
		ctx, "the key exchange groups '" + options.groups +
				 "' were not accepted by this build's OpenSSL (" OPENSSL_VERSION_TEXT "): " + FormatOpenSSLError());
}

// Spec 098: ALPN, for TDS 8.0's "tds/8.0". The wire form is a length byte before each protocol name.
static bool ApplyAlpn(TlsImplContext &ctx, const TlsOptions &options) {
	ctx.alpn = options.alpn;
	if (ctx.alpn.empty()) {
		return true;
	}
	std::string wire(1, static_cast<char>(ctx.alpn.size()));
	wire += ctx.alpn;
	// 0 is success here, unlike most of OpenSSL.
	if (ctx.alpn.size() > 255 || SSL_set_alpn_protos(ctx.ssl, reinterpret_cast<const unsigned char *>(wire.data()),
													 static_cast<unsigned int>(wire.size())) != 0) {
		return InitializeFailed(ctx, "Failed to set ALPN '" + ctx.alpn + "': " + FormatOpenSSLError());
	}
	return true;
}

// The custom BIO, attached to the SSL object (which takes ownership of it).
static bool AttachCustomBio(TlsImplContext &ctx) {
	BIO_METHOD *bio_method = GetCustomBioMethod();
	if (!bio_method) {
		// BIO_meth_new failed when the method was built (an allocation
		// failure); BIO_new would dereference the null (review of #386).
		return InitializeFailed(ctx, "BIO_meth_new failed: " + FormatOpenSSLError());
	}
	ctx.bio = BIO_new(bio_method);
	if (!ctx.bio) {
		return InitializeFailed(ctx, "BIO_new failed: " + FormatOpenSSLError());
	}
	// Store context pointer in BIO for callbacks
	BIO_set_data(ctx.bio, &ctx);
	SSL_set_bio(ctx.ssl, ctx.bio, ctx.bio);
	return true;
}

bool TlsImpl::Initialize(const TlsOptions &options) {
	MSSQL_TLS_DEBUG_LOG(1, "Initialize: starting TLS context initialization");

	if (ctx_->initialized) {
		return true;
	}

	ClearOpenSSLErrors();

	// Create SSL context for TLS client
	ctx_->ssl_ctx = SSL_CTX_new(TLS_client_method());
	if (!ctx_->ssl_ctx) {
		return InitializeFailed(*ctx_, "SSL_CTX_new failed: " + FormatOpenSSLError());
	}

	// Set minimum TLS version (1.2 for SQL Server; 1.3 when the key exchange policy asks, spec 098 D6)
	SSL_CTX_set_min_proto_version(ctx_->ssl_ctx, options.require_tls13 ? TLS1_3_VERSION : TLS1_2_VERSION);
	// No TLS 1.2 renegotiation: the checks in Handshake (the pinned certificate, the key exchange policy) are
	// made once, and a renegotiated session would not pass through them again (review of #734; TLS 1.3 has none).
	SSL_CTX_set_options(ctx_->ssl_ctx, SSL_OP_NO_RENEGOTIATION);
	ApplyCertificatePolicy(*ctx_, options);

	// Create SSL object
	ctx_->ssl = SSL_new(ctx_->ssl_ctx);
	if (!ctx_->ssl) {
		return InitializeFailed(*ctx_, "SSL_new failed: " + FormatOpenSSLError());
	}
	if (!ApplyKeyExchangeGroups(*ctx_, options) || !ApplyAlpn(*ctx_, options) || !AttachCustomBio(*ctx_)) {
		return false;
	}

	ctx_->initialized = true;
	MSSQL_TLS_DEBUG_LOG(1, "Initialize: success");
	return true;
}

// `name` as it can be sent as SNI, or empty when it cannot be: RFC 6066 limits the SNI to DNS host names.
// One rule for whichever name is about to be sent -- HostNameInCertificate's or the caller's -- where the
// first form of this checked the option alone and sent the host dialled as it was, an address included
// (compared with microsoft/mssql-rs's sni_host_name, whose cases these are, but for the pattern):
//   - no literal address: "10.1.2.3", "::1", "[::1]", "fe80::1%en0" (the colon and the brackets keep out
//     what a2i_IPADDRESS does not take);
//   - no pattern: `*.database.windows.net` is a value HostNameInCertificate takes -- OpenSSL matches it
//     against the certificate's SAN as written -- and names no server; a gateway that finds its target by
//     SNI must not be sent it (review of #754);
//   - no trailing dot (it is dropped: "sql.example.com." is sent as "sql.example.com"), nothing but dots;
//   - ASCII only, and no NUL, at which the C string OpenSSL is handed would end.
// Without a name no SNI is sent, and the certificate check alone judges who answered.
static std::string SniHostName(const std::string &name) {
	std::string host = name;
	while (!host.empty() && host.back() == '.') {
		host.pop_back();
	}
	if (host.empty() || host.find_first_of("*[]:") != std::string::npos || host.find('\0') != std::string::npos) {
		return "";
	}
	for (const char c : host) {
		if (static_cast<unsigned char>(c) >= 0x80) {
			return "";
		}
	}
	return IsIpLiteral(host) ? "" : host;
}

// The name sent as SNI (Server Name Indication). HostNameInCertificate when it is set, as go-mssqldb
// does (spec 098, open question 10): through a tunnel or to an IP literal the host dialled is `localhost`
// or an address, which a proxy that routes by SNI cannot use, and the name the user gave for the
// certificate is the server's. When the option is not a host name (SniHostName), the caller's name: the
// host dialled, or the routed host after a hop, or the Azure AD path's own. When that is none either --
// an address was dialled -- no SNI is sent.
static bool SendServerName(TlsImplContext &ctx, const std::string &hostname) {
	const std::string from_option = SniHostName(ctx.expected_host);
	const std::string server_name = from_option.empty() ? SniHostName(hostname) : from_option;
	if (server_name.empty()) {
		MSSQL_TLS_DEBUG_LOG(1, "WrapSocket: no SNI (no DNS host name to send)");
		return true;
	}
	if (SSL_set_tlsext_host_name(ctx.ssl, server_name.c_str()) != 1) {
		ctx.last_error_code = 1;  // INIT_FAILED
		ctx.last_error = "Failed to set hostname for SNI: " + FormatOpenSSLError();
		MSSQL_TLS_DEBUG_LOG(1, "WrapSocket: FAILED to set hostname - %s", ctx.last_error.c_str());
		return false;
	}
	MSSQL_TLS_DEBUG_LOG(1, "WrapSocket: SNI '%s'%s", server_name.c_str(),
						from_option.empty() ? "" : " (HostNameInCertificate)");
	return true;
}

// Spec 074 D3/D5: the name the certificate must carry. HostNameInCertificate
// if given, else the caller's name, which is the host dialled (the routed host
// after a hop). Matching itself is OpenSSL's: SAN dNSName, CN fallback under
// its rules, one-label wildcards only. OVERWRITES expected_host with the name it
// settles on (kept for messages): after this the option's own value is gone.
static bool SetExpectedCertificateName(TlsImplContext &ctx, const std::string &hostname) {
	const std::string expected = ctx.expected_host.empty() ? hostname : ctx.expected_host;
	if (expected.empty()) {
		ctx.last_error_code = 1;  // INIT_FAILED
		ctx.last_error = "certificate verification needs a host name to match and none was given";
		return false;
	}
	X509_VERIFY_PARAM *param = SSL_get0_param(ctx.ssl);
	int ok;
	if (IsIpLiteral(expected)) {
		ok = X509_VERIFY_PARAM_set1_ip_asc(param, expected.c_str());
	} else {
		X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
		ok = X509_VERIFY_PARAM_set1_host(param, expected.c_str(), 0);
	}
	if (ok != 1) {
		ctx.last_error_code = 1;  // INIT_FAILED
		ctx.last_error = "Failed to set the expected certificate name '" + expected + "': " + FormatOpenSSLError();
		return false;
	}
	ctx.expected_host = expected;
	MSSQL_TLS_DEBUG_LOG(2, "WrapSocket: certificate must be for '%s'", expected.c_str());
	return true;
}

bool TlsImpl::WrapSocket(int socket_fd, const std::string &hostname) {
	MSSQL_TLS_DEBUG_LOG(1, "WrapSocket: fd=%d, hostname=%s", socket_fd, hostname.empty() ? "(none)" : hostname.c_str());

	if (!ctx_->initialized) {
		ctx_->last_error_code = 6;	// NOT_INITIALIZED
		ctx_->last_error = "Call Initialize() first";
		return false;
	}

	ctx_->socket_fd = socket_fd;
	ctx_->socket_recv_timeout_ms = -1;

	// The SNI FIRST: it reads the option's own value from expected_host, which the verification step
	// then overwrites with the name it settled on.
	if (!SendServerName(*ctx_, hostname)) {
		return false;
	}
	return !ctx_->verify_certificate || SetExpectedCertificateName(*ctx_, hostname);
}

// A check Handshake makes after the TLS handshake itself, failed: the code, the message, the debug line.
// Always false.
static bool HandshakeRefused(TlsImplContext &ctx, int code, const std::string &message) {
	ctx.last_error_code = code;
	ctx.last_error = message;
	MSSQL_TLS_DEBUG_LOG(1, "Handshake: FAILED - %s", ctx.last_error.c_str());
	return false;
}

// Direct I/O (no callbacks): wait until the socket is ready for what OpenSSL asked, at most `remaining_ms`.
static void WaitForHandshakeIo(TlsImplContext &ctx, int ssl_error, int remaining_ms) {
#ifdef _WIN32
	fd_set fds;
	FD_ZERO(&fds);
	FD_SET(ctx.socket_fd, &fds);
	struct timeval tv;
	tv.tv_sec = remaining_ms / 1000;
	tv.tv_usec = (remaining_ms % 1000) * 1000;
	if (ssl_error == SSL_ERROR_WANT_READ) {
		select(ctx.socket_fd + 1, &fds, nullptr, nullptr, &tv);
	} else {
		select(ctx.socket_fd + 1, nullptr, &fds, nullptr, &tv);
	}
#else
	struct pollfd pfd;
	pfd.fd = ctx.socket_fd;
	pfd.events = (ssl_error == SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
	pfd.revents = 0;
	poll(&pfd, 1, remaining_ms);
#endif
}

// OpenSSL wants to read or write. False (the error set) when the deadline has passed; else the wait, when
// the I/O is the socket's own, and true: the caller tries the handshake again.
static bool ContinueHandshake(TlsImplContext &ctx, int ssl_error, std::chrono::steady_clock::time_point start,
							  int timeout_ms) {
	auto elapsed =
		std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
	if (elapsed >= timeout_ms) {
		// Spec 098: nothing read at all is its own code (a server before 2022 answers a TLS-first
		// hello with silence); the wording stays, for the callers that do not tell them apart.
		ctx.last_error_code = BIO_number_read(ctx.bio) == 0 ? 11 /* NO_ANSWER */ : 3 /* HANDSHAKE_TIMEOUT */;
		ctx.last_error = "Timeout after " + std::to_string(elapsed) + "ms";
		MSSQL_TLS_DEBUG_LOG(1, "Handshake: TIMEOUT");
		return false;
	}
	// Wait for socket if using direct I/O (not custom callbacks)
	if (!ctx.send_callback && !ctx.recv_callback) {
		WaitForHandshakeIo(ctx, ssl_error, static_cast<int>(timeout_ms - elapsed));
	}
	return true;
}

// SSL_do_handshake failed for good. Records why; always false.
static bool HandshakeFailed(TlsImplContext &ctx, int ssl_error) {
	// Spec 074 D2: a rejected certificate is reported with OpenSSL's own reason
	// -- "self-signed certificate", "hostname mismatch", "unable to get local
	// issuer certificate", "certificate has expired" -- so it can be searched for.
	if (ctx.verify_certificate) {
		const long verify_result = SSL_get_verify_result(ctx.ssl);
		if (verify_result != X509_V_OK) {
			ctx.last_error_code = 10;  // CERT_VERIFY_FAILED
			ctx.last_error = "certificate verification failed for " + ctx.expected_host + ": " +
							 X509_verify_cert_error_string(verify_result);
			ClearOpenSSLErrors();
			MSSQL_TLS_DEBUG_LOG(1, "Handshake: FAILED - %s", ctx.last_error.c_str());
			return false;
		}
	}

	// Other error. Spec 098: the peer closing before one byte of the handshake is its own code (SQL
	// Server closes a TLS-first connection when it has no certificate configured for strict).
	const bool closed_unanswered =
		BIO_number_read(ctx.bio) == 0 &&
		(ssl_error == SSL_ERROR_SYSCALL || ssl_error == SSL_ERROR_ZERO_RETURN || ctx.peer_eof);
	ctx.last_error_code = closed_unanswered ? 12 /* CLOSED_BEFORE_ANSWER */ : 2 /* HANDSHAKE_FAILED */;
	ctx.last_error = "Handshake failed: " + FormatOpenSSLError();
	MSSQL_TLS_DEBUG_LOG(1, "Handshake: FAILED - %s (ssl_error=%d)", ctx.last_error.c_str(), ssl_error);
	return false;
}

// Spec 098: a server that selected a protocol we did not offer is not the server we are talking TDS to.
// (OpenSSL's client refuses that itself; this is the same rule kept where it can be read.) One that
// selected none is accepted: SQL Server 2025 completes a strict handshake without ALPN (measured, E2).
static bool AlpnSelectionAccepted(TlsImplContext &ctx) {
	if (ctx.alpn.empty()) {
		return true;
	}
	const unsigned char *selected = nullptr;
	unsigned int selected_len = 0;
	SSL_get0_alpn_selected(ctx.ssl, &selected, &selected_len);
	const std::string chosen = selected ? std::string(reinterpret_cast<const char *>(selected), selected_len) : "";
	if (!chosen.empty() && chosen != ctx.alpn) {
		return HandshakeRefused(ctx, 13 /* ALPN_MISMATCH */,
								"the server selected ALPN protocol '" + chosen + "', not '" + ctx.alpn + "'");
	}
	MSSQL_TLS_DEBUG_LOG(1, "Handshake: ALPN offered '%s', server selected '%s'", ctx.alpn.c_str(),
						chosen.empty() ? "(none)" : chosen.c_str());
	return true;
}

// The certificate the peer presented, as DER; empty when it presented none.
static std::string PeerCertificateDer(SSL *ssl) {
	std::string presented;
	X509 *peer = SSL_get1_peer_certificate(ssl);
	if (!peer) {
		return presented;
	}
	unsigned char *encoded = nullptr;
	const int length = i2d_X509(peer, &encoded);
	if (length > 0) {
		presented.assign(reinterpret_cast<const char *>(encoded), static_cast<size_t>(length));
	}
	OPENSSL_free(encoded);
	X509_free(peer);
	return presented;
}

// Spec 098 D3: ServerCertificate. The server's certificate must be the pinned one, byte for byte. Before
// the handshake is reported complete, for the same reason as the key exchange policy: no login may follow
// a handshake with another server.
static bool PinnedCertificateAccepted(TlsImplContext &ctx) {
	if (ctx.pinned_certificate_der.empty()) {
		return true;
	}
	const std::string presented = PeerCertificateDer(ctx.ssl);
	if (presented == ctx.pinned_certificate_der) {
		return true;
	}
	return HandshakeRefused(
		ctx, 15 /* CERT_PIN_MISMATCH */,
		"the server's certificate is not the one in ServerCertificate (" + ctx.pinned_certificate_source +
			"): the server presented " +
			(presented.empty() ? std::string("no certificate") : "SHA-256 " + Sha256Hex(presented)) +
			", the file holds SHA-256 " + Sha256Hex(ctx.pinned_certificate_der));
}

// Spec 098 D6: the key exchange policy, checked before the handshake is reported complete -- so no LOGIN7
// can follow -- on a key exchange the policy does not allow. Offering only the allowed groups already
// makes a TLS 1.3 server without them fail the handshake; this is the rule itself, for anything that got
// through (and no named group at all fails it). Every handshake here is a full one -- a fresh SSL_CTX per
// connection, no session set, no cache: if resumption is ever enabled, a resumed session reports the
// ORIGINAL handshake's group, and this check would then describe that one (review of #726).
static bool KeyExchangeAccepted(TlsImplContext &ctx) {
	if (ctx.required_groups.empty()) {
		return true;
	}
	const char *negotiated = NegotiatedGroupName(ctx.ssl);
	if (GroupIsOneOf(negotiated ? negotiated : "", ctx.required_groups)) {
		return true;
	}
	return HandshakeRefused(ctx, 14 /* KEY_EXCHANGE_REFUSED */,
							std::string("the handshake's key exchange used ") +
								(negotiated && *negotiated ? std::string("'") + negotiated + "'" : "no named group") +
								" (" + SSL_get_version(ctx.ssl) + "), which is not one of " + ctx.required_groups);
}

static void LogHandshakeSuccess(TlsImplContext &ctx) {
	const char *cipher = SSL_get_cipher(ctx.ssl);
	const char *version = SSL_get_version(ctx.ssl);
	// The key exchange group is what decides whether the session's keys are safe from a recording decrypted
	// later (spec 098): a hybrid post-quantum group (X25519MLKEM768) exists under TLS 1.3 only.
	const char *group = NegotiatedGroupName(ctx.ssl);
	MSSQL_TLS_DEBUG_LOG(1, "Handshake: SUCCESS - %s, %s, key exchange %s, peer certificate %s",
						version ? version : "unknown", cipher ? cipher : "unknown", group ? group : "unknown",
						!ctx.pinned_certificate_der.empty() ? "pinned (ServerCertificate)"
						: ctx.verify_certificate			? "verified"
															: "not verified (TrustServerCertificate)");
}

bool TlsImpl::Handshake(int timeout_ms) {
	MSSQL_TLS_DEBUG_LOG(1, "Handshake: starting (timeout=%dms)", timeout_ms);

	if (!ctx_->initialized || ctx_->socket_fd < 0) {
		ctx_->last_error_code = 6;	// NOT_INITIALIZED
		ctx_->last_error = !ctx_->initialized ? "Not initialized" : "Socket not wrapped";
		return false;
	}

	ClearOpenSSLErrors();
	auto start = std::chrono::steady_clock::now();

	// Store timeout for BIO callbacks to use
	ctx_->current_timeout_ms = timeout_ms;
	ctx_->direct_handshake = !ctx_->send_callback && !ctx_->recv_callback;
	ctx_->handshake_deadline = start + std::chrono::milliseconds(timeout_ms);
	// Cleared on every way out of this function.
	struct DirectHandshakeScope {
		bool &flag;
		~DirectHandshakeScope() {
			flag = false;
		}
	} direct_scope{ctx_->direct_handshake};

	// Set SSL to client mode
	SSL_set_connect_state(ctx_->ssl);

	int ret;
	while ((ret = SSL_do_handshake(ctx_->ssl)) != 1) {
		const int ssl_error = SSL_get_error(ctx_->ssl, ret);
		if (ssl_error != SSL_ERROR_WANT_READ && ssl_error != SSL_ERROR_WANT_WRITE) {
			return HandshakeFailed(*ctx_, ssl_error);
		}
		if (!ContinueHandshake(*ctx_, ssl_error, start, timeout_ms)) {
			return false;
		}
	}

	// The three checks that stand between a completed TLS handshake and its being reported complete, in
	// this order: no LOGIN7 can follow a handshake that failed one (spec 098).
	if (!AlpnSelectionAccepted(*ctx_) || !PinnedCertificateAccepted(*ctx_) || !KeyExchangeAccepted(*ctx_)) {
		return false;
	}

	ctx_->handshake_complete = true;
	LogHandshakeSuccess(*ctx_);
	return true;
}

ssize_t TlsImpl::Send(const uint8_t *data, size_t length) {
	if (!ctx_->handshake_complete) {
		ctx_->last_error_code = 6;	// NOT_INITIALIZED
		ctx_->last_error = "Handshake not complete";
		return -1;
	}

	ClearOpenSSLErrors();
	size_t total_sent = 0;

	while (total_sent < length) {
		int to_send = static_cast<int>(length - total_sent);
		int ret = SSL_write(ctx_->ssl, data + total_sent, to_send);

		if (ret > 0) {
			total_sent += static_cast<size_t>(ret);
		} else {
			int ssl_error = SSL_get_error(ctx_->ssl, ret);
			if (ssl_error == SSL_ERROR_WANT_READ || ssl_error == SSL_ERROR_WANT_WRITE) {
				continue;
			} else if (ssl_error == SSL_ERROR_ZERO_RETURN) {
				ctx_->last_error_code = 7;	// PEER_CLOSED
				ctx_->last_error = "Peer closed connection";
				return -1;
			} else {
				ctx_->last_error_code = 4;	// SEND_FAILED
				ctx_->last_error = "Send failed: " + FormatOpenSSLError();
				return -1;
			}
		}
	}

	return static_cast<ssize_t>(total_sent);
}

ssize_t TlsImpl::Receive(uint8_t *buffer, size_t max_length, int timeout_ms) {
	// A signal cuts the read short with EINTR (a socket with a receive timeout is not restarted, whatever
	// SA_RESTART says), which OpenSSL reports as "read again". That is not the timeout: reported as 0, a
	// read gave up before its time, as the plain-TCP path did (review of #617). Read on for what is left.
	const auto start = std::chrono::steady_clock::now();
	int wait_ms = timeout_ms;
	for (;;) {
		bool interrupted = false;
		const ssize_t received = ReceiveOnce(buffer, max_length, wait_ms, interrupted);
		if (!interrupted) {
			return received;
		}
		if (timeout_ms > 0) {
			const auto elapsed =
				std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
			if (elapsed >= timeout_ms) {
				return 0;
			}
			wait_ms = static_cast<int>(timeout_ms - elapsed);
		}
	}
}

ssize_t TlsImpl::ReceiveOnce(uint8_t *buffer, size_t max_length, int timeout_ms, bool &interrupted) {
	// The code is how a caller tells a closed peer (0, PEER_CLOSED) from a
	// timeout (0, no code): a code left over from an earlier call must not make
	// a timeout read as a close (issue #456).
	ctx_->last_error_code = 0;
	if (!ctx_->handshake_complete) {
		ctx_->last_error_code = 6;	// NOT_INITIALIZED
		ctx_->last_error = "Handshake not complete";
		return -1;
	}

	// Set SO_RCVTIMEO on the underlying socket so that SSL_read() will also
	// time out when waiting for data.  poll()/select() alone is not sufficient
	// because poll() may return "ready" for TLS protocol data while the actual
	// application-level response has not yet arrived, causing SSL_read() to
	// block indefinitely.
	// Only when it differs from what the socket already has: the option stays set, and a scan's reads
	// all ask for the same one. A call that failed is not remembered, so the next read tries again.
	if (timeout_ms > 0 && timeout_ms != ctx_->socket_recv_timeout_ms) {
#ifdef _WIN32
		DWORD tv = static_cast<DWORD>(timeout_ms);
		const int set =
			setsockopt(ctx_->socket_fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));
#else
		struct timeval tv;
		tv.tv_sec = timeout_ms / 1000;
		tv.tv_usec = (timeout_ms % 1000) * 1000;
		const int set = setsockopt(ctx_->socket_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
		ctx_->socket_recv_timeout_ms = set == 0 ? timeout_ms : -1;
	}

	ClearOpenSSLErrors();
	// errno / WSAGetLastError describe THIS read only if cleared first: recv()
	// == 0 sets neither, and the EAGAIN of an earlier timed-out slice would
	// otherwise read as a timeout (issue #456).
#ifdef _WIN32
	WSASetLastError(0);
#else
	errno = 0;
#endif
	int ret = SSL_read(ctx_->ssl, buffer, static_cast<int>(max_length));

	if (ret > 0) {
		return ret;
	}

	if (ctx_->peer_eof) {
		// The socket said end-of-stream. OpenSSL reports it as SSL_ERROR_SYSCALL
		// (CustomBioCtrl does not answer BIO_CTRL_EOF), with errno saying
		// nothing about it.
		ctx_->last_error_code = 7;	// PEER_CLOSED
		ctx_->last_error = "Connection closed by peer (end of stream during TLS read)";
		return 0;
	}

	int ssl_error = SSL_get_error(ctx_->ssl, ret);
	if (ssl_error == SSL_ERROR_ZERO_RETURN) {
		ctx_->last_error_code = 7;	// PEER_CLOSED
		ctx_->last_error = "Connection closed by peer";
		return 0;
	} else if (ssl_error == SSL_ERROR_WANT_READ || ssl_error == SSL_ERROR_WANT_WRITE) {
#ifndef _WIN32
		// errno was cleared before the read: EINTR here is this read's, set by the BIO's recv().
		interrupted = errno == EINTR;
#endif
		return 0;
	} else if (ssl_error == SSL_ERROR_SYSCALL) {
		// System call error - get the actual error
#ifdef _WIN32
		int sys_err = WSAGetLastError();
		if (sys_err == WSAETIMEDOUT || sys_err == WSAEWOULDBLOCK) {
			// SO_RCVTIMEO fired inside SSL_read — treat as timeout
			return 0;
		}
		if (sys_err == 0 && ret == 0) {
			// EOF - peer closed connection unexpectedly
			ctx_->last_error_code = 7;	// PEER_CLOSED
			ctx_->last_error = "Connection reset by peer (unexpected EOF during TLS read)";
			return 0;
		}
		ctx_->last_error_code = 5;	// RECV_FAILED
		ctx_->last_error = "Receive failed: syscall error " + std::to_string(sys_err);
#else
		int sys_err = errno;
		if (sys_err == EAGAIN || sys_err == EWOULDBLOCK) {
			// SO_RCVTIMEO fired inside SSL_read — treat as timeout
			return 0;
		}
		if (sys_err == 0 && ret == 0) {
			// EOF - peer closed connection unexpectedly
			ctx_->last_error_code = 7;	// PEER_CLOSED
			ctx_->last_error = "Connection reset by peer (unexpected EOF during TLS read)";
			return 0;
		}
		ctx_->last_error_code = 5;	// RECV_FAILED
		ctx_->last_error = "Receive failed (SSL_ERROR_SYSCALL, ret=" + std::to_string(ret) +
						   "): " + std::string(strerror(sys_err)) + " (errno=" + std::to_string(sys_err) + ")";
#endif
		return -1;
	} else {
		ctx_->last_error_code = 5;	// RECV_FAILED
		ctx_->last_error = "Receive failed (ssl_error=" + std::to_string(ssl_error) + ", ret=" + std::to_string(ret) +
						   "): " + FormatOpenSSLError();
		return -1;
	}
}

void TlsImpl::Close() {
	MSSQL_TLS_DEBUG_LOG(1, "Close: closing TLS connection");

	if (ctx_->handshake_complete && ctx_->ssl) {
		SSL_shutdown(ctx_->ssl);
	}

	// Clean up SSL objects
	if (ctx_->ssl) {
		SSL_free(ctx_->ssl);  // This also frees the BIO
		ctx_->ssl = nullptr;
		ctx_->bio = nullptr;
	}
	if (ctx_->ssl_ctx) {
		SSL_CTX_free(ctx_->ssl_ctx);
		ctx_->ssl_ctx = nullptr;
	}

	// Reset state for potential reuse
	ctx_->initialized = false;
	ctx_->handshake_complete = false;
	ctx_->socket_fd = -1;
	ctx_->socket_recv_timeout_ms = -1;
	ctx_->peer_eof = false;
	ctx_->last_error.clear();
	ctx_->last_error_code = 0;
}

void TlsImpl::SetBioCallbacks(TlsSendCallback send_cb, TlsRecvCallback recv_cb) {
	ctx_->send_callback = std::move(send_cb);
	ctx_->recv_callback = std::move(recv_cb);
	MSSQL_TLS_DEBUG_LOG(2, "SetBioCallbacks: custom callbacks set");
}

void TlsImpl::ClearBioCallbacks() {
	ctx_->send_callback = nullptr;
	ctx_->recv_callback = nullptr;
	MSSQL_TLS_DEBUG_LOG(2, "ClearBioCallbacks: reverted to direct socket I/O");
}

bool TlsImpl::IsInitialized() const {
	return ctx_->initialized;
}

const std::string &TlsImpl::GetLastError() const {
	return ctx_->last_error;
}

int TlsImpl::GetLastErrorCode() const {
	return ctx_->last_error_code;
}

std::string TlsImpl::GetCipherSuite() const {
	if (!ctx_->handshake_complete || !ctx_->ssl) {
		return "";
	}
	const char *suite = SSL_get_cipher(ctx_->ssl);
	return suite ? suite : "";
}

std::string TlsImpl::GetTlsVersion() const {
	if (!ctx_->handshake_complete || !ctx_->ssl) {
		return "";
	}
	const char *version = SSL_get_version(ctx_->ssl);
	return version ? version : "";
}

std::string TlsImpl::GetAlpnSelected() const {
	if (!ctx_->handshake_complete || !ctx_->ssl) {
		return "";
	}
	const unsigned char *selected = nullptr;
	unsigned int selected_len = 0;
	SSL_get0_alpn_selected(ctx_->ssl, &selected, &selected_len);
	return selected ? std::string(reinterpret_cast<const char *>(selected), selected_len) : "";
}

std::string TlsImpl::GetKeyExchangeGroup() const {
	if (!ctx_->handshake_complete || !ctx_->ssl) {
		return "";
	}
	const char *group = NegotiatedGroupName(ctx_->ssl);
	return group ? group : "";
}

bool CheckKeyExchangeGroups(const std::string &groups, std::string &error) {
	if (groups.empty()) {
		return true;
	}
	ClearOpenSSLErrors();
	SSL_CTX *probe = SSL_CTX_new(TLS_client_method());
	if (!probe) {
		ClearOpenSSLErrors();
		error = "OpenSSL could not make a TLS context to check the key exchange groups";
		return false;
	}
	const bool taken = SSL_CTX_set1_groups_list(probe, groups.c_str()) == 1;
	SSL_CTX_free(probe);
	ClearOpenSSLErrors();
	if (!taken) {
		error = "the key exchange groups '" + groups +
				"' were not accepted by this build's OpenSSL (" OPENSSL_VERSION_TEXT
				"): a name in the list is not one it knows";
	}
	return taken;
}

static std::string SystemReason(int code) {
	return code != 0 ? std::string(std::strerror(code)) : std::string("the system gave no reason");
}

// The whole file. A certificate is a few KiB: past 1 MiB the file is something else. The system's reason is
// in the message, so a missing file, a directory and a file this user may not read do not read alike
// (review of #734). Opened through OpenSSL's file BIO, not std::fopen: on Windows fopen takes the path in
// the ANSI code page, and the BIO converts UTF-8 and opens it wide, so a path with non-ASCII characters
// opens there (a first form of this used fopen and lost that; second review of #734). errno is the C
// runtime's either way: the BIO opens and reads with it.
static bool ReadCertificateBytes(const std::string &path, std::string &bytes, std::string &error) {
	static constexpr size_t LIMIT = 1024 * 1024;
#ifndef _WIN32
	// Only a regular file is opened. A FIFO with no writer would block the open itself, before the size
	// limit could apply, and the ATTACH would never end (CodeRabbit's review of #727); a directory, a device
	// are not certificate files either. stat() does not open the path, so it cannot block. A path that does
	// not exist is left to the open below, which names the reason.
	struct stat status;
	if (::stat(path.c_str(), &status) == 0 && !S_ISREG(status.st_mode)) {
		error = "the certificate file '" + path + "' cannot be read: it is not a regular file";
		return false;
	}
#endif
	errno = 0;
	BIO *file = BIO_new_file(path.c_str(), "rb");
	if (!file) {
		const int reason = errno;
		ClearOpenSSLErrors();
		error = "the certificate file '" + path + "' cannot be opened: " + SystemReason(reason);
		return false;
	}
	char buffer[4096];
	int got = 0;
	errno = 0;
	while (bytes.size() <= LIMIT && (got = BIO_read(file, buffer, static_cast<int>(sizeof(buffer)))) > 0) {
		bytes.append(buffer, static_cast<size_t>(got));
	}
	// 0 is the end of the file; below it the read failed (a directory: EISDIR).
	const bool failed = got < 0 && !BIO_eof(file);
	const int reason = errno;
	BIO_free(file);
	ClearOpenSSLErrors();
	if (failed) {
		error = "the certificate file '" + path + "' cannot be read: " + SystemReason(reason);
		return false;
	}
	if (bytes.size() > LIMIT) {
		error = "the file '" + path + "' is larger than 1 MiB: not a certificate file";
		return false;
	}
	return true;
}

static size_t CountPemBlocks(const std::string &bytes) {
	static const char MARK[] = "-----BEGIN ";
	size_t count = 0;
	for (size_t at = bytes.find(MARK); at != std::string::npos; at = bytes.find(MARK, at + 1)) {
		count++;
	}
	return count;
}

// The certificate of a file that is one PEM block; null when that block is not a certificate.
static X509 *ParsePemCertificate(const std::string &bytes) {
	BIO *memory = BIO_new_mem_buf(bytes.data(), static_cast<int>(bytes.size()));
	X509 *certificate = memory ? PEM_read_bio_X509(memory, nullptr, nullptr, nullptr) : nullptr;
	BIO_free(memory);
	return certificate;
}

// DER, which is what a .cer usually is: the whole file must be the certificate. Null otherwise.
static X509 *ParseDerCertificate(const std::string &bytes) {
	const unsigned char *at = reinterpret_cast<const unsigned char *>(bytes.data());
	const unsigned char *end = at + bytes.size();
	X509 *certificate = d2i_X509(nullptr, &at, static_cast<long>(bytes.size()));
	if (certificate && at != end) {
		X509_free(certificate);
		return nullptr;
	}
	return certificate;
}

// The ONE certificate of the file, or null with `error` set. A file of several PEM blocks -- a chain, a
// bundle, a certificate with its key -- is refused, not read for its first block: with the CA first the pin
// would be the CA, and every connection refused with a fingerprint the user cannot place (review of #734).
static X509 *ParseSingleCertificate(const std::string &path, const std::string &bytes, std::string &error) {
	const size_t blocks = CountPemBlocks(bytes);
	if (blocks > 1) {
		error = "the file '" + path + "' holds " + std::to_string(blocks) +
				" PEM blocks: ServerCertificate takes a file with the server's own certificate alone (no CA, "
				"no chain, no private key)";
		return nullptr;
	}
	X509 *certificate = blocks == 1 ? ParsePemCertificate(bytes) : ParseDerCertificate(bytes);
	ClearOpenSSLErrors();
	if (!certificate) {
		error = "the file '" + path + "' holds no certificate (one certificate, PEM or DER, is expected)";
	}
	return certificate;
}

bool LoadCertificateFile(const std::string &path, std::string &der, std::string &sha256, std::string &error) {
	der.clear();
	sha256.clear();
	ClearOpenSSLErrors();
	std::string bytes;
	if (!ReadCertificateBytes(path, bytes, error)) {
		return false;
	}
	X509 *certificate = ParseSingleCertificate(path, bytes, error);
	if (!certificate) {
		return false;
	}
	unsigned char *encoded = nullptr;
	const int length = i2d_X509(certificate, &encoded);
	X509_free(certificate);
	if (length <= 0) {
		OPENSSL_free(encoded);
		ClearOpenSSLErrors();
		error = "the certificate in '" + path + "' could not be encoded";
		return false;
	}
	der.assign(reinterpret_cast<const char *>(encoded), static_cast<size_t>(length));
	OPENSSL_free(encoded);
	sha256 = Sha256Hex(der);
	return true;
}

}  // namespace tds
}  // namespace duckdb
