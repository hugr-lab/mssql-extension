// test/cpp/test_bcp_response.cpp
//
// Unit tests for BCPWriter::ParseBatchResponse: what the server answered to a bulk load's batch, alone or with the
// acknowledgement of an ATTENTION behind it in the same message.
//
// Why this file exists rather than a .test: whether the answer and the acknowledgement share a message, and whether a
// success crosses the ATTENTION, is the server's timing. Taking the acknowledgement for the batch's answer reports
// rows that are in as cancelled, or as none.
//
// And of BCPWriter::Finalize against a server that answers an ATTENTION and never acknowledges it, on a loopback
// socket: a batch that answered with a failure has ended, whatever became of the acknowledgement.
//
// Links against the built extension archive; run with `make test-cpp`.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <csignal>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "copy/bcp_writer.hpp"
#include "copy/target_resolver.hpp"
#include "duckdb.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "tds/tds_connection.hpp"

using duckdb::mssql::BCPWriter;

static int g_failures = 0;

static void Check(const std::string &what, bool ok) {
	std::cout << (ok ? "ok: " : "FAIL: ") << what << "\n";
	if (!ok) {
		++g_failures;
	}
}

static void AddDone(std::vector<uint8_t> &out, uint16_t status, uint8_t rows) {
	const uint8_t done[13] = {0xFD, static_cast<uint8_t>(status), static_cast<uint8_t>(status >> 8), 0xF0, 0, rows};
	out.insert(out.end(), done, done + 13);
}

static void AddError(std::vector<uint8_t> &out, const std::string &text) {
	std::vector<uint8_t> body = {0x43, 0x0A, 0, 0, 1, 14, static_cast<uint8_t>(text.size()), 0};
	for (char c : text) {
		body.push_back(static_cast<uint8_t>(c));
		body.push_back(0);
	}
	body.insert(body.end(), {0, 0, 1, 0, 0, 0});  // no server, no procedure, line 1
	out.push_back(0xAA);
	out.push_back(static_cast<uint8_t>(body.size()));
	out.push_back(0);
	out.insert(out.end(), body.begin(), body.end());
}

static bool ReadExactly(int fd, uint8_t *out, size_t size) {
	while (size > 0) {
		const ssize_t got = recv(fd, out, size, 0);
		if (got <= 0) {
			return false;
		}
		out += got;
		size -= static_cast<size_t>(got);
	}
	return true;
}

//! What Finalize throws when the server answers its ATTENTION with `answer` and nothing after it. `closed` says whether
//! the client closed the socket while the connection object was still there.
static std::string FinalizeUnacknowledged(const std::vector<uint8_t> &answer, bool &closed) {
	closed = false;
	const int listener = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t addr_size = sizeof(addr);
	if (listener < 0 || bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
		listen(listener, 1) != 0 || getsockname(listener, reinterpret_cast<sockaddr *>(&addr), &addr_size) != 0) {
		close(listener);
		return "no loopback listener";
	}
	duckdb::tds::TdsConnection conn;
	if (!conn.Connect("127.0.0.1", ntohs(addr.sin_port), 5) ||
		!conn.TransitionState(duckdb::tds::ConnectionState::Authenticating, duckdb::tds::ConnectionState::Executing)) {
		close(listener);
		return "no connection";
	}
	const int peer = accept(listener, nullptr, nullptr);
	close(listener);
	if (peer < 0) {
		return "no peer";
	}
	duckdb::DuckDB db(nullptr);
	duckdb::Connection con(db);
	// Past the client's own waits (1 s, then 5 s), so a client that leaves the socket open ends the thread too.
	timeval wait = {};
	wait.tv_sec = 15;
	setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
	std::thread server([&] {
		uint8_t attention[9];  // the header and the one byte the client sends behind it
		if (!ReadExactly(peer, attention, sizeof(attention)) || attention[0] != 0x06) {
			return;
		}
		const size_t size = 8 + answer.size();
		std::vector<uint8_t> packet = {0x04, 0x01, static_cast<uint8_t>(size >> 8), static_cast<uint8_t>(size), 0, 0,
									   1,	 0};
		packet.insert(packet.end(), answer.begin(), answer.end());
		if (send(peer, packet.data(), packet.size(), 0) != static_cast<ssize_t>(packet.size())) {
			return;
		}
		uint8_t next;
		closed = recv(peer, &next, 1, 0) == 0;
	});
	std::string error = "nothing";
	{
		duckdb::mssql::BCPCopyTarget target;
		BCPWriter writer(conn, target, {}, {}, duckdb::BufferManager::GetBufferManager(*con.context), 1 << 20,
						 *con.context, 1);
		try {
			writer.Finalize();
		} catch (const std::exception &ex) {
			error = duckdb::ErrorData(ex).RawMessage();
		}
	}
	server.join();
	close(peer);
	return error;
}

