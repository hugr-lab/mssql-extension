//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_managed_identity.cpp
//
// Spec 096 PR 2, 3 and 6: § D2's choice of the endpoint, § D3's identity, and the
// VM's metadata service, App Service's endpoint and Azure Arc's agent as a token
// source with § D1's retries and § D4's answers. What they answer was measured:
// measured/M2.md, M4.md, M5.md and M8.md.
//===----------------------------------------------------------------------===//

#include "azure/azure_managed_identity.hpp"
#include "azure/azure_arc.hpp"
#include "azure/azure_http.hpp"
#include "azure/azure_json.hpp"
#include "azure/azure_token.hpp"
#include "azure/azure_url.hpp"
#include "azure/jwt_parser.hpp"

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <map>
#include <thread>

namespace duckdb {
namespace mssql {
namespace azure {

//===----------------------------------------------------------------------===//
// § D2: which endpoint
//===----------------------------------------------------------------------===//

static constexpr const char *VM_METADATA_HOST = "169.254.169.254";
//! What the agent's variables say where a process has them (M8).
static constexpr const char *ARC_ENDPOINT = "http://localhost:40342/metadata/identity/oauth2/token";
static constexpr const char *VM_OVERRIDE_VARIABLE = "AZURE_POD_IDENTITY_AUTHORITY_HOST";

std::string ManagedIdentityEndpoint::Origin() const {
	const std::string name = host.find(':') == std::string::npos ? host : "[" + host + "]";
	return "http://" + name + (port == 80 ? "" : ":" + std::to_string(port));
}

static bool IsSet(const Environment &environment, const char *name) {
	std::string value;
	return environment.Get(name, value) && !value.empty();
}

//! The names, never the values, of the endpoint variables that are set.
static std::string VariablesFound(const Environment &environment) {
	std::string found;
	for (const char *name : {"IDENTITY_ENDPOINT", "IDENTITY_HEADER", "IDENTITY_SERVER_THUMBPRINT", "IMDS_ENDPOINT",
							 "MSI_ENDPOINT", "MSI_SECRET"}) {
		if (IsSet(environment, name)) {
			found += (found.empty() ? "" : ", ") + std::string(name);
		}
	}
	return found;
}

static std::string NotYet(const std::string &platform) {
	return "managed identity on " + platform + " is not supported yet";
}

//! The endpoint `url` names, IDENTITY_ENDPOINT's value or Arc's own.
static void UseEndpoint(const std::string &url, const IdentityHosts &allowed, ManagedIdentityEndpoint &endpoint) {
	if (!ParseUrl(url, "http://", 80, endpoint.host, endpoint.port, endpoint.path)) {
		endpoint.refusal = "IDENTITY_ENDPOINT is not usable: it must be http:// with a host, a port and a path at most";
	} else if (!allowed.AllowsHost(endpoint.host)) {
		endpoint.nothing_here = endpoint.guessed;
		endpoint.refusal = (endpoint.guessed ? "Azure Arc's agent is on '" : "IDENTITY_ENDPOINT is on '") +
						   ForMessage(endpoint.host) + "', which the setting mssql_azure_identity_hosts does not allow";
	}
}

//! § D2's rule 2: the endpoint and the header the platform gave this process.
static void ChooseAppService(const Environment &environment, const IdentityHosts &allowed,
							 ManagedIdentityEndpoint &endpoint) {
	endpoint.platform = ManagedIdentityPlatform::AppService;
	std::string url;
	environment.Get("IDENTITY_ENDPOINT", url);
	environment.Get("IDENTITY_HEADER", endpoint.header);
	UseEndpoint(url, allowed, endpoint);
	if (endpoint.refusal.empty() && !IsVisibleAscii(endpoint.header)) {
		endpoint.refusal = "IDENTITY_HEADER is not usable: it holds a space or another character no header may have";
	}
}

ManagedIdentityEndpoint ChooseManagedIdentityEndpoint(const Environment &environment, const IdentityHosts &allowed) {
	ManagedIdentityEndpoint endpoint;
	const bool identity_endpoint = IsSet(environment, "IDENTITY_ENDPOINT");
	const bool identity_header = IsSet(environment, "IDENTITY_HEADER");
	std::string override_url;
	const bool has_override = environment.Get(VM_OVERRIDE_VARIABLE, override_url) && !override_url.empty();

	if (IsSet(environment, "IDENTITY_SERVER_THUMBPRINT")) {
		// First: a Service Fabric application has rule 2's pair as well (M10).
		endpoint.platform = ManagedIdentityPlatform::ServiceFabric;
		endpoint.nothing_here = identity_endpoint && identity_header;
		endpoint.refusal = endpoint.nothing_here
							   ? NotYet("Service Fabric")
							   : "IDENTITY_SERVER_THUMBPRINT is set without IDENTITY_ENDPOINT and IDENTITY_HEADER, "
								 "which Service Fabric sets beside it (set: " +
									 VariablesFound(environment) + ")";
	} else if (identity_endpoint && identity_header) {
		// Before 5a: App Service sets MSI_ENDPOINT and MSI_SECRET too (M5).
		ChooseAppService(environment, allowed, endpoint);
	} else if (identity_endpoint && IsSet(environment, "IMDS_ENDPOINT")) {
		endpoint.platform = ManagedIdentityPlatform::Arc;
		std::string url;
		environment.Get("IDENTITY_ENDPOINT", url);
		UseEndpoint(url, allowed, endpoint);
		if (endpoint.refusal.empty() && !IdentityHosts::Loopback().AllowsHost(endpoint.host)) {
			// Outside Azure a link-local address can be any neighbour's, and the request carries the agent's key.
			endpoint.refusal = "IDENTITY_ENDPOINT is on '" + ForMessage(endpoint.host) +
							   "'; Azure Arc's agent listens on localhost alone";
		}
	} else if (identity_endpoint) {
		// A Linux function app with no identity looks so, MSI_ENDPOINT included (M5): before 5b.
		endpoint.platform = ManagedIdentityPlatform::Unknown;
		endpoint.nothing_here = true;
		endpoint.refusal = "IDENTITY_ENDPOINT is set without the variable that says whose endpoint it is (set: " +
						   VariablesFound(environment) +
						   "); an app with no identity assigned looks like this on Azure Functions";
	} else if (IsSet(environment, "MSI_ENDPOINT")) {
		const bool with_secret = IsSet(environment, "MSI_SECRET");
		endpoint.platform = with_secret ? ManagedIdentityPlatform::AzureML : ManagedIdentityPlatform::CloudShell;
		endpoint.nothing_here = true;
		endpoint.refusal = NotYet(with_secret ? "an Azure Machine Learning compute" : "Azure Cloud Shell");
	} else if (IsSet(environment, "AZURE_FEDERATED_TOKEN_FILE") && !has_override) {
		// The pod reaches its node's metadata service, which would answer as the node (M6).
		endpoint.platform = ManagedIdentityPlatform::WorkloadIdentity;
		endpoint.refusal =
			"this pod has a workload identity (AZURE_FEDERATED_TOKEN_FILE is set): use PROVIDER credential_chain with "
			"CHAIN 'workload_identity'; the managed identity that would answer here is the node's, not the pod's";
	} else if (IsSet(environment, "Fabric_ApplicationName") && !has_override) {
		// The same on Service Fabric: an application without an identity reaches its node's service (M10).
		endpoint.platform = ManagedIdentityPlatform::ServiceFabric;
		endpoint.refusal =
			"this Service Fabric application has no identity of its own (Fabric_ApplicationName is set, "
			"IDENTITY_SERVER_THUMBPRINT is not); the managed identity that would answer here is the node's";
	} else if (!has_override && FileExists(environment.arc_agent_program)) {
		// A login shell on an Arc-enabled server has none of the agent's variables, a service has them (M8).
		endpoint.platform = ManagedIdentityPlatform::Arc;
		endpoint.guessed = true;
		UseEndpoint(ARC_ENDPOINT, allowed, endpoint);
	} else {
		endpoint.host = VM_METADATA_HOST;
		std::string path;
		if (has_override && (!ParseUrl(override_url, "http://", 80, endpoint.host, endpoint.port, path) ||
							 path.size() > 1 || !IdentityHosts::VirtualMachine().AllowsAddress(endpoint.host))) {
			endpoint.refusal = std::string(VM_OVERRIDE_VARIABLE) +
							   " is not usable: it must be http:// (in lower case) with a loopback address or " +
							   VM_METADATA_HOST + ", and a port at most";
		}
	}
	return endpoint;
}

//===----------------------------------------------------------------------===//
// § D3: which identity
//===----------------------------------------------------------------------===//

bool ChooseIdentityId(const std::vector<std::pair<std::string, std::string>> &given, std::string &key,
					  std::string &value, std::string &error) {
	key.clear();
	value.clear();
	for (const auto &id : given) {
		if (id.second.empty()) {
			error = id.first + " is empty; leave it out to name no identity";
			return false;
		}
		if (!key.empty()) {
			error = "both " + key + " and " + id.first + " are set; a managed identity is named by one of them";
			return false;
		}
		key = id.first;
		value = id.second;
	}
	return true;
}

//===----------------------------------------------------------------------===//
// The endpoints
//===----------------------------------------------------------------------===//

namespace {

//! One attempt's own limit, so that a connect nobody answers does not spend the budget the retries are for.
constexpr int ATTEMPT_SECONDS = 5;
//! A chain's probe: off Azure nothing takes the connection, for 75 s where it was measured (M7). The answer itself
//! keeps the attempt's time: a first token took over half a second.
constexpr int PROBE_CONNECT_MILLISECONDS = 1000;
constexpr int FIRST_WAIT_MILLISECONDS = 500;
constexpr int LONGEST_WAIT_MILLISECONDS = 5000;
//! A wait that would leave the last attempt less than this before the deadline is cut.
constexpr int LAST_ATTEMPT_MILLISECONDS = 1000;
//! A token with less left than this would race its expiry at the login (§ D4).
constexpr int LAST_MINUTE_SECONDS = 60;

//! A bearer token's characters (RFC 6750), and so ASCII when the login encodes it.
bool IsBearerToken(const std::string &token) {
	return !token.empty() && token.find_first_not_of(
								 "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"
								 "-._~+/=") == std::string::npos;
}

//! The statuses Microsoft documents for a retry of the VM's service; for the
//! others', those its own library retries (MSAL for Go, `retryStatusCodes`).
bool IsRetried(ManagedIdentityPlatform platform, int status) {
	if (platform != ManagedIdentityPlatform::VirtualMachine) {
		return status == 408 || status == 429 || status == 500 || (status >= 502 && status <= 504);
	}
	return status == 404 || status == 410 || status == 429 || (status >= 500 && status < 600);
}

class ManagedIdentitySource : public TokenSource {
public:
	ManagedIdentitySource(const AzureSecretInfo &secret, SourceMode mode, const Environment &environment,
						  const TokenLog &log)
		: mode_(mode),
		  secret_name_(secret.secret_name),
		  id_key_(secret.identity_key),
		  id_value_(secret.identity_value),
		  hosts_(secret.identity_hosts),
		  environment_(environment),
		  log_(log) {}

