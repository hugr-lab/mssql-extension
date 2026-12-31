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
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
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
	std::function<void()> on_acquire;	// run inside the acquisition, before its answer is taken
	std::function<void()> on_secret;	// run where the secret is read
	bool silent = false;				// no answer: a call fails at its deadline
	std::vector<SourceMode> modes;		// what each list was asked for; under the mutex
	std::vector<std::string> warnings;	// written by the thread whose refill failed, read after joins

	std::function<TokenSourceList()> make_list;	 // the list, when it is not the one stub
	std::vector<std::string> log;				 // under the mutex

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
		if (world_->on_acquire) {
			world_->on_acquire();
		}
		TokenOutcome outcome = world_->Take();
		if (world_->sleep_ms > 0) {
			std::this_thread::sleep_for(std::chrono::milliseconds(world_->sleep_ms.load()));
		}
		if (world_->silent) {
			std::this_thread::sleep_until(call.deadline);
			return TokenOutcome::Failed("no answer");
		}
		return outcome;
	}

private:
	World *world_;
};

static std::shared_ptr<CatalogToken> Make(World &world, const std::string &catalog = "") {
	return std::make_shared<CatalogToken>(
		"s",
		[&world](SourceMode mode) {
			{
				std::lock_guard<std::mutex> lock(world.mutex);
				world.modes.push_back(mode);
			}
			if (world.on_secret) {
				world.on_secret();
			}
			TokenSourceList list;
			if (world.make_list) {
				return world.make_list();
			}
			list.emplace_back(new StubSource(&world));
			return list;
		},
		[&world](const std::string &message) { world.warnings.push_back(message); }, [&world]() { return world.now; },
		catalog,
		[&world](const std::string &message) {
			std::lock_guard<std::mutex> lock(world.mutex);
			world.log.push_back(message);
		});
}

static AcquireRequest RenewRequest() {
	AcquireRequest request;
	request.budget = std::chrono::seconds(10);
	request.allow_interactive = true;
	return request;
}

static const std::chrono::milliseconds BUDGET = std::chrono::seconds(10);

//! Waits until `ready`; a test that would wait for good fails after 20 s.
static void WaitFor(const std::function<bool()> &ready) {
	const auto end = std::chrono::steady_clock::now() + seconds(20);
	while (!ready()) {
		ASSERT_TRUE(std::chrono::steady_clock::now() < end);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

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
	ASSERT_TRUE(!w.last_allow_interactive);
	ASSERT_TRUE(token->IsBound());
	ASSERT_EQ(token->GetBoundStep(), std::string("service_principal"));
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

//! Spec 096 PR 2 (§ D4): an endpoint with a cache of its own hands out the same
//! token until it expires. Inside the margin it is asked once in 30 s, not at
//! every login; in the last minute at every one.
static void test_same_token_inside_margin_asked_once_in_30_s() {
	for (bool at_attach : {false, true}) {
		World w;
		auto token = Make(w);
		const std::string cached = Jwt(w.In(200), "o1", "t1");	// arrives inside the margin
		w.Answer(cached);
		ASSERT_TRUE((at_attach ? token->Acquire(RenewRequest()) : token->Get(BUDGET)).success);
		ASSERT_EQ(w.calls.load(), 1);
		for (int i = 0; i < 5; i++) {
			auto held = token->Get(BUDGET);
			ASSERT_TRUE(held.success);
			ASSERT_EQ(held.access_token, cached);
		}
		ASSERT_EQ(w.calls.load(), 1);
		w.now += seconds(29);
		ASSERT_TRUE(token->Get(BUDGET).success);
		ASSERT_EQ(w.calls.load(), 1);
		w.now += seconds(2);  // 169 s left; the same token comes back
		ASSERT_TRUE(token->Get(BUDGET).success);
		ASSERT_TRUE(token->Get(BUDGET).success);
		ASSERT_EQ(w.calls.load(), 2);
		w.now += seconds(90);  // 79 s left: asked, and paused again
		ASSERT_TRUE(token->Get(BUDGET).success);
		ASSERT_EQ(w.calls.load(), 3);
		w.now += seconds(20);  // 59 s left, inside the pause: it does not hold the login back
		const std::string fresh = Jwt(w.In(86700), "o1", "t1", 2);
		w.Answer(fresh);
		auto last = token->Get(BUDGET);
		ASSERT_TRUE(last.success);
		ASSERT_EQ(last.access_token, fresh);
		ASSERT_EQ(w.calls.load(), 4);
		ASSERT_TRUE(w.warnings.empty());
	}
	std::cout << "  get: a token that arrives inside the margin is asked for again once in 30 s" << std::endl;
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
	w.now += seconds(100);	// 65 s left
	ASSERT_TRUE(token->Get(BUDGET).success);
	ASSERT_EQ(w.calls.load(), 4);
	w.now += seconds(10);  // 55 s left, 10 s into the pause
	auto last = token->Get(BUDGET);
	ASSERT_TRUE(!last.success);
	ASSERT_TRUE(Contains(last.error_message, "throttled"));
	ASSERT_EQ(w.calls.load(), 5);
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

//! A refill's token with less than a minute left is every waiter's, not its leader's alone.
static void test_waiters_get_a_last_minute_token() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(30), "o1", "t1"));
	w.sleep_ms = 200;
	std::vector<std::thread> logins;
	std::atomic<int> ok{0};
	for (int i = 0; i < 8; i++) {
		logins.emplace_back([&]() {
			auto result = token->Get(BUDGET);
			if (result.success && !result.access_token.empty()) {
				ok++;
			}
		});
	}
	for (auto &t : logins) {
		t.join();
	}
	ASSERT_EQ(ok.load(), 8);
	std::cout << "  refill: a token with 30 s left is handed to all eight logins" << std::endl;
}

