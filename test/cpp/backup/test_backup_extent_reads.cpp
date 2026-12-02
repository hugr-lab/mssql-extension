// Spec 097 D8 (task 4): a page read from its extent, the extent read once (PageStore::LoadExtent / FetchIn,
// PageIndex::ReadExtent), answers what the page read alone answers (PageStore::Fetch) -- its state, its bytes, its
// error -- for every page of every allocation unit of the committed samples: a plain backup, the containers in 4 /
// 16 / 64 KB blocks (SQL Server 2025, MS_XPRESS), and a differential over its full, each with its passes searched
// (resync, the default) and walked (strict). Under resync a table's extents in order come from the chain's next
// block (PageIndex::ReadNextBlock, counted), the search's samples from the blocks' first bytes (the prefix decoder).
// No SQL Server.

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iostream>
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
	std::cout << (failures == 0 ? "All passed" : std::to_string(failures) + " failed") << std::endl;
	return failures == 0 ? 0 : 1;
}
