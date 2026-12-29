//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_token_source.cpp
//
// Spec 096 § D0: today's five token sources behind TokenSource, the factory
// and the loop. Their behaviour is AcquireToken's before PR 0, moved, but for
// `cli`, whose reading of az's answer was put right.
//===----------------------------------------------------------------------===//

#include "azure/azure_token_source.hpp"
#include "azure/azure_device_code.hpp"
#include "azure/azure_http.hpp"
#include "azure/azure_token.hpp"
#include "azure/jwt_parser.hpp"

#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <sstream>

// Windows compatibility for popen/pclose
#ifdef _WIN32
#define popen _popen
#define pclose _pclose
#else
#include <sys/wait.h>
#endif

namespace duckdb {
namespace mssql {
namespace azure {

//===----------------------------------------------------------------------===//
// TokenOutcome, Environment, CommandRunner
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
	return environment;
}

//! What pclose() returned as CommandRunner's exit code.
static int ExitCodeOf(int status) {
	if (status == -1) {
		// The child's status could not be collected: a host that ignores SIGCHLD
		// or reaps every child itself leaves pclose() with ECHILD. az may have succeeded.
		return EXIT_CODE_UNKNOWN;
	}
#ifdef _WIN32
	return status;
#else
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
}

CommandRunner ProcessCommandRunner() {
	return [](const std::string &command, std::string &output, int &exit_code) {
		FILE *pipe = popen(command.c_str(), "r");
		if (!pipe) {
			return false;
		}
		std::array<char, 4096> buffer;
		output.clear();
		while (true) {
			// fread, not fgets: it says how much it read before a signal cut it short
			errno = 0;
			const size_t count = fread(buffer.data(), 1, buffer.size(), pipe);
			const bool interrupted = ferror(pipe) && errno == EINTR;
			output.append(buffer.data(), count);
			if (interrupted) {
				clearerr(pipe);
			} else if (count < buffer.size()) {
				break;
			}
		}
		exit_code = ExitCodeOf(pclose(pipe));
		return true;
	};
}

//===----------------------------------------------------------------------===//
// JSON helpers for the token endpoint's answer (Azure AD's known fields)
//===----------------------------------------------------------------------===//

static std::string ParseJsonString(const std::string &json, const std::string &key) {
	std::string search_key = "\"" + key + "\"";
	auto key_pos = json.find(search_key);
	if (key_pos == std::string::npos) {
		return "";
	}
	auto colon_pos = json.find(':', key_pos + search_key.length());
	if (colon_pos == std::string::npos) {
		return "";
	}
	auto value_start = json.find('"', colon_pos);
	if (value_start == std::string::npos) {
		return "";
	}
	auto value_end = json.find('"', value_start + 1);
	if (value_end == std::string::npos) {
		return "";
	}
	return json.substr(value_start + 1, value_end - value_start - 1);
}

static int ParseJsonInt(const std::string &json, const std::string &key) {
	std::string search_key = "\"" + key + "\"";
	auto key_pos = json.find(search_key);
	if (key_pos == std::string::npos) {
		return 0;
	}
	auto colon_pos = json.find(':', key_pos + search_key.length());
	if (colon_pos == std::string::npos) {
		return 0;
	}
	auto value_start = colon_pos + 1;
	while (value_start < json.length() && (json[value_start] == ' ' || json[value_start] == '\t')) {
		value_start++;
	}
	int value = 0;
	while (value_start < json.length() && isdigit(static_cast<unsigned char>(json[value_start]))) {
		value = value * 10 + (json[value_start] - '0');
		value_start++;
	}
	return value;
}

static TokenOutcome FromTokenResult(const TokenResult &result) {
	if (result.success) {
		return TokenOutcome::Token(result.access_token, result.expires_at);
	}
	return TokenOutcome::Failed(result.error_message);
}

//===----------------------------------------------------------------------===//
// The client-credentials request, shared by service_principal and env
//===----------------------------------------------------------------------===//

static TokenOutcome RequestClientCredentials(const std::string &tenant_id, const std::string &client_id,
											 const std::string &client_secret,
											 std::chrono::steady_clock::time_point deadline) {
	std::string path = "/" + tenant_id + "/oauth2/v2.0/token";

	std::map<std::string, std::string> params;
	params["grant_type"] = "client_credentials";
	params["client_id"] = client_id;
	params["client_secret"] = client_secret;
	params["scope"] = AZURE_SQL_SCOPE;

	auto response = HttpPost(AZURE_AD_BASE_URL, path, params, deadline);
	if (!response.error.empty()) {
		return TokenOutcome::Failed("HTTP request failed: " + response.error);
	}
	if (response.status != 200) {
		std::string error_desc = ParseJsonString(response.body, "error_description");
		if (!error_desc.empty()) {
			return TokenOutcome::Failed("Azure AD error: " + error_desc);
		}
		return TokenOutcome::Failed("HTTP error " + std::to_string(response.status));
	}

	std::string access_token = ParseJsonString(response.body, "access_token");
	if (access_token.empty()) {
		return TokenOutcome::Failed("No access token in response");
	}
	int expires_in = ParseJsonInt(response.body, "expires_in");
	if (expires_in == 0) {
		expires_in = static_cast<int>(DEFAULT_TOKEN_LIFETIME_SECONDS);
	}
	return TokenOutcome::Token(access_token, std::chrono::system_clock::now() + std::chrono::seconds(expires_in));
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
//! AZURE_CLIENT_SECRET, a client secret only. With no client secret set the
//! step had nothing to try (§ D6); with one set and another variable missing
//! it failed. The message is today's either way.
class EnvSource : public TokenSource {
public:
	explicit EnvSource(const Environment &environment) : environment_(environment) {}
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
	Environment environment_;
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
	//! `az` is a child process read through popen, which cannot be cut off
	//! portably; a token it returns late is a good token (§ D1).
	bool OutsideBudget() const override {
		return true;
	}
	TokenOutcome Acquire(const SourceCall &) override {
		// az uses --resource (not --scope) and does not want the /.default suffix
		const std::string command =
			"az account get-access-token --resource https://database.windows.net "
			"--query accessToken -o tsv 2>&1";
		std::string result;
		int exit_code = 0;
		if (!run_command_ || !run_command_(command, result, exit_code)) {
			return TokenOutcome::Failed("Failed to execute az command");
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
		if (not_found) {
			return TokenOutcome::Unavailable(
				"Azure CLI not found: install it, or add az to the PATH of this process (" + result + ")");
		}
		if (Has(result, "az login") && !Has(result, "AADSTS")) {
			return TokenOutcome::Unavailable("Azure CLI credentials expired. Run 'az login' to refresh.");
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
										"authentication, which cannot run from a pooled connection; DETACH "
										"and ATTACH to authenticate again");
		}
		return FromTokenResult(AcquireInteractiveToken(secret_, call.interrupted));
	}

private:
	AzureSecretInfo secret_;
};

//! A secret no source serves yet: its refusal, every time.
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

static std::vector<std::string> ParseChain(const std::string &chain) {
	std::vector<std::string> items;
	if (chain.empty()) {
		// Today's default: of these only `env` is ever run (§ Problem).
		items.push_back("cli");
		items.push_back("env");
		items.push_back("managed_identity");
		return items;
	}
	std::istringstream ss(chain);
	std::string item;
	while (std::getline(ss, item, ';')) {
		size_t start = item.find_first_not_of(" \t");
		size_t end = item.find_last_not_of(" \t");
		if (start != std::string::npos) {
			items.push_back(item.substr(start, end - start + 1));
		}
	}
	return items;
}

static bool ChainHas(const std::vector<std::string> &items, const char *step) {
	for (const auto &item : items) {
		if (item == step) {
			return true;
		}
	}
	return false;
}

TokenSourceList MakeTokenSources(const AzureSecretInfo &secret, const Environment &environment,
								 const CommandRunner &run_command) {
	TokenSourceList sources;
	if (secret.provider == "access_token") {
		sources.emplace_back(new AccessTokenSource(secret.secret_name, secret.access_token));
	} else if (secret.provider == "service_principal") {
		sources.emplace_back(new ServicePrincipalSource(secret));
	} else if (secret.provider == "credential_chain") {
		// Today's fixed priority, whatever the order written: env > cli > interactive.
		auto items = ParseChain(secret.chain);
		if (ChainHas(items, "env")) {
			sources.emplace_back(new EnvSource(environment));
		} else if (ChainHas(items, "cli")) {
			sources.emplace_back(new CliSource(run_command));
		} else if (ChainHas(items, "interactive")) {
			sources.emplace_back(new InteractiveSource(secret));
		} else {
			sources.emplace_back(new RefusalSource("credential_chain", "Unsupported credential chain: " + secret.chain +
																		   ". Supported: env, cli, interactive"));
		}
	} else if (secret.provider == "managed_identity") {
		sources.emplace_back(new RefusalSource("managed_identity",
											   "Managed identity not yet implemented. Use service_principal or "
											   "credential_chain with cli/interactive."));
	} else {
		sources.emplace_back(new RefusalSource("unknown", "Unknown provider: " + secret.provider));
	}
	return sources;
}

TokenSourceList MakeTokenSources(const AzureSecretInfo &secret) {
	return MakeTokenSources(secret, Environment::Process(), ProcessCommandRunner());
}

TokenRun RunTokenSources(const TokenSourceList &sources, const AcquireRequest &request) {
	TokenRun run;
	run.outcome = TokenOutcome::Unavailable("no token source");
	auto deadline = std::chrono::steady_clock::now() + request.budget;
	const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(request.budget).count();
	bool first = true;
	for (const auto &source : sources) {
		run.step = source->Name();
		// The interrupt is asked between a chain's steps; the first step is
		// reached as it always was.
		if (!first && request.interrupted && request.interrupted()) {
			run.outcome = TokenOutcome::Failed(std::string(source->Name()) + ": interrupted");
			break;
		}
		first = false;
		SourceCall call;
		call.interrupted = request.interrupted;
		call.allow_interactive = request.allow_interactive;
		if (source->OutsideBudget()) {
			call.deadline = std::chrono::steady_clock::time_point::max();
			run.outcome = source->Acquire(call);
			// A fresh budget for the steps after it, not the remainder (§ D1).
			deadline = std::chrono::steady_clock::now() + request.budget;
		} else {
			if (std::chrono::steady_clock::now() >= deadline) {
				run.outcome = TokenOutcome::Failed(std::string(source->Name()) + ": no time left of the token's " +
												   std::to_string(seconds) + " s budget");
				break;
			}
			call.deadline = deadline;
			run.outcome = source->Acquire(call);
		}
		if (run.outcome.kind != TokenOutcomeKind::Unavailable) {
			break;
		}
	}
	return run;
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
