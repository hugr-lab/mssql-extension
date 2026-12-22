// Spec 097 D8 (task 4): a page read from its extent, the extent read once (PageStore::LoadExtent / FetchIn,
// PageIndex::ReadExtent), answers what the page read alone answers (PageStore::Fetch) -- its state, its bytes, its
// error -- for every page of every allocation unit of the committed samples: a plain backup, the containers in 4 /
// 16 / 64 KB blocks (SQL Server 2025, MS_XPRESS), and a differential over its full, each with its passes searched
// (resync, the default) and walked (strict). Under resync a table's extents in order come from the chain's next
// block (PageIndex::ReadNextBlock, counted), the search's samples from the blocks' first bytes (the prefix decoder).
// Spec 097 task 4 part 2: the scan's read-ahead (PageStore::PrefetchExtent) locates each extent of a unit where
// LoadExtent then reads it -- the same extents, the same blocks -- and reads the file, for the plain backup, the
// containers under resync and the differential over its full.
// No SQL Server.

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "backup/backup_boot.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_page.hpp"
#include "backup/backup_system_tables.hpp"
#include "duckdb.hpp"

using namespace duckdb;
using namespace duckdb::mssql::backup;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

// A read's answer: its state, its bytes when it has them, its error's message when it threw.
struct Answer {
	PageState state = PageState::NotLive;
	std::vector<uint8_t> bytes;
	std::string error;
	bool operator==(const Answer &o) const {
		return state == o.state && bytes == o.bytes && error == o.error;
	}
};

template <class F>
Answer AnswerOf(F f) {
	Answer a;
	Page page;
	try {
		a.state = f(page);
		if (a.state != PageState::NotLive) {
			a.bytes = page.bytes;
		}
	} catch (std::exception &e) {
		a.error = e.what();
	}
	return a;
}

struct Tally {
	size_t pages = 0, unequal = 0, extents = 0, next_block = 0;
	std::string first;
};

// Every page of every allocation unit of `store`'s backup, read both ways.
void Compare(const PageStore &store, const BootstrapTables &tables, Tally &tally) {
	ExtentCopy extent;
	bool have = false;
	for (const auto &unit : tables.allocation_units) {
		if (unit.first_iam.page == 0) {
			continue;  // a unit with no IAM chain: nothing listed
		}
		std::vector<PagePointer> pages;
		try {
			pages = UnitPages(store, unit);
		} catch (std::exception &) {
			continue;  // a chain the backup does not hold whole is not this test's
		}
		for (const auto &at : pages) {
			const Answer alone = AnswerOf([&](Page &out) { return store.Fetch(at.file, at.page, out); });
			const Answer from_extent = AnswerOf([&](Page &out) {
				const uint32_t first = at.page - at.page % PAGES_PER_EXTENT;
				if (!have || extent.file != at.file || extent.first != first) {
					have = false;
					if (!store.LoadExtent(at.file, at.page, extent)) {
						return PageState::NotLive;
					}
					have = true;
					tally.extents++;
					tally.next_block += extent.by_next_block ? 1 : 0;
				}
				return store.FetchIn(extent, at.page, out);
			});
			tally.pages++;
			if (!(alone == from_extent)) {
				tally.unequal++;
				if (tally.first.empty()) {
					tally.first = at.ToString() + ": alone state " + std::to_string(int(alone.state)) + " " +
								  alone.error + " / from its extent state " + std::to_string(int(from_extent.state)) +
								  " " + from_extent.error;
				}
			}
		}
	}
}

// The reads of the file DuckDB's FileSystem log holds since it was last truncated.
size_t FileReads(Connection &con) {
	auto result = con.Query(
		"SELECT count(*) FROM duckdb_logs WHERE type = 'FileSystem' AND message LIKE "
		"'%\"op\":\"READ\"%'");
	auto chunk = result->HasError() ? nullptr : result->Fetch();
	return chunk ? chunk->GetValue(0, 0).GetValue<uint64_t>() : 0;
}

// The reads of `path` DuckDB's FileSystem log holds since it was last truncated, as [offset, end) ranges, in order.
std::vector<std::pair<uint64_t, uint64_t>> ReadsOf(Connection &con, const std::string &path) {
	std::vector<std::pair<uint64_t, uint64_t>> reads;
	auto result = con.Query(
		"SELECT regexp_extract(message, '\"pos\":\"([0-9]+)', 1)::UBIGINT, "
		"regexp_extract(message, '\"bytes\":\"([0-9]+)', 1)::UBIGINT FROM duckdb_logs "
		"WHERE type = 'FileSystem' AND message LIKE '%\"op\":\"READ\"%' AND "
		"regexp_extract(message, '\"path\":\"([^\"]*)', 1) = '" +
		path + "'");
	for (auto &row : *result) {
		const uint64_t at = row.GetValue<uint64_t>(0);
		reads.emplace_back(at, at + row.GetValue<uint64_t>(1));
	}
	std::sort(reads.begin(), reads.end());
	return reads;
}