//! A refill that hangs (a stuck `az`) with no token held: `leader` runs until Release.
struct HungRefill {
	HungRefill(World &world, const std::shared_ptr<CatalogToken> &token) {
		world.on_acquire = [this]() {
			if (!taken.exchange(true)) {  // the first call alone
				held = true;
				WaitFor([this]() { return release.load(); });
			}
		};
		leader = std::thread([this, token]() { result = token->Get(BUDGET); });
		WaitFor([this]() { return held.load(); });
	}
	void Release() {
		release = true;
		leader.join();
	}
	std::atomic<bool> taken{false};
	std::atomic<bool> held{false};
	std::atomic<bool> release{false};
	TokenResult result = TokenResult::Failure("");
	std::thread leader;
};

static const std::chrono::milliseconds SHORT_BUDGET = std::chrono::milliseconds(500);

static void test_wait_for_hung_refill_is_bounded() {
	World w;
	auto token = Make(w);
	HungRefill hung(w, token);
	// a login with a long budget waits; the one whose budget ends first acquires, and its token serves both
	TokenResult patient = TokenResult::Failure("");
	std::thread waiting([&]() { patient = token->Get(std::chrono::seconds(60)); });
	const std::string own_token = Jwt(w.In(3600), "o1", "t1", 1);
	w.Answer(own_token);
	const auto start = std::chrono::steady_clock::now();
	auto own = token->Get(SHORT_BUDGET);
	ASSERT_TRUE(std::chrono::steady_clock::now() - start >= SHORT_BUDGET);
	ASSERT_TRUE(own.success);
	ASSERT_EQ(own.access_token, own_token);
	ASSERT_TRUE(!w.last_allow_interactive);	 // a pool login never prompts, outside the lane neither
	waiting.join();							 // the refill still hangs
	ASSERT_TRUE(patient.success);
	ASSERT_EQ(patient.access_token, own_token);
	ASSERT_EQ(w.calls.load(), 2);
	// the refill ends at last, with a token that expires earlier: the held one stays, for its login too
	w.Answer(Jwt(w.In(1800), "o1", "t1", 2));
	hung.Release();
	ASSERT_TRUE(hung.result.success);
	ASSERT_EQ(hung.result.access_token, own_token);
	ASSERT_EQ(token->Get(BUDGET).access_token, own_token);
	ASSERT_EQ(w.calls.load(), 2);
	std::cout << "  refill: one that hangs holds a login for its budget, then the login acquires" << std::endl;
}

//! The catalog's first token came from the login that stopped waiting: the late refill is held to it.
static void test_late_refill_is_checked_against_the_binding() {
	World w;
	auto token = Make(w);
	HungRefill hung(w, token);
	const std::string own_token = Jwt(w.In(3600), "o1", "t1", 1);
	w.Answer(own_token);
	ASSERT_TRUE(token->Get(SHORT_BUDGET).success);
	w.Answer(Jwt(w.In(7200), "o2", "t1", 2));  // expires later, but of another principal
	hung.Release();
	ASSERT_TRUE(!hung.result.success);
	ASSERT_TRUE(Contains(hung.result.error_message, "another principal"));
	ASSERT_EQ(token->Get(BUDGET).access_token, own_token);
	std::cout << "  refill: one that ends after the first token is checked against its principal" << std::endl;
}

