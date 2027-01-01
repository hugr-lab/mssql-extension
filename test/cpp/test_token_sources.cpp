// test/cpp/test_token_sources.cpp
// Spec 096 PR 0: the token sources behind TokenSource, the factory and the loop.
//
// No network, no Azure, no process environment: the env source is given a map,
// the cli source a stub command runner. The sources that reach Azure AD
// (service_principal, env with a full set, interactive when allowed) are only
// checked for which one the factory picks, not run.

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <thread>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "azure/azure_device_code.hpp"
#include "azure/azure_http.hpp"
#include "azure/azure_token_source.hpp"
#include "azure/azure_workload_identity.hpp"

using namespace duckdb::mssql::azure;

#define ASSERT_TRUE(cond)                                                                    \
	do {                                                                                     \
		if (!(cond)) {                                                                       \
			std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << std::endl; \
			std::cerr << "  Condition is false: " #cond << std::endl;                        \
			assert(false);                                                                   \
			std::abort();                                                                    \
		}                                                                                    \
	} while (0)

#define ASSERT_EQ(actual, expected)                                                          \
	do {                                                                                     \
		if (!((actual) == (expected))) {                                                     \
			std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << std::endl; \
			std::cerr << "  Expected: " << (expected) << std::endl;                          \
			std::cerr << "  Actual:   " << (actual) << std::endl;                            \
			assert(false);                                                                   \
			std::abort();                                                                    \
		}                                                                                    \
	} while (0)

static bool Contains(const std::string &haystack, const std::string &needle) {
	return haystack.find(needle) != std::string::npos;
}

static std::string Base64UrlEncode(const std::string &input) {
	static const char *const CHARS = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
	std::string out;
	size_t i = 0;
	while (i + 2 < input.size()) {
		unsigned n = (static_cast<unsigned char>(input[i]) << 16) | (static_cast<unsigned char>(input[i + 1]) << 8) |
					 static_cast<unsigned char>(input[i + 2]);
		out += CHARS[(n >> 18) & 63];
		out += CHARS[(n >> 12) & 63];
		out += CHARS[(n >> 6) & 63];
		out += CHARS[n & 63];
		i += 3;
	}
	if (i + 1 == input.size()) {
		unsigned n = static_cast<unsigned char>(input[i]) << 16;
		out += CHARS[(n >> 18) & 63];
		out += CHARS[(n >> 12) & 63];
	} else if (i + 2 == input.size()) {
		unsigned n = (static_cast<unsigned char>(input[i]) << 16) | (static_cast<unsigned char>(input[i + 1]) << 8);
		out += CHARS[(n >> 18) & 63];
		out += CHARS[(n >> 12) & 63];
		out += CHARS[(n >> 6) & 63];
	}
	return out;
}

static std::string MakeJwt(int64_t exp) {
	std::string header = Base64UrlEncode("{\"alg\":\"RS256\",\"typ\":\"JWT\"}");
	std::string payload = Base64UrlEncode("{\"aud\":\"https://database.windows.net/\",\"exp\":" + std::to_string(exp) +
										  ",\"oid\":\"o\",\"tid\":\"t\"}");
	return header + "." + payload + ".sig";
}

static int64_t Now() {
	return static_cast<int64_t>(std::time(nullptr));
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

struct StubRun {
	bool started = true;
	std::string output;
	int exit_code = 0;
	int calls = 0;
	bool interruptible = false;
};

static CommandRunner StubRunner(const std::shared_ptr<StubRun> &stub) {
	return [stub](const std::string &, const std::function<bool()> &interrupted, std::string &output, int &exit_code) {
		stub->interruptible = static_cast<bool>(interrupted);
		stub->calls++;
		output = stub->output;
		exit_code = stub->exit_code;
		return stub->started;
	};
}

static AzureSecretInfo Secret(const std::string &provider, const std::string &chain = "") {
	AzureSecretInfo info;
	info.secret_name = "my_secret";
	info.provider = provider;
	info.chain = chain;
	return info;
}

static AcquireRequest Request(bool allow_interactive, std::chrono::milliseconds budget = std::chrono::seconds(30),
							  std::function<bool()> interrupted = nullptr) {
	AcquireRequest request;
	request.budget = budget;
	request.interrupted = interrupted;
	request.allow_interactive = allow_interactive;
	return request;
}

static TokenRun RunOne(const AzureSecretInfo &secret, const Environment &environment, const CommandRunner &runner,
					   bool allow_interactive = true) {
	return RunTokenSources(MakeTokenSources(secret, SourceMode::Choosing, environment, runner),
						   Request(allow_interactive));
}

//==============================================================================
// The factory: a plain provider's one entry, a chain's steps as written (PR 5, § D6)
//==============================================================================

static std::string Steps(const AzureSecretInfo &secret) {
	auto sources =
		MakeTokenSources(secret, SourceMode::Choosing, MapEnvironment({}), StubRunner(std::make_shared<StubRun>()));
	std::string steps;
	for (const auto &source : sources) {
		steps += (steps.empty() ? "" : ";") + std::string(source->Name());
	}
	return steps;
}

static std::string ChainRefusal(const std::string &chain) {
	std::vector<std::string> steps;
	std::string error;
	ASSERT_TRUE(!ParseChain(chain, steps, error));
	ASSERT_TRUE(steps.empty());
	// a list built all the same is the refusal alone
	auto run = RunOne(Secret("credential_chain", chain), MapEnvironment({}), StubRunner(std::make_shared<StubRun>()));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.outcome.reason, error);
	return error;
}