// Whether `reads` (sorted) hold [from, to) whole, merged where they touch.
bool Covered(const std::vector<std::pair<uint64_t, uint64_t>> &reads, uint64_t from, uint64_t to) {
	uint64_t covered = from;
	for (const auto &r : reads) {
		if (r.first <= covered && r.second > covered) {
			covered = r.second;
		}
	}
	return covered >= to;
}

// Spec 090 C3: the pages of an extent read alone, one after another, decode its block once (`decoded`, most of an
// extent), and an extent whose live pages are all recovered is not read (over a store with one page of it missing, it
// is); every answer as with the copies. Over the extents of `tables`' first units with four live pages or more.
struct GroupTally {
	size_t extents = 0, wrong = 0;
	uint64_t most = 0, total = 0;
	std::string first;
};

GroupTally CheckGroups(const OpenedPages &pages, const BootstrapTables &tables) {
	GroupTally tally;
	std::set<std::pair<uint16_t, uint32_t>> seen;
	const auto wrong = [&tally](const std::string &what) {
		tally.wrong++;
		tally.first = tally.first.empty() ? what : tally.first;
	};
	for (const auto &unit : tables.allocation_units) {
		if (unit.first_iam.page == 0 || tally.extents >= 20) {
			continue;
		}
		for (const auto &at : UnitPages(*pages.store, unit)) {
			const uint32_t first = at.page - at.page % PAGES_PER_EXTENT;
			if (!seen.insert(std::make_pair(at.file, first)).second) {
				continue;
			}
			const uint64_t before = pages.index.PageGroupsDecoded();
			RecoveredPages all;
			std::vector<uint32_t> live;
			for (uint32_t k = 0; k < PAGES_PER_EXTENT; k++) {
				Page page;
				const PageState state = pages.store->Fetch(at.file, first + k, page);
				if (state == PageState::Present) {
					page.bytes[PAGE_SIZE / 2] ^= 0xFF;	// told from its copy
					all.pages[RecoveredPages::Key(at.file, first + k)] = page.bytes;
					live.push_back(first + k);
				} else if (state == PageState::Pending) {
					live.clear();
					break;
				}
			}
			const uint64_t decoded = pages.index.PageGroupsDecoded() - before;
			if (live.size() < 4) {
				continue;
			}
			tally.extents++;
			tally.most = std::max(tally.most, decoded);
			tally.total += decoded;
			const std::string name = std::to_string(at.file) + ":" + std::to_string(first);
			const PageStore whole(pages.index, *pages.allocation, &all);
			ExtentCopy extent;
			if (!whole.LoadExtent(at.file, live[0], extent) || extent.copied || extent.first != first) {
				wrong(name + ": all its pages recovered, read all the same");
			}
			for (uint32_t p : live) {
				Page out;
				if (whole.FetchIn(extent, p, out) != PageState::Present ||
					out.bytes != all.pages[RecoveredPages::Key(at.file, p)]) {
					wrong(name + ": page " + std::to_string(p) + " not the recovered one");
				}
			}
			all.pages.erase(RecoveredPages::Key(at.file, live[1]));
			Page copy, out;
			if (!whole.LoadExtent(at.file, live[0], extent) || !extent.copied ||
				whole.FetchIn(extent, live[1], out) != PageState::Present ||
				pages.store->Fetch(at.file, live[1], copy) != PageState::Present || out.bytes != copy.bytes) {
				wrong(name + ": one page not recovered, its copy not read");
			}
		}
	}
	return tally;
}

struct AheadTally {
	size_t extents = 0, chained = 0, unequal = 0, reads = 0, ranges = 0, uncovered = 0, walked = 0;
	std::string first;
};