//! Azure AD does not answer: the logins that wait take the refill's failure, they do not give up just before it.
static void test_silent_source_is_asked_once() {
	World w;
	auto token = Make(w);
	w.silent = true;
	w.on_secret = []() { std::this_thread::sleep_for(std::chrono::milliseconds(20)); };
	std::vector<std::thread> logins;
	std::atomic<int> failed{0};
	for (int i = 0; i < 8; i++) {
		logins.emplace_back([&]() {
			auto result = token->Get(SHORT_BUDGET);
			if (!result.success && result.error_message == "no answer") {
				failed++;
			}
		});
	}
	for (auto &t : logins) {
		t.join();
	}
	ASSERT_EQ(failed.load(), 8);
	ASSERT_EQ(w.calls.load(), 1);
	std::cout << "  refill: a source that never answers is asked once for eight logins" << std::endl;
}

//! A login's own acquisition fails after another's stored a token: that token, and a warning.
static void test_own_failure_beside_a_token_stored_meanwhile() {
	World w;
	auto token = Make(w);
	HungRefill hung(w, token);
	const std::string late_token = Jwt(w.In(3600), "o1", "t1", 1);
	std::atomic<bool> go{false};
	w.on_secret = [&]() {  // this login's alone: the refill has read it
		go = true;
		WaitFor([&]() { return token->IsBound(); });
		w.Set(TokenOutcome::Failed("throttled"));
	};
	TokenResult own = TokenResult::Failure("");
	std::thread login([&]() { own = token->Get(SHORT_BUDGET); });
	WaitFor([&]() { return go.load(); });
	w.Answer(late_token);
	hung.Release();
	login.join();
	ASSERT_TRUE(own.success);
	ASSERT_EQ(own.access_token, late_token);
	ASSERT_EQ(w.warnings.size(), static_cast<size_t>(1));
	ASSERT_TRUE(Contains(w.warnings[0], "throttled"));
	std::cout << "  refill: a login's own failure beside a token stored meanwhile is a warning" << std::endl;
}

static void test_own_acquisition_failure() {
	World w;
	auto token = Make(w);
	HungRefill hung(w, token);
	w.Set(TokenOutcome::Failed("throttled"));
	auto own = token->Get(SHORT_BUDGET);
	ASSERT_TRUE(!own.success);
	ASSERT_EQ(own.error_message, std::string("throttled"));
	const std::string late_token = Jwt(w.In(3600), "o1", "t1", 1);
	w.Answer(late_token);
	hung.Release();
	ASSERT_TRUE(hung.result.success);
	ASSERT_EQ(token->Get(BUDGET).access_token, late_token);	 // no pause, and the refill's token is held
	ASSERT_EQ(w.calls.load(), 2);
	std::cout << "  refill: a login's own acquisition that fails is its failure, the lane goes on" << std::endl;
}

//! Refills one after another, with no pause between them: a login woken by one meets the next already running. What it
//! gets is the refill's it waited for.
static void test_waiters_of_back_to_back_refills() {
	for (bool succeeds : {true, false}) {
		World w;
		auto token = Make(w);
		if (succeeds) {
			w.Answer(Jwt(w.In(30), "o1", "t1"));  // always in its last minute: every Get refills or waits
		} else {
			w.Set(TokenOutcome::Failed("invalid client secret"));
		}
		w.sleep_ms = 1;
		std::atomic<int> wrong{0};
		std::vector<std::thread> logins;
		for (int i = 0; i < 16; i++) {
			logins.emplace_back([&]() {
				for (int k = 0; k < 100; k++) {
					auto result = token->Get(BUDGET);
					const bool right = succeeds ? result.success && !result.access_token.empty()
												: !result.success && result.error_message == "invalid client secret";
					if (!right) {
						wrong++;
					}
				}
			});
		}
		for (auto &t : logins) {
			t.join();
		}
		ASSERT_EQ(wrong.load(), 0);
	}
	std::cout << "  refill: one after another, each waiter gets its own refill's answer" << std::endl;
}

