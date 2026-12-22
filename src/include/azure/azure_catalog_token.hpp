//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_catalog_token.hpp
//
// Spec 096 § D0b: each catalog holds its own Azure AD token. It replaces the
// process-wide TokenCache, under which two catalogs on one secret read and
// wrote one entry: a catalog could be handed a token another catalog's
// acquisition produced.
//===----------------------------------------------------------------------===//

#pragma once

#include "azure/azure_token.hpp"
#include "azure/azure_token_source.hpp"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace duckdb {
namespace mssql {
namespace azure {

//! The list of sources for one acquisition: it reads the secret as it is now
//! and calls MakeTokenSources. A test passes one returning stubs.
using SourcesFor = std::function<TokenSourceList()>;
//! The wall clock a token's expiry is read against; a test passes its own.
using TokenClock = std::function<std::chrono::system_clock::time_point()>;
//! Where a refresh failure absorbed beside a working token is reported.
using TokenWarning = std::function<void(const std::string &message)>;

//! A catalog's token (§ D0b). Shared-owned by the catalog, its pool factory and
//! every call in flight: an acquisition runs with the mutex released, and a
//! DETACH meanwhile only drops the catalog's reference.
class CatalogToken {
public:
	//! Before its expiry a held token is refreshed this early (today's margin).
	static constexpr int REFRESH_MARGIN_SECONDS = 300;
	//! A token with this little left is not handed to a login beside a failure.
	static constexpr int LAST_MINUTE_SECONDS = 60;
	//! After a refresh failure absorbed beside a working token, the source is
	//! not asked again for this long (Q18: fixed, no backoff).
	static constexpr int PAUSE_SECONDS = 30;

	//! `catalog_name` names the catalog in the refusal a pool login of an
	//! `interactive` catalog meets (mssql_azure_renew_token('<catalog>')).
	CatalogToken(std::string secret_name, SourcesFor sources, TokenWarning warn = nullptr, TokenClock now = nullptr,
				 std::string catalog_name = "");
	~CatalogToken();

	CatalogToken(const CatalogToken &) = delete;
	CatalogToken &operator=(const CatalogToken &) = delete;

	//! ATTACH's acquisition, with its interrupt, the one moment besides a renewal
	//! that may prompt. The first acquisition that succeeds sets the binding.
	TokenResult Acquire(const AcquireRequest &request);

	//! A pool login: the refill lane, no interrupt, no prompt (Get's table, § D0b).
	TokenResult Get(std::chrono::milliseconds budget);

	//! mssql_azure_renew_token (§ D0c): an acquisition now, whatever the held
	//! token's age, in a lane of its own that never waits for or takes a
	//! refill's result. Bound like any later acquisition. Refused by name before
	//! the catalog's first token, and while another statement's renewal runs.
	//! One statement renews once: a call with the `statement` of the last
	//! renewal returns its outcome (waiting for it if it still runs).
	TokenResult Renew(const AcquireRequest &request, uint64_t statement);

	//! What the catalog holds now, for mssql_azure_renew_token's result: never the token.
	struct Held {
		bool held = false;
		std::string step;
		bool jwt = false;
		std::string oid;
		std::string tid;
		std::chrono::system_clock::time_point expires_at;
	};
	Held HeldNow() const;

	bool IsBound() const;
	//! The bound step's name ("service_principal", "env", "cli", ...), or "".
	std::string BoundStep() const;

private:
	struct Binding {
		bool bound = false;
		std::string step;
		bool has_principal = false;	 //! the first token parsed as a JWT
		std::string oid;			 //! "" when the first token did not carry it
		std::string tid;
	};
	struct Attempt {
		TokenResult result;
		std::string step;
		//! false for a changed secret or principal: the held token is then the
		//! wrong one to go on with, so the failure is never absorbed
		bool absorbable = true;
	};

	//! One acquisition, the mutex released: the secret read, its list built,
	//! the bound step alone run, the principal checked.
	Attempt Run(const AcquireRequest &request, const Binding &binding);
	//! With the mutex held: keeps the token (wiping the one it replaces) and
	//! binds the catalog if it is not yet. A refill's token that expires before
	//! the held one is dropped (a renewal stored it meanwhile); a renewal's
	//! always replaces it (§ D0c).
	void StoreLocked(const Attempt &attempt, bool from_refill);
	std::chrono::system_clock::time_point Now() const;
	bool HeldLocked(std::chrono::system_clock::time_point now, int more_than_seconds) const;
	void WipeLocked();

	const std::string secret_name_;
	const SourcesFor sources_;
	const TokenWarning warn_;
	const TokenClock now_;
	const std::string catalog_name_;

	mutable std::mutex mutex_;
	std::condition_variable refill_done_;
	std::string token_;
	std::chrono::system_clock::time_point expires_at_;
	Binding binding_;
	//! The refill lane's: when a refill was last started, and until when the
	//! source is not asked after an absorbed failure. A renewal moves neither.
	std::chrono::system_clock::time_point last_attempt_;
	std::chrono::system_clock::time_point paused_until_;
	bool refill_running_ = false;
	uint64_t refill_generation_ = 0;
	TokenResult refill_result_ = TokenResult::Failure("");
	//! The renewal lane (§ D0c): at most one renewal runs; the last one's
	//! statement and outcome are kept so one statement renews once.
	std::condition_variable renewal_done_;
	bool renewal_running_ = false;
	bool renewal_kept_ = false;
	uint64_t renewal_statement_ = 0;
	TokenResult renewal_result_ = TokenResult::Failure("");
};

//! The production list for a secret: read it from `db` as it is now, apply the
//! tenant override, build the factory's list.
SourcesFor SecretSources(DatabaseInstance &db, const std::string &secret_name, const std::string &tenant_override);

//! § D0b: whether a secret can prompt, read from the secret as written, not
//! from the factory's list: credential_chain with `interactive` anywhere in
//! its chain. Such a secret still acquires at ATTACH under lazy_validation.
bool SecretCanPrompt(const AzureSecretInfo &secret);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
