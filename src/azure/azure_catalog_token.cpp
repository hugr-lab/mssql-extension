//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_catalog_token.cpp
//
// Spec 096 § D0b: a catalog's own token -- Get's table, one refill at a time,
// the pause after an absorbed failure, and § D6's binding.
//===----------------------------------------------------------------------===//

#include "azure/azure_catalog_token.hpp"
#include "azure/azure_secret_reader.hpp"
#include "azure/jwt_parser.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/logging/logger.hpp"

#include <openssl/crypto.h>

#include <algorithm>

namespace duckdb {
namespace mssql {
namespace azure {

CatalogToken::CatalogToken(std::string secret_name, SourcesFor sources, TokenWarning warn, TokenClock now,
						   std::string catalog_name, TokenLog log)
	: secret_name_(std::move(secret_name)),
	  sources_(std::move(sources)),
	  warn_(std::move(warn)),
	  now_(std::move(now)),
	  catalog_name_(std::move(catalog_name)),
	  log_(std::move(log)) {}

CatalogToken::~CatalogToken() {
	WipeLocked();
}

std::chrono::system_clock::time_point CatalogToken::Now() const {
	return now_ ? now_() : std::chrono::system_clock::now();
}

bool CatalogToken::HasTokenLocked(std::chrono::system_clock::time_point now, int more_than_seconds) const {
	return !token_.empty() && expires_at_ - now > std::chrono::seconds(more_than_seconds);
}

static void Wipe(std::string &token) {
	if (!token.empty()) {
		OPENSSL_cleanse(&token[0], token.size());
	}
	token.clear();
}

void CatalogToken::WipeLocked() {
	Wipe(token_);
}

void CatalogToken::NameRenewal(Attempt &attempt) const {
	if (attempt.step != "interactive" || catalog_name_.empty()) {
		return;
	}
	auto &message = attempt.result.error_message;
	const std::string tail = INTERACTIVE_POOL_REFUSAL_TAIL;
	if (message.size() >= tail.size() && message.compare(message.size() - tail.size(), tail.size(), tail) == 0) {
		message.resize(message.size() - tail.size());
		message += "; run mssql_azure_renew_token('" + catalog_name_ + "') to sign in again, or DETACH and ATTACH";
	}
}

void CatalogToken::Warn(const std::string &message) const {
	try {
		if (warn_) {
			warn_(message);
		}
	} catch (...) {	 // NOLINT: see the declaration
	}
}

void CatalogToken::LogBinding(const Attempt &attempt) const {
	try {
		if (log_ && !attempt.bound.empty()) {
			log_(attempt.bound);
		}
	} catch (...) {	 // NOLINT: as Warn
	}
}

bool CatalogToken::IsBound() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return binding_.bound;
}

std::string CatalogToken::GetBoundStep() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return binding_.step;
}

//! 2255-03-14, in seconds since 1970.
static constexpr int64_t MAX_EXP = 9000000000;

CatalogToken::Attempt CatalogToken::Run(const AcquireRequest &request, const Binding &binding) {
	Attempt attempt;
	attempt.result = TokenResult::Failure("");
	try {
		TokenSourceList sources = sources_(binding.bound ? SourceMode::Outright : SourceMode::Choosing);
		if (binding.bound) {
			// § D6: the bound step alone, and it must still be in the list, or the secret changed under the catalog.
			std::string now_steps;
			TokenSourceList bound_step;
			for (auto &source : sources) {
				now_steps += (now_steps.empty() ? "" : ";") + std::string(source->Name());
				if (bound_step.empty() && source->Name() == binding.step) {
					bound_step.push_back(std::move(source));
				}
			}
			if (bound_step.empty()) {
				attempt.absorbable = false;
				attempt.result =
					TokenResult::Failure("the secret changed: the catalog's token came from step '" + binding.step +
										 "', the secret now gives '" + now_steps + "'; DETACH and ATTACH");
				return attempt;
			}
			sources = std::move(bound_step);
		}
		TokenRun run = RunTokenSources(sources, request, log_);
		attempt.step = run.step;
		attempt.passed = std::move(run.passed);
		if (run.outcome.kind != TokenOutcomeKind::Token) {
			attempt.result = TokenResult::Failure(run.outcome.reason);
			return attempt;
		}
		auto expires_at = run.outcome.expires_at;
		JwtClaims claims = ParseJwtClaims(run.outcome.access_token);
		if (claims.valid && claims.exp > 0) {
			// The token's own exp, not a guess (spec 073's review).
			// A far one is cut: libstdc++'s clock counts nanoseconds, which end in 2262, and
			// past that a token would look expired.
			expires_at =
				std::chrono::system_clock::from_time_t(static_cast<time_t>(std::min<int64_t>(claims.exp, MAX_EXP)));
		}
		attempt.result = TokenResult::Success(run.outcome.access_token, expires_at);
		Wipe(run.outcome.access_token);
		CheckPrincipal(attempt, binding);
	} catch (const std::exception &e) {
		std::string message = e.what();
		try {
			message = ErrorData(e).RawMessage();
		} catch (const std::exception &) {	// a message that looks like DuckDB's JSON and is not: as it is
		}
		attempt.result = TokenResult::Failure(message);
	}
	return attempt;
}

void CatalogToken::CheckPrincipal(Attempt &attempt, const Binding &binding) {
	if (!attempt.result.success || !binding.bound || !binding.has_principal) {
		return;
	}
	// § D6: a claim the first token carried must be there and equal.
	const JwtClaims claims = ParseJwtClaims(attempt.result.access_token);
	const char *changed = nullptr;
	if (!binding.oid.empty() && (!claims.valid || claims.oid != binding.oid)) {
		changed = "oid";
	} else if (!binding.tid.empty() && (!claims.valid || claims.tid != binding.tid)) {
		changed = "tid";
	}
	if (changed) {
		attempt.absorbable = false;
		Wipe(attempt.result.access_token);
		attempt.result = TokenResult::Failure(
			std::string("step '") + binding.step + "' returned a token for another principal (its '" + changed +
			"' claim differs from the catalog's first token); the token is not used -- DETACH and ATTACH to "
			"use the new identity");
	}
}

void CatalogToken::StoreRefilledLocked(Attempt &attempt, const Binding &checked) {
	if (!checked.bound && binding_.bound) {
		// Started before the catalog's first token, which another login's acquisition got meanwhile.
		if (attempt.result.success && attempt.step != binding_.step) {
			// Two first logins of a chain chose apart (a probe that missed, an `az` slower than the wait). This one's
			// token is dropped; the held one, of the step the catalog is bound to, serves.
			attempt.superseded = true;
			Wipe(attempt.result.access_token);
			attempt.result =
				TokenResult::Failure("another login got the catalog's first token meanwhile, from step '" +
									 binding_.step + "'; the one from step '" + attempt.step + "' is not used");
		}
		CheckPrincipal(attempt, binding_);
	}
	// Two may be under way, a slow refill and a login that stopped waiting for it: the one that ends last is not the
	// newer one.
	if (attempt.result.success && (token_.empty() || attempt.result.expires_at > expires_at_)) {
		StoreLocked(attempt);
	} else if (attempt.result.success) {
		Wipe(attempt.result.access_token);	// both callers hand out the held one
	}
}

void CatalogToken::StoreLocked(Attempt &attempt) {
	// The binding first: whatever throws on the way, no token is held by a catalog that is not bound.
	if (!binding_.bound) {
		Binding binding;
		binding.bound = true;
		binding.step = attempt.step;
		JwtClaims claims = ParseJwtClaims(attempt.result.access_token);
		binding.has_principal = claims.valid;
		if (claims.valid) {
			binding.oid = claims.oid;
			binding.tid = claims.tid;
		}
		attempt.bound = "Azure AD token for secret '" + secret_name_ + "'" +
						(catalog_name_.empty() ? "" : ", catalog '" + catalog_name_ + "'") + ": step '" + binding.step +
						"' answered" + (binding.oid.empty() ? "" : ", oid " + binding.oid) +
						(binding.tid.empty() ? "" : ", tid " + binding.tid) + "; the catalog keeps to it";
		for (const auto &passed : attempt.passed) {
			attempt.bound += "; passed over " + passed.step + ": " + passed.reason;
		}
		binding_ = std::move(binding);
	}
	WipeLocked();
	token_ = attempt.result.access_token;
	expires_at_ = attempt.result.expires_at;
	refill_done_.notify_all();	// a login waiting for a refill goes on with this token
}

void CatalogToken::PauseIfInsideMarginLocked() {
	const auto now = Now();
	if (!HasTokenLocked(now, REFRESH_MARGIN_SECONDS)) {
		paused_until_ = now + std::chrono::seconds(PAUSE_SECONDS);
	}
}

TokenResult CatalogToken::Acquire(const AcquireRequest &request) {
	Binding binding;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		binding = binding_;
	}
	Attempt attempt = Run(request, binding);
	if (attempt.result.success) {
		{
			std::lock_guard<std::mutex> lock(mutex_);
			StoreLocked(attempt);
			PauseIfInsideMarginLocked();
		}
		LogBinding(attempt);
	}
	return attempt.result;
}