//! A statement's Ctrl-C ends its own login's acquisition or wait, and no other's (§ D1).
static void test_interrupts_of_a_login() {
	// a login that waits: it leaves, the refill goes on
	World w;
	auto token = Make(w);
	{
		HungRefill hung(w, token);
		std::atomic<int> asked{0};
		auto stopped = WithinTwoSeconds([&]() { return token->Get(BUDGET, [&]() { return ++asked > 2; }); });
		ASSERT_TRUE(!stopped.success);
		ASSERT_EQ(stopped.error_message, std::string("interrupted"));
		ASSERT_EQ(w.calls.load(), 1);
		w.Answer(Jwt(w.In(600), "o1", "t1"));
		hung.Release();
		ASSERT_TRUE(hung.result.success);
	}

	// the login that leads: the one waiting for it asks for itself, and gets its token
	w.now += seconds(3600);
	std::atomic<bool> stop{false};
	std::atomic<bool> leading{false};
	w.Set(TokenOutcome::Failed("interrupted"));
	w.on_acquire = [&]() {
		if (!leading.exchange(true)) {
			WaitFor([&]() { return stop.load(); });
		} else {
			w.Answer(Jwt(w.In(3600), "o1", "t1", 2));
		}
	};
	TokenResult led = TokenResult::Success("", system_clock::time_point());
	TokenResult waited = TokenResult::Failure("");
	std::thread leader([&]() { led = token->Get(BUDGET, [&]() { return stop.load(); }); });
	WaitFor([&]() { return leading.load(); });
	std::thread waiter([&]() { waited = token->Get(BUDGET); });
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	stop = true;
	leader.join();
	waiter.join();
	ASSERT_TRUE(!led.success);
	ASSERT_TRUE(waited.success);
	ASSERT_EQ(waited.access_token, Jwt(w.In(3600), "o1", "t1", 2));

	// beside a working token: no pause and no warning, the next login asks again
	w.now += seconds(3600 - 200);
	const int before = w.calls;
	w.on_acquire = nullptr;
	w.Set(TokenOutcome::Failed("interrupted"));
	ASSERT_TRUE(!token->Get(BUDGET, []() { return true; }).success);
	ASSERT_TRUE(w.warnings.empty());
	w.Answer(Jwt(w.In(3600), "o1", "t1", 3));
	ASSERT_EQ(token->Get(BUDGET).access_token, Jwt(w.In(3600), "o1", "t1", 3));
	ASSERT_EQ(w.calls.load(), before + 2);
	std::cout << "  an interrupt ends its own login alone" << std::endl;
}

//! 90 s left when the refill starts, 50 s when it fails: no longer a token to go on with, for a waiter either.
static void test_failure_judged_when_the_refill_ends() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(600), "o1", "t1"));
	ASSERT_TRUE(token->Get(BUDGET).success);
	w.now += seconds(510);
	w.Set(TokenOutcome::Failed("throttled"));
	std::atomic<bool> moved{false};
	std::atomic<bool> release{false};
	w.on_acquire = [&]() {
		if (!moved) {
			w.now += seconds(40);
			moved = true;
			WaitFor([&]() { return release.load(); });
		}
	};
	TokenResult led = TokenResult::Success("", system_clock::time_point());
	TokenResult waited = led;
	std::thread leader([&]() { led = token->Get(BUDGET); });
	WaitFor([&]() { return moved.load(); });
	std::thread waiter([&]() { waited = token->Get(BUDGET); });
	std::this_thread::sleep_for(std::chrono::milliseconds(50));	 // late, it leads a refill that fails alike
	release = true;
	leader.join();
	waiter.join();
	ASSERT_TRUE(!led.success);
	ASSERT_TRUE(!waited.success);
	ASSERT_TRUE(Contains(waited.error_message, "throttled"));
	ASSERT_TRUE(w.warnings.empty());
	std::cout << "  refill: a failure is judged by what is left when the refill ends" << std::endl;
}

//! What leaves a refill as an exception ends it: its waiters wake with a failure, the next login asks again.
static void test_exception_ends_the_refill() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(600), "o1", "t1"));
	ASSERT_TRUE(token->Get(BUDGET).success);  // the refill before it succeeded
	w.now += seconds(3600);					  // and its token has expired
	std::atomic<bool> release{false};
	w.on_acquire = [&]() {
		WaitFor([&]() { return release.load(); });
		throw 42;  // no std::exception: Run does not catch it
	};
	std::atomic<int> refused{0};
	auto login = [&]() {
		try {
			if (!token->Get(BUDGET).success) {
				refused++;
			}
		} catch (int) {
			refused++;
		}
	};
	std::thread leader(login);
	WaitFor([&]() { return w.calls.load() == 2; });
	std::thread waiter(login);
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	release = true;
	leader.join();
	waiter.join();
	ASSERT_EQ(refused.load(), 2);  // the expired token is nobody's
	w.on_acquire = nullptr;
	w.Answer(Jwt(w.In(3600), "o1", "t1", 1));
	ASSERT_TRUE(token->Get(BUDGET).success);
	std::cout << "  refill: an exception ends it; the waiter fails, the next login asks again" << std::endl;
}

static void test_message_like_json() {
	World w;
	auto token = Make(w);
	w.on_acquire = []() { throw std::runtime_error("{\"error\":\"invalid_client\",\"error_desc"); };
	auto result = token->Get(BUDGET);
	ASSERT_TRUE(!result.success);
	ASSERT_TRUE(Contains(result.error_message, "invalid_client"));
	std::cout << "  refill: an exception's message that looks like JSON is said as it is" << std::endl;
}

