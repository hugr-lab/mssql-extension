//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_http.cpp
//
// HTTP client implementation using DuckDB's bundled cpp-httplib with OpenSSL.
// Single compilation unit for httplib to avoid header bloat and ODR issues.
//
// Compiled with CPPHTTPLIB_OPENSSL_SUPPORT → namespace duckdb_httplib_openssl
// (separate from DuckDB core's duckdb_httplib → no symbol conflicts)
//===----------------------------------------------------------------------===//

// CPPHTTPLIB_OPENSSL_SUPPORT is set via CMake compile_definitions
#include "httplib.hpp"

#include "azure/azure_http.hpp"
#include "tds/tls/tls_ca_bundle.hpp"
#ifdef _WIN32
#include "tds/tls/tls_platform_trust.hpp"
#endif

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace duckdb {
namespace mssql {
namespace azure {

namespace httplib = duckdb_httplib_openssl;

std::chrono::steady_clock::time_point HttpFixedDeadline() {
	return std::chrono::steady_clock::now() + std::chrono::seconds(HTTP_FIXED_TIMEOUT_SECONDS);
}

// What is left of the deadline, or false when none is: the request is then not sent.
static bool Remaining(std::chrono::steady_clock::time_point deadline, std::chrono::microseconds &left) {
	left = std::chrono::duration_cast<std::chrono::microseconds>(deadline - std::chrono::steady_clock::now());
	return left.count() > 0;
}

static HttpResponse DeadlinePassed() {
	HttpResponse response;
	response.status = 0;
	response.error = "the deadline passed before the request was sent";
	return response;
}

// Far above any answer of Azure AD's: a token is a few KB.
static constexpr size_t MAX_ANSWER_BYTES = 1024 * 1024;

// A request httplib gave up on. Its own reason does not tell a timeout from a lost connection.
static HttpResponse NoAnswer(httplib::Error error, std::chrono::steady_clock::time_point deadline) {
	HttpResponse response;
	response.status = 0;
	response.error = httplib::to_string(error);
	// httplib waits in whole milliseconds, rounded down: its wait can end just before the deadline
	if (std::chrono::steady_clock::now() + std::chrono::milliseconds(10) >= deadline) {
		response.error = "timed out (" + response.error + ")";
	}
	return response;
}

// "host" or "host:port"; 443 when no port is named.
static int SplitPort(std::string &host) {
	const auto colon = host.rfind(':');
	if (colon == std::string::npos) {
		return 443;
	}
	const int port = std::atoi(host.c_str() + colon + 1);
	host.resize(colon);
	return port;
}

// The client's clock. The three timeouts bound one wait each, so the request as a whole needs two things more:
// - the maximum counts from the request's start, the dial and the TLS handshake included, and cuts the wait for more
//   of the answer: a server that sends a little at a time no longer restarts the clock. It does not cut an answer
//   whose bytes are always there already, so the answer's size is bounded too;
// - a quiet shutdown: httplib's SSL_shutdown waits for the peer's close_notify, a whole read timeout again after a
//   server that never answered. The client serves one request, so nothing is lost by not waiting.
// What the deadline does not bound is listed at HttpPost's declaration.
static void SetTimeouts(httplib::ClientImpl &client, std::chrono::microseconds left) {
	const time_t sec = static_cast<time_t>(left.count() / 1000000);
	const time_t usec = static_cast<time_t>(left.count() % 1000000);
	client.set_connection_timeout(sec, usec);
	client.set_read_timeout(sec, usec);
	client.set_write_timeout(sec, usec);
	// 0 is "no maximum" to httplib
	client.set_max_timeout(static_cast<time_t>(std::max<int64_t>(1, left.count() / 1000)));
	client.set_payload_max_length(MAX_ANSWER_BYTES);
}

static void SetDeadline(httplib::SSLClient &client, std::chrono::microseconds left) {
	SetTimeouts(client, left);
	if (auto *ctx = static_cast<SSL_CTX *>(client.tls_context())) {
		SSL_CTX_set_quiet_shutdown(ctx, 1);
	}
}

// The client's clock and, on Linux, the distribution's CA bundle: httplib's system certificates there are OpenSSL's
// default paths alone, which a distribution keeping neither /etc/ssl/cert.pem nor hashed links (Azure Linux, the RHEL
// family) leaves empty (spec 096's lab). The bundle is added to them (enable_system_ca: else a CA file replaces them),
// so the token requests trust what the TDS tunnel trusts; SSL_CERT_FILE / SSL_CERT_DIR, when set, are httplib's to
// honour as before, which it does not on Windows. There the TDS tunnel's anchors and rules are added: httplib opens the
// certificate stores for writing too, which App Service's sandbox denies, and was left with none (spec 096's lab).
static void Configure(httplib::SSLClient &client, std::chrono::microseconds left) {
	SetDeadline(client, left);
#ifdef _WIN32
	if (auto *ctx = static_cast<SSL_CTX *>(client.tls_context())) {
		duckdb::tds::tls::UsePlatformTrust(ctx, duckdb::tds::tls::ReadPlatformTrust());
	}
#endif
	const std::string bundle = duckdb::tds::tls::SystemCaBundle();
	if (!bundle.empty()) {
		client.set_ca_cert_path(bundle);
		client.enable_system_ca(true);
	}
}

HttpResponse HttpPost(const std::string &host, const std::string &path,
					  const std::map<std::string, std::string> &params,
					  std::chrono::steady_clock::time_point deadline) {
	std::chrono::microseconds left;
	if (!Remaining(deadline, left)) {
		return DeadlinePassed();
	}
	std::string name = host;
	const int port = SplitPort(name);
	httplib::SSLClient client(name, port);
	Configure(client, left);

	// Convert std::map to httplib::Params (multimap)
	httplib::Params http_params;
	for (const auto &kv : params) {
		http_params.emplace(kv.first, kv.second);
	}

	auto res = client.Post(path, http_params);

	if (!res) {
		return NoAnswer(res.error(), deadline);
	}

	HttpResponse response;
	response.status = res->status;
	response.body = res->body;
	return response;
}

HttpResponse HttpPost(const std::string &host, const std::string &path, const std::string &body,
					  const std::string &content_type, std::chrono::steady_clock::time_point deadline) {
	std::chrono::microseconds left;
	if (!Remaining(deadline, left)) {
		return DeadlinePassed();
	}
	std::string name = host;
	const int port = SplitPort(name);
	httplib::SSLClient client(name, port);
	Configure(client, left);

	auto res = client.Post(path, body, content_type);

	if (!res) {
		return NoAnswer(res.error(), deadline);
	}

	HttpResponse response;
	response.status = res->status;
	response.body = res->body;
	return response;
}

// The request of a managed identity's source on a client that has its clock: a GET, or a POST of `form`.
static HttpResponse IdentityRequest(httplib::ClientImpl &client, const std::string &path, const std::string *form,
									const std::map<std::string, std::string> &headers,
									std::chrono::steady_clock::time_point deadline) {
	client.set_follow_location(false);	// the headers and the token stay with the host that was checked

	httplib::Headers http_headers;
	for (const auto &kv : headers) {
		http_headers.emplace(kv.first, kv.second);
	}
	// Counted here: httplib reports an answer past its own cap as a failed read, like a lost connection.
	client.set_payload_max_length(2 * MAX_ANSWER_BYTES);
	HttpResponse response;
	response.status = 0;
	const auto receive = [&response](const char *data, size_t length) {
		if (length > MAX_ANSWER_BYTES - response.body.size()) {
			response.too_large = true;
			return false;
		}
		response.body.append(data, length);
		return true;
	};
	auto res = form ? client.Post(path, http_headers, *form, "application/x-www-form-urlencoded", receive)
					: client.Get(path, http_headers, receive);
	if (response.too_large) {
		response.body.clear();
		response.error = "the answer is larger than 1 MiB";
		return response;
	}
	if (!res) {
		HttpResponse none = NoAnswer(res.error(), deadline);
		none.not_connected =
			res.error() == httplib::Error::Connection || res.error() == httplib::Error::ConnectionTimeout;
		return none;
	}

	response.status = res->status;
	response.retry_after = res->get_header_value("Retry-After");
	response.challenge = res->get_header_value("WWW-Authenticate");
	return response;
}

// HttpGet, and HttpPlainPost when `form` is given.
static HttpResponse PlainRequest(const std::string &address, int port, const std::string &path, const std::string *form,
								 const std::map<std::string, std::string> &headers, const IdentityHosts &allowed,
								 std::chrono::steady_clock::time_point deadline,
								 std::chrono::milliseconds connect_limit) {
	if (!allowed.AllowsAddress(address)) {
		HttpResponse response;
		response.status = 0;
		response.error = "plain HTTP to '" + address + "' is refused";
		return response;
	}
	std::chrono::microseconds left;
	if (!Remaining(deadline, left)) {
		return DeadlinePassed();
	}
	httplib::ClientImpl client(address, port);
	SetTimeouts(client, left);
	if (connect_limit.count() > 0 && connect_limit < left) {
		client.set_connection_timeout(static_cast<time_t>(connect_limit.count() / 1000),
									  static_cast<time_t>(connect_limit.count() % 1000 * 1000));
	}
	return IdentityRequest(client, path, form, headers, deadline);
}

HttpResponse HttpGet(const std::string &address, int port, const std::string &path,
					 const std::map<std::string, std::string> &headers, const IdentityHosts &allowed,
					 std::chrono::steady_clock::time_point deadline, std::chrono::milliseconds connect_limit) {
	return PlainRequest(address, port, path, nullptr, headers, allowed, deadline, connect_limit);
}

HttpResponse HttpPlainPost(const std::string &address, int port, const std::string &path, const std::string &form,
						   const std::map<std::string, std::string> &headers, const IdentityHosts &allowed,
						   std::chrono::steady_clock::time_point deadline) {
	return PlainRequest(address, port, path, &form, headers, allowed, deadline, std::chrono::milliseconds(0));
}

// The SHA-1 of the certificate the server presented, 40 hex digits in lower case, or "".
static std::string PeerThumbprint(SSL *ssl) {
	X509 *const certificate = SSL_get1_peer_certificate(ssl);
	if (!certificate) {
		return "";
	}
	unsigned char digest[EVP_MAX_MD_SIZE];
	unsigned int length = 0;
	const bool digested = X509_digest(certificate, EVP_sha1(), digest, &length) == 1;
	X509_free(certificate);
	std::string text;
	for (unsigned int i = 0; digested && i < length; i++) {
		text += "0123456789abcdef"[digest[i] >> 4];
		text += "0123456789abcdef"[digest[i] & 15];
	}
	return text;
}

HttpResponse HttpPinnedGet(const std::string &host, int port, const std::string &path,
						   const std::map<std::string, std::string> &headers, const std::string &thumbprint,
						   std::chrono::steady_clock::time_point deadline) {
	std::chrono::microseconds left;
	if (!Remaining(deadline, left)) {
		return DeadlinePassed();
	}
	std::string expected = thumbprint;
	for (char &c : expected) {
		c = c >= 'A' && c <= 'F' ? static_cast<char>(c - 'A' + 'a') : c;
	}
	if (expected.size() != 40 || expected.find_first_not_of("0123456789abcdef") != std::string::npos) {
		HttpResponse response;
		response.status = 0;
		response.error = "the certificate's thumbprint is not a SHA-1, 40 hex digits";
		return response;
	}
	httplib::SSLClient client(host, port);
	SetDeadline(client, left);
	// As the TDS connections: a session accepted once is not negotiated again.
	if (auto *context = static_cast<SSL_CTX *>(client.tls_context())) {
		SSL_CTX_set_options(context, SSL_OP_NO_RENEGOTIATION);
	}
	// httplib's own checks are off for the verifier's: it is asked in every handshake, and refuses what it cannot read.
	client.enable_server_certificate_verification(false);
	std::string presented;
	bool refused = false;
	client.set_session_verifier([&](httplib::tls::session_t session) {
		presented = PeerThumbprint(static_cast<SSL *>(session));
		refused = presented.empty() || presented != expected;
		return refused ? httplib::SSLVerifierResponse::CertificateRejected
					   : httplib::SSLVerifierResponse::CertificateAccepted;
	});
	HttpResponse response = IdentityRequest(client, path, nullptr, headers, deadline);
	if (refused) {
		response.wrong_certificate = true;
		response.error = presented.empty() ? "the server presented no certificate that can be read"
										   : "the server's certificate has the thumbprint '" + presented + "', not '" +
												 expected + "'";
	}
	return response;
}

std::string UrlEncode(const std::string &value) {
	return httplib::encode_query_component(value);
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
