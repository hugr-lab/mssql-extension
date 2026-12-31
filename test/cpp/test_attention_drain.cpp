// test/cpp/test_attention_drain.cpp
// Spec 103 D5: TdsConnection::WaitForAttentionAck, what a cancelled statement still had to send being read and not
// kept. Against a loopback peer, with no SQL Server.
//
// What is checked: the acknowledgement is found wherever the packets cut it; the connection is Idle after it, through
// the simple query's cancel too, and TdsConnection::Close does not wait on; bytes that only look like it are not
// taken for it; a remainder of 10 MB is never held; a frame of an impossible length ends the wait and the connection.
//
// And D15: what a simple query keeps of an answer is bounded, whatever the server repeats, and mssql_exec's keeps
// neither rows nor messages.

#ifdef _WIN32
#include <cstdio>
int main() {
	std::printf("test_attention_drain: not built on Windows (CI runs the standalone list on POSIX)\n");
	return 0;
}
#else

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "copy/load_transaction.hpp"
#include "duckdb.hpp"
#include "mssql_extension.hpp"
#include "query/mssql_result_stream.hpp"
#include "query/mssql_simple_query.hpp"
#include "tds/tds_connection.hpp"
#include "tds/tds_protocol.hpp"
#include "tds/tds_socket.hpp"

// The largest single allocation of a thread that asks to be watched: a vector that held the remainder would have to
// make one as large.
static thread_local bool watched = false;
static thread_local size_t largest_allocation = 0;

static void *Allocate(size_t size) {
	if (watched) {
		largest_allocation = std::max(largest_allocation, size);
	}
	void *memory = std::malloc(size ? size : 1);
	if (!memory) {
		throw std::bad_alloc();
	}
	return memory;
}
void *operator new(size_t size) {
	return Allocate(size);
}
void *operator new[](size_t size) {
	return Allocate(size);
}
// An alignment of its own is what the parser's buffer asks for (HookedAllocator).
void *operator new(size_t size, std::align_val_t) {
	return Allocate(size);	// malloc's alignment is what it asks for
}
void operator delete(void *memory, std::align_val_t) noexcept {
	std::free(memory);
}
void operator delete(void *memory, size_t, std::align_val_t) noexcept {
	std::free(memory);
}
void operator delete(void *memory) noexcept {
	std::free(memory);
}
void operator delete[](void *memory) noexcept {
	std::free(memory);
}
void operator delete(void *memory, size_t) noexcept {
	std::free(memory);
}
void operator delete[](void *memory, size_t) noexcept {
	std::free(memory);
}

