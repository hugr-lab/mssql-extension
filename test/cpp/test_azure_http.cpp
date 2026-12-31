// test/cpp/test_azure_http.cpp
//
// Spec 096 PR 1a (§ D1): HttpPost ends at its deadline. An OpenSSL server on
// loopback, with a certificate made now, answers at once, never, or a little at
// a time. It has to be TLS: a request that timed out used to wait once more in
// the TLS shutdown, which a plain server does not show.
//
// PR 4 (§ D5): a pod's federated token exchanged with that server as Azure AD, through
// the token source and the AZURE_AUTHORITY_HOST of the Environment it is given.
//
// PR 8 (§ D1): Service Fabric's token service, whose certificate is trusted by its thumbprint alone.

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
#include <cctype>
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
#include "azure/azure_secret_reader.hpp"
#include "azure/azure_token_source.hpp"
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

	//! `as_fabric`: like Service Fabric's (M10), RSA, signed with SHA-1, without names; not put in g_test_ca.
	bool Create(bool as_fabric = false) {
		key = as_fabric ? EVP_RSA_gen(2048) : EVP_EC_gen("P-256");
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
		if (as_fabric) {
			return X509_sign(cert, key, EVP_sha1()) > 0;
		}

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

	//! The certificate's SHA-1, in lower case as the platform gives it.
	std::string Thumbprint() const {
		unsigned char digest[EVP_MAX_MD_SIZE];
		unsigned int length = 0;
		X509_digest(cert, EVP_sha1(), digest, &length);
		std::string text;
		char hex[3];
		for (unsigned int i = 0; i < length; i++) {
			std::snprintf(hex, sizeof(hex), "%02x", digest[i]);
			text += hex;
		}
		return text;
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

enum class Answer { AtOnce, Never, SmallRecords, Endless, Reply };

//! Serves one connection, then ends. It holds the connection until the client
//! is done, so that nothing but the client's own clock ends the request.
struct Server {
	int listen_fd = -1;
	int port = 0;
	SSL_CTX *ctx = nullptr;
	std::atomic<bool> client_done{false};
	std::string reply;	  // Serve(Answer::Reply): the whole answer
	std::string request;  // what was asked for it; read after the thread has ended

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
		char buffer[4096];
		if (answer == Answer::Reply) {
			if (SSL_accept(ssl) == 1) {
				ReadRequest(ssl);
				SSL_write(ssl, reply.data(), static_cast<int>(reply.size()));
			}
		} else if (SSL_accept(ssl) == 1 && SSL_read(ssl, buffer, sizeof(buffer)) > 0) {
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

	void ReadRequest(SSL *ssl) {
		char buffer[4096];
		int count;
		while ((count = SSL_read(ssl, buffer, sizeof(buffer))) > 0) {
			request.append(buffer, static_cast<size_t>(count));
			const size_t end = request.find("\r\n\r\n");
			const size_t length = request.find("Content-Length: ");
			if (end != std::string::npos &&
				(length == std::string::npos ||
				 request.size() >= end + 4 + static_cast<size_t>(std::atoi(request.c_str() + length + 16)))) {
				return;
			}
		}
	}

	//! A request that never connected leaves the server in accept(): this ends it.
	void Finish(std::thread &serving) {
		client_done = true;
		shutdown(listen_fd, SHUT_RDWR);
		int wake = socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in addr;
		std::memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = htons(static_cast<uint16_t>(port));
		(void)connect(wake, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
		close(wake);
		serving.join();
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
	server.Finish(serving);
	return timed;
}

//! One exchange of `chain`'s one step: the pod's variables, `more` over them, and the server's answer.
struct Exchange {
	TokenOutcome outcome;
	std::string request;
	std::vector<std::string> log;
	double seconds = 0;
};

static Exchange RunExchange(const ServerIdentity &id, const std::string &chain, const std::string &token_file,
							const std::string &status, const std::string &body,
							const std::map<std::string, std::string> &more = {}, const std::string &tenant = "") {
	Exchange exchange;
	Server server;
	if (!server.Start(id)) {
		Check(false, "the test server starts");
		return exchange;
	}
	server.reply = "HTTP/1.1 " + status + "\r\nContent-Length: " + std::to_string(body.size()) +
				   "\r\nConnection: close\r\n\r\n" + body;
	std::map<std::string, std::string> variables = {
		{"AZURE_FEDERATED_TOKEN_FILE", token_file},
		{"AZURE_CLIENT_ID", "client-1"},
		{"AZURE_TENANT_ID", "tenant-1"},
		{"AZURE_AUTHORITY_HOST", "https://127.0.0.1:" + std::to_string(server.port) + "/"}};
	for (const auto &variable : more) {
		variables[variable.first] = variable.second;
	}
	Environment environment;
	environment.lookup = [&variables](const std::string &name, std::string &value) {
		const auto found = variables.find(name);
		if (found == variables.end()) {
			return false;
		}
		value = found->second;
		return true;
	};
	AzureSecretInfo secret;
	secret.secret_name = "pod";
	secret.provider = "credential_chain";
	secret.chain = chain;
	secret.tenant_id = tenant;
	std::thread serving([&server]() { server.Serve(Answer::Reply); });
	auto sources = MakeTokenSources(secret, SourceMode::Choosing, environment, nullptr,
									[&exchange](const std::string &message) { exchange.log.push_back(message); });
	SourceCall call;
	call.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	call.allow_interactive = false;
	exchange.outcome = sources[0]->Acquire(call);
	server.Finish(serving);
	exchange.request = server.request;
	return exchange;
}

static bool Has(const std::string &text, const std::string &part) {
	return text.find(part) != std::string::npos;
}

static void WriteFile(const std::string &path, const std::string &text) {
	FILE *f = fopen(path.c_str(), "w");
	fwrite(text.data(), 1, text.size(), f);
	fclose(f);
}

static void TestFederatedToken(const ServerIdentity &id) {
	const std::string path = id.pem_path + ".token";
	const std::string granted = "{\"token_type\":\"Bearer\",\"expires_in\":3599,\"access_token\":\"granted\"}";
	for (const std::string chain : {"workload_identity", "env"}) {
		WriteFile(path, "first.pod+token\n");
		auto exchange = RunExchange(id, chain, path, "200 OK", granted);
		Check(exchange.outcome.kind == TokenOutcomeKind::Token && exchange.outcome.access_token == "granted",
			  chain + " exchanges the token: " + exchange.outcome.reason);
		Check(exchange.request.compare(0, 41, "POST /tenant-1/oauth2/v2.0/token HTTP/1.1") == 0, chain + ": the path");
		for (const std::string field :
			 {"grant_type=client_credentials", "client_id=client-1", "client_assertion=first.pod%2Btoken",
			  "client_assertion_type=urn:ietf:params:oauth:client-assertion-type:jwt-bearer",
			  "scope=https://database.windows.net//.default"}) {
			Check(Has(exchange.request, field), chain + " sends " + field + ": " + exchange.request);
		}
		Check(!Has(exchange.request, "token%0A") && !Has(exchange.request, "client_secret"),
			  chain + ": the token alone, no secret");
		Check(exchange.log.size() == 1 && Has(exchange.log[0], "client id client-1") && !Has(exchange.log[0], "first"),
			  chain + ": one line in the log, without the token");

		// Kubernetes replaces the file: it is read at every acquisition. The MSSQL side's tenant wins.
		WriteFile(path, "second");
		exchange = RunExchange(id, chain, path, "200 OK", granted, {}, "tenant-2");
		Check(Has(exchange.request, "client_assertion=second") && Has(exchange.request, "POST /tenant-2/"),
			  chain + ": the file as it is now, the tenant given: " + exchange.request);
	}

	const std::string refusal =
		"{\"error\":\"invalid_client\",\"error_description\":\"AADSTS70025: The client 'x' has no configured "
		"federated identity credentials.\"}";
	auto refused = RunExchange(id, "workload_identity", path, "401 Unauthorized", refusal);
	Check(refused.outcome.kind == TokenOutcomeKind::Failed && Has(refused.outcome.reason, "AADSTS70025") &&
			  Has(refused.outcome.reason, "no federated credential, or there is no such identity"),
		  "a refusal is passed on with its causes: " + refused.outcome.reason);
	refused = RunExchange(id, "workload_identity", path, "401 Unauthorized",
						  "{\"error\":\"invalid_client\",\"error_description\":\"AADSTS700212: audience\"}",
						  {{"AZURE_KUBERNETES_TOKEN_PROXY", "https://proxy"}});
	Check(Has(refused.outcome.reason, "AADSTS700212") && Has(refused.outcome.reason, "identity bindings"),
		  "identity bindings are named: " + refused.outcome.reason);
	refused = RunExchange(id, "env", path, "400 Bad Request", "{\"error_description\":\"bad assertion second\"}");
	Check(Has(refused.outcome.reason, "not shown") && !Has(refused.outcome.reason, "second"),
		  "an answer that repeats the token is not shown: " + refused.outcome.reason);
	WriteFile(path, "head.claims.signature-of-the-pod");
	refused = RunExchange(id, "env", path, "400 Bad Request", "{\"error_description\":\"...signature-of-the-pod\"}");
	Check(Has(refused.outcome.reason, "not shown") && !Has(refused.outcome.reason, "of-the-pod"),
		  "nor one that repeats its signature: " + refused.outcome.reason);
	unlink(path.c_str());
}

//! PROVIDER managed_identity in a Service Fabric application whose service has the certificate `id`.
static Exchange RunFabric(const ServerIdentity &id, const std::string &thumbprint, const std::string &status,
						  const std::string &body, const std::string &id_key = "",
						  SourceMode mode = SourceMode::Outright) {
	Exchange exchange;
	Server server;
	if (!server.Start(id)) {
		Check(false, "the test server starts");
		return exchange;
	}
	server.reply = "HTTP/1.1 " + status + "\r\nContent-Length: " + std::to_string(body.size()) +
				   "\r\nConnection: close\r\n\r\n" + body;
	const std::map<std::string, std::string> variables = {
		{"IDENTITY_ENDPOINT", "https://127.0.0.1:" + std::to_string(server.port) + "/metadata/identity/oauth2/token"},
		{"IDENTITY_HEADER", "f-secret"},
		{"IDENTITY_SERVER_THUMBPRINT", thumbprint}};
	Environment environment;
	environment.lookup = [&variables](const std::string &name, std::string &value) {
		const auto found = variables.find(name);
		if (found == variables.end()) {
			return false;
		}
		value = found->second;
		return true;
	};
	AzureSecretInfo secret;
	secret.secret_name = "fabric";
	secret.provider = mode == SourceMode::Outright ? "managed_identity" : "credential_chain";
	secret.chain = mode == SourceMode::Outright ? "" : "managed_identity";
	secret.identity_key = id_key;
	secret.identity_value = id_key.empty() ? "" : "x";
	secret.identity_hosts = "nonsense";	 // the setting is for plain HTTP: not even read here
	std::thread serving([&server]() { server.Serve(Answer::Reply); });
	auto sources = MakeTokenSources(secret, mode, environment, nullptr,
									[&exchange](const std::string &message) { exchange.log.push_back(message); });
	SourceCall call;
	const auto start = std::chrono::steady_clock::now();
	call.deadline = start + std::chrono::seconds(10);
	call.allow_interactive = false;
	exchange.outcome = sources[0]->Acquire(call);
	exchange.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	server.Finish(serving);
	exchange.request = server.request;
	return exchange;
}

static void TestServiceFabric(const ServerIdentity &trusted) {
	ServerIdentity fabric;
	if (!fabric.Create(true)) {
		Check(false, "the token service's certificate is made");
		return;
	}
	const std::string pin = fabric.Thumbprint();
	std::string upper = pin;
	for (char &c : upper) {
		c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
	}
	const std::string token = "{\"access_token\":\"granted\",\"expires_on\":4102444800}";
	for (const auto &thumbprint : {pin, upper}) {
		auto exchange = RunFabric(fabric, thumbprint, "200 OK", token);
		Check(exchange.outcome.kind == TokenOutcomeKind::Token && exchange.outcome.access_token == "granted",
			  "the certificate the thumbprint names: " + exchange.outcome.reason);
		Check(
			Has(exchange.request, "GET /metadata/identity/oauth2/token?api-version=2019-07-01-preview&resource=http") &&
				Has(exchange.request, "database.windows.net"),
			"the request: " + exchange.request);
		Check(Has(exchange.request, "\r\nsecret: f-secret\r\n") && !Has(exchange.request, "Metadata:"),
			  "the header: " + exchange.request);
		Check(exchange.log.size() == 1 &&
				  Has(exchange.log[0], "Service Fabric's token service at https://127.0.0.1:") &&
				  !Has(exchange.log[0], "f-secret"),
			  "one INFO line, without the header");
	}

	// It is the thumbprint that admits it: the checks every other request makes do not.
	{
		Server server;
		Check(server.Start(fabric), "the test server starts");
		std::thread serving([&server]() { server.Serve(Answer::Reply); });
		const auto response = HttpPost("127.0.0.1:" + std::to_string(server.port), "/", "k=v", "text/plain",
									   std::chrono::steady_clock::now() + std::chrono::seconds(10));
		server.Finish(serving);
		Check(Has(response.error, "verification failed") && server.request.empty(),
			  "without a pin its certificate is refused: " + response.error);
	}
	// Another certificate is refused before the header is sent, also one the trust store takes; and at once.
	for (const ServerIdentity *other : {&trusted, static_cast<const ServerIdentity *>(&fabric)}) {
		const std::string wrong = other == &trusted ? pin : trusted.Thumbprint();
		auto exchange = RunFabric(*other, wrong, "200 OK", token);
		Check(exchange.outcome.kind == TokenOutcomeKind::Failed && exchange.request.empty() && exchange.seconds < 5 &&
				  Has(exchange.outcome.reason, "has the thumbprint '" + other->Thumbprint() + "', not '" + wrong + "'"),
			  "another certificate: " + exchange.outcome.reason + exchange.request);
		exchange = RunFabric(*other, wrong, "200 OK", token, "", SourceMode::Choosing);
		Check(exchange.outcome.kind == TokenOutcomeKind::Failed && exchange.request.empty() &&
				  Has(exchange.outcome.reason, "has the thumbprint"),
			  "another certificate ends a chain: " + exchange.outcome.reason);
	}

	// A pin that no certificate can have is an error of its own: port 1 would answer "refused" if it were dialled.
	for (const auto &malformed : {std::string(), pin.substr(1), pin + "0", "g" + pin.substr(1)}) {
		const auto response = HttpPinnedGet("127.0.0.1", 1, "/", {}, malformed,
											std::chrono::steady_clock::now() + std::chrono::seconds(10));
		Check(response.status == 0 && !response.not_connected && Has(response.error, "is not a SHA-1, 40 hex digits"),
			  "a malformed pin '" + malformed + "': " + response.error);
	}

	auto refused = RunFabric(fabric, pin, "401 Unauthorized", "");
	Check(refused.outcome.kind == TokenOutcomeKind::Failed &&
			  Has(refused.outcome.reason, "HTTP 401; the endpoint did not take IDENTITY_HEADER"),
		  "a wrong header: " + refused.outcome.reason);
	// final, though a 500: this server answers one request, so a second would time out and the reason say so
	refused = RunFabric(fabric, pin, "500 X", "{\"title\":\"t\",\"detail\":\"query token failed\"}");
	Check(refused.outcome.kind == TokenOutcomeKind::Failed &&
			  Has(refused.outcome.reason, "HTTP 500: query token failed") && !Has(refused.outcome.reason, "(asked"),
		  "a refused resource: " + refused.outcome.reason);
	refused = RunFabric(fabric, pin, "500 X", "{\"error\":\"Index (zero based)\"}");
	Check(Has(refused.outcome.reason, "HTTP 500: Index (zero based)"), "its other form: " + refused.outcome.reason);
	for (const std::string key : {"client_id", "object_id", "resource_id"}) {
		refused = RunFabric(fabric, pin, "200 OK", token, key);
		Check(refused.outcome.kind == TokenOutcomeKind::Failed && refused.request.empty() &&
				  Has(refused.outcome.reason, "takes no id"),
			  key + " is refused before a request: " + refused.outcome.reason);
	}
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

	TestFederatedToken(id);
	TestServiceFabric(id);

	if (g_failures) {
		std::cerr << g_failures << " check(s) failed" << std::endl;
		return 1;
	}
	std::cout << "ALL AZURE HTTP TESTS PASSED" << std::endl;
	return 0;
}
#endif
