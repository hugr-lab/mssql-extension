#include "tds/tds_connection_pool.hpp"

#include <algorithm>
#include <thread>
#include <vector>
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"

#include "duckdb/common/assert.hpp"

#include <cstdlib>

namespace duckdb {
namespace tds {

// Debug logging infrastructure (T005-T006)
static int GetPoolDebugLevel() {
	static const int level = []() {
		const char *env = std::getenv("MSSQL_DEBUG");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

#define MSSQL_POOL_DEBUG_LOG(lvl, fmt, ...)                           \
	do {                                                              \
		if (GetPoolDebugLevel() >= lvl)                               \
			fprintf(stderr, "[MSSQL POOL] " fmt "\n", ##__VA_ARGS__); \
	} while (0)

namespace {

// Issue #481: set around a TryAcquire's own login (see InOptionalAcquire), by a guard so a
// throw cannot leave it set on the thread.
thread_local bool optional_acquire_in_progress = false;

class OptionalAcquireFlag {
public:
	explicit OptionalAcquireFlag(bool optional) : previous_(optional_acquire_in_progress) {
		optional_acquire_in_progress = optional;
	}
	~OptionalAcquireFlag() {
		optional_acquire_in_progress = previous_;
	}
	OptionalAcquireFlag(const OptionalAcquireFlag &) = delete;
	OptionalAcquireFlag &operator=(const OptionalAcquireFlag &) = delete;

private:
	bool previous_;
};

// The pool slot a login holds from before it starts (issue #461), taken under
// the pool's lock. It goes back, waking a caller that waited on it, on every way
// out that does not leave the connection in the pool -- an exception too: a
// bad_alloc, or ErrorData failing to parse what a factory threw -- unless Keep()
// says the connection is in. A guard rather than a call each exit must remember
// (review of #463): one forgotten would leave a pool of one reading full until
// DETACH.
class SlotReservation {
public:
	SlotReservation(std::unique_lock<std::mutex> &lock, size_t &total_connections, std::condition_variable &available)
		: lock_(lock), total_connections_(total_connections), available_(available) {
		D_ASSERT(lock_.owns_lock());
		total_connections_++;
	}
	~SlotReservation() {
		if (held_) {
			// An exception out of the login unwinds with the lock released.
			if (!lock_.owns_lock()) {
				lock_.lock();
			}
			GiveBack();
		}
	}
	SlotReservation(const SlotReservation &) = delete;
	SlotReservation &operator=(const SlotReservation &) = delete;

	//! The connection is in the pool and the slot is its own. Lock held.
	void Keep() {
		D_ASSERT(held_ && lock_.owns_lock());
		held_ = false;
	}
	//! The login failed: the slot goes back now. Lock held.
	void GiveBack() {
		D_ASSERT(held_ && lock_.owns_lock());
		held_ = false;
		total_connections_--;
		available_.notify_all();
	}

private:
	std::unique_lock<std::mutex> &lock_;
	size_t &total_connections_;
	std::condition_variable &available_;
	bool held_ = true;
};

}  // namespace

ConnectionPool::ConnectionPool(const std::string &context_name, PoolConfiguration config, ConnectionFactory factory)
	: context_name_(context_name),
	  config_(std::move(config)),
	  factory_(std::move(factory)),
	  next_connection_id_(1),
	  shutdown_flag_(false) {
	// Start background cleanup thread
	cleanup_thread_ = std::thread(&ConnectionPool::CleanupThreadFunc, this);
}

ConnectionPool::~ConnectionPool() noexcept {
	// Spec 047 T046k: explicit noexcept + try/catch — a throw from teardown
	// during `~AttachedDatabase` unwind would invoke std::terminate. Failures
	// here are best-effort (socket close errors, log emission failures) and
	// we have no caller to report them to anyway.
	try {
		Shutdown();
	} catch (const std::exception &e) {
		// PR #118 review M1: debug-gated stderr so silent destructor swallow
		// doesn't hide pool-teardown errors in production diagnosis paths.
		MSSQL_POOL_DEBUG_LOG(1, "~ConnectionPool: swallowed exception during Shutdown: %s", e.what());
	} catch (...) {
		MSSQL_POOL_DEBUG_LOG(1, "~ConnectionPool: swallowed unknown exception during Shutdown");
	}
}

void ConnectionPool::Shutdown() {
	// Thread affinity (PR #179 review): with shared_ptr pool ownership this can
	// run on WHATEVER thread drops the last strong reference — including a
	// DuckDB worker thread inside ~MSSQLResultStream when its weak_ptr::lock()
	// wins a race against DETACH. That is safe: joining cleanup_thread_ is
	// legal from any thread (the cleanup thread holds no pool references, so a
	// self-join is impossible), and everything below is self-contained.
	//
	// Spec 047 T046l: surface DuckDB quiescence-contract violations in debug
	// builds via D_ASSERT. PR #118 review M2: also emit a release-mode warning
	// — silent UB on a real quiescence violation is worse for operators than
	// one stderr line.
	//
	// Spec 052 fix (PR #127): D_ASSERT in DuckDB-debug **throws**
	// InternalException (it doesn't call abort() like libc assert). If the
	// throw fires while cleanup_thread_ is still joinable, the unwind
	// skipped the join, ~ConnectionPool catches the exception but then
	// ~std::thread on the joinable cleanup_thread_ called std::terminate().
	// Reorder: signal+join cleanup thread first, close connections, THEN
	// emit the warning and run the assert at the very end — by which point
	// the unwind path can't strand any owned resource. The warning is the
	// operator-visibility signal; if it printed, the violation IS reported,
	// even if the trailing assert later throws.
	const size_t leaked = active_connections_.size();

	// Signal shutdown. The flag is set under pool_mutex_ so the cleanup
	// thread cannot check it (false) and then enter its cv wait AFTER the
	// notify below — that missed-wakeup race would put the join back on the
	// 1-second wait_for timeout.
	{
		std::lock_guard<std::mutex> signal_lock(pool_mutex_);
		shutdown_flag_.store(true);
	}

	// Wake up cleanup thread (its own CV) and any Acquire() waiters.
	cleanup_cv_.notify_all();
	available_cv_.notify_all();

	// Wait for cleanup thread to finish (do this BEFORE the assert that may
	// throw, otherwise the noexcept catch upstairs followed by ~std::thread
	// on a still-joinable thread = std::terminate).
	if (cleanup_thread_.joinable()) {
		cleanup_thread_.join();
	}

	// Close all connections
	std::lock_guard<std::mutex> lock(pool_mutex_);

	// Close idle connections
	while (!idle_connections_.empty()) {
		auto &meta = idle_connections_.front();
		if (meta.connection) {
			meta.connection->Close();
		}
		idle_connections_.pop();
		stats_.connections_closed++;
	}

	// Close active connections.
	// Spec 052 PR #127: dump per-connection diagnostics for every leaked
	// active conn (id, SPID, state, in-flight ref count). This is what
	// tells us WHERE the leak originated — without it the leak warning
	// only says "1 connection" with no clue which call path stranded it.
	for (auto &pair : active_connections_) {
		if (pair.second) {
			fprintf(stderr, "[MSSQL POOL] LEAKED active conn id=%llu spid=%u state=%d use_count=%ld pool='%s'\n",
					(unsigned long long)pair.first, (unsigned)pair.second->GetSpid(), (int)pair.second->GetState(),
					(long)pair.second.use_count(), context_name_.c_str());
			pair.second->Close();
		}
		stats_.connections_closed++;
	}
	active_connections_.clear();

	stats_.total_connections = 0;
	stats_.idle_connections = 0;
	stats_.active_connections = 0;

	// Spec 052 fix (PR #127): emit the warning + assert AFTER cleanup so that
	// if D_ASSERT throws (DuckDB-debug behaviour), no owned resource (cleanup
	// thread, sockets) is stranded by the unwind. `leaked` was captured at
	// entry — by this point active_connections_ is empty regardless, but the
	// quiescence-contract violation is what the operator needs to see.
	if (leaked > 0) {
		fprintf(stderr,
				"[MSSQL POOL] WARNING: ~ConnectionPool '%s' shut down with %zu connection(s) still "
				"checked out — DuckDB quiescence contract violated. Held connections were force-"
				"closed; any thread that still held a reference will see EBADF / connection reset "
				"on its next socket read. On Windows the closesocket-vs-recv race is undefined.\n",
				context_name_.c_str(), leaked);
	}
	D_ASSERT(leaked == 0);
}

std::shared_ptr<TdsConnection> ConnectionPool::Acquire(int timeout_ms, std::string *failure) {
	return AcquireImpl(timeout_ms, failure, false, nullptr);
}

std::shared_ptr<TdsConnection> ConnectionPool::TryAcquire(std::string *failure, bool *creation_failed) {
	return AcquireImpl(0, failure, true, creation_failed);
}

std::shared_ptr<TdsConnection> ConnectionPool::AcquireImpl(int timeout_ms, std::string *failure, bool optional,
														   bool *creation_failed) {
	if (creation_failed) {
		*creation_failed = false;
	}
	MSSQL_POOL_DEBUG_LOG(1, "Acquire called on pool '%s'", context_name_.c_str());
	if (shutdown_flag_.load()) {
		if (failure) {
			*failure = "pool '" + context_name_ + "' is shut down";
		}
		return nullptr;
	}

	// Use configured timeout if not specified
	if (timeout_ms < 0) {
		timeout_ms = config_.acquire_timeout * 1000;
	}

	auto start = std::chrono::steady_clock::now();

	// Why THIS call's own creation attempt failed, if it made one and then went
	// on to wait for a Release. Per call, not pool state (review 1538): a
	// timeout on a healthy pool must not be rendered with a reason some other
	// thread hit hours ago.
	std::string own_create_error;

	std::unique_lock<std::mutex> lock(pool_mutex_);
	// A FAILED optional probe is not an acquisition: an extra bulk-load writer
	// asks once per chunk while it shares the global writer, and counting those
	// inflates acquire_count in mssql_pool_stats and skews any
	// acquire_wait_total_ms / acquire_count reading (review of #382 / 7f13a0a).
	// A probe that GETS a connection is a real checkout -- it is counted in
	// connections_created / active_connections and later Released -- so it is
	// counted at the success returns below instead, with its (~0 ms) wait, which
	// keeps acquire_count meaning "times connections acquired" as the docs say
	// (review of 0e12914). Counting here would count the attempt, which for a
	// probe is the wrong event; acquire_timeout_count skips them for the same
	// reason.
	if (!optional) {
		stats_.acquire_count++;
	}

	while (true) {
		// Try to get an idle connection
		auto conn = TryAcquireIdle();
		if (conn) {
			// A reuse says nothing about whether LOGIN works, so it touches
			// neither the creation backoff (#302: a failing factory must not be
			// dialled on every wakeup while others are active) nor the recorded
			// error. The error carries its age instead -- see
			// GetLastCreateErrorAgeMs -- so pool stats can show a live failure
			// beside a healthy pool without a reuse blanking it.
			auto elapsed =
				std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
			if (optional) {
				// A probe that got one: the acquisition the top of the call did
				// not count (review of 0e12914).
				stats_.acquire_count++;
			}
			stats_.acquire_wait_total_ms += elapsed;
			return conn;
		}

		// Try to create a new connection if under the limit. The backoff after
		// a failed creation applies only while others are active: then a
		// Release may serve this caller, and the pool should not dial on every
		// wakeup. With nothing active there is nothing to wait for, so every
		// Acquire dials once and reports its own result -- the first draft
		// applied the backoff there too, and back-to-back failing statements on
		// an empty pool stalled 250 ms .. 4 s each before the same error
		// (issue #302, review 1538).
		if (stats_.total_connections < config_.connection_limit &&
			(stats_.active_connections == 0 || std::chrono::steady_clock::now() >= next_create_allowed_)) {
			// Issue #461: the slot is taken before the login and given back if
			// it fails. The login runs without the mutex, and the count used to
			// grow only after it, so every caller arriving meanwhile passed the
			// same test and dialled too: 21 connections on a limit of 8,
			// measured. Prewarm reserves its slots the same way.
			SlotReservation slot(lock, stats_.total_connections, available_cv_);
			std::string error;
			bool interrupted = false;
			lock.unlock();
			{
				OptionalAcquireFlag flag(optional);
				conn = CreateNewConnection(error, interrupted);
			}
			lock.lock();
			if (interrupted) {
				// The slot goes back; nothing is recorded as a creation failure,
				// so the backoff and mssql_pool_stats' last error are untouched.
				slot.GiveBack();
				throw InterruptException();
			}

			if (conn) {
				// A success resets the backoff so a transient failure does not
				// slow the next refill, and clears the recorded error: a pool
				// that has recovered has nothing to report. The first draft kept
				// it forever, and every later exhaustion timeout was rendered as
				// that stale creation failure (review 1538).
				RecordCreateSuccessLocked(conn->GetTlsSessionInfo());
				uint64_t id = next_connection_id_++;
				active_connections_[id] = conn;
				slot.Keep();
				stats_.active_connections++;
				stats_.connections_created++;

				auto elapsed =
					std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
						.count();
				if (optional) {
					stats_.acquire_count++;
				}
				stats_.acquire_wait_total_ms += elapsed;
				return conn;
			}

			// Creation failed: the slot goes back, and a caller waiting on a pool
			// that read full only because of it may now dial.
			slot.GiveBack();
			// Issue #302: this used to fall through to the same
			// wait an exhausted pool does -- for a Release that, with nothing
			// active, cannot come -- and report "(timeout)" after the full
			// acquire_timeout, with the reason discarded. Measured: an expired
			// Azure AD token cost 600 s and two login attempts, and read
			// identically to a wrong password or an unreachable host.
			stats_.creation_failures++;
			RecordCreateFailureLocked(error);
			own_create_error = error;
			if (creation_failed) {
				*creation_failed = true;
			}
			if (stats_.active_connections == 0) {
				// Nothing can be released, so waiting would only run out the
				// clock. Fail now, with this call's reason.
				if (failure) {
					*failure = "pool '" + context_name_ + "' could not create a connection: " + error;
				}
				auto elapsed =
					std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
						.count();
				if (!optional) {
					stats_.acquire_wait_total_ms += elapsed;
				}
				return nullptr;
			}
			// Others are active: a Release may still serve this request, so
			// keep waiting -- but retry creation on the backoff schedule, not on
			// every wakeup.
		}

		// Pool exhausted, wait for a connection to be released
		if (timeout_ms == 0) {
			if (!optional) {
				stats_.acquire_timeout_count++;
			}
			if (failure) {
				*failure = DescribeTimeoutLocked(own_create_error);
			}
			return nullptr;
		}

		auto now = std::chrono::steady_clock::now();
		auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();

		if (elapsed >= timeout_ms) {
			stats_.acquire_timeout_count++;
			stats_.acquire_wait_total_ms += elapsed;
			if (failure) {
				*failure = DescribeTimeoutLocked(own_create_error);
			}
			return nullptr;
		}

		int remaining = timeout_ms - static_cast<int>(elapsed);
		// Wake for the next creation attempt if that comes first (issue #302).
		if (next_create_allowed_ > now && stats_.total_connections < config_.connection_limit) {
			auto until_create =
				std::chrono::duration_cast<std::chrono::milliseconds>(next_create_allowed_ - now).count();
			remaining = std::min<int>(remaining, static_cast<int>(until_create) + 1);
		}
		available_cv_.wait_for(lock, std::chrono::milliseconds(remaining));

		if (shutdown_flag_.load()) {
			if (failure) {
				*failure = "pool '" + context_name_ + "' is shut down";
			}
			return nullptr;
		}
	}
}

void ConnectionPool::Release(std::shared_ptr<TdsConnection> conn) {
	// Post-Shutdown contract (PR #179 review): drop, never enqueue. Under
	// shared_ptr ownership this is belt-and-suspenders — Shutdown() only runs
	// from ~ConnectionPool, which cannot execute while a Release caller still
	// holds a strong reference (the ~MSSQLResultStream path holds one from
	// weak_ptr::lock() for the duration of this call).
	if (!conn || shutdown_flag_.load()) {
		return;
	}

	std::lock_guard<std::mutex> lock(pool_mutex_);

	// Re-check under the mutex: if a shutdown raced past the unlocked check
	// above, close instead of enqueueing into a quiesced pool.
	if (shutdown_flag_.load()) {
		conn->Close();
		return;
	}

	// Find and remove from active connections
	uint64_t found_id = 0;
	for (auto it = active_connections_.begin(); it != active_connections_.end(); ++it) {
		if (it->second.get() == conn.get()) {
			found_id = it->first;
			active_connections_.erase(it);
			stats_.active_connections--;
			break;
		}
	}

	if (!PoolIfReusableLocked(conn, found_id ? found_id : next_connection_id_++)) {
		stats_.connections_closed++;
		stats_.total_connections--;
	}
	available_cv_.notify_one();
}

bool ConnectionPool::PoolIfReusableLocked(std::shared_ptr<TdsConnection> &conn, uint64_t connection_id) {
	// T010: only an Idle connection can be reused safely (FR-002); a dead one,
	// or any connection while caching is off or the pool is shutting down, is
	// closed.
	if (conn->GetState() != ConnectionState::Idle) {
		MSSQL_POOL_DEBUG_LOG(1, "Closing connection in non-Idle state: %d (pool '%s')",
							 static_cast<int>(conn->GetState()), context_name_.c_str());
		conn->Close();
		return false;
	}
	if (shutdown_flag_.load() || !config_.connection_cache || !conn->IsAlive()) {
		conn->Close();
		return false;
	}
	ConnectionMetadata meta;
	meta.connection = std::move(conn);
	meta.connection_id = connection_id;
	meta.last_released = std::chrono::steady_clock::now();
	idle_connections_.push(std::move(meta));
	stats_.idle_connections++;
	return true;
}

void ConnectionPool::RecordCreateSuccessLocked(const TlsSessionInfo &login_tls) {
	has_login_tls_ = true;
	last_login_tls_ = login_tls;
	// A success resets the backoff so a transient failure does not slow the
	// next refill, and clears the recorded error: a pool that has recovered
	// has nothing to report (review 1538).
	create_backoff_ms_ = CREATE_BACKOFF_INITIAL_MS;
	next_create_allowed_ = std::chrono::steady_clock::time_point{};
	last_create_error_.clear();
	last_create_error_at_ = std::chrono::steady_clock::time_point{};
}

void ConnectionPool::RecordCreateFailureLocked(const std::string &error) {
	last_create_error_ = error;
	last_create_error_at_ = std::chrono::steady_clock::now();
	next_create_allowed_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(create_backoff_ms_);
	// Not std::min: it binds CREATE_BACKOFF_MAX_MS by reference, which
	// odr-uses an in-class constexpr with no out-of-line definition before
	// C++17 (review 1538).
	create_backoff_ms_ =
		create_backoff_ms_ * 2 > CREATE_BACKOFF_MAX_MS ? CREATE_BACKOFF_MAX_MS : create_backoff_ms_ * 2;
}

size_t ConnectionPool::Prewarm(size_t target, std::string *failure) {
	if (shutdown_flag_.load() || !config_.connection_cache) {
		// With caching off every connection is closed on release, so one
		// opened now would be a login for nothing (review of #386).
		return 0;
	}
	// Everything allocated before the slots are reserved, sized for the most
	// this call can open: a throw past the reservation would strand it, and
	// the pool would read full forever (review of #386).
	const size_t most = target < config_.connection_limit ? target : config_.connection_limit;
	if (most == 0) {
		return 0;
	}
	std::vector<std::shared_ptr<TdsConnection>> created(most);
	std::vector<std::string> errors(most);
	std::vector<std::thread> threads;
	threads.reserve(most);
	std::vector<bool> on_thread(most, false);
	size_t to_create = 0;
	{
		std::lock_guard<std::mutex> lock(pool_mutex_);
		to_create = most > stats_.total_connections ? most - stats_.total_connections : 0;
		// Reserve the slots before dialling, so a concurrent Acquire cannot take
		// the pool past its limit while these logins are in flight.
		stats_.total_connections += to_create;
	}
	if (to_create == 0) {
		return 0;
	}

	// Never throws: a bad_alloc out of CreateNewConnection's handlers (it
	// catches whatever the factory throws since issue #461) is a failed login
	// here, not an exception unwinding past running threads (std::terminate)
	// and the reservation above (review of #386).
	auto dial = [this, &created, &errors](size_t i) noexcept {
		try {
			// No context on a prewarm thread, so its login retry is never interrupted.
			bool interrupted = false;
			created[i] = CreateNewConnection(errors[i], interrupted);
		} catch (...) {
			created[i].reset();
			try {
				errors[i] = "connection factory failed";
			} catch (...) {
			}
		}
		if (!created[i] && errors[i].empty()) {
			try {
				errors[i] = "connection factory failed";
			} catch (...) {
			}
		}
	};
	// Joins every thread started, whatever happens between here and the end
	// of the block: a joinable std::thread destroyed is std::terminate.
	struct Joiner {
		std::vector<std::thread> &threads;
		~Joiner() {
			for (auto &thread : threads) {
				if (thread.joinable()) {
					thread.join();
				}
			}
		}
	};
	{
		Joiner joiner{threads};
		for (size_t i = 1; i < to_create; i++) {
			try {
				threads.emplace_back(dial, i);
				on_thread[i] = true;
			} catch (...) {
				// No thread to be had: this one dials it after its own.
			}
		}
		dial(0);
	}
	for (size_t i = 1; i < to_create; i++) {
		if (!on_thread[i]) {
			dial(i);
		}
	}

	size_t opened = 0;
	size_t failed = 0;
	size_t first_failed = to_create;
	TlsSessionInfo opened_tls;
	{
		std::lock_guard<std::mutex> lock(pool_mutex_);
		if (shutdown_flag_.load()) {
			// Shutdown zeroed the counters while these logins ran; the
			// reservation is gone with them, and decrementing would underflow.
			for (auto &conn : created) {
				if (conn) {
					conn->Close();
				}
			}
			return 0;
		}
		for (size_t i = 0; i < to_create; i++) {
			if (!created[i]) {
				stats_.total_connections--;
				failed++;
				if (first_failed == to_create) {
					first_failed = i;
				}
				continue;
			}
			stats_.connections_created++;
			// Read before the pool takes the connection (or closes it as not reusable).
			const TlsSessionInfo login_tls = created[i]->GetTlsSessionInfo();
			if (PoolIfReusableLocked(created[i], next_connection_id_++)) {
				opened++;
				opened_tls = login_tls;
			} else {
				// Logged in, then found dead or not Idle: nothing opened for
				// this slot, and the shortfall must be reported like a failed
				// login (review of #386: it was counted nowhere).
				stats_.connections_closed++;
				stats_.total_connections--;
				failed++;
				try {
					errors[i] = "connection was not usable after login";
				} catch (...) {
				}
				if (first_failed == to_create) {
					first_failed = i;
				}
			}
		}
		stats_.creation_failures += failed;
		if (opened > 0) {
			RecordCreateSuccessLocked(opened_tls);
		} else if (failed > 0) {
			// Nothing opened: the pool's state IS the failure, as for an
			// Acquire that could not create (#302) -- backoff armed, reason kept.
			RecordCreateFailureLocked(errors[first_failed]);
		}
	}
	available_cv_.notify_all();
	if (failed > 0 && failure) {
		try {
			*failure = "pool '" + context_name_ + "' could not create a connection: " + errors[first_failed];
		} catch (...) {
		}
	}
	MSSQL_POOL_DEBUG_LOG(1, "Prewarm: opened %zu of %zu connection(s) concurrently (pool '%s')", opened, to_create,
						 context_name_.c_str());
	return opened;
}

PoolStatistics ConnectionPool::GetStats() const {
	std::lock_guard<std::mutex> lock(pool_mutex_);
	PoolStatistics result = stats_;
	result.pinned_count = pinned_count_.load(std::memory_order_relaxed);
	return result;
}

void ConnectionPool::IncrementPinned() {
	pinned_count_.fetch_add(1, std::memory_order_relaxed);
}

void ConnectionPool::DecrementPinned() {
	pinned_count_.fetch_sub(1, std::memory_order_relaxed);
}

int64_t ConnectionPool::GetPinnedCount() const noexcept {
	return pinned_count_.load(std::memory_order_relaxed);
}

std::shared_ptr<TdsConnection> ConnectionPool::TryAcquireIdle() {
	// pool_mutex_ must be held

	while (!idle_connections_.empty()) {
		auto meta = std::move(idle_connections_.front());
		idle_connections_.pop();
		stats_.idle_connections--;

		if (ValidateConnection(meta.connection)) {
			uint64_t id = meta.connection_id;
			active_connections_[id] = meta.connection;
			stats_.active_connections++;
			meta.connection->UpdateLastUsed();
			return meta.connection;
		}

		// Connection is dead, close it
		meta.connection->Close();
		stats_.connections_closed++;
		stats_.total_connections--;
	}

	return nullptr;
}

bool ConnectionPool::InOptionalAcquire() {
	return optional_acquire_in_progress;
}

std::shared_ptr<TdsConnection> ConnectionPool::CreateNewConnection(std::string &error, bool &interrupted) {
	// pool_mutex_ must NOT be held (blocking I/O)
	std::shared_ptr<TdsConnection> conn;
	error.clear();
	interrupted = false;
	try {
		conn = factory_();
		if (!conn) {
			error = "connection factory returned no connection and no reason";
		}
	} catch (const InterruptException &) {
		// Ctrl-C while the factory waited to retry a login (issue #481): the
		// statement's interrupt, not a reason this pool cannot create one.
		interrupted = true;
		error = "interrupted";
	} catch (const std::exception &e) {
		// The factory says why -- an expired token, the server's login error,
		// a refused dial. Kept for the caller; the pool itself only needs the
		// nullptr (issue #302). ErrorData, not what(): a DuckDB exception's
		// what() is its JSON serialization on the 2.0 line, and the first
		// version of this pasted `{"exception_type":"Connection",...}` into the
		// user's error.
		error = ErrorData(e).RawMessage();
	} catch (...) {
		// Not a std::exception: still a failed login, and the slot reserved
		// for it must go back (issue #461), not unwind past the caller.
		error = "connection factory threw a non-standard exception";
	}
	if (!error.empty()) {
		MSSQL_POOL_DEBUG_LOG(1, "CreateNewConnection failed on pool '%s': %s", context_name_.c_str(), error.c_str());
	}
	return conn;
}

bool ConnectionPool::GetLastLoginTls(TlsSessionInfo &out) const {
	std::lock_guard<std::mutex> lock(pool_mutex_);
	if (!has_login_tls_) {
		return false;
	}
	out = last_login_tls_;
	return true;
}

std::string ConnectionPool::GetLastCreateError() const {
	std::lock_guard<std::mutex> lock(pool_mutex_);
	return last_create_error_;
}

int64_t ConnectionPool::GetLastCreateErrorAgeMs() const {
	std::lock_guard<std::mutex> lock(pool_mutex_);
	if (last_create_error_.empty()) {
		return -1;
	}
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
																 last_create_error_at_)
		.count();
}

std::string ConnectionPool::DescribeTimeoutLocked(const std::string &own_create_error) const {
	// Two different things end in a nullptr from Acquire and used to read the
	// same: the pool is full and nobody released in time, or the pool tried to
	// create a connection and could not -- an expired Azure AD token, the
	// server's login error, a refused dial (issue #302). This is the first;
	// when the caller also tried to create on the way and failed, that reason
	// rides along, because with others active it is the one that explains why
	// the pool did not simply grow.
	// Logins in flight hold their slots (issue #461): said, or a pool full of
	// them reads as "0 active of 8" with nothing to explain it.
	const size_t logging_in = stats_.total_connections > stats_.active_connections + stats_.idle_connections
								  ? stats_.total_connections - stats_.active_connections - stats_.idle_connections
								  : 0;
	std::string message = "pool '" + context_name_ + "' timed out (" + std::to_string(stats_.active_connections) +
						  " active of " + std::to_string(stats_.total_connections) + ", limit " +
						  std::to_string(config_.connection_limit) +
						  (logging_in ? ", " + std::to_string(logging_in) + " logging in" : std::string()) + ")";
	if (!own_create_error.empty()) {
		message += "; this call's own attempt to create a connection failed: " + own_create_error;
	}
	return message;
}

bool ConnectionPool::ValidateConnection(std::shared_ptr<TdsConnection> &conn) {
	if (!conn || !conn->IsAlive()) {
		return false;
	}

	// For long-idle connections, perform TDS ping. Issue #752: and for one whose socket has something to read --
	// the server sends an idle session nothing, so that is its close (a KILL, a restart, a failover: FIN or RST) or
	// bytes no reader took. Handed out, its next request failed ("Connection closed by server"), a catalog listing
	// with it. The ping decides: a closed connection fails it and is closed here, so the caller gets another (a new
	// one when no idle one is left). One poll() that does not wait, per hand-out.
	if (conn->IsLongIdle() || conn->HasPendingInput()) {
		return conn->ValidateWithPing();
	}

	return true;
}

void ConnectionPool::CleanupThreadFunc() {
	while (!shutdown_flag_.load()) {
		// Wait up to 1 second between cleanup cycles. Waits on cleanup_cv_
		// (which Shutdown() notifies) instead of a blind sleep: ~ConnectionPool
		// joins this thread, so a plain sleep_for(1s) here made every DETACH /
		// catalog teardown — and with it every short-lived CLI session — pay up
		// to a full second before the pool could shut down. Must NOT wait on
		// available_cv_: a predicated wait there consumes Release()'s
		// notify_one meant for a pool-exhausted Acquire() waiter.
		{
			std::unique_lock<std::mutex> wait_lock(pool_mutex_);
			cleanup_cv_.wait_for(wait_lock, std::chrono::seconds(1), [this] { return shutdown_flag_.load(); });
		}

		if (shutdown_flag_.load()) {
			break;
		}

		std::lock_guard<std::mutex> lock(pool_mutex_);

		if (config_.idle_timeout <= 0) {
			continue;  // No idle timeout configured
		}

		auto now = std::chrono::steady_clock::now();
		size_t to_keep = config_.min_connections > stats_.active_connections
							 ? config_.min_connections - stats_.active_connections
							 : 0;

		// Check each idle connection
		std::queue<ConnectionMetadata> remaining;
		while (!idle_connections_.empty()) {
			auto meta = std::move(idle_connections_.front());
			idle_connections_.pop();

			auto idle_duration = std::chrono::duration_cast<std::chrono::seconds>(now - meta.last_released).count();

			bool should_close = idle_duration > config_.idle_timeout && remaining.size() >= to_keep;

			if (should_close) {
				meta.connection->Close();
				stats_.connections_closed++;
				stats_.total_connections--;
				stats_.idle_connections--;
			} else {
				remaining.push(std::move(meta));
			}
		}

		idle_connections_ = std::move(remaining);
	}
}

}  // namespace tds
}  // namespace duckdb