	const char *Name() const override {
		return "managed_identity";
	}

	TokenOutcome Acquire(const SourceCall &call) override {
		IdentityHosts hosts;
		std::string error;
		// Checked by SET; a value given when the database was opened is not. The VM's service does not need it.
		const bool parsed = IdentityHosts::Parse(hosts_, hosts, error);
		const ManagedIdentityEndpoint endpoint = ChooseManagedIdentityEndpoint(environment_, hosts);
		if (!parsed && (endpoint.platform == ManagedIdentityPlatform::AppService || OnArc(endpoint))) {
			const std::string reason = "Managed identity: mssql_azure_identity_hosts: " + ForMessage(error);
			return mode_ == SourceMode::Choosing && endpoint.guessed ? TokenOutcome::Unavailable(reason)
																	 : TokenOutcome::Failed(reason);
		}
		if (!endpoint.refusal.empty()) {
			const std::string reason = "Managed identity: " + endpoint.refusal;
			return mode_ == SourceMode::Choosing && endpoint.nothing_here ? TokenOutcome::Unavailable(reason)
																		  : TokenOutcome::Failed(reason);
		}
		if (OnArc(endpoint) && !id_key_.empty()) {
			// An older agent ignores an id and answers as the system-assigned identity (M8).
			return TokenOutcome::Failed("Managed identity: the secret names " + Identity() +
										"; on an Azure Arc-enabled server only the server's own (system-assigned) "
										"identity is supported, and it is not named");
		}
		const std::string whose = "Managed identity (" + endpoint.Origin() + ", " + Identity() + "): ";
		Log("Azure AD token for secret '" + secret_name_ + "': asking " +
			(OnVm(endpoint)	   ? "the virtual machine's metadata service at "
			 : OnArc(endpoint) ? "Azure Arc's agent at "
							   : "the app's identity endpoint at ") +
			endpoint.Origin() + ", " + Identity());
		if (IsSet(environment_, "AZURE_CLIENT_ID")) {
			Log("Azure AD token for secret '" + secret_name_ +
				"': AZURE_CLIENT_ID is set and is not read for a managed identity; the CLIENT_ID of a PROVIDER "
				"managed_identity secret names one");
		}

		const std::string path = Path(endpoint);
		std::map<std::string, std::string> headers;
		if (endpoint.platform == ManagedIdentityPlatform::AppService) {
			headers["X-IDENTITY-HEADER"] = endpoint.header;
		} else {
			headers["Metadata"] = "true";
		}
		const IdentityHosts &allowed = OnVm(endpoint) ? IdentityHosts::VirtualMachine() : hosts;
		std::string last;
		bool no_answer = false;
		int asked = 0;
		int wait = FIRST_WAIT_MILLISECONDS;
		// § D6: until the VM's address has answered as Azure's service, one request and no retry
		bool probing = mode_ == SourceMode::Choosing && OnVm(endpoint);
		// No variable named this endpoint: a chain asks it once, and passes over it for whatever is not a token.
		const bool passing = mode_ == SourceMode::Choosing && endpoint.guessed;
		while (true) {
			if (call.Interrupted()) {
				return TokenOutcome::Failed(whose + "interrupted");
			}
			if (std::chrono::steady_clock::now() >= call.deadline) {
				if (asked == 0) {
					last = "no time was left to ask";
				}
				break;
			}
			const auto attempt_ends =
				std::min(call.deadline, std::chrono::steady_clock::now() + std::chrono::seconds(ATTEMPT_SECONDS));
			std::string address;
			HttpResponse response = Ask(endpoint, path, headers, allowed, attempt_ends, probing, address);
			asked++;
			if (OnArc(endpoint) && response.error.empty() && response.status == 401) {
				// § D4: each attempt answers a challenge of its own, since a key is good for one request
				std::string key, error;
				const ArcKeyResult read = ReadArcKey(response.challenge, environment_.arc_key_directory, key, error);
				if (read != ArcKeyResult::Read) {
					// Closed to this user, the server's identity is not this process's to use: a chain goes on.
					return read == ArcKeyResult::NotAllowed || passing ? TokenOutcome::Unavailable(whose + error)
																	   : TokenOutcome::Failed(whose + error);
				}
				// to the address that sent the challenge, whatever name it was reached by
				auto with_key = headers;
				with_key["Host"] = HostHeader(endpoint);
				with_key["Authorization"] = "Basic " + key;
				response = HttpGet(address, endpoint.port, path, with_key, allowed, attempt_ends);
			}
			no_answer = !response.error.empty();
			if (passing && (no_answer || response.status != 200)) {
				return TokenOutcome::Unavailable(whose +
												 (no_answer ? "no answer: " + response.error : Refusal(response)));
			}
			if (probing && !AnswersAsAzure(response)) {
				return TokenOutcome::Unavailable(
					whose + (no_answer ? "no answer: " + response.error
									   : "not an answer of Azure's metadata service (" + Refusal(response) + ")"));
			}
			probing = false;
			if (response.too_large) {
				return TokenOutcome::Failed(whose + response.error);
			}
			if (no_answer) {
				last = "no answer: " + response.error;
			} else if (IsRetried(endpoint.platform, response.status)) {
				last = Refusal(response);
			} else if (response.status != 200) {
				return Refused(endpoint, whose, response);
			} else {
				const std::string token = JsonStringField(response.body, "access_token");
				if (!IsBearerToken(token)) {
					const std::string reason = whose + "the answer holds no access token";
					return passing ? TokenOutcome::Unavailable(reason) : TokenOutcome::Failed(reason);
				}
				const auto expires_at = ExpiresAt(token, response.body);
				const auto left =
					std::chrono::duration_cast<std::chrono::seconds>(expires_at - std::chrono::system_clock::now())
						.count();
				if (left >= LAST_MINUTE_SECONDS) {
					return TokenOutcome::Token(token, expires_at);
				}
				// The service hands out its cached token until that has expired, then a new one.
				last = "it handed out a token with " + std::to_string(std::max<int64_t>(0, left)) + " s left";
				if (passing) {
					return TokenOutcome::Unavailable(whose + last);
				}
			}

			const auto left =
				std::chrono::duration_cast<std::chrono::milliseconds>(call.deadline - std::chrono::steady_clock::now());
			int64_t next = wait;
			wait = std::min(wait * 2, LONGEST_WAIT_MILLISECONDS);
			const int64_t retry_after = RetryAfterMilliseconds(response);
			const int64_t longest = left.count() - LAST_ATTEMPT_MILLISECONDS;
			if (longest <= 0) {
				break;
			}
			if (retry_after > 0 && retry_after <= longest) {
				next = retry_after;
			}
			next = std::min(next, longest);
			if (!Wait(call, std::chrono::milliseconds(next))) {
				return TokenOutcome::Failed(whose + "interrupted");
			}
		}
		std::string reason = whose + last + " (asked " + std::to_string(asked) + (asked == 1 ? " time" : " times") +
							 " within the token's budget)";
		if (no_answer && OnVm(endpoint) && endpoint.host == VM_METADATA_HOST) {
			reason += "; only a virtual machine in Azure has this service";
		}
		return TokenOutcome::Failed(reason);
	}

private:
	//! The identity as the secret names it.
	std::string Identity() const {
		return id_key_.empty() ? "no identity named" : id_key_ + " '" + id_value_ + "'";
	}