static void test_factory_lists_the_steps() {
	ASSERT_EQ(Steps(Secret("access_token")), std::string("access_token"));
	ASSERT_EQ(Steps(Secret("service_principal")), std::string("service_principal"));
	ASSERT_EQ(Steps(Secret("managed_identity")), std::string("managed_identity"));
	// the order written, blanks dropped, an empty item no item
	ASSERT_EQ(Steps(Secret("credential_chain", "interactive;cli;env")), std::string("interactive;cli;env"));
	ASSERT_EQ(Steps(Secret("credential_chain", " cli ;;\r\n \tenv;\n")), std::string("cli;env"));
	ASSERT_EQ(Steps(Secret("credential_chain", "workload_identity;managed_identity")),
			  std::string("workload_identity;managed_identity"));
	// no CHAIN and `default`, alone or in a list; a step has its first place
	ASSERT_EQ(Steps(Secret("credential_chain", "")), std::string("env;workload_identity;managed_identity;cli"));
	ASSERT_EQ(Steps(Secret("credential_chain", "default")), std::string("env;workload_identity;managed_identity;cli"));
	ASSERT_EQ(Steps(Secret("credential_chain", "cli;default;interactive")),
			  std::string("cli;env;workload_identity;managed_identity;interactive"));
	ASSERT_EQ(Steps(Secret("credential_chain", "cli;env;cli")), std::string("cli;env"));
	// a step no one knows, beside a known one too, and one in another case
	ASSERT_TRUE(Contains(ChainRefusal("cli;bogus"), "unknown step 'bogus' in CHAIN; the steps are env, "));
	ASSERT_TRUE(Contains(ChainRefusal("CLI"), "unknown step 'CLI'"));
	ASSERT_EQ(ChainRefusal(" ; "), std::string("CHAIN names no step"));
	std::cout << "  factory: a chain's steps as written, unknown ones refused" << std::endl;
}

static void test_chain_falls_through() {
	auto stub = std::make_shared<StubRun>();
	stub->output = MakeJwt(Now() + 3600);
	// env has no client secret (AZURE_CLIENT_ID alone is a host with a managed identity): the next step answers
	auto run = RunOne(Secret("credential_chain", "env;workload_identity;cli"),
					  MapEnvironment({{"AZURE_CLIENT_ID", "c"}}), StubRunner(stub));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Token);
	ASSERT_EQ(run.step, std::string("cli"));
	ASSERT_EQ(run.passed.size(), static_cast<size_t>(2));
	ASSERT_EQ(run.passed[0].step, std::string("env"));
	ASSERT_EQ(run.passed[1].reason, std::string("AZURE_FEDERATED_TOKEN_FILE is not set"));

	// the order is the one written: cli first, env not asked
	run =
		RunOne(Secret("credential_chain", "cli;env"), MapEnvironment({{"AZURE_CLIENT_SECRET", "s"}}), StubRunner(stub));
	ASSERT_EQ(run.step, std::string("cli"));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Token);

	// a step that failed ends the chain: a client secret without its tenant, a pod's token file
	const int calls = stub->calls;
	run =
		RunOne(Secret("credential_chain", "env;cli"), MapEnvironment({{"AZURE_CLIENT_SECRET", "s"}}), StubRunner(stub));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_TRUE(Contains(run.outcome.reason, "the credential chain ended at step 'env':\n  env: "));
	// so does a pod whose federated token cannot be exchanged, whichever step meets it first
	const std::string pod = "AZURE_FEDERATED_TOKEN_FILE";
	run = RunOne(Secret("credential_chain", ""), MapEnvironment({{pod, "/f"}}), StubRunner(stub));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.step, std::string("env"));
	ASSERT_TRUE(Contains(run.outcome.reason, "AZURE_TENANT_ID and AZURE_CLIENT_ID are not"));
	run = RunOne(Secret("credential_chain", "workload_identity;cli"), MapEnvironment({{pod, "/f"}}), StubRunner(stub));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.step, std::string("workload_identity"));
	run = RunOne(Secret("credential_chain", "managed_identity;cli"), MapEnvironment({{pod, "/f"}}), StubRunner(stub));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_TRUE(Contains(run.outcome.reason, "CHAIN 'workload_identity'"));
	// a client secret wins over the token file under env: the error is the secret's form's
	run = RunOne(Secret("credential_chain", "env"), MapEnvironment({{pod, "/f"}, {"AZURE_CLIENT_SECRET", "s"}}),
				 StubRunner(stub));
	ASSERT_TRUE(Contains(run.outcome.reason, "all three are required"));
	ASSERT_EQ(stub->calls, calls);

	// a login that lapsed is a refusal of Azure AD's (M9): no sign-in after it
	stub->output =
		"ERROR: AADSTS700082: The refresh token has expired. Interactive authentication is needed. "
		"Please run:\naz login --tenant t";
	stub->exit_code = 1;
	run = RunOne(Secret("credential_chain", "cli;interactive"), MapEnvironment({}), StubRunner(stub), true);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.step, std::string("cli"));

	// nothing found: every step with its reason, a line each
	stub->output = "ERROR: Please run 'az login' to setup account.";
	stub->exit_code = 1;
	run = RunOne(Secret("credential_chain", "env;cli"), MapEnvironment({}), StubRunner(stub));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Unavailable);
	ASSERT_TRUE(Contains(run.outcome.reason, "no step of the credential chain could give a token:\n  env: "));
	ASSERT_TRUE(Contains(run.outcome.reason, "\n  cli: Azure CLI is not logged in"));
	std::cout << "  chain: as written; unavailable passes, failed ends, every step named" << std::endl;
}

