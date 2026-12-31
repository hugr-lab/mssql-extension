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
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace duckdb {
namespace mssql {
namespace azure {

//! The list of sources for one acquisition: it reads the secret as it is now
//! and calls MakeTokenSources. A test passes one returning stubs.
//! Asked for `Choosing` until the catalog is bound to a step, for `Outright` from then on (§ D6).
using SourcesFor = std::function<TokenSourceList(SourceMode mode)>;
//! The wall clock a token's expiry is read against; a test passes its own.
using TokenClock = std::function<std::chrono::system_clock::time_point()>;
//! Where a refresh failure absorbed beside a working token is reported.
using TokenWarning = std::function<void(const std::string &message)>;

//! How a renewal ended (§ D0c). Not its token, which CatalogToken alone keeps.
struct RenewalOutcome {
	bool success = false;
	std::string error;
};

//! A catalog's token (§ D0b). Shared-owned by the catalog, its pool factory and
//! every call in flight: an acquisition runs with the mutex released, and a
//! DETACH meanwhile only drops the catalog's reference.
class CatalogToken {
public:
	//! Before its expiry a held token is refreshed this early (today's margin).
	static constexpr int REFRESH_MARGIN_SECONDS = 300;	// 5 minutes
	//! A token with this little left is not handed to a login beside a failure.
	static constexpr int LAST_MINUTE_SECONDS = 60;
	//! After a refresh failure absorbed beside a working token, or an acquisition
	//! that left a token already inside the margin, the source is not asked again
	//! for this long (Q18: fixed, no backoff).
	static constexpr int PAUSE_SECONDS = 30;
	//! A login waits for a refill this much longer than the budget they share: the
	//! refill's own starts later, once the secret is read. Without it the logins
	//! that wait give up just before a source that ends at its budget, and each asks it again.
	static constexpr int WAIT_GRACE_MILLISECONDS = 1000;

	//! `catalog_name` names the catalog in the refusal a pool login of an
	//! `interactive` catalog meets (mssql_azure_renew_token('<catalog>')).
	//! `log` is told once which step and principal the catalog is bound to, and why
	//! the steps before it were passed over.
	CatalogToken(std::string secret_name, SourcesFor sources, TokenWarning warn = nullptr, TokenClock now = nullptr,
				 std::string catalog_name = "", TokenLog log = nullptr);
	~CatalogToken();

	CatalogToken(const CatalogToken &) = delete;
	CatalogToken &operator=(const CatalogToken &) = delete;

	//! ATTACH's acquisition, with its interrupt, the one moment besides a renewal
	//! that may prompt. The first acquisition that succeeds sets the binding.
	TokenResult Acquire(const AcquireRequest &request);

	//! A pool login: the refill lane, no prompt (Get's table, § D0b). `interrupted` is that of the statement the login
	//! is for, where it has one; it ends this login's own acquisition or wait, and no other's.
	//! With no usable token it waits for a refill that runs for `budget` and a
	//! little more at most, then acquires for itself: a refill that hangs does not hold the catalog.
	TokenResult Get(std::chrono::milliseconds budget, const std::function<bool()> &interrupted = nullptr);

	//! mssql_azure_renew_token (§ D0c): an acquisition now, whatever the held
	//! token's age, in a lane of its own that never waits for or takes a
	//! refill's result. Bound like any later acquisition. Refused by name before
	//! the catalog's first token, and while another renewal runs. Every call
	//! renews; that a statement renews once is StatementRenewals'.
	RenewalOutcome Renew(const AcquireRequest &request);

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
	std::string GetBoundStep() const;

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
		std::vector<PassedStep> passed;	 //! on the way to `step`, by a chain still choosing
		std::string bound;				 //! set by the acquisition that bound the catalog: what `log` is told
		//! false for a changed secret or principal: the held token is then the
		//! wrong one to go on with, so the failure is never absorbed
		bool absorbable = true;
		//! another login bound the catalog to another step meanwhile: no failure to report or to pause for
		bool superseded = false;
	};

	//! One refill, held by its leader and its waiters. Not its token: that is
	//! token_ alone, the one copy that is wiped. Until the leader says
	//! otherwise it failed, so an exception leaves its waiters a failure.
	struct Refill {
		bool done = false;
		bool success = false;
		bool interrupted = false;  //! by its leader's statement: says nothing to its waiters
		std::string error;
	};

	//! A refill in the lane: made with the mutex held, it says one is running;
	//! End, or the destructor on the way out of an exception, says it is over
	//! and wakes the waiters. The mutex is held again after it.
	class RefillEnd {
	public:
		RefillEnd(CatalogToken &token, std::unique_lock<std::mutex> &lock, std::shared_ptr<Refill> refill);
		~RefillEnd();
		RefillEnd(const RefillEnd &) = delete;
		RefillEnd &operator=(const RefillEnd &) = delete;
		void End();

	private:
		CatalogToken &token_;
		std::unique_lock<std::mutex> &lock_;
		std::shared_ptr<Refill> refill_;
		bool ended_ = false;
	};

	//! One acquisition, the mutex released: the secret read, its list built,
	//! the bound step alone run, the principal checked.
	Attempt Run(const AcquireRequest &request, const Binding &binding);
	//! Turns a token of another principal than `binding`'s into a failure.
	static void CheckPrincipal(Attempt &attempt, const Binding &binding);
	//! With the mutex held: keeps the token (wiping the one it replaces),
	//! binds the catalog if it is not yet and wakes the waiters it serves.
	void StoreLocked(Attempt &attempt);
	//! With the mutex held: a pool login's acquisition, run against `checked`,
	//! is over. Checked again if the catalog was bound meanwhile; its token is
	//! kept only if it expires later than the held one.
	void StoreRefilledLocked(Attempt &attempt, const Binding &checked);
	//! § D4, with the mutex held, after an acquisition: an endpoint with a cache of its
	//! own (a managed identity's) gives the same token until it expires, so one that
	//! arrives inside the margin is not asked for again at every login.
	void PauseIfInsideMarginLocked();
	//! § D0c: the refusal a pool login of an interactive catalog meets names the way back.
	void NameRenewal(Attempt &attempt) const;
	//! A login whose wait for the running refill is over: one acquisition of its own.
	TokenResult GetOutsideLane(std::unique_lock<std::mutex> &lock, std::chrono::milliseconds budget,
							   const std::function<bool()> &interrupted);
	std::chrono::system_clock::time_point Now() const;
	bool HasTokenLocked(std::chrono::system_clock::time_point now, int more_than_seconds) const;
	void WipeLocked();
	//! With the mutex released: a log that cannot be written fails no login that has its token.
	void Warn(const std::string &message) const;
	//! The same for the binding's line, when `attempt` set the binding.
	void LogBinding(const Attempt &attempt) const;

	const std::string secret_name_;
	const SourcesFor sources_;
	const TokenWarning warn_;
	const TokenClock now_;
	const std::string catalog_name_;
	const TokenLog log_;

	mutable std::mutex mutex_;
	std::condition_variable refill_done_;
	std::string token_;
	std::chrono::system_clock::time_point expires_at_;
	Binding binding_;
	//! The refill lane's: until when the source is not asked beside a token with more
	//! than a minute left (PAUSE_SECONDS). A renewal does not move it.
	std::chrono::system_clock::time_point paused_until_;
	std::shared_ptr<Refill> refill_;  //! the one running, or none
	//! The renewal lane (§ D0c): at most one renewal runs.
	bool renewal_running_ = false;
};

//! One statement renews a catalog once (§ D0c), however many rows, threads and
//! call sites ask: the first call renews, the others wait for its outcome and
//! return it. Held for one statement and cleared at its end, so two statements
//! never meet in it.
class StatementRenewals {
public:
	RenewalOutcome Renew(const std::shared_ptr<CatalogToken> &token, const AcquireRequest &request);
	void Clear();

private:
	struct Call {
		bool done = false;
		RenewalOutcome outcome;
	};
	std::mutex mutex_;
	std::condition_variable done_;
	//! Owns the tokens: a catalog detached meanwhile leaves no address to be reused.
	std::map<std::shared_ptr<CatalogToken>, std::shared_ptr<Call>> calls_;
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
