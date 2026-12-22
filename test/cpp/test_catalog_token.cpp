// test/cpp/test_catalog_token.cpp
// Spec 096 PR 1b: a catalog's own token (§ D0b) and its binding (§ D6).
//
// No network: CatalogToken is built with a callable that returns stub sources,
// and a clock the test moves.

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "azure/azure_catalog_token.hpp"

using namespace duckdb::mssql::azure;
using std::chrono::seconds;
using std::chrono::system_clock;

#define ASSERT_TRUE(cond)                                                                    \
	do {                                                                                     \
		if (!(cond)) {                                                                       \
			std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << std::endl; \
			std::cerr << "  Condition is false: " #cond << std::endl;                        \
			std::abort();                                                                    \
		}                                                                                    \
	} while (0)

#define ASSERT_EQ(actual, expected)                                                          \
	do {                                                                                     \
		if (!((actual) == (expected))) {                                                     \
			std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << std::endl; \
			std::cerr << "  Expected: " << (expected) << std::endl;                          \
			std::cerr << "  Actual:   " << (actual) << std::endl;                            \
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
	for (; i + 2 < input.size(); i += 3) {
		unsigned n = (static_cast<unsigned char>(input[i]) << 16) | (static_cast<unsigned char>(input[i + 1]) << 8) |
					 static_cast<unsigned char>(input[i + 2]);
		out += CHARS[(n >> 18) & 63];
		out += CHARS[(n >> 12) & 63];
		out += CHARS[(n >> 6) & 63];
		out += CHARS[n & 63];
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

//! A JWT whose exp is `exp`, for principal `oid` in tenant `tid`; `nonce` makes two tokens differ.
static std::string Jwt(int64_t exp, const std::string &oid, const std::string &tid, int nonce = 0) {
	return Base64UrlEncode("{\"alg\":\"RS256\"}") + "." +
		   Base64UrlEncode("{\"aud\":\"https://database.windows.net/\",\"exp\":" + std::to_string(exp) + ",\"oid\":\"" +
						   oid + "\",\"tid\":\"" + tid + "\",\"n\":" + std::to_string(nonce) + "}") +
		   ".sig";
}

//! The test's clock and the token server: what the next acquisition answers.
//! A call takes its answer when it starts, under the mutex, so the test can
//! change the next answer while a held call is still in flight; a call can be
//! held at its start until the test releases it, so no test depends on timing.
struct World {
	system_clock::time_point now = system_clock::from_time_t(std::time(nullptr));
	std::string step = "service_principal";	 // not changed while a call runs
	std::atomic<int> calls{0};
	std::atomic<int> sleep_ms{0};
	std::atomic<bool> last_allow_interactive{false};
	std::vector<std::string> warnings;	// written by the thread whose refill failed, read after joins

	std::mutex mutex;
	std::condition_variable changed;
	TokenOutcome next = TokenOutcome::Failed("not set");
	int started = 0;	 // calls that took their answer
	int hold_call = -1;	 // the index of the call held at its start
	bool released = false;

	int64_t In(int s) const {
		return static_cast<int64_t>(system_clock::to_time_t(now)) + s;
	}
	void Set(const TokenOutcome &outcome) {
		std::lock_guard<std::mutex> lock(mutex);
		next = outcome;
	}
	void Answer(const std::string &token) {
		Set(TokenOutcome::Token(token, system_clock::time_point()));
	}
	TokenOutcome Next() {
		std::lock_guard<std::mutex> lock(mutex);
		return next;
	}
	//! The next call takes its answer, then waits for Release.
	void HoldNextCall() {
		std::lock_guard<std::mutex> lock(mutex);
		hold_call = started;
		released = false;
	}
	//! Until the held call has taken its answer.
	void WaitHeld() {
		std::unique_lock<std::mutex> lock(mutex);
		changed.wait(lock, [this]() { return started > hold_call; });
	}
	void Release() {
		std::lock_guard<std::mutex> lock(mutex);
		released = true;
		changed.notify_all();
	}
	//! Called by a source: the answer, taken at the start; held if it is the held call.
	TokenOutcome Take() {
		std::unique_lock<std::mutex> lock(mutex);
		const int index = started++;
		TokenOutcome outcome = next;
		changed.notify_all();
		if (index == hold_call) {
			changed.wait(lock, [this]() { return released; });
		}
		return outcome;
	}
};

//! `f` must return within two seconds: a login that waited on another lane would not.
template <class F>
static auto WithinTwoSeconds(F f) -> decltype(f()) {
	auto future = std::async(std::launch::async, f);
	ASSERT_TRUE(future.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	return future.get();
}

class StubSource : public TokenSource {
public:
	explicit StubSource(World *world) : world_(world) {}
	const char *Name() const override {
		return world_->step.c_str();
	}
	TokenOutcome Acquire(const SourceCall &call) override {
		world_->last_allow_interactive = call.allow_interactive;
		world_->calls++;
		TokenOutcome outcome = world_->Take();
		if (world_->sleep_ms > 0) {
			std::this_thread::sleep_for(std::chrono::milliseconds(world_->sleep_ms.load()));
		}
		return outcome;
	}

private:
	World *world_;
};

static std::shared_ptr<CatalogToken> Make(World &world, const std::string &catalog = "") {
	return std::make_shared<CatalogToken>(
		"s",
		[&world]() {
			TokenSourceList list;
			list.emplace_back(new StubSource(&world));
			return list;
		},
		[&world](const std::string &message) { world.warnings.push_back(message); }, [&world]() { return world.now; },
		catalog);
}

static AcquireRequest RenewRequest() {
	AcquireRequest request;
	request.budget = std::chrono::seconds(10);
	request.allow_interactive = true;
	return request;
}

static const std::chrono::milliseconds BUDGET = std::chrono::seconds(10);

//==============================================================================
// Get's table
//==============================================================================

static void test_outside_margin_returns_held() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(3600), "o1", "t1"));
	auto first = token->Get(BUDGET);  // none held: acquires
	ASSERT_TRUE(first.success);
	ASSERT_EQ(w.calls.load(), 1);
	w.now += seconds(600);
	auto second = token->Get(BUDGET);
	ASSERT_TRUE(second.success);
	ASSERT_EQ(second.access_token, first.access_token);
	ASSERT_EQ(w.calls.load(), 1);
	ASSERT_TRUE(token->IsBound());
	ASSERT_EQ(token->BoundStep(), std::string("service_principal"));
	std::cout << "  get: outside the margin, the held token, no acquisition" << std::endl;
}

static void test_inside_margin_refreshes() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(600), "o1", "t1", 1));
	auto first = token->Get(BUDGET);
	w.now += seconds(400);	// 200 s left: inside the margin
	w.Answer(Jwt(w.In(3600), "o1", "t1", 2));
	auto second = token->Get(BUDGET);
	ASSERT_TRUE(second.success);
	ASSERT_TRUE(second.access_token != first.access_token);
	ASSERT_EQ(w.calls.load(), 2);
	std::cout << "  get: inside the margin, refreshed" << std::endl;
}

