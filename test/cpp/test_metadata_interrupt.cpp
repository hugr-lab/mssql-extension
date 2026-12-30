// Review of #539: a metadata load that waits on another session's lock stops when the
// statement is interrupted.
//
// A load reads the catalog under LOCK_TIMEOUT 0 and, on a row another session's uncommitted
// DDL holds, reads again until mssql_metadata_timeout. At 0, which means no limit, nothing but
// the user ends that wait, so the retry's pauses ask ClientContext::IsInterrupted (the context
// is passed down every load). Connection::Interrupt() is what Ctrl-C calls.
//
// One connection holds an uncommitted CREATE TABLE; the other lists the catalog, which reads
// every object and so meets the held row, in autocommit and in a transaction. An interrupter
// fires after 2 s; a watchdog releases the hold after 30 s, so a regression fails here
// instead of hanging the job.
//
// mssql_exec waits on the statement itself, and a staged UPDATE on its JOIN,
// with no limit at mssql_query_timeout = 0: cases [3] to [5].
//
// Skips (exit 0) when MSSQL_TEST_PASS is unset, like the other live C++ tests.

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

#include "duckdb.hpp"
#include "mssql_extension.hpp"

using namespace duckdb;

namespace {

std::string getenv_or(const char *name, const char *fallback) {
	const char *v = std::getenv(name);
	return v && *v ? v : fallback;
}

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

int64_t Scalar(Connection &conn, const std::string &sql) {
	auto result = conn.Query(sql);
	if (result->HasError()) {
		std::cerr << "query failed: " << result->GetError().substr(0, 300) << std::endl;
		return -1;
	}
	auto chunk = result->Fetch();
	if (!chunk || chunk->size() == 0) {
		return -1;
	}
	return chunk->GetValue(0, 0).GetValue<int64_t>();
}

bool Run(Connection &conn, const std::string &sql) {
	auto result = conn.Query(sql);
	if (result->HasError()) {
		std::cerr << "query failed: " << result->GetError().substr(0, 300) << std::endl;
		return false;
	}
	return true;
}

std::string Dsn() {
	return "Server=" + getenv_or("MSSQL_TEST_HOST", "localhost") + "," + getenv_or("MSSQL_TEST_PORT", "1433") +
		   ";Database=TestDB;User Id=" + getenv_or("MSSQL_TEST_USER", "sa") +
		   ";Password=" + getenv_or("MSSQL_TEST_PASS", "") + ";TrustServerCertificate=yes";
}

//! `sql`, interrupted after 2 s. The watchdog ends the hold's transaction if that does not help. `label` names the
//! case.
void Interrupted(Connection &conn, Connection &hold, const std::string &sql, const std::string &label) {
	std::mutex m;
	std::condition_variable cv;
	bool finished = false;
	bool watchdog_fired = false;
	std::thread interrupter([&]() {
		std::unique_lock<std::mutex> lock(m);
		if (!cv.wait_for(lock, std::chrono::seconds(2), [&]() { return finished; })) {
			conn.Interrupt();
		}
	});
	std::thread watchdog([&]() {
		std::unique_lock<std::mutex> lock(m);
		if (!cv.wait_for(lock, std::chrono::seconds(30), [&]() { return finished; })) {
			watchdog_fired = true;
			Run(hold, "ROLLBACK");
		}
	});
	const auto started = std::chrono::steady_clock::now();
	auto result = conn.Query(sql);
	const double seconds =
		std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count() /
		1000.0;
	{
		std::lock_guard<std::mutex> lock(m);
		finished = true;
	}
	cv.notify_all();
	interrupter.join();
	watchdog.join();

	Check(result->HasError(), label + ": it fails");
	Check(result->HasError() && result->GetError().find("Interrupt") != std::string::npos, label + ": as interrupted");
	Check(!watchdog_fired && seconds < 10,
		  label + ": soon after the interrupt, not when the hold ends (" + std::to_string(seconds) + " s)");
	if (result->HasError()) {
		std::cout << "       " << result->GetError().substr(0, 160) << std::endl;
	}
}

//! The listing under the hold.
void InterruptedListing(Connection &conn, Connection &hold, const std::string &catalog, const std::string &label) {
	Interrupted(conn, hold, "SELECT count(*) FROM duckdb_tables() WHERE database_name = '" + catalog + "'", label);
}

}  // namespace

