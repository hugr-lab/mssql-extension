// Spec 097 task 6 (*Many tables*): a container's searched pass swept -- read whole as parallel ranges, every group kept
// as a sample and the spans between them as empty -- and when a sweep is wanted.
//
// DuckDB-free, over a container of stored 64 KB blocks (one extent group each, some groups naming no extent):
// - Walk keeps the groups of the blocks it walks and says where it stopped;
// - a sweep's waves are fetched as spans over the pass, each past its last range by the walk's reach, each held until
//   its ranges are walked; every carried extent is then found at its block and every absent one absent with no read
//   (the samples, the empty spans, past the last group too); every region is read, those a block only crosses into
//   too; a second sweep reads nothing; a family file's pass is not swept;
// - a range whose resync settles where the walk before it did not lead (a planted chain) breaks the order, and the
//   sweep is given up;
// - CoveredShare counts the regions the search's reads touched, and those of extents wanted: spread over the pass,
//   more than half; at its head, less; swept, all. RegionsUnread counts those not read. SweepWanted wants the first,
//   not the second, nor a pass of more groups than its search keeps samples of.
// Through DuckDB, on the committed compressed samples: mssql_backup_sweep sweeps a kept opened backup's searched passes
// (not without it, nor one opened anew each call), an ATTACH's sweep option does, the automatic sweep is asked at the
// open (the warm-ups' extents) and at a later statement's (what was read) where the gate lets warm-ups pay, and the
// extension's sweeper leaves a local file alone.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_files.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_pass_search.hpp"
#include "duckdb.hpp"
#include "mssql_extension.hpp"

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

using Bytes = std::vector<uint8_t>;
const ExtentId NO_EXTENT = {0, 0};

ExtentId E(uint16_t file, uint32_t extent) {
	ExtentId e;
	e.file = file;
	e.extent = extent;
	return e;
}

//! One 8-unit group: pages of `e`, or zeros when `e` is NO_EXTENT.
Bytes Group(const ExtentId &e) {
	Bytes g(65536, 0);
	if (e.file == 0) {
		return g;
	}
	for (uint32_t k = 0; k < 8; k++) {
		uint8_t *u = g.data() + k * 8192;
		u[0] = 1;
		u[1] = 1;
		const uint32_t page = e.extent * 8 + k;
		std::memcpy(u + 32, &page, 4);
		std::memcpy(u + 36, &e.file, 2);
	}
	return g;
}

void AppendBlock(Bytes &out, const Bytes &data, std::vector<uint64_t> *starts = nullptr) {
	if (starts) {
		starts->push_back(out.size());
	}
	Bytes h(28, 0);
	h[0] = 0x23;
	h[1] = static_cast<uint8_t>(data.size() / 512);
	const uint16_t length = data.size() == 65536 ? 0 : static_cast<uint16_t>(data.size());
	h[2] = length & 0xFF;
	h[3] = length >> 8;
	out.insert(out.end(), h.begin(), h.end());
	out.insert(out.end(), data.begin(), data.end());
}

//! The pass: file 1's even extents 0, 2, 4 ... -- the odd ones absent --, a zero group every 13th and last.
std::vector<ExtentId> Layout(size_t groups) {
	std::vector<ExtentId> out;
	for (uint32_t g = 0; g < groups; g++) {
		out.push_back(g % 13 == 7 || g + 1 == groups ? NO_EXTENT : E(1, 2 * g));
	}
	return out;
}

//! A container: a lead-in block, the pass's blocks, five trailer blocks.
struct Container {
	Bytes file;
	std::vector<uint64_t> starts;
	uint64_t pass_end = 0;
	uint64_t chain_end = 0;
};

Container Build(const std::vector<ExtentId> &groups) {
	Container c;
	c.file.assign(8192, 0);
	AppendBlock(c.file, Bytes(8192, 0));
	for (const auto &g : groups) {
		AppendBlock(c.file, Group(g), &c.starts);
	}
	c.pass_end = c.file.size();
	for (int i = 0; i < 5; i++) {
		AppendBlock(c.file, Bytes(4096, 0));
	}
	c.chain_end = c.file.size();
	c.file.insert(c.file.end(), 4096, 0);
	return c;
}

std::unique_ptr<PassMedium> MediumOver(const MemoryAccess &access, const Container &c) {
	return std::unique_ptr<PassMedium>(
		new ContainerPassMedium(access, c.starts.front(), c.pass_end, c.chain_end, BlockDecoder()));
}

size_t Carried(const std::vector<ExtentId> &groups) {
	size_t n = 0;
	for (const auto &g : groups) {
		n += g.file != 0;
	}
	return n;
}