static void test_absorbed_failure_and_pause() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(600), "o1", "t1"));
	auto held = token->Get(BUDGET);
	w.now += seconds(400);	// 200 s left
	w.Set(TokenOutcome::Failed("Azure AD error: throttled"));
	auto absorbed = token->Get(BUDGET);
	ASSERT_TRUE(absorbed.success);
	ASSERT_EQ(absorbed.access_token, held.access_token);
	ASSERT_EQ(w.calls.load(), 2);
	ASSERT_EQ(w.warnings.size(), static_cast<size_t>(1));
	ASSERT_TRUE(Contains(w.warnings[0], "throttled"));

	// within 30 s: the source is not asked
	w.now += seconds(20);
	ASSERT_TRUE(token->Get(BUDGET).success);
	ASSERT_EQ(w.calls.load(), 2);
	// after 30 s: asked again, absorbed again
	w.now += seconds(15);
	ASSERT_TRUE(token->Get(BUDGET).success);
	ASSERT_EQ(w.calls.load(), 3);
	ASSERT_EQ(w.warnings.size(), static_cast<size_t>(2));

	// in the last minute the pause does not hold Get back, and a failure is the login's
	w.now += seconds(110);	// 55 s left, 10 s after the last attempt
	auto last = token->Get(BUDGET);
	ASSERT_TRUE(!last.success);
	ASSERT_TRUE(Contains(last.error_message, "throttled"));
	ASSERT_EQ(w.calls.load(), 4);
	std::cout << "  get: a failed refresh absorbed, 30 s pause, not in the last minute" << std::endl;
}

