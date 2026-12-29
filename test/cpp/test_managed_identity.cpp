// test/cpp/test_managed_identity.cpp
//
// Spec 096 PR 2: PROVIDER managed_identity. § D2's choice of the endpoint, the
// plain-HTTP rule, and the VM's source against a server on loopback that answers
// as the metadata service was measured to (measured/M2.md, M4.md). The source
// reaches it through AZURE_POD_IDENTITY_AUTHORITY_HOST in the Environment it is
// given; the process's own environment is not touched. What this does not cover:
// the dial to 169.254.169.254 itself.

#ifdef _WIN32
#include <cstdio>
int main() {
	std::printf("test_managed_identity: not built on Windows (CI runs the standalone list on POSIX)\n");
	return 0;
}
#else

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <csignal>

#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "azure/azure_http.hpp"
#include "azure/azure_json.hpp"
#include "azure/azure_managed_identity.hpp"

using namespace duckdb::mssql::azure;

static int g_failures = 0;

static void Check(bool ok, const std::string &what) {
	if (!ok) {
		std::cerr << "FAIL: " << what << std::endl;
		g_failures++;
	}
}

static bool Has(const std::string &text, const std::string &part) {
	return text.find(part) != std::string::npos;
}

static Environment MapEnvironment(const std::map<std::string, std::string> &values) {
	Environment environment;
	environment.lookup = [values](const std::string &name, std::string &value) {
		auto it = values.find(name);
		if (it == values.end()) {
			return false;
		}
		value = it->second;
		return true;
	};
	return environment;
}

static std::string Base64Url(const std::string &input) {
	static const char *const CHARS = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
	std::string out;
	unsigned bits = 0;
	int count = 0;
	for (unsigned char c : input) {
		bits = (bits << 8) | c;
		count += 8;
		while (count >= 6) {
			count -= 6;
			out += CHARS[(bits >> count) & 63];
		}
	}
	if (count > 0) {
		out += CHARS[(bits << (6 - count)) & 63];
	}
	return out;
}

static std::string Jwt(int seconds_left, const std::string &mark = "o") {
	const int64_t exp = static_cast<int64_t>(std::time(nullptr)) + seconds_left;
	return Base64Url("{\"alg\":\"RS256\",\"typ\":\"JWT\"}") + "." +
		   Base64Url("{\"aud\":\"https://database.windows.net/\",\"exp\":" + std::to_string(exp) + ",\"oid\":\"" +
					 mark + "\",\"tid\":\"t\"}") +
		   ".sig";
}

struct Answer {
	int status = 200;
	std::string body;
	std::string headers;  // each with its \r\n
	bool never = false;	  // the request is read and not answered
};

static Answer Token(const std::string &token) {
	Answer answer;
	answer.body = "{\"access_token\":\"" + token + "\",\"client_id\":\"c\",\"expires_in\":\"86000\",\"expires_on\":\"" +
				  std::to_string(static_cast<int64_t>(std::time(nullptr)) + 86000) +
				  "\",\"resource\":\"https://database.windows.net/\",\"token_type\":\"Bearer\"}";
	return answer;
}

static Answer Refuse(int status, const std::string &description = "", const std::string &headers = "") {
	Answer answer;
	answer.status = status;
	answer.headers = headers;
	if (!description.empty()) {
		answer.body = "{\"error\":\"invalid_request\",\"error_description\":\"" + description + "\"}";
	}
	return answer;
}

