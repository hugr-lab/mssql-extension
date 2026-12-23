// Spec 085 task 26 (PR 5): the log tail's records (backup_log_tail.hpp) on the committed samples, whose
// expected values are fn_dump_dblog's over the same files (SQL Server 2025, 2026-11-19: every record of
// log.trn, 1628, equal on LSN, operation, context, transaction, page and allocation unit), and the
// blocks the reader refuses. DuckDB-free.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_crypto.hpp"
#include "backup/backup_fuzzy.hpp"
#include "backup/backup_log_tail.hpp"
#include "backup/backup_log_truncates.hpp"
#include "backup/backup_mtf.hpp"
#include "backup/backup_set.hpp"
#include "fuzzy_reference.hpp"

using namespace duckdb::mssql::backup;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

const std::string DIR = "test/data/backup/";

std::vector<uint8_t> ReadAll(const std::string &path) {
	std::ifstream in(path, std::ios::binary);
	return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::vector<LogRecord> RecordsOf(const std::string &name) {
	const auto bytes = ReadAll(DIR + name);
	MemoryAccess file(name, bytes.data(), bytes.size());
	const auto layout = WalkMtf(file);
	LogTailReader tail(file, layout, LogBlockHeaderBytes(16));
	std::vector<LogRecord> records;
	tail.ForEach([&](const LogRecord &r) { records.push_back(r); });
	return records;
}

std::string LsnOf(const LogRecord &r) {
	char buf[32];
	snprintf(buf, sizeof(buf), "%08X:%08X:%04X", r.lsn.vlf, r.lsn.block, r.lsn.slot);
	return buf;
}

std::string ErrorOf(const std::function<void()> &f) {
	try {
		f();
	} catch (FormatError &e) {
		return e.what();
	}
	return "";
}

//! A 512-byte log block holding `records` empty records of fixed length `fixed` after its header of
//! `header` bytes.
std::vector<uint8_t> Block(uint16_t records, uint16_t fixed, uint16_t header = 72) {
	std::vector<uint8_t> b(512, 0);
	auto put16 = [&](size_t at, uint16_t v) {
		b[at] = static_cast<uint8_t>(v);
		b[at + 1] = static_cast<uint8_t>(v >> 8);
	};
	const uint16_t slot_end = 500;
	put16(2, records);
	put16(4, slot_end);
	put16(6, 512);
	for (uint16_t i = 0; i < records; i++) {
		const uint16_t at = static_cast<uint16_t>(header + i * 64);
		put16(slot_end - 2 * (i + 1), at);
		put16(at + 2, fixed);
		b[at + 22] = log_op::INSERT_ROWS;
	}
	return b;
}

}  // namespace

