// test/cpp/test_azure_http.cpp
//
// Spec 096 PR 1a (§ D1): HttpPost ends at its deadline. An OpenSSL server on
// loopback, with a certificate made now, answers at once, never, or a little at
// a time. It has to be TLS: a request that timed out used to wait once more in
// the TLS shutdown, which a plain server does not show.

#ifdef _WIN32
#include <cstdio>
int main() {
	std::printf("test_azure_http: not built on Windows (CI runs the standalone list on POSIX)\n");
	return 0;
}
#else

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <csignal>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "azure/azure_http.hpp"
#include "tds/tls/tls_ca_bundle.hpp"

using namespace duckdb::mssql::azure;

// The certificates HttpPost trusts besides the system's: this test's own, on
// every platform (macOS's httplib reads the keychain, not SSL_CERT_FILE). All of
// tls_ca_bundle.hpp is defined here, so the library's is not linked in.
static std::string g_test_ca;

namespace duckdb {
namespace tds {
namespace tls {
const std::vector<std::string> &LinuxCaBundleCandidates() {
	static const std::vector<std::string> none;
	return none;
}
std::string FindCaBundle(const std::vector<std::string> &) {
	return g_test_ca;
}
std::string SystemCaBundle() {
	return g_test_ca;
}
}  // namespace tls
}  // namespace tds
}  // namespace duckdb

static int g_failures = 0;

static void Check(bool ok, const std::string &what) {
	if (!ok) {
		std::cerr << "FAIL: " << what << std::endl;
		g_failures++;
	}
}

struct ServerIdentity {
	EVP_PKEY *key = nullptr;
	X509 *cert = nullptr;
	std::string pem_path;  // the certificate, trusted through g_test_ca

	bool Create() {
		key = EVP_EC_gen("P-256");
		if (!key) {
			return false;
		}
		cert = X509_new();
		X509_set_version(cert, 2);
		ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
		X509_gmtime_adj(X509_getm_notBefore(cert), -60);
		X509_gmtime_adj(X509_getm_notAfter(cert), 3600);
		X509_NAME *name = X509_NAME_new();
		X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
								   reinterpret_cast<const unsigned char *>("aad.test.invalid"), -1, -1, 0);
		X509_set_subject_name(cert, name);
		X509_set_issuer_name(cert, name);
		X509_NAME_free(name);
		X509_set_pubkey(cert, key);

		X509V3_CTX ctx;
		X509V3_set_ctx_nodb(&ctx);
		X509V3_set_ctx(&ctx, cert, cert, nullptr, nullptr, 0);
		char san[] = "DNS:localhost,IP:127.0.0.1";
		X509_EXTENSION *ext = X509V3_EXT_conf_nid(nullptr, &ctx, NID_subject_alt_name, san);
		if (!ext) {
			return false;
		}
		X509_add_ext(cert, ext, -1);
		X509_EXTENSION_free(ext);
		if (!X509_sign(cert, key, EVP_sha256())) {
			return false;
		}

		char path_template[] = "/tmp/mssql_http_test_XXXXXX";
		int fd = mkstemp(path_template);
		if (fd < 0) {
			return false;
		}
		FILE *f = fdopen(fd, "w");
		PEM_write_X509(f, cert);
		fclose(f);
		pem_path = path_template;
		return true;
	}

	~ServerIdentity() {
		if (cert) {
			X509_free(cert);
		}
		if (key) {
			EVP_PKEY_free(key);
		}
		if (!pem_path.empty()) {
			unlink(pem_path.c_str());
		}
	}
};

enum class Answer { AtOnce, Never, SmallRecords, Endless };

//! Serves one connection, then ends. It holds the connection until the client
//! is done, so that nothing but the client's own clock ends the request.
struct Server {
	int listen_fd = -1;
	int port = 0;
	SSL_CTX *ctx = nullptr;
	std::atomic<bool> client_done{false};