namespace {

using duckdb::MSSQLSimpleQuery;
using duckdb::tds::ConnectionState;
using duckdb::tds::TdsConnection;
using duckdb::tds::TdsProtocol;
using Bytes = std::vector<uint8_t>;

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

constexpr uint16_t DONE_FINAL = 0x0000, DONE_COUNT = 0x0010, DONE_ATTN = 0x0020;

Bytes Done(uint16_t status, uint8_t token = 0xFD) {
	return {token, static_cast<uint8_t>(status), static_cast<uint8_t>(status >> 8), 0xC1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
}

Bytes Packet(const Bytes &payload, bool end_of_message) {
	const size_t size = 8 + payload.size();
	Bytes p = {0x04,
			   static_cast<uint8_t>(end_of_message ? 1 : 0),
			   static_cast<uint8_t>(size >> 8),
			   static_cast<uint8_t>(size),
			   0,
			   0,
			   1,
			   0};
	p.insert(p.end(), payload.begin(), payload.end());
	return p;
}

void Add(Bytes &to, const Bytes &bytes) {
	to.insert(to.end(), bytes.begin(), bytes.end());
}

//! `payload` as one message, cut into packets of the given payload sizes; the last size repeats.
Bytes Message(const Bytes &payload, const std::vector<size_t> &sizes) {
	Bytes out;
	size_t at = 0, i = 0;
	while (at < payload.size()) {
		const size_t size = std::min(sizes[std::min(i++, sizes.size() - 1)], payload.size() - at);
		const Bytes part(payload.begin() + static_cast<std::ptrdiff_t>(at),
						 payload.begin() + static_cast<std::ptrdiff_t>(at + size));
		at += size;
		Add(out, Packet(part, at == payload.size()));
	}
	return out;
}

bool SendAll(int fd, const Bytes &bytes) {
	size_t at = 0;
	while (at < bytes.size()) {
		const ssize_t n = send(fd, bytes.data() + at, bytes.size() - at, 0);
		if (n <= 0) {
			return false;
		}
		at += static_cast<size_t>(n);
	}
	return true;
}

//! Reads whole packets until one of `type` has come.
bool AwaitPacket(int fd, uint8_t type) {
	while (true) {
		Bytes head(8);
		if (recv(fd, head.data(), 8, MSG_WAITALL) != 8) {
			return false;
		}
		Bytes rest((static_cast<size_t>(head[2]) << 8 | head[3]) - 8);
		if (!rest.empty() && recv(fd, rest.data(), rest.size(), MSG_WAITALL) != static_cast<ssize_t>(rest.size())) {
			return false;
		}
		if (head[0] == type && (head[1] & 1)) {
			return true;
		}
	}
}

//! An answer too long to be laid out: `first`, `packet` `times` over, `last`.
struct Answer {
	Bytes first;
	Bytes packet;
	size_t times = 0;
	Bytes last;

	Answer(Bytes whole) : first(std::move(whole)) {}  // NOLINT: converting
	Answer(Bytes first_p, Bytes packet_p, size_t times_p, Bytes last_p)
		: first(std::move(first_p)), packet(std::move(packet_p)), times(times_p), last(std::move(last_p)) {}

	bool Send(int fd) const {
		if (!SendAll(fd, first)) {
			return false;
		}
		for (size_t i = 0; i < times; i++) {
			if (!SendAll(fd, packet)) {
				return false;
			}
		}
		return SendAll(fd, last);
	}
};

//! A connection to a peer that sends `at_request` when a SQL batch has come, and `at_attention` when an ATTENTION has.
struct Peer {
	std::shared_ptr<TdsConnection> connection = std::make_shared<TdsConnection>();
	std::thread server;
	int fd = -1;

	Peer(Answer at_request, Bytes at_attention) {
		const int listener = socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in addr = {};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		socklen_t size = sizeof(addr);
		if (listener < 0 || bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
			listen(listener, 1) != 0 || getsockname(listener, reinterpret_cast<sockaddr *>(&addr), &size) != 0 ||
			!connection->Connect("127.0.0.1", ntohs(addr.sin_port), 5) ||
			!connection->TransitionState(ConnectionState::Authenticating, ConnectionState::Idle) ||
			(fd = accept(listener, nullptr, nullptr)) < 0) {
			std::cerr << "no loopback connection" << std::endl;
			std::exit(2);
		}
		close(listener);
#ifdef SO_NOSIGPIPE
		int one = 1;
		setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
		const int peer = fd;
		server = std::thread([peer, at_request, at_attention] {
			if (!at_request.first.empty() && (!AwaitPacket(peer, 0x01) || !at_request.Send(peer))) {
				return;
			}
			if (AwaitPacket(peer, 0x06)) {
				SendAll(peer, at_attention);
			}
		});
	}
	~Peer() {
		connection.reset();	 // the peer's read ends, and with it the thread
		shutdown(fd, SHUT_RDWR);
		server.join();
		close(fd);
	}
};

//! Whether the wait finds the acknowledgement in `answer`; `state` is the connection's afterwards.
bool Drained(const Bytes &answer, ConnectionState &state, int timeout_ms = 5000) {
	Peer peer(Bytes(), answer);
	peer.connection->TransitionState(ConnectionState::Idle, ConnectionState::Executing);
	const bool sent = peer.connection->SendAttention();
	const bool acknowledged = sent && peer.connection->WaitForAttentionAck(timeout_ms);
	state = peer.connection->GetState();
	return acknowledged;
}

void CheckDrained(const std::string &what, const Bytes &answer) {
	ConnectionState state;
	const bool acknowledged = Drained(answer, state);
	Check(acknowledged && state == ConnectionState::Idle, what + ": acknowledged, the connection Idle");
}

//! Nothing that ends in an acknowledgement: the wait runs out, or the connection is lost.
void CheckNotDrained(const std::string &what, const Bytes &answer) {
	ConnectionState state;
	const bool acknowledged = Drained(answer, state, 200);
	Check(!acknowledged && state == ConnectionState::Disconnected, what + ": no acknowledgement, disconnected");
}

//! Rows cut short by the ATTENTION, as far as the drain is concerned: bytes, the look of an acknowledgement in them.
Bytes Remainder(size_t size) {
	Bytes out;
	out.reserve(size + 16);
	while (out.size() < size) {
		Add(out, Done(DONE_ATTN));
		out.push_back(0xD1);
	}
	out.resize(size);
	return out;
}

void TestWhereThePacketsCut() {
	std::cout << "The acknowledgement, wherever the packets cut it" << std::endl;
	const Bytes ack = Done(DONE_ATTN);
	CheckDrained("alone in its message", Message(ack, {13}));
	CheckDrained("a DONEPROC", Message(Done(DONE_ATTN, 0xFE), {13}));
	Bytes rows = Remainder(9000);
	Add(rows, ack);
	CheckDrained("inside the last packet", Message(rows, {4088}));
	for (size_t cut = 1; cut < 13; cut++) {
		CheckDrained("across the last two packets, cut after " + std::to_string(cut) + " bytes",
					 Message(rows, {9000 + cut, 13 - cut}));
	}
	Bytes few = Remainder(40);
	Add(few, ack);
	CheckDrained("in packets of 1 byte", Message(few, {1}));
	CheckDrained("in packets of 3 bytes", Message(few, {3}));
	Bytes with_empty = Packet(ack, false);
	Add(with_empty, Packet({}, true));
	CheckDrained("before an empty last packet", with_empty);
	Bytes two = Message(Done(DONE_COUNT), {13});
	Add(two, Message(ack, {13}));
	CheckDrained("in a message after the statement's own answer", two);
}

void TestWhatIsNone() {
	std::cout << "What is no acknowledgement" << std::endl;
	CheckNotDrained("a DONE without DONE_ATTN", Message(Done(DONE_FINAL), {13}));
	Bytes behind = Done(DONE_ATTN);
	behind.push_back(0);
	CheckNotDrained("a DONE_ATTN that is not the message's end", Message(behind, {4088}));
	Bytes short_message = Done(DONE_ATTN);
	short_message.pop_back();
	CheckNotDrained("a message of 12 bytes", Message(short_message, {12}));
	const Bytes ack = Done(DONE_ATTN);
	Bytes split = Packet(Bytes(ack.begin(), ack.begin() + 5), true);
	Add(split, Packet(Bytes(ack.begin() + 5, ack.end()), true));
	CheckNotDrained("one cut by the end of a message", split);
	// The same bytes without a peer: above, a peer that is late would look like one whose answer was refused.
	const auto ends = [](const Bytes &tail) { return TdsProtocol::EndsInAttentionAck(tail.data(), tail.size()); };
	const Bytes second(ack.begin() + 5, ack.end());
	Check(ends(ack) && !ends(Done(DONE_FINAL)) && !ends(Done(DONE_ATTN, 0xD1)) && !ends(behind) &&
			  !ends(short_message) && !ends(second) && !TdsProtocol::EndsInAttentionAck(nullptr, 0),
		  "EndsInAttentionAck says so of the bytes alone");

	ConnectionState state;
	Bytes frame = Packet(Remainder(100), false);
	Add(frame, {0x04, 0x01, 0x80, 0x00, 0, 0, 1, 0});
	const auto start = std::chrono::steady_clock::now();
	const bool acknowledged = Drained(frame, state);
	Check(!acknowledged && state == ConnectionState::Disconnected &&
			  std::chrono::steady_clock::now() - start < std::chrono::seconds(3),
		  "a frame of 32768 bytes ends the wait at once, the connection disconnected");
}

void TestLargeRemainder() {
	std::cout << "A remainder of 10 MB" << std::endl;
	Bytes payload = Remainder(10 << 20);
	Add(payload, Done(DONE_ATTN));
	const Bytes answer = Message(payload, {32759});
	Peer peer(Bytes(), answer);
	peer.connection->TransitionState(ConnectionState::Idle, ConnectionState::Executing);
	peer.connection->SendAttention();
	largest_allocation = 0;
	watched = true;
	const bool acknowledged = peer.connection->WaitForAttentionAck(5000);
	watched = false;
	Check(acknowledged && peer.connection->GetState() == ConnectionState::Idle,
		  "is read to its end, the connection Idle");
	Check(largest_allocation > 0 && largest_allocation <= 128 * 1024,
		  "is not held: the largest allocation was " + std::to_string(largest_allocation) + " bytes");
}

void TestThroughTheCallers() {
	std::cout << "Through its callers" << std::endl;
	Bytes payload = Remainder(10 << 20);
	Add(payload, Done(DONE_ATTN));
	const Bytes answer = Message(payload, {32000});
	{
		Peer peer(Bytes(), answer);
		peer.connection->TransitionState(ConnectionState::Idle, ConnectionState::Executing);
		const auto start = std::chrono::steady_clock::now();
		peer.connection->Close();
		Check(peer.connection->GetState() == ConnectionState::Disconnected &&
				  std::chrono::steady_clock::now() - start < std::chrono::seconds(4),
			  "TdsConnection::Close of an executing connection does not wait for its timeout");
	}
	{
		// One int column "a", a row, and no end of the message: the callback stops the query.
		const Bytes first = {0x81, 1, 0, 0, 0, 0, 0, 0, 0, 0x38, 1, 'a', 0, 0xD1, 42, 0, 0, 0};
		Peer peer(Packet(first, false), answer);
		int rows = 0;
		MSSQLSimpleQuery::ExecuteWithCallback(*peer.connection, "select a from t",
											  [&](const std::vector<std::string> &) {
												  rows++;
												  return false;
											  });
		Check(rows == 1 && peer.connection->GetState() == ConnectionState::Idle,
			  "a simple query its callback stops leaves the connection Idle");
	}
	{
		// No answer to the statement: its timeout cancels it.
		Peer peer(Bytes(), answer);
		const auto result = MSSQLSimpleQuery::Execute(*peer.connection, "waitfor delay '1:00'", 200);
		Check(!result.success && peer.connection->GetState() == ConnectionState::Idle,
			  "a simple query that timed out leaves the connection Idle");
	}
}

//! One nvarchar(4000) column "a".
const Bytes TEXT_COLUMN = {0x81, 1, 0, 0, 0, 0, 0, 0, 0, 0xE7, 0x40, 0x1F, 9, 4, 0xD0, 0, 52, 1, 'a', 0};

Bytes TextRow() {
	Bytes row = {0xD1, 0x40, 0x1F};
	for (int i = 0; i < 4000; i++) {
		row.push_back('x');
		row.push_back(0);
	}
	return row;
}

//! `name` stands for the server's and the procedure's.
Bytes Info(const std::string &text, uint8_t token = 0xAB, const std::string &name = std::string()) {
	Bytes body = {1, 0, 0, 0, 1, 0, static_cast<uint8_t>(text.size()), static_cast<uint8_t>(text.size() >> 8)};
	for (const char c : text) {
		body.push_back(static_cast<uint8_t>(c));
		body.push_back(0);
	}
	for (int i = 0; i < 2; i++) {
		body.push_back(static_cast<uint8_t>(name.size()));
		for (const char c : name) {
			body.push_back(static_cast<uint8_t>(c));
			body.push_back(0);
		}
	}
	body.insert(body.end(), {1, 0, 0, 0});	// line 1
	Bytes info = {token, static_cast<uint8_t>(body.size()), static_cast<uint8_t>(body.size() >> 8)};
	Add(info, body);
	return info;
}

Bytes ServerError(const std::string &text) {
	return Info(text, 0xAA);
}

//! `first`, then packets of `token` until there are `size` bytes, then a DONE.
Answer Repeated(const Bytes &first, const Bytes &token, size_t size) {
	Bytes payload;
	while (payload.empty() || payload.size() + token.size() <= 32000) {
		Add(payload, token);
	}
	return Answer(Packet(first, false), Packet(payload, false), size / payload.size() + 1,
				  Packet(Done(DONE_COUNT), true));
}

void TestWhatIsKeptIsBounded() {
	std::cout << "What a simple query keeps" << std::endl;
	constexpr size_t MB = size_t(1) << 20;
	const std::string held_cap = "The server's answer is longer than 67108864 bytes";
	const Bytes endless_value = [] {
		// One row of an nvarchar(max) with a chunk of 2 GB: what has come of it waits in the parser's buffer.
		Bytes first = {0x81, 1, 0, 0, 0, 0, 0, 0, 0, 0xE7, 0xFF, 0xFF, 9, 4, 0xD0, 0, 52, 1, 'a', 0, 0xD1};
		Add(first, {0xFE, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F});
		return first;
	}();

	const auto refused = [](const std::string &what, const Answer &answer, const std::string &cause,
							const std::function<duckdb::SimpleQueryResult(TdsConnection &)> &run) {
		Peer peer(answer, {});
		const auto result = run(*peer.connection);
		Check(!result.success && result.error_number == 0 && result.error_message == cause &&
				  peer.connection->GetState() == ConnectionState::Disconnected,
			  what + ": refused, disconnected (" + result.error_message + ")");
	};
	const auto execute = [](TdsConnection &connection) { return MSSQLSimpleQuery::Execute(connection, "x"); };
	const auto each_row = [](TdsConnection &connection) {
		return MSSQLSimpleQuery::ExecuteWithCallback(connection, "x",
													 [](const std::vector<std::string> &) { return true; });
	};
	// A value is kept as UTF-8, so half of its bytes.
	refused("kept rows", Repeated(TEXT_COLUMN, TextRow(), 140 * MB), held_cap, execute);
	refused("result sets without end", Repeated({}, TEXT_COLUMN, 20 * MB), held_cap, each_row);
	refused("a value without end", Repeated(endless_value, Bytes(8000, 'x'), 70 * MB), held_cap, each_row);
	refused("a COMMIT's messages", Repeated({}, Info(std::string(1000, 'm')), 2 * MB),
			"The server's answer is longer than 1048576 bytes",
			[](TdsConnection &connection) { return MSSQLSimpleQuery::ExecuteControl(connection, "commit"); });

	{
		Peer peer(Repeated(TEXT_COLUMN, TextRow(), 140 * MB), {});
		size_t rows = 0;
		const auto result =
			MSSQLSimpleQuery::ExecuteWithCallback(*peer.connection, "x", [&](const std::vector<std::string> &row) {
				rows += row[0].size() == 4000;
				return true;
			});
		Check(result.success && rows > 18000 && peer.connection->GetState() == ConnectionState::Idle,
			  "rows a callback takes are not kept, and not refused: " + std::to_string(rows));
	}
	{
		Bytes token = TextRow();
		Add(token, Info("50 percent"));
		Peer peer(Repeated(TEXT_COLUMN, token, 140 * MB), {});
		size_t messages = 0;
		largest_allocation = 0;
		watched = true;
		MSSQLSimpleQuery::CountOptions options;
		options.on_info = [&](const duckdb::tds::TdsInfo &info) { messages += info.message == "50 percent"; };
		const auto result = MSSQLSimpleQuery::ExecuteForCount(*peer.connection, "x", options);
		watched = false;
		Check(result.success && result.rows.empty() && result.result_sets.empty() && messages > 18000 &&
				  peer.connection->GetState() == ConnectionState::Idle,
			  "for the count alone nothing is kept, every message is given: " + std::to_string(messages));
		Check(largest_allocation > 0 && largest_allocation <= 256 * 1024,
			  "the largest allocation was " + std::to_string(largest_allocation) + " bytes");
	}
	{
		// A sql_variant of more bytes than one can have.
		Bytes payload = {0x81, 1, 0, 0, 0, 0, 0, 0, 0, 0x62, 0x49, 0x1F, 0, 0, 1, 'a', 0, 0xD1, 0xFF, 0xFF, 0xFF, 0x7F};
		Add(payload, Done(DONE_COUNT));
		Peer peer(Message(payload, {32000}), {});
		const auto result = MSSQLSimpleQuery::ExecuteForCount(*peer.connection, "x", 5000);
		Check(!result.success && result.error_message.find("TDS parse error: ROW parse error") == 0 &&
				  peer.connection->GetState() == ConnectionState::Idle,
			  "a row passed over whose length is impossible is a parse error: " + result.error_message);
	}
	{
		// The message comes, the statement goes on: the error leaves the connection usable.
		Peer peer(Packet(Info("m"), false), Message(Done(DONE_ATTN), {13}));
		bool thrown = false;
		try {
			MSSQLSimpleQuery::CountOptions options;
			options.on_info = [](const duckdb::tds::TdsInfo &) { throw std::runtime_error("the log is full"); };
			MSSQLSimpleQuery::ExecuteForCount(*peer.connection, "x", options);
		} catch (const std::runtime_error &) {
			thrown = true;
		}
		Check(thrown && peer.connection->GetState() == ConnectionState::Idle,
			  "an error of the message's callback cancels the statement, the connection Idle");
	}
	{
		// An error, then messages past the limit: how the COMMIT ended is not known.
		Peer peer(Repeated(ServerError("no"), Info(std::string(1000, 'm')), 2 * MB), {});
		const auto result = MSSQLSimpleQuery::ExecuteControl(*peer.connection, "commit");
		Check(!result.success && result.error_number == 0 &&
				  result.error_message.find("The server's answer is longer than 1048576 bytes; before that: ") == 0 &&
				  result.error_message.find("no", 60) != std::string::npos,
			  "an error before the limit does not say how the statement ended: " + result.error_message);
	}
	{
		// No answer and no timeout: the wait asks once a second, and ends when told to.
		Peer peer(Bytes(), Message(Done(DONE_ATTN), {13}));
		MSSQLSimpleQuery::CountOptions options;
		options.timeout_ms = 0;
		int asked = 0;
		options.on_wait = [&]() {
			if (++asked == 3) {
				throw duckdb::InterruptException();
			}
		};
		bool interrupted = false;
		const auto start = std::chrono::steady_clock::now();
		try {
			MSSQLSimpleQuery::ExecuteForCount(*peer.connection, "waitfor", options);
		} catch (const duckdb::InterruptException &) {
			interrupted = true;
		}
		Check(interrupted && std::chrono::steady_clock::now() - start < std::chrono::seconds(5) &&
				  peer.connection->GetState() == ConnectionState::Idle,
			  "a wait with no timeout is interrupted, the connection Idle");
	}
	{
		// The wait's slices do not move the timeout.
		Peer peer(Bytes(), Message(Done(DONE_ATTN), {13}));
		MSSQLSimpleQuery::CountOptions options;
		options.timeout_ms = 1500;
		options.on_wait = []() {};
		const auto start = std::chrono::steady_clock::now();
		const auto result = MSSQLSimpleQuery::ExecuteForCount(*peer.connection, "waitfor", options);
		const auto took = std::chrono::steady_clock::now() - start;
		Check(result.error_message == "Query timeout" && took >= std::chrono::milliseconds(1400) &&
				  took < std::chrono::seconds(4) && peer.connection->GetState() == ConnectionState::Idle,
			  "a wait in slices ends at its timeout: " + result.error_message);
	}
}

//! A scan's messages wait for the next chunk, which a server may never send.
void TestScanMessagesAreBounded() {
	std::cout << "What a scan keeps of the messages" << std::endl;
	duckdb::DuckDB db(nullptr);
	db.LoadStaticExtension<duckdb::MssqlExtension>();
	duckdb::Connection conn(db);
	conn.Query("CALL enable_logging(level := 'info')");
	Peer peer(Repeated(TEXT_COLUMN, Info(std::string(200, 'm'), 0xAB, std::string(200, 'n')), size_t(3) << 20), {});
	{
		duckdb::MSSQLResultStream stream(peer.connection, duckdb::tds::Request("select a from t"), "ctx", true,
										 duckdb::tds::GeometryAs::Geometry);
		stream.SetMessageLimit(size_t(1) << 20);
		stream.Initialize();
		duckdb::DataChunk chunk;
		chunk.Initialize(duckdb::Allocator::DefaultAllocator(), stream.GetColumnTypes());
		Check(stream.FillChunk(chunk) == 0 && stream.HasPendingWarnings(), "the stream ends with no row");
		conn.BeginTransaction();
		stream.SurfaceWarnings(*conn.context);
		conn.Commit();
	}
	const auto count = [&](const std::string &like) {
		auto result = conn.Query("SELECT count(*) FROM duckdb_logs WHERE message LIKE '" + like + "'");
		return result->HasError() ? int64_t(-1) : result->Fetch()->GetValue(0, 0).GetValue<int64_t>();
	};
	const int64_t kept = count("%mmmm%");
	Check(kept > 1000 && kept * 600 <= (int64_t(1) << 20), "at most the limit is kept: " + std::to_string(kept));
	Check(count("%more messages of the server were not kept%") == 1, "the rest is counted in one warning");
}

void TestBeginNamesTheCause() {
	std::cout << "BEGIN TRANSACTION" << std::endl;
	const Bytes too_long = {0x04, 0x01, 0x80, 0x00, 0, 0, 1, 0};
	Bytes endless;
	for (int i = 0; i < 40; i++) {
		Add(endless, Packet(Bytes(32000, 0xAB), false));
	}
	const std::pair<Bytes, std::string> cases[] = {{too_long, "Invalid TDS packet length: 32768"},
												   {endless, "longer than 1048576 bytes"}};
	for (const auto &c : cases) {
		Peer peer(c.first, {});
		std::string error = "nothing";
		try {
			duckdb::mssql::LoadTransaction transaction;
			transaction.Begin(peer.connection, false);
		} catch (const std::exception &e) {
			error = duckdb::ErrorData(e).RawMessage();
		}
		Check(error.find(c.second) != std::string::npos && peer.connection->GetState() == ConnectionState::Disconnected,
			  "names the cause: " + error);
	}
}

}  // namespace

int main() {
	signal(SIGPIPE, SIG_IGN);  // a peer that sends to a closed connection: an error, not the end of the test
	TestWhereThePacketsCut();
	TestWhatIsNone();
	TestLargeRemainder();
	TestThroughTheCallers();
	TestWhatIsKeptIsBounded();
	TestScanMessagesAreBounded();
	TestBeginNamesTheCause();
	std::cout << (failures ? "FAILED: " + std::to_string(failures) : std::string("all passed")) << std::endl;
	return failures ? 1 : 0;
}
#endif