static void test_factory_refusals_keep_today_s_messages() {
	auto none = StubRunner(std::make_shared<StubRun>());
	// variables that cannot be used: refused by name, nothing asked (test_managed_identity.cpp has the rest)
	auto run = RunOne(Secret("managed_identity"),
					  MapEnvironment({{"IDENTITY_SERVER_THUMBPRINT", "t"},
									  {"IDENTITY_ENDPOINT", "https://localhost:2377/x"},
									  {"IDENTITY_HEADER", "h"}}),
					  none);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.step, std::string("managed_identity"));
	ASSERT_TRUE(Contains(run.outcome.reason, "IDENTITY_SERVER_THUMBPRINT is not usable"));

	run = RunOne(Secret("something_else"), MapEnvironment({}), none);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.outcome.reason, std::string("Unknown provider: something_else"));
	std::cout << "  factory: refusals keep today's messages" << std::endl;
}

//==============================================================================
// access_token
//==============================================================================

static void test_access_token() {
	auto none = StubRunner(std::make_shared<StubRun>());
	AzureSecretInfo secret = Secret("access_token");

	int64_t exp = Now() + 7200;
	secret.access_token = MakeJwt(exp);
	auto run = RunOne(secret, MapEnvironment({}), none);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Token);
	ASSERT_EQ(run.outcome.access_token, secret.access_token);
	ASSERT_EQ(std::chrono::system_clock::to_time_t(run.outcome.expires_at), static_cast<time_t>(exp));
	ASSERT_EQ(run.step, std::string("access_token"));

	secret.access_token = MakeJwt(Now() - 60);
	run = RunOne(secret, MapEnvironment({}), none);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_TRUE(Contains(run.outcome.reason, "Azure AD access token in secret 'my_secret' expired at"));
	ASSERT_TRUE(Contains(run.outcome.reason, "DETACH and ATTACH with a new one"));

	// not a JWT: handed out with the fabricated hour, as today
	secret.access_token = "opaque-token";
	run = RunOne(secret, MapEnvironment({}), none);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Token);
	ASSERT_EQ(run.outcome.access_token, std::string("opaque-token"));
	std::cout << "  access_token: valid, expired, not a JWT" << std::endl;
}

//==============================================================================
// env: read from the Environment it is given, never getenv
//==============================================================================

static void test_env_unavailable_and_failed() {
	auto none = StubRunner(std::make_shared<StubRun>());
	AzureSecretInfo secret = Secret("credential_chain", "env");

	auto run = RunOne(secret, MapEnvironment({}), none);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Unavailable);
	ASSERT_EQ(run.outcome.reason, std::string("Environment variables AZURE_TENANT_ID, AZURE_CLIENT_ID, and "
											  "AZURE_CLIENT_SECRET are not set. Required for credential_chain with "
											  "'env' provider."));
	ASSERT_EQ(run.step, std::string("env"));

	// a user-assigned identity's host: AZURE_CLIENT_ID alone is not a client secret (§ D6)
	run = RunOne(secret, MapEnvironment({{"AZURE_CLIENT_ID", "c"}}), none);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Unavailable);
	ASSERT_EQ(run.outcome.reason, std::string("Environment variables AZURE_TENANT_ID and AZURE_CLIENT_SECRET not set. "
											  "AZURE_CLIENT_ID is set but all three are required for "
											  "credential_chain with 'env' provider."));

	// a client secret with the tenant missing: tried, failed
	run = RunOne(secret, MapEnvironment({{"AZURE_CLIENT_ID", "c"}, {"AZURE_CLIENT_SECRET", "s"}}), none);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.outcome.reason, std::string("Environment variable AZURE_TENANT_ID not set. AZURE_CLIENT_ID and "
											  "AZURE_CLIENT_SECRET are set but all three are required for "
											  "credential_chain with 'env' provider."));

	// an empty value counts as not set, as today
	run =
		RunOne(secret,
			   MapEnvironment({{"AZURE_TENANT_ID", ""}, {"AZURE_CLIENT_ID", "c"}, {"AZURE_CLIENT_SECRET", "s"}}), none);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_TRUE(Contains(run.outcome.reason, "Environment variable AZURE_TENANT_ID not set."));
	std::cout << "  env: unavailable and failed, today's messages" << std::endl;
}

