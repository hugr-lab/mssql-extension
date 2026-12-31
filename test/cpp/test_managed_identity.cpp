// test/cpp/test_managed_identity.cpp
//
// Spec 096 PR 2, 3 and 6 to 8: PROVIDER managed_identity. § D2's choice of the endpoint,
// the plain-HTTP rule, and the source against servers on loopback that answer as
// the VM's metadata service, App Service's endpoint, Azure Arc's agent and an
// Azure ML compute were measured to (measured/M2.md, M4.md, M5.md, M8.md, M12.md),
// and as Cloud Shell does by its libraries' source (M11.md). Service Fabric's endpoint is HTTPS: test_azure_http.cpp.
// The source reaches them through AZURE_POD_IDENTITY_AUTHORITY_HOST and IDENTITY_ENDPOINT in the Environment it is
// given; the process's own environment is not touched. What this does not cover:
// the dial to 169.254.169.254 itself, and Arc's key file on Windows (test_azure_arc.cpp).

#ifdef _WIN32
#include <cstdio>
int main() {
	std::printf("test_managed_identity: not built on Windows (CI runs the standalone list on POSIX)\n");
	return 0;
}
#else

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <csignal>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "azure/azure_arc.hpp"
#include "azure/azure_http.hpp"
#include "azure/azure_json.hpp"
#include "azure/azure_managed_identity.hpp"
#include "azure/jwt_parser.hpp"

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

//! What every Environment of these tests says of Arc.
static std::string g_arc_keys;
static std::string g_arc_agent;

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
	environment.arc_key_directory = g_arc_keys;
	environment.arc_agent_program = g_arc_agent;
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