// Spec 097 task 4 part 2: every allocation unit's extents read ahead (PrefetchExtent, as the scan's read-ahead walks a
// unit: an extent once, for its first live page), then read (LoadExtent): the read ahead locates each extent where the
// decode reads it -- the same extents, each's block followed by the same next block of the chain (`chained`: a
// container's block, its next known) -- and reads the file (`reads`, DuckDB's FileSystem log). The bytes it reads are
// the file layer's to keep (DuckDB's external file cache, a remote file's 2 MiB blocks); the reader's own windows of
// a thread's sequential reads (SourceAccess) run past a unit, so a unit's reads are not compared byte for byte.
void ReadAhead(Connection &con, const PageStore &store, const BootstrapTables &tables, AheadTally &tally,
			   const PageIndex *index = nullptr, const std::string &path = std::string()) {
	for (const auto &unit : tables.allocation_units) {
		if (unit.first_iam.page == 0) {
			continue;
		}
		std::vector<PagePointer> pages;
		try {
			pages = UnitPages(store, unit);
		} catch (std::exception &) {
			continue;
		}
		con.Query("CALL truncate_duckdb_logs()");
		std::vector<std::pair<uint32_t, uint64_t>> ahead, read;	 // (extent's first page, next block) in order
		PrefetchCursor cursor;
		bool have = false;
		PagePointer last;
		for (const auto &at : pages) {
			if (have && last.file == at.file && last.page / PAGES_PER_EXTENT == at.page / PAGES_PER_EXTENT) {
				continue;
			}
			try {
				if (store.PrefetchExtent(at.file, at.page, cursor)) {
					last = at;
					have = true;
					ahead.emplace_back(at.page - at.page % PAGES_PER_EXTENT, cursor.next_block);
				}
			} catch (std::exception &) {
				last = at;	// as the scan's read-ahead: dropped, the decode reads it again
				have = true;
				ahead.emplace_back(at.page - at.page % PAGES_PER_EXTENT, UINT64_MAX - 1);
			}
		}
		tally.reads += FileReads(con);
		if (index) {
			// Each extent read ahead, read whole ahead: a plain family's 64 KB, a container block's header and
			// payload up to the chain's next block -- the bytes ReadExtent then reads (its reads are direct,
			// DirectReads: what the FileSystem log holds is what it read). Located again here, after the log.
			const auto reads = ReadsOf(con, path);
			for (const auto &a : ahead) {
				PageLocation at;
				if (a.second == UINT64_MAX - 1 || !index->Locate(1, a.first, at, false)) {
					continue;
				}
				uint64_t from = 0, to = 0;
				if (at.block != PageLocation::NO_BLOCK) {
					from = at.block;
					to = a.second;
				} else if (!index->Family(at.family).container) {
					from = at.offset;
					to = at.offset + static_cast<uint64_t>(PAGES_PER_EXTENT) * PAGE_SIZE;
				} else {
					tally.walked++;	 // a container's data set walked (a pass mapped by its headers): not read ahead
					continue;
				}
				tally.ranges++;
				if (to <= from || !Covered(reads, from, to)) {
					tally.uncovered++;
					if (tally.first.empty()) {
						tally.first = "extent 1:" + std::to_string(a.first) + " at " + std::to_string(from) + " to " +
									  std::to_string(to) + " not read ahead";
					}
				}
			}
		}
		con.Query("CALL truncate_duckdb_logs()");
		ExtentCopy extent;
		have = false;
		for (const auto &at : pages) {
			const uint32_t first = at.page - at.page % PAGES_PER_EXTENT;
			if (have && extent.file == at.file && extent.first == first) {
				continue;
			}
			try {
				have = store.LoadExtent(at.file, at.page, extent);
				if (have) {
					read.emplace_back(first, extent.next_block);
					tally.extents++;
					tally.chained += extent.next_block != ExtentCopy::NO_NEXT ? 1 : 0;
				}
			} catch (std::exception &) {
				have = false;  // Compare's to judge
			}
		}
		if (ahead != read) {
			tally.unequal++;
			if (tally.first.empty()) {
				tally.first = "unit " + std::to_string(unit.auid) + ": " + std::to_string(ahead.size()) +
							  " extents read ahead, " + std::to_string(read.size()) + " read, not alike";
			}
		}
	}
}

}  // namespace