static void TestUnacknowledged() {
	constexpr uint16_t COUNT = 0x10, FAILED = 0x02;
	const std::string timeout = "MSSQL: BCP failed: no response within mssql_query_timeout (1 s); ";
	struct Case {
		std::string what;
		std::vector<uint8_t> answer;
		std::string expected;
		std::string error;
		bool closed;
	};
	std::vector<Case> cases(4);
	cases[0].what = "the server's own error, no acknowledgement";
	AddError(cases[0].answer, "Violation of PRIMARY KEY");
	AddDone(cases[0].answer, FAILED, 0);
	cases[0].expected = "MSSQL: BCP failed: Violation of PRIMARY KEY";
	cases[1].what = "a cancelled batch, no acknowledgement";
	AddDone(cases[1].answer, FAILED, 0);
	cases[1].expected = timeout + "the batch was cancelled";
	cases[2].what = "a loaded batch, no acknowledgement";
	AddDone(cases[2].answer, COUNT, 10);
	cases[2].expected = timeout + "the server had loaded the batch, whose rows stay unless a transaction undoes them";
	cases[3].what = "neither an answer of the batch nor an acknowledgement";
	cases[3].answer = {0xAB, 0, 0};	 // an empty INFO
	cases[3].expected = timeout + "the server did not confirm the cancellation and may still load the batch";
	// Each waits out the timeout and the acknowledgement's 5 s: together.
	std::vector<std::thread> threads;
	for (auto &c : cases) {
		threads.emplace_back([&c] { c.error = FinalizeUnacknowledged(c.answer, c.closed); });
	}
	for (auto &t : threads) {
		t.join();
	}
	for (auto &c : cases) {
		Check(c.what + ": " + c.error, c.error == c.expected);
		Check(c.what + ": the socket is closed", c.closed);
	}
}

