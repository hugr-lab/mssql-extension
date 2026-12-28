// test/cpp/test_bcp_response.cpp
//
// Unit tests for BCPWriter::ParseBatchResponse: what the server answered to a bulk load's batch, alone or with the
// acknowledgement of an ATTENTION behind it in the same message.
//
// Why this file exists rather than a .test: whether the answer and the acknowledgement share a message, and whether a
// success crosses the ATTENTION, is the server's timing. Taking the acknowledgement for the batch's answer reports
// rows that are in as cancelled, or as none.
//
// Links against the built extension archive; run with `make test-cpp`.

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "copy/bcp_writer.hpp"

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

int main() {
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
	std::cout << (g_failures ? "FAILED\n" : "All tests passed\n");
	return g_failures ? 1 : 0;
}
