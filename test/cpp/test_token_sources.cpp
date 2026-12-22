// test/cpp/test_token_sources.cpp
// Spec 096 PR 0: the token sources behind TokenSource, the factory and the loop.
//
// No network, no Azure, no process environment: the env source is given a map,
// the cli source a stub command runner. The sources that reach Azure AD
// (service_principal, env with a full set, interactive when allowed) are only
// checked for which one the factory picks, not run.

#include <cassert>
#include <chrono>
#include <ctime>
#include <iostream>
#include <map>
#include <memory>
#include <string>

#include "azure/azure_token_source.hpp"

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
};

static CommandRunner StubRunner(const std::shared_ptr<StubRun> &stub) {
	return [stub](const std::string &, std::string &output, int &exit_code) {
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

static TokenRun RunOne(const AzureSecretInfo &secret, const Environment &environment, const CommandRunner &runner,
					   bool allow_interactive = true) {
	return RunTokenSources(MakeTokenSources(secret, environment, runner), allow_interactive);
}

//==============================================================================
// The factory: one entry, today's fixed priority for a chain
//==============================================================================

static std::string PickedStep(const AzureSecretInfo &secret) {
	auto sources = MakeTokenSources(secret, MapEnvironment({}), StubRunner(std::make_shared<StubRun>()));
	ASSERT_EQ(sources.size(), static_cast<size_t>(1));
	return sources[0]->Name();
}

static void test_factory_picks_today_s_source() {
	ASSERT_EQ(PickedStep(Secret("access_token")), std::string("access_token"));
	ASSERT_EQ(PickedStep(Secret("service_principal")), std::string("service_principal"));
	// env > cli > interactive, whatever the order written
	ASSERT_EQ(PickedStep(Secret("credential_chain", "interactive;cli;env")), std::string("env"));
	ASSERT_EQ(PickedStep(Secret("credential_chain", "interactive;cli")), std::string("cli"));
	ASSERT_EQ(PickedStep(Secret("credential_chain", "interactive")), std::string("interactive"));
	// no CHAIN: the default list holds env, which is the one run
	ASSERT_EQ(PickedStep(Secret("credential_chain", "")), std::string("env"));
	// an unknown item beside a known one is ignored, as today
	ASSERT_EQ(PickedStep(Secret("credential_chain", " bogus ; cli ")), std::string("cli"));
	std::cout << "  factory: today's source picked" << std::endl;
}

static void test_factory_refusals_keep_today_s_messages() {
	auto none = StubRunner(std::make_shared<StubRun>());
	auto run = RunOne(Secret("credential_chain", "managed_identity"), MapEnvironment({}), none);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.outcome.reason,
			  std::string("Unsupported credential chain: managed_identity. Supported: env, cli, interactive"));

	run = RunOne(Secret("managed_identity"), MapEnvironment({}), none);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_TRUE(Contains(run.outcome.reason, "Managed identity not yet implemented"));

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

	// exit 0 with ERROR in the output: refused, and the output is not in the message
	stub->output = "eyJhbGciOiJSUzI1NiJ9.eyJzdWIiOiJFUlJPUiJ9ERRORsecretpart";
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_TRUE(Contains(run.outcome.reason, "az exited 0 and its output contains ERROR"));
	ASSERT_TRUE(!Contains(run.outcome.reason, "secretpart"));
	ASSERT_TRUE(!Contains(run.outcome.reason, "eyJ"));

	stub->output = "  \n";
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_TRUE(Contains(run.outcome.reason, "printed nothing"));

	// not logged in: nothing to try (§ D6), today's message
	stub->exit_code = 1;
	stub->output = "ERROR: Please run 'az login' to setup account.";
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Unavailable);
	ASSERT_EQ(run.outcome.reason, std::string("Azure CLI credentials expired. Run 'az login' to refresh."));

	// another failure of az: its error is shown, as today
	stub->output = "ERROR: The resource is not found";
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.outcome.reason, std::string("Azure CLI error: ERROR: The resource is not found"));

	stub->started = false;
	run = RunOne(secret, MapEnvironment({}), runner);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.outcome.reason, std::string("Failed to execute az command"));
	std::cout << "  cli: token, ERROR output hidden, not logged in, az error" << std::endl;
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
	std::cout << "  interactive: refused from a pooled connection" << std::endl;
}

//==============================================================================
// The loop (§ D6): fall through on Unavailable only
//==============================================================================

class FixedSource : public TokenSource {
public:
	FixedSource(const char *name, TokenOutcome outcome, int *calls) : name_(name), outcome_(outcome), calls_(calls) {}
	const char *Name() const override {
		return name_;
	}
	TokenOutcome Acquire(const SourceCall &) override {
		(*calls_)++;
		return outcome_;
	}

private:
	const char *name_;
	TokenOutcome outcome_;
	int *calls_;
};

static void test_loop() {
	auto later = std::chrono::system_clock::now() + std::chrono::hours(1);
	int a = 0, b = 0, c = 0;

	TokenSourceList list;
	list.emplace_back(new FixedSource("a", TokenOutcome::Unavailable("a has nothing"), &a));
	list.emplace_back(new FixedSource("b", TokenOutcome::Token("tok", later), &b));
	list.emplace_back(new FixedSource("c", TokenOutcome::Token("other", later), &c));
	auto run = RunTokenSources(list, false);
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
	run = RunTokenSources(failing, false);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Failed);
	ASSERT_EQ(run.outcome.reason, std::string("a refused"));
	ASSERT_EQ(run.step, std::string("a"));
	ASSERT_EQ(b, 0);

	TokenSourceList unavailable;
	unavailable.emplace_back(new FixedSource("a", TokenOutcome::Unavailable("a has nothing"), &a));
	unavailable.emplace_back(new FixedSource("b", TokenOutcome::Unavailable("b has nothing"), &b));
	run = RunTokenSources(unavailable, false);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Unavailable);
	ASSERT_EQ(run.outcome.reason, std::string("b has nothing"));
	ASSERT_EQ(run.step, std::string("b"));

	TokenSourceList empty;
	run = RunTokenSources(empty, false);
	ASSERT_TRUE(run.outcome.kind == TokenOutcomeKind::Unavailable);
	ASSERT_EQ(run.step, std::string(""));
	std::cout << "  loop: token ends, failed ends, unavailable passes, none" << std::endl;
}

int main() {
	std::cout << "Spec 096 PR 0: token sources" << std::endl;
	test_factory_picks_today_s_source();
	test_factory_refusals_keep_today_s_messages();
	test_access_token();
	test_env_unavailable_and_failed();
	test_cli();
	test_interactive_refused_without_prompt();
	test_loop();
	std::cout << "ALL TOKEN SOURCE TESTS PASSED" << std::endl;
	return 0;
}