//! Answers each request with the next of `answers`, the last one from then on.
class MetadataService {
public:
	explicit MetadataService(std::vector<Answer> answers) : answers_(std::move(answers)) {
		listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in addr = Address(0);
		socklen_t length = sizeof(addr);
		if (bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 || listen(listen_fd_, 8) != 0 ||
			getsockname(listen_fd_, reinterpret_cast<sockaddr *>(&addr), &length) != 0) {
			Check(false, "the test server starts");
			return;
		}
		port_ = ntohs(addr.sin_port);
		thread_ = std::thread([this]() { Serve(); });
	}
	~MetadataService() {
		stop_ = true;
		int wake = socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in addr = Address(port_);
		(void)connect(wake, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
		close(wake);
		if (thread_.joinable()) {
			thread_.join();
		}
		for (int fd : held_) {
			close(fd);
		}
		close(listen_fd_);
	}

	std::string Url() const {
		return "http://127.0.0.1:" + std::to_string(port_);
	}
	int Port() const {
		return port_;
	}
	std::vector<std::string> Requests() {
		std::lock_guard<std::mutex> lock(mutex_);
		return requests_;
	}

private:
	static sockaddr_in Address(int port) {
		sockaddr_in addr;
		std::memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = htons(static_cast<uint16_t>(port));
		return addr;
	}
	void Serve() {
		size_t next = 0;
		while (true) {
			int fd = accept(listen_fd_, nullptr, nullptr);
			if (stop_ || fd < 0) {
				if (fd >= 0) {
					close(fd);
				}
				return;
			}
			std::string request;
			char buffer[4096];
			while (!Has(request, "\r\n\r\n")) {
				ssize_t count = recv(fd, buffer, sizeof(buffer), 0);
				if (count <= 0) {
					break;
				}
				request.append(buffer, static_cast<size_t>(count));
			}
			{
				std::lock_guard<std::mutex> lock(mutex_);
				requests_.push_back(request);
			}
			const Answer &answer = answers_[std::min(next++, answers_.size() - 1)];
			if (answer.never) {
				held_.push_back(fd);
				continue;
			}
			const std::string text = "HTTP/1.1 " + std::to_string(answer.status) +
									 " X\r\nServer: IMDS/150.870.65.2288\r\n" + answer.headers +
									 "Content-Length: " + std::to_string(answer.body.size()) +
									 "\r\nConnection: close\r\n\r\n" + answer.body;
			(void)send(fd, text.data(), text.size(), 0);
			close(fd);
		}
	}

	std::vector<Answer> answers_;
	int listen_fd_ = -1;
	int port_ = 0;
	std::atomic<bool> stop_{false};
	std::thread thread_;
	std::vector<int> held_;
	std::mutex mutex_;
	std::vector<std::string> requests_;
};

struct Asked {
	TokenOutcome outcome;
	double seconds = 0;
	std::vector<std::string> log;
};

static Asked Ask(const std::map<std::string, std::string> &variables, const std::string &id_key = "",
				 const std::string &id_value = "", std::chrono::milliseconds budget = std::chrono::seconds(20),
				 std::function<bool()> interrupted = nullptr) {
	Asked asked;
	AzureSecretInfo secret;
	secret.secret_name = "mi";
	secret.provider = "managed_identity";
	secret.identity_key = id_key;
	secret.identity_value = id_value;
	auto log = std::make_shared<std::vector<std::string>>();
	auto sources = MakeTokenSources(secret, MapEnvironment(variables), nullptr,
									[log](const std::string &message) { log->push_back(message); });
	Check(sources.size() == 1 && std::string(sources[0]->Name()) == "managed_identity", "one step, managed_identity");
	SourceCall call;
	const auto start = std::chrono::steady_clock::now();
	call.deadline = start + budget;
	call.interrupted = interrupted;
	call.allow_interactive = false;
	asked.outcome = sources[0]->Acquire(call);
	asked.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	asked.log = *log;
	return asked;
}

static Asked Ask(MetadataService &service, const std::string &id_key = "", const std::string &id_value = "",
				 std::chrono::milliseconds budget = std::chrono::seconds(20),
				 std::function<bool()> interrupted = nullptr) {
	return Ask({{"AZURE_POD_IDENTITY_AUTHORITY_HOST", service.Url()}}, id_key, id_value, budget, interrupted);
}

//===----------------------------------------------------------------------===//

static void TestRules() {
	using P = ManagedIdentityPlatform;
	struct Case {
		std::map<std::string, std::string> variables;
		P platform;
		const char *refusal;  // "": the endpoint is asked
	};
	const std::vector<Case> cases = {
		{{}, P::VirtualMachine, ""},
		{{{"IDENTITY_ENDPOINT", ""}, {"MSI_ENDPOINT", ""}, {"AZURE_FEDERATED_TOKEN_FILE", ""}}, P::VirtualMachine, ""},
		// rule 1 before rule 2: Service Fabric sets rule 2's pair as well
		{{{"IDENTITY_SERVER_THUMBPRINT", "ab"},
		  {"IDENTITY_ENDPOINT", "https://10.0.0.4:2377/x"},
		  {"IDENTITY_HEADER", "h"}},
		 P::ServiceFabric,
		 "Service Fabric is not supported yet"},
		{{{"IDENTITY_SERVER_THUMBPRINT", "ab"}, {"IDENTITY_HEADER", "h-value"}},
		 P::ServiceFabric,
		 "set: IDENTITY_HEADER, IDENTITY_SERVER_THUMBPRINT"},
		// rule 2 before rule 5a: App Service sets all four
		{{{"IDENTITY_ENDPOINT", "http://169.254.129.2:8081/msi/token"},
		  {"IDENTITY_HEADER", "h"},
		  {"MSI_ENDPOINT", "http://169.254.129.2:8081/msi/token"},
		  {"MSI_SECRET", "h"}},
		 P::AppService,
		 "App Service, Functions and Container Apps is not supported yet"},
		{{{"IDENTITY_ENDPOINT", "http://localhost:40342/x"}, {"IMDS_ENDPOINT", "http://localhost:40342"}},
		 P::Arc,
		 "Azure Arc-enabled server is not supported yet"},
		// rule 4 before rule 5b: a Linux function app with no identity (M5)
		{{{"IDENTITY_ENDPOINT", "http://169.254.255.2:8081/msi/token"},
		  {"MSI_ENDPOINT", "http://169.254.255.2:8081/msi/token"}},
		 P::Unknown,
		 "set: IDENTITY_ENDPOINT, MSI_ENDPOINT"},
		{{{"MSI_ENDPOINT", "http://127.0.0.1:46808/MSI/auth"}, {"MSI_SECRET", "s"}},
		 P::AzureML,
		 "Azure Machine Learning compute is not supported yet"},
		{{{"MSI_ENDPOINT", "http://localhost:50342/oauth2/token"}}, P::CloudShell, "Cloud Shell is not supported yet"},
		// a Service Fabric application with no identity (M10), and its exception
		{{{"Fabric_ApplicationName", "fabric:/a"}}, P::ServiceFabric, "has no identity of its own"},
		{{{"Fabric_ApplicationName", "fabric:/a"}, {"AZURE_POD_IDENTITY_AUTHORITY_HOST", "http://127.0.0.1:9"}},
		 P::VirtualMachine,
		 ""},
		// rule 6, and its exception
		{{{"AZURE_FEDERATED_TOKEN_FILE", "/f"}}, P::WorkloadIdentity, "the node's, not the pod's"},
		{{{"AZURE_FEDERATED_TOKEN_FILE", "/f"}, {"AZURE_POD_IDENTITY_AUTHORITY_HOST", "http://127.0.0.1:9"}},
		 P::VirtualMachine,
		 ""},
	};
	for (size_t i = 0; i < cases.size(); i++) {
		const auto endpoint = ChooseManagedIdentityEndpoint(MapEnvironment(cases[i].variables));
		const std::string what = "rules, case " + std::to_string(i) + ": " + endpoint.refusal;
		Check(endpoint.platform == cases[i].platform, what + " (platform)");
		const std::string refusal = cases[i].refusal;
		Check(refusal.empty() ? endpoint.refusal.empty() : Has(endpoint.refusal, refusal), what);
		Check(!Has(endpoint.refusal, "h-value"), what + " shows a header's value");
		if (!refusal.empty()) {
			const auto asked = Ask(cases[i].variables);
			Check(asked.outcome.kind == TokenOutcomeKind::Failed && asked.seconds < 5 && asked.log.empty() &&
					  Has(asked.outcome.reason, refusal),
				  what + " (the source: " + asked.outcome.reason + ")");
		}
	}
	const auto vm = ChooseManagedIdentityEndpoint(MapEnvironment({}));
	Check(vm.host == "169.254.169.254" && vm.port == 80 && vm.Origin() == "http://169.254.169.254", "the VM's address");
}

static void TestOverride() {
	struct Case {
		const char *url;
		const char *origin;	 // "": refused
	};
	for (const Case &c : std::vector<Case>{{"http://169.254.169.254", "http://169.254.169.254"},
										   {"http://169.254.169.254/", "http://169.254.169.254"},
										   {"http://127.0.0.1:2579", "http://127.0.0.1:2579"},
										   {"http://127.0.0.1:2579/", "http://127.0.0.1:2579"},
										   {"http://[::1]:2579", "http://[::1]:2579"},
										   {"http://[::1]", "http://[::1]"},
										   {"https://127.0.0.1", ""},
										   {"127.0.0.1", ""},
										   {"http://", ""},
										   {"http://10.0.0.4", ""},
										   {"http://169.254.129.2:8081", ""},
										   {"http://localhost:2579", ""},
										   {"http://127.0.0.1.example.com", ""},
										   {"http://user@127.0.0.1", ""},
										   {"http://127.0.0.1@example.com", ""},
										   {"http://127.0.0.1/path", ""},
										   {"http://127.0.0.1:", ""},
										   {"http://127.0.0.1:0", ""},
										   {"http://127.0.0.1:65536", ""},
										   {"http://127.0.0.1:80x", ""},
										   {"http://::1", ""},
										   {"http://[127.0.0.1]", ""},
										   {"http://[::1", ""},
										   {"http://[::1]x", ""}}) {
		const auto endpoint =
			ChooseManagedIdentityEndpoint(MapEnvironment({{"AZURE_POD_IDENTITY_AUTHORITY_HOST", c.url}}));
		const std::string origin = c.origin;
		if (origin.empty()) {
			Check(Has(endpoint.refusal, "AZURE_POD_IDENTITY_AUTHORITY_HOST is not usable"),
				  std::string("override refused: ") + c.url);
		} else {
			Check(endpoint.refusal.empty() && endpoint.Origin() == origin,
				  std::string("override ") + c.url + ": " + endpoint.Origin() + " " + endpoint.refusal);
		}
	}
}

static void TestPlainHttp() {
	for (const char *host : {"127.0.0.1", "127.255.0.9", "::1", "169.254.169.254"}) {
		Check(PlainHttpAllowed(host), std::string("plain HTTP allowed: ") + host);
	}
	for (const char *host :
		 {"", "localhost", "example.com", "10.0.0.1", "169.254.169.253", "127.1", "127.0.0.1.", "127.0.0.256",
		  "127.0.0.01", "127.0.0.1.1", "127.0.0.x", "0177.0.0.1", "0.0.0.0", "::", "::ffff:127.0.0.1"}) {
		Check(!PlainHttpAllowed(host), std::string("plain HTTP refused: ") + host);
	}
	MetadataService service({Token("x")});
	auto response = HttpGet("localhost", service.Port(), "/", {}, HttpFixedDeadline());
	Check(Has(response.error, "plain HTTP to 'localhost' is refused") && service.Requests().empty(),
		  "HttpGet refuses a name before a request: " + response.error);
	response = HttpGet("127.0.0.1", service.Port(), "/", {}, std::chrono::steady_clock::now());
	Check(Has(response.error, "the deadline passed") && service.Requests().empty(), "HttpGet: no time, no request");
}

static void TestIdentityId() {
	std::string key, value, error;
	Check(ChooseIdentityId({}, key, value, error) && key.empty(), "no id");
	Check(ChooseIdentityId({{"object_id", "o"}}, key, value, error) && key == "object_id" && value == "o", "one id");
	Check(!ChooseIdentityId({{"client_id", "c"}, {"resource_id", "r"}}, key, value, error) &&
			  Has(error, "both client_id and resource_id are set"),
		  "two ids: " + error);
	Check(!ChooseIdentityId({{"client_id", ""}}, key, value, error) && Has(error, "client_id is empty"),
		  "an empty id: " + error);
}

static void TestJson() {
	const std::string json =
		"{ \"a\" : \"x\\\"y\", \"n\":12, \"s\":\"34\", \"z\":null, \"list\":[\"n2\"], \"big\":99999999999999999999 }";
	Check(JsonStringField(json, "a") == "x\\\"y", "a string with an escaped quote");
	Check(JsonStringField(json, "n").empty() && JsonStringField(json, "z").empty(), "not a string");
	Check(JsonStringField(json, "none").empty() && JsonStringField("{\"a\":\"x", "a").empty(), "none, and cut short");
	Check(JsonIntField(json, "n") == 12 && JsonIntField(json, "s") == 34 && JsonIntField(json, "a") == 0, "numbers");
	Check(JsonIntField("{\"a\":\"12abc\"}", "a") == 0 && JsonIntField("{\"a\":12abc}", "a") == 0 &&
			  JsonIntField("{\"a\":12", "a") == 0 && JsonIntField("{\"a\":12}", "a") == 12,
		  "not a whole number, and cut short");
	Check(JsonIntField(json, "big") == INT64_C(999999999999999), "a number too long");
}

static void TestRequestAndToken() {
	const std::string jwt = Jwt(86700);
	MetadataService service({Token(jwt)});
	auto asked = Ask(service);
	Check(asked.outcome.kind == TokenOutcomeKind::Token && asked.outcome.access_token == jwt,
		  "a token: " + asked.outcome.reason);
	const auto left =
		std::chrono::duration_cast<std::chrono::seconds>(asked.outcome.expires_at - std::chrono::system_clock::now())
			.count();
	Check(left > 86600 && left <= 86700, "it expires at the JWT's exp, not the answer's expires_on");
	Check(service.Requests().size() == 1, "one request");
	const std::string request = service.Requests().at(0);
	Check(request.compare(0, 5, "GET /") == 0 && Has(request, "/metadata/identity/oauth2/token?") &&
			  Has(request, "api-version=2018-02-01") && Has(request, "\r\nMetadata: true\r\n") &&
			  (Has(request, "resource=https%3A%2F%2Fdatabase.windows.net%2F") ||
			   Has(request, "resource=https://database.windows.net/")),
		  "the request: " + request);
	Check(!Has(request, "client_id=") && !Has(request, "object_id=") && !Has(request, "msi_res_id="), "no id");
	Check(asked.log.size() == 1 && Has(asked.log[0], service.Url()) && !Has(asked.log[0], jwt), "one INFO line");

	// a token that is no JWT: the answer's expires_on
	MetadataService opaque({Token("opaque")});
	asked = Ask(opaque);
	const auto opaque_left =
		std::chrono::duration_cast<std::chrono::seconds>(asked.outcome.expires_at - std::chrono::system_clock::now())
			.count();
	Check(asked.outcome.kind == TokenOutcomeKind::Token && opaque_left > 85900 && opaque_left <= 86000,
		  "a token that is no JWT expires at expires_on");

	asked = Ask({{"AZURE_POD_IDENTITY_AUTHORITY_HOST", opaque.Url()}, {"AZURE_CLIENT_ID", "env-id"}});
	Check(asked.log.size() == 2 && Has(asked.log[1], "AZURE_CLIENT_ID is set and is not read"),
		  "the variable is named");
	Check(!Has(opaque.Requests().back(), "env-id"), "AZURE_CLIENT_ID is not sent");
}

static void TestIds() {
	const std::string resource = "/subscriptions/s/resourceGroups/g/x&y";
	for (const auto &id : std::vector<std::vector<std::string>>{{"client_id", "c-1", "client_id=c-1"},
																{"object_id", "o-1", "object_id=o-1"},
																{"resource_id", resource, "msi_res_id="}}) {
		MetadataService service({Token(Jwt(3600)), Refuse(400, "Identity not found")});
		auto asked = Ask(service, id[0], id[1]);
		Check(asked.outcome.kind == TokenOutcomeKind::Token, id[0] + ": " + asked.outcome.reason);
		const std::string request = service.Requests().at(0);
		Check(Has(request, "&" + id[2]), id[0] + " is sent under its name: " + request);
		Check(!Has(request, "x&y"), "the id is encoded: " + request);

		asked = Ask(service, id[0], id[1]);
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && Has(asked.outcome.reason, id[0] + " '" + id[1] + "'") &&
				  Has(asked.outcome.reason, "HTTP 400: Identity not found") &&
				  Has(asked.outcome.reason, "probably not assigned to this machine"),
			  "a named identity not found: " + asked.outcome.reason);
	}
}