	static bool OnVm(const ManagedIdentityEndpoint &endpoint) {
		return endpoint.platform == ManagedIdentityPlatform::VirtualMachine;
	}

	static bool OnArc(const ManagedIdentityEndpoint &endpoint) {
		return endpoint.platform == ManagedIdentityPlatform::Arc;
	}

	std::string Path(const ManagedIdentityEndpoint &endpoint) const {
		std::string path = OnVm(endpoint)
							   ? "/metadata/identity/oauth2/token?api-version=2018-02-01"
							   : (endpoint.path.empty() ? "/" : endpoint.path) +
									 (OnArc(endpoint) ? "?api-version=2020-06-01" : "?api-version=2019-08-01");
		path += "&resource=" + UrlEncode(AZURE_SQL_AUDIENCE);
		if (!id_key_.empty()) {
			path += "&" + std::string(IdParameter(endpoint)) + "=" + UrlEncode(id_value_);
		}
		return path;
	}

	//! § D3's names. A wrong one is no error: App Service's endpoint ignores a parameter
	//! it does not know and answers as the system-assigned identity (M5).
	const char *IdParameter(const ManagedIdentityEndpoint &endpoint) const {
		if (id_key_ == "object_id") {
			return OnVm(endpoint) ? "object_id" : "principal_id";
		}
		if (id_key_ == "resource_id") {
			return OnVm(endpoint) ? "msi_res_id" : "mi_res_id";
		}
		return "client_id";
	}