//==============================================================================
// cli: never puts az's output in a failure when az exited 0
//==============================================================================

static void test_cli() {
	AzureSecretInfo secret = Secret("credential_chain", "cli");
	auto stub = std::make_shared<StubRun>();
	auto runner = StubRunner(stub);

	int64_t exp = Now() + 3000;
	stub->output = MakeJwt(exp) + "\n";
	auto run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Token);
	ASSERT_EQ(run.outcome.access_token, MakeJwt(exp));
	ASSERT_EQ(run.step, std::string("cli"));
	ASSERT_EQ(stub->calls, 1);

	// a token may spell ERROR: it is a token all the same
	stub->output = MakeJwt(exp) + "ERROR\n";
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Token);
	ASSERT_EQ(run.outcome.access_token, MakeJwt(exp) + "ERROR");

	// stderr beside the token, before it or after it, is no part of it
	stub->output = "WARNING: a new version of az is available\r\n" + MakeJwt(exp) + "\r\nsys:1: ResourceWarning\n";
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Token);
	ASSERT_EQ(run.outcome.access_token, MakeJwt(exp));

	// text glued to its end is cut off; of two tokens the last is az's answer
	stub->output = MakeJwt(exp - 100) + "\n" + MakeJwt(exp) + ":1: ResourceWarning\n";
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Token);
	ASSERT_EQ(run.outcome.access_token, MakeJwt(exp));
	stub->output = MakeJwt(exp);

	// an unknown exit status is not a failure of az: its token is used
	stub->exit_code = EXIT_CODE_UNKNOWN;
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Token);
	ASSERT_EQ(run.outcome.access_token, MakeJwt(exp));

	// what may be a token is in no message, whatever the exit code
	for (int exit_code : {0, 1, 127, EXIT_CODE_UNKNOWN}) {
		stub->exit_code = exit_code;
		stub->output = "az login eyJhbGciOiJSUzI1NiJ9.eyJzdWIiOiJFUlJPUiJ9ERRORsecretpart";
		run = RunOne(secret, MapEnvironment({}), runner);
		ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
		ASSERT_TRUE(Contains(run.outcome.reason, "no usable token in az's output"));
		ASSERT_TRUE(!Contains(run.outcome.reason, "secretpart"));
		ASSERT_TRUE(!Contains(run.outcome.reason, "eyJ"));
	}
	stub->exit_code = 1;
	stub->output = MakeJwt(exp);
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_TRUE(!Contains(run.outcome.reason, "eyJ"));

	// az exited 0, or may have, and gave no token: the output is not shown
	for (int exit_code : {EXIT_CODE_UNKNOWN, 0}) {
		stub->exit_code = exit_code;
		stub->output = "opaque-secret";
		run = RunOne(secret, MapEnvironment({}), runner);
		ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
		ASSERT_TRUE(!Contains(run.outcome.reason, "opaque-secret"));
	}

	stub->output = "  \n";
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_TRUE(Contains(run.outcome.reason, "printed nothing"));

	// not logged in: nothing to try (§ D6), today's message
	stub->exit_code = 1;
	stub->output = "ERROR: Please run 'az login' to setup account.";
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Unavailable);
	ASSERT_EQ(run.outcome.reason, std::string("Azure CLI is not logged in. Run 'az login'."));

	// the same when the exit status is not known
	stub->exit_code = EXIT_CODE_UNKNOWN;
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Unavailable);
	stub->exit_code = 1;

	// logged in and refused by Azure AD (M9): az's text names `az login` here too, and it is no reason
	// to try another identity
	stub->output =
		"ERROR: AADSTS500011: The resource principal named x was not found in the tenant.\n"
		"Run the command below to authenticate interactively:\naz logout\naz login --tenant t --scope s";
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.outcome.reason, "Azure CLI error: " + stub->output);

	// az is not installed: nothing to try
	stub->exit_code = 127;
	stub->output = "sh: az: command not found";
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Unavailable);
	ASSERT_TRUE(Contains(run.outcome.reason, "Azure CLI not found"));
	stub->exit_code = EXIT_CODE_UNKNOWN;
	for (const char *text : {"sh: az: command not found", "sh: 1: az: not found"}) {
		stub->output = text;
		run = RunOne(secret, MapEnvironment({}), runner);
		ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Unavailable);
	}
	stub->exit_code = 1;
	stub->output = "'az' is not recognized as an internal or external command,\r\noperable program or batch file.";
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Unavailable);

	// another failure of az: its error is shown, as today
	stub->output = "ERROR: The resource is not found";
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.outcome.reason, std::string("Azure CLI error: ERROR: The resource is not found"));

	// az stopped at the runner's limit, or by the caller: what it printed is neither used nor shown (§ D1)
	stub->output = MakeJwt(exp);
	stub->exit_code = EXIT_CODE_TIMED_OUT;
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_TRUE(Contains(run.outcome.reason, "Azure CLI did not finish within 60 s and was stopped"));
	ASSERT_TRUE(!Contains(run.outcome.reason, "eyJ"));
	ASSERT_TRUE(!stub->interruptible);
	stub->exit_code = EXIT_CODE_INTERRUPTED;
	run = RunTokenSources(MakeTokenSources(secret, SourceMode::Choosing, MapEnvironment({}), runner),
						  Request(true, std::chrono::seconds(30), []() { return false; }));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.outcome.reason, std::string("interrupted"));
	ASSERT_TRUE(stub->interruptible);

	stub->started = false;
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.outcome.reason, std::string("Failed to execute az command"));
	std::cout << "  cli: token, token never shown, not logged in, refused, not installed, az error" << std::endl;
}

