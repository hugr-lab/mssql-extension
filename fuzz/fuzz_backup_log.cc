// Fuzz harness: a SQL Server backup's log tail (spec 085 tasks 26-28).
//
// A .bak is untrusted input (spec 085 § Security). The bytes are two things at once:
//   - one log block (its size the input's, rounded down to 512 bytes): the sector parity put back,
//     its records through the slot array, each record's row-log elements;
//   - the data of one MQTL stream: the cursor's walk over its blocks (a block header of zeros ends it,
//     a block past the stream is refused), and D11's summary of the records (the transactions, the
//     changes by unit and page).
// Every malformed input must end in a FormatError; any sanitizer report, signal or other exception is
// a real bug.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "../test/cpp/backup/fuzzy_reference.hpp"
#include "backup/backup_bytes.hpp"
#include "backup/backup_crypto.hpp"
#include "backup/backup_fuzzy.hpp"
#include "backup/backup_log_map.hpp"
#include "backup/backup_log_tail.hpp"
#include "backup/backup_mtf.hpp"

using namespace duckdb::mssql::backup;

static volatile size_t g_sink = 0;

static void Visit(const LogRecord &r) {
	g_sink += r.op + r.context + r.length;
	try {
		for (const auto &e : RowLogElements(r, "fuzz")) {
			g_sink += e.length + (e.length ? e.data[0] : 0);
		}
	} catch (FormatError &) {
	}
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	// One block.
	const size_t block_size = size - size % 512;
	if (block_size >= 512 && block_size <= 0xffff) {
		std::vector<uint8_t> block(data, data + block_size);
		RestoreSectorParity(block.data(), block.size());
		try {
			ParseLogBlock(block.data(), block.size(), (data[0] & 1) ? 48 : 72, "fuzz", Visit);
		} catch (FormatError &) {
		}
	}
	// Spec 101 part 5: the block decrypted as a TDE database's (E3) under a fixed key, whatever its flags say, then
	// read.
	if (block_size >= 512 && block_size <= 0xffff) {
		static const ContentKey key = [] {
			ContentKey k;
			k.algorithm = KeyAlgorithm::Aes256;
			uint8_t bytes[32];
			for (int i = 0; i < 32; i++) {
				bytes[i] = static_cast<uint8_t>(i * 7 + 1);
			}
			k.key = SecretBytes(bytes, sizeof(bytes));
			return k;
		}();
		std::vector<uint8_t> block(data, data + block_size);
		RestoreSectorParity(block.data(), block.size());
		const size_t header = (data[0] & 1) ? 48 : 72;
		DecryptLogBlock(key, block.data(), block.size(), header);
		try {
			ParseLogBlock(block.data(), block.size(), header, "fuzz", Visit);
		} catch (FormatError &) {
		}
	}
	// One stream: the input after a 2-byte lead-in.
	if (size >= 2) {
		MemoryAccess file("fuzz.bak", data, size);
		MtfLayout layout;
		MtfBlock mtf;
		mtf.type = "MSLS";
		MtfStream stream;
		stream.id = "MQTL";
		stream.data_offset = 0;
		stream.length = size;
		mtf.streams.push_back(stream);
		layout.blocks.push_back(mtf);
		try {
			LogTailReader tail(file, layout, LogBlockHeaderBytes(15));
			LogTailCursor cursor(tail);
			LogRecord r;
			while (cursor.Next(r)) {
				Visit(r);
			}
			Lsn first, last, checkpoint;
			last.vlf = 0xffffffffu;
			checkpoint.vlf = 0x40;
			const FuzzySummary summary = SummarizeLogTail(tail, first, last, checkpoint);
			g_sink += summary.records + summary.transactions.size() + summary.units.size();
		} catch (FormatError &) {
		}
		try {
			// Spec 090 D11: the log map built by the same pass (no LSN bounds: none to check), and each unit's records
			// read again through its spans -- as many as the pass counted, or the map lost or doubled one.
			LogTailReader tail(file, layout, LogBlockHeaderBytes(15));
			LogMap map;
			(void)SummarizeLogTail(tail, Lsn(), Lsn(), Lsn(), std::function<void(uint64_t)>(), &map);
			for (const auto &u : map.units) {
				uint64_t again = 0;
				ForEachUnitRecord(file, map, LogBlockHeaderBytes(15), u.first, [&](const LogRecord &) { again++; });
				if (again != u.second.records) {
					abort();
				}
			}
			g_sink += map.records + map.transactions.size();
		} catch (FormatError &) {
		}
		try {
			// Spec 090 D11 (2026-12-08): the records' D11 status judged one by one (ShowingOf) as the changes made
			// whole say (the summary's form until then), for copies at the records' own LSNs, pages not live and
			// pages pending, at once and in passes; and the map's cursor over several units with the allocation
			// records -- its spans joined, its sources merged by LSN -- giving each of them once, in log order (review
			// of #743).
			LogTailReader tail(file, layout, LogBlockHeaderBytes(15));
			LogTailCursor cursor(tail);
			std::deque<std::string> kept;
			std::vector<LogRecord> records;
			LogRecord r;
			while (cursor.Next(r)) {
				kept.emplace_back(reinterpret_cast<const char *>(r.bytes), r.length);
				LogRecord copy = r;
				copy.bytes = reinterpret_cast<const uint8_t *>(kept.back().data());
				records.push_back(copy);
			}
			Lsn first, last, checkpoint;
			last.vlf = 0xffffffffu;
			checkpoint.vlf = 0x40;
			if (!records.empty() && size % 3 == 0) {
				// LastLSN at one of the records (review of #748: past every record, its cut was never fuzzed).
				last = records[(size / 3) % records.size()].lsn;
			}
			const FuzzySummary summary = SummarizeLogRecords(records, first, last, checkpoint);
			const auto pairs = fuzzy_reference::PairsOf(records, summary);
			// The transactions' row operations as the reference counts them, and after_checkpoint wherever it says
			// so (the summary's rule is wider since the review of #748, never narrower).
			for (const auto &facts : fuzzy_reference::TransactionsOf(records, summary)) {
				auto t = summary.transactions.find(facts.first);
				if (t == summary.transactions.end() || t->second.row_operations != facts.second.row_operations ||
					(facts.second.after_checkpoint && !t->second.after_checkpoint)) {
					abort();
				}
			}
			const RecordStream stream = [&records](const std::function<void(const LogRecord &)> &each) {
				for (const auto &x : records) {
					each(x);
				}
			};
			for (uint64_t k = 0; k < 3 && !records.empty(); k++) {
				const CopyLookup copies = [&](uint64_t page, Lsn &lsn) {
					const uint64_t h = (page ^ (k * 0x9E3779B97F4A7C15ULL)) * 0xBF58476D1CE4E5B9ULL;
					lsn = records[(h >> 8) % records.size()].lsn;
					const uint64_t kind = (h >> 3) % 5;
					return kind < 3 ? PageState::Present : kind == 3 ? PageState::NotLive : PageState::Pending;
				};
				const auto judged = ShowingOf(summary, nullptr, stream, copies, k == 2 ? 2 : 0, true);
				const auto made_whole = fuzzy_reference::ShowingOfPairs(pairs, summary, copies);
				if (!fuzzy_reference::ShowingDiffers(judged, made_whole, true).empty()) {
					abort();
				}
			}
			LogTailReader again(file, layout, LogBlockHeaderBytes(15));
			LogMap map;
			(void)SummarizeLogTail(again, Lsn(), Lsn(), Lsn(), std::function<void(uint64_t)>(), &map);
			std::vector<uint64_t> units;
			for (const auto &u : map.units) {
				if (units.size() < 3) {
					units.push_back(u.first);
				}
			}
			bool ordered = true;
			std::vector<Lsn> wanted;
			for (size_t i = 0; i < records.size(); i++) {
				const LogRecord &x = records[i];
				ordered = ordered && (i == 0 || !(x.lsn <= records[i - 1].lsn));
				// The map files a record of a page and a unit only (a BEGIN or a COMMIT is no unit's).
				if (x.has_allocation_unit && x.has_page &&
					(std::find(units.begin(), units.end(), x.allocation_unit) != units.end() ||
					 IsAllocationRecord(x))) {
					wanted.push_back(x.lsn);
				}
			}
			if (ordered && !units.empty()) {
				MapRecordCursor joined(file, map, LogBlockHeaderBytes(15), units, true);
				std::vector<Lsn> got;
				while (joined.Next(r)) {
					got.push_back(r.lsn);
				}
				bool same = got.size() == wanted.size();
				for (size_t i = 0; same && i < got.size(); i++) {
					same = got[i] <= wanted[i] && wanted[i] <= got[i];
				}
				if (!same) {
					abort();
				}
			}
		} catch (FormatError &) {
		}
	}
	// Spec 101 part 4: a striped set's log -- the input's first MSTL_HEADER_BYTES an MSTL block, whatever range it
	// says, the rest the units its families hold: as one family (a stream of every unit) and as two (the first family's
	// units, then the second's, each stream its share exactly, so the read is reached; a range the input cannot hold is
	// laid out as one stream of what there is, which the shares refuse) -- read by a tail cursor, and read back whole
	// and in odd pieces alike.
	if (size >= MSTL_HEADER_BYTES + 2) {
		MemoryAccess file("fuzz.bak", data, size);
		const uint64_t body = size - MSTL_HEADER_BYTES - 2;	 // after the stream's 2-byte lead-in
		LogRange range;
		uint64_t units = 0, unit = 1;
		try {
			if (ReadLogRange(data, "fuzz", range)) {
				unit = range.unit;
				units = (range.end - range.start + unit - 1) / unit;
			}
		} catch (FormatError &) {
		}
		for (uint32_t families = 1; families <= 2; families++) {
			std::vector<MtfLayout> layouts(families);
			uint64_t at = MSTL_HEADER_BYTES;
			for (uint32_t f = 0; f < families; f++) {
				MtfBlock mstl;
				mstl.type = "MSTL";
				mstl.offset = 0;
				mstl.header.assign(data, data + MSTL_HEADER_BYTES);
				const uint64_t share = units > f ? (units - f - 1) / families + 1 : 0;
				const bool fits = units && units <= body / unit;
				MtfStream stream;
				stream.id = "MQTL";
				stream.data_offset = at;
				stream.length = fits ? 2 + share * unit : (f == 0 ? body + 2 : 0);
				if (stream.length) {
					mstl.streams.push_back(stream);
					at += share * unit;	 // the next family's lead-in overlaps this one's last bytes: it is not log
				}
				layouts[f].blocks.push_back(mstl);
			}
			try {
				std::vector<const RandomAccess *> streams(families, &file);
				std::vector<const MtfLayout *> layout_of;
				for (const auto &l : layouts) {
					layout_of.push_back(&l);
				}
				StripedLog log(streams, layout_of);
				std::vector<uint8_t> whole(static_cast<size_t>(std::min<uint64_t>(log.Size(), 1u << 20)));
				log.ReadAt(0, whole.data(), whole.size());
				std::vector<uint8_t> part(whole.size());
				for (size_t p = 0; p < whole.size(); p += 509) {
					const size_t count = std::min<size_t>(777, whole.size() - p);
					log.ReadAt(p, part.data() + p, count);
				}
				if (part != whole) {
					abort();
				}
				LogTailReader tail(log, LogBlockHeaderBytes(16));
				LogTailCursor cursor(tail);
				LogRecord r;
				while (cursor.Next(r)) {
					Visit(r);
				}
			} catch (FormatError &) {
			}
		}
	}
	return 0;
}
