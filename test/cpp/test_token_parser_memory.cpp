// test/cpp/test_token_parser_memory.cpp
//
// Spec 099 D1 / D5: what the token parser tells its memory hook. The stream reserves with DuckDB what the hook
// is told, so the hook's account must equal the buffer's capacity after every step. ReleaseRawRow gives back a
// buffer a long row grew; under a low limit `keep` is below the capacity it replaces a buffer with (4 MiB), and a
// capacity between the two was replaced by a LARGER one, the difference wrapping as a size_t: the stream's whole
// reservation was let go (review of #772).
//
// No SQL Server, no DuckDB runtime. Part of STANDALONE_TEST_SOURCES (`make test-cpp`), which CI runs.

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "mssql_memory_hook.hpp"
#include "tds/tds_token_parser.hpp"

using duckdb::tds::TokenParser;

static int g_failures = 0;

static void Check(bool ok, const std::string &what) {
	if (ok) {
		return;
	}
	std::cerr << "FAIL: " << what << std::endl;
	g_failures++;
}

//! The stream's side: what was grown and given back, and a give-back larger than what is held noted.
class RecordingHook : public duckdb::mssql::MemoryHook {
public:
	void Grow(size_t bytes) override {
		held += bytes;
	}
	void Shrink(size_t bytes) override {
		if (bytes > held) {
			over_shrunk = true;
			held = 0;
			return;
		}
		held -= bytes;
	}
	size_t held = 0;
	bool over_shrunk = false;
};

static const size_t KIB = 1024;
static const size_t MIB = 1024 * 1024;

//! A parser whose buffer has `capacity` and holds `held` bytes: one Feed of `capacity` grows it (capacity 0 doubles
//! to the length fed), Reset keeps the capacity and drops the bytes, as a long row consumed leaves it.
static void Prepare(TokenParser &parser, RecordingHook &hook, size_t capacity, size_t held) {
	parser.SetMemoryHook(&hook);
	parser.Feed(std::vector<uint8_t>(capacity, 0));
	parser.Reset();
	parser.Feed(std::vector<uint8_t>(held, 0));
}

// A capacity above keep and under 4 MiB, as a 2-4 MB row leaves it under memory_limit = '70MB' on ten threads (a
// budget of 1.75 MB, keep 3.5 MB); here keep is 512 KiB, the least budget's. Nothing is given back, and the account
// still equals the capacity.
static void TestCapacityUnderRetainedIsKept() {
	TokenParser parser;
	RecordingHook hook;
	Prepare(parser, hook, 3 * MIB, 100);
	const size_t before = parser.HeldBytes();
	Check(hook.held == before, "3 MiB: the hook holds the capacity before ReleaseRawRow");
	parser.ReleaseRawRow(512 * KIB);
	Check(!hook.over_shrunk, "3 MiB, keep 512 KiB: never given back more than was grown");
	Check(parser.HeldBytes() == before, "3 MiB, keep 512 KiB: the buffer is kept, not grown to 4 MiB");
	Check(hook.held == parser.HeldBytes(), "3 MiB, keep 512 KiB: the hook holds the capacity after ReleaseRawRow");
}

// A long row's buffer past 4 MiB is replaced by a 4 MiB one, and the difference is given back.
static void TestCapacityPastRetainedIsGivenBack() {
	TokenParser parser;
	RecordingHook hook;
	Prepare(parser, hook, 16 * MIB, 100);
	parser.ReleaseRawRow(512 * KIB);
	Check(!hook.over_shrunk, "16 MiB: never given back more than was grown");
	Check(parser.HeldBytes() < 16 * MIB, "16 MiB, keep 512 KiB: the buffer is given back");
	Check(parser.HeldBytes() >= 4 * MIB, "16 MiB, keep 512 KiB: it keeps 4 MiB");
	Check(hook.held == parser.HeldBytes(), "16 MiB: the hook holds the capacity after ReleaseRawRow");
}

// A buffer within `keep` (rows of the usual size) keeps its capacity: no regrowth per chunk.
static void TestCapacityWithinKeepIsKept() {
	TokenParser parser;
	RecordingHook hook;
	Prepare(parser, hook, 3 * MIB, 100);
	const size_t before = parser.HeldBytes();
	parser.ReleaseRawRow(64 * MIB);
	Check(parser.HeldBytes() == before, "3 MiB, keep 64 MiB: the buffer is kept");
	Check(hook.held == parser.HeldBytes(), "3 MiB, keep 64 MiB: the hook holds the capacity");
}

// A buffer still holding most of its bytes is kept whatever its capacity: they are the next rows'.
static void TestFullBufferIsKept() {
	TokenParser parser;
	RecordingHook hook;
	Prepare(parser, hook, 16 * MIB, 8 * MIB);
	const size_t before = parser.HeldBytes();
	parser.ReleaseRawRow(512 * KIB);
	Check(parser.HeldBytes() == before, "16 MiB holding 8 MiB: the buffer is kept");
	Check(hook.held == parser.HeldBytes(), "16 MiB holding 8 MiB: the hook holds the capacity");
}

int main() {
	TestCapacityUnderRetainedIsKept();
	TestCapacityPastRetainedIsGivenBack();
	TestCapacityWithinKeepIsKept();
	TestFullBufferIsKept();

	if (g_failures > 0) {
		std::cerr << g_failures << " check(s) failed" << std::endl;
		return 1;
	}
	std::cout << "All token parser memory tests passed" << std::endl;
	return 0;
}