static void test_warning_that_throws() {
	World w;
	auto token = std::make_shared<CatalogToken>(
		"s",
		[&w](SourceMode) {
			TokenSourceList list;
			list.emplace_back(new StubSource(&w));
			return list;
		},
		[](const std::string &) { throw std::runtime_error("the log is full"); }, [&w]() { return w.now; });
	w.Answer(Jwt(w.In(600), "o1", "t1"));
	ASSERT_TRUE(token->Get(BUDGET).success);
	w.now += seconds(400);
	w.Set(TokenOutcome::Failed("throttled"));
	ASSERT_TRUE(token->Get(BUDGET).success);
	std::cout << "  get: a warning that cannot be logged does not fail the login" << std::endl;
}

static void test_expiry_past_the_clock() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(9999999999, "o1", "t1"));	// 2286: past the nanoseconds of libstdc++'s clock
	ASSERT_TRUE(token->Get(BUDGET).success);
	ASSERT_TRUE(token->Get(BUDGET).success);
	ASSERT_EQ(w.calls.load(), 1);
	std::cout << "  get: an expiry past 2262 is not read as expired" << std::endl;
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

//! A step with a fixed answer, counting its calls.
class NamedSource : public TokenSource {
public:
	NamedSource(const char *name, const TokenOutcome &outcome, int *calls)
		: name_(name), outcome_(outcome), calls_(calls) {}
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

//! PR 5: a list of several. The first acquisition chooses; from then on its step alone is asked, outright.
static void test_chain_binds_to_its_step() {
	World w;
	int a = 0, b = 0, c = 0;
	TokenOutcome first = TokenOutcome::Unavailable("a has nothing");
	TokenOutcome second = TokenOutcome::Unavailable("b has nothing");
	TokenOutcome third = TokenOutcome::Token(Jwt(w.In(3600), "o3", "t3"), w.now);
	bool with_b = true;
	w.make_list = [&]() {
		TokenSourceList list;
		list.emplace_back(new NamedSource("a", first, &a));
		if (with_b) {
			list.emplace_back(new NamedSource("b", second, &b));
		}
		list.emplace_back(new NamedSource("c", third, &c));
		return list;
	};
	auto token = Make(w, "db");
	// a first acquisition that fails leaves the catalog unbound: the next one chooses again
	const TokenOutcome good = third;
	third = TokenOutcome::Failed("c refused");
	ASSERT_TRUE(!token->Get(BUDGET).success);
	ASSERT_TRUE(!token->IsBound());
	ASSERT_TRUE(w.log.empty());
	third = good;
	second = TokenOutcome::Token(Jwt(w.In(600), "o1", "t1"), w.now);
	ASSERT_TRUE(token->Get(BUDGET).success);
	ASSERT_EQ(token->GetBoundStep(), std::string("b"));
	ASSERT_EQ(a, 2);
	ASSERT_EQ(b, 2);
	ASSERT_EQ(c, 1);
	ASSERT_EQ(w.log.size(), static_cast<size_t>(1));
	ASSERT_TRUE(Contains(w.log[0], "catalog 'db': step 'b' answered, oid o1, tid t1"));
	ASSERT_TRUE(Contains(w.log[0], "passed over a: a has nothing"));
	ASSERT_TRUE(!Contains(w.log[0], "eyJ"));

	// the bound step turns unavailable: no other step is asked, though both would answer
	w.now += seconds(590);
	first = good;
	second = TokenOutcome::Unavailable("b has nothing");
	auto refused = token->Get(BUDGET);
	ASSERT_TRUE(!refused.success);
	ASSERT_EQ(refused.error_message, std::string("b has nothing"));
	ASSERT_EQ(a, 2);
	ASSERT_EQ(b, 3);
	ASSERT_EQ(c, 1);

	// it answers again, also in a renewal; the binding is logged once
	second = TokenOutcome::Token(Jwt(w.In(3600), "o1", "t1"), w.now);
	ASSERT_TRUE(token->Get(BUDGET).success);
	ASSERT_TRUE(token->Renew(RenewRequest()).success);
	ASSERT_EQ(w.log.size(), static_cast<size_t>(1));
	ASSERT_EQ(w.modes.size(), static_cast<size_t>(5));
	for (size_t i = 0; i < w.modes.size(); i++) {
		ASSERT_TRUE(w.modes[i] == (i < 2 ? SourceMode::Choosing : SourceMode::Outright));
	}

	// the step is taken out of the chain
	with_b = false;
	auto gone = token->Renew(RenewRequest());
	ASSERT_TRUE(!gone.success);
	ASSERT_TRUE(Contains(gone.error, "came from step 'b', the secret now gives 'a;c'; DETACH and ATTACH"));
	ASSERT_EQ(a, 2);
	ASSERT_EQ(c, 1);
	std::cout << "  binding: a chain chooses once, then its step alone is asked, outright" << std::endl;
}

//! Two first logins choose apart: the one that ends last drops its token and takes the bound step's.
static void test_first_logins_that_choose_apart() {
	World w;
	int cli = 0;
	w.step = "cli";
	bool slow = true;
	TokenOutcome answer = TokenOutcome::Token(Jwt(w.In(3600), "vm", "t1"), w.now);
	w.make_list = [&]() {
		TokenSourceList list;
		if (slow) {
			list.emplace_back(new StubSource(&w));
		} else {
			list.emplace_back(new NamedSource("managed_identity", answer, &cli));
			list.emplace_back(new StubSource(&w));
		}
		return list;
	};
	auto token = Make(w);
	w.Answer(Jwt(w.In(7200), "me", "t1"));	// expires later: only the step tells it apart
	w.HoldNextCall();
	auto first = std::async(std::launch::async, [&]() { return token->Get(SHORT_BUDGET); });
	w.WaitHeld();
	slow = false;
	auto second = token->Get(SHORT_BUDGET);	 // waits its budget, then asks for itself
	ASSERT_TRUE(second.success);
	ASSERT_EQ(token->GetBoundStep(), std::string("managed_identity"));
	w.Release();
	auto late = first.get();
	ASSERT_TRUE(late.success);
	ASSERT_EQ(late.access_token, second.access_token);
	ASSERT_EQ(token->HeldNow().oid, std::string("vm"));
	ASSERT_TRUE(w.warnings.empty());  // nothing failed
	std::cout << "  binding: of two first logins that chose apart, the later takes the bound step's token" << std::endl;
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
		[&](SourceMode) {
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
	ASSERT_EQ(token->GetBoundStep(), std::string("interactive"));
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
	auto ra = ta->Get(BUDGET);
	auto rb = tb->Get(BUDGET);
	ASSERT_TRUE(ra.success);
	ASSERT_TRUE(rb.success);
	ASSERT_TRUE(ra.access_token != rb.access_token);
	ASSERT_EQ(a.calls.load(), 1);
	ASSERT_EQ(b.calls.load(), 1);
	std::cout << "  two catalogs on one secret: each acquires its own" << std::endl;
}

//! One secret, two catalogs: the principal changes between their ATTACHes. Each is held to its own first token.
static void test_two_catalogs_one_secret_bind_apart() {
	World w;
	auto ta = Make(w);
	auto tb = Make(w);
	w.Answer(Jwt(w.In(600), "o1", "t1"));
	ASSERT_TRUE(ta->Get(BUDGET).success);
	w.Answer(Jwt(w.In(600), "o2", "t2"));
	ASSERT_TRUE(tb->Get(BUDGET).success);
	w.now += seconds(400);
	w.Answer(Jwt(w.In(3600), "o2", "t2", 1));
	ASSERT_TRUE(Contains(ta->Get(BUDGET).error_message, "another principal"));
	ta.reset();
	ASSERT_TRUE(tb->Get(BUDGET).success);
	std::cout << "  two catalogs on one secret: each bound to its own first token" << std::endl;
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
	auto renewed = token->Renew(RenewRequest());
	ASSERT_TRUE(!renewed.success);
	ASSERT_TRUE(Contains(renewed.error, "has not logged in yet"));
	ASSERT_EQ(w.calls.load(), 0);
	std::cout << "  renew: before the first token, refused by name, nothing acquired" << std::endl;
}

static void test_renew_signs_interactive_back_in() {
	World w;
	w.step = "interactive";
	auto token = Make(w, "db");
	w.Answer(Jwt(w.In(600), "o1", "t1", 1));
	ASSERT_TRUE(token->Acquire(RenewRequest()).success);
	// 200 s left: the held token is used, and the warning does not call it expired
	w.now += seconds(400);
	w.Set(TokenOutcome::Failed("Azure AD token for secret 's' has expired"));
	ASSERT_TRUE(token->Get(BUDGET).success);
	ASSERT_EQ(w.warnings.size(), static_cast<size_t>(1));
	ASSERT_TRUE(Contains(w.warnings[0], "expires in 200 s"));
	ASSERT_TRUE(Contains(w.warnings[0], "run mssql_azure_renew_token('db')"));
	ASSERT_TRUE(!Contains(w.warnings[0], "has expired"));
	// expired: a pool login is refused, naming the way back
	w.now += seconds(300);
	w.Set(
		TokenOutcome::Failed("Azure AD token for secret 's' has expired and its credential chain needs "
							 "interactive authentication, which cannot run from a pooled connection; DETACH "
							 "and ATTACH to authenticate again"));
	auto refused = token->Get(BUDGET);
	ASSERT_TRUE(!refused.success);
	ASSERT_TRUE(
		Contains(refused.error_message, "run mssql_azure_renew_token('db') to sign in again, or DETACH and ATTACH"));
	// the renewal prompts and succeeds; the next login takes its token
	w.Answer(Jwt(w.In(3600), "o1", "t1", 2));
	auto renewed = token->Renew(RenewRequest());
	ASSERT_TRUE(renewed.success);
	ASSERT_TRUE(w.last_allow_interactive);
	auto next = token->Get(BUDGET);
	ASSERT_TRUE(next.success);
	ASSERT_EQ(next.access_token, Jwt(w.In(3600), "o1", "t1", 2));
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
	auto renewed = token->Renew(RenewRequest());
	ASSERT_TRUE(renewed.success);
	ASSERT_EQ(token->Get(BUDGET).access_token, Jwt(w.In(1800), "o1", "t1", 2));
	std::cout << "  renew: its token is held even when it expires earlier" << std::endl;
}

static void test_renew_other_principal_or_failure_keeps_held() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(3600), "o1", "t1", 1));
	auto held = token->Get(BUDGET);
	w.Answer(Jwt(w.In(3600), "o2", "t1", 2));
	auto other = token->Renew(RenewRequest());
	ASSERT_TRUE(!other.success);
	ASSERT_TRUE(Contains(other.error, "another principal"));
	ASSERT_EQ(token->Get(BUDGET).access_token, held.access_token);
	w.Set(TokenOutcome::Failed("Azure AD error: nope"));
	ASSERT_TRUE(!token->Renew(RenewRequest()).success);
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
	// ten calls of one statement, one after another: one acquisition
	StatementRenewals statement;
	for (int i = 0; i < 10; i++) {
		ASSERT_TRUE(statement.Renew(token, RenewRequest()).success);
	}
	ASSERT_EQ(w.calls.load(), before + 1);
	// its end: the next statement renews
	statement.Clear();
	// spread over threads, a statement still renews once
	w.Answer(Jwt(w.In(3600), "o1", "t1", 3));
	w.HoldNextCall();
	std::vector<std::thread> calls;
	std::atomic<int> ok{0};
	for (int i = 0; i < 6; i++) {
		calls.emplace_back([&]() {
			if (statement.Renew(token, RenewRequest()).success) {
				ok++;
			}
		});
	}
	// another statement while the renewal is held in flight: refused by name
	w.WaitHeld();
	StatementRenewals another;
	auto refused = WithinTwoSeconds([&]() { return another.Renew(token, RenewRequest()); });
	w.Release();
	for (auto &t : calls) {
		t.join();
	}
	ASSERT_EQ(ok.load(), 6);
	ASSERT_EQ(w.calls.load(), before + 2);
	ASSERT_TRUE(!refused.success);
	ASSERT_TRUE(Contains(refused.error, "already running"));
	std::cout << "  renew: one statement renews once (one thread or several); another meanwhile is refused"
			  << std::endl;
}