static void test_none_held_failure_is_the_login_s() {
	World w;
	auto token = Make(w);
	w.Set(TokenOutcome::Failed("invalid client secret"));
	auto first = token->Get(BUDGET);
	ASSERT_TRUE(!first.success);
	ASSERT_EQ(first.error_message, std::string("invalid client secret"));
	ASSERT_TRUE(!token->IsBound());
	// the next login tries again: no pause without a held token
	auto second = token->Get(BUDGET);
	ASSERT_TRUE(!second.success);
	ASSERT_EQ(w.calls.load(), 2);
	ASSERT_TRUE(w.warnings.empty());
	std::cout << "  get: none held, a failure is the login's, the next one tries again" << std::endl;
}

//==============================================================================
// One refill at a time
//==============================================================================

static void test_first_logins_share_one_acquisition() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(3600), "o1", "t1"));
	w.sleep_ms = 100;
	std::vector<std::thread> logins;
	std::atomic<int> ok{0};
	for (int i = 0; i < 8; i++) {
		logins.emplace_back([&]() {
			if (token->Get(BUDGET).success) {
				ok++;
			}
		});
	}
	for (auto &t : logins) {
		t.join();
	}
	ASSERT_EQ(ok.load(), 8);
	ASSERT_EQ(w.calls.load(), 1);
	std::cout << "  refill: eight first logins, one acquisition" << std::endl;
}

static void test_login_beside_working_token_never_waits() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(600), "o1", "t1", 1));
	auto held = token->Get(BUDGET);
	w.now += seconds(400);	// 200 s left: the next Get leads a refill
	w.Answer(Jwt(w.In(3600), "o1", "t1", 2));
	w.HoldNextCall();
	std::thread leader([&]() { token->Get(BUDGET); });
	w.WaitHeld();  // the refill is in flight
	auto beside = WithinTwoSeconds([&]() { return token->Get(BUDGET); });
	w.Release();
	leader.join();
	ASSERT_TRUE(beside.success);
	ASSERT_EQ(beside.access_token, held.access_token);
	ASSERT_EQ(w.calls.load(), 2);
	std::cout << "  refill: a login beside a working token takes it at once" << std::endl;
}

//==============================================================================
// The binding (§ D6)
//==============================================================================

static void test_principal_change_refused() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(600), "o1", "t1"));
	ASSERT_TRUE(token->Get(BUDGET).success);
	w.now += seconds(400);
	// another oid: refused, not absorbed beside the held token, not kept
	w.Answer(Jwt(w.In(3600), "o2", "t1"));
	auto changed = token->Get(BUDGET);
	ASSERT_TRUE(!changed.success);
	ASSERT_TRUE(Contains(changed.error_message, "another principal"));
	ASSERT_TRUE(Contains(changed.error_message, "'oid'"));
	ASSERT_TRUE(w.warnings.empty());
	// the next login fails the same way
	auto again = token->Get(BUDGET);
	ASSERT_TRUE(!again.success);
	ASSERT_TRUE(Contains(again.error_message, "another principal"));
	// another tid
	w.Answer(Jwt(w.In(3600), "o1", "t2"));
	ASSERT_TRUE(Contains(token->Get(BUDGET).error_message, "'tid'"));
	// a token that is not a JWT after one that carried the claims: refused
	w.Answer("opaque");
	ASSERT_TRUE(Contains(token->Get(BUDGET).error_message, "another principal"));
	// the same principal with new credentials: accepted
	w.Answer(Jwt(w.In(3600), "o1", "t1", 9));
	ASSERT_TRUE(token->Get(BUDGET).success);
	std::cout << "  binding: another oid / tid / no JWT refused and not kept; the same principal passes" << std::endl;
}