static void TestRefusals() {
	{
		MetadataService service({Refuse(400, "Identity not found")});
		auto asked = Ask(service);
		Check(asked.outcome.kind == TokenOutcomeKind::Unavailable &&
				  Has(asked.outcome.reason, "this machine has no managed identity"),
			  "no identity, none named: " + asked.outcome.reason);
		Check(service.Requests().size() == 1, "a refusal is not asked again");
	}
	{
		MetadataService service({Refuse(400, "Multiple user assigned identities exist, please specify the clientId")});
		auto asked = Ask(service);
		Check(
			asked.outcome.kind == TokenOutcomeKind::Failed && Has(asked.outcome.reason, "please specify the clientId"),
			"several identities: " + asked.outcome.reason);
	}
	{
		MetadataService elsewhere({Token(Jwt(3600))});
		MetadataService service({Refuse(302, "", "Location: " + elsewhere.Url() + "/\r\n")});
		auto asked = Ask(service);
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && Has(asked.outcome.reason, "HTTP 302, a redirect") &&
				  elsewhere.Requests().empty(),
			  "a redirect is not followed: " + asked.outcome.reason);
	}
	{
		// what the endpoint says goes into a message as printable ASCII, and not all of a long text
		MetadataService service({Refuse(403, "a\x1b[31m\nb\xd0\xb6" + std::string(10000, 'z'))});
		auto asked = Ask(service);
		bool printable = true;
		for (char c : asked.outcome.reason) {
			printable = printable && c >= 0x20 && c <= 0x7e;
		}
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && printable && asked.outcome.reason.size() < 700 &&
				  Has(asked.outcome.reason, "HTTP 403: a?[31m?b??z"),
			  "a hostile description: " + asked.outcome.reason.substr(0, 200));
	}
	{
		MetadataService service({Token("abc\xd0\xb6"), Token("two words")});
		for (int i = 0; i < 2; i++) {
			auto asked = Ask(service);
			Check(asked.outcome.kind == TokenOutcomeKind::Failed && Has(asked.outcome.reason, "holds no access token"),
				  "a token of other characters is refused: " + asked.outcome.reason);
		}
	}
	{
		// an answer with no end is cut at 1 MiB, not read into memory
		Answer large;
		large.body = std::string(3 * 1024 * 1024, 'x');
		MetadataService service({large});
		auto asked = Ask(service);
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && service.Requests().size() == 1 &&
				  Has(asked.outcome.reason, "the answer is larger than 1 MiB"),
			  "an answer past the cap: " + asked.outcome.reason.substr(0, 200));
	}
	{
		Answer secret_body;
		secret_body.body = "{\"token\":\"eyJsecret\"}";
		MetadataService service({secret_body});
		auto asked = Ask(service);
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && Has(asked.outcome.reason, "holds no access token") &&
				  !Has(asked.outcome.reason, "eyJ"),
			  "an answer with no token: " + asked.outcome.reason);
	}
}

