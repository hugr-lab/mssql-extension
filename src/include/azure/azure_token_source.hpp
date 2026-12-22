//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_token_source.hpp
//
// Spec 096 § D0: every way of getting an Azure AD token is a TokenSource. One
// factory builds the list for a secret, one loop runs it. PR 0 moves today's
// five sources here with their behaviour kept: the chain's fixed priority (its
// list holds the one step today's dispatch picks) and the shared cache, which
// AcquireToken still reads and writes around the loop.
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

//! What one source is given for one call. Built by the loop, never by a caller.
//! The deadline and the interrupt come in PR 1a with the clock (§ D1).
struct SourceCall {
	bool allow_interactive;
};

class TokenSource {
public:
	virtual ~TokenSource() = default;
	//! The step's name: "env", "cli", "service_principal", ...
	virtual const char *Name() const = 0;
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

//! Runs a command and returns its exit code, its output (stdout and stderr) in
//! `output`. False when the command could not be started. The `cli` source's
//! seam: production runs `popen`.
using CommandRunner = std::function<bool(const std::string &command, std::string &output, int &exit_code)>;
CommandRunner ProcessCommandRunner();

//! The ordered list for a secret. A plain provider gives one entry; a
//! `credential_chain` gives the one step today's fixed priority picks
//! (env, then cli, then interactive) until the chain runs as written (PR 5).
TokenSourceList MakeTokenSources(const AzureSecretInfo &secret, const Environment &environment,
								 const CommandRunner &run_command);
//! The same with the process's environment and `popen`.
TokenSourceList MakeTokenSources(const AzureSecretInfo &secret);

struct TokenRun {
	TokenOutcome outcome;
	//! The step that gave the outcome; empty for an empty list.
	std::string step;
};

//! Runs the list in order (§ D6): a token or a `Failed` step ends it, an
//! `Unavailable` one passes to the next; when every step is unavailable the
//! last one's answer is the run's. Reads and writes no cache.
TokenRun RunTokenSources(const TokenSourceList &sources, bool allow_interactive);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