	static std::string HostHeader(const ManagedIdentityEndpoint &endpoint) {
		return endpoint.Origin().substr(std::string("http://").size());
	}

	//! One attempt. `localhost` is dialled as its two addresses, IPv4 first, and keeps its name in Host. The second
	//! only where the first took no connection: the header is sent once an attempt. `address`: who answered.
	static HttpResponse Ask(const ManagedIdentityEndpoint &endpoint, const std::string &path,
							std::map<std::string, std::string> headers, const IdentityHosts &allowed,
							std::chrono::steady_clock::time_point ends, bool probing, std::string &address) {
		address = endpoint.host;
		if (endpoint.host != "localhost") {
			return HttpGet(endpoint.host, endpoint.port, path, headers, allowed, ends,
						   std::chrono::milliseconds(probing ? int(PROBE_CONNECT_MILLISECONDS) : 0));
		}
		// Never a probe: only an app's or Arc's endpoint may be `localhost`, the VM's override takes an IP literal
		// alone.
		headers["Host"] = HostHeader(endpoint);
		address = "127.0.0.1";
		HttpResponse response = HttpGet(address, endpoint.port, path, headers, allowed, ends);
		if (!response.not_connected) {
			return response;
		}
		address = "::1";
		const HttpResponse second = HttpGet(address, endpoint.port, path, headers, allowed, ends);
		if (second.error.empty() || second.too_large) {
			return second;
		}
		response.error = "127.0.0.1: " + response.error + "; ::1: " + second.error;
		return response;
	}