static void TestRetries() {
	{
		MetadataService service({Refuse(404), Refuse(410), Refuse(429), Token(Jwt(3600))});
		auto asked = Ask(service);
		Check(asked.outcome.kind == TokenOutcomeKind::Token && service.Requests().size() == 4,
			  "404, 410, 429, then a token: " + asked.outcome.reason);
		Check(asked.seconds > 3.4 && asked.seconds < 15, "waits 0.5, 1 and 2 s: " + std::to_string(asked.seconds));
	}
	{
		MetadataService service({Refuse(503, "", "Retry-After: 1\r\n"), Token(Jwt(3600))});
		auto asked = Ask(service);
		Check(asked.outcome.kind == TokenOutcomeKind::Token && asked.seconds > 0.95 && asked.seconds < 10,
			  "Retry-After is waited for: " + std::to_string(asked.seconds));
	}
	{
		// longer than what is left, or than what leaves the last attempt its second: the backoff's own wait
		for (const char *header : {"Retry-After: 60\r\n", "Retry-After: 4\r\n"}) {
			MetadataService service({Refuse(500, "", header), Token(Jwt(3600))});
			auto asked = Ask(service, "", "", std::chrono::seconds(5));
			Check(asked.outcome.kind == TokenOutcomeKind::Token && asked.seconds < 3.5,
				  std::string("too long, not waited for: ") + header);
		}
	}
	{
		MetadataService service({Refuse(500, "busy")});
		auto asked = Ask(service, "", "", std::chrono::milliseconds(1200));
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && asked.seconds < 5 &&
				  Has(asked.outcome.reason, "HTTP 500: busy (asked 2 times"),
			  "the deadline ends it: " + asked.outcome.reason);
	}
	{
		// asked at 0, 0.5 and 1.5 s; the next wait, 2 s, is cut to 0.5 s, a second before the deadline
		MetadataService service({Refuse(500), Refuse(500), Refuse(500), Token(Jwt(3600))});
		auto asked = Ask(service, "", "", std::chrono::seconds(3));
		Check(asked.outcome.kind == TokenOutcomeKind::Token && service.Requests().size() == 4,
			  "a last attempt before the deadline: " + asked.outcome.reason);
	}
	{
		// nobody listens
		int port;
		{
			MetadataService gone({Token("x")});
			port = gone.Port();
		}
		auto asked = Ask({{"AZURE_POD_IDENTITY_AUTHORITY_HOST", "http://127.0.0.1:" + std::to_string(port)}}, "", "",
						 std::chrono::seconds(2));
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && Has(asked.outcome.reason, "no answer: ") &&
				  Has(asked.outcome.reason, "(asked 3 times") &&
				  !Has(asked.outcome.reason, "only a virtual machine in Azure"),
			  "a refused connect: " + asked.outcome.reason);
	}
	{
		MetadataService service({Token("x")});
		auto asked = Ask(service, "", "", std::chrono::milliseconds(0));
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && service.Requests().empty() &&
				  Has(asked.outcome.reason, "no time was left to ask (asked 0 times"),
			  "no time, no request: " + asked.outcome.reason);
	}
	{
		int asks = 0;
		MetadataService service({Refuse(500)});
		auto asked = Ask(service, "", "", std::chrono::seconds(20), [&asks]() { return ++asks > 3; });
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && Has(asked.outcome.reason, "interrupted") &&
				  asked.seconds < 10,
			  "an interrupt ends the wait: " + asked.outcome.reason);
	}
}