CatalogToken::RefillEnd::RefillEnd(CatalogToken &token, std::unique_lock<std::mutex> &lock,
								   std::shared_ptr<Refill> refill)
	: token_(token), lock_(lock), refill_(std::move(refill)) {
	token_.refill_ = refill_;
}

CatalogToken::RefillEnd::~RefillEnd() {
	End();
}

void CatalogToken::RefillEnd::End() {
	if (ended_) {
		return;
	}
	ended_ = true;
	if (!lock_.owns_lock()) {
		lock_.lock();
	}
	refill_->done = true;
	token_.refill_.reset();
	token_.refill_done_.notify_all();
}

TokenResult CatalogToken::Get(std::chrono::milliseconds budget, const std::function<bool()> &interrupted) {
	std::unique_lock<std::mutex> lock(mutex_);
	auto now = Now();

	// First row: outside its margin.
	if (HasTokenLocked(now, REFRESH_MARGIN_SECONDS)) {
		return TokenResult::Success(token_, expires_at_);
	}
	const bool beside_working = HasTokenLocked(now, LAST_MINUTE_SECONDS);
	if (beside_working) {
		// Second row: a login beside a token with more than a minute left never
		// waits -- not for a refill running, not through the pause.
		if (refill_ || now < paused_until_) {
			return TokenResult::Success(token_, expires_at_);
		}
	} else if (refill_) {
		// Third row with a refill running: wait for it, no longer than this login's own budget
		// and the grace that lets a refill which ends at that budget end first.
		// Its own outcome is kept: another may have started by the time this login wakes.
		const std::shared_ptr<Refill> refill = refill_;
		const auto deadline =
			std::chrono::steady_clock::now() + budget + std::chrono::milliseconds(int(WAIT_GRACE_MILLISECONDS));
		const auto over = [this, &refill]() { return refill->done || HasTokenLocked(Now(), LAST_MINUTE_SECONDS); };
		if (!interrupted) {
			refill_done_.wait_until(lock, deadline, over);
		}
		while (interrupted && !over() && std::chrono::steady_clock::now() < deadline) {
			if (interrupted()) {
				return TokenResult::Failure("interrupted");
			}
			refill_done_.wait_until(
				lock, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(50)), over);
		}
		// Look at the held token now: the refill, or another acquisition meanwhile, may have stored one.
		if (HasTokenLocked(Now(), LAST_MINUTE_SECONDS)) {
			return TokenResult::Success(token_, expires_at_);
		}
		if (!refill->done) {
			return GetOutsideLane(lock, budget, interrupted);
		}
		if (refill->interrupted) {
			if (interrupted && interrupted()) {
				return TokenResult::Failure("interrupted");
			}
			// Another statement's Ctrl-C: this login begins again, and leads or waits.
			lock.unlock();
			return Get(budget, interrupted);
		}
		if (refill->success) {
			// The refill's token, whatever is left of it, as its leader gets it: a fixed token has no other.
			return TokenResult::Success(token_, expires_at_);
		}
		return TokenResult::Failure(refill->error.empty() ? "the token refresh this login waited for did not finish"
														  : refill->error);
	}

	// Lead a refill.
	const Binding binding = binding_;
	AcquireRequest request;
	request.budget = budget;
	request.interrupted = interrupted;
	request.allow_interactive = false;
	auto outcome = std::make_shared<Refill>();
	RefillEnd refill(*this, lock, outcome);	 // ends it on every way out, an exception too
	lock.unlock();

	Attempt attempt = Run(request, binding);

	const bool stopped = !attempt.result.success && interrupted && interrupted();
	lock.lock();
	StoreRefilledLocked(attempt, binding);
	outcome->interrupted = stopped;
	if (attempt.result.success) {
		outcome->success = true;
	} else {
		NameRenewal(attempt);
		outcome->error = attempt.result.error_message;
	}
	refill.End();

	if (attempt.result.success) {
		PauseIfInsideMarginLocked();
		const TokenResult held = TokenResult::Success(token_, expires_at_);
		lock.unlock();
		LogBinding(attempt);
		return held;
	}
	if (stopped) {
		// No failure of the source: nothing to pause for or to warn of.
		return attempt.result;
	}
	// Judged by the table again at the moment the refill ends (§ D0b).
	now = Now();
	if (attempt.superseded && HasTokenLocked(now, LAST_MINUTE_SECONDS)) {
		return TokenResult::Success(token_, expires_at_);
	}
	if (attempt.absorbable && HasTokenLocked(now, LAST_MINUTE_SECONDS)) {
		paused_until_ = now + std::chrono::seconds(PAUSE_SECONDS);
		const std::string token = token_;
		const auto expires_at = expires_at_;
		const auto left = std::chrono::duration_cast<std::chrono::seconds>(expires_at - now).count();
		lock.unlock();
		if (attempt.step == "interactive" && left > REFRESH_MARGIN_SECONDS) {
			// Signed in again (a renewal) while this login was being refused: nothing to say.
		} else if (attempt.step == "interactive") {
			// Nothing was asked: a pool login cannot sign in. The refusal itself speaks of an expired token.
			const std::string renew =
				catalog_name_.empty() ? "" : "run mssql_azure_renew_token('" + catalog_name_ + "'), or ";
			Warn("Azure AD token for secret '" + secret_name_ + "' expires in " + std::to_string(left) +
				 " s and needs an interactive sign-in, which cannot run from a pooled connection; " + renew +
				 "DETACH and ATTACH, to sign in again");
		} else {
			Warn("Azure AD token refresh for secret '" + secret_name_ + "' failed; the held token, valid for " +
				 std::to_string(left) + " s more, is used, and the source is asked again in " +
				 std::to_string(PAUSE_SECONDS) + " s: " + attempt.result.error_message);
		}
		return TokenResult::Success(token, expires_at);
	}
	return attempt.result;
}