static void test_first_token_not_a_jwt_has_no_principal() {
	World w;
	auto token = Make(w);
	w.Set(TokenOutcome::Token("opaque-1", w.now + seconds(600)));
	ASSERT_TRUE(token->Get(BUDGET).success);
	w.now += seconds(400);
	w.Answer(Jwt(w.In(3600), "o2", "t2"));
	ASSERT_TRUE(token->Get(BUDGET).success);
	std::cout << "  binding: a first token that is not a JWT binds no principal" << std::endl;
}

static void test_step_change_refused_without_calling() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(600), "o1", "t1"));
	ASSERT_TRUE(token->Get(BUDGET).success);
	w.now += seconds(400);
	w.step = "cli";	 // the secret was replaced: its one entry is another step now
	auto changed = token->Get(BUDGET);
	ASSERT_TRUE(!changed.success);
	ASSERT_TRUE(Contains(changed.error_message, "the secret changed"));
	ASSERT_TRUE(Contains(changed.error_message, "DETACH and ATTACH"));
	ASSERT_EQ(w.calls.load(), 1);  // not run
	std::cout << "  binding: another step refused by name, its source not called" << std::endl;
}

static void test_attach_acquire_binds_and_prompts() {
	World w;
	int prompts = 0;
	class PromptSource : public TokenSource {
	public:
		PromptSource(World *w, int *p) : w_(w), p_(p) {}
		const char *Name() const override {
			return "interactive";
		}
		TokenOutcome Acquire(const SourceCall &call) override {
			(*p_) += call.allow_interactive ? 1 : 0;
			return w_->Next();
		}
		World *w_;
		int *p_;
	};
	auto token = std::make_shared<CatalogToken>(
		"s",
		[&]() {
			TokenSourceList list;
			list.emplace_back(new PromptSource(&w, &prompts));
			return list;
		},
		nullptr, [&w]() { return w.now; });
	w.Answer(Jwt(w.In(3600), "o1", "t1"));
	AcquireRequest request;
	request.budget = BUDGET;
	request.allow_interactive = true;
	ASSERT_TRUE(token->Acquire(request).success);
	ASSERT_EQ(prompts, 1);
	ASSERT_EQ(token->BoundStep(), std::string("interactive"));
	// a pool login past the margin may not prompt
	w.now += seconds(3400);
	token->Get(BUDGET);
	ASSERT_EQ(prompts, 1);
	std::cout << "  attach: Acquire may prompt and binds; a pool login may not" << std::endl;
}

static void test_two_catalogs_never_share() {
	World a, b;
	auto ta = Make(a);
	auto tb = Make(b);
	a.Answer(Jwt(a.In(3600), "o1", "t1"));
	b.Answer(Jwt(b.In(3600), "o2", "t2"));
	ASSERT_TRUE(ta->Get(BUDGET).access_token != tb->Get(BUDGET).access_token);
	ASSERT_EQ(a.calls.load(), 1);
	ASSERT_EQ(b.calls.load(), 1);
	std::cout << "  two catalogs on one secret: each acquires its own" << std::endl;
}

static void test_secret_can_prompt() {
	AzureSecretInfo s;
	s.provider = "credential_chain";
	s.chain = "cli;interactive";
	ASSERT_TRUE(SecretCanPrompt(s));
	s.chain = "interactive";
	ASSERT_TRUE(SecretCanPrompt(s));
	s.chain = "cli;env";
	ASSERT_TRUE(!SecretCanPrompt(s));
	s.chain = "";
	ASSERT_TRUE(!SecretCanPrompt(s));
	s.provider = "service_principal";
	s.chain = "interactive";
	ASSERT_TRUE(!SecretCanPrompt(s));
	s.provider = "access_token";
	ASSERT_TRUE(!SecretCanPrompt(s));
	std::cout << "  lazy_validation: 'can prompt' read from the secret as written" << std::endl;
}

//==============================================================================
// PR 1c: the renewal (§ D0c)
//==============================================================================