//! Spec 103 D5: an answer without an end is not held past 64 MB, whether it comes in time or once the timeout's
//! ATTENTION is out.
static void TestAnswerPastItsCap(bool after_attention) {
	const int listener = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t addr_size = sizeof(addr);
	duckdb::tds::TdsConnection conn;
	int peer = -1;
	if (listener >= 0 && bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0 &&
		listen(listener, 1) == 0 && getsockname(listener, reinterpret_cast<sockaddr *>(&addr), &addr_size) == 0 &&
		conn.Connect("127.0.0.1", ntohs(addr.sin_port), 5) &&
		conn.TransitionState(duckdb::tds::ConnectionState::Authenticating, duckdb::tds::ConnectionState::Executing)) {
		peer = accept(listener, nullptr, nullptr);
	}
	close(listener);
	if (peer < 0) {
		Check("an answer past its cap: no loopback connection", false);
		return;
	}
#ifdef SO_NOSIGPIPE
	int one = 1;
	setsockopt(peer, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
	std::thread server([peer, after_attention] {
		uint8_t header[8] = {};
		while (after_attention && header[0] != 0x06) {
			if (recv(peer, header, sizeof(header), MSG_WAITALL) != static_cast<ssize_t>(sizeof(header))) {
				return;
			}
			std::vector<uint8_t> body(static_cast<size_t>(header[2]) * 256 + header[3] - sizeof(header));
			if (!body.empty() &&
				recv(peer, body.data(), body.size(), MSG_WAITALL) != static_cast<ssize_t>(body.size())) {
				return;
			}
		}
		std::vector<uint8_t> packet(32000);	 // no end of message
		packet[0] = 0x04;
		packet[2] = static_cast<uint8_t>(packet.size() >> 8);
		packet[3] = static_cast<uint8_t>(packet.size());
		for (size_t sent = 0; sent <= (size_t(65) << 20); sent += packet.size()) {
			size_t at = 0;
			while (at < packet.size()) {
				const ssize_t n = send(peer, packet.data() + at, packet.size() - at, 0);
				if (n <= 0) {
					return;
				}
				at += static_cast<size_t>(n);
			}
		}
		shutdown(peer, SHUT_WR);
	});
	std::string error = "nothing";
	{
		duckdb::DuckDB db(nullptr);
		duckdb::Connection con(db);
		duckdb::mssql::BCPCopyTarget target;
		BCPWriter writer(conn, target, {}, {}, duckdb::BufferManager::GetBufferManager(*con.context), 1 << 20,
						 *con.context, after_attention ? 1 : 30);
		try {
			writer.Finalize();
		} catch (const std::exception &ex) {
			error = duckdb::ErrorData(ex).RawMessage();
		}
	}
	server.join();
	close(peer);
	Check("an answer past its cap: " + error,
		  error == (after_attention
						? "MSSQL: BCP failed: no response within mssql_query_timeout (1 s); the server did not confirm "
						  "the cancellation and may still load the batch (The server's answer is longer than 67108864 "
						  "bytes)"
						: "MSSQL: BCP failed: the server's answer to the batch is longer than 64 MB; whether its rows "
						  "were loaded is not known"));
	Check("an answer past its cap: the connection is not reusable",
		  conn.GetState() == duckdb::tds::ConnectionState::Disconnected);
}

int main() {
	signal(SIGPIPE, SIG_IGN);  // a peer that sends to a closed connection: an error, not the end of the test
	TestAnswerPastItsCap(false);
	TestAnswerPastItsCap(true);
	constexpr uint16_t COUNT = 0x10, FAILED = 0x02, ATTN = 0x20;
	{
		std::vector<uint8_t> r;
		AddDone(r, COUNT, 10);
		auto b = BCPWriter::ParseBatchResponse(r);
		Check("a loaded batch", b.found_done && !b.failed && b.row_count == 10 && !b.attention_acknowledged);
		AddDone(r, ATTN, 0);
		b = BCPWriter::ParseBatchResponse(r);
		Check("a loaded batch, then the acknowledgement: its row count is kept",
			  b.found_done && !b.failed && b.row_count == 10 && b.attention_acknowledged);
	}
	{
		std::vector<uint8_t> r;
		AddDone(r, FAILED, 0);
		AddDone(r, ATTN, 0);
		auto b = BCPWriter::ParseBatchResponse(r);
		Check("a cancelled batch: failed, with no error of the server's",
			  b.found_done && b.failed && b.error_message.empty() && b.attention_acknowledged);
	}
	{
		std::vector<uint8_t> r;
		AddError(r, "Violation of PRIMARY KEY");
		AddDone(r, FAILED, 0);
		AddDone(r, ATTN, 0);
		auto b = BCPWriter::ParseBatchResponse(r);
		Check("the server's own error before the acknowledgement",
			  b.failed && b.error_message == "Violation of PRIMARY KEY" && b.attention_acknowledged);
	}
	{
		std::vector<uint8_t> r;
		AddDone(r, ATTN, 0);
		auto b = BCPWriter::ParseBatchResponse(r);
		Check("the acknowledgement alone is no answer of the batch", !b.found_done && b.attention_acknowledged);
	}
	{
		std::vector<uint8_t> r;
		AddDone(r, COUNT, 10);
		r.resize(r.size() - 1);
		Check("a DONE cut short is none", !BCPWriter::ParseBatchResponse(r).found_done);
	}
	TestUnacknowledged();
	std::cout << (g_failures ? "FAILED\n" : "All tests passed\n");
	return g_failures ? 1 : 0;
}