//! Every carried extent found at its block, every absent one absent: the misses.
size_t Misses(PassSearch &search, const std::vector<ExtentId> &groups, const std::vector<uint64_t> &starts) {
	size_t misses = 0;
	for (size_t g = 0; g < groups.size(); g++) {
		uint64_t at = 0;
		if (groups[g].file != 0) {
			misses += !search.Find(groups[g], at) || at != starts[g];
		}
		misses += search.Find(E(1, 2 * static_cast<uint32_t>(g) + 1), at);	// the odd ones, absent
	}
	uint64_t at = 0;
	misses += search.Find(E(1, 1000000), at) + search.Find(E(2, 0), at);
	return misses;
}

std::atomic<int> sweeps_asked{0};
bool CountingSweeper(const PageIndex &, const std::vector<ExtentId> &) {
	sweeps_asked++;
	return false;
}
bool AlwaysPays() {
	return true;
}

//! Every searched container pass of `index` swept; `any`: whether it has one.
bool AllSwept(const PageIndex &index, bool &any) {
	any = false;
	bool all = true;
	for (size_t i = 0; i < index.PassCount(); i++) {
		const auto &pass = index.Pass(i);
		if (pass.Searched() && pass.by_block) {
			any = true;
			all = all && pass.search->Swept();
		}
	}
	return all;
}

//! The searched container passes of `index`.
size_t SearchedPasses(const PageIndex &index) {
	size_t searched = 0;
	for (size_t i = 0; i < index.PassCount(); i++) {
		searched += index.Pass(i).Searched() && index.Pass(i).by_block ? 1 : 0;
	}
	return searched;
}

}  // namespace

