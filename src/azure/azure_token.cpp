//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_token.cpp
//
// Azure AD token acquisition and caching: the sources are in
// azure_token_source.cpp (spec 096 § D0), the cache stays here until PR 1b
//===----------------------------------------------------------------------===//

#include "azure/azure_token.hpp"
#include "azure/azure_secret_reader.hpp"
#include "azure/azure_token_source.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"

#include "azure/jwt_parser.hpp"

namespace duckdb {
namespace mssql {
namespace azure {

//===----------------------------------------------------------------------===//
// TokenCache implementation
//===----------------------------------------------------------------------===//

TokenCache &TokenCache::Instance() {
	static TokenCache instance;
	return instance;
}

// Build the namespaced key. uintptr_t of the DatabaseInstance address is
// stable for the instance's lifetime and unique across live instances;
// see header comment on the non-reaping decision.
static std::pair<std::uintptr_t, std::string> MakeKey(DatabaseInstance &db, const std::string &cache_key) {
	return {reinterpret_cast<std::uintptr_t>(&db), cache_key};
}

std::string TokenCache::GetToken(DatabaseInstance &db, const std::string &cache_key) {
	std::lock_guard<std::mutex> lock(mutex_);
	auto it = cache_.find(MakeKey(db, cache_key));
	if (it == cache_.end()) {
		return "";
	}
	if (it->second.IsValid()) {
		return it->second.access_token;
	}
	// PR #118 review M4: opportunistic shrink on stale read. The map would
	// otherwise accumulate dead rows for the process lifetime in long-running
	// hosts that ATTACH/DETACH against many distinct `(db, secret)` tuples.
	cache_.erase(it);
	return "";
}

bool TokenCache::HasValidToken(DatabaseInstance &db, const std::string &cache_key) {
	std::lock_guard<std::mutex> lock(mutex_);
	auto it = cache_.find(MakeKey(db, cache_key));
	return it != cache_.end() && it->second.IsValid();
}

void TokenCache::SetToken(DatabaseInstance &db, const std::string &cache_key, const std::string &token,
						  std::chrono::system_clock::time_point expires_at) {
	std::lock_guard<std::mutex> lock(mutex_);
	cache_[MakeKey(db, cache_key)] = CachedToken{token, expires_at};
}

void TokenCache::Invalidate(DatabaseInstance &db, const std::string &cache_key) {
	std::lock_guard<std::mutex> lock(mutex_);
	cache_.erase(MakeKey(db, cache_key));
}

void TokenCache::InvalidateByPrefix(DatabaseInstance &db, const std::string &prefix) {
	std::lock_guard<std::mutex> lock(mutex_);
	auto db_id = reinterpret_cast<std::uintptr_t>(&db);
	for (auto it = cache_.begin(); it != cache_.end();) {
		const auto &key_db = it->first.first;
		const auto &key_str = it->first.second;
		bool matches =
			key_db == db_id && (key_str == prefix || (key_str.size() > prefix.size() && key_str[prefix.size()] == ':' &&
													  key_str.compare(0, prefix.size(), prefix) == 0));
		if (matches) {
			it = cache_.erase(it);
		} else {
			++it;
		}
	}
}

void TokenCache::Clear() {
	std::lock_guard<std::mutex> lock(mutex_);
	cache_.clear();
}

//===----------------------------------------------------------------------===//
// ExtractErrorMessage - Extract plain message from DuckDB JSON exception
//===----------------------------------------------------------------------===//
static std::string ExtractErrorMessage(const std::exception &e) {
	// what() of a DuckDB exception is its JSON envelope; ErrorData parses it and unescapes the message.
	return ErrorData(e).RawMessage();
}

//===----------------------------------------------------------------------===//
// AcquireToken - Main entry point
//===----------------------------------------------------------------------===//

static TokenResult AcquireTokenFor(DatabaseInstance &db_instance, const std::string &secret_name,
								   const std::string &tenant_id_override, const AcquireRequest &request);

TokenResult AcquireToken(ClientContext &context, const std::string &secret_name, const std::string &tenant_id_override,
						 std::chrono::milliseconds budget) {
	AcquireRequest request;
	request.budget = budget;
	request.interrupted = [&context]() { return context.IsInterrupted(); };
	request.allow_interactive = true;
	return AcquireTokenFor(*context.db, secret_name, tenant_id_override, request);
}

TokenResult AcquireToken(DatabaseInstance &db_instance, const std::string &secret_name,
						 const std::string &tenant_id_override, bool allow_interactive,
						 std::chrono::milliseconds budget) {
	AcquireRequest request;
	request.budget = budget;
	request.allow_interactive = allow_interactive;
	return AcquireTokenFor(db_instance, secret_name, tenant_id_override, request);
}

static TokenResult AcquireTokenFor(DatabaseInstance &db_instance, const std::string &secret_name,
								   const std::string &tenant_id_override, const AcquireRequest &request) {
	// Spec 047 FR-012: cache lookups are namespaced by DatabaseInstance address
	// so two DuckDB instances sharing a secret name cannot alias each other's tokens.

	// Check cache first (include tenant in cache key for interactive auth)
	std::string cache_key = secret_name;
	if (!tenant_id_override.empty()) {
		cache_key += ":" + tenant_id_override;
	}

	std::string cached = TokenCache::Instance().GetToken(db_instance, cache_key);
	if (!cached.empty()) {
		return TokenResult::Success(cached,
									std::chrono::system_clock::now() + std::chrono::hours(1));	// Approximate expiry
	}

	try {
		// Read Azure secret
		AzureSecretInfo info = ReadAzureSecret(db_instance, secret_name);

		// Apply tenant_id override for interactive auth
		if (!tenant_id_override.empty()) {
			info.tenant_id = tenant_id_override;
		}

		// Spec 096 § D0: the secret's list of sources, run in order. The list
		// holds the one source today's dispatch would pick (PR 0).
		TokenRun run = RunTokenSources(MakeTokenSources(info), request);
		if (run.outcome.kind != TokenOutcomeKind::Token) {
			return TokenResult::Failure(run.outcome.reason);
		}
		TokenResult result = TokenResult::Success(run.outcome.access_token, run.outcome.expires_at);

		// Cache the token.
		// The cache's expiry must be the TOKEN's, not a guess: the CLI, env
		// and static-token paths used to store now + 3600 s, so a cache hit
		// proved the entry was young, not that the JWT was unexpired -- and a
		// token minted 55 minutes before it reached us walked straight into
		// the F7 hangup with a "valid" cache entry (spec 073 review). Every
		// Azure AD access token is a JWT with an exp; the fabricated lifetime
		// stays only for a token that does not parse as one.
		{
			JwtClaims claims = ParseJwtClaims(result.access_token);
			if (claims.valid && claims.exp > 0) {
				result.expires_at = std::chrono::system_clock::from_time_t(static_cast<time_t>(claims.exp));
			}
		}
		TokenCache::Instance().SetToken(db_instance, cache_key, result.access_token, result.expires_at);

		return result;
	} catch (const std::exception &e) {
		return TokenResult::Failure(ExtractErrorMessage(e));
	}
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
