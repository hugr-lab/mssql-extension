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

namespace duckdb {
namespace mssql {
namespace azure {

namespace httplib = duckdb_httplib_openssl;

// The client's timeouts and, on Linux, the distribution's CA bundle: httplib's system certificates there are OpenSSL's
// default paths alone, which a distribution keeping neither /etc/ssl/cert.pem nor hashed links (Azure Linux, the RHEL
// family) leaves empty (spec 096's lab). The bundle is added to them (enable_system_ca: else a CA file replaces them),
// so the token requests trust what the TDS tunnel trusts; SSL_CERT_FILE / SSL_CERT_DIR, when set, are httplib's to
// honour as before.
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

static void Configure(httplib::SSLClient &client, std::chrono::microseconds left) {
	const time_t sec = static_cast<time_t>(left.count() / 1000000);
	const time_t usec = static_cast<time_t>(left.count() % 1000000);
	client.set_connection_timeout(sec, usec);
	client.set_read_timeout(sec, usec);
	client.set_write_timeout(sec, usec);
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
	httplib::SSLClient client(host);
	Configure(client, left);

	// Convert std::map to httplib::Params (multimap)
	httplib::Params http_params;
	for (const auto &kv : params) {
		http_params.emplace(kv.first, kv.second);
	}

	auto res = client.Post(path, http_params);

	HttpResponse response;
	if (!res) {
		response.status = 0;
		response.error = httplib::to_string(res.error());
		return response;
	}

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
	httplib::SSLClient client(host);
	Configure(client, left);

	auto res = client.Post(path, body, content_type);

	HttpResponse response;
	if (!res) {
		response.status = 0;
		response.error = httplib::to_string(res.error());
		return response;
	}

	response.status = res->status;
	response.body = res->body;
	return response;
}

std::string UrlEncode(const std::string &value) {
	return httplib::encode_query_component(value);
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