TokenResult CatalogToken::GetOutsideLane(std::unique_lock<std::mutex> &lock, std::chrono::milliseconds budget,
										 const std::function<bool()> &interrupted) {
	const Binding binding = binding_;
	AcquireRequest request;
	request.budget = budget;
	request.interrupted = interrupted;
	request.allow_interactive = false;
	lock.unlock();

	Attempt attempt = Run(request, binding);

	lock.lock();
	StoreRefilledLocked(attempt, binding);
	if (attempt.result.success) {
		// This one, or one stored meanwhile that lives as long or longer.
		const TokenResult held = TokenResult::Success(token_, expires_at_);
		lock.unlock();
		LogBinding(attempt);
		return held;
	}
	if (interrupted && interrupted()) {
		return attempt.result;
	}
	if (attempt.superseded && HasTokenLocked(Now(), LAST_MINUTE_SECONDS)) {
		return TokenResult::Success(token_, expires_at_);
	}
	if (attempt.absorbable && HasTokenLocked(Now(), LAST_MINUTE_SECONDS)) {
		// Stored meanwhile. The pause is the lane's and is left alone.
		const TokenResult held = TokenResult::Success(token_, expires_at_);
		lock.unlock();
		NameRenewal(attempt);
		Warn("Azure AD token refresh for secret '" + secret_name_ +
			 "' failed; a token acquired meanwhile is used: " + attempt.result.error_message);
		return held;
	}
	NameRenewal(attempt);
	return attempt.result;
}