int main() {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	const std::string dir = "test/data/backup/";
	struct Sample {
		std::string full;
		std::string diff;  // over `full`, when given
		bool container;
	};
	const std::vector<Sample> samples = {{"full.bak", "", false},
										 {"blocksize/bs_full_4k.bak", "", true},
										 {"blocksize/bs_full_16k.bak", "", true},
										 {"blocksize/bs_full_64k.bak", "", true},
										 {"blocksize/bs_full_4k.bak", "blocksize/bs_diff_64k.bak", true}};
	for (const auto &sample : samples) {
		for (bool resync : {true, false}) {
			const std::string mode = resync ? "resync" : "strict";
			Tally tally;
			std::string error;
			try {
				auto headers = OpenBackupHeaders(context, std::vector<std::string>{dir + sample.full});
				OpenPagesOptions options;
				options.trust_layout = resync;
				auto pages = OpenBackupPages(context, *headers, options);
				Page boot;
				pages->store->ReadLive(1, 9, boot, "the test");
				const BootstrapTables tables = ReadBootstrapTables(*pages->store, ReadBootPage(boot));
				Compare(*pages->store, tables, tally);
				if (sample.diff.empty()) {
					const GroupTally groups = CheckGroups(*pages, tables);
					const bool by_block = sample.container && resync;
					Check(groups.extents > 3 && groups.wrong == 0 && groups.most <= 1 && (groups.total > 0) == by_block,
						  sample.full + " (" + mode + "): " + std::to_string(groups.extents) +
							  " extents page by page, each block decoded once at most (" +
							  std::to_string(groups.total) + "); recovered whole, not read " + groups.first);
				}
				if (!sample.diff.empty()) {
					// The differential's pages over the full's (blocksize/overlays.txt: bs_diff_64k is bs_full_4k's):
					// its own passes win, the rest the base's -- read from the chain's next block too (review of
					// #702: the cursor was cleared before the base read, so none was).
					auto diff_headers = OpenBackupHeaders(context, std::vector<std::string>{dir + sample.diff});
					OpenPagesOptions over = options;
					over.base = &pages->index;
					auto diff_pages = OpenBackupPages(context, *diff_headers, over);
					Page diff_boot;
					diff_pages->store->ReadLive(1, 9, diff_boot, "the test");
					const BootstrapTables diff_tables =
						ReadBootstrapTables(*diff_pages->store, ReadBootPage(diff_boot));
					Tally diff_tally;
					Compare(*diff_pages->store, diff_tables, diff_tally);
					tally.pages += diff_tally.pages;
					tally.unequal += diff_tally.unequal;
					tally.extents += diff_tally.extents;
					if (tally.first.empty()) {
						tally.first = diff_tally.first;
					}
					if (resync && diff_tally.next_block == 0) {
						tally.unequal++;
						tally.first += " no extent of the differential's read from the chain's next block";
					}
					tally.next_block += diff_tally.next_block;
				}
			} catch (std::exception &e) {
				error = e.what();
			}
			const bool walked = sample.container && resync;
			Check(error.empty() && tally.pages > 100 && tally.unequal == 0 && (!walked || tally.next_block > 0),
				  sample.full + (sample.diff.empty() ? "" : " + " + sample.diff) + " (" + mode +
					  "): " + std::to_string(tally.pages) + " pages read alone and from their " +
					  std::to_string(tally.extents) + " extents alike (" + std::to_string(tally.next_block) +
					  " extents from the chain's next block) " + error + tally.first);
		}
	}
	{
		// Spec 097 task 4 part 2: the read-ahead locates what the decode then reads. Logging first: a file handle
		// takes its logger when it is opened.
		con.Query("SET logging_storage = 'memory'");
		con.Query("CALL enable_logging('FileSystem')");
		for (const auto &sample : samples) {
			AheadTally tally;
			std::string error;
			try {
				auto headers = OpenBackupHeaders(context, std::vector<std::string>{dir + sample.full});
				OpenPagesOptions options;
				options.trust_layout = true;
				auto pages = OpenBackupPages(context, *headers, options);
				Page boot;
				pages->store->ReadLive(1, 9, boot, "the test");
				const BootstrapTables tables = ReadBootstrapTables(*pages->store, ReadBootPage(boot));
				if (sample.diff.empty()) {
					ReadAhead(con, *pages->store, tables, tally, &pages->index, dir + sample.full);
				} else {
					// The differential's extents over its full's: its own passes' and the base's, from the chain's
					// next block too.
					auto diff_headers = OpenBackupHeaders(context, std::vector<std::string>{dir + sample.diff});
					OpenPagesOptions over = options;
					over.base = &pages->index;
					auto diff_pages = OpenBackupPages(context, *diff_headers, over);
					Page diff_boot;
					diff_pages->store->ReadLive(1, 9, diff_boot, "the test");
					ReadAhead(con, *diff_pages->store, ReadBootstrapTables(*diff_pages->store, ReadBootPage(diff_boot)),
							  tally);
				}
			} catch (std::exception &e) {
				error = e.what();
			}
			const bool ranged = sample.diff.empty();
			Check(error.empty() && tally.extents > 100 && tally.reads > 0 && tally.unequal == 0 &&
					  (!sample.container || tally.chained > 0) &&
					  (!ranged ||
					   (tally.ranges > 100 && tally.ranges + tally.walked >= tally.extents && tally.uncovered == 0)),
				  sample.full + (sample.diff.empty() ? "" : " + " + sample.diff) + " (resync), read ahead: " +
					  std::to_string(tally.extents) + " extents located alike ahead and when read (" +
					  std::to_string(tally.chained) + " blocks with their chain's next), " +
					  std::to_string(tally.ranges) + " read whole ahead (" + std::to_string(tally.uncovered) +
					  " not; " + std::to_string(tally.walked) + " walked, not read ahead), " +
					  std::to_string(tally.reads) + " reads of the file ahead " + error + tally.first);
		}
	}
	std::cout << (failures == 0 ? "All passed" : std::to_string(failures) + " failed") << std::endl;
	return failures == 0 ? 0 : 1;
}