//! Answers each request with the next of `answers`, the last one from then on; or by what the request says.
class MetadataService {
public:
	using Rule = std::function<Answer(const std::string &request)>;
	explicit MetadataService(Rule rule) : MetadataService(std::vector<Answer>{Answer()}, std::move(rule)) {}
	explicit MetadataService(std::vector<Answer> answers, Rule rule = nullptr)
		: MetadataService(std::move(answers), std::move(rule), AF_INET) {}
	//! On ::1 for AF_INET6; Port() is 0 on a machine that has none, and where a `port` of its own is taken.
	MetadataService(std::vector<Answer> answers, Rule rule, int family, int port = 0)
		: answers_(std::move(answers)), rule_(std::move(rule)), family_(family) {
		listen_fd_ = socket(family_, SOCK_STREAM, 0);
		socklen_t length;
		sockaddr_storage addr = Address(port, length);
		const int reuse = 1;
		setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
		if (bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr), length) != 0 || listen(listen_fd_, 8) != 0 ||
			getsockname(listen_fd_, reinterpret_cast<sockaddr *>(&addr), &length) != 0) {
			Check(family_ == AF_INET6 || port != 0, "the test server starts");
			return;
		}
		port_ = ntohs(family_ == AF_INET6 ? reinterpret_cast<sockaddr_in6 *>(&addr)->sin6_port
										  : reinterpret_cast<sockaddr_in *>(&addr)->sin_port);
		thread_ = std::thread([this]() { Serve(); });
	}
	~MetadataService() {
		stop_ = true;
		int wake = socket(family_, SOCK_STREAM, 0);
		socklen_t length;
		sockaddr_storage addr = Address(port_, length);
		(void)connect(wake, reinterpret_cast<sockaddr *>(&addr), length);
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
	sockaddr_storage Address(int port, socklen_t &length) const {
		sockaddr_storage storage;
		std::memset(&storage, 0, sizeof(storage));
		if (family_ == AF_INET6) {
			auto *addr = reinterpret_cast<sockaddr_in6 *>(&storage);
			addr->sin6_family = AF_INET6;
			addr->sin6_addr = in6addr_loopback;
			addr->sin6_port = htons(static_cast<uint16_t>(port));
			length = sizeof(sockaddr_in6);
		} else {
			auto *addr = reinterpret_cast<sockaddr_in *>(&storage);
			addr->sin_family = AF_INET;
			addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			addr->sin_port = htons(static_cast<uint16_t>(port));
			length = sizeof(sockaddr_in);
		}
		return storage;
	}
	//! The head, and the body its Content-Length announces.
	static bool IsWhole(const std::string &request) {
		const size_t end = request.find("\r\n\r\n");
		if (end == std::string::npos) {
			return false;
		}
		const size_t length = request.find("Content-Length: ");
		return length == std::string::npos || length > end ||
			   request.size() >= end + 4 + static_cast<size_t>(std::atoi(request.c_str() + length + 16));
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
			while (!IsWhole(request)) {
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
			const Answer answer = rule_ ? rule_(request) : answers_[std::min(next++, answers_.size() - 1)];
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
	Rule rule_;
	int family_;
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
				 std::function<bool()> interrupted = nullptr, const std::string &hosts = DEFAULT_IDENTITY_HOSTS) {
	Asked asked;
	AzureSecretInfo secret;
	secret.secret_name = "mi";
	secret.provider = "managed_identity";
	secret.identity_key = id_key;
	secret.identity_value = id_value;
	secret.identity_hosts = hosts;
	auto log = std::make_shared<std::vector<std::string>>();
	auto sources = MakeTokenSources(secret, SourceMode::Choosing, MapEnvironment(variables), nullptr,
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

//! The `managed_identity` step of CHAIN 'managed_identity;cli', built for `mode`.
static Asked AskInChain(const std::map<std::string, std::string> &variables, SourceMode mode = SourceMode::Choosing,
						const std::string &chain = "managed_identity;cli",
						const std::string &hosts = DEFAULT_IDENTITY_HOSTS) {
	Asked asked;
	AzureSecretInfo secret;
	secret.secret_name = "chain";
	secret.provider = "credential_chain";
	secret.chain = chain;
	secret.identity_hosts = hosts;
	auto sources = MakeTokenSources(secret, mode, MapEnvironment(variables), nullptr);
	size_t step = 0;
	while (step < sources.size() && sources[step]->Name() != std::string("managed_identity")) {
		step++;
	}
	Check(step < sources.size(), "the step is in the chain");
	SourceCall call;
	const auto start = std::chrono::steady_clock::now();
	call.deadline = start + std::chrono::seconds(20);
	call.allow_interactive = false;
	asked.outcome = sources[step]->Acquire(call);
	asked.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	return asked;
}

static std::map<std::string, std::string> At(const MetadataService &service) {
	return {{"AZURE_POD_IDENTITY_AUTHORITY_HOST", service.Url()}};
}

static IdentityHosts Hosts(const std::string &text = DEFAULT_IDENTITY_HOSTS) {
	IdentityHosts hosts;
	std::string error;
	Check(IdentityHosts::Parse(text, hosts, error), "hosts '" + text + "': " + error);
	return hosts;
}

static ManagedIdentityEndpoint Choose(const std::map<std::string, std::string> &variables,
									  const std::string &hosts = DEFAULT_IDENTITY_HOSTS) {
	return ChooseManagedIdentityEndpoint(MapEnvironment(variables), Hosts(hosts));
}

//===----------------------------------------------------------------------===//

static std::map<std::string, std::string> Fabric(
	const std::string &url, const std::string &thumbprint = "ab12ab12ab12ab12ab12ab12ab12ab12ab12ab12",
	const std::string &header = "h") {
	return {{"IDENTITY_SERVER_THUMBPRINT", thumbprint}, {"IDENTITY_ENDPOINT", url}, {"IDENTITY_HEADER", header}};
}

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
		{Fabric("https://10.0.0.4:2377/x"), P::ServiceFabric, ""},
		{Fabric("https://10.0.0.4:2377/x", "AB12AB12AB12AB12AB12AB12AB12AB12AB12AB12"), P::ServiceFabric, ""},
		{Fabric("http://10.0.0.4:2377/x"), P::ServiceFabric, "on Service Fabric it must be https://"},
		{Fabric("https://10.0.0.4:2377/x", "ab"), P::ServiceFabric, "IDENTITY_SERVER_THUMBPRINT is not usable"},
		{Fabric("https://10.0.0.4:2377/x", "zb12ab12ab12ab12ab12ab12ab12ab12ab12ab12"), P::ServiceFabric,
		 "IDENTITY_SERVER_THUMBPRINT is not usable"},
		{Fabric("https://10.0.0.4:2377/x", "ab12ab12ab12ab12ab12ab12ab12ab12ab12ab12", "h\r\nX: y"), P::ServiceFabric,
		 "IDENTITY_HEADER is not usable"},
		{{{"IDENTITY_SERVER_THUMBPRINT", "ab"}, {"IDENTITY_HEADER", "h-value"}},
		 P::ServiceFabric,
		 "set: IDENTITY_HEADER, IDENTITY_SERVER_THUMBPRINT"},
		// rule 2 before rule 5a: App Service sets all four
		{{{"IDENTITY_ENDPOINT", "http://169.254.129.2:8081/msi/token"},
		  {"IDENTITY_HEADER", "h"},
		  {"MSI_ENDPOINT", "http://169.254.129.2:8081/msi/token"},
		  {"MSI_SECRET", "h"}},
		 P::AppService,
		 ""},
		{{{"IDENTITY_ENDPOINT", "http://localhost:40342/x"}, {"IMDS_ENDPOINT", "http://localhost:40342"}}, P::Arc, ""},
		{{{"IDENTITY_ENDPOINT", "http://10.0.0.4:40342/x"}, {"IMDS_ENDPOINT", "http://10.0.0.4:40342"}},
		 P::Arc,
		 "is on '10.0.0.4', which the setting mssql_azure_identity_hosts"},
		// rule 4 before rule 5b: a Linux function app with no identity (M5)
		{{{"IDENTITY_ENDPOINT", "http://169.254.255.2:8081/msi/token"},
		  {"MSI_ENDPOINT", "http://169.254.255.2:8081/msi/token"}},
		 P::Unknown,
		 "set: IDENTITY_ENDPOINT, MSI_ENDPOINT"},
		{{{"MSI_ENDPOINT", "http://127.0.0.1:46808/MSI/auth"}, {"MSI_SECRET", "s"}}, P::AzureML, ""},
		{{{"MSI_ENDPOINT", "http://10.0.0.4/x"}, {"MSI_SECRET", "h-value"}},
		 P::AzureML,
		 "MSI_ENDPOINT is on '10.0.0.4', which the setting mssql_azure_identity_hosts"},
		{{{"MSI_ENDPOINT", "http://127.0.0.1/x"}, {"MSI_SECRET", "h-value\r\nX: y"}},
		 P::AzureML,
		 "MSI_SECRET is not usable"},
		{{{"MSI_ENDPOINT", "http://127.0.0.1/x"}, {"MSI_SECRET", ""}}, P::AzureML, "MSI_SECRET is set beside"},
		{{{"MSI_ENDPOINT", "http://localhost:50342/oauth2/token"}}, P::CloudShell, ""},
		{{{"MSI_ENDPOINT", "https://localhost/x"}}, P::CloudShell, "MSI_ENDPOINT is not usable"},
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
		const auto endpoint = Choose(cases[i].variables);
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
	const auto vm = Choose({});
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
		const auto endpoint = Choose({{"AZURE_POD_IDENTITY_AUTHORITY_HOST", c.url}});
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
		Check(IdentityHosts::VirtualMachine().AllowsAddress(host), std::string("plain HTTP allowed: ") + host);
	}
	for (const char *host :
		 {"", "localhost", "example.com", "10.0.0.1", "169.254.169.253", "127.1", "127.0.0.1.", "127.0.0.256",
		  "127.0.0.01", "127.0.0.1.1", "127.0.0.x", "0177.0.0.1", "0.0.0.0", "::", "::ffff:127.0.0.1"}) {
		Check(!IdentityHosts::VirtualMachine().AllowsAddress(host), std::string("plain HTTP refused: ") + host);
	}
	MetadataService service({Token("x")});
	auto response = HttpGet("localhost", service.Port(), "/", {}, Hosts(), HttpFixedDeadline());
	Check(Has(response.error, "plain HTTP to 'localhost' is refused") && service.Requests().empty(),
		  "HttpGet refuses a name before a request: " + response.error);
	response = HttpGet("127.0.0.1", service.Port(), "/", {}, Hosts(), std::chrono::steady_clock::now());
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

//! § D6: inside a chain still choosing, the VM's address is asked once, until it has shown itself to be Azure's.
static void TestProbe() {
	auto passes = [](const Answer &answer, const std::string &what, const std::string &says) {
		MetadataService service({answer, Token(Jwt(3600))});
		auto asked = AskInChain(At(service));
		Check(asked.outcome.kind == TokenOutcomeKind::Unavailable && service.Requests().size() == 1 &&
				  Has(asked.outcome.reason, says),
			  what + " passes to the next step after one request: " + asked.outcome.reason);
		// the step a catalog is bound to is asked outright: the answer is refused or waited out, never passed over
		MetadataService again({answer, Token(Jwt(3600))});
		asked = AskInChain(At(again), SourceMode::Outright);
		Check(asked.outcome.kind != TokenOutcomeKind::Unavailable, what + ", bound: " + asked.outcome.reason);
	};
	Answer html;
	html.status = 401;
	html.body = "<html>Unauthorized</html>";
	passes(html, "another cloud's 401", "not an answer of Azure's metadata service (HTTP 401)");
	html.status = 200;
	passes(html, "a page", "not an answer of Azure's metadata service");
	passes(Refuse(404), "another cloud's 404", "HTTP 404");
	passes(Refuse(302, "", "Location: http://127.0.0.1:1/\r\n"), "a redirect", "not followed");
	passes(Refuse(503, "busy"), "a status that is retried", "HTTP 503: busy");
	{
		MetadataService service({Token(Jwt(3600))});
		auto asked = AskInChain(At(service));
		Check(asked.outcome.kind == TokenOutcomeKind::Token, "a token: " + asked.outcome.reason);
	}
	for (const std::string chain : {"cli;managed_identity", "managed_identity"}) {
		// the last step is no choice: a service that is busy is waited for
		MetadataService service({Refuse(503), Token(Jwt(3600))});
		auto asked = AskInChain(At(service), SourceMode::Choosing, chain);
		Check(asked.outcome.kind == TokenOutcomeKind::Token && service.Requests().size() == 2,
			  "last in '" + chain + "': " + asked.outcome.reason);
	}
	{
		// Azure's own answers: no identity passes, several are a refusal
		MetadataService none({Refuse(400, "Identity not found")});
		Check(AskInChain(At(none)).outcome.kind == TokenOutcomeKind::Unavailable, "no identity here");
		MetadataService several({Refuse(400, "Multiple user assigned identities exist, please specify the clientId")});
		auto asked = AskInChain(At(several));
		Check(asked.outcome.kind == TokenOutcomeKind::Failed,
			  "several identities end the chain: " + asked.outcome.reason);
	}
	{
		// a token in its last minute is Azure's answer: from there on asked again, as outright
		MetadataService service({Token(Jwt(30)), Refuse(503), Token(Jwt(3600))});
		auto asked = AskInChain(At(service));
		Check(asked.outcome.kind == TokenOutcomeKind::Token && service.Requests().size() == 3,
			  "retried once Azure has answered: " + asked.outcome.reason);
	}
	{
		int port;
		{
			MetadataService gone({Token("x")});
			port = gone.Port();
		}
		auto asked = AskInChain({{"AZURE_POD_IDENTITY_AUTHORITY_HOST", "http://127.0.0.1:" + std::to_string(port)}});
		Check(asked.outcome.kind == TokenOutcomeKind::Unavailable && asked.seconds < 1 &&
				  Has(asked.outcome.reason, "no answer: "),
			  "nobody there: " + asked.outcome.reason);
	}
}

//! A listener whose queue is full takes no connection: the probe's connect is cut at 1 s, not at the attempt's 5.
static void TestProbeConnect() {
	const int full = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in addr;
	std::memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(addr);
	Check(bind(full, reinterpret_cast<sockaddr *>(&addr), length) == 0 && listen(full, 1) == 0 &&
			  getsockname(full, reinterpret_cast<sockaddr *>(&addr), &length) == 0,
		  "a listener");
	std::vector<int> waiting;
	for (int i = 0; i < 16; i++) {
		const int fd = socket(AF_INET, SOCK_STREAM, 0);
		fcntl(fd, F_SETFL, O_NONBLOCK);
		(void)connect(fd, reinterpret_cast<sockaddr *>(&addr), length);
		waiting.push_back(fd);
	}
	auto asked =
		AskInChain({{"AZURE_POD_IDENTITY_AUTHORITY_HOST", "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port))}});
	Check(asked.outcome.kind == TokenOutcomeKind::Unavailable && asked.seconds > 0.9 && asked.seconds < 3,
		  "a connect nobody takes: " + std::to_string(asked.seconds) + " s, " + asked.outcome.reason);
	for (int fd : waiting) {
		close(fd);
	}
	close(full);
}

//! § D2 inside a chain: an app with no identity has nothing to ask; a pod's identity and a refused host end it.
static void TestRulesInChain() {
	const std::string url = "http://localhost:1/x";
	const std::vector<std::map<std::string, std::string>> nothing = {{{"IDENTITY_ENDPOINT", url}}};
	const std::vector<std::map<std::string, std::string>> refused = {
		{{"AZURE_FEDERATED_TOKEN_FILE", "/f"}},
		{{"Fabric_ApplicationName", "a"}},
		{{"IDENTITY_SERVER_THUMBPRINT", "t"}},
		Fabric(url),
		{{"IDENTITY_ENDPOINT", "http://10.0.0.1/x"}, {"IDENTITY_HEADER", "h"}},
		{{"MSI_ENDPOINT", "http://10.0.0.1/x"}, {"MSI_SECRET", "s"}},
		{{"MSI_ENDPOINT", "http://10.0.0.1/x"}},
		{{"MSI_ENDPOINT", url}, {"MSI_SECRET", ""}},
		{{"AZURE_POD_IDENTITY_AUTHORITY_HOST", "http://10.0.0.1"}}};
	for (const auto &variables : nothing) {
		auto asked = AskInChain(variables);
		Check(asked.outcome.kind == TokenOutcomeKind::Unavailable, "passed over: " + asked.outcome.reason);
		Check(AskInChain(variables, SourceMode::Outright).outcome.kind == TokenOutcomeKind::Failed,
			  "outright: an error");
	}
	for (const auto &variables : refused) {
		auto asked = AskInChain(variables);
		Check(asked.outcome.kind == TokenOutcomeKind::Failed, "ends the chain: " + asked.outcome.reason);
	}
	// the app's endpoint is served inside a chain, under the setting's hosts
	MetadataService service({Refuse(500), Token(Jwt(3600))});
	auto asked = AskInChain({{"IDENTITY_ENDPOINT", service.Url() + "/msi/token"}, {"IDENTITY_HEADER", "h"}});
	Check(asked.outcome.kind == TokenOutcomeKind::Token && service.Requests().size() == 2,
		  "an app's endpoint, named by the platform, is not probed: " + asked.outcome.reason);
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

//===----------------------------------------------------------------------===//
// PR 3: App Service, Functions, Container Apps

static void TestHosts() {
	struct Case {
		const char *hosts;
		std::vector<std::string> allowed;
		std::vector<std::string> refused;
	};
	for (const Case &c : std::vector<Case>{
			 {DEFAULT_IDENTITY_HOSTS,
			  {"localhost", "127.0.0.1", "127.9.9.9", "::1", "169.254.0.0", "169.254.129.2", "169.254.255.255"},
			  {"", "169.253.255.255", "169.255.0.0", "10.0.0.1", "example.com", "Localhost", "localhost.", "169.254.1",
			   "169.254.129.02", "::ffff:127.0.0.1", "127.0.0.1.example.com"}},
			 {" 10.1.2.3 ,\t10.8.0.0/13",
			  {"10.1.2.3", "10.8.0.0", "10.15.255.255"},
			  {"10.1.2.4", "10.16.0.0", "localhost"}},
			 {"0.0.0.0/0", {"8.8.8.8", "127.0.0.1"}, {"localhost", "::1"}},
			 {"", {}, {"localhost", "127.0.0.1", "169.254.129.2"}}}) {
		const auto hosts = Hosts(c.hosts);
		for (const auto &host : c.allowed) {
			Check(hosts.AllowsHost(host), std::string("'") + c.hosts + "' allows " + host);
		}
		for (const auto &host : c.refused) {
			Check(!hosts.AllowsHost(host), std::string("'") + c.hosts + "' refuses '" + host + "'");
		}
	}
	Check(!Hosts().AllowsAddress("localhost"), "localhost is a host, not an address");
	for (const char *text :
		 {"example.com", "localhost,", ",", "localhost,,127.0.0.1", "169.254.0.0/33", "169.254.0.0/", "169.254.0.0/016",
		  "169.254.1.0/16", "169.254/16", "::1", "10.0.0.256", "http://10.0.0.1", "10.0.0.1:80", "10.0.0.1 10.0.0.2"}) {
		IdentityHosts hosts;
		std::string error;
		Check(!IdentityHosts::Parse(text, hosts, error) && !error.empty(), std::string("not a list of hosts: ") + text);
	}
}

static std::map<std::string, std::string> AppVariables(const std::string &endpoint,
													   const std::string &header = "h-secret") {
	// all four, as App Service sets them
	return {{"IDENTITY_ENDPOINT", endpoint},
			{"IDENTITY_HEADER", header},
			{"MSI_ENDPOINT", endpoint},
			{"MSI_SECRET", header}};
}

static void TestAppEndpoint() {
	struct Case {
		const char *url;
		const char *origin;	 // or the refusal's text
		const char *path;	 // nullptr: refused
	};
	for (const Case &c : std::vector<Case>{
			 // the four measured (M5)
			 {"http://169.254.129.3:8081/msi/token", "http://169.254.129.3:8081", "/msi/token"},
			 {"http://169.254.255.2:8081/msi/token", "http://169.254.255.2:8081", "/msi/token"},
			 {"http://127.0.0.1:41234/msi/token/", "http://127.0.0.1:41234", "/msi/token/"},
			 {"http://localhost:12356/msi/token", "http://localhost:12356", "/msi/token"},
			 {"http://[::1]:80", "http://[::1]", ""},
			 {"http://10.0.0.4/msi/token", "is on '10.0.0.4', which the setting mssql_azure_identity_hosts", nullptr},
			 {"http://example.com/msi/token", "is on 'example.com', which the setting", nullptr},
			 {"http://127.0.0.1@example.com/", "is on '127.0.0.1@example.com', which", nullptr},
			 {"https://127.0.0.1/msi/token", "IDENTITY_ENDPOINT is not usable", nullptr},
			 {"http:///msi/token", "IDENTITY_ENDPOINT is not usable", nullptr},
			 {"http://127.0.0.1/a?b=c", "IDENTITY_ENDPOINT is not usable", nullptr},
			 {"http://127.0.0.1/a#b", "IDENTITY_ENDPOINT is not usable", nullptr},
			 {"http://127.0.0.1/a b", "IDENTITY_ENDPOINT is not usable", nullptr},
			 {"http://127.0.0.1/a\r\nX: y", "IDENTITY_ENDPOINT is not usable", nullptr},
			 {"http://127.0.0.1:99999/", "IDENTITY_ENDPOINT is not usable", nullptr}}) {
		const auto endpoint = Choose(AppVariables(c.url));
		const std::string what = std::string("IDENTITY_ENDPOINT ") + c.url + ": " + endpoint.refusal;
		Check(endpoint.platform == ManagedIdentityPlatform::AppService, what);
		if (c.path) {
			Check(endpoint.refusal.empty() && endpoint.Origin() == c.origin && endpoint.path == c.path, what);
		} else {
			Check(Has(endpoint.refusal, c.origin) && !Has(endpoint.refusal, "h-secret"), what);
		}
	}
	const auto header = Choose(AppVariables("http://127.0.0.1/", "h-secret\r\nX: y"));
	Check(Has(header.refusal, "IDENTITY_HEADER is not usable") && !Has(header.refusal, "h-secret"),
		  "a header with a line end: " + header.refusal);
}

static std::string QueryValue(const std::string &request, const std::string &name) {
	const std::string line = request.substr(0, request.find(" HTTP/"));
	for (const char *before : {"?", "&"}) {
		const size_t at = line.find(before + name + "=");
		if (at != std::string::npos) {
			const size_t start = at + name.size() + 2;
			return line.substr(start, line.find('&', start) - start);
		}
	}
	return "";
}

static Answer AppRefusal(const std::string &message) {
	Answer answer;
	answer.status = 400;
	answer.body = "{\"statusCode\":400,\"message\":\"" + message + "\",\"correlationId\":\"c\"}";
	return answer;
}

//! The endpoint as measured: the header checked, the identity by any parameter it knows, and one it does not know
//! ignored, so that a wrong name gets the system-assigned identity's token and not an error.
static MetadataService::Rule AppService(bool system_assigned, const std::string &header = "h-secret") {
	return [system_assigned, header](const std::string &request) {
		if (!Has(request, "\r\nX-IDENTITY-HEADER: " + header + "\r\n")) {
			Answer refused;
			refused.status = 403;
			return refused;
		}
		for (const char *name : {"client_id", "principal_id", "object_id", "mi_res_id"}) {
			const std::string id = QueryValue(request, name);
			if (!id.empty()) {
				return Has(id, "u1") ? Token(Jwt(86400, "u1"))
									 : AppRefusal(
										   "No User Assigned or Delegated Managed Identity found for specified "
										   "ClientId/ResourceId/PrincipalId.");
			}
		}
		return system_assigned ? Token(Jwt(86400, "system"))
							   : AppRefusal("Unable to load the proper Managed Identity.");
	};
}

static bool IsTokenOf(const Asked &asked, const std::string &mark) {
	return asked.outcome.kind == TokenOutcomeKind::Token && ParseJwtClaims(asked.outcome.access_token).oid == mark;
}

static void TestAppService() {
	{
		MetadataService service(AppService(true));
		auto asked = Ask(AppVariables(service.Url() + "/msi/token/"));
		Check(IsTokenOf(asked, "system"), "the system-assigned identity: " + asked.outcome.reason);
		const std::string request = service.Requests().at(0);
		Check(request.compare(0, 16, "GET /msi/token/?") == 0 && QueryValue(request, "api-version") == "2019-08-01" &&
				  Has(QueryValue(request, "resource"), "database.windows.net") && !Has(request, "Metadata:"),
			  "the request: " + request);
		Check(asked.log.size() == 1 && Has(asked.log[0], "the app's identity endpoint at " + service.Url()) &&
				  !Has(asked.log[0], "h-secret"),
			  "one INFO line, without the header");

		// § D3's names; a wrong one would get the system-assigned identity's token from this server, as from Azure
		for (const auto &id : std::vector<std::vector<std::string>>{{"client_id", "u1-c", "client_id"},
																	{"object_id", "u1-o", "principal_id"},
																	{"resource_id", "/r/u1&x", "mi_res_id"}}) {
			asked = Ask(AppVariables(service.Url() + "/msi/token"), id[0], id[1]);
			Check(IsTokenOf(asked, "u1"), id[0] + ": " + asked.outcome.reason);
			Check(!QueryValue(service.Requests().back(), id[2]).empty() && !Has(service.Requests().back(), "u1&x"),
				  id[0] + " is sent as " + id[2] + ", encoded: " + service.Requests().back());
		}
		const size_t before = service.Requests().size();
		asked = Ask(AppVariables(service.Url() + "/msi/token"), "client_id", "other");
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && service.Requests().size() == before + 1 &&
				  Has(asked.outcome.reason, "client_id 'other'") &&
				  Has(asked.outcome.reason, "HTTP 400: No User Assigned or Delegated") &&
				  Has(asked.outcome.reason, "probably not assigned to this app"),
			  "an identity not assigned: " + asked.outcome.reason);

		asked = Ask(AppVariables(service.Url() + "/msi/token", "wrong-header"));
		Check(asked.outcome.kind == TokenOutcomeKind::Failed &&
				  Has(asked.outcome.reason, "HTTP 403; the endpoint did not take IDENTITY_HEADER") &&
				  !Has(asked.outcome.reason, "wrong-header"),
			  "a wrong header: " + asked.outcome.reason);
	}
	{
		MetadataService service(AppService(false));
		auto asked = Ask(AppVariables(service.Url() + "/msi/token"));
		Check(asked.outcome.kind == TokenOutcomeKind::Unavailable && service.Requests().size() == 1 &&
				  Has(asked.outcome.reason, "no system-assigned identity; a user-assigned one is named"),
			  "no system-assigned identity: " + asked.outcome.reason);
	}
	{
		for (int status : {408, 429, 500, 502, 503, 504}) {
			MetadataService service({Refuse(status), Token(Jwt(3600))});
			auto asked = Ask(AppVariables(service.Url() + "/msi/token"));
			Check(asked.outcome.kind == TokenOutcomeKind::Token && service.Requests().size() == 2,
				  std::to_string(status) + " is asked again: " + asked.outcome.reason);
		}
		// the VM's service is asked again after these, App Service's is not
		for (int status : {404, 410, 501}) {
			MetadataService service({Refuse(status), Token(Jwt(3600))});
			auto asked = Ask(AppVariables(service.Url() + "/msi/token"));
			Check(asked.outcome.kind == TokenOutcomeKind::Failed && service.Requests().size() == 1,
				  std::to_string(status) + " is final: " + asked.outcome.reason);
		}
	}
	{
		MetadataService service({Token(Jwt(30)), Token(Jwt(3600))});
		auto asked = Ask(AppVariables(service.Url() + "/msi/token"));
		Check(asked.outcome.kind == TokenOutcomeKind::Token && service.Requests().size() == 2,
			  "a token in its last minute is asked for again: " + asked.outcome.reason);
	}
	{
		// the header goes nowhere else
		MetadataService elsewhere(AppService(true));
		MetadataService service({Refuse(302, "", "Location: " + elsewhere.Url() + "/\r\n")});
		auto asked = Ask(AppVariables(service.Url() + "/msi/token"));
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && elsewhere.Requests().empty(),
			  "a redirect is not followed: " + asked.outcome.reason);
	}
}

static void TestLocalhostAndTheSetting() {
	MetadataService service(AppService(true));
	const std::string url = "http://localhost:" + std::to_string(service.Port());
	auto asked = Ask(AppVariables(url + "/msi/token"));
	Check(IsTokenOf(asked, "system") &&
			  Has(service.Requests().at(0), "\r\nHost: localhost:" + std::to_string(service.Port())),
		  "localhost is dialled as 127.0.0.1 and named in Host: " + asked.outcome.reason);

	const size_t before = service.Requests().size();
	asked = Ask(AppVariables(url), "", "", std::chrono::seconds(5), nullptr, "169.254.0.0/16");
	Check(asked.outcome.kind == TokenOutcomeKind::Failed && Has(asked.outcome.reason, "is on 'localhost', which"),
		  "not on the list: " + asked.outcome.reason);
	asked = Ask(AppVariables(url), "", "", std::chrono::seconds(5), nullptr, "nonsense");
	Check(asked.outcome.kind == TokenOutcomeKind::Failed &&
			  Has(asked.outcome.reason, "mssql_azure_identity_hosts: 'nonsense' is not localhost"),
		  "a list given unchecked: " + asked.outcome.reason);
	Check(service.Requests().size() == before, "neither sent a request");

	{
		// a service on ::1 alone, where the machine has one
		MetadataService six({Token(Jwt(86400, "six"))}, nullptr, AF_INET6);
		if (six.Port() != 0) {
			asked = Ask(AppVariables("http://localhost:" + std::to_string(six.Port()) + "/msi/token"));
			Check(IsTokenOf(asked, "six"), "localhost is dialled as ::1 too: " + asked.outcome.reason);
		} else {
			std::cout << "no ::1 on this machine: that case is not run" << std::endl;
		}
	}
	{
		// a connection taken and not answered: the header is not sent a second time, to ::1
		Answer never;
		never.never = true;
		MetadataService silent({never});
		asked = Ask(AppVariables("http://localhost:" + std::to_string(silent.Port())), "", "", std::chrono::seconds(2));
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && Has(asked.outcome.reason, "no answer: ") &&
				  !Has(asked.outcome.reason, "::1"),
			  "::1 is not asked after a connection to 127.0.0.1: " + asked.outcome.reason);
	}
	{
		// ports held and not listened on, so that no other process answers there
		const int held = socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in addr;
		std::memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		socklen_t length = sizeof(addr);
		Check(bind(held, reinterpret_cast<sockaddr *>(&addr), length) == 0 &&
				  getsockname(held, reinterpret_cast<sockaddr *>(&addr), &length) == 0,
			  "a port is held");
		const int port = ntohs(addr.sin_port);
		const int held_six = socket(AF_INET6, SOCK_STREAM, 0);
		sockaddr_in6 six;
		std::memset(&six, 0, sizeof(six));
		six.sin6_family = AF_INET6;
		six.sin6_addr = in6addr_loopback;
		six.sin6_port = addr.sin_port;
		// a machine with no ::1 has nobody to answer there either; a port another process has there may answer
		const bool taken = bind(held_six, reinterpret_cast<sockaddr *>(&six), sizeof(six)) != 0 && errno == EADDRINUSE;
		asked = Ask(AppVariables("http://localhost:" + std::to_string(port)), "", "", std::chrono::seconds(2));
		close(held);
		if (held_six >= 0) {
			close(held_six);
		}
		Check(taken || (asked.outcome.kind == TokenOutcomeKind::Failed &&
						Has(asked.outcome.reason, "no answer: 127.0.0.1: ") && Has(asked.outcome.reason, "; ::1: ") &&
						!Has(asked.outcome.reason, "only a virtual machine")),
			  "nobody on either address, both named: " + asked.outcome.reason);
	}

	// the VM's service does not ask the setting, an unusable one included
	MetadataService vm({Token(Jwt(3600))});
	asked =
		Ask({{"AZURE_POD_IDENTITY_AUTHORITY_HOST", vm.Url()}}, "", "", std::chrono::seconds(5), nullptr, "nonsense");
	Check(asked.outcome.kind == TokenOutcomeKind::Token, "the VM's service: " + asked.outcome.reason);
}

//===----------------------------------------------------------------------===//
// PR 6: Azure Arc

static void WriteFile(const std::string &path, const std::string &text) {
	FILE *f = fopen(path.c_str(), "w");
	Check(f != nullptr, "writes " + path);
	if (f) {
		fwrite(text.data(), 1, text.size(), f);
		fclose(f);
	}
}

//! The agent as M8 measured it: a new key file for each 401, good for one request with `Metadata: true`.
class ArcAgent {
public:
	ArcAgent() : service_([this](const std::string &request) { return Reply(request); }) {}
	~ArcAgent() {
		for (const auto &path : files_) {
			unlink(path.c_str());
		}
	}
	std::map<std::string, std::string> Variables(const std::string &host = "127.0.0.1") const {
		const std::string origin = "http://" + host + ":" + std::to_string(service_.Port());
		return {{"IDENTITY_ENDPOINT", origin + "/metadata/identity/oauth2/token"}, {"IMDS_ENDPOINT", origin}};
	}
	std::vector<std::string> Requests() {
		return service_.Requests();
	}

	std::vector<Answer> with_key;  // the answers to requests with the right key, the last one from then on

private:
	Answer Reply(const std::string &request) {
		if (!Has(request, "Metadata: true\r\n")) {
			return Refuse(400, "bad_request_102");
		}
		if (!key_.empty() && Has(request, "Authorization: Basic " + key_ + "\r\n")) {
			key_.clear();
			return with_key[std::min(next_++, with_key.size() - 1)];
		}
		key_ = "key-" + std::to_string(files_.size());
		files_.push_back(g_arc_keys + "/" + key_ + ".key");
		WriteFile(files_.back(), key_ + "\n");
		return Refuse(401, "", "Www-Authenticate: Basic realm=" + files_.back() + "\r\n");
	}

	std::string key_;
	std::vector<std::string> files_;
	size_t next_ = 0;
	MetadataService service_;
};

static void TestArc() {
	using P = ManagedIdentityPlatform;
	const std::string jwt = Jwt(86700);
	for (const std::string host : {"127.0.0.1", "localhost"}) {
		ArcAgent agent;
		agent.with_key = {Token(jwt)};
		auto asked = Ask(agent.Variables(host));
		const auto requests = agent.Requests();
		Check(asked.outcome.kind == TokenOutcomeKind::Token && asked.outcome.access_token == jwt,
			  "Arc gives a token: " + asked.outcome.reason);
		Check(requests.size() == 2 && !Has(requests[0], "Authorization") && Has(requests[1], "Basic key-0\r\n"),
			  "a challenge, then its key");
		for (const auto &request : requests) {
			Check(Has(request, "GET /metadata/identity/oauth2/token?api-version=2020-06-01&resource=https") &&
					  Has(request, "Host: " + host + ":"),
				  "Arc's request: " + request);
		}
		Check(asked.log.size() == 1 && Has(asked.log[0], "Azure Arc's agent at ") && !Has(asked.log[0], "key-0"),
			  "one line in the log, without the key");
	}
	{
		// a retry answers a challenge of its own
		ArcAgent agent;
		agent.with_key = {Refuse(503), Token(jwt)};
		auto asked = Ask(agent.Variables());
		const auto requests = agent.Requests();
		Check(asked.outcome.kind == TokenOutcomeKind::Token && requests.size() == 4 && Has(requests[3], "Basic key-1"),
			  "a retry takes a new key: " + asked.outcome.reason);
	}
	{
		ArcAgent agent;
		agent.with_key = {Refuse(401, "Invalid authentication info")};
		auto asked = Ask(agent.Variables());
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && agent.Requests().size() == 2 &&
				  Has(asked.outcome.reason, "HTTP 401: Invalid authentication info; the agent did not take its key") &&
				  !Has(asked.outcome.reason, "key-0"),
			  "the key refused: " + asked.outcome.reason);
	}
	{
		ArcAgent agent;
		auto asked = Ask(agent.Variables(), "client_id", "c");
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && agent.Requests().empty() &&
				  Has(asked.outcome.reason, "client_id 'c'") && Has(asked.outcome.reason, "system-assigned"),
			  "an id is refused before a request: " + asked.outcome.reason);
	}

	// a process without the agent's variables: its program says where it runs, after every variable's rule
	g_arc_agent = g_arc_keys;
	const auto guessed = Choose({});
	Check(guessed.platform == P::Arc && guessed.guessed && guessed.Origin() == "http://localhost:40342" &&
			  guessed.path == "/metadata/identity/oauth2/token",
		  "the agent's own address: " + guessed.Origin() + guessed.path);
	Check(Has(Choose({}, "169.254.0.0/16").refusal, "Azure Arc's agent is on 'localhost', which the setting"),
		  "the setting's hosts bind it too");
	{
		const std::map<std::string, std::string> neighbour = {{"IDENTITY_ENDPOINT", "http://169.254.1.2:40342/x"},
															  {"IMDS_ENDPOINT", "http://169.254.1.2:40342"}};
		const auto endpoint = Choose(neighbour);
		Check(endpoint.platform == P::Arc && !endpoint.nothing_here &&
				  Has(endpoint.refusal, "'169.254.1.2'; Azure Arc's agent listens on localhost alone"),
			  "an address the setting allows, but not this machine's: " + endpoint.refusal);
	}
	{
		// nothing listens at the agent's port here: a chain goes on at once, outright it is waited for
		auto passed = AskInChain({});
		Check(passed.outcome.kind == TokenOutcomeKind::Unavailable && passed.seconds < 6 &&
				  Has(passed.outcome.reason, "http://localhost:40342"),
			  "a guessed agent that is not there: " + passed.outcome.reason);
		auto asked = Ask({}, "", "", std::chrono::milliseconds(1200));
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && Has(asked.outcome.reason, "asked 2 times"),
			  "outright: " + asked.outcome.reason);
		Check(AskInChain({}, SourceMode::Choosing, "managed_identity;cli", "169.254.0.0/16").outcome.kind ==
					  TokenOutcomeKind::Unavailable &&
				  AskInChain({}, SourceMode::Choosing, "managed_identity;cli", "nonsense").outcome.kind ==
					  TokenOutcomeKind::Unavailable &&
				  AskInChain({}, SourceMode::Outright, "managed_identity;cli", "169.254.0.0/16").outcome.kind ==
					  TokenOutcomeKind::Failed,
			  "a guess the setting does not allow ends no chain");
	}
	{
		// at the agent's own port: whatever is not a usable token, a chain asks once and goes on
		const std::vector<std::pair<Answer, std::string>> answers = {
			{Refuse(401, "", "Www-Authenticate: Basic realm=" + g_arc_keys + "/none.key\r\n"), "cannot be read"},
			{Refuse(400, "no identity"), "HTTP 400: no identity"},
			{Refuse(500), "HTTP 500"},
			{Token("not a token"), "holds no access token"},
			{Token(Jwt(30)), "s left"}};
		std::vector<Answer> in_order;
		for (const auto &answer : answers) {
			in_order.push_back(answer.first);
		}
		MetadataService agent(in_order, nullptr, AF_INET, 40342);
		for (size_t i = 0; agent.Port() != 0 && i < answers.size(); i++) {
			auto passed = AskInChain({});
			Check(passed.outcome.kind == TokenOutcomeKind::Unavailable && agent.Requests().size() == i + 1 &&
					  Has(passed.outcome.reason, answers[i].second),
				  "a guessed agent without a token: " + passed.outcome.reason);
		}
		if (agent.Port() == 0) {
			std::cout << "  not run, port 40342 is taken: a guessed agent that refuses" << std::endl;
		}
	}
	Check(Choose({{"AZURE_FEDERATED_TOKEN_FILE", "/f"}}).platform == P::WorkloadIdentity &&
			  Choose({{"AZURE_POD_IDENTITY_AUTHORITY_HOST", "http://127.0.0.1:9"}}).platform == P::VirtualMachine,
		  "a variable decides before it");
	g_arc_agent = g_arc_keys + "/none";
	Check(Choose({}).platform == P::VirtualMachine, "no agent, no Arc");
	g_arc_agent.clear();
}

static void TestArcKey() {
	const std::string path = g_arc_keys + "/a-1.key";
	std::string key, error;
	const auto read = [&](const std::string &challenge) {
		error.clear();
		return ReadArcKey(challenge, g_arc_keys, key, error);
	};
	WriteFile(path, std::string(4096, 'k'));
	Check(read("Basic realm=" + path) == ArcKeyResult::Read && key.size() == 4096, "4096 bytes: " + error);
	Check(read("basic Realm=\"" + path + "\"") == ArcKeyResult::Read, "in quotes: " + error);

	WriteFile(path, std::string(4097, 'k'));
	Check(read("Basic realm=" + path) == ArcKeyResult::Refused && key.empty() && Has(error, "larger than 4096"),
		  "too large: " + error);
	for (const std::string content : {"", "\n", "secret\r\nX: y", "sec ret"}) {
		WriteFile(path, content);
		Check(read("Basic realm=" + path) == ArcKeyResult::Refused && key.empty() && Has(error, "holds no key") &&
				  !Has(error, "sec"),
			  "no key: " + error);
	}
	WriteFile(path, "k");

	for (const std::string &challenge :
		 std::vector<std::string>{"", "Basic", "Basic realm=", "Bearer realm=" + path, path}) {
		Check(read(challenge) == ArcKeyResult::Refused && Has(error, "names no key file"),
			  "no challenge: " + challenge);
	}
	const std::string base = g_arc_keys.substr(g_arc_keys.rfind('/') + 1);
	WriteFile(g_arc_keys + "/a.txt", "k");
	mkdir((g_arc_keys + "/sub").c_str(), 0700);
	WriteFile(g_arc_keys + "/sub/a.key", "k");
	for (const std::string bad :
		 {g_arc_keys + "/a.txt", g_arc_keys + "/sub/a.key", g_arc_keys + "/../" + base + "/a-1.key",
		  g_arc_keys + "/./a-1.key", g_arc_keys + "//a-1.key", g_arc_keys + "x/a-1.key", g_arc_keys + "/.key",
		  std::string("a-1.key"), std::string("/etc/passwd"), g_arc_keys + "/a 1.key"}) {
		Check(read("Basic realm=" + bad) == ArcKeyResult::Refused && Has(error, "which is not a .key file directly in"),
			  "not the agent's file: " + bad + ": " + error);
	}
	Check(ReadArcKey("Basic realm=/a.key", "", key, error) == ArcKeyResult::Refused, "no directory known");

	const std::string link = g_arc_keys + "/link.key", pipe = g_arc_keys + "/pipe.key";
	Check(symlink(path.c_str(), link.c_str()) == 0 && mkfifo(pipe.c_str(), 0600) == 0, "a link and a pipe");
	for (const auto &other : {link, pipe}) {
		Check(read("Basic realm=" + other) == ArcKeyResult::Refused && Has(error, "is not a file"),
			  other + ": " + error);
	}
	Check(read("Basic realm=" + g_arc_keys + "/none.key") == ArcKeyResult::Refused && Has(error, "cannot be read"),
		  "no such file: " + error);

	// root reads what nobody may
	if (geteuid() != 0) {
		chmod(path.c_str(), 0);
		Check(read("Basic realm=" + path) == ArcKeyResult::NotAllowed && Has(error, "group 'himds'"),
			  "closed to this user: " + error);
		// the ordinary user of a server: a chain goes on, a plain provider says why
		MetadataService agent({Refuse(401, "", "WWW-Authenticate: Basic realm=" + path + "\r\n")});
		const std::map<std::string, std::string> variables = {{"IDENTITY_ENDPOINT", agent.Url() + "/x"},
															  {"IMDS_ENDPOINT", agent.Url()}};
		auto asked = AskInChain(variables);
		Check(asked.outcome.kind == TokenOutcomeKind::Unavailable && agent.Requests().size() == 1 &&
				  Has(asked.outcome.reason, "group 'himds'"),
			  "a chain passes over it: " + asked.outcome.reason);
	} else {
		std::cout << "  not run as root: a key closed to this user" << std::endl;
	}
	for (const std::string file : {"/a-1.key", "/a.txt", "/sub/a.key", "/link.key", "/pipe.key"}) {
		unlink((g_arc_keys + file).c_str());
	}
	rmdir((g_arc_keys + "/sub").c_str());
}

//===----------------------------------------------------------------------===//
// PR 7: Azure Machine Learning, Cloud Shell

static std::map<std::string, std::string> MlVariables(const MetadataService &service,
													  const std::string &secret = "m-secret") {
	return {{"MSI_ENDPOINT", service.Url() + "/MSI/token"}, {"MSI_SECRET", secret}};
}

static Answer Text(int status, const std::string &body) {
	Answer answer;
	answer.status = status;
	answer.body = body;
	return answer;
}

//! A compute of M12: one with a system-assigned identity and u1, one with neither, or an instance.
enum class Compute { Cluster, NoIdentity, Instance };

static MetadataService::Rule MachineLearning(Compute compute) {
	return [compute](const std::string &request) {
		const size_t at = request.find("\r\nsecret: ");
		const std::string sent =
			at == std::string::npos ? "" : request.substr(at + 10, request.find("\r\n", at + 10) - at - 10);
		if (sent != "m-secret") {
			return Text(403, "Invalid secret token header: " + sent);
		}
		const std::string id = QueryValue(request, "clientid");
		if (id == "u1-c" && compute != Compute::NoIdentity) {
			return Token(Jwt(3600, "u1"));
		}
		if (!id.empty() || compute == Compute::NoIdentity) {
			return Text(404,
						"failure while getting AAD token, HTTP status code: 404, HTTP response: "
						"{\"errorCode\":\"IdentityNotPresent\",\"message\":\"in my-workspace\"}, Err");
		}
		return compute == Compute::Cluster ? Token(Jwt(3600, "system"))
										   : Text(404, "{\"error\":\"SSO failure, to mitigated it please try\"}");
	};
}

static void TestMachineLearning() {
	{
		MetadataService service(MachineLearning(Compute::Cluster));
		auto asked = Ask(MlVariables(service));
		Check(IsTokenOf(asked, "system"), "a cluster's own identity: " + asked.outcome.reason);
		const std::string request = service.Requests().at(0);
		Check(request.compare(0, 16, "GET /MSI/token?a") == 0 && QueryValue(request, "api-version") == "2017-09-01" &&
				  Has(QueryValue(request, "resource"), "database.windows.net") && !Has(request, "Metadata:"),
			  "the request: " + request);
		Check(asked.log.size() == 1 &&
				  Has(asked.log[0], "Azure Machine Learning compute (or App Service's older one) at ") &&
				  !Has(asked.log[0], "m-secret"),
			  "one INFO line, without the secret");
		asked = Ask(MlVariables(service), "client_id", "u1-c");
		Check(IsTokenOf(asked, "u1"), "a client id is sent as clientid: " + asked.outcome.reason);
		asked = Ask(MlVariables(service), "client_id", "other");
		Check(asked.outcome.kind == TokenOutcomeKind::Failed &&
				  Has(asked.outcome.reason, "HTTP 404: IdentityNotPresent; it is probably not assigned") &&
				  !Has(asked.outcome.reason, "my-workspace"),
			  "an identity not assigned: " + asked.outcome.reason);
		const size_t before = service.Requests().size();
		for (const std::string key : {"object_id", "resource_id"}) {
			asked = Ask(MlVariables(service), key, "x");
			Check(
				asked.outcome.kind == TokenOutcomeKind::Failed && Has(asked.outcome.reason, "takes a client id alone"),
				key + " is refused: " + asked.outcome.reason);
		}
		Check(service.Requests().size() == before, "before a request");
		asked = Ask(MlVariables(service, "wrong-secret"));
		Check(asked.outcome.kind == TokenOutcomeKind::Failed &&
				  Has(asked.outcome.reason, "HTTP 403; the endpoint did not take MSI_SECRET") &&
				  !Has(asked.outcome.reason, "wrong-secret"),
			  "a wrong secret, which the answer repeats: " + asked.outcome.reason);
	}
	{
		MetadataService service(MachineLearning(Compute::NoIdentity));
		auto asked = AskInChain(MlVariables(service));
		Check(asked.outcome.kind == TokenOutcomeKind::Unavailable && Has(asked.outcome.reason, "no system-assigned"),
			  "no identity: a chain goes on: " + asked.outcome.reason);
	}
	{
		MetadataService service(MachineLearning(Compute::Instance));
		auto variables = MlVariables(service);
		variables["DEFAULT_IDENTITY_CLIENT_ID"] = "u1-c";
		auto asked = AskInChain(variables);
		Check(
			asked.outcome.kind == TokenOutcomeKind::Unavailable && Has(asked.outcome.reason, "by CLIENT_ID (DEFAULT_"),
			"an instance, no id: a chain goes on: " + asked.outcome.reason);
		Check(IsTokenOf(Ask(variables, "client_id", "u1-c"), "u1"), "an instance, by client id");
	}
	{
		MetadataService service({Text(400, "HTTP status code: 400 {\"errorCode\":\"BadRequest\"} AADSTS500011: x")});
		auto asked = Ask(MlVariables(service));
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && Has(asked.outcome.reason, "BadRequest, AADSTS500011") &&
				  !Has(asked.outcome.reason, "AADSTS500011:"),
			  "a refusal's codes: " + asked.outcome.reason);
	}
	{
		// a status that is retried goes into the last error too
		MetadataService service({Text(500, "{\"message\":\"in my-workspace, sent m-secret\"}")});
		auto asked = Ask(MlVariables(service), "", "", std::chrono::milliseconds(1200));
		Check(asked.outcome.kind == TokenOutcomeKind::Failed && Has(asked.outcome.reason, "HTTP 500 (asked 2 times") &&
				  !Has(asked.outcome.reason, "my-workspace") && !Has(asked.outcome.reason, "m-secret"),
			  "a busy endpoint's text is not shown: " + asked.outcome.reason);
		for (const auto &variables : {MlVariables(service), {{"MSI_ENDPOINT", service.Url()}}}) {
			const size_t before = service.Requests().size();
			asked = Ask(variables, "", "", std::chrono::seconds(5), nullptr, "nonsense");
			Check(asked.outcome.kind == TokenOutcomeKind::Failed && service.Requests().size() == before &&
					  Has(asked.outcome.reason, "Managed identity: mssql_azure_identity_hosts: "),
				  "a setting that cannot be read: " + asked.outcome.reason);
			asked = AskInChain(variables, SourceMode::Choosing, "managed_identity;cli", "nonsense");
			Check(asked.outcome.kind == TokenOutcomeKind::Failed && service.Requests().size() == before,
				  "it ends a chain: " + asked.outcome.reason);
		}
	}
}