static void TestNeverAnswers() {
	Answer never;
	never.never = true;
	MetadataService service({never, Token(Jwt(3600))});
	auto asked = Ask(service);
	Check(asked.outcome.kind == TokenOutcomeKind::Token && service.Requests().size() == 2,
		  "an attempt nobody answers costs its own 5 s, not the budget: " + asked.outcome.reason);
	Check(asked.seconds > 4.9 && asked.seconds < 15, "it took " + std::to_string(asked.seconds) + " s");
}

static void TestLastMinute() {
	{
		const std::string fresh = Jwt(86700, "fresh");
		MetadataService service({Token(Jwt(30)), Token(fresh)});
		auto asked = Ask(service);
		Check(asked.outcome.kind == TokenOutcomeKind::Token && asked.outcome.access_token == fresh,
			  "a token in its last minute, then a new one: " + asked.outcome.reason);
	}
	{
		const std::string old = Jwt(30);
		MetadataService service({Token(old)});
		auto asked = Ask(service, "", "", std::chrono::seconds(2));
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && Has(asked.outcome.reason, "s left") &&
				  !Has(asked.outcome.reason, old),
			  "the same token until the deadline: " + asked.outcome.reason);
	}
	{
		// inside the margin, outside the last minute: a token like any other
		MetadataService service({Token(Jwt(120))});
		auto asked = Ask(service);
		Check(asked.outcome.kind == TokenOutcomeKind::Token && service.Requests().size() == 1, "two minutes left");
	}
}

int main() {
	std::signal(SIGPIPE, SIG_IGN);
	TestRules();
	TestOverride();
	TestPlainHttp();
	TestIdentityId();
	TestJson();
	TestRequestAndToken();
	TestIds();
	TestRefusals();
	TestRetries();
	TestNeverAnswers();
	TestLastMinute();
	if (g_failures) {
		std::cerr << g_failures << " check(s) failed" << std::endl;
		return 1;
	}
	std::cout << "ALL MANAGED IDENTITY TESTS PASSED" << std::endl;
	return 0;
}
#endif