//! Statements that interleave: each keeps the outcome of its own renewal, and renews no second time.
static void test_statements_that_interleave() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(3600), "o1", "t1", 1));
	ASSERT_TRUE(token->Get(BUDGET).success);
	const int before = w.calls.load();
	StatementRenewals a, b;
	w.Answer(Jwt(w.In(3600), "o1", "t1", 2));
	ASSERT_TRUE(a.Renew(token, RenewRequest()).success);
	w.Set(TokenOutcome::Failed("declined"));
	ASSERT_TRUE(!b.Renew(token, RenewRequest()).success);
	ASSERT_TRUE(a.Renew(token, RenewRequest()).success);
	ASSERT_TRUE(Contains(b.Renew(token, RenewRequest()).error, "declined"));
	ASSERT_EQ(w.calls.load(), before + 2);
	// one statement, two catalogs: each renewed
	World other_world;
	auto other = Make(other_world);
	other_world.Answer(Jwt(other_world.In(3600), "o2", "t2", 1));
	ASSERT_TRUE(other->Get(BUDGET).success);
	ASSERT_TRUE(a.Renew(other, RenewRequest()).success);
	ASSERT_EQ(other_world.calls.load(), 2);
	std::cout << "  renew: statements that interleave keep their own outcomes" << std::endl;
}