int main() {
	std::cout << "test_backup_sweep (spec 097 task 6)" << std::endl;
	const auto groups = Layout(400);
	const Container c = Build(groups);
	MemoryAccess access("sweep.bak", c.file.data(), c.file.size());
	const uint64_t reach =
		ContainerPassMedium(access, c.starts.front(), c.pass_end, c.chain_end, BlockDecoder()).ProbeReach();
	{
		ContainerPassMedium medium(access, c.starts.front(), c.pass_end, c.chain_end, BlockDecoder());
		std::vector<PassSample> out;
		std::vector<uint64_t> tail;
		const uint64_t stop = medium.Walk(c.starts[0], c.starts[20], out, c.starts[18], &tail);
		bool at_blocks = out.size() == 19;	// group 7 names no extent
		for (const auto &s : out) {
			at_blocks = at_blocks && std::find(c.starts.begin(), c.starts.end(), s.position) != c.starts.end();
		}
		Check(
			stop == c.starts[20] && at_blocks && tail.size() == 3 && tail[0] == c.starts[18] && tail[2] == c.starts[20],
			"Walk: the groups of the blocks walked, the tail past its mark, and where it stopped");
	}
	// Ranges of twice the reach and a little more: their starts fall inside blocks, so each range's walk starts at a
	// resync -- the fourth of four chained headers --, the blocks before it its predecessor's.
	const uint64_t range = 2 * reach + 1000;
	{
		PassSearch search(MediumOver(access, c));
		// Regions smaller than a block: a block across a region's end marks both (the cache fetches both).
		search.SetRegionBytes(40000);
		std::vector<std::pair<uint64_t, uint64_t>> spans;
		std::atomic<int> held{0};
		int most_held = 0;
		const PassSearch::SweepFetch fetch = [&](const RandomAccess &,
												 const std::vector<std::pair<uint64_t, uint64_t>> &ranges) {
			spans.insert(spans.end(), ranges.begin(), ranges.end());
			most_held = std::max(most_held, ++held);
			return std::shared_ptr<void>(&held, [](void *p) { --*static_cast<std::atomic<int> *>(p); });
		};
		bool swept = false;
		std::string broke;
		try {
			swept = search.Sweep(range, 3, fetch);
		} catch (OrderBroken &e) {
			broke = e.what();
		}
		Check(broke.empty(), "an honest pass sweeps without breaking its order" + (broke.empty() ? "" : ": " + broke));
		// A wave of three ranges is one span: its ranges, and as far past the last as its walk reads.
		const size_t ranges = (c.pass_end - c.starts.front() + range - 1) / range;
		bool waves = spans.size() == (ranges + 2) / 3;
		for (size_t w = 0; w < spans.size(); w++) {
			const uint64_t start = c.starts.front() + w * 3 * range;
			const uint64_t wave_end = std::min<uint64_t>(c.pass_end, start + 3 * range);
			waves = waves && spans[w].first == start &&
					spans[w].first + spans[w].second ==
						std::min<uint64_t>(c.file.size(), wave_end + reach + ContainerPassMedium::MAX_BLOCK_BYTES);
		}
		Check(swept && search.Swept() && waves && most_held == 1 && held == 0,
			  "a sweep's waves fetched as spans over the pass (" + std::to_string(spans.size()) + " waves of " +
				  std::to_string(ranges) +
				  " ranges), each past its last range by the walk's reach, its hold released "
				  "before the next");
		Check(search.SampleCount() == Carried(groups),
			  "every group that names an extent kept (" + std::to_string(search.SampleCount()) + " of " +
				  std::to_string(Carried(groups)) + "): the ranges' joins lose none");
		const uint64_t reads = search.Reads();
		const uint64_t bytes = search.BytesRead();
		Check(Misses(search, groups, c.starts) == 0 && search.Reads() == reads && search.BytesRead() == bytes,
			  "then every carried extent found at its block and every absent one absent -- past the last group too -- "
			  "with no read");
		Check(search.CoveredShare(std::vector<ExtentId>()) == 1.0,
			  "every region read, those a block only crosses into too (regions of 40000 bytes)");
		const size_t before = spans.size();
		Check(search.Sweep(range, 3, fetch) && spans.size() == before, "a second sweep reads nothing");
	}
	{
		Bytes file(65536 * 8, 0);
		MemoryAccess plain("plain.bak", file.data(), file.size());
		PassSearch search(std::unique_ptr<PassMedium>(new FilePassMedium(plain, 0, 8)));
		Check(!search.Sweep(1, 1, PassSearch::SweepFetch()) && !search.Swept(),
			  "a family file's pass (positions that are groups) is not swept");
	}
	{
		// A resync lured into a planted chain: in the payload of the block the third range starts inside, four chained
		// headers of compressed blocks, the fourth's payload ending where the real next block starts -- a chain that
		// rejoins the real one, its blocks decoding to groups that name no extent. The walk before it never led there.
		Container planted = c;
		const uint64_t at = c.starts.front() + 2 * range;
		size_t b = 0;
		while (c.starts[b + 1] <= at) {
			b++;
		}
		uint64_t y = at;
		for (int i = 0; i < 4; i++) {
			const uint32_t length = i < 3 ? 100 : static_cast<uint32_t>(c.starts[b + 1] - y - 28);
			uint8_t *h = planted.file.data() + y;
			std::memset(h, 0, 28);
			h[0] = 0x21;
			h[1] = 65536 / 512;
			h[2] = length & 0xFF;
			h[3] = (length >> 8) & 0xFF;
			y += 28 + length;
		}
		Check(at > c.starts[b] + 28 + 1024 && y == c.starts[b + 1],
			  "(the planted chain lies in one block's payload and leads to the next block)");
		MemoryAccess planted_access("planted.bak", planted.file.data(), planted.file.size());
		const BlockDecoder zeros = [](const uint8_t *, size_t, uint8_t *out, size_t size) {
			std::memset(out, 0, size);
		};
		PassSearch search(std::unique_ptr<PassMedium>(new ContainerPassMedium(
			planted_access, planted.starts.front(), planted.pass_end, planted.chain_end, zeros)));
		std::string error;
		try {
			search.Sweep(range, 2, PassSearch::SweepFetch());
		} catch (OrderBroken &e) {
			error = e.what();
		}
		Check(error.find("did not lead to") != std::string::npos && !search.Swept(),
			  "a range whose resync settles on a planted chain breaks the order: " + error);
		bool fetched = false;
		const PassSearch::SweepFetch fetch = [&](const RandomAccess &,
												 const std::vector<std::pair<uint64_t, uint64_t>> &) {
			fetched = true;
			return std::shared_ptr<void>();
		};
		Check(search.SweepGivenUp() && !search.Sweep(range, 2, fetch) && !fetched,
			  "and its sweep is given up: not tried again");
	}
	{
		PassSearch search(MediumOver(access, c));
		search.SetRegionBytes(1 << 20);
		search.Prime(1 << 20, 1024);
		const uint64_t regions = (c.pass_end - 1) / (1 << 20) - c.starts.front() / (1 << 20) + 1;
		const double head = search.CoveredShare(std::vector<ExtentId>());
		Check(head > 0 && head <= 2.0 / static_cast<double>(regions),
			  "the head read: its regions only (" + std::to_string(head) + ")");
		std::vector<ExtentId> spread;
		std::vector<ExtentId> early;
		for (size_t g = 0; g < groups.size(); g++) {
			if (groups[g].file != 0) {
				if (g % 4 == 0) {
					spread.push_back(groups[g]);
				}
				if (g < 40) {
					early.push_back(groups[g]);
				}
			}
		}
		const double wide = search.CoveredShare(spread);
		const double narrow = search.CoveredShare(early);
		Check(wide > 0.9 && narrow < 0.5, "extents wanted over the whole pass cover more than half its regions (" +
											  std::to_string(wide) + "), those of its first tenth less (" +
											  std::to_string(narrow) + ")");
		const uint64_t unread_wide = search.RegionsUnread(spread);
		const uint64_t unread_narrow = search.RegionsUnread(early);
		const double read = search.CoveredShare(std::vector<ExtentId>()) * static_cast<double>(regions);
		Check(std::abs(read + static_cast<double>(unread_wide) - static_cast<double>(regions)) < 0.5 &&
				  unread_narrow <= 3,
			  "the regions not read that they lie in: " + std::to_string(unread_wide) + " of " +
				  std::to_string(regions) + " with those read (the head, the tail), " + std::to_string(unread_narrow) +
				  " for the first tenth");
		search.Sweep(range, 4, PassSearch::SweepFetch());
		Check(search.CoveredShare(std::vector<ExtentId>()) == 1.0, "swept, every region read");
	}
	{
		// PageIndex::SweepWanted, the automatic sweep's gate (the second review of #736): half the pass's regions
		// covered, and no more groups than its search keeps samples of (MIN_SAMPLES at least: no committed sample has
		// that many).
		IndexedPass pass;
		pass.search.reset(new PassSearch(MediumOver(access, c)));
		pass.search->SetRegionBytes(1 << 20);
		pass.search->Prime(1 << 20, 1024);
		pass.groups = groups.size();
		std::vector<ExtentId> spread;
		std::vector<ExtentId> early;
		for (size_t g = 0; g < groups.size(); g++) {
			if (groups[g].file != 0) {
				if (g % 4 == 0) {
					spread.push_back(groups[g]);
				}
				if (g < 40) {
					early.push_back(groups[g]);
				}
			}
		}
		Check(PageIndex::SweepWanted(pass, spread) && !PageIndex::SweepWanted(pass, early),
			  "SweepWanted: extents over the whole pass are wanted, those of its first tenth not");
		pass.groups = pass.search->MaxSamples() + 1;
		Check(!PageIndex::SweepWanted(pass, spread), "nor a pass of more groups than its samples, covered as it is");
		pass.groups = pass.search->MaxSamples();
		Check(PageIndex::SweepWanted(pass, spread), "as many as it keeps: wanted");
		// Spec 097 task 10 (5): a pass that carries every allocated extent (a full's pass 1 of one family) is wanted by
		// the count too -- the first tenth's extents, placed in a few regions, as many as half its groups --; one short
		// of half not, nor a pass that carries a share (a differential's, a stripe's family).
		pass.carries_all = true;
		pass.groups = 2 * early.size();
		const bool counted = PageIndex::SweepWanted(pass, early);
		pass.groups = 2 * early.size() + 1;
		const bool short_of_half = PageIndex::SweepWanted(pass, early);
		pass.carries_all = false;
		pass.groups = 2 * early.size();
		const bool a_share = PageIndex::SweepWanted(pass, early);
		Check(counted && !short_of_half && !a_share,
			  "SweepWanted: a pass that carries every allocated extent wanted where the extents are half its groups, "
			  "placed in few regions as they are; one short of half not, nor a pass that carries a share");
	}

	std::cout << "test_backup_sweep, through DuckDB" << std::endl;
	const std::string DIR = "test/data/backup/";
	DuckDB db(nullptr);
	db.LoadStaticExtension<MssqlExtension>();
	Connection con(db);
	auto &context = *con.context;
	{
		// A call's backup is swept where the opened-file cache keeps it: not opened anew under the setting.
		bool any = false;
		con.Query("SET mssql_backup_cache = false");
		con.Query("SET mssql_backup_sweep = true");
		auto anew = OpenBackupCatalog(context, {DIR + "full_xpress.bak"});
		const bool not_kept = !AllSwept(anew->pages->index, any) && any;
		con.Query("SET mssql_backup_cache = true");
		con.Query("SET mssql_backup_sweep = false");
		auto plain = OpenBackupCatalog(context, {DIR + "full_xpress.bak"});
		const bool none_swept = !AllSwept(plain->pages->index, any) && any;
		con.Query("SET mssql_backup_sweep = true");
		auto swept = OpenBackupCatalog(context, {DIR + "full_xpress.bak"});
		Check(not_kept && none_swept && swept->opened.backup.get() == plain->opened.backup.get() &&
				  AllSwept(swept->pages->index, any),
			  "mssql_backup_sweep: the kept opened backup's searched passes swept by the next call, not without it, "
			  "and not a backup opened anew each call");
		con.Query("SET mssql_backup_sweep = false");
	}
	{
		// The setting sweeps every searched pass a kept call's backup has: a stripe's families, a differential's full
		// and its own (the review of #736: mssql_backup_sweep.test compares their rows, this checks they were swept).
		con.Query("SET mssql_backup_cache = true");
		con.Query("SET mssql_backup_sweep = true");
		bool any = false;
		auto stripe = OpenBackupCatalog(context, {DIR + "stripe_zstd_1.bak", DIR + "stripe_zstd_2.bak"});
		const size_t stripe_searched = SearchedPasses(stripe->pages->index);
		const bool stripe_swept = AllSwept(stripe->pages->index, any) && stripe_searched > 1;
		auto diff = OpenBackupCatalog(context, {DIR + "blocksize/bs_full_4k.bak"}, true, CatalogScope(),
									  {DIR + "blocksize/bs_diff_64k.bak"});
		const PageIndex &overlay = diff->pages->index;
		const bool diff_swept = AllSwept(overlay, any);
		const bool full_swept = overlay.Base() && AllSwept(*overlay.Base(), any) && any;
		Check(stripe_swept && diff_swept && full_swept, "mssql_backup_sweep: a stripe's searched passes swept (" +
															std::to_string(stripe_searched) +
															"), a differential's full's and its own");
		con.Query("SET mssql_backup_sweep = false");
	}
	{
		// A compressed differential's pass 1 is searched, its extents its DCM set, and answers as its headers do: the
		// committed ones of each storage form, each extent of their files.
		size_t opened = 0, searched = 0, extents = 0, wrong = 0;
		std::string by_headers;
		for (const char *pair : {"blocksize/bs_full_4k blocksize/bs_diff_64k", "sparse/sparse_full sparse/sparse_diff",
								 "columnstore/columnstore_more_full columnstore/columnstore_more_diff",
								 "columnstore/columnstore_rebuild_full columnstore/columnstore_rebuild_diff",
								 "xml/xml_full xml/xml_diff", "variant/variant_full variant/variant_diff",
								 "adr/adr_full adr/adr_diff", "switch_in/switch_full switch_in/switch_diff",
								 "lob_changes/lob_changes_full lob_changes/lob_changes_diff",
								 "stripe_trunc/stripe_trunc_full stripe_trunc/stripe_trunc_diff", "full diff",
								 "adr_columnstore/adr_columnstore_full adr_columnstore/adr_columnstore_diff",
								 "in_memory/in_memory_full in_memory/in_memory_diff", "qat/qat_full qat/qat_diff",
								 "table_kinds/table_kinds_full table_kinds/table_kinds_diff",
								 "torn_page/torn_full torn_page/torn_diff", "moves/moves_full moves/moves_diff"}) {
			const std::string names(pair);
			const size_t space = names.find(' ');
			const std::string diff_name = names.substr(space + 1);
			auto diff = OpenBackupCatalog(context, {DIR + names.substr(0, space) + ".bak"}, true, CatalogScope(),
										  {DIR + diff_name + ".bak"});
			BindFiles bound(diff->Binding());
			const PageIndex &overlay = diff->pages->index;
			if (!diff->pages->streams[0].container) {
				continue;
			}
			opened++;
			if (SearchedPasses(overlay) == 1 && overlay.Pass(0).dcm) {
				searched++;
			} else {
				by_headers += " " + diff_name;
			}
			PageIndexOptions headers;
			headers.by_headers = true;
			const PageIndex mapped = BuildPageIndex(diff->pages->streams, headers);
			std::map<uint16_t, uint32_t> last;
			ForEachMappedPage(mapped, [&](uint16_t file, uint32_t page) { last[file] = std::max(last[file], page); });
			for (const auto &file : last) {
				for (uint32_t page = 0; page <= file.second + 64; page += 8) {
					PageLocation a, b;
					const bool got = overlay.LocateOwn(file.first, page, a);
					const bool want = mapped.LocateOwn(file.first, page, b);
					extents += want;
					wrong += got != want || (got && a.pass != b.pass);
				}
			}
		}
		Check(opened > 5 && searched == opened && extents > 100 && wrong == 0,
			  "compressed differentials (" + std::to_string(opened) + ") searched by their DCM (" +
				  std::to_string(searched) + "; not:" + by_headers + "), " + std::to_string(extents) +
				  " extents as their headers place them, " + std::to_string(wrong) + " wrong");
	}
	{
		// The set at odds with what the pass carries: the decoder's DCM page changed. A bit dropped is one group too
		// many, a bit moved one that a search does not find where it is read: the headers decide, and find every
		// extent.
		auto diff = OpenBackupCatalog(context, {DIR + "lob_changes/lob_changes_full.bak"}, true, CatalogScope(),
									  {DIR + "lob_changes/lob_changes_diff.bak"});
		BindFiles bound(diff->Binding());
		const FamilyStream &family = diff->pages->streams[0];
		PageIndexOptions options;
		options.trust_layout = true;
		options.data_files = {1};
		const PageIndex right = BuildPageIndex({family}, options);
		// An extent the differential carries, with no allocation page, and one it does not.
		std::vector<uint32_t> carried;
		uint32_t absent = 0;
		PageLocation at;
		for (uint32_t e = 16; e < 200; e++) {
			if (right.LocateOwn(1, e * 8, at)) {
				if (at.pass == 0) {
					carried.push_back(e);
				}
			} else if (!absent) {
				absent = e;
			}
		}
		// With no later pass, whose DCM (the whole one, read through the container's stream) puts the set right.
		MtfLayout first_only = *family.layout;
		bool met = false;
		first_only.blocks.erase(std::remove_if(first_only.blocks.begin(), first_only.blocks.end(),
											   [&met](const MtfBlock &block) {
												   const bool later = met && block.type == "MSDA";
												   met = met || block.type == "MSDA";
												   return later;
											   }),
								first_only.blocks.end());
		auto with_bits = [&](const std::vector<uint32_t> &flipped, bool later_passes, bool &set_kept, size_t &missed,
							 uint32_t unit = 6, uint8_t type = 16) {
			ContainerFamily container = *family.container;
			const auto decoder = container.decoder;
			container.decoder = [decoder, flipped, unit, type](const uint8_t *in, size_t n, uint8_t *out, size_t m) {
				decoder(in, n, out, m);
				if (m == 65536 && out[unit * 8192] == 1 && out[unit * 8192 + 1] == type) {
					for (uint32_t e : flipped) {
						out[unit * 8192 + 194 + e / 8] ^= static_cast<uint8_t>(1 << (e % 8));
					}
				}
			};
			FamilyStream changed = family;
			changed.container = &container;
			changed.layout = later_passes ? family.layout : &first_only;
			const PageIndex index = BuildPageIndex({changed}, options);
			set_kept = index.PassCount() > 0 && index.Pass(0).dcm != nullptr;
			missed = 0;
			for (uint32_t e : carried) {
				missed += !index.LocateOwn(1, e * 8, at);
			}
		};
		bool kept = true, kept_moved = true, kept_same = false, kept_later = false;
		size_t missed = 1, missed_moved = 1, missed_same = 1, missed_later = 1;
		if (carried.size() > 2 && absent) {
			with_bits({}, false, kept_same, missed_same);
			with_bits({carried[1]}, false, kept, missed);
			with_bits({carried[1]}, true, kept_later, missed_later);
			with_bits({carried[1], absent}, false, kept_moved, missed_moved);
		}
		Check(right.Pass(0).dcm && kept_same && missed_same == 0 && !kept && missed == 0,
			  "a DCM with a bit dropped: as many groups as the set no more, mapped by its headers, every extent found");
		Check(!kept_moved && missed_moved == 0,
			  "a bit moved, the count kept: a block read names an extent the set lacks, its headers again");
		Check(kept_later && missed_later == 0, "the same bit, the later pass's DCM marking it: put in the set, kept");
		// An extent marked, carried, and free in the GAM's copy: freed as the backup started.
		bool kept_freed = false;
		size_t missed_freed = 1;
		if (carried.size() > 2) {
			with_bits({carried[1]}, false, kept_freed, missed_freed, 2, 8);
		}
		Check(kept_freed && missed_freed == 0,
			  "an extent the DCM marks and the GAM says is free, carried: asked for where the count disagrees, put in");
	}
	{
		// The set at odds with the pass, and no read of the open meets it (its group says it is the extent beside,
		// until the open is done): the sweep, which reads every group and raises nothing here, does, and the searches
		// after it give the set up (review of #947).
		auto diff = OpenBackupCatalog(context, {DIR + "lob_changes/lob_changes_full.bak"}, true, CatalogScope(),
									  {DIR + "lob_changes/lob_changes_diff.bak"});
		BindFiles bound(diff->Binding());
		FamilyStream family = diff->pages->streams[0];
		// With no later pass, whose DCM (the whole one, read through the container's stream) would put the set right.
		MtfLayout first_only = *family.layout;
		bool met = false;
		first_only.blocks.erase(std::remove_if(first_only.blocks.begin(), first_only.blocks.end(),
											   [&met](const MtfBlock &block) {
												   const bool later = met && block.type == "MSDA";
												   met = met || block.type == "MSDA";
												   return later;
											   }),
								first_only.blocks.end());
		family.layout = &first_only;
		PageIndexOptions options;
		options.trust_layout = true;
		options.data_files = {1};
		const PageIndex right = BuildPageIndex({family}, options);
		PageLocation at;
		size_t kept = 0, hidden = 0, found = 0;
		for (uint32_t moved = 16; moved < 200; moved++) {
			if (!right.LocateOwn(1, moved * 8, at) || at.pass != 0 || right.LocateOwn(1, (moved + 1) * 8, at)) {
				continue;
			}
			bool opening = true;
			// Its group's pages, or those a probe decodes, as the extent beside's.
			auto beside = [moved, &opening](uint8_t *out, size_t m) {
				for (uint32_t k = 0; k < 8 && opening && k * 8192 + 36 <= m; k++) {
					uint8_t *page = out + k * 8192;
					if (page[0] == 1 && Load<uint32_t>(page + 32) == moved * 8 + k) {
						Store<uint32_t>((moved + 1) * 8 + k, page + 32);
					}
				}
			};
			ContainerFamily container = *family.container;
			const auto prefix = container.prefix_decoder;
			container.prefix_decoder = [prefix, beside](const uint8_t *in, size_t n, uint8_t *out, size_t m) {
				prefix(in, n, out, m);
				beside(out, m);
			};
			const auto decoder = container.decoder;
			container.decoder = [decoder, moved, beside](const uint8_t *in, size_t n, uint8_t *out, size_t m) {
				decoder(in, n, out, m);
				beside(out, m);
				if (m != 65536) {
					return;
				}
				if (out[6 * 8192] == 1 && out[6 * 8192 + 1] == 16) {
					for (uint32_t e : {moved, moved + 1}) {
						out[6 * 8192 + 194 + e / 8] ^= static_cast<uint8_t>(1 << (e % 8));
					}
				}
				if (out[2 * 8192] == 1 && out[2 * 8192 + 1] == 8) {	 // in use, or the set leaves it out
					out[2 * 8192 + 194 + (moved + 1) / 8] &= static_cast<uint8_t>(~(1 << ((moved + 1) % 8)));
				}
			};
			FamilyStream changed = family;
			changed.container = &container;
			const PageIndex index = BuildPageIndex({changed}, options);
			opening = false;
			if (!index.Pass(0).dcm || !index.Pass(0).Searched()) {
				continue;
			}
			kept++;
			hidden += !index.LocateOwn(1, moved * 8, at);
			try {
				index.Pass(0).search->Sweep(1 << 20, 2, PassSearch::SweepFetch());
			} catch (OrderBroken &) {
				// As the sweeping statement leaves it.
			}
			found += index.LocateOwn(1, moved * 8, at) && !index.Pass(0).Searched();
		}
		Check(kept > 0 && hidden == kept && found == kept,
			  "a wrong set that only a sweep meets (" + std::to_string(kept) + " extents): given up, " +
				  std::to_string(found) + " found from then on, " + std::to_string(hidden) + " hidden before");
	}
	{
		// Spec 097 task 10 (5): a full's pass 1 of one family carries every allocated extent -- SweepWanted counts the
		// extents wanted against its groups --; a stripe's families do not; a differential's full's does.
		con.Query("SET mssql_backup_cache = false");
		auto all_carry = [](const PageIndex &index, bool want, bool &any) {
			bool all = true;
			any = false;
			for (size_t i = 0; i < index.PassCount(); i++) {
				const IndexedPass &pass = index.Pass(i);
				if (pass.Searched() && pass.by_block) {
					any = true;
					all = all && pass.carries_all == want;
				}
			}
			return all;
		};
		bool any_single = false;
		bool any_stripe = false;
		bool any_full = false;
		auto single = OpenBackupCatalog(context, {DIR + "full_xpress.bak"});
		auto stripe = OpenBackupCatalog(context, {DIR + "stripe_zstd_1.bak", DIR + "stripe_zstd_2.bak"});
		auto diff = OpenBackupCatalog(context, {DIR + "blocksize/bs_full_4k.bak"}, true, CatalogScope(),
									  {DIR + "blocksize/bs_diff_64k.bak"});
		const PageIndex &overlay = diff->pages->index;
		const bool single_carries = all_carry(single->pages->index, true, any_single) && any_single;
		const bool stripe_not = all_carry(stripe->pages->index, false, any_stripe) && any_stripe;
		const bool full_carries = overlay.Base() && all_carry(*overlay.Base(), true, any_full) && any_full;
		Check(single_carries && stripe_not && full_carries,
			  "a full's searched pass 1 of one family carries every allocated extent, a stripe's families do not, a "
			  "differential's full's does");
		con.Query("SET mssql_backup_cache = true");
	}
	{
		// Spec 097 task 10 (5): a sweep asked under a stop already set (a scan's, its scan ended) stops at its first
		// wave: nothing swept, the pass neither swept nor given up; asked again with no stop, it sweeps the pass.
		con.Query("SET mssql_backup_cache = false");
		auto opened = OpenBackupCatalog(context, {DIR + "full_zstd.bak"});
		const PageIndex &index = opened->pages->index;
		bool any = false;
		bool stopped = true;
		std::atomic<bool> stop{true};
		{
			BindFiles bound(opened->Binding());
			SweepStopScope scope(&stop);
			stopped = !SweepSearchedPasses(context, index);
		}
		bool untouched = true;
		for (size_t i = 0; i < index.PassCount(); i++) {
			const IndexedPass &pass = index.Pass(i);
			if (pass.Searched() && pass.by_block) {
				any = true;
				untouched = untouched && !pass.search->Swept() && !pass.search->SweepGivenUp();
			}
		}
		bool again = false;
		{
			BindFiles bound(opened->Binding());
			again = SweepSearchedPasses(context, index);
		}
		bool all = false;
		Check(any && stopped && untouched && again && AllSwept(index, all) && all,
			  "a sweep under a stop set sweeps nothing, the pass neither swept nor given up; asked again, it sweeps");
		con.Query("SET mssql_backup_cache = true");
	}
	{
		// Opened anew (the review of #736): with the cache on it would be the backup the setting swept above.
		con.Query("SET mssql_backup_cache = false");
		auto attached = con.Query("ATTACH '" + DIR + "full_xpress.bak' AS sw (TYPE mssql_backup, sweep 'yes')");
		auto found = FindAttachedBackup(context, "sw");
		bool any = false;
		Check(!attached->HasError() && found && AllSwept(found->backup->Pages().index, any) && any,
			  "an ATTACH's sweep option sweeps the attached backup (the setting off)");
		auto rows =
			con.Query("SELECT count(*) FROM (SELECT table_name FROM duckdb_tables() WHERE database_name = 'sw')");
		auto chunk = rows->HasError() ? nullptr : rows->Fetch();
		Check(chunk && chunk->size() == 1 && chunk->GetValue(0, 0).GetValue<int64_t>() > 0, "and its tables list");
		con.Query("DETACH sw");
		con.Query("SET mssql_backup_cache = true");
	}
	{
		// The automatic sweep: asked where warm-ups pay (forced here: a local file's reads are kept, read side by
		// side), at the open by the warm-up's extents, at a later statement by what was read -- a pass of one cache
		// block, so any read covers it. The sweeper counts and declines.
		con.Query("SET mssql_backup_cache = true");
		SetWarmUpGate(&AlwaysPays);
		SetPassSweeper(&CountingSweeper);
		auto first = OpenBackupCatalog(context, {DIR + "full_zstd.bak"});
		const int at_open = sweeps_asked.load();
		auto second = OpenBackupCatalog(context, {DIR + "full_zstd.bak"});
		const int before = sweeps_asked.load();
		{
			BindFiles bound(second->Binding());
			second->opened.backup->EnsureTables(context);
		}
		const int later = sweeps_asked.load() - before;
		Check(at_open >= 1 && later == 1 && first->opened.backup.get() == second->opened.backup.get(),
			  "the automatic sweep asked at the open (" + std::to_string(at_open) +
				  "x, the warm-ups' extents) and by a statement opening it built (" + std::to_string(later) + "x)");
		// The extension's own sweeper never sweeps a local file by itself, every block of it covered as it is.
		SetPassSweeper(&SweepWherePays);
		con.Query("SET mssql_backup_cache = false");
		bool any = false;
		auto local = OpenBackupCatalog(context, {DIR + "full_zstd.bak"});
		Check(!AllSwept(local->pages->index, any) && any, "the automatic sweep leaves a local file alone");
		SetWarmUpGate(&StatementWarmUpsPay);
	}
	std::cout << (failures ? "FAILED: " + std::to_string(failures) : std::string("all passed")) << std::endl;
	return failures ? 1 : 0;
}