	//! Whether a probe's answer is Azure's own (M2): a token, or a refusal with its `error` field. Another cloud's
	//! service at the same address has neither. A status that is retried says nothing either way, and is not waited
	//! out.
	static bool AnswersAsAzure(const HttpResponse &response) {
		if (!response.error.empty() || IsRetried(ManagedIdentityPlatform::VirtualMachine, response.status)) {
			return false;
		}
		return !JsonStringField(response.body, response.status == 200 ? "access_token" : "error").empty();
	}

	//! The JWT's own exp; the answer's fields only for a token that is not a JWT.
	static std::chrono::system_clock::time_point ExpiresAt(const std::string &token, const std::string &body) {
		const JwtClaims claims = ParseJwtClaims(token);
		int64_t expires_on = claims.valid && claims.exp > 0 ? claims.exp : JsonIntField(body, "expires_on");
		if (expires_on > 0) {
			// what a system clock that counts nanoseconds can hold
			return std::chrono::system_clock::from_time_t(
				static_cast<time_t>(std::min<int64_t>(expires_on, INT64_C(9000000000))));
		}
		return std::chrono::system_clock::now() + std::chrono::seconds(DEFAULT_TOKEN_LIFETIME_SECONDS);
	}

	//! The VM's error_description, App Service's message.
	static std::string Description(const HttpResponse &response) {
		const std::string description = JsonStringField(response.body, "error_description");
		return description.empty() ? JsonStringField(response.body, "message") : description;
	}

