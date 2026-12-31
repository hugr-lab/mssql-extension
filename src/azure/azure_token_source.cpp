//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_token_source.cpp
//
// Spec 096 § D0: the token sources behind TokenSource, the factory and the
// loop; § D6: a credential_chain in the order written.
//===----------------------------------------------------------------------===//

#include "azure/azure_token_source.hpp"
#include "azure/azure_arc.hpp"
#include "azure/azure_device_code.hpp"
#include "azure/azure_http.hpp"
#include "azure/azure_json.hpp"
#include "azure/azure_managed_identity.hpp"
#include "azure/azure_token.hpp"
#include "azure/azure_workload_identity.hpp"
#include "azure/jwt_parser.hpp"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <sstream>

namespace duckdb {
namespace mssql {
namespace azure {

//===----------------------------------------------------------------------===//
// TokenOutcome, Environment
//===----------------------------------------------------------------------===//

TokenOutcome TokenOutcome::Token(const std::string &token, std::chrono::system_clock::time_point expires_at) {
	TokenOutcome outcome;
	outcome.kind = TokenOutcomeKind::Token;
	outcome.access_token = token;
	outcome.expires_at = expires_at;
	return outcome;
}

TokenOutcome TokenOutcome::Unavailable(const std::string &reason) {
	TokenOutcome outcome;
	outcome.kind = TokenOutcomeKind::Unavailable;
	outcome.reason = reason;
	return outcome;
}

TokenOutcome TokenOutcome::Failed(const std::string &reason) {
	TokenOutcome outcome;
	outcome.kind = TokenOutcomeKind::Failed;
	outcome.reason = reason;
	return outcome;
}

std::chrono::milliseconds TokenBudget(int setting_seconds) {
	int seconds = setting_seconds > 0 ? setting_seconds : TOKEN_BUDGET_DEFAULT_SECONDS;
	if (seconds < TOKEN_BUDGET_FLOOR_SECONDS) {
		seconds = TOKEN_BUDGET_FLOOR_SECONDS;
	}
	return std::chrono::milliseconds(static_cast<int64_t>(seconds) * 1000);
}

bool SourceCall::Interrupted() const {
	return interrupted && interrupted();
}

bool Environment::Get(const std::string &name, std::string &value) const {
	return lookup && lookup(name, value);
}

Environment Environment::Process() {
	Environment environment;
	environment.lookup = [](const std::string &name, std::string &value) {
		const char *found = std::getenv(name.c_str());
		if (!found) {
			return false;
		}
		value = found;
		return true;
	};
	environment.arc_key_directory = ArcKeyDirectory();
	environment.arc_agent_program = ArcAgentProgram();
	return environment;
}

static TokenOutcome FromTokenResult(const TokenResult &result) {
	if (result.success) {
		return TokenOutcome::Token(result.access_token, result.expires_at);
	}
	return TokenOutcome::Failed(result.error_message);
}

//===----------------------------------------------------------------------===//
// The client-credentials request: service_principal's and env's, with a client secret, and the federated token's
//===----------------------------------------------------------------------===//

static TokenOutcome RequestToken(const std::string &host, const std::string &path,
								 const std::map<std::string, std::string> &params,
								 std::chrono::steady_clock::time_point deadline) {
	auto response = HttpPost(host, path, params, deadline);
	if (!response.error.empty()) {
		return TokenOutcome::Failed("HTTP request failed: " + response.error);
	}
	if (response.status != 200) {
		std::string error_desc = JsonStringField(response.body, "error_description");
		if (!error_desc.empty()) {
			return TokenOutcome::Failed("Azure AD error: " + error_desc);
		}
		return TokenOutcome::Failed("HTTP error " + std::to_string(response.status));
	}

	std::string access_token = JsonStringField(response.body, "access_token");
	if (access_token.empty()) {
		return TokenOutcome::Failed("No access token in response");
	}
	int64_t expires_in = JsonIntField(response.body, "expires_in");
	if (expires_in == 0) {
		expires_in = DEFAULT_TOKEN_LIFETIME_SECONDS;
	}
	return TokenOutcome::Token(access_token, std::chrono::system_clock::now() + std::chrono::seconds(expires_in));
}

static TokenOutcome RequestClientCredentials(const std::string &tenant_id, const std::string &client_id,
											 const std::string &client_secret,
											 std::chrono::steady_clock::time_point deadline) {
	std::map<std::string, std::string> params;
	params["grant_type"] = "client_credentials";
	params["client_id"] = client_id;
	params["client_secret"] = client_secret;
	params["scope"] = AZURE_SQL_SCOPE;
	return RequestToken(AZURE_AD_BASE_URL, "/" + tenant_id + "/oauth2/v2.0/token", params, deadline);
}

//! A log that cannot be written fails no login.
static void WriteLog(const TokenLog &log, const std::string &message) {
	try {
		if (log) {
			log(message);
		}
	} catch (...) {	 // NOLINT: see above
	}
}

//! § D5: the pod's federated token for one of the identity it is federated with. The `workload_identity` step's
//! request, and `env`'s where no client secret is set.
static TokenOutcome RequestFederatedToken(const Environment &environment, const AzureSecretInfo &secret,
										  const TokenLog &log, std::chrono::steady_clock::time_point deadline) {
	FederatedTokenRequest request;
	std::string error;
	if (!BuildFederatedTokenRequest(environment, secret.tenant_id, request, error)) {
		return TokenOutcome::Failed("Workload identity: " + error);
	}
	WriteLog(log, "Azure AD token for secret '" + secret.secret_name +
					  "': exchanging the pod's federated token at https://" + request.host + request.path +
					  " for client id " + request.params["client_id"]);
	TokenOutcome outcome = RequestToken(request.host, request.path, request.params, deadline);
	if (outcome.kind == TokenOutcomeKind::Token) {
		return outcome;
	}
	// The signature alone, too: an answer may repeat the token's end.
	const std::string &assertion = request.params["client_assertion"];
	const size_t dot = assertion.rfind('.');
	const std::string signature = dot == std::string::npos ? assertion : assertion.substr(dot + 1);
	if (outcome.reason.find(assertion) != std::string::npos ||
		(signature.size() >= 16 && outcome.reason.find(signature) != std::string::npos)) {
		return TokenOutcome::Failed("Workload identity: refused (not shown: the answer holds the federated token)");
	}
	const std::string hint = FederatedRefusalHint(environment, outcome.reason);
	return TokenOutcome::Failed("Workload identity: " + outcome.reason + (hint.empty() ? "" : " (" + hint + ")"));
}

//===----------------------------------------------------------------------===//
// The sources
//===----------------------------------------------------------------------===//

namespace {

//! PROVIDER service_principal: the client-credentials flow.
class ServicePrincipalSource : public TokenSource {
public:
	explicit ServicePrincipalSource(const AzureSecretInfo &secret) : secret_(secret) {}
	const char *Name() const override {
		return "service_principal";
	}
	TokenOutcome Acquire(const SourceCall &call) override {
		return RequestClientCredentials(secret_.tenant_id, secret_.client_id, secret_.client_secret, call.deadline);
	}

private:
	AzureSecretInfo secret_;
};

//! PROVIDER access_token: the given token, refused here once its own `exp` has
//! passed. Azure SQL does not answer an expired FEDAUTH token with an error, it
//! drops the connection (spec 073 F7), so this is the one place that can say
//! why, before a socket is opened.
class AccessTokenSource : public TokenSource {
public:
	AccessTokenSource(const std::string &secret_name, const std::string &token)
		: secret_name_(secret_name), token_(token) {}
	const char *Name() const override {
		return "access_token";
	}
	TokenOutcome Acquire(const SourceCall &) override {
		auto expires_at = std::chrono::system_clock::now() + std::chrono::seconds(DEFAULT_TOKEN_LIFETIME_SECONDS);
		JwtClaims claims = ParseJwtClaims(token_);
		if (claims.valid && claims.exp > 0) {
			if (IsTokenExpired(claims.exp, /*margin_seconds=*/0)) {
				return TokenOutcome::Failed("Azure AD access token in secret '" + secret_name_ + "' expired at " +
											FormatTimestamp(claims.exp) +
											"; a fixed token cannot be refreshed -- DETACH and ATTACH with a new one");
			}
			expires_at = std::chrono::system_clock::from_time_t(static_cast<time_t>(claims.exp));
		}
		return TokenOutcome::Token(token_, expires_at);
	}

private:
	std::string secret_name_;
	std::string token_;
};

//! The chain's `env` step: AZURE_TENANT_ID / AZURE_CLIENT_ID /
//! AZURE_CLIENT_SECRET, or, with no client secret, a pod's federated token
//! (§ D5). With neither set the step had nothing to try (§ D6); with a client
//! secret set and another variable missing it failed.
class EnvSource : public TokenSource {
public:
	EnvSource(const AzureSecretInfo &secret, const Environment &environment, const TokenLog &log)
		: secret_(secret), environment_(environment), log_(log) {}
	const char *Name() const override {
		return "env";
	}
	TokenOutcome Acquire(const SourceCall &call) override {
		static const char *const NAMES[] = {"AZURE_TENANT_ID", "AZURE_CLIENT_ID", "AZURE_CLIENT_SECRET"};
		std::string values[3];
		std::vector<std::string> set_vars;
		std::vector<std::string> missing_vars;
		for (int i = 0; i < 3; i++) {
			if (environment_.Get(NAMES[i], values[i]) && !values[i].empty()) {
				set_vars.push_back(NAMES[i]);
			} else {
				missing_vars.push_back(NAMES[i]);
			}
		}
		if (values[2].empty() && HasFederatedToken(environment_)) {
			return RequestFederatedToken(environment_, secret_, log_, call.deadline);
		}
		if (!missing_vars.empty()) {
			std::string error_msg;
			if (set_vars.empty()) {
				error_msg =
					"Environment variables AZURE_TENANT_ID, AZURE_CLIENT_ID, and AZURE_CLIENT_SECRET "
					"are not set. Required for credential_chain with 'env' provider.";
			} else {
				std::string set_str, missing_str;
				for (size_t i = 0; i < set_vars.size(); i++) {
					if (i > 0) {
						set_str += " and ";
					}
					set_str += set_vars[i];
				}
				for (size_t i = 0; i < missing_vars.size(); i++) {
					if (i > 0) {
						missing_str += " and ";
					}
					missing_str += missing_vars[i];
				}
				error_msg = "Environment variable" + std::string(missing_vars.size() > 1 ? "s " : " ") + missing_str +
							" not set. " + set_str + " " + (set_vars.size() > 1 ? "are" : "is") +
							" set but all three are required for credential_chain with 'env' provider.";
			}
			if (values[2].empty()) {
				return TokenOutcome::Unavailable(error_msg);
			}
			return TokenOutcome::Failed(error_msg);
		}
		return RequestClientCredentials(values[0], values[1], values[2], call.deadline);
	}

private:
	AzureSecretInfo secret_;
	Environment environment_;
	TokenLog log_;
};

//! The token in `az`'s output, empty when there is none: the last word that
//! reads as a JWT. The output holds stderr too, so a warning of az's or of
//! Python's may stand beside the token.
static std::string FindJwt(const std::string &output) {
	std::istringstream words(output);
	std::string word;
	std::string found;
	while (words >> word) {
		// base64url and the two dots: whatever is glued on behind is not the token's
		word =
			word.substr(0, word.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_."));
		if (word.compare(0, 3, "eyJ") == 0 && ParseJwtClaims(word).valid) {
			found = word;
		}
	}
	return found;
}

//! The chain's `cli` step: `az account get-access-token`. A failure's message
//! never carries what may be a token: nothing of the output when `az` exited 0,
//! nor when a JWT's beginning is anywhere in it, nor when the exit status is not
//! known and the output does not read as an error. Which refusal it is (§ D6) was
//! measured in M9: the exit code is 1 both for "not logged in" and for an
//! account Azure AD refused, and both texts name `az login`; AADSTS, the code of
//! a refusal, tells them apart.
class CliSource : public TokenSource {
public:
	explicit CliSource(const CommandRunner &run_command) : run_command_(run_command) {}
	const char *Name() const override {
		return "cli";
	}
	//! `az` can take seconds, and a token it returns late is a good token: it has the runner's own limit (§ D1).
	bool OutsideBudget() const override {
		return true;
	}
	TokenOutcome Acquire(const SourceCall &call) override {
		// az uses --resource (not --scope) and does not want the /.default suffix
		const std::string command =
			"az account get-access-token --resource https://database.windows.net "
			"--query accessToken -o tsv 2>&1";
		std::string result;
		int exit_code = 0;
		if (!run_command_ || !run_command_(command, call.interrupted, result, exit_code)) {
			return TokenOutcome::Failed("Failed to execute az command");
		}
		if (exit_code == EXIT_CODE_INTERRUPTED) {
			return TokenOutcome::Failed("interrupted");
		}
		if (exit_code == EXIT_CODE_TIMED_OUT) {
			// What it printed is not shown, nor used: it may hold a part of a token.
			return TokenOutcome::Failed(
				"Azure CLI did not finish within " + std::to_string(COMMAND_LIMIT_SECONDS) +
				" s and was stopped; to see what it waits for, run: az account get-access-token --resource "
				"https://database.windows.net --query expiresOn");
		}

		const std::string token = FindJwt(result);
		if (!token.empty() && (exit_code == 0 || exit_code == EXIT_CODE_UNKNOWN)) {
			// Assume 1 hour expiry (AcquireToken reads the JWT's exp)
			return TokenOutcome::Token(
				token, std::chrono::system_clock::now() + std::chrono::seconds(DEFAULT_TOKEN_LIFETIME_SECONDS));
		}

		size_t start = result.find_first_not_of(" \t\n\r");
		if (start == std::string::npos) {
			return TokenOutcome::Failed("Failed to get token from Azure CLI: az printed nothing (" +
										DescribeExit(exit_code) + ")");
		}
		result = result.substr(start, result.find_last_not_of(" \t\n\r") - start + 1);
		const bool not_found = exit_code == 127 || Has(result, "'az' is not recognized") ||
							   Has(result, "az: command not found") || Has(result, "az: not found");
		const bool reads_as_error =
			not_found || Has(result, "ERROR:") || Has(result, "AADSTS") || Has(result, "az login");
		if (exit_code == 0 || Has(result, "eyJ") || (exit_code == EXIT_CODE_UNKNOWN && !reads_as_error)) {
			return TokenOutcome::Failed("Failed to get token from Azure CLI: no usable token in az's output (" +
										DescribeExit(exit_code) + "; not shown: it may hold a token)");
		}

		// az failed, and what it printed is its error, not a token.
		if (not_found || (!reads_as_error && AzureCliIsMissing(run_command_, exit_code, call.interrupted))) {
			return TokenOutcome::Unavailable(
				"Azure CLI not found: install it, or add az to the PATH of this process (" + result + ")");
		}
		if (Has(result, "az login") && !Has(result, "AADSTS")) {
			return TokenOutcome::Unavailable("Azure CLI is not logged in. Run 'az login'.");
		}
		return TokenOutcome::Failed("Azure CLI error: " + result);
	}

private:
	static bool Has(const std::string &text, const char *part) {
		return text.find(part) != std::string::npos;
	}
	static std::string DescribeExit(int exit_code) {
		return exit_code == EXIT_CODE_UNKNOWN ? "its exit status is not known" : "exit " + std::to_string(exit_code);
	}

	CommandRunner run_command_;
};

//! The chain's `interactive` step: the device code flow, refused from a call
//! that may not prompt (a pooled connection on a worker thread, mid-query).
class InteractiveSource : public TokenSource {
public:
	explicit InteractiveSource(const AzureSecretInfo &secret) : secret_(secret) {}
	const char *Name() const override {
		return "interactive";
	}
	//! A person signs in: bounded by the device code's own expires_in, and
	//! interruptible between polls (§ D1).
	bool OutsideBudget() const override {
		return true;
	}
	TokenOutcome Acquire(const SourceCall &call) override {
		if (!call.allow_interactive) {
			return TokenOutcome::Failed("Azure AD token for secret '" + secret_.secret_name +
										"' has expired and its credential chain needs interactive "
										"authentication, which cannot run from a pooled connection" +
										std::string(INTERACTIVE_POOL_REFUSAL_TAIL));
		}
		return FromTokenResult(AcquireInteractiveToken(secret_, call.interrupted));
	}

private:
	AzureSecretInfo secret_;
};

//! The chain's `workload_identity` step (§ D5): nothing to try where the platform set no token file.
class WorkloadIdentitySource : public TokenSource {
public:
	WorkloadIdentitySource(const AzureSecretInfo &secret, const Environment &environment, const TokenLog &log)
		: secret_(secret), environment_(environment), log_(log) {}
	const char *Name() const override {
		return "workload_identity";
	}
	TokenOutcome Acquire(const SourceCall &call) override {
		if (!HasFederatedToken(environment_)) {
			return TokenOutcome::Unavailable("AZURE_FEDERATED_TOKEN_FILE is not set");
		}
		return RequestFederatedToken(environment_, secret_, log_, call.deadline);
	}

private:
	AzureSecretInfo secret_;
	Environment environment_;
	TokenLog log_;
};

//! A secret no source serves: its refusal, every time.
class RefusalSource : public TokenSource {
public:
	RefusalSource(const char *name, const std::string &reason) : name_(name), reason_(reason) {}
	const char *Name() const override {
		return name_;
	}
	TokenOutcome Acquire(const SourceCall &) override {
		return TokenOutcome::Failed(reason_);
	}

private:
	const char *name_;
	std::string reason_;
};

}  // namespace

//===----------------------------------------------------------------------===//
// The factory and the loop
//===----------------------------------------------------------------------===//

static bool HasStep(const std::vector<std::string> &steps, const std::string &step) {
	return std::find(steps.begin(), steps.end(), step) != steps.end();
}

static void AddStep(std::vector<std::string> &steps, const std::string &step) {
	if (!HasStep(steps, step)) {
		steps.push_back(step);
	}
}

bool ParseChain(const std::string &chain, std::vector<std::string> &steps, std::string &error) {
	static const std::vector<std::string> KNOWN = {"env", "workload_identity", "managed_identity", "cli",
												   "interactive"};
	steps.clear();
	// An empty CHAIN is no CHAIN; duckdb-azure's own default is `default` too.
	std::istringstream items(chain.empty() ? "default" : chain);
	std::string item;
	while (std::getline(items, item, ';')) {
		const size_t start = item.find_first_not_of(" \t\r\n");
		if (start == std::string::npos) {
			continue;
		}
		item = item.substr(start, item.find_last_not_of(" \t\r\n") - start + 1);
		if (item == "default") {
			for (const char *step : {"env", "workload_identity", "managed_identity", "cli"}) {
				AddStep(steps, step);
			}
		} else if (HasStep(KNOWN, item)) {
			AddStep(steps, item);
		} else {
			steps.clear();
			error = "unknown step '" + item +
					"' in CHAIN; the steps are env, workload_identity, managed_identity, cli, interactive and default "
					"(env;workload_identity;managed_identity;cli)";
			return false;
		}
	}
	if (steps.empty()) {
		error = "CHAIN names no step";
		return false;
	}
	return true;
}

TokenSourceList MakeTokenSources(const AzureSecretInfo &secret, SourceMode mode, const Environment &environment,
								 const CommandRunner &run_command, const TokenLog &log) {
	TokenSourceList sources;
	if (secret.provider == "access_token") {
		sources.emplace_back(new AccessTokenSource(secret.secret_name, secret.access_token));
	} else if (secret.provider == "service_principal") {
		sources.emplace_back(new ServicePrincipalSource(secret));
	} else if (secret.provider == "credential_chain") {
		std::vector<std::string> steps;
		std::string error;
		if (!ParseChain(secret.chain, steps, error)) {
			sources.emplace_back(new RefusalSource("credential_chain", error));
		}
		for (const auto &step : steps) {
			// The last step, a chain's only one too, is no choice: nothing would follow a probe cut short.
			const SourceMode step_mode = step == steps.back() ? SourceMode::Outright : mode;
			if (step == "env") {
				sources.emplace_back(new EnvSource(secret, environment, log));
			} else if (step == "workload_identity") {
				sources.emplace_back(new WorkloadIdentitySource(secret, environment, log));
			} else if (step == "managed_identity") {
				sources.emplace_back(MakeManagedIdentitySource(secret, step_mode, environment, log));
			} else if (step == "cli") {
				sources.emplace_back(new CliSource(run_command));
			} else {
				sources.emplace_back(new InteractiveSource(secret));
			}
		}
	} else if (secret.provider == "managed_identity") {
		sources.emplace_back(MakeManagedIdentitySource(secret, SourceMode::Outright, environment, log));
	} else {
		sources.emplace_back(new RefusalSource("unknown", "Unknown provider: " + secret.provider));
	}
	return sources;
}

TokenSourceList MakeTokenSources(const AzureSecretInfo &secret, SourceMode mode, const TokenLog &log) {
	return MakeTokenSources(secret, mode, Environment::Process(), ProcessCommandRunner(), log);
}

//! For a list of several steps: each step that was run with its own reason, a line each, the last one's last.
static void NameEveryStep(TokenRun &run, bool found_nothing) {
	std::string text = found_nothing ? "no step of the credential chain could give a token:"
									 : "the credential chain ended at step '" + run.step + "':";
	for (const auto &passed : run.passed) {
		text += "\n  " + passed.step + ": " + passed.reason;
	}
	if (!found_nothing) {
		text += "\n  " + run.step + ": " + run.outcome.reason;
	}
	run.outcome.reason = text;
}

//! § D6: a job found waiting at a device code says how it got there.
static void AnnounceSignIn(const TokenRun &run, const TokenLog &log) {
	std::string text = "Azure AD: the credential chain goes on to an interactive sign-in";
	for (const auto &passed : run.passed) {
		text += "; " + passed.step + ": " + passed.reason;
	}
	WriteLog(log, text);
}

TokenRun RunTokenSources(const TokenSourceList &sources, const AcquireRequest &request, const TokenLog &log) {
	TokenRun run;
	run.outcome = TokenOutcome::Unavailable("no token source");
	auto deadline = std::chrono::steady_clock::now() + request.budget;
	const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(request.budget).count();
	for (const auto &source : sources) {
		run.step = source->Name();
		// The interrupt is asked between a chain's steps; the first step is
		// reached as it always was.
		if (!run.passed.empty() && request.interrupted && request.interrupted()) {
			run.outcome = TokenOutcome::Failed("interrupted");
			break;
		}
		SourceCall call;
		call.interrupted = request.interrupted;
		call.allow_interactive = request.allow_interactive;
		if (source->OutsideBudget()) {
			if (log && !run.passed.empty() && request.allow_interactive && run.step == "interactive") {
				AnnounceSignIn(run, log);
			}
			call.deadline = std::chrono::steady_clock::time_point::max();
			run.outcome = source->Acquire(call);
			// A fresh budget for the steps after it, not the remainder (§ D1).
			deadline = std::chrono::steady_clock::now() + request.budget;
		} else {
			if (std::chrono::steady_clock::now() >= deadline) {
				run.outcome =
					TokenOutcome::Failed((sources.size() > 1 ? "" : run.step + ": ") + "no time left of the token's " +
										 std::to_string(seconds) + " s budget");
				break;
			}
			call.deadline = deadline;
			run.outcome = source->Acquire(call);
		}
		if (run.outcome.kind != TokenOutcomeKind::Unavailable) {
			break;
		}
		run.passed.push_back({run.step, run.outcome.reason});
	}
	if (sources.size() > 1 && run.outcome.kind != TokenOutcomeKind::Token) {
		NameEveryStep(run, run.outcome.kind == TokenOutcomeKind::Unavailable);
	}
	return run;
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