static void TestCloudShell() {
	const std::string jwt = Jwt(3600);
	MetadataService service([jwt](const std::string &request) {
		if (request.compare(0, 19, "POST /oauth2/token ") != 0 || !Has(request, "\r\nMetadata: true\r\n") ||
			!Has(request, "\r\nContent-Type: application/x-www-form-urlencoded\r\n") ||
			!Has(request, "\r\n\r\nresource=https://database.windows.net/")) {
			return Text(400, "{\"error\":{\"code\":\"bad\",\"message\":\"not the request\"}}");
		}
		return Token(jwt);
	});
	const std::map<std::string, std::string> variables = {{"MSI_ENDPOINT", service.Url() + "/oauth2/token"}};
	auto asked = Ask(variables);
	Check(asked.outcome.kind == TokenOutcomeKind::Token && asked.outcome.access_token == jwt,
		  "Cloud Shell gives its user's token: " + asked.outcome.reason + " " + service.Requests().at(0));
	Check(asked.log.size() == 1 && Has(asked.log[0], "Cloud Shell, for the signed-in user"), "the log names the user");
	asked = Ask({{"MSI_ENDPOINT", "http://localhost:" + std::to_string(service.Port()) + "/oauth2/token"}});
	Check(asked.outcome.kind == TokenOutcomeKind::Token && Has(service.Requests().back(), "Host: localhost:"),
		  "by the name localhost: " + asked.outcome.reason);
	const size_t before = service.Requests().size();
	asked = Ask(variables, "client_id", "c");
	Check(asked.outcome.kind == TokenOutcomeKind::Failed && service.Requests().size() == before &&
			  Has(asked.outcome.reason, "takes no id"),
		  "an id is refused before a request: " + asked.outcome.reason);

	MetadataService refuses({Text(400, "{\"error\":{\"code\":\"c\",\"message\":\"no such audience\"}}")});
	asked = AskInChain({{"MSI_ENDPOINT", refuses.Url()}});
	Check(asked.outcome.kind == TokenOutcomeKind::Unavailable &&
			  Has(asked.outcome.reason, "HTTP 400: no such audience") &&
			  Has(refuses.Requests().at(0), "POST / HTTP/1.1"),
		  "a refusal passes to the user's az: " + asked.outcome.reason);

	// busy, or not there: a chain asks once, outright it is waited for
	MetadataService busy({Refuse(503), Token(jwt)});
	const std::map<std::string, std::string> at_busy = {{"MSI_ENDPOINT", busy.Url()}};
	asked = AskInChain(at_busy);
	Check(asked.outcome.kind == TokenOutcomeKind::Unavailable && busy.Requests().size() == 1,
		  "busy, in a chain: " + asked.outcome.reason);
	MetadataService once({Refuse(503), Token(jwt)});
	asked = Ask({{"MSI_ENDPOINT", once.Url()}});
	Check(asked.outcome.kind == TokenOutcomeKind::Token && once.Requests().size() == 2,
		  "busy, outright: " + asked.outcome.reason);
	int port;
	{
		MetadataService gone({Token("x")});
		port = gone.Port();
	}
	asked = AskInChain({{"MSI_ENDPOINT", "http://127.0.0.1:" + std::to_string(port)}});
	Check(asked.outcome.kind == TokenOutcomeKind::Unavailable && asked.seconds < 6 &&
			  Has(asked.outcome.reason, "no answer: "),
		  "nobody there: " + asked.outcome.reason);

	Answer large;
	large.body = std::string(3 * 1024 * 1024, 'x');
	MetadataService endless({large});
	const auto response = HttpPlainPost("127.0.0.1", endless.Port(), "/", "a=b", {}, Hosts(), HttpFixedDeadline());
	Check(response.too_large && response.body.empty(), "a POST's answer is capped too: " + response.error);
	Check(Has(HttpPlainPost("10.0.0.1", 80, "/", "a=b", {}, Hosts(), HttpFixedDeadline()).error, "is refused"),
		  "a POST goes to the same hosts alone");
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
	TestProbe();
	TestProbeConnect();
	TestRulesInChain();
	TestLastMinute();
	TestHosts();
	TestAppEndpoint();
	TestAppService();
	TestLocalhostAndTheSetting();
	char keys[] = "/tmp/mssql_arc_XXXXXX";
	Check(mkdtemp(keys) != nullptr, "a key directory");
	g_arc_keys = keys;
	TestArc();
	TestArcKey();
	TestMachineLearning();
	TestCloudShell();
	rmdir(keys);
	if (g_failures) {
		std::cerr << g_failures << " check(s) failed" << std::endl;
		return 1;
	}
	std::cout << "ALL MANAGED IDENTITY TESTS PASSED" << std::endl;
	return 0;
}
#endif