	//! The status, and the endpoint's own words when it has any.
	static std::string Refusal(const HttpResponse &response) {
		std::string text = "HTTP " + std::to_string(response.status);
		if (response.status >= 300 && response.status < 400) {
			text += ", a redirect, which is not followed";
		}
		const std::string description = ForMessage(Description(response));
		return description.empty() ? text : text + ": " + description;
	}

	TokenOutcome Refused(const ManagedIdentityEndpoint &endpoint, const std::string &whose,
						 const HttpResponse &response) const {
		if (!OnVm(endpoint)) {
			return OnArc(endpoint)
					   ? TokenOutcome::Failed(whose + Refusal(response) +
											  (response.status == 401 ? "; the agent did not take its key" : ""))
					   : RefusedByApp(whose, response);
		}
		const bool not_found =
			response.status == 400 && JsonStringField(response.body, "error_description") == "Identity not found";
		if (id_key_.empty()) {
			// The same answer to a request that names an identity is a refusal: only the request tells them apart (M2).
			return not_found ? TokenOutcome::Unavailable(whose + "this machine has no managed identity (" +
														 Refusal(response) + ")")
							 : TokenOutcome::Failed(whose + Refusal(response));
		}
		return TokenOutcome::Failed(whose + Refusal(response) +
									(response.status == 400 ? "; it is probably not assigned to this machine" : ""));
	}