RenewalOutcome CatalogToken::Renew(const AcquireRequest &request) {
	RenewalOutcome outcome;
	std::unique_lock<std::mutex> lock(mutex_);
	if (!binding_.bound) {
		outcome.error = "the catalog has not logged in yet; its first query acquires its token";
		return outcome;
	}
	if (renewal_running_) {
		outcome.error = "a renewal of this catalog is already running";
		return outcome;
	}
	const Binding binding = binding_;
	// Said to be over on every way out, an exception too, with the mutex held.
	struct RenewalEnd {
		RenewalEnd(bool &running_p, std::unique_lock<std::mutex> &lock_p) : running(running_p), lock(lock_p) {
			running = true;
		}
		~RenewalEnd() {
			if (!lock.owns_lock()) {
				lock.lock();
			}
			running = false;
		}
		bool &running;
		std::unique_lock<std::mutex> &lock;
	} end(renewal_running_, lock);
	lock.unlock();

	Attempt attempt = Run(request, binding);

	lock.lock();
	if (attempt.result.success) {
		StoreLocked(attempt);
		outcome.success = true;
	} else {
		outcome.error = attempt.result.error_message;
	}
	return outcome;
}

RenewalOutcome StatementRenewals::Renew(const std::shared_ptr<CatalogToken> &token, const AcquireRequest &request) {
	std::shared_ptr<Call> call;
	std::unique_lock<std::mutex> lock(mutex_);
	auto found = calls_.find(token);
	if (found != calls_.end()) {
		call = found->second;
		// Looks at the interrupt itself: the sign-in it waits for may take minutes.
		while (!call->done) {
			done_.wait_for(lock, std::chrono::milliseconds(100));
			if (!call->done && request.interrupted && request.interrupted()) {
				RenewalOutcome interrupted;
				interrupted.error = "interrupted";
				return interrupted;
			}
		}
		return call->outcome;
	}
	call = std::make_shared<Call>();
	calls_[token] = call;
	lock.unlock();

	RenewalOutcome outcome;
	try {
		outcome = token->Renew(request);
	} catch (...) {	 // NOLINT: the statement's other calls are woken, with a failure, and it goes on
		lock.lock();
		call->outcome.error = "the renewal did not finish";
		call->done = true;
		done_.notify_all();
		throw;
	}
	lock.lock();
	call->outcome = outcome;
	call->done = true;
	done_.notify_all();
	return outcome;
}