static void test_renewal_ends_by_exception_or_interrupt() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(3600), "o1", "t1", 1));
	ASSERT_TRUE(token->Get(BUDGET).success);
	std::atomic<bool> release{false};
	w.on_acquire = [&]() {
		WaitFor([&]() { return release.load(); });
		throw 42;  // no std::exception: Run does not catch it
	};
	StatementRenewals statement;
	bool thrown = false;
	std::thread leader([&]() {
		try {
			statement.Renew(token, RenewRequest());
		} catch (int) {
			thrown = true;
		}
	});
	WaitFor([&]() { return w.calls.load() == 2; });
	// a call that waits for the sign-in ends at an interrupt
	auto interrupted = RenewRequest();
	interrupted.interrupted = []() { return true; };
	ASSERT_TRUE(!WithinTwoSeconds([&]() { return statement.Renew(token, interrupted); }).success);
	release = true;
	leader.join();
	ASSERT_TRUE(thrown);
	ASSERT_TRUE(!statement.Renew(token, RenewRequest()).success);  // the statement's outcome, not a second renewal
	ASSERT_EQ(w.calls.load(), 2);
	// the lane is free again
	w.on_acquire = nullptr;
	statement.Clear();
	ASSERT_TRUE(statement.Renew(token, RenewRequest()).success);
	std::cout << "  renew: an exception ends the renewal; a waiting call ends at an interrupt" << std::endl;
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
	const std::string renewed_token = Jwt(w.In(3600), "o1", "t1", 3);
	w.Answer(renewed_token);
	ASSERT_TRUE(token->Renew(RenewRequest()).success);
	w.Release();
	refill.join();
	ASSERT_EQ(refill_got, renewed_token);  // its login is handed what is held
	// the refill's token, expiring earlier, was not stored
	ASSERT_EQ(token->Get(BUDGET).access_token, renewed_token);
	std::cout << "  lanes: a refill's token expiring before the renewal's is dropped" << std::endl;
}