//==============================================================================
// interactive: refused where no one can answer a prompt
//==============================================================================

static void test_interactive_refused_without_prompt() {
	auto run = RunOne(Secret("credential_chain", "interactive"), MapEnvironment({}),
					  StubRunner(std::make_shared<StubRun>()), /*allow_interactive=*/false);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.outcome.reason, std::string("Azure AD token for secret 'my_secret' has expired and its credential "
											  "chain needs interactive authentication, which cannot run from a "
											  "pooled connection; DETACH and ATTACH to authenticate again"));
	ASSERT_EQ(run.step, std::string("interactive"));
	// a catalog replaces this tail with mssql_azure_renew_token (PR 1c): it must stay the constant
	const std::string tail = INTERACTIVE_POOL_REFUSAL_TAIL;
	ASSERT_TRUE(run.outcome.reason.size() > tail.size() &&
				run.outcome.reason.compare(run.outcome.reason.size() - tail.size(), tail.size(), tail) == 0);
	std::cout << "  interactive: refused from a pooled connection" << std::endl;
}

//==============================================================================
// The loop (§ D6): fall through on Unavailable only
//==============================================================================

class FixedSource : public TokenSource {
public:
	FixedSource(const char *name, TokenOutcome outcome, int *calls, bool outside_budget = false)
		: name_(name), outcome_(outcome), calls_(calls), outside_budget_(outside_budget) {}
	const char *Name() const override {
		return name_;
	}
	bool OutsideBudget() const override {
		return outside_budget_;
	}
	TokenOutcome Acquire(const SourceCall &) override {
		(*calls_)++;
		return outcome_;
	}

private:
	const char *name_;
	TokenOutcome outcome_;
	int *calls_;
	bool outside_budget_;
};

static void test_loop() {
	auto later = std::chrono::system_clock::now() + std::chrono::hours(1);
	int a = 0, b = 0, c = 0;

	TokenSourceList list;
	list.emplace_back(new FixedSource("a", TokenOutcome::Unavailable("a has nothing"), &a));
	list.emplace_back(new FixedSource("b", TokenOutcome::Token("tok", later), &b));
	list.emplace_back(new FixedSource("c", TokenOutcome::Token("other", later), &c));
	auto run = RunTokenSources(list, Request(false));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Token);
	ASSERT_EQ(run.outcome.access_token, std::string("tok"));
	ASSERT_EQ(run.step, std::string("b"));
	ASSERT_EQ(a, 1);
	ASSERT_EQ(b, 1);
	ASSERT_EQ(c, 0);

	a = b = c = 0;
	TokenSourceList failing;
	failing.emplace_back(new FixedSource("a", TokenOutcome::Failed("a refused"), &a));
	failing.emplace_back(new FixedSource("b", TokenOutcome::Token("tok", later), &b));
	run = RunTokenSources(failing, Request(false));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.outcome.reason, std::string("the credential chain ended at step 'a':\n  a: a refused"));
	ASSERT_EQ(run.step, std::string("a"));
	ASSERT_EQ(b, 0);

	TokenSourceList unavailable;
	unavailable.emplace_back(new FixedSource("a", TokenOutcome::Unavailable("a has nothing"), &a));
	unavailable.emplace_back(new FixedSource("b", TokenOutcome::Unavailable("b has nothing"), &b));
	run = RunTokenSources(unavailable, Request(false));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Unavailable);
	ASSERT_EQ(
		run.outcome.reason,
		std::string("no step of the credential chain could give a token:\n  a: a has nothing\n  b: b has nothing"));
	ASSERT_EQ(run.step, std::string("b"));

	TokenSourceList empty;
	run = RunTokenSources(empty, Request(false));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Unavailable);
	ASSERT_EQ(run.step, std::string(""));
	std::cout << "  loop: token ends, failed ends, unavailable passes, none" << std::endl;
}