int main() {
	std::cout << "Spec 090 C3's speed-ups (PR 6): the extents a SET_BITS of the bulk-changed map marks" << std::endl;
	{
		std::vector<uint8_t> bytes(54, 0);
		LogRecord r;
		r.bytes = bytes.data();
		r.length = r.fixed_length = 54;
		r.file = 3;
		auto set_bits = [&](uint32_t page, uint16_t first, uint16_t count, uint16_t value,
							std::unordered_set<uint64_t> &marked) {
			r.page = page;
			const uint16_t fields[3] = {first, count, value};
			for (int k = 0; k < 3; k++) {
				bytes[48 + 2 * k] = static_cast<uint8_t>(fields[k]);
				bytes[49 + 2 * k] = static_cast<uint8_t>(fields[k] >> 8);
			}
			return AddMarkedExtents(r, marked);
		};
		const uint64_t file = 3ull << 32;
		std::unordered_set<uint64_t> marked;
		Check(set_bits(7, 32 + 41, 2, 1, marked) && marked == std::unordered_set<uint64_t>({file | 41, file | 42}),
			  "a bit is 32 past its extent's place in the interval");
		marked.clear();
		Check(set_bits(7, 32 + 41, 2, 0, marked) && marked.empty(), "a clear (value 0) reads and marks none");
		Check(set_bits(511232 + 7, 32, 1, 1, marked) && marked == std::unordered_set<uint64_t>({file | 63904}),
			  "the second interval's first extent");
		marked.clear();
		Check(set_bits(7, 32 + 63902, 2, 1, marked) &&
				  marked == std::unordered_set<uint64_t>({file | 63902, file | 63903}),
			  "a range that ends at the interval's last extent");
		marked.clear();
		Check(!set_bits(7, 32 + 63902, 3, 1, marked) && marked.empty(), "one past it does not read, none marked");
		Check(!set_bits(7, 31, 1, 1, marked) && !set_bits(7, 32, 0, 1, marked) && marked.empty(),
			  "nor a bit before the first extent's, nor a range of none");
		r.fixed_length = 53;
		Check(!set_bits(7, 32, 1, 1, marked) && marked.empty(), "nor a fixed part too short for its fields");
	}
	std::cout << "Spec 090 D11: a tail's runs, a block read again at its LSN" << std::endl;
	{
		LogRuns runs;
		runs.Add(5, 16, 1000, 4096);  // blocks 16-23
		runs.Add(5, 24, 5096, 512);	  // follows: one run, blocks 16-24
		runs.Add(5, 30, 5608, 512);	  // a gap in the ids: a run of its own
		runs.Add(6, 16, 6120, 1024);  // the next VLF: its own
		Check(runs.Runs().size() == 3 && runs.Runs()[0].length == 4608,
			  "a block that follows the run's last grows it; a gap or a new VLF starts one");
		Check(runs.Find(5, 16) == &runs.Runs()[0] && runs.Find(5, 24) == &runs.Runs()[0] &&
				  runs.Find(5, 25) == nullptr && runs.Find(5, 30) == &runs.Runs()[1] &&
				  runs.Find(6, 17) == &runs.Runs()[2] && runs.Find(6, 18) == nullptr && runs.Find(4, 16) == nullptr,
			  "a block found in its run, none outside every run");
		// Two blocks in a crafted file: read again where the runs say; runs one sector off are named.
		std::vector<uint8_t> bytes(4096, 0);
		auto put = [&](size_t at, uint32_t vlf, uint32_t id) {
			const auto b = Block(1, 40);
			std::copy(b.begin(), b.end(), bytes.begin() + at);
			for (int k = 0; k < 4; k++) {
				bytes[at + 12 + k] = static_cast<uint8_t>(vlf >> (8 * k));
				bytes[at + 16 + k] = static_cast<uint8_t>(id >> (8 * k));
			}
		};
		put(1024, 7, 100);
		put(1536, 7, 101);
		MemoryAccess file("crafted", bytes.data(), bytes.size());
		LogRuns good;
		good.Add(7, 100, 1024, 512);
		good.Add(7, 101, 1536, 512);
		std::vector<uint8_t> block;
		LogRecord r;
		Check(ReadLogRecordAt(file, good, 72, Lsn{7, 101, 1}, block, r) && r.lsn.block == 101 && r.lsn.slot == 1 &&
				  !ReadLogRecordAt(file, good, 72, Lsn{7, 101, 2}, block, r) &&
				  !ReadLogRecordAt(file, good, 72, Lsn{7, 102, 1}, block, r),
			  "a record read again at its LSN; none at a slot or a block it does not hold");
		LogRuns off;
		off.Add(7, 100, 1536, 1024);
		Check(ErrorOf([&] {
				  ReadLogBlockAt(file, off, 72, 7, 100, block);
			  }).find("not VLF 7 block 100 as the tail's first read found it there") != std::string::npos,
			  "runs that are not the stream's: named, not read as the block");
	}
	std::cout << "log.trn (fn_dump_dblog's counts)" << std::endl;
	{
		const auto records = RecordsOf("log.trn");
		Check(records.size() == 1628, "1628 records (fn_dump_dblog: 1628)");
		std::map<uint8_t, size_t> ops;
		for (const auto &r : records) {
			ops[r.op]++;
		}
		Check(ops[log_op::BEGIN_XACT] == 24 && ops[log_op::COMMIT_XACT] == 24, "24 BEGIN_XACT, 24 COMMIT_XACT");
		Check(ops[log_op::INSERT_ROWS] == 537 && ops[log_op::DELETE_ROWS] == 428 && ops[log_op::MODIFY_COLUMNS] == 201,
			  "537 INSERT_ROWS, 428 DELETE_ROWS, 201 MODIFY_COLUMNS");
		Check(ops[log_op::FORMAT_PAGE] == 40 && ops[log_op::MODIFY_ROW] == 23 && ops[log_op::DELETE_SPLIT] == 17,
			  "40 FORMAT_PAGE, 23 MODIFY_ROW, 17 DELETE_SPLIT");
		Check(ops[0x96] == 16 && ops[0x98] == 16 && ops[0x99] == 16, "16 checkpoints (BEGIN / XACT / END_CKPT)");
		Check(!records.empty() && LsnOf(records.front()) == "0000002C:00000818:0001" && records.front().op == 0x96,
			  "the first record: 2C:818:1, BEGIN_CKPT");
		bool found = false;
		for (const auto &r : records) {
			if (LsnOf(r) == "0000002C:00000830:0002") {
				found = r.op == log_op::MODIFY_COLUMNS && r.context == 0x02 && r.transaction == 0x3f5 && r.has_page &&
						r.file == 1 && r.page == 153 && r.has_allocation_unit &&
						r.allocation_unit == 281474978283520ull;
			}
		}
		Check(found,
			  "2C:830:2: MODIFY_COLUMNS, LCX_CLUSTERED, transaction 0000:000003f5, page 1:153, "
			  "allocation unit 281474978283520");
		// Row-log contents, fn_dump_dblog's RowLog Contents 0 / 1 (it joins the elements from the fifth on).
		auto hex = [](const LogElement &e) {
			static const char *digits = "0123456789ABCDEF";
			std::string out;
			for (uint16_t i = 0; i < e.length; i++) {
				out += digits[e.data[i] >> 4];
				out += digits[e.data[i] & 15];
			}
			return out;
		};
		bool modify = false, insert = false, begin = false;
		// A record's bytes live until the cursor's next record: the elements are read as it is visited.
		const auto bytes = ReadAll(DIR + "log.trn");
		MemoryAccess file("log.trn", bytes.data(), bytes.size());
		const auto layout = WalkMtf(file);
		LogTailReader tail(file, layout, LogBlockHeaderBytes(16));
		LogTailCursor cursor(tail);
		LogRecord r;
		while (cursor.Next(r)) {
			const auto lsn = LsnOf(r);
			if (lsn == "0000002C:00000840:0002") {
				const auto e = RowLogElements(r, "test");
				modify = r.op == log_op::MODIFY_ROW && e.size() == 2 && hex(e[0]) == "00000000000000000000" &&
						 hex(e[1]) == "2C000000180800000100";
			}
			if (lsn == "0000002C:00000970:0010") {
				const auto e = RowLogElements(r, "test");
				insert = r.op == log_op::INSERT_ROWS && e.size() == 62 && e[0].length == 86 && e[3].length == 89 &&
						 hex(e[0]).substr(0, 24) == "300019003C000000014C1D00";
			}
			if (lsn == "0000002C:00000830:0001") {
				begin = r.op == log_op::BEGIN_XACT && RowLogElements(r, "test").size() == 2;
			}
		}
		Check(modify, "2C:840:2 MODIFY_ROW: before 00 x 10, after 2C000000180800000100 (RowLog Contents 0 / 1)");
		Check(insert, "2C:970:10 INSERT_ROWS: 62 elements, the first 86 bytes (a split's rows)");
		Check(begin, "2C:830:1 BEGIN_XACT: two elements (its name, its flags)");
		{
			LogRecord r;
			const uint8_t bytes[8] = {0, 0, 4, 0, 5, 0, 0, 0};	// fixed part 4, then n = 5 and nothing
			r.bytes = bytes;
			r.length = 8;
			r.fixed_length = 4;
			Check(ErrorOf([&] { RowLogElements(r, "test"); }).find("past its end") != std::string::npos,
				  "contents listing elements past the record");
		}
		bool ordered = true;
		for (size_t i = 1; i < records.size(); i++) {
			ordered = ordered && records[i - 1].lsn <= records[i].lsn && !(records[i].lsn <= records[i - 1].lsn);
		}
		Check(ordered, "in strictly increasing LSN order");
	}
	{
		// Spec 097 task 5: the cursor asks its stream once to read the tail in order, from its first chunk to the last
		// stream's end, and tells it where before each chunk it reads.
		struct Told : public InOrderReads {
			std::vector<std::pair<uint64_t, uint64_t>> &into;
			explicit Told(std::vector<std::pair<uint64_t, uint64_t>> &into_p) : into(into_p) {}
			void Before(uint64_t offset, uint64_t count) override {
				into.emplace_back(offset, count);
			}
		};
		struct Recording : public RandomAccess {
			const RandomAccess &inner;
			mutable std::vector<std::pair<uint64_t, uint64_t>> asked;	// ReadInOrder's [from, to)
			mutable std::vector<std::pair<uint64_t, uint64_t>> events;	// Before's (1) and ReadAt's (2), in turn
			mutable std::vector<std::pair<uint64_t, uint64_t>> told;
			mutable std::vector<std::pair<uint64_t, uint64_t>> read;
			mutable std::vector<int> order;
			explicit Recording(const RandomAccess &inner_p) : inner(inner_p) {}
			uint64_t Size() const override {
				return inner.Size();
			}
			void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override {
				read.emplace_back(offset, count);
				order.push_back(2);
				inner.ReadAt(offset, dest, count);
			}
			const std::string &Name() const override {
				return inner.Name();
			}
			std::unique_ptr<InOrderReads> ReadInOrder(uint64_t from, uint64_t to) const override {
				asked.emplace_back(from, to);
				struct Ordered : public Told {
					std::vector<int> &order;
					Ordered(std::vector<std::pair<uint64_t, uint64_t>> &into_p, std::vector<int> &order_p)
						: Told(into_p), order(order_p) {}
					void Before(uint64_t offset, uint64_t count) override {
						order.push_back(1);
						Told::Before(offset, count);
					}
				};
				return std::unique_ptr<InOrderReads>(new Ordered(told, order));
			}
		};
		const auto bytes = ReadAll(DIR + "log.trn");
		MemoryAccess plain("log.trn", bytes.data(), bytes.size());
		Recording file(plain);
		const auto layout = WalkMtf(plain);
		uint64_t first = 0, last = 0;
		for (const auto &block : layout.blocks) {
			for (const auto &s : block.streams) {
				if (s.id == "MQTL" && s.length > 2) {
					first = first ? first : s.data_offset + 2;
					last = s.data_offset + s.length;
					// Spec 101 part 5: a stream's log ends at its MSTL range where the range lies within it.
					LogRange range;
					if (block.type == "MSTL" && block.header.size() >= MSTL_HEADER_BYTES &&
						ReadLogRange(block.header.data(), "log.trn", range) &&
						range.end - range.start <= s.length - 2) {
						last = s.data_offset + 2 + (range.end - range.start);
					}
				}
			}
		}
		LogTailReader tail(file, layout, LogBlockHeaderBytes(16));
		std::vector<LogRecord> told_records;
		tail.ForEach([&](const LogRecord &r) { told_records.push_back(r); });
		bool each_told =
			!file.read.empty() && file.told.size() == file.read.size() && file.order.size() == 2 * file.read.size();
		for (size_t i = 0; each_told && i < file.read.size(); i++) {
			each_told = file.order[2 * i] == 1 && file.order[2 * i + 1] == 2 &&
						file.told[i].first == file.read[i].first && file.told[i].second == file.read[i].second &&
						(i == 0 || file.told[i].first >= file.told[i - 1].first);
		}
		Check(file.asked.size() == 1 && file.asked[0].first == first && file.asked[0].second == last,
			  "the tail read in order once, from its first stream's log to its last's end");
		Check(each_told,
			  "each chunk told before it is read (" + std::to_string(file.read.size()) + "), never going back");
		const auto records = RecordsOf("log.trn");
		bool same = told_records.size() == records.size();
		for (size_t i = 0; same && i < records.size(); i++) {
			same = LsnOf(told_records[i]) == LsnOf(records[i]) && told_records[i].op == records[i].op;
		}
		Check(same, "the same records (" + std::to_string(told_records.size()) + ")");
		// What the stream holds read ahead is let go at the tail's end, or when a reader that stops early says so.
		struct Held : public RandomAccess {
			const RandomAccess &inner;
			mutable int alive = 0;
			explicit Held(const RandomAccess &inner_p) : inner(inner_p) {}
			uint64_t Size() const override {
				return inner.Size();
			}
			void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override {
				inner.ReadAt(offset, dest, count);
			}
			const std::string &Name() const override {
				return inner.Name();
			}
			std::unique_ptr<InOrderReads> ReadInOrder(uint64_t, uint64_t) const override {
				struct Counted : public InOrderReads {
					int &alive;
					explicit Counted(int &alive_p) : alive(alive_p) {
						alive++;
					}
					~Counted() override {
						alive--;
					}
					void Before(uint64_t, uint64_t) override {}
				};
				return std::unique_ptr<InOrderReads>(new Counted(alive));
			}
		} held(plain);
		LogTailReader held_tail(held, layout, LogBlockHeaderBytes(16));
		{
			LogTailCursor cursor(held_tail);
			LogRecord r;
			const bool first = cursor.Next(r);
			const bool holding = held.alive == 1;
			while (cursor.Next(r)) {
			}
			Check(first && holding && held.alive == 0, "the tail read to its end: its reads ahead let go");
		}
		{
			LogTailCursor cursor(held_tail);
			LogRecord r;
			const bool first = cursor.Next(r);
			const bool holding = held.alive == 1;
			cursor.StopReadingAhead();
			Check(first && holding && held.alive == 0,
				  "a reader that stops early: its reads ahead let go when it says so");
		}
	}
	std::cout << "full.bak (a quiet backup: its checkpoint only)" << std::endl;
	{
		const auto records = RecordsOf("full.bak");
		Check(records.size() == 3 && records[0].op == 0x96 && records[1].op == 0x98 && records[2].op == 0x99,
			  "BEGIN_CKPT, XACT_CKPT, END_CKPT");
	}
	std::cout << "sector parity" << std::endl;
	{
		std::vector<uint8_t> b(2048, 0);
		b[512] = 0x40;
		b[1024] = 0x48;
		b[1536] = 0x40;
		b[2048 - 2] = 0x11;	 // sector 1's byte
		b[2048 - 3] = 0x22;	 // sector 2's
		b[2048 - 4] = 0x33;	 // sector 3's
		RestoreSectorParity(b.data(), b.size());
		Check(b[512] == 0x11 && b[1024] == 0x22 && b[1536] == 0x33, "each sector's first byte from the block's end");
	}
	std::cout << "blocks refused" << std::endl;
	{
		std::vector<LogRecord> got;
		auto keep = [&](const LogRecord &r) { got.push_back(r); };
		auto b = Block(2, 48);
		ParseLogBlock(b.data(), b.size(), 72, "test", keep);
		Check(got.size() == 2 && got[0].lsn.slot == 1 && got[1].lsn.slot == 2 && got[0].has_allocation_unit,
			  "a well-formed block: its records, slots 1 and 2");
		Check(ErrorOf([&] { ParseLogBlock(b.data(), 500, 72, "test", keep); }).find("multiple of 512") !=
				  std::string::npos,
			  "a size that is no multiple of 512");
		auto c = b;
		c[4] = 0x10;
		c[5] = 0x02;  // the slot array's end: 528, past the 512-byte block
		Check(ErrorOf([&] { ParseLogBlock(c.data(), c.size(), 72, "test", keep); }).find("slot array") !=
				  std::string::npos,
			  "a slot array past the block");
		auto d = b;
		d[498] = 0x10;	// the first record's offset: 16, inside the header
		d[499] = 0x00;
		Check(
			ErrorOf([&] { ParseLogBlock(d.data(), d.size(), 72, "test", keep); }).find("outside") != std::string::npos,
			"a record offset inside the header");
		// SQL Server 2017's blocks: a header of 48 bytes, records from there on (the oracle lane's 2017 backups).
		Check(LogBlockHeaderBytes(14) == 48 && LogBlockHeaderBytes(15) == 72 && LogBlockHeaderBytes(17) == 72,
			  "a block header of 48 bytes before SQL Server 2019 (15), 72 from it on");
		auto old = Block(2, 48, 48);
		got.clear();
		ParseLogBlock(old.data(), old.size(), 48, "test", keep);
		Check(got.size() == 2, "a 2017 block: its records from 48");
		Check(ErrorOf([&] { ParseLogBlock(old.data(), old.size(), 72, "test", keep); }).find("outside") !=
				  std::string::npos,
			  "the same block read as a 2019 one: its first record inside the header");
		auto e = Block(1, 600);
		Check(ErrorOf([&] { ParseLogBlock(e.data(), e.size(), 72, "test", keep); }).find("runs past") !=
				  std::string::npos,
			  "a record's fixed part past the records");

		// Review of #591: a fixed part is bounded by the record's own span (64 bytes here), not the block's
		// records, and two slots may not name one record.
		auto f = Block(2, 70);
		Check(ErrorOf([&] { ParseLogBlock(f.data(), f.size(), 72, "test", keep); }).find("record's end") !=
				  std::string::npos,
			  "a fixed part reaching into the next record");
		auto g = Block(2, 48);
		g[500 - 4] = g[500 - 2];
		g[500 - 3] = g[500 - 1];
		Check(ErrorOf([&] { ParseLogBlock(g.data(), g.size(), 72, "test", keep); }).find("two records at") !=
				  std::string::npos,
			  "two slots at one offset");
	}
	std::cout << "a record's page and slot by its fixed part" << std::endl;
	{
		// LOP_MIGRATE_LOCKS on 2017 (the oracle lane's load_log.trn): a fixed part of 30 bytes, the page at 24 and
		// its file at 28, then the contents -- fn_dump_dblog gives the page (1:43599), and there is no slot.
		std::vector<LogRecord> got;
		auto keep = [&](const LogRecord &r) { got.push_back(r); };
		for (uint16_t fixed : {24, 29, 30, 31, 32}) {
			auto b = Block(1, fixed);
			const uint8_t field[8] = {0x4f, 0xaa, 0x00, 0x00, 0x01, 0x00, 0x07, 0x00};	// 1:43599, slot 7
			std::copy(field, field + 8, b.begin() + 72 + 24);
			got.clear();
			ParseLogBlock(b.data(), b.size(), 72, "test", keep);
			if (got.size() != 1) {
				Check(false, "a fixed part of " + std::to_string(fixed) + " bytes: one record");
				continue;
			}
			const LogRecord &r = got.front();
			const bool page = r.has_page && r.file == 1 && r.page == 43599;
			const bool slot = r.has_slot && r.slot == 7;
			Check(page == (fixed >= 30) && slot == (fixed >= 32) && (r.has_slot || r.slot == 0),
				  "a fixed part of " + std::to_string(fixed) + " bytes: " +
					  (fixed >= 32	 ? "page and slot"
					   : fixed >= 30 ? "the page, no slot"
									 : "neither"));
		}
	}
	std::cout << "an operation that names no page has none, whatever its fixed part holds there" << std::endl;
	{
		// Measured with fn_dump_dblog (2025): a LOP_COPY_VERSION_INFO of 48 bytes, a commit of 80 -- no page, slot or
		// unit; an operation not met is taken by its length.
		for (const auto &c : {std::make_pair(uint8_t(0x95), false), std::make_pair(log_op::COMMIT_XACT, false),
							  std::make_pair(uint8_t(0x99), false), std::make_pair(log_op::MODIFY_ROW, true),
							  std::make_pair(uint8_t(0x8f), true), std::make_pair(uint8_t(0xfe), true)}) {
			std::vector<uint8_t> bytes(80, 0x11);
			bytes[2] = 80;
			bytes[3] = 0;
			bytes[22] = c.first;
			LogRecord r;
			DecodeLogRecord(bytes.data(), 80, r);
			const bool named = r.page || r.file || r.slot || r.allocation_unit;
			Check(r.has_page == c.second && r.has_slot == c.second && r.has_allocation_unit == c.second &&
					  named == c.second,
				  LogOperationName(c.first) + (c.second ? ": a page, a slot, a unit" : ": none"));
		}
	}
	std::cout << "D11's rule for one transaction's changes on one page (ChangeShows)" << std::endl;
	{
		auto lsn = [](uint32_t block) {
			Lsn l;
			l.vlf = 1;
			l.block = block;
			return l;
		};
		FuzzySummary::Change c;
		c.oldest = lsn(10);
		c.newest = lsn(20);
		const Lsn checkpoint = lsn(5);
		// Committed: stale when the copy is older than its newest change.
		Check(ChangeShows(false, c, PageState::Present, lsn(15), checkpoint) &&
				  !ChangeShows(false, c, PageState::Present, lsn(20), checkpoint),
			  "committed: stale before its newest change, not at it");
		// On a page not live in the image: rows taken there after it are missing; extents freed on such an IAM
		// page are not (review of #619).
		c.iam = true;
		Check(!ChangeShows(false, c, PageState::NotLive, lsn(0), checkpoint),
			  "committed: extents freed on an IAM page not live in the image: as RESTORE");
		c.iam = false;
		Check(ChangeShows(false, c, PageState::NotLive, lsn(0), checkpoint),
			  "committed: rows on a page taken into use after the image: stale");
		// Rolled back: only a copy between its first change and its compensation holds what was undone.
		c.rolled_back = true;
		Check(!ChangeShows(false, c, PageState::Present, lsn(8), checkpoint),
			  "rolled back, copied before it: as RESTORE");
		Check(ChangeShows(false, c, PageState::Present, lsn(15), checkpoint),
			  "rolled back, copied between a change and its undo: stale");
		Check(!ChangeShows(false, c, PageState::Present, lsn(25), checkpoint),
			  "rolled back, copied after its undo: as RESTORE");
		Check(!ChangeShows(false, c, PageState::Pending, lsn(0), checkpoint),
			  "rolled back, on a page the backup does not hold: as RESTORE");
		// A page the backup holds as not live: a change on it -- rows on a page taken into use after the image, which
		// the rollback removed -- holds nothing a RESTORE keeps; an IAM page whose extents the change freed and the
		// compensation set again (a TRUNCATE's, review of #619) is stale when that came after CheckpointLSN.
		Check(!ChangeShows(false, c, PageState::NotLive, lsn(0), checkpoint),
			  "rolled back, on a page not live in the backup: as RESTORE");
		c.regained = true;
		Check(ChangeShows(false, c, PageState::NotLive, lsn(0), checkpoint) &&
				  !ChangeShows(false, c, PageState::NotLive, lsn(0), lsn(25)),
			  "rolled back TRUNCATE, its IAM page not live in the backup: stale when given back after CheckpointLSN");
		c.regained = false;
		// Open: dirty when the copy holds its oldest change.
		c.rolled_back = false;
		Check(ChangeShows(true, c, PageState::Present, lsn(10), checkpoint) &&
				  !ChangeShows(true, c, PageState::Present, lsn(9), checkpoint),
			  "open: dirty from its oldest change on");
		// Open, on a page the backup holds as not live: extents freed on an IAM page the database had before the
		// tail are a TRUNCATE still open, whose rows the image lacks (review of #619); rows, or an IAM page the
		// tail formatted, hold nothing a RESTORE keeps.
		Check(!ChangeShows(true, c, PageState::NotLive, lsn(0), checkpoint),
			  "open: rows on a page not live: as RESTORE");
		c.iam = true;
		Check(!ChangeShows(true, c, PageState::NotLive, lsn(0), checkpoint),
			  "open: extents freed on an IAM page the tail formatted: as RESTORE");
		c.foreign_page = true;
		Check(ChangeShows(true, c, PageState::NotLive, lsn(0), checkpoint),
			  "open TRUNCATE, its IAM page not live in the backup: dirty");
		Check(ChangeShows(true, c, PageState::Pending, lsn(0), checkpoint),
			  "open, on a page the backup may hold: dirty");
	}
	std::cout << "a tail read to its LastLSN (TailReachesLast)" << std::endl;
	{
		auto lsn = [](uint32_t vlf, uint32_t block, uint16_t slot) {
			Lsn l;
			l.vlf = vlf;
			l.block = block;
			l.slot = slot;
			return l;
		};
		// The committed samples: the last record slot 1 of a 4096-byte block, LastLSN the next block's first.
		Check(TailReachesLast(lsn(44, 2088, 1), 4096, lsn(44, 2096, 1)), "full.bak: 2C:828:1 then 2C:830:1");
		Check(!TailReachesLast(lsn(44, 2080, 1), 4096, lsn(44, 2096, 1)), "a block short of LastLSN: not whole");
		Check(TailReachesLast(lsn(44, 2088, 3), 4096, lsn(44, 2088, 4)) &&
				  !TailReachesLast(lsn(44, 2088, 2), 4096, lsn(44, 2088, 4)),
			  "LastLSN within a block: the record before it");
		Check(TailReachesLast(lsn(44, 9000, 1), 512, lsn(45, 16, 1)) &&
				  !TailReachesLast(lsn(43, 9000, 1), 512, lsn(45, 16, 1)) &&
				  !TailReachesLast(lsn(46, 16, 1), 512, lsn(45, 16, 1)),
			  "LastLSN in the next VLF: taken; two VLFs on, or an earlier one: not");
	}
	std::cout << "a transaction id begun twice (review of #591)" << std::endl;
	{
		auto record = [](uint32_t block, uint8_t op, uint64_t transaction) {
			LogRecord r;
			r.lsn.vlf = 1;
			r.lsn.block = block;
			r.lsn.slot = 1;
			r.op = op;
			r.context = 0x02;  // LCX_CLUSTERED
			r.transaction = transaction;
			r.has_page = r.has_allocation_unit = true;
			r.file = 1;
			r.page = 300;
			r.allocation_unit = 72057594043170816ULL;
			return r;
		};
		Lsn first, last, checkpoint;
		first.vlf = last.vlf = checkpoint.vlf = 1;
		first.block = checkpoint.block = 1;
		last.block = 99;
		// Its committed change would be filed under the second life's open state, the table consistent.
		const std::vector<LogRecord> reused = {record(2, log_op::BEGIN_XACT, 7), record(3, log_op::INSERT_ROWS, 7),
											   record(4, log_op::COMMIT_XACT, 7), record(5, log_op::BEGIN_XACT, 7)};
		Check(
			ErrorOf([&] {
				SummarizeLogRecords(reused, first, last, checkpoint);
			}).find("begins transaction 0000:00000007 at 1000000000500001 after 3 records of it") != std::string::npos,
			"BEGIN, a change, COMMIT, BEGIN of one id: not one log");
		// One begun before the tail (no BEGIN in it), then begun in it.
		const std::vector<LogRecord> late = {record(2, log_op::INSERT_ROWS, 8), record(3, log_op::BEGIN_XACT, 8)};
		Check(ErrorOf([&] { SummarizeLogRecords(late, first, last, checkpoint); }).find("begun twice") !=
				  std::string::npos,
			  "a change of an id, then its BEGIN: not one log");
		const std::vector<LogRecord> once = {record(2, log_op::BEGIN_XACT, 9), record(3, log_op::INSERT_ROWS, 9),
											 record(4, log_op::COMMIT_XACT, 9), record(5, log_op::BEGIN_XACT, 10)};
		Check(ErrorOf([&] { SummarizeLogRecords(once, first, last, checkpoint); }).empty(),
			  "each id begun once: summarised");
	}
	std::cout << "changes a reader sees beside row operations (fixture tail_window)" << std::endl;
	{
		const uint64_t au = 72057594054311936ULL;
		std::vector<std::vector<uint8_t>> keep;	 // each record's bytes, alive through the summary
		auto record = [&](uint32_t block, uint8_t op, uint8_t context, uint32_t page, std::vector<uint8_t> bytes) {
			keep.push_back(std::move(bytes));
			LogRecord r;
			r.lsn.vlf = 1;
			r.lsn.block = block;
			r.lsn.slot = 1;
			r.op = op;
			r.context = context;
			r.transaction = 5;
			r.has_page = r.has_allocation_unit = true;
			r.file = 1;
			r.page = page;
			r.allocation_unit = au;
			r.bytes = keep.back().data();
			r.length = static_cast<uint16_t>(keep.back().size());
			r.fixed_length = op == log_op::SET_BITS ? 54 : 48;
			return r;
		};
		// A FORMAT_PAGE's elements after its fixed part: their count, their lengths, then the data (4-aligned).
		auto format = [](uint16_t image) {
			std::vector<uint8_t> b(48, 0);
			b.push_back(image ? 1 : 0);
			b.push_back(0);
			if (image) {
				b.push_back(static_cast<uint8_t>(image));
				b.push_back(static_cast<uint8_t>(image >> 8));
				b.resize(52 + image, 0xAB);
			}
			return b;
		};
		// A SET_BITS's fixed part: the first bit @48, their count @50, the value @52.
		auto bits = [](uint8_t value) {
			std::vector<uint8_t> b(54, 0);
			b[48] = 0x56;
			b[50] = 1;
			b[52] = value;
			return b;
		};
		Lsn first, last, checkpoint;
		first.vlf = last.vlf = checkpoint.vlf = 1;
		first.block = checkpoint.block = 1;
		last.block = 99;
		std::vector<LogRecord> records = {record(2, log_op::BEGIN_XACT, 0, 0, {}),
										  record(3, log_op::FORMAT_PAGE, 0x01, 432, format(8096)),
										  record(4, log_op::FORMAT_PAGE, 0x01, 433, format(0)),
										  record(5, log_op::SET_BITS, 0x0a, 425, bits(0)),
										  record(6, log_op::SET_BITS, 0x0a, 426, bits(1)),
										  record(7, log_op::COMMIT_XACT, 0, 0, {})};
		records[0].has_page = records[5].has_page = false;
		const FuzzySummary summary = SummarizeLogRecords(records, first, last, checkpoint);
		const fuzzy_reference::Pairs pairs = fuzzy_reference::PairsOf(records, summary);
		auto changed = [&](uint32_t page) {
			auto unit = pairs.units.find(au);
			return unit != pairs.units.end() && unit->second.finished.count(uint64_t(1) << 32 | page) != 0;
		};
		Check(changed(432) && !changed(433),
			  "a FORMAT_PAGE with its page's image (a bulk load's): counted; an empty one: not");
		Check(changed(425) && !changed(426),
			  "extents freed from a unit's IAM page (a TRUNCATE): counted; allocated: not");
		Check(summary.transactions.at(5).row_operations == 2, "the transaction counts the two");
	}
	std::cout << "a rolled-back TRUNCATE's compensation widens its change (review of #619)" << std::endl;
	{
		const uint64_t au = 72057594054377472ULL;
		auto record = [&](uint32_t block, uint8_t op, uint32_t page, uint8_t value) {
			static std::vector<std::vector<uint8_t>> keep;
			std::vector<uint8_t> b(54, 0);
			b[48] = 0x56;
			b[50] = 1;
			b[52] = value;
			keep.push_back(std::move(b));
			LogRecord r;
			r.lsn.vlf = 1;
			r.lsn.block = block;
			r.lsn.slot = 1;
			r.op = op;
			r.context = op == log_op::SET_BITS ? 0x0a : 0;
			r.transaction = 7;
			r.has_page = r.has_allocation_unit = op == log_op::SET_BITS || op == log_op::FORMAT_PAGE;
			r.file = 1;
			r.page = page;
			r.allocation_unit = au;
			r.bytes = keep.back().data();
			r.length = 54;
			r.fixed_length = 54;
			return r;
		};
		Lsn first, last, checkpoint;
		first.vlf = last.vlf = checkpoint.vlf = 1;
		first.block = checkpoint.block = 1;
		last.block = 99;
		// The TRUNCATE frees extents of IAM page 424; the rollback sets them again. A set on page 431 with no free
		// before it (a bulk load's allocation) widens nothing and is not a change of its own. IAM page 602, formatted
		// in the tail, has extents freed and set again: the transaction's own, not regained.
		const std::vector<LogRecord> records = {
			record(2, log_op::BEGIN_XACT, 0, 0), record(3, log_op::SET_BITS, 431, 1),
			record(4, log_op::SET_BITS, 424, 0), record(5, log_op::FORMAT_PAGE, 602, 0),
			record(6, log_op::SET_BITS, 602, 0), record(7, log_op::SET_BITS, 602, 1),
			record(8, log_op::SET_BITS, 424, 1), record(9, log_op::ABORT_XACT, 0, 0)};
		const FuzzySummary summary = SummarizeLogRecords(records, first, last, checkpoint);
		const fuzzy_reference::Pairs pairs = fuzzy_reference::PairsOf(records, summary);
		const auto &unit = pairs.units.at(au);
		auto truncated = unit.finished.find(uint64_t(1) << 32 | 424);
		Check(truncated != unit.finished.end() && truncated->second.size() == 1 &&
				  truncated->second[0].oldest.block == 4 && truncated->second[0].newest.block == 8 &&
				  truncated->second[0].rolled_back && truncated->second[0].regained,
			  "the free and the set that undoes it: one change, from the free to the set");
		Check(truncated->second[0].iam, "an IAM page's change is marked so");
		Check(unit.finished.count(uint64_t(1) << 32 | 431) == 0 && summary.transactions.at(7).row_operations == 2,
			  "an allocation alone: no change");
		auto grown = unit.finished.find(uint64_t(1) << 32 | 602);
		Check(grown != unit.finished.end() && grown->second.size() == 1 && grown->second[0].newest.block == 7 &&
				  !grown->second[0].regained,
			  "an IAM page formatted in the tail: widened, but not regained");
		// Spec 090 D11 (2026-12-08): the summary keeps no change per page; ShowingOf, judging the records, says what
		// the changes made whole say -- for copies before, between and after the records, and pages not live or
		// pending.
		const RecordStream stream = [&records](const std::function<void(const LogRecord &)> &each) {
			for (const auto &r : records) {
				each(r);
			}
		};
		bool same = true;
		std::string why;
		for (uint32_t at = 0; at <= 10 && same; at++) {
			for (int kind = 0; kind < 3 && same; kind++) {
				const CopyLookup copies = [&](uint64_t, Lsn &lsn) {
					lsn.vlf = 1;
					lsn.block = at;
					lsn.slot = 1;
					return kind == 0 ? PageState::Present : kind == 1 ? PageState::NotLive : PageState::Pending;
				};
				why = fuzzy_reference::ShowingDiffers(ShowingOf(summary, nullptr, stream, copies, 0, true),
													  fuzzy_reference::ShowingOfPairs(pairs, summary, copies), true);
				same = why.empty();
			}
		}
		Check(same, "ShowingOf over the records as the changes made whole say, every copy" +
						(why.empty() ? std::string() : ": " + why));
		const auto page = [](uint32_t p) { return uint64_t(1) << 32 | p; };
		Check(summary.ChangedPages(au) == 2 && summary.units.at(au).iam_pages.size() == 2 &&
				  summary.IsIamPage(au, page(424)) && summary.IsIamPage(au, page(602)) &&
				  summary.IsIamPage(au, page(431)),
			  "the summary: the pages the unit's changes touch counted (424, 602), its IAM pages kept (431's set "
			  "apart, review of #748)");
		// An allocation alone names no unit (review of #748: its records were read for a status that learns nothing),
		// and the estimate is bounded by the unit's row changes.
		const std::vector<LogRecord> allocation = {record(2, log_op::BEGIN_XACT, 0, 0),
												   record(3, log_op::SET_BITS, 431, 1),
												   record(4, log_op::COMMIT_XACT, 0, 0)};
		const FuzzySummary allocated = SummarizeLogRecords(allocation, first, last, checkpoint);
		Check(allocated.units.empty() && allocated.IsIamPage(au, page(431)) && allocated.ChangedPages(au) == 0,
			  "an allocation alone: no unit, its IAM page kept apart");
		Check(summary.units.at(au).row_changes == 2 && summary.ChangedPages(au) <= summary.units.at(au).row_changes,
			  "a unit's row changes counted, the estimate never past them");
	}
	std::cout << "a rollback's changes matched with their undos, a page unlinked from an index" << std::endl;
	{
		const uint64_t au = 72057594054377472ULL;
		std::vector<std::vector<uint8_t>> keep;
		keep.reserve(64);
		const auto at = [](uint32_t block) {
			Lsn l;
			l.vlf = 1;
			l.block = block;
			l.slot = 1;
			return l;
		};
		// A record of transaction 7 at `block`, after the one at `previous`; `undo`: a compensation, which undoes the
		// record after it.
		const auto record = [&](uint32_t block, uint8_t op, uint8_t context, uint32_t page, uint32_t previous,
								bool undo = false) {
			LogRecord r;
			r.lsn = at(block);
			r.op = op;
			r.context = context;
			r.transaction = 7;
			r.has_page = r.has_allocation_unit = page != 0;
			r.file = 1;
			r.page = page;
			r.allocation_unit = page ? au : 0;
			r.previous = previous ? at(previous) : Lsn();
			r.flags = undo ? LogRecord::COMPENSATION : 0;
			return r;
		};
		const auto begin = [&](const char *name) {
			// A BEGIN_XACT's elements: their count, their lengths, the first one the name in UTF-16.
			std::vector<uint8_t> b(48, 0);
			const std::string n(name);
			b.push_back(1);
			b.push_back(0);
			b.push_back(static_cast<uint8_t>(2 * n.size()));
			b.push_back(0);
			for (char c : n) {
				b.push_back(static_cast<uint8_t>(c));
				b.push_back(0);
			}
			keep.push_back(std::move(b));
			LogRecord r = record(2, log_op::BEGIN_XACT, 0, 0, 0);
			r.bytes = keep.back().data();
			r.length = static_cast<uint16_t>(keep.back().size());
			r.fixed_length = 48;
			return r;
		};
		Lsn first = at(1), last = at(99), checkpoint = at(1);
		// The status with pages 300 and 301 copied at those blocks (0: not live), and that the reference agrees.
		const auto status = [&](const std::vector<LogRecord> &records, uint32_t copy300, uint32_t copy301) {
			const FuzzySummary summary = SummarizeLogRecords(records, first, last, checkpoint);
			const RecordStream stream = [&records](const std::function<void(const LogRecord &)> &each) {
				for (const auto &r : records) {
					each(r);
				}
			};
			const CopyLookup copies = [&](uint64_t page, Lsn &lsn) {
				const uint32_t block = static_cast<uint32_t>(page) == 300 ? copy300 : copy301;
				lsn = at(block);
				return block ? PageState::Present : PageState::NotLive;
			};
			const auto shows = ShowingOf(summary, nullptr, stream, copies, 0, true);
			const auto pairs = fuzzy_reference::PairsOf(records, summary);
			if (!fuzzy_reference::ShowingDiffers(shows, fuzzy_reference::ShowingOfPairs(pairs, summary, copies), true)
					 .empty() ||
				!fuzzy_reference::ShowingDiffers(ShowingOf(summary, nullptr, stream, copies, 1, true), shows, true)
					 .empty()) {
				return std::string("the reference differs");
			}
			auto u = shows.find(au);
			return std::string(u == shows.end()			? ""
							   : u->second.dirty.size() ? "dirty"
														: "") +
				   (u != shows.end() && u->second.stale.size() ? "stale" : "");
		};
		// Two changes of page 300, undone; a third record tells the rollback under way from the finished one.
		std::vector<LogRecord> undone = {
			begin("t"), record(3, log_op::MODIFY_ROW, 0x02, 300, 2), record(4, log_op::MODIFY_ROW, 0x02, 300, 3),
			record(5, log_op::MODIFY_ROW, 0x02, 300, 3, true), record(6, log_op::MODIFY_ROW, 0x02, 300, 2, true)};
		Check(status(undone, 2, 0).empty() && status(undone, 3, 0) == "dirty" && status(undone, 4, 0) == "dirty" &&
				  status(undone, 5, 0) == "dirty" && status(undone, 6, 0).empty(),
			  "a rollback under way at LastLSN: dirty between a change and its undo, not after every undo");
		undone.push_back(record(7, log_op::ABORT_XACT, 0, 0, 0));
		Check(status(undone, 2, 0).empty() && status(undone, 3, 0) == "stale" && status(undone, 5, 0) == "stale" &&
				  status(undone, 6, 0).empty(),
			  "a finished rollback: stale between a change and its undo, not before or after");
		// The log read begins inside the rollback: the changes, before it, are in every copy.
		const std::vector<LogRecord> tail_of_it = {record(5, log_op::MODIFY_ROW, 0x02, 300, 3, true),
												   record(6, log_op::MODIFY_ROW, 0x02, 300, 2, true),
												   record(7, log_op::ABORT_XACT, 0, 0, 0)};
		Check(status(tail_of_it, 6, 0).empty() && status(tail_of_it, 5, 0) == "stale",
			  "a rollback begun before the log read: stale only where an undo is missing");
		// A split moved the row between the change (page 300) and its undo (page 301): each page alone looks whole.
		std::vector<LogRecord> moved = {begin("t"), record(3, log_op::MODIFY_ROW, 0x02, 300, 2),
										record(6, log_op::MODIFY_ROW, 0x02, 301, 2, true)};
		Check(status(moved, 6, 6).empty() && status(moved, 3, 5) == "dirty" && status(moved, 3, 0) == "dirty",
			  "a row moved by a split, its rollback under way: dirty unless the undo is in the copy too");
		moved.push_back(record(7, log_op::ABORT_XACT, 0, 0, 0));
		Check(status(moved, 6, 6).empty() && status(moved, 3, 5) == "stale" && status(moved, 3, 0) == "stale" &&
				  status(moved, 2, 0).empty(),
			  "a row moved by a split, its rollback finished: stale when a copy holds the change without its undo");
		// A bulk load undone (its page logged as an image, undone by its extent's free alone): 300 the page, 301 the
		// IAM.
		std::vector<LogRecord> loaded = {begin("t"), record(3, log_op::FORMAT_PAGE, 0x01, 300, 2),
										 record(6, log_op::SET_BITS, log_context::IAM, 301, 2, true),
										 record(7, log_op::ABORT_XACT, 0, 0, 0)};
		std::vector<uint8_t> image(48, 0);	// a FORMAT_PAGE's elements: one, of 4 bytes
		image.insert(image.end(), {1, 0, 4, 0, 1, 2, 3, 4});
		keep.push_back(image);
		loaded[1].bytes = keep.back().data();
		loaded[1].length = static_cast<uint16_t>(keep.back().size());
		loaded[1].fixed_length = 48;
		Check(status(loaded, 4, 5) == "stale" && status(loaded, 4, 6).empty() && status(loaded, 2, 5).empty(),
			  "a load rolled back: stale when its page is in the copy and the free is not");
		// ShrinkD: an emptied page's key deleted from the page above, its extent freed (no SET_BITS value: a clear).
		const auto shrink = [&](const char *name, bool key) {
			std::vector<LogRecord> r = {begin(name)};
			if (key) {
				r.push_back(record(3, log_op::DELETE_ROWS, log_context::INDEX_INTERIOR, 310, 2));
			}
			r.push_back(record(4, log_op::SET_BITS, log_context::IAM, 300, 3));
			r.push_back(record(5, log_op::COMMIT_XACT, 0, 0, 4));
			return r;
		};
		Check(status(shrink("ShrinkD", true), 2, 0).empty(),
			  "an emptied index page unlinked, its extent freed: no flag");
		Check(status(shrink("ShrinkD", false), 2, 0) == "stale" && status(shrink("t", true), 2, 0) == "stale",
			  "extents freed by another transaction, or by a user's of that name: stale");
		const FuzzySummary unlinked = SummarizeLogRecords(shrink("ShrinkD", true), first, last, checkpoint);
		Check(unlinked.committed_after_checkpoint == 0 && unlinked.units.count(au) == 1,
			  "the database not called changed by it, the unit still one the tail names");
		// The free before the key's delete; then one of two units, a page of each unlinked; then one of them only.
		std::vector<LogRecord> free_first = shrink("ShrinkD", true);
		std::swap(free_first[1].lsn, free_first[2].lsn);
		std::swap(free_first[1], free_first[2]);
		const auto counted = [&](const std::vector<LogRecord> &r) {
			const FuzzySummary s = SummarizeLogRecords(r, first, last, checkpoint);
			return std::to_string(s.transactions.at(r[0].transaction).row_operations) + "/" +
				   std::to_string(s.committed_after_checkpoint) + (s.Consistent() ? " consistent" : "");
		};
		Check(counted(free_first) == "0/0 consistent" && status(free_first, 2, 0).empty(),
			  "the extent freed before the key is deleted: no flag, the database consistent: " + counted(free_first));
		std::vector<LogRecord> two = {begin("ShrinkD"),
									  record(3, log_op::DELETE_ROWS, log_context::INDEX_INTERIOR, 310, 2),
									  record(4, log_op::SET_BITS, log_context::IAM, 300, 3),
									  record(5, log_op::DELETE_ROWS, log_context::INDEX_INTERIOR, 311, 4),
									  record(6, log_op::SET_BITS, log_context::IAM, 301, 5),
									  record(7, log_op::COMMIT_XACT, 0, 0, 6)};
		two[3].allocation_unit = two[4].allocation_unit = au + (1 << 16);
		const std::string both = counted(two);
		two[3].allocation_unit = au;
		Check(both == "0/0 consistent" && counted(two) == "1/1",
			  "pages of two units unlinked: neither unit's extents count; of one: the other's do: " + both + ", " +
				  counted(two));
		// A user's transaction of that name: a TRUNCATE's extents freed before the checkpoint and given back after it.
		std::vector<LogRecord> given_back = {begin("ShrinkD"), record(3, log_op::SET_BITS, log_context::IAM, 300, 2),
											 record(6, log_op::SET_BITS, log_context::IAM, 300, 2, true),
											 record(7, log_op::ABORT_XACT, 0, 0, 0)};
		std::vector<uint8_t> set_value(54, 0);
		set_value[50] = set_value[52] = 1;
		keep.push_back(set_value);
		given_back[2].bytes = keep.back().data();
		given_back[2].length = given_back[2].fixed_length = 54;
		const FuzzySummary back = SummarizeLogRecords(given_back, first, last, at(4));
		Check(back.rolled_back_after_checkpoint == 1 && !back.Consistent(),
			  "extents a transaction named ShrinkD frees before the checkpoint and sets after it: counted");
		// Its load rolled back, the undo of a key it inserted a delete too: its frees are the load's.
		std::vector<LogRecord> named = loaded;
		named[0] = begin("ShrinkD");
		named.insert(named.begin() + 2, record(5, log_op::DELETE_ROWS, log_context::INDEX_INTERIOR, 310, 2, true));
		Check(status(named, 4, 5) == "stale", "a load rolled back by a transaction named ShrinkD: stale");
	}
	std::cout << "each log block follows the one before it, across the streams (review of #591)" << std::endl;
	{
		// Two MQTL streams (each a 2-byte lead-in, then 512-byte blocks); the first ends in a header of zeros.
		auto block = [](uint32_t vlf, uint32_t id) {
			auto b = Block(1, 24);
			for (int i = 0; i < 4; i++) {
				b[12 + i] = static_cast<uint8_t>(vlf >> (8 * i));
				b[16 + i] = static_cast<uint8_t>(id >> (8 * i));
			}
			return b;
		};
		auto read = [&](const std::vector<std::vector<std::vector<uint8_t>>> &streams, size_t &records) {
			std::vector<uint8_t> bytes;
			MtfLayout layout;
			layout.blocks.emplace_back();
			for (const auto &blocks : streams) {
				MtfStream s;
				s.id = "MQTL";
				s.data_offset = bytes.size();
				bytes.insert(bytes.end(), 2, 0);
				for (const auto &b : blocks) {
					bytes.insert(bytes.end(), b.begin(), b.end());
				}
				s.length = bytes.size() - s.data_offset;
				layout.blocks[0].streams.push_back(s);
			}
			MemoryAccess file("crafted", bytes.data(), bytes.size());
			LogTailReader tail(file, layout, 72);
			records = 0;
			return ErrorOf([&] { tail.ForEach([&](const LogRecord &) { records++; }); });
		};
		const std::vector<uint8_t> zeros(512, 0);
		size_t records = 0;
		Check(
			read({{block(1, 10), block(1, 11), zeros}, {block(1, 12), block(2, 400)}}, records).empty() && records == 4,
			"the next block in its VLF, across a stream's unused end, then the next VLF: 4 records");
		const std::string gap = read({{block(1, 10), block(1, 11), zeros}, {block(1, 13)}}, records);
		Check(gap.find("VLF 1 block 13 does not follow VLF 1 block 11 of 512 bytes before it") != std::string::npos,
			  "a block missing between two streams: not read whole");
		Check(read({{block(1, 10), block(3, 1)}}, records).find("does not follow") != std::string::npos,
			  "a VLF skipped: not read whole");
		Check(read({{block(1, 10), block(1, 10)}}, records).find("does not follow") != std::string::npos,
			  "a block twice: not read whole");
	}
	std::cout << "the pages the tail formats (a zero copy in a one-pass backup: Pending)" << std::endl;
	{
		auto record = [](uint32_t block, uint16_t slot, uint8_t op, uint32_t page) {
			LogRecord r;
			r.lsn.vlf = 1;
			r.lsn.block = block;
			r.lsn.slot = slot;
			r.op = op;
			r.has_page = true;
			r.file = 1;
			r.page = page;
			return r;
		};
		Lsn first, last, checkpoint;
		first.vlf = last.vlf = checkpoint.vlf = 1;
		first.block = checkpoint.block = 1;
		last.block = 9;
		const std::vector<LogRecord> records = {record(2, 1, log_op::FORMAT_PAGE, 44586),
												record(3, 1, log_op::INSERT_ROWS, 44586),
												record(9, 2, log_op::FORMAT_PAGE, 50000)};	// past LastLSN
		const FuzzySummary summary = SummarizeLogRecords(records, first, last, checkpoint);
		Check(summary.formatted.count(uint64_t(1) << 32 | 44586) == 1 && summary.formatted.size() == 1,
			  "a FORMAT_PAGE before LastLSN names its page; one past it, none");
	}
	{
		// The summary of a whole log asks its caller as it reads (an interrupt ends it; review of #591).
		const auto bytes = ReadAll(DIR + "log.trn");
		MemoryAccess file("log.trn", bytes.data(), bytes.size());
		const auto layout = WalkMtf(file);
		LogTailReader tail(file, layout, LogBlockHeaderBytes(16));
		const Lsn none;
		uint64_t polls = 0;
		uint64_t first_bytes = 0, last_bytes = 0;
		const FuzzySummary summary = SummarizeLogTail(tail, none, none, none, [&](uint64_t bytes) {
			first_bytes = polls++ ? first_bytes : bytes;
			last_bytes = bytes;
		});
		const FuzzySummary unasked = SummarizeLogTail(tail, none, none, none);
		Check(summary.records == 1628 && unasked.records == 1628 &&
				  polls == (1628 + SUMMARY_POLL_RECORDS - 1) / SUMMARY_POLL_RECORDS,
			  "the summary polls once every SUMMARY_POLL_RECORDS records, from the first");
		// What it says it holds grows as it reads, from the empty summary on (the caller reserves it).
		Check(first_bytes >= sizeof(FuzzySummary) && first_bytes <= last_bytes && last_bytes < (1u << 20),
			  "the poll is given the summary's bytes so far");
		bool stopped = false;
		uint64_t seen = 0;
		try {
			SummarizeLogTail(tail, none, none, none, [&](uint64_t) {
				seen++;
				throw std::runtime_error("interrupted");
			});
		} catch (std::runtime_error &e) {
			stopped = std::string(e.what()) == "interrupted";
		}
		Check(stopped && seen == 1, "what the poll throws ends the read, as thrown");
	}
	{
		// Spec 089 PR 1c (second review of #823): the moves fixture's log (moves_changes.sql, 2025). Every deletion of
		// a row of sys.sysrowsets / sys.sysallocunits -- the REBUILDs', the DROPs', the MERGE's, the index rebuilds' --
		// is read (the rowset and unit it drops: none left to the units whole). What Merge keeps are the transactions
		// that altered a rowset and freed extents of a unit they did not drop and had not allocated to first (spec 089
		// PR 1d: a columnstore's ADD COLUMN allocates, then frees): the seven TRUNCATEs (t_trunc, t_trunc_ck, t_nu,
		// p_part's partition, p_str's, k_trunc's columnstore and its twin's; not t_big's, past 128 extents, whose
		// transaction frees no extent) and an index rebuild that frees an extent of a unit it keeps -- its rowsets new
		// ones, which WholeRowsetsOf never asks of (it asks of a rowset both states have, or one gone since: the SQL
		// tests' causes).
		std::cout << "moves_log.trn (its TRUNCATEs)" << std::endl;
		const auto bytes = ReadAll(DIR + "moves/moves_log.trn");
		MemoryAccess file("moves_log.trn", bytes.data(), bytes.size());
		const auto layout = WalkMtf(file);
		LogTailReader tail(file, layout, LogBlockHeaderBytes(16));
		TruncateScanner scanner{Lsn()};
		tail.ForEach([&](const LogRecord &r) { scanner.Add(r); });
		const BackupTruncates found = scanner.Finish();
		Check(found.catalog_deletions >= 20 && found.catalog_deletions_unread == 0,
			  "every catalog deletion's rowset read (" + std::to_string(found.catalog_deletions) + ", " +
				  std::to_string(found.catalog_deletions_unread) + " unread)");
		const auto merged = LoggedTruncates::Merge({&found}, Lsn(), Lsn());
		Check(merged.truncates.size() == 8,
			  "its seven TRUNCATEs and an index rebuild (" + std::to_string(merged.truncates.size()) + ")");
	}
	std::cout << "Spec 101 part 4: a striped set's log, its families' units dealt back into log order" << std::endl;
	{
		// Two ranges -- VLF 7 sectors 4..32 (14 units of 1 KB) and VLF 8 sectors 16..21 (2.5 units, the last padded) --
		// dealt to three families, each family a file of its MSTL blocks (one of VLF 0 too, which describes no log) and
		// its MQTL streams. The log's bytes a pattern no two sectors share.
		const uint32_t unit = 65536, n = 3;
		struct Vlf {
			uint32_t seq, size;
			uint64_t begin, start, end;
		};
		// VLF 9's range is empty (start = end): no family holds a unit of it, and it is passed over.
		const std::vector<Vlf> vlfs = {{7, 1u << 20, 0x1000000, 0x1000000 + 2048, 0x1000000 + 2048 + 14 * 65536},
									   {8, 1u << 20, 0x2000000, 0x2000000 + 8192, 0x2000000 + 8192 + 163840},
									   {9, 1u << 20, 0x3000000, 0x3000000 + 8192, 0x3000000 + 8192}};
		auto byte_of = [](uint32_t vlf, uint64_t at) {
			return static_cast<uint8_t>((vlf * 131 + at * 7 + at / 512 * 13) & 0xff);
		};
		std::vector<uint8_t> log;
		for (const auto &v : vlfs) {
			for (uint64_t at = v.start; at < v.end; at++) {
				log.push_back(byte_of(v.seq, at));
			}
		}
		auto put = [](std::vector<uint8_t> &b, size_t at, uint64_t value, int bytes) {
			for (int i = 0; i < bytes; i++) {
				b[at + i] = static_cast<uint8_t>(value >> (8 * i));
			}
		};
		auto mstl = [&](std::vector<uint8_t> &b, MtfLayout &layout, const Vlf *v, uint64_t units) {
			MtfBlock block;
			block.type = "MSTL";
			block.offset = b.size();
			b.resize(b.size() + 1024, 0);
			std::memcpy(&b[block.offset], "MSTL", 4);
			put(b, block.offset + 56, unit, 4);
			if (v) {
				put(b, block.offset + 60, v->start, 8);
				put(b, block.offset + 68, v->end, 8);
				put(b, block.offset + 92, v->seq, 4);
				put(b, block.offset + 96, v->size, 8);
				put(b, block.offset + 104, v->begin, 8);
			}
			if (units) {
				MtfStream s;
				s.id = "MQTL";
				s.data_offset = b.size();
				s.length = 2 + units * unit;
				b.resize(b.size() + s.length, 0);
				block.streams.push_back(s);
			}
			layout.blocks.push_back(block);
			return units ? block.streams.back().data_offset + 2 : 0;
		};
		// The first family's MSTL blocks keep their range as the walk does (MtfBlock::header), the others' are read.
		auto keep_headers = [&](std::vector<std::vector<uint8_t>> &b, std::vector<MtfLayout> &l) {
			for (auto &block : l[0].blocks) {
				block.header.assign(b[0].begin() + block.offset, b[0].begin() + block.offset + MSTL_HEADER_BYTES);
			}
		};
		std::vector<std::vector<uint8_t>> files(n);
		std::vector<MtfLayout> layouts(n);
		for (uint32_t f = 0; f < n; f++) {
			mstl(files[f], layouts[f], nullptr, 0);	 // VLF 0: no log
			for (const auto &v : vlfs) {
				const uint64_t count = (v.end - v.start + unit - 1) / unit;
				const uint64_t share = count > f ? (count - f - 1) / n + 1 : 0;
				const uint64_t at = mstl(files[f], layouts[f], &v, share);
				for (uint64_t k = 0; k < share; k++) {
					const uint64_t j = k * n + f;
					for (uint64_t b = 0; b < unit && v.start + j * unit + b < v.end; b++) {
						files[f][at + k * unit + b] = byte_of(v.seq, v.start + j * unit + b);
					}
				}
			}
		}
		keep_headers(files, layouts);
		std::vector<std::unique_ptr<MemoryAccess>> access;
		std::vector<const RandomAccess *> streams;
		std::vector<const MtfLayout *> layout_of;
		for (uint32_t f = 0; f < n; f++) {
			access.emplace_back(new MemoryAccess("f" + std::to_string(f + 1), files[f].data(), files[f].size()));
			streams.push_back(access.back().get());
			layout_of.push_back(&layouts[f]);
		}
		StripedLog striped(streams, layout_of);
		Check(striped.Size() == log.size() && striped.Ranges().size() == 2 && striped.Ranges()[1].at == 917504 &&
				  striped.Ranges()[0].log.vlf == 7 && striped.Ranges()[1].log.vlf == 8,
			  "two ranges (VLF 0's MSTL and VLF 9's empty range passed over), 917504 + 163840 bytes one after "
			  "another");
		std::vector<uint8_t> whole(log.size());
		striped.ReadAt(0, whole.data(), whole.size());
		Check(whole == log, "read whole: the log, byte for byte");
		bool pieces = true;
		for (uint64_t at = 0; pieces && at < log.size(); at += 3889) {
			const size_t count = static_cast<size_t>(std::min<uint64_t>(1500, log.size() - at));
			std::vector<uint8_t> part(count);
			striped.ReadAt(at, part.data(), count);
			pieces = std::equal(part.begin(), part.end(), log.begin() + at);
		}
		Check(pieces, "reads across units, families and ranges: the log's bytes");
		// Reads of more units than families: a family's units of a range read at once, dealt out.
		bool spread = true;
		for (uint64_t at = 0; spread && at < log.size(); at += 77777) {
			const size_t count = static_cast<size_t>(std::min<uint64_t>(200000 + at % 30000, log.size() - at));
			std::vector<uint8_t> part(count);
			striped.ReadAt(at, part.data(), count);
			spread = std::equal(part.begin(), part.end(), log.begin() + at);
		}
		Check(spread, "reads of many units, partial at both ends: the log's bytes");
		Check(ErrorOf([&] {
				  uint8_t b[2];
				  striped.ReadAt(log.size() - 1, b, 2);
			  }).find("runs past the log's") != std::string::npos,
			  "a read past the log's end refused");
		LogTailReader tail(striped, 72);
		Check(tail.Bytes() == log.size(), "a tail reader over it: one span a range");
		// The families' reads ahead: each told the parts of the log its stream holds, in order, within its own units.
		struct Told : public RandomAccess {
			const RandomAccess &inner;
			mutable std::vector<std::pair<uint64_t, uint64_t>> asked, told;
			mutable uint32_t readers = 0;
			explicit Told(const RandomAccess &inner_p) : inner(inner_p) {}
			uint64_t Size() const override {
				return inner.Size();
			}
			void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override {
				inner.ReadAt(offset, dest, count);
			}
			const std::string &Name() const override {
				return inner.Name();
			}
			std::unique_ptr<InOrderReads> ReadInOrder(uint64_t from, uint64_t to) const override {
				asked.emplace_back(from, to);
				struct Into : public InOrderReads {
					std::vector<std::pair<uint64_t, uint64_t>> &into;
					explicit Into(std::vector<std::pair<uint64_t, uint64_t>> &into_p) : into(into_p) {}
					void Before(uint64_t offset, uint64_t count) override {
						into.emplace_back(offset, count);
					}
				};
				return std::unique_ptr<InOrderReads>(new Into(told));
			}
			std::unique_ptr<InOrderReads> ReadInOrderAmong(uint64_t from, uint64_t to, uint32_t among) const override {
				readers = among;
				return ReadInOrder(from, to);
			}
		};
		std::vector<std::unique_ptr<Told>> told;
		std::vector<const RandomAccess *> told_streams;
		for (uint32_t f = 0; f < n; f++) {
			told.emplace_back(new Told(*access[f]));
			told_streams.push_back(told.back().get());
		}
		StripedLog watched(told_streams, layout_of);
		auto ahead = watched.ReadInOrder(0, watched.Size());
		for (uint64_t at = 0; at < watched.Size(); at += 30000) {
			ahead->Before(at, std::min<uint64_t>(30000, watched.Size() - at));
		}
		uint64_t told_bytes = 0;
		bool ordered = true;
		for (uint32_t f = 0; f < n; f++) {
			ordered = ordered && told[f]->asked.size() == 1 && told[f]->readers == n;
			for (size_t i = 0; i < told[f]->told.size(); i++) {
				const auto &t = told[f]->told[i];
				told_bytes += t.second;
				ordered = ordered && t.first >= told[f]->asked[0].first &&
						  t.first + t.second <= told[f]->asked[0].second &&
						  (i == 0 || t.first >= told[f]->told[i - 1].first + told[f]->told[i - 1].second);
			}
		}
		Check(ordered && told_bytes == watched.Size(),
			  "reads ahead: each family asked once for a third of one stream's, told its own parts in order, the log's "
			  "bytes in all");
		// Each family's bounds, computed range by range (oluies's review of #821, (2)), are exactly where its parts
		// lie.
		bool tight = true;
		for (uint32_t f = 0; f < n; f++) {
			uint64_t low = UINT64_MAX, high = 0;
			for (const auto &t : told[f]->told) {
				low = std::min(low, t.first);
				high = std::max(high, t.first + t.second);
			}
			tight = tight && told[f]->asked[0] == std::make_pair(low, high);
		}
		// A window across the two ranges: the first's last three units (one a family, the first cut) and the second's
		// start.
		const uint64_t cut = watched.Ranges()[1].at, window_from = cut - 2 * uint64_t(unit) - 100,
					   window_to = cut + 1000;
		auto partial = watched.ReadInOrder(window_from, window_to);
		for (uint32_t f = 0; f < n; f++) {
			told[f]->told.clear();
		}
		partial->Before(window_from, window_to - window_from);
		for (uint32_t f = 0; f < n; f++) {
			uint64_t low = UINT64_MAX, high = 0;
			for (const auto &t : told[f]->told) {
				low = std::min(low, t.first);
				high = std::max(high, t.first + t.second);
			}
			tight = tight && told[f]->asked.size() == 2 && told[f]->asked[1] == std::make_pair(low, high);
		}
		Check(tight,
			  "reads ahead: each family asked for exactly the span its parts lie in, of the whole log and of a "
			  "part across both ranges");
		// What does not describe one log is refused by name.
		auto refusal =
			[&](const std::function<void(std::vector<std::vector<uint8_t>> &, std::vector<MtfLayout> &)> &edit) {
				auto bytes = files;
				auto lay = layouts;
				edit(bytes, lay);
				keep_headers(bytes, lay);
				std::vector<std::unique_ptr<MemoryAccess>> a;
				std::vector<const RandomAccess *> s;
				std::vector<const MtfLayout *> l;
				for (uint32_t f = 0; f < n; f++) {
					a.emplace_back(new MemoryAccess("f" + std::to_string(f + 1), bytes[f].data(), bytes[f].size()));
					s.push_back(a.back().get());
					l.push_back(&lay[f]);
				}
				return ErrorOf([&] { StripedLog bad(s, l); });
			};
		Check(refusal([&](std::vector<std::vector<uint8_t>> &b, std::vector<MtfLayout> &l) {
				  put(b[1], l[1].blocks[1].offset + 60, vlfs[0].start + 512, 8);
			  }).find("\"f2\": its log ranges (MSTL blocks) are not those of") != std::string::npos,
			  "a family whose range differs from the first family's: refused naming it");
		Check(refusal([&](std::vector<std::vector<uint8_t>> &, std::vector<MtfLayout> &l) {
				  l[2].blocks[2].streams.clear();
			  }).find("\"f3\": VLF 8's log stream holds 0 bytes, not its 1 units") != std::string::npos,
			  "a family missing its share of a range's units: refused naming it");
		Check(refusal([&](std::vector<std::vector<uint8_t>> &, std::vector<MtfLayout> &l) {
				  l[0].blocks[1].streams[0].length -= unit;
			  }).find("\"f1\": VLF 7's log stream holds") != std::string::npos,
			  "a stream one unit short: refused");
		Check(refusal([&](std::vector<std::vector<uint8_t>> &b, std::vector<MtfLayout> &l) {
				  for (uint32_t f = 0; f < n; f++) {
					  put(b[f], l[f].blocks[1].offset + 56, 1000, 4);
				  }
			  }).find("not a whole number of sectors") != std::string::npos,
			  "a unit that is no whole number of sectors: refused");
		Check(refusal([&](std::vector<std::vector<uint8_t>> &b, std::vector<MtfLayout> &l) {
				  for (uint32_t f = 0; f < n; f++) {
					  put(b[f], l[f].blocks[1].offset + 68, vlfs[0].begin + vlfs[0].size + 512, 8);
				  }
			  }).find("is not in sectors within the VLF's") != std::string::npos,
			  "a range past its VLF's end: refused");
		Check(refusal([&](std::vector<std::vector<uint8_t>> &, std::vector<MtfLayout> &l) {
				  for (uint32_t f = 0; f < n; f++) {
					  std::swap(l[f].blocks[1], l[f].blocks[2]);
				  }
			  }).find("not in log order") != std::string::npos,
			  "ranges out of log order: refused");
		Check(refusal([&](std::vector<std::vector<uint8_t>> &, std::vector<MtfLayout> &l) {
				  for (uint32_t f = 0; f < n; f++) {
					  l[f].blocks.resize(1);
				  }
			  }).find("names no range") != std::string::npos,
			  "a striped log of no range: refused");
		Check(refusal([&](std::vector<std::vector<uint8_t>> &, std::vector<MtfLayout> &l) {
				  l[1].blocks[1].offset = files[1].size() - 8;
			  }).find("\"f2\": the MSTL block at") != std::string::npos,
			  "an MSTL block past its file's end (read, not kept): refused");
		Check(refusal([&](std::vector<std::vector<uint8_t>> &, std::vector<MtfLayout> &l) {
				  l[1].blocks[1].streams[0].encryption = 1;
			  }).find("\"f2\": an encrypted log stream") != std::string::npos,
			  "an encrypted log stream: refused");
		Check(refusal([&](std::vector<std::vector<uint8_t>> &, std::vector<MtfLayout> &l) {
				  l[0].blocks[2].streams[0].data_offset = files[0].size();
			  }).find("\"f1\": a log stream at") != std::string::npos,
			  "a log stream past its file's end: refused");
		Check(refusal([&](std::vector<std::vector<uint8_t>> &b, std::vector<MtfLayout> &l) {
				  MtfStream s;
				  s.id = "MQTL";
				  s.data_offset = 0;
				  s.length = 2 + unit;
				  l[0].blocks[3].streams.push_back(s);
				  (void)b;
			  }).find("\"f1\": VLF 9's log stream holds 65536 bytes, not its 0 units") != std::string::npos,
			  "a unit held of an empty range: refused");
		// With the VLF's size a u64, a range can be near 2^64 bytes long: its units counted without wrapping to none.
		Check(refusal([&](std::vector<std::vector<uint8_t>> &b, std::vector<MtfLayout> &l) {
				  for (uint32_t f = 0; f < n; f++) {
					  const size_t at = l[f].blocks[1].offset;
					  put(b[f], at + 60, 0, 8);
					  put(b[f], at + 68, UINT64_MAX - 511, 8);
					  put(b[f], at + 96, UINT64_MAX, 8);
					  put(b[f], at + 104, 0, 8);
					  l[f].blocks[1].streams.clear();
				  }
			  }).find("\"f1\": VLF 7's log stream holds 0 bytes, not its 93824992236886 units") != std::string::npos,
			  "a range of 2^64 - 512 bytes in a VLF of 2^64 - 1 with no stream: refused, not a range of no unit");
		Check(ErrorOf([&] { StripedLog none({}, {}); }).find("0 families and 0 layouts") != std::string::npos &&
				  ErrorOf([&] { StripedLog odd(streams, {layout_of[0]}); }).find("3 families and 1 layouts") !=
					  std::string::npos,
			  "no families, or not a layout each: refused");
	}
	std::cout << "Spec 101 part 4: a VLF of 4 GiB or more (oluies's review of #821: the MSTL's size a u64)"
			  << std::endl;
	{
		// As measured (2022): a log of 72 GiB in 16 VLFs, VLF 42 of 4 831 772 672 bytes at 8192 -- its size a u64 at
		// 96, 1 in bytes 100..103. Read as a u32 it was 536 805 376, and a range 600 MiB into the VLF was refused.
		uint8_t h[MSTL_HEADER_BYTES] = {};
		auto put = [&](size_t at, uint64_t value, int bytes) {
			for (int i = 0; i < bytes; i++) {
				h[at + i] = static_cast<uint8_t>(value >> (8 * i));
			}
		};
		const uint64_t size = 4831772672ull, begin = 8192, start = begin + (600ull << 20), end = start + (1ull << 20);
		std::memcpy(h, "MSTL", 4);
		put(56, 65536, 4);
		put(60, start, 8);
		put(68, end, 8);
		put(92, 42, 4);
		put(96, size, 8);
		put(104, begin, 8);
		LogRange range;
		Check(h[100] == 1 && ReadLogRange(h, "wide", range) && range.vlf_size == size && range.vlf_begin == begin &&
				  range.start == start && range.end == end,
			  "a range 600 MiB into a VLF of 4 831 772 672 bytes: taken, the VLF's size read whole");
		put(68, begin + size + 512, 8);
		Check(ErrorOf([&] {
				  ReadLogRange(h, "wide", range);
			  }).find("is not in sectors within the VLF's 4831772672 bytes at 8192") != std::string::npos,
			  "a range past the end of a VLF that wide: refused");
	}
	std::cout << "Spec 101 part 4: a striped log read a slab at a time (oluies's review of #821, (3))" << std::endl;
	{
		// Units of 64 KB (any other unit is a log dealt by blocks, part 5's E3): a slab of STRIPED_READ_SCRATCH holds 8
		// of a family's units, so a family's 23 (or 22) units of the range are read in 3 slabs; reads of every size and
		// place give the log's bytes.
		const uint32_t unit = 64u << 10, n = 2;
		const uint64_t begin = 0x400000, start = begin + 8192, end = start + 44 * uint64_t(unit) + 5120;
		auto byte_of = [](uint64_t at) { return static_cast<uint8_t>((at * 7 + at / 512 * 13 + at / 65536) & 0xff); };
		std::vector<uint8_t> log;
		for (uint64_t at = start; at < end; at++) {
			log.push_back(byte_of(at));
		}
		const uint64_t count = (end - start + unit - 1) / unit;
		std::vector<std::vector<uint8_t>> files(n);
		std::vector<MtfLayout> layouts(n);
		for (uint32_t f = 0; f < n; f++) {
			auto &b = files[f];
			MtfBlock block;
			block.type = "MSTL";
			block.offset = 0;
			b.resize(1024, 0);
			std::memcpy(b.data(), "MSTL", 4);
			auto put = [&](size_t at, uint64_t value, int bytes) {
				for (int i = 0; i < bytes; i++) {
					b[at + i] = static_cast<uint8_t>(value >> (8 * i));
				}
			};
			put(56, unit, 4);
			put(60, start, 8);
			put(68, end, 8);
			put(92, 11, 4);
			put(96, 8u << 20, 8);
			put(104, begin, 8);
			block.header.assign(b.begin(), b.begin() + MSTL_HEADER_BYTES);
			const uint64_t share = (count - f - 1) / n + 1;
			MtfStream units;
			units.id = "MQTL";
			units.data_offset = b.size();
			units.length = 2 + share * unit;
			b.resize(b.size() + units.length, 0);
			for (uint64_t k = 0; k < share; k++) {
				const uint64_t j = k * n + f;
				for (uint64_t i = 0; i < unit && start + j * unit + i < end; i++) {
					b[units.data_offset + 2 + k * unit + i] = byte_of(start + j * unit + i);
				}
			}
			block.streams.push_back(units);
			layouts[f].blocks.push_back(block);
		}
		MemoryAccess one("s1", files[0].data(), files[0].size()), two("s2", files[1].data(), files[1].size());
		// Each family's reads counted: a whole read is three a family, none longer than the scratch.
		struct Counted : public RandomAccess {
			const RandomAccess &inner;
			mutable std::vector<size_t> reads;
			explicit Counted(const RandomAccess &inner_p) : inner(inner_p) {}
			uint64_t Size() const override {
				return inner.Size();
			}
			void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override {
				reads.push_back(count);
				inner.ReadAt(offset, dest, count);
			}
			const std::string &Name() const override {
				return inner.Name();
			}
		};
		Counted counted_one(one), counted_two(two);
		StripedLog striped({&counted_one, &counted_two}, {&layouts[0], &layouts[1]});
		std::vector<uint8_t> whole(log.size());
		striped.ReadAt(0, whole.data(), whole.size());
		bool slabs = true;
		for (const Counted *c : {&counted_one, &counted_two}) {
			slabs = slabs && c->reads.size() == 3 &&
					*std::max_element(c->reads.begin(), c->reads.end()) <= STRIPED_READ_SCRATCH;
		}
		Check(slabs, "a whole read: three reads a family (23 and 22 units, 8 a slab), none past STRIPED_READ_SCRATCH");
		bool same = whole == log;
		for (uint64_t at = 0; same && at < log.size(); at += 99991) {
			for (const uint64_t want :
				 {uint64_t(1000), uint64_t(unit) + 17, 5 * uint64_t(unit) + 333, uint64_t(4) << 20}) {
				const size_t c = static_cast<size_t>(std::min<uint64_t>(want, log.size() - at));
				std::vector<uint8_t> part(c);
				striped.ReadAt(at, part.data(), c);
				same = same && std::equal(part.begin(), part.end(), log.begin() + at);
			}
		}
		Check(striped.Size() == log.size() && STRIPED_READ_SCRATCH / unit == 8 && same,
			  "a range of 45 units of 64 KB over two families read whole and in parts, a slab of 8 units at a time: "
			  "the log's bytes");
	}
	std::cout << "Spec 101 part 5: a striped log dealt by whole blocks (E3: a TDE database's compressed backup)"
			  << std::endl;
	{
		// VLF 9, sectors 16 .. 40 (12 KB): blocks of 4, 8, 4, 8 sectors dealt 0, 1, 1, 0 -- each family's stream its
		// blocks in log order, then padding of leftover bytes; the MSTL's unit 4096 (not 64 KB): dealt by blocks.
		const uint64_t begin = 0x400000;
		struct Blk {
			uint32_t id;
			uint16_t sectors;
			size_t family;
		};
		const std::vector<Blk> blocks = {{16, 4, 0}, {20, 8, 1}, {28, 4, 1}, {32, 8, 0}};
		bool stale = false;	 // the first family's leftover bytes begin with block 16's header (an earlier one's)
		auto build = [&](const std::vector<Blk> &dealt, std::vector<std::vector<uint8_t>> &files,
						 std::vector<MtfLayout> &layouts) {
			files.assign(2, std::vector<uint8_t>());
			layouts.assign(2, MtfLayout());
			for (size_t f = 0; f < 2; f++) {
				std::vector<uint8_t> &b = files[f];
				MtfBlock mstl;
				mstl.type = "MSTL";
				mstl.offset = 0;
				b.assign(1024, 0);
				auto put = [&](size_t at, uint64_t v, int n) {
					for (int i = 0; i < n; i++) {
						b[at + i] = static_cast<uint8_t>(v >> (8 * i));
					}
				};
				put(56, 4096, 4);
				put(60, begin + 16 * 512, 8);
				put(68, begin + 40 * 512, 8);
				put(92, 9, 4);
				put(96, 1 << 20, 4);
				put(104, begin, 8);
				mstl.header.assign(b.begin(), b.begin() + MSTL_HEADER_BYTES);
				MtfStream s;
				s.id = "MQTL";
				s.data_offset = b.size();
				b.resize(b.size() + 2, 0);
				for (const auto &k : dealt) {
					if (k.family != f) {
						continue;
					}
					const size_t at = b.size();
					b.resize(at + k.sectors * 512u);
					for (size_t i = 0; i < k.sectors * 512u; i++) {
						b[at + i] = static_cast<uint8_t>((k.id * 31 + i) & 0xff);
					}
					put(at + 6, k.sectors * 512u, 2);
					put(at + 12, 9, 4);
					put(at + 16, k.id, 4);
				}
				if (stale && f == 0) {
					const size_t at = b.size();
					b.resize(at + 4 * 512u, 0x53);
					put(at + 6, 4 * 512u, 2);
					put(at + 12, 9, 4);
					put(at + 16, 16, 4);
				}
				b.resize(b.size() + 4096, 0x53);  // leftover bytes, not zeros (E3)
				s.length = b.size() - s.data_offset;
				mstl.streams.push_back(s);
				layouts[f].blocks.push_back(mstl);
			}
		};
		auto read = [&](const std::vector<Blk> &dealt, std::vector<uint8_t> &out) {
			std::vector<std::vector<uint8_t>> files;
			std::vector<MtfLayout> layouts;
			build(dealt, files, layouts);
			MemoryAccess a("b1", files[0].data(), files[0].size()), b("b2", files[1].data(), files[1].size());
			return ErrorOf([&] {
				StripedLog log({&a, &b}, {&layouts[0], &layouts[1]});
				out.resize(log.Size());
				log.ReadAt(0, out.data(), out.size());
			});
		};
		std::vector<uint8_t> out;
		const std::string error = read(blocks, out);
		bool in_order = error.empty() && out.size() == 24 * 512;
		uint64_t at = 0;
		for (const auto &k : blocks) {
			for (size_t i = 0; in_order && i < k.sectors * 512u; i++) {
				const uint8_t want = (i >= 6 && i < 8)	   ? static_cast<uint8_t>((k.sectors * 512u) >> (8 * (i - 6)))
									 : (i >= 12 && i < 16) ? static_cast<uint8_t>(9u >> (8 * (i - 12)))
									 : (i >= 16 && i < 20) ? static_cast<uint8_t>(k.id >> (8 * (i - 16)))
														   : static_cast<uint8_t>((k.id * 31 + i) & 0xff);
				in_order = out[at + i] == want;
			}
			at += k.sectors * 512u;
		}
		Check(in_order, "the blocks of both families put back in log order (12 KB), the leftover bytes not read" +
							(error.empty() ? std::string() : ": " + error));
		// Leftover bytes that begin with an earlier block's header of the same VLF (a buffer reused within it): the
		// family's padding, not a block -- a block is past the one before it in its stream (the final review of #829:
		// taken as one, it was a duplicate and the range refused).
		stale = true;
		std::vector<uint8_t> padded;
		const std::string stale_error = read(blocks, padded);
		stale = false;
		Check(stale_error.empty() && padded == out,
			  "an earlier block's header in the leftover bytes: padding, the range read as without it" +
				  (stale_error.empty() ? std::string() : ": " + stale_error));
		std::vector<Blk> gap = blocks;
		gap.erase(gap.begin() + 2);
		Check(read(gap, out).find("is not its families' blocks once, block after block") != std::string::npos,
			  "a block missing: refused by name");
		// In log order in both streams (after it, the first family's would be its padding, as above).
		std::vector<Blk> twice = blocks;
		twice.insert(twice.begin() + 3, Blk{28, 4, 0});
		Check(read(twice, out).find("is not its families' blocks once, block after block") != std::string::npos,
			  "a block in both families: refused by name");
		// Its reads ahead: each family asked for exactly the span its blocks of the window lie in (the bounds from the
		// window's two ends, oluies's review of #821, (2)), a window cutting a block of each family's at either end.
		struct Told : public RandomAccess {
			const RandomAccess &inner;
			mutable std::vector<std::pair<uint64_t, uint64_t>> asked, told;
			explicit Told(const RandomAccess &inner_p) : inner(inner_p) {}
			uint64_t Size() const override {
				return inner.Size();
			}
			void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override {
				inner.ReadAt(offset, dest, count);
			}
			const std::string &Name() const override {
				return inner.Name();
			}
			std::unique_ptr<InOrderReads> ReadInOrderAmong(uint64_t from, uint64_t to, uint32_t) const override {
				asked.emplace_back(from, to);
				struct Into : public InOrderReads {
					std::vector<std::pair<uint64_t, uint64_t>> &into;
					explicit Into(std::vector<std::pair<uint64_t, uint64_t>> &into_p) : into(into_p) {}
					void Before(uint64_t offset, uint64_t count) override {
						into.emplace_back(offset, count);
					}
				};
				return std::unique_ptr<InOrderReads>(new Into(told));
			}
		};
		std::vector<std::vector<uint8_t>> files;
		std::vector<MtfLayout> layouts;
		build(blocks, files, layouts);
		MemoryAccess a("b1", files[0].data(), files[0].size()), b("b2", files[1].data(), files[1].size());
		Told told_a(a), told_b(b);
		StripedLog dealt({&told_a, &told_b}, {&layouts[0], &layouts[1]});
		auto ahead = dealt.ReadInOrder(1000, 9000);
		ahead->Before(1000, 8000);
		bool tight = true;
		for (const Told *t : {&told_a, &told_b}) {
			uint64_t low = UINT64_MAX, high = 0;
			for (const auto &p : t->told) {
				low = std::min(low, p.first);
				high = std::max(high, p.first + p.second);
			}
			tight = tight && t->asked.size() == 1 && !t->told.empty() && t->asked[0] == std::make_pair(low, high);
		}
		Check(tight,
			  "dealt by blocks, reads ahead: each family asked for exactly the span its blocks of the window lie in");
	}
	std::cout << "Spec 101 part 4: the stripe_tail fixture, a tail no family holds whole" << std::endl;
	{
		const auto one = ReadAll(DIR + "stripe_tail/stripe_tail_1.bak");
		const auto two = ReadAll(DIR + "stripe_tail/stripe_tail_2.bak");
		MemoryAccess first("stripe_tail_1.bak", one.data(), one.size());
		MemoryAccess second("stripe_tail_2.bak", two.data(), two.size());
		const auto first_layout = WalkMtf(first);
		const auto second_layout = WalkMtf(second);
		// Read as one family's tail, as before part 4: its units are not the log's, and the walk says so.
		LogTailReader alone(first, first_layout, LogBlockHeaderBytes(16));
		Check(!ErrorOf([&] { alone.ForEach([](const LogRecord &) {}); }).empty(),
			  "the first family's streams alone: not a tail (a FormatError)");
		StripedLog striped({&first, &second}, {&first_layout, &second_layout});
		Check(striped.Ranges().size() == 3 && striped.Ranges()[0].log.vlf == 43 && striped.Ranges()[2].log.vlf == 45 &&
				  striped.Ranges()[0].log.unit == 65536,
			  "three ranges, VLFs 43 to 45, in units of 64 KB (E2)");
		LogTailReader tail(striped, LogBlockHeaderBytes(16));
		std::vector<LogRecord> records;
		tail.ForEach([&](const LogRecord &r) { records.push_back(r); });
		bool increasing = true;
		for (size_t i = 1; increasing && i < records.size(); i++) {
			increasing = !(records[i].lsn <= records[i - 1].lsn);
		}
		Check(records.size() == 2650 && LsnOf(records.front()) == "0000002B:00000080:0001" &&
				  LsnOf(records.back()) == "0000002D:00000418:0001" && increasing,
			  "2650 records, 2B:80:1 to 2D:418:1, in increasing LSN order (fn_dump_dblog's count and bounds)");
	}
	std::cout << "Spec 101 part 5: a TDE database's log, decrypted under its DEK (E3)" << std::endl;
	{
		// tde_tail (2025, the committed sample certificate): the DEK from the backup's SFIN (a log backup has no boot
		// page), unwrapped with the committed PVK.
		PrivateKey key = ReadPrivateKey(ReadAll(DIR + "encryption/sample_tde_cert.pvk"), "test-only sample key 087!",
										"sample_tde_cert.pvk");
		auto dek_of = [&](const RandomAccess &file, const MtfLayout &layout) {
			std::shared_ptr<const ContentKey> dek;
			for (const auto &f : ReadBackupSet(file, layout).files) {
				if (f.tde && !f.wrapped_dek.empty() && !dek) {
					dek = std::make_shared<ContentKey>(
						UnwrapContentKey(key, f.wrapped_dek.data(), f.wrapped_dek.size(), file.Name()));
				}
			}
			return dek;
		};
		const auto log_bytes = ReadAll(DIR + "tde_tail/tde_tail_log.trn");
		MemoryAccess log_file("tde_tail_log.trn", log_bytes.data(), log_bytes.size());
		const auto log_layout = WalkMtf(log_file);
		const auto dek = dek_of(log_file, log_layout);
		Check(dek && dek->algorithm == KeyAlgorithm::Aes256, "the DEK from the log backup's SFIN, AES-256");
		// E3: each encrypted VLF's MSTL names its DEK, the SFIN's bytes; the VLF in clear (45) names none.
		{
			std::vector<uint8_t> sfin;
			for (const auto &f : ReadBackupSet(log_file, log_layout).files) {
				if (f.tde && !f.wrapped_dek.empty() && sfin.empty()) {
					sfin = f.wrapped_dek;
				}
			}
			std::vector<uint32_t> named;
			bool same = true;
			for (const auto &block : log_layout.blocks) {
				LogDek d;
				if (ReadLogDek(block, d)) {
					named.push_back(d.vlf);
					same = same && d.wrapped == sfin;
				}
			}
			Check(named == std::vector<uint32_t>({46, 47, 48, 49}) && same,
				  "the MSTL blocks of VLFs 46-49 name the DEK (the SFIN's bytes), VLF 45's none");
		}
		if (dek) {
			TdeLog tde(log_file, [&](uint32_t) { return dek; });
			LogTailReader tail(tde, log_layout, LogBlockHeaderBytes(17));
			std::vector<LogRecord> records;
			tail.ForEach([&](const LogRecord &r) { records.push_back(r); });
			size_t encrypt_page = 0;
			for (const auto &r : records) {
				encrypt_page += r.op == 0x15;
			}
			Check(records.size() == 3879 && LsnOf(records.front()) == "0000002D:00000070:0001" &&
					  LsnOf(records.back()) == "00000031:00000130:0001" && encrypt_page == 348,
				  "the log backup: 3879 records, 2D:70:1 to 31:130:1, 348 ENCRYPT_PAGE (fn_dump_dblog's, record for "
				  "record): its VLF in clear read as it is, the encrypted ones decrypted");
			Check(ErrorOf([&] { tail.ForEach([](const LogRecord &) {}); }).empty(), "read again, the same");
			// Without the key, at the first encrypted block: named.
			TdeLog keyless(log_file, [](uint32_t) { return std::shared_ptr<const ContentKey>(); });
			LogTailReader no_key(keyless, log_layout, LogBlockHeaderBytes(17));
			Check(ErrorOf([&] {
					  no_key.ForEach([](const LogRecord &) {});
				  }).find("is encrypted (TDE) and its DEK was not selected") != std::string::npos,
				  "no DEK: the first encrypted block refused by name");
			// Read as before part 5 (no TdeLog): its first encrypted block refused by name, never parsed; under another
			// key, its blocks are not log.
			LogTailReader plain(log_file, log_layout, LogBlockHeaderBytes(17));
			Check(ErrorOf([&] {
					  plain.ForEach([](const LogRecord &) {});
				  }).find("an encrypted log block (TDE, VLF 46) with no DEK for it") != std::string::npos,
				  "no TdeLog: the first encrypted block (VLF 46) refused by name, its ciphertext not parsed");
			auto other = std::make_shared<ContentKey>();
			other->algorithm = dek->algorithm;
			other->key = SecretBytes(dek->key.data(), dek->key.size());
			other->key.data()[0] ^= 0x5A;
			TdeLog wrong(log_file, [&](uint32_t) { return std::shared_ptr<const ContentKey>(other); });
			LogTailReader wrong_tail(wrong, log_layout, LogBlockHeaderBytes(17));
			Check(!ErrorOf([&] { wrong_tail.ForEach([](const LogRecord &) {}); }).empty(),
				  "another key: its blocks are not log (a FormatError)");
			// A block not marked is left as it is.
			std::vector<uint8_t> clear(512, 0);
			clear[6] = 0x00;
			clear[7] = 0x02;  // size 512
			clear[8] = 0x03;  // a plain block's flags
			std::vector<uint8_t> before = clear;
			Check(!DecryptLogBlock(*dek, clear.data(), clear.size(), 72) && clear == before,
				  "a block whose flags lack 0x4: not decrypted");
		}
		// The full: its tail every block encrypted, the DEK from its SFIN as well (its boot page names the same).
		const auto full_bytes = ReadAll(DIR + "tde_tail/tde_tail_full.bak");
		MemoryAccess full_file("tde_tail_full.bak", full_bytes.data(), full_bytes.size());
		const auto full_layout = WalkMtf(full_file);
		const auto full_dek = dek_of(full_file, full_layout);
		if (full_dek) {
			TdeLog tde(full_file, [&](uint32_t) { return full_dek; });
			LogTailReader tail(tde, full_layout, LogBlockHeaderBytes(17));
			size_t n = 0;
			tail.ForEach([&](const LogRecord &) { n++; });
			Check(n == 2582, "the full's tail: 2582 records (fn_dump_dblog's)");
		} else {
			Check(false, "the full's DEK from its SFIN");
		}
	}
	{
		// Spec 090 C5: a transaction's times, and where a STOPAT stops (StopsAt).
		std::vector<uint8_t> bytes(80, 0);
		LogRecord r;
		r.bytes = bytes.data();
		r.length = r.fixed_length = 80;
		auto put = [&](size_t at, uint32_t ticks, uint32_t days) {
			std::fill(bytes.begin(), bytes.end(), uint8_t(0));
			for (size_t i = 0; i < 4; i++) {
				bytes[at + i] = static_cast<uint8_t>(ticks >> (8 * i));
				bytes[at + 4 + i] = static_cast<uint8_t>(days >> (8 * i));
			}
		};
		const int64_t t = int64_t(46374) * 24 * 3600 * 300 + 1000;
		auto kind = [&](uint8_t op, uint32_t ticks) {
			r.op = op;
			put(op == log_op::BEGIN_XACT ? 40 : 24, ticks, 46374);
			return StopsAt(r, t);
		};
		int64_t ticks = 0;
		put(24, 1000, 46374);
		r.op = log_op::COMMIT_XACT;
		Check(TransactionTime(r, ticks) && ticks == t, "a commit's time, 1/300 s since 1900");
		Check(kind(log_op::COMMIT_XACT, 999) == StopKind::None && kind(log_op::COMMIT_XACT, 1000) == StopKind::After &&
				  kind(log_op::COMMIT_XACT, 1001) == StopKind::Before,
			  "STOPAT keeps a commit at its time and stops after it, before a later one");
		Check(kind(log_op::BEGIN_XACT, 999) == StopKind::None && kind(log_op::BEGIN_XACT, 1000) == StopKind::Before &&
				  kind(log_op::ABORT_XACT, 999) == StopKind::None && kind(log_op::ABORT_XACT, 1000) == StopKind::Before,
			  "and before a BEGIN or a rollback of that time");
		Check(kind(log_op::INSERT_ROWS, 5000) == StopKind::None, "no other record stops it");
		r.length = r.fixed_length = 28;
		r.op = log_op::COMMIT_XACT;
		Check(!TransactionTime(r, ticks), "a record too short for its time has none");
	}
	std::cout << (failures ? "FAILED" : "all passed") << std::endl;
	return failures ? 1 : 0;
}