static void test_renew_before_first_login_refused() {
	World w;
	auto token = Make(w);
	auto renewed = token->Renew(RenewRequest(), 1);
	ASSERT_TRUE(!renewed.success);
	ASSERT_TRUE(Contains(renewed.error_message, "has not logged in yet"));
	ASSERT_EQ(w.calls.load(), 0);
	std::cout << "  renew: before the first token, refused by name, nothing acquired" << std::endl;
}

static void test_renew_signs_interactive_back_in() {
	World w;
	w.step = "interactive";
	auto token = Make(w, "db");
	w.Answer(Jwt(w.In(600), "o1", "t1", 1));
	ASSERT_TRUE(token->Acquire(RenewRequest()).success);
	// expired: a pool login is refused, naming the way back
	w.now += seconds(700);
	w.Set(TokenOutcome::Failed(
		"Azure AD token for secret 's' has expired and its credential chain needs "
		"interactive authentication, which cannot run from a pooled connection; DETACH "
		"and ATTACH to authenticate again"));
	auto refused = token->Get(BUDGET);
	ASSERT_TRUE(!refused.success);
	ASSERT_TRUE(
		Contains(refused.error_message, "run mssql_azure_renew_token('db') to sign in again, or DETACH and ATTACH"));
	// the renewal prompts and succeeds; the next login takes its token
	w.Answer(Jwt(w.In(3600), "o1", "t1", 2));
	auto renewed = token->Renew(RenewRequest(), 7);
	ASSERT_TRUE(renewed.success);
	ASSERT_TRUE(w.last_allow_interactive);
	auto next = token->Get(BUDGET);
	ASSERT_TRUE(next.success);
	ASSERT_EQ(next.access_token, renewed.access_token);
	auto held = token->HeldNow();
	ASSERT_EQ(held.step, std::string("interactive"));
	ASSERT_EQ(held.oid, std::string("o1"));
	ASSERT_EQ(held.tid, std::string("t1"));
	std::cout << "  renew: an expired interactive catalog signed back in; the refusal names the function" << std::endl;
}

static void test_renew_token_replaces_even_if_earlier() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(3600), "o1", "t1", 1));
	ASSERT_TRUE(token->Get(BUDGET).success);
	w.Answer(Jwt(w.In(1800), "o1", "t1", 2));  // expires earlier than the held one
	auto renewed = token->Renew(RenewRequest(), 1);
	ASSERT_TRUE(renewed.success);
	ASSERT_EQ(token->Get(BUDGET).access_token, renewed.access_token);
	std::cout << "  renew: its token is held even when it expires earlier" << std::endl;
}

static void test_renew_other_principal_or_failure_keeps_held() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(3600), "o1", "t1", 1));
	auto held = token->Get(BUDGET);
	w.Answer(Jwt(w.In(3600), "o2", "t1", 2));
	auto other = token->Renew(RenewRequest(), 1);
	ASSERT_TRUE(!other.success);
	ASSERT_TRUE(Contains(other.error_message, "another principal"));
	ASSERT_EQ(token->Get(BUDGET).access_token, held.access_token);
	w.Set(TokenOutcome::Failed("Azure AD error: nope"));
	ASSERT_TRUE(!token->Renew(RenewRequest(), 2).success);
	ASSERT_EQ(token->Get(BUDGET).access_token, held.access_token);
	std::cout << "  renew: another principal or a failure leaves the held token" << std::endl;
}