//! § D5: what makes the exchange's request impossible, each by name. The request itself is test_azure_http's.
static void test_federated_request() {
#ifdef _WIN32
	const std::string path = "mssql_federated.tmp";
#else
	char path_template[] = "/tmp/mssql_federated_XXXXXX";
	const int created = mkstemp(path_template);
	ASSERT_TRUE(created >= 0);
	close(created);
	const std::string path = path_template;
#endif
	const auto build = [&path](const std::map<std::string, std::string> &more, FederatedTokenRequest &request) {
		std::map<std::string, std::string> variables = {
			{"AZURE_FEDERATED_TOKEN_FILE", path}, {"AZURE_CLIENT_ID", "c"}, {"AZURE_TENANT_ID", "t"}};
		for (const auto &variable : more) {
			variables[variable.first] = variable.second;
		}
		std::string error;
		const bool built = BuildFederatedTokenRequest(MapEnvironment(variables), "", request, error);
		ASSERT_EQ(built, error.empty());
		return error;
	};
	FederatedTokenRequest request;
	std::ofstream(path) << " token\r\n";
	ASSERT_EQ(build({}, request), std::string());
	ASSERT_EQ(request.host, std::string("login.microsoftonline.com"));
	ASSERT_EQ(request.path, std::string("/t/oauth2/v2.0/token"));
	ASSERT_EQ(request.params["client_assertion"], std::string("token"));

	const std::string host = "AZURE_AUTHORITY_HOST";
	for (const char *good : {"https://login.microsoftonline.com/", "https://login.microsoftonline.com",
							 "https://login.microsoftonline.com:443/"}) {
		ASSERT_EQ(build({{host, good}}, request), std::string());
		ASSERT_EQ(request.host, std::string("login.microsoftonline.com"));
	}
	ASSERT_EQ(build({{host, "https://127.0.0.1:8443"}}, request), std::string());
	ASSERT_EQ(request.host, std::string("127.0.0.1:8443"));
	// the token goes to Azure AD alone, before the file is read
	for (const char *other :
		 {"https://login.microsoftonline.us/", "https://a.example", "https://login.microsoftonline.com.a.example/",
		  "https://login.microsoftonline.com:8443/", "https://127.0.0.1.a.example:8443/"}) {
		request.params.clear();
		ASSERT_TRUE(Contains(build({{host, other}}, request), "only login.microsoftonline.com"));
		ASSERT_TRUE(request.params.empty());
	}
	for (const char *bad :
		 {"http://a.example/", "a.example", "https://a.example/x", "https://a.example/?q", "https://u@a.example/",
		  "https://a.example:0/", "https://[::1]/", "https:///", "https://a.example//"}) {
		ASSERT_TRUE(Contains(build({{host, bad}}, request), "AZURE_AUTHORITY_HOST is not usable"));
	}
	ASSERT_TRUE(Contains(build({{"AZURE_TENANT_ID", ""}}, request), "AZURE_TENANT_ID is not"));
	ASSERT_TRUE(Contains(build({{"AZURE_CLIENT_ID", ""}}, request), "AZURE_CLIENT_ID is not"));
	for (const char *bad : {"t/../x", ".."}) {
		ASSERT_TRUE(Contains(build({{"AZURE_TENANT_ID", bad}}, request), "neither an id nor a domain name"));
	}

	std::ofstream(path) << std::string(FEDERATED_TOKEN_MAX_BYTES, 'x');
	ASSERT_EQ(build({}, request), std::string());
	std::ofstream(path) << std::string(FEDERATED_TOKEN_MAX_BYTES + 1, 'x');
	ASSERT_TRUE(Contains(build({}, request), "larger than 16 KiB"));
	std::ofstream(path) << " \n";
	ASSERT_TRUE(Contains(build({}, request), "is empty"));
	std::remove(path.c_str());
	ASSERT_TRUE(Contains(build({}, request), "cannot be opened: "));
#ifndef _WIN32
	ASSERT_TRUE(Contains(build({{"AZURE_FEDERATED_TOKEN_FILE", "/tmp"}}, request), "is not a file"));
#endif
	std::cout << "  workload identity: the request, and what makes it impossible" << std::endl;
}

