//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_token_source.hpp
//
// Spec 096 § D0: every way of getting an Azure AD token is a TokenSource. One
// factory builds the list for a secret, one loop runs it. PR 0 moves today's
// five sources here with their behaviour kept, but for how `cli` reads az's
// answer: the chain's fixed priority (its list holds the one step today's
// dispatch picks). A catalog runs them through its CatalogToken (PR 1b), which
// holds the token; AcquireToken holds none.
//===----------------------------------------------------------------------===//

#pragma once

#include "azure/azure_secret_reader.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace azure {

//! What a source answers. `Unavailable`: it had nothing to try. `Failed`: it
//! tried and got no token. A chain falls through on `Unavailable` only (§ D6).
enum class TokenOutcomeKind { Token, Unavailable, Failed };

struct TokenOutcome {
	TokenOutcomeKind kind;
	std::string access_token;						   // Token
	std::chrono::system_clock::time_point expires_at;  // Token
	std::string reason;								   // Unavailable, Failed

	static TokenOutcome Token(const std::string &token, std::chrono::system_clock::time_point expires_at);
	static TokenOutcome Unavailable(const std::string &reason);
	static TokenOutcome Failed(const std::string &reason);
};

//! The token's budget (§ D1): the setting it comes from normalised as the login
//! normalises it -- 0 or less is the 30 s default -- and never below 10 s, so a
//! timeout lowered for a slow dial to SQL Server does not starve Azure AD.
constexpr int TOKEN_BUDGET_DEFAULT_SECONDS = 30;
constexpr int TOKEN_BUDGET_FLOOR_SECONDS = 10;
std::chrono::milliseconds TokenBudget(int setting_seconds);

//! What a caller asks for.
struct AcquireRequest {
	std::chrono::milliseconds budget;	//! normalised: TokenBudget
	std::function<bool()> interrupted;	//! may be empty (a pool refill has none)
	bool allow_interactive;
};

//! What one source is given for one call. Built by the loop, never by a caller:
//! a source given the budget would start its own clock, and a chain of N steps
//! could take N budgets.
struct SourceCall {
	std::chrono::steady_clock::time_point deadline;	 //! the loop's clock
	std::function<bool()> interrupted;				 //! may be empty
	bool allow_interactive;

	bool Interrupted() const;
};

class TokenSource {
public:
	virtual ~TokenSource() = default;
	//! The step's name: "env", "cli", "service_principal", ...
	virtual const char *Name() const = 0;
	//! True for `cli` and `interactive` (§ D1): called with a deadline that never
	//! comes, whatever it returns is taken, and the steps after it get the whole
	//! budget anew.
	virtual bool OutsideBudget() const {
		return false;
	}
	virtual TokenOutcome Acquire(const SourceCall &call) = 0;
};

using TokenSourceList = std::vector<std::unique_ptr<TokenSource>>;

//! A source never calls getenv: it is given this. The tests pass a map.
struct Environment {
	//! The variable's value, or false when it is not set.
	std::function<bool(const std::string &name, std::string &value)> lookup;

	bool Get(const std::string &name, std::string &value) const;
	//! The process's own environment.
	static Environment Process();
};

//! The command ran, and how it ended could not be learnt (the host process
//! ignores SIGCHLD, or collects its children itself): not a failure of the command.
static constexpr int EXIT_CODE_UNKNOWN = -1;

//! Runs a command through the shell: its stdout in `output` (stderr too when the
//! command redirects it there), and in `exit_code` the code it exited with (not
//! a wait status), 128 + the signal that ended it, or EXIT_CODE_UNKNOWN. False
//! when the shell could not be started; a command the shell does not find is
//! started, and exits 127 on POSIX. The `cli` source's seam: production runs `popen`.
using CommandRunner = std::function<bool(const std::string &command, std::string &output, int &exit_code)>;
CommandRunner ProcessCommandRunner();

//! Where a source says at INFO what it chose (§ D2, § D3); never a token or a
//! header's value. May be empty.
using TokenLog = std::function<void(const std::string &message)>;

//! How the interactive step's refusal from a pooled connection ends; a catalog
//! replaces it with the way back, mssql_azure_renew_token (spec 096 § D0c).
constexpr const char *INTERACTIVE_POOL_REFUSAL_TAIL = "; DETACH and ATTACH to authenticate again";

//! A CHAIN string's items, trimmed; no CHAIN is today's default list.
std::vector<std::string> ParseChain(const std::string &chain);

//! The ordered list for a secret. A plain provider gives one entry; a
//! `credential_chain` gives the one step today's fixed priority picks
//! (env, then cli, then interactive) until the chain runs as written (PR 5).
TokenSourceList MakeTokenSources(const AzureSecretInfo &secret, const Environment &environment,
								 const CommandRunner &run_command, const TokenLog &log = nullptr);
//! The same with the process's environment and `popen`.
TokenSourceList MakeTokenSources(const AzureSecretInfo &secret, const TokenLog &log = nullptr);

struct TokenRun {
	TokenOutcome outcome;
	//! The step that gave the outcome; empty for an empty list.
	std::string step;
};

//! Runs the list in order (§ D6): a token or a `Failed` step ends it, an
//! `Unavailable` one passes to the next; when every step is unavailable the
//! last one's answer is the run's. Keeps the clock (§ D1): one deadline, now
//! plus the budget, for every step; a step with none left, or a run
//! interrupted between steps, is `Failed` by name. Reads and writes no cache.
TokenRun RunTokenSources(const TokenSourceList &sources, const AcquireRequest &request);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