	TokenOutcome RefusedByApp(const std::string &whose, const HttpResponse &response) const {
		if (response.status == 403) {
			return TokenOutcome::Failed(whose + Refusal(response) + "; the endpoint did not take IDENTITY_HEADER");
		}
		// The answer to a request that names no identity where there is no system-assigned one, whether or not
		// there are user-assigned ones (M5).
		if (id_key_.empty() && response.status == 400 &&
			Description(response) == "Unable to load the proper Managed Identity.") {
			return TokenOutcome::Unavailable(
				whose +
				"this app has no system-assigned identity; a user-assigned one is named "
				"in a PROVIDER managed_identity secret by CLIENT_ID, OBJECT_ID or RESOURCE_ID (" +
				Refusal(response) + ")");
		}
		return TokenOutcome::Failed(
			whose + Refusal(response) +
			(!id_key_.empty() && response.status == 400 ? "; it is probably not assigned to this app" : ""));
	}

	//! Retry-After in seconds; its other form, a date, is not read.
	static int64_t RetryAfterMilliseconds(const HttpResponse &response) {
		const std::string &text = response.retry_after;
		if (text.empty() || text.size() > 6 || text.find_first_not_of("0123456789") != std::string::npos) {
			return 0;
		}
		return static_cast<int64_t>(std::stoi(text)) * 1000;
	}

	//! False when interrupted.
	static bool Wait(const SourceCall &call, std::chrono::milliseconds time) {
		const auto until = std::chrono::steady_clock::now() + time;
		while (true) {
			if (call.Interrupted()) {
				return false;
			}
			const auto now = std::chrono::steady_clock::now();
			if (now >= until) {
				return true;
			}
			std::this_thread::sleep_for(
				std::min<std::chrono::steady_clock::duration>(until - now, std::chrono::milliseconds(100)));
		}
	}

	//! A log that cannot be written fails no login.
	void Log(const std::string &message) const {
		try {
			if (log_) {
				log_(message);
			}
		} catch (...) {	 // NOLINT
		}
	}

	SourceMode mode_;
	std::string secret_name_;
	std::string id_key_;
	std::string id_value_;
	std::string hosts_;
	Environment environment_;
	TokenLog log_;
};

}  // namespace

std::unique_ptr<TokenSource> MakeManagedIdentitySource(const AzureSecretInfo &secret, SourceMode mode,
													   const Environment &environment, const TokenLog &log) {
	return std::unique_ptr<TokenSource>(new ManagedIdentitySource(secret, mode, environment, log));
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