//! A sign-in reached by passing others over is announced before the prompt; one that comes first, or may not prompt, is
//! not.
static void test_sign_in_announced() {
	auto later = std::chrono::system_clock::now() + std::chrono::hours(1);
	int a = 0, b = 0;
	std::vector<std::string> log;
	int prompts_at_log = -1;
	const TokenLog write = [&](const std::string &message) {
		log.push_back(message);
		prompts_at_log = b;
	};
	auto list = [&]() {
		TokenSourceList sources;
		sources.emplace_back(new FixedSource("cli", TokenOutcome::Unavailable("not logged in"), &a));
		sources.emplace_back(new FixedSource("interactive", TokenOutcome::Token("tok", later), &b, true));
		return sources;
	};
	ASSERT_EQ(RunTokenSources(list(), Request(true), write).step, std::string("interactive"));
	ASSERT_EQ(log.size(), static_cast<size_t>(1));
	ASSERT_TRUE(Contains(log[0], "goes on to an interactive sign-in; cli: not logged in"));
	ASSERT_EQ(prompts_at_log, 0);
	RunTokenSources(list(), Request(false), write);
	TokenSourceList alone;
	alone.emplace_back(new FixedSource("interactive", TokenOutcome::Token("tok", later), &b, true));
	RunTokenSources(alone, Request(true), write);
	ASSERT_EQ(log.size(), static_cast<size_t>(1));
	// a log that throws fails no login
	ASSERT_TRUE(RunTokenSources(list(), Request(true), [](const std::string &) { throw 1; }).outcome.kind ==
				TokenOutcomeKind::Token);
	std::cout << "  chain: a sign-in reached by fall-through is announced first" << std::endl;
}

//==============================================================================
// PR 1a (§ D1): the budget, the loop's clock, the interrupt
//==============================================================================

static void test_budget_normalised_and_floored() {
	ASSERT_EQ(TokenBudget(0).count(), 30000);
	ASSERT_EQ(TokenBudget(-5).count(), 30000);
	ASSERT_EQ(TokenBudget(3).count(), 10000);
	ASSERT_EQ(TokenBudget(10).count(), 10000);
	ASSERT_EQ(TokenBudget(45).count(), 45000);
	std::cout << "  budget: 0 is 30 s, never below 10 s" << std::endl;
}

//! Records the call it was given and answers as told.
class ClockSource : public TokenSource {
public:
	ClockSource(const char *name, bool outside, TokenOutcome outcome, std::chrono::milliseconds sleep = {})
		: name_(name), outside_(outside), outcome_(outcome), sleep_(sleep) {}
	const char *Name() const override {
		return name_;
	}
	bool OutsideBudget() const override {
		return outside_;
	}
	TokenOutcome Acquire(const SourceCall &call) override {
		calls++;
		deadline = call.deadline;
		allow_interactive = call.allow_interactive;
		called_at = std::chrono::steady_clock::now();
		if (sleep_.count() > 0) {
			std::this_thread::sleep_for(sleep_);
		}
		return outcome_;
	}
	int calls = 0;
	bool allow_interactive = false;
	std::chrono::steady_clock::time_point deadline;
	std::chrono::steady_clock::time_point called_at;

private:
	const char *name_;
	bool outside_;
	TokenOutcome outcome_;
	std::chrono::milliseconds sleep_;
};

static void test_one_deadline_for_every_step() {
	auto later = std::chrono::system_clock::now() + std::chrono::hours(1);
	auto *a = new ClockSource("a", false, TokenOutcome::Unavailable("none"));
	auto *b = new ClockSource("b", false, TokenOutcome::Token("tok", later));
	TokenSourceList list;
	list.emplace_back(a);
	list.emplace_back(b);
	auto before = std::chrono::steady_clock::now();
	auto run = RunTokenSources(list, Request(true, std::chrono::seconds(20)));
	auto after = std::chrono::steady_clock::now();
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Token);
	// both steps share the one deadline: now + the budget when the loop started
	ASSERT_TRUE(a->deadline == b->deadline);
	ASSERT_TRUE(a->deadline >= before + std::chrono::seconds(20));
	ASSERT_TRUE(a->deadline <= after + std::chrono::seconds(20));
	ASSERT_TRUE(a->allow_interactive);
	std::cout << "  loop: one deadline shared by a chain's steps" << std::endl;
}

static void test_no_time_left_fails_by_name() {
	auto later = std::chrono::system_clock::now() + std::chrono::hours(1);
	auto *slow = new ClockSource("slow", false, TokenOutcome::Unavailable("none"), std::chrono::milliseconds(30));
	auto *next = new ClockSource("next", false, TokenOutcome::Token("tok", later));
	TokenSourceList list;
	list.emplace_back(slow);
	list.emplace_back(next);
	auto run = RunTokenSources(list, Request(false, std::chrono::milliseconds(10)));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.step, std::string("next"));
	ASSERT_TRUE(Contains(run.outcome.reason, "next: no time left of the token's"));
	ASSERT_EQ(next->calls, 0);
	std::cout << "  loop: a step with no time left fails by name, not called" << std::endl;
}