	bool Start(const ServerIdentity &id) {
		ctx = SSL_CTX_new(TLS_server_method());
		if (!ctx || SSL_CTX_use_certificate(ctx, id.cert) != 1 || SSL_CTX_use_PrivateKey(ctx, id.key) != 1) {
			return false;
		}
		listen_fd = socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in addr;
		std::memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		socklen_t length = sizeof(addr);
		if (bind(listen_fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 || listen(listen_fd, 1) != 0 ||
			getsockname(listen_fd, reinterpret_cast<sockaddr *>(&addr), &length) != 0) {
			return false;
		}
		port = ntohs(addr.sin_port);
		return true;
	}

	void Serve(Answer answer) {
		int fd = accept(listen_fd, nullptr, nullptr);
		if (fd < 0) {
			return;
		}
		SSL *ssl = SSL_new(ctx);
		SSL_set_fd(ssl, fd);
		char request[4096];
		if (SSL_accept(ssl) == 1 && SSL_read(ssl, request, sizeof(request)) > 0) {
			std::string head = "HTTP/1.1 200 OK\r\nContent-Length: 60\r\nConnection: close\r\n\r\n";
			if (answer == Answer::Endless) {
				head = "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n";
			}
			if (answer != Answer::Never) {
				SSL_write(ssl, head.data(), static_cast<int>(head.size()));
			}
			const std::string block(4096, 'x');
			while (answer == Answer::Endless && !client_done && SSL_write(ssl, block.data(), 4096) > 0) {
			}
			for (int i = 0; i < 60 && (answer == Answer::AtOnce || answer == Answer::SmallRecords) && !client_done;
				 i++) {
				if (answer == Answer::SmallRecords) {
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
				}
				if (SSL_write(ssl, "x", 1) <= 0) {
					break;
				}
			}
		}
		while (!client_done) {
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		SSL_free(ssl);
		close(fd);
	}

	~Server() {
		if (listen_fd >= 0) {
			close(listen_fd);
		}
		SSL_CTX_free(ctx);
	}
};

struct Timed {
	HttpResponse response;
	double seconds = 0;
};

static Timed Request(const ServerIdentity &id, Answer answer, std::chrono::milliseconds budget, bool form) {
	Timed timed;
	Server server;
	if (!server.Start(id)) {
		Check(false, "the test server starts");
		return timed;
	}
	std::thread serving([&server, answer]() { server.Serve(answer); });
	const std::string host = "127.0.0.1:" + std::to_string(server.port);
	const auto start = std::chrono::steady_clock::now();
	if (form) {
		std::map<std::string, std::string> params;
		params["k"] = "v";
		timed.response = HttpPost(host, "/token", params, start + budget);
	} else {
		timed.response = HttpPost(host, "/token", "k=v", "text/plain", start + budget);
	}
	timed.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	server.client_done = true;
	// a request that never connected leaves the server in accept()
	shutdown(server.listen_fd, SHUT_RDWR);
	int wake = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in addr;
	std::memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = htons(static_cast<uint16_t>(server.port));
	(void)connect(wake, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
	close(wake);
	serving.join();
	return timed;
}

int main() {
	std::signal(SIGPIPE, SIG_IGN);
	ServerIdentity id;
	if (!id.Create()) {
		std::cerr << "FAIL: could not create the test certificate" << std::endl;
		return 1;
	}
	g_test_ca = id.pem_path;

	for (bool form : {true, false}) {
		const std::string kind = form ? " (form)" : " (body)";
		auto answered = Request(id, Answer::AtOnce, std::chrono::seconds(20), form);
		Check(answered.response.Success() && answered.response.body.size() == 60,
			  "a prompt answer is read" + kind + ": " + answered.response.error);
		Check(answered.seconds < 5, "a prompt answer returns at once" + kind);

		// an answer whose bytes are always there: the wait for more never comes, its size ends it
		auto endless = Request(id, Answer::Endless, std::chrono::seconds(20), form);
		Check(!endless.response.error.empty(), "an endless answer is an error" + kind);
		Check(endless.seconds < 10, "an endless answer is cut" + kind);
		std::cout << "  an endless answer" << kind << ": " << endless.seconds << " s, " << endless.response.error
				  << std::endl;

		// 2 s of budget; 4 s was the wait doubled by the TLS shutdown, 6 s is the slow answer's length
		for (auto answer : {Answer::Never, Answer::SmallRecords}) {
			const std::string what = (answer == Answer::Never ? "no answer" : "a slow answer") + kind;
			auto timed = Request(id, answer, std::chrono::seconds(2), form);
			Check(timed.response.error.compare(0, 9, "timed out") == 0,
				  what + " says it timed out: " + timed.response.error);
			Check(timed.seconds > 1.9 && timed.seconds < 3.5,
				  what + " ends at the deadline, took " + std::to_string(timed.seconds) + " s");
			std::cout << "  " << what << ": " << timed.seconds << " s, " << timed.response.error << std::endl;
		}
	}

	if (g_failures) {
		std::cerr << g_failures << " check(s) failed" << std::endl;
		return 1;
	}
	std::cout << "ALL AZURE HTTP TESTS PASSED" << std::endl;
	return 0;
}
#endif
