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

#include <openssl/crypto.h>

namespace duckdb {
namespace mssql {
namespace azure {

CatalogToken::CatalogToken(std::string secret_name, SourcesFor sources, TokenWarning warn, TokenClock now,
						   std::string catalog_name)
	: secret_name_(std::move(secret_name)),
	  sources_(std::move(sources)),
	  warn_(std::move(warn)),
	  now_(std::move(now)),
	  catalog_name_(std::move(catalog_name)) {}

CatalogToken::~CatalogToken() {
	WipeLocked();
}

std::chrono::system_clock::time_point CatalogToken::Now() const {
	return now_ ? now_() : std::chrono::system_clock::now();
}

bool CatalogToken::HeldLocked(std::chrono::system_clock::time_point now, int more_than_seconds) const {
	return !token_.empty() && expires_at_ - now > std::chrono::seconds(more_than_seconds);
}

void CatalogToken::WipeLocked() {
	if (!token_.empty()) {
		OPENSSL_cleanse(&token_[0], token_.size());
	}
	token_.clear();
}

bool CatalogToken::IsBound() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return binding_.bound;
}

std::string CatalogToken::BoundStep() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return binding_.step;
}

CatalogToken::Attempt CatalogToken::Run(const AcquireRequest &request, const Binding &binding) {
	Attempt attempt;
	attempt.result = TokenResult::Failure("");
	try {
		TokenSourceList sources = sources_();
		if (binding.bound) {
			// § D6, PR 1b: the list has one entry until PR 5; it must still be the
			// step the catalog is bound to, or the secret changed under it.
			const std::string now_step = sources.size() == 1 ? sources[0]->Name() : std::string();
			if (now_step != binding.step) {
				attempt.absorbable = false;
				attempt.result =
					TokenResult::Failure("the secret changed: the catalog's token came from step '" + binding.step +
										 "', the secret now gives '" + now_step + "'; DETACH and ATTACH");
				return attempt;
			}
		}
		TokenRun run = RunTokenSources(sources, request);
		attempt.step = run.step;
		if (run.outcome.kind != TokenOutcomeKind::Token) {
			attempt.result = TokenResult::Failure(run.outcome.reason);
			return attempt;
		}
		auto expires_at = run.outcome.expires_at;
		JwtClaims claims = ParseJwtClaims(run.outcome.access_token);
		if (claims.valid && claims.exp > 0) {
			// The token's own exp, not a guess (spec 073's review).
			expires_at = std::chrono::system_clock::from_time_t(static_cast<time_t>(claims.exp));
		}
		if (binding.bound && binding.has_principal) {
			// § D6: a claim the first token carried must be there and equal.
			const char *changed = nullptr;
			if (!binding.oid.empty() && (!claims.valid || claims.oid != binding.oid)) {
				changed = "oid";
			} else if (!binding.tid.empty() && (!claims.valid || claims.tid != binding.tid)) {
				changed = "tid";
			}
			if (changed) {
				attempt.absorbable = false;
				attempt.result = TokenResult::Failure(
					std::string("step '") + binding.step + "' returned a token for another principal (its '" + changed +
					"' claim differs from the catalog's first token); the token is not used -- DETACH and ATTACH to "
					"use the new identity");
				return attempt;
			}
		}
		attempt.result = TokenResult::Success(run.outcome.access_token, expires_at);
	} catch (const std::exception &e) {
		attempt.result = TokenResult::Failure(ErrorData(e).RawMessage());
	}
	return attempt;
}

void CatalogToken::StoreLocked(const Attempt &attempt, bool from_refill) {
	if (from_refill && !token_.empty() && attempt.result.expires_at < expires_at_) {
		return;	 // a renewal stored a token meanwhile; it is the one the user asked for
	}
	WipeLocked();
	token_ = attempt.result.access_token;
	expires_at_ = attempt.result.expires_at;
	if (!binding_.bound) {
		binding_.bound = true;
		binding_.step = attempt.step;
		JwtClaims claims = ParseJwtClaims(token_);
		binding_.has_principal = claims.valid;
		if (claims.valid) {
			binding_.oid = claims.oid;
			binding_.tid = claims.tid;
		}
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
		std::lock_guard<std::mutex> lock(mutex_);
		StoreLocked(attempt, false);
		// A login waiting on a refill looks at the held token when it wakes.
	}
	return attempt.result;
}

TokenResult CatalogToken::Get(std::chrono::milliseconds budget) {
	std::unique_lock<std::mutex> lock(mutex_);
	auto now = Now();

	// First row: outside its margin.
	if (HeldLocked(now, REFRESH_MARGIN_SECONDS)) {
		return TokenResult::Success(token_, expires_at_);
	}
	const bool beside_working = HeldLocked(now, LAST_MINUTE_SECONDS);
	if (beside_working) {
		// Second row: a login beside a token with more than a minute left never
		// waits -- not for a refill running, not through the pause.
		if (refill_running_ || now < paused_until_) {
			return TokenResult::Success(token_, expires_at_);
		}
	} else if (refill_running_) {
		// Third row with a refill running: wait for it, no second one starts.
		const uint64_t generation = refill_generation_;
		refill_done_.wait(lock, [this, generation]() { return refill_generation_ != generation; });
		// Look at the held token now: the refill, or a renewal meanwhile, may have stored one.
		if (HeldLocked(Now(), LAST_MINUTE_SECONDS)) {
			return TokenResult::Success(token_, expires_at_);
		}
		return refill_result_.success ? TokenResult::Failure("the refreshed token is already in its last minute")
									  : refill_result_;
	}

	// Lead a refill.
	refill_running_ = true;
	last_attempt_ = now;
	Binding binding = binding_;
	lock.unlock();

	AcquireRequest request;
	request.budget = budget;
	request.allow_interactive = false;
	Attempt attempt = Run(request, binding);

	lock.lock();
	refill_running_ = false;
	if (attempt.result.success) {
		StoreLocked(attempt, true);
	} else if (attempt.step == "interactive" && !catalog_name_.empty()) {
		// § D0c: the refusal a pool login of an interactive catalog meets names the way back.
		auto &message = attempt.result.error_message;
		const std::string tail = INTERACTIVE_POOL_REFUSAL_TAIL;
		if (message.size() >= tail.size() && message.compare(message.size() - tail.size(), tail.size(), tail) == 0) {
			message.resize(message.size() - tail.size());
			message += "; run mssql_azure_renew_token('" + catalog_name_ + "') to sign in again, or DETACH and ATTACH";
		}
	}
	refill_result_ = attempt.result;
	refill_generation_++;
	refill_done_.notify_all();

	if (attempt.result.success) {
		return TokenResult::Success(token_, expires_at_);
	}
	// Judged by the table again at the moment the refill ends (§ D0b).
	now = Now();
	if (attempt.absorbable && HeldLocked(now, LAST_MINUTE_SECONDS)) {
		paused_until_ = now + std::chrono::seconds(PAUSE_SECONDS);
		const std::string token = token_;
		const auto expires_at = expires_at_;
		const auto left = std::chrono::duration_cast<std::chrono::seconds>(expires_at - now).count();
		lock.unlock();
		if (warn_) {
			warn_("Azure AD token refresh for secret '" + secret_name_ + "' failed; the held token, valid for " +
				  std::to_string(left) + " s more, is used, and the source is asked again in " +
				  std::to_string(PAUSE_SECONDS) + " s: " + attempt.result.error_message);
		}
		return TokenResult::Success(token, expires_at);
	}
	return attempt.result;
}

TokenResult CatalogToken::Renew(const AcquireRequest &request, uint64_t statement) {
	std::unique_lock<std::mutex> lock(mutex_);
	if (!binding_.bound) {
		return TokenResult::Failure("the catalog has not logged in yet; its first query acquires its token");
	}
	if (renewal_running_) {
		if (renewal_statement_ != statement) {
			return TokenResult::Failure("a renewal of this catalog is already running");
		}
		// The same statement: one sign-in for it, its other calls take the outcome.
		renewal_done_.wait(lock, [this]() { return !renewal_running_; });
		return renewal_result_;
	}
	if (renewal_kept_ && renewal_statement_ == statement) {
		return renewal_result_;
	}
	renewal_running_ = true;
	renewal_statement_ = statement;
	Binding binding = binding_;
	lock.unlock();

	Attempt attempt = Run(request, binding);

	lock.lock();
	if (attempt.result.success) {
		StoreLocked(attempt, false);
	}
	renewal_running_ = false;
	renewal_kept_ = true;
	renewal_result_ = attempt.result;
	renewal_done_.notify_all();
	return attempt.result;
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
	return [instance, secret_name, tenant_override]() {
		AzureSecretInfo info = ReadAzureSecret(*instance, secret_name);
		if (!tenant_override.empty()) {
			info.tenant_id = tenant_override;
		}
		return MakeTokenSources(info);
	};
}

bool SecretCanPrompt(const AzureSecretInfo &secret) {
	if (secret.provider != "credential_chain") {
		return false;
	}
	for (const auto &step : ParseChain(secret.chain)) {
		if (step == "interactive") {
			return true;
		}
	}
	return false;
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