int main() {
	if (getenv_or("MSSQL_TEST_PASS", "").empty()) {
		std::cout << "MSSQL_TEST_PASS unset: skipping the metadata interrupt test" << std::endl;
		return 0;
	}
	DuckDB db(nullptr);
	db.LoadStaticExtension<MssqlExtension>();
	Connection hold(db);
	Connection conn(db);

	if (!Run(hold, "ATTACH '" + Dsn() + "' AS mi_hold (TYPE mssql)") ||
		!Run(hold, "SELECT mssql_exec('mi_hold', 'DROP TABLE IF EXISTS dbo.mi_held, dbo.mi_seen')") ||
		// The concurrency job's TestDB is created empty: the listing at the end looks for this one.
		!Run(hold,
			 "SELECT mssql_exec('mi_hold', 'CREATE TABLE dbo.mi_seen (id int); INSERT dbo.mi_seen VALUES (1)')") ||
		!Run(hold, "BEGIN") || !Run(hold, "SELECT mssql_exec('mi_hold', 'CREATE TABLE dbo.mi_held (id int)')")) {
		std::cout << "FAIL: could not set up the hold" << std::endl;
		return 1;
	}
	Run(conn, "SET mssql_metadata_timeout = 0");

	std::cout << "[1] autocommit" << std::endl;
	Run(conn, "ATTACH '" + Dsn() + "' AS mi_auto (TYPE mssql)");
	InterruptedListing(conn, hold, "mi_auto", "autocommit");
	Run(conn, "DETACH mi_auto");

	std::cout << "[2] in a transaction, on its pinned connection" << std::endl;
	Run(conn, "ATTACH '" + Dsn() + "' AS mi_tx (TYPE mssql)");
	Run(conn, "BEGIN");
	Run(conn, "SELECT * FROM mssql_scan('mi_tx', 'SELECT 1 AS one')");
	InterruptedListing(conn, hold, "mi_tx", "transaction");
	Check(Run(conn, "ROLLBACK"), "transaction: ROLLBACK after the interrupt");

	std::cout << "[3] mssql_exec with no timeout" << std::endl;
	Run(conn, "SET mssql_query_timeout = 0");
	const std::string wait = "SELECT mssql_exec('mi_tx', 'WAITFOR DELAY ''00:00:40''')";
	const std::string created = "SELECT connections_created FROM mssql_pool_stats('mi_tx')";
	Check(Scalar(conn, "SELECT mssql_exec('mi_tx', 'SELECT 1 AS one')") >= 0, "mssql_exec: one runs");
	const int64_t connections = Scalar(conn, created);
	Interrupted(conn, hold, wait, "mssql_exec");
	Check(Scalar(conn, "SELECT mssql_exec('mi_tx', 'SELECT 1 AS one')") >= 0, "mssql_exec: the next one runs");
	Check(connections > 0 && Scalar(conn, created) == connections, "mssql_exec: on the connection it was cancelled on");

	std::cout << "[4] mssql_exec in a transaction" << std::endl;
	Run(conn, "BEGIN");
	Check(Run(conn, "SELECT mssql_exec('mi_tx', 'INSERT dbo.mi_seen VALUES (2)')"), "mssql_exec: a row is written");
	Interrupted(conn, hold, wait, "mssql_exec in a transaction");
	Check(Run(conn, "ROLLBACK"), "mssql_exec in a transaction: ROLLBACK after the interrupt");
	Check(Scalar(conn, "SELECT n FROM mssql_scan('mi_tx', 'SELECT count_big(*) AS n FROM dbo.mi_seen')") == 1,
		  "mssql_exec in a transaction: the row is gone, the catalog usable");

	std::cout << "[5] a staged UPDATE waiting for a lock" << std::endl;
	// The hold lets the table be read, so the wait is the UPDATE's own, not its scan's.
	Check(Run(hold, "SELECT mssql_exec('mi_hold', 'SELECT id FROM dbo.mi_seen WITH (TABLOCK, HOLDLOCK)')"),
		  "the hold locks the table");
	Run(conn, "SET mssql_dml_pushdown = false");
	const std::string update = "UPDATE mi_tx.dbo.mi_seen SET id = id + 10";
	Interrupted(conn, hold, update, "UPDATE");
	Run(hold, "ROLLBACK");
	Check(Scalar(conn, "SELECT n FROM mssql_scan('mi_tx', 'SELECT max(id) AS n FROM dbo.mi_seen')") == 1,
		  "UPDATE: nothing is written");
	Check(Run(conn, update), "UPDATE: runs once the lock is gone");
	Run(conn, "RESET mssql_dml_pushdown");
	Run(conn, "RESET mssql_query_timeout");

	Run(conn, "RESET mssql_metadata_timeout");
	Check(Scalar(conn,
				 "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'mi_tx' AND table_name = 'mi_seen'") == 1,
		  "the hold released, the listing loads");
	Check(Scalar(conn, "SELECT active_connections FROM mssql_pool_stats('mi_tx')") == 0, "nothing is left checked out");
	Run(conn, "DETACH mi_tx");
	Run(hold, "SELECT mssql_exec('mi_hold', 'DROP TABLE IF EXISTS dbo.mi_seen')");

	std::cout << (failures ? "FAILED: " + std::to_string(failures) + " check(s)" : "all checks passed") << std::endl;
	return failures ? 1 : 0;
}