static void test_outside_budget() {
	auto later = std::chrono::system_clock::now() + std::chrono::hours(1);
	// a cli that outlasts the budget: called with no deadline, its token taken
	auto *cli = new ClockSource("cli", true, TokenOutcome::Token("late", later), std::chrono::milliseconds(30));
	TokenSourceList one;
	one.emplace_back(cli);
	auto run = RunTokenSources(one, Request(false, std::chrono::milliseconds(10)));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Token);
	ASSERT_EQ(run.outcome.access_token, std::string("late"));
	ASSERT_TRUE(cli->deadline == std::chrono::steady_clock::time_point::max());

	// the step after it gets the whole budget anew, not a remainder
	auto *slow_cli =
		new ClockSource("cli", true, TokenOutcome::Unavailable("not logged in"), std::chrono::milliseconds(30));
	auto *after = new ClockSource("after", false, TokenOutcome::Token("tok", later));
	TokenSourceList two;
	two.emplace_back(slow_cli);
	two.emplace_back(after);
	run = RunTokenSources(two, Request(false, std::chrono::milliseconds(20)));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Token);
	ASSERT_EQ(run.step, std::string("after"));
	// a fresh budget counts from the end of the cli step (which slept 30 ms), not from the run's start
	ASSERT_TRUE(after->deadline >= slow_cli->called_at + std::chrono::milliseconds(30) + std::chrono::milliseconds(20));
	std::cout << "  loop: cli / interactive outside the budget; a fresh budget after them" << std::endl;
}

static void test_interrupt_between_steps() {
	auto later = std::chrono::system_clock::now() + std::chrono::hours(1);
	int asked = 0;
	auto *a = new ClockSource("a", false, TokenOutcome::Unavailable("none"));
	auto *b = new ClockSource("b", false, TokenOutcome::Token("tok", later));
	TokenSourceList list;
	list.emplace_back(a);
	list.emplace_back(b);
	auto run = RunTokenSources(list, Request(true, std::chrono::seconds(30), [&asked]() {
								   asked++;
								   return true;
							   }));
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.outcome.reason, std::string("the credential chain ended at step 'b':\n  a: none\n  b: interrupted"));
	ASSERT_EQ(a->calls, 1);	 // the first step is reached as it always was
	ASSERT_EQ(b->calls, 0);
	ASSERT_EQ(asked, 1);
	std::cout << "  loop: interrupted between steps" << std::endl;
}

static void test_http_post_deadline_passed() {
	std::map<std::string, std::string> params;
	params["k"] = "v";
	// a deadline already passed: nothing is dialled (no network needed)
	auto response = HttpPost("login.microsoftonline.invalid", "/x", params,
							 std::chrono::steady_clock::now() - std::chrono::seconds(1));
	ASSERT_EQ(response.status, 0);
	ASSERT_EQ(response.error, std::string("the deadline passed before the request was sent"));
	std::cout << "  http: a passed deadline sends nothing" << std::endl;
}

//! The sources that ask Azure AD hand the loop's deadline to the request.
static void test_sources_pass_the_deadline() {
	auto none = StubRunner(std::make_shared<StubRun>());
	SourceCall call;
	call.deadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
	call.allow_interactive = false;

	AzureSecretInfo principal = Secret("service_principal");
	principal.tenant_id = "t";
	principal.client_id = "c";
	principal.client_secret = "s";
	auto environment =
		MapEnvironment({{"AZURE_TENANT_ID", "t"}, {"AZURE_CLIENT_ID", "c"}, {"AZURE_CLIENT_SECRET", "s"}});
	for (const auto &secret : {principal, Secret("credential_chain", "env")}) {
		auto sources = MakeTokenSources(secret, SourceMode::Choosing, environment, none);
		auto outcome = sources[0]->Acquire(call);
		ASSERT_TRUE(outcome.kind == TokenOutcomeKind::Failed);
		ASSERT_TRUE(Contains(outcome.reason, "the deadline passed before the request was sent"));
	}
	std::cout << "  service_principal, env: the request gets the call's deadline" << std::endl;
}

static void test_device_code_poll_interrupted() {
	int asked = 0;
	// the interrupt is asked before the poll's request, so nothing is sent (no network)
	auto result = PollForToken("t", "c", "code", 1, 60, [&asked]() {
		asked++;
		return true;
	});
	ASSERT_TRUE(!result.success);
	ASSERT_EQ(result.error_message, std::string("Device code sign-in interrupted"));
	ASSERT_EQ(asked, 1);
	std::cout << "  interactive: the device code's poll asks the interrupt first" << std::endl;
}

int main() {
	std::cout << "Spec 096 PR 0 / 1a: token sources" << std::endl;
	test_factory_lists_the_steps();
	test_chain_falls_through();
	test_federated_request();
	test_sign_in_announced();
	test_factory_refusals_keep_today_s_messages();
	test_access_token();
	test_env_unavailable_and_failed();
	test_cli();
	test_interactive_refused_without_prompt();
	test_loop();
	test_budget_normalised_and_floored();
	test_one_deadline_for_every_step();
	test_no_time_left_fails_by_name();
	test_outside_budget();
	test_interrupt_between_steps();
	test_http_post_deadline_passed();
	test_sources_pass_the_deadline();
	test_device_code_poll_interrupted();
	std::cout << "ALL TOKEN SOURCE TESTS PASSED" << std::endl;
	return 0;
}