//! The user signs in again while a pool login is being refused: the login takes the token, and no warning asks for a
//! sign-in that has just been made.
static void test_renewal_during_an_interactive_refusal() {
	World w;
	w.step = "interactive";
	auto token = Make(w, "db");
	w.Answer(Jwt(w.In(600), "o1", "t1", 1));
	ASSERT_TRUE(token->Acquire(RenewRequest()).success);
	w.now += seconds(400);	// inside the margin: the next Get leads a refill, which is refused
	w.Set(TokenOutcome::Failed("Azure AD token for secret 's' has expired"));
	w.HoldNextCall();
	TokenResult login = TokenResult::Failure("");
	std::thread refill([&]() { login = token->Get(BUDGET); });
	w.WaitHeld();
	const std::string renewed_token = Jwt(w.In(3600), "o1", "t1", 2);
	w.Answer(renewed_token);
	ASSERT_TRUE(token->Renew(RenewRequest()).success);
	w.Release();
	refill.join();
	ASSERT_TRUE(login.success);
	ASSERT_EQ(login.access_token, renewed_token);
	ASSERT_TRUE(w.warnings.empty());
	std::cout << "  lanes: a renewal during an interactive refusal, no warning" << std::endl;
}

static void test_refill_beside_renewal_does_not_wait() {
	World w;
	auto token = Make(w);
	w.Answer(Jwt(w.In(3600), "o1", "t1", 1));
	auto held = token->Get(BUDGET);
	w.HoldNextCall();
	std::thread renewal([&]() { token->Renew(RenewRequest()); });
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
	test_same_token_inside_margin_asked_once_in_30_s();
	test_absorbed_failure_and_pause();
	test_none_held_failure_is_the_login_s();
	test_first_logins_share_one_acquisition();
	test_login_beside_working_token_never_waits();
	test_waiters_get_a_last_minute_token();
	test_waiters_of_back_to_back_refills();
	test_wait_for_hung_refill_is_bounded();
	test_interrupts_of_a_login();
	test_late_refill_is_checked_against_the_binding();
	test_own_acquisition_failure();
	test_silent_source_is_asked_once();
	test_own_failure_beside_a_token_stored_meanwhile();
	test_failure_judged_when_the_refill_ends();
	test_exception_ends_the_refill();
	test_message_like_json();
	test_warning_that_throws();
	test_expiry_past_the_clock();
	test_principal_change_refused();
	test_first_token_not_a_jwt_has_no_principal();
	test_step_change_refused_without_calling();
	test_chain_binds_to_its_step();
	test_first_logins_that_choose_apart();
	test_attach_acquire_binds_and_prompts();
	test_two_catalogs_never_share();
	test_two_catalogs_one_secret_bind_apart();
	test_secret_can_prompt();
	test_renew_before_first_login_refused();
	test_renew_signs_interactive_back_in();
	test_renew_token_replaces_even_if_earlier();
	test_renew_other_principal_or_failure_keeps_held();
	test_one_statement_renews_once();
	test_statements_that_interleave();
	test_renewal_ends_by_exception_or_interrupt();
	test_refill_token_expiring_earlier_dropped();
	test_refill_beside_renewal_does_not_wait();
	test_renewal_during_an_interactive_refusal();
	std::cout << "ALL CATALOG TOKEN TESTS PASSED" << std::endl;
	return 0;
}