void StatementRenewals::Clear() {
	std::lock_guard<std::mutex> lock(mutex_);
	calls_.clear();
}

CatalogToken::Held CatalogToken::HeldNow() const {
	std::lock_guard<std::mutex> lock(mutex_);
	Held held;
	held.held = !token_.empty();
	held.step = binding_.step;
	held.expires_at = expires_at_;
	if (held.held) {
		JwtClaims claims = ParseJwtClaims(token_);
		held.jwt = claims.valid;
		held.oid = claims.oid;
		held.tid = claims.tid;
	}
	return held;
}

SourcesFor SecretSources(DatabaseInstance &db, const std::string &secret_name, const std::string &tenant_override) {
	DatabaseInstance *instance = &db;
	return [instance, secret_name, tenant_override](SourceMode mode) {
		AzureSecretInfo info = ReadAzureSecret(*instance, secret_name);
		if (!tenant_override.empty()) {
			info.tenant_id = tenant_override;
		}
		return MakeTokenSources(info, mode,
								[instance](const std::string &message) { DUCKDB_LOG_INFO(*instance, "%s", message); });
	};
}

bool SecretCanPrompt(const AzureSecretInfo &secret) {
	if (secret.provider != "credential_chain") {
		return false;
	}
	std::vector<std::string> steps;
	std::string error;
	return ParseChain(secret.chain, steps, error) &&
		   std::find(steps.begin(), steps.end(), "interactive") != steps.end();
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