static void test_one_statement_renews_once() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(3600), "o1", "t1", 1));
	ASSERT_TRUE(token->Get(BUDGET).success);
	const int before = w.calls.load();
	w.Answer(Jwt(w.In(3600), "o1", "t1", 2));
	// ten calls of one statement, one after another: one acquisition, one result
	std::string first;
	for (int i = 0; i < 10; i++) {
		auto r = token->Renew(RenewRequest(), 42);
		ASSERT_TRUE(r.success);
		if (i == 0) {
			first = r.access_token;
		}
		ASSERT_EQ(r.access_token, first);
	}
	ASSERT_EQ(w.calls.load(), before + 1);
	// spread over threads, the statement still renews once
	w.Answer(Jwt(w.In(3600), "o1", "t1", 3));
	w.HoldNextCall();
	std::vector<std::thread> calls;
	std::atomic<int> ok{0};
	for (int i = 0; i < 6; i++) {
		calls.emplace_back([&]() {
			if (token->Renew(RenewRequest(), 43).success) {
				ok++;
			}
		});
	}
	// another statement while statement 43's renewal is held in flight: refused by name
	w.WaitHeld();
	auto other = WithinTwoSeconds([&]() { return token->Renew(RenewRequest(), 44); });
	w.Release();
	for (auto &t : calls) {
		t.join();
	}
	ASSERT_EQ(ok.load(), 6);
	ASSERT_EQ(w.calls.load(), before + 2);
	ASSERT_TRUE(!other.success);
	ASSERT_TRUE(Contains(other.error_message, "already running"));
	// another statement afterwards renews
	ASSERT_TRUE(token->Renew(RenewRequest(), 45).success);
	ASSERT_EQ(w.calls.load(), before + 3);
	std::cout << "  renew: one statement renews once (one thread or several); another is refused, then renews"
			  << std::endl;
}

static void test_refill_token_expiring_earlier_dropped() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(600), "o1", "t1", 1));
	ASSERT_TRUE(token->Get(BUDGET).success);
	w.now += seconds(400);	// inside the margin: the next Get leads a refill
	const std::string refill_token = Jwt(w.In(1000), "o1", "t1", 2);
	w.Answer(refill_token);
	w.HoldNextCall();
	std::string refill_got;
	std::thread refill([&]() { refill_got = token->Get(BUDGET).access_token; });
	w.WaitHeld();  // the refill took token 2 (expires at +1000 s) and is in flight
	// meanwhile a renewal stores token 3, which expires later
	w.Answer(Jwt(w.In(3600), "o1", "t1", 3));
	auto renewed = token->Renew(RenewRequest(), 1);
	ASSERT_TRUE(renewed.success);
	ASSERT_TRUE(renewed.access_token != refill_token);
	w.Release();
	refill.join();
	ASSERT_EQ(refill_got, renewed.access_token);  // its login is handed what is held
	// the refill's token, expiring earlier, was not stored
	ASSERT_EQ(token->Get(BUDGET).access_token, renewed.access_token);
	std::cout << "  lanes: a refill's token expiring before the renewal's is dropped" << std::endl;
}

static void test_refill_beside_renewal_does_not_wait() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(3600), "o1", "t1", 1));
	auto held = token->Get(BUDGET);
	w.HoldNextCall();
	std::thread renewal([&]() { token->Renew(RenewRequest(), 9); });
	w.WaitHeld();  // the renewal is in flight
	auto login = WithinTwoSeconds([&]() { return token->Get(BUDGET); });
	w.Release();
	renewal.join();
	ASSERT_TRUE(login.success);
	ASSERT_EQ(login.access_token, held.access_token);
	std::cout << "  lanes: a login beside a renewal in progress takes the held token at once" << std::endl;
}

int main() {
	std::cout << "Spec 096 PR 1b / 1c: CatalogToken" << std::endl;
	test_outside_margin_returns_held();
	test_inside_margin_refreshes();
	test_absorbed_failure_and_pause();
	test_none_held_failure_is_the_login_s();
	test_first_logins_share_one_acquisition();
	test_login_beside_working_token_never_waits();
	test_principal_change_refused();
	test_first_token_not_a_jwt_has_no_principal();
	test_step_change_refused_without_calling();
	test_attach_acquire_binds_and_prompts();
	test_two_catalogs_never_share();
	test_secret_can_prompt();
	test_renew_before_first_login_refused();
	test_renew_signs_interactive_back_in();
	test_renew_token_replaces_even_if_earlier();
	test_renew_other_principal_or_failure_keeps_held();
	test_one_statement_renews_once();
	test_refill_token_expiring_earlier_dropped();
	test_refill_beside_renewal_does_not_wait();
	std::cout << "ALL CATALOG TOKEN TESTS PASSED" << std::endl;
	return 0;
}
