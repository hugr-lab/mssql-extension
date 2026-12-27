// Spec 085 task 7a: PassMap / PageIndex over synthetic data passes.
//
// A pass is built unit by unit (page headers: version 1, m_type, m_pageId @32, m_fileId @36; zero
// units; pads of m_type 101), as E12 found them. Checked: an ascending pass with pad groups only at
// its end is ranked and finds every extent's group; an empty group inside, or a descending order,
// gives runs that find the same; the later pass wins (D4); a page no pass carries is not found;
// refused: two extents in one group, a page off its position, an extent carried twice, a pass that
// is not whole groups. Locally the index is checked on all 110 experiment backups: every page of
// every pass is located at its latest copy.

#include <algorithm>
#include <cstring>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_mtf.hpp"
#include "backup/backup_page_index.hpp"
#include "backup/backup_pass_search.hpp"
#include "mtf_builder.hpp"

using namespace duckdb::mssql::backup;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

template <class F>
std::string ErrorOf(F f) {
	try {
		f();
	} catch (FormatError &e) {
		return e.what();
	}
	return "";
}

using Bytes = std::vector<uint8_t>;

//! A unit: kind 'p' a page (file, page), 'z' a zero unit, 'P' a pad.
struct Unit {
	char kind;
	uint16_t file;
	uint32_t page;
	const Bytes *body = nullptr;  // the page's bytes after its header fields (a file header, a GAM)
};

Bytes Pass(const std::vector<Unit> &units) {
	Bytes b(2, 0);	// the lead-in
	for (const auto &u : units) {
		Bytes page(8192, 0);
		if (u.kind == 'p' || u.kind == 'P' || u.kind == 'v' || u.kind == 'x') {
			// 'v': a version-0 unit carrying a page id (a page caught while formatted); 'x': version 2.
			page[0] = u.kind == 'v' ? 0 : (u.kind == 'x' ? 2 : 1);
			page[1] = u.kind == 'P' ? 101 : (u.kind == 'p' ? 1 : 0);
			for (int i = 0; i < 4; i++) {
				page[32 + i] = (u.page >> (8 * i)) & 0xFF;
			}
			page[36] = u.file & 0xFF;
			page[37] = u.file >> 8;
			if (u.body) {
				for (size_t i = 0; i < u.body->size(); i++) {
					if ((*u.body)[i]) {
						page[i] = (*u.body)[i];
					}
				}
			}
		}
		b.insert(b.end(), page.begin(), page.end());
	}
	return b;
}

//! The 8 units of extent `extent` of `file`, with `missing` positions as zero units.
void AddExtent(std::vector<Unit> &units, uint16_t file, uint32_t extent, unsigned missing = 0) {
	for (uint32_t k = 0; k < 8; k++) {
		units.push_back((missing >> k) & 1 ? Unit{'z', 0, 0} : Unit{'p', file, extent * 8 + k});
	}
}
void AddEmpty(std::vector<Unit> &units, char kind) {
	for (int k = 0; k < 8; k++) {
		units.push_back(Unit{kind, 0, 0});
	}
}

//! A file header page body: slot 0 at 96, its record's variable columns 2 / 4 the file id and Size.
Bytes FileHeader(uint16_t file, uint32_t size) {
	Bytes b(8192, 0);
	b[1] = 15;	// m_type: a file header page
	b[8190] = 96;
	const Bytes record = mtf_builder::FileHeaderRecordBytes(file, size);
	std::memcpy(&b[96], record.data(), record.size());
	return b;
}

//! Spec 097 task 10: a side-by-side runner that runs its jobs one after another, keeping each run's size and, where a
//! pass is watched, the reads each run made of each group, in order (`run_log`). `runs_at_marker`: the runs done when
//! the pass first read `marker_group` outside a run (item 4: the chain's first later GAM, after the warm-up's runs).
std::vector<size_t> counted_runs;
const std::map<uint64_t, int> *watched_reads = nullptr;
std::vector<std::map<uint64_t, int>> run_log;
bool in_run = false;
uint64_t marker_group = UINT64_MAX;
size_t runs_at_marker = SIZE_MAX;
uint64_t second_marker_group = UINT64_MAX;	// and the runs done when it first read this one outside a run
size_t runs_at_second_marker = SIZE_MAX;
void CountingRunner(std::vector<std::function<void()>> &jobs) {
	counted_runs.push_back(jobs.size());
	const std::map<uint64_t, int> before = watched_reads ? *watched_reads : std::map<uint64_t, int>();
	in_run = true;
	for (auto &job : jobs) {
		job();
	}
	in_run = false;
	run_log.emplace_back();
	if (watched_reads) {
		for (const auto &g : *watched_reads) {
			auto was = before.find(g.first);
			const int n = g.second - (was == before.end() ? 0 : was->second);
			if (n > 0) {
				run_log.back()[g.first] += n;
			}
		}
	}
}

//! A GAM page body: bit e set (free) for every extent not in `allocated`.
Bytes Gam(const std::vector<uint32_t> &allocated) {
	Bytes b(8192, 0);
	b[1] = 8;  // m_type: a GAM page
	for (size_t i = 194; i < 194 + 7988; i++) {
		b[i] = 0xFF;
	}
	for (uint32_t e : allocated) {
		b[194 + e / 8] &= static_cast<uint8_t>(~(1u << (e % 8)));
	}
	return b;
}

//! A DCM page body: bit e set (changed since the differential base) for every extent in `changed`.
Bytes Dcm(const std::vector<uint32_t> &changed) {
	Bytes b(8192, 0);
	b[1] = 16;	// m_type: a DCM page
	for (uint32_t e : changed) {
		b[194 + e / 8] |= static_cast<uint8_t>(1u << (e % 8));
	}
	return b;
}

//! `page` as TORN_PAGE_DETECTION writes it: the low two bits of the last byte of each sector but the first replaced by
//! `pattern` (1 or 2), the ones they were kept @60.
Bytes Torn(Bytes page, uint32_t pattern) {
	uint32_t kept = pattern;
	for (size_t sector = 1; sector < 16; sector++) {
		uint8_t &last = page[sector * 512 + 511];
		kept |= static_cast<uint32_t>(last & 3) << (2 * sector);
		last = static_cast<uint8_t>((last & 0xFC) | pattern);
	}
	page[5] |= 0x01;
	for (size_t i = 0; i < 4; i++) {
		page[60 + i] = static_cast<uint8_t>(kept >> (8 * i));
	}
	return page;
}

//! Extent 0 of `file`, its page 0 a file header and its page 2 a GAM.
void AddFirstExtent(std::vector<Unit> &units, uint16_t file, const Bytes *header, const Bytes *gam) {
	for (uint32_t k = 0; k < 8; k++) {
		Unit u{'p', file, k};
		u.body = k == 0 ? header : (k == 2 ? gam : nullptr);
		units.push_back(u);
	}
}

//! A data pass computed on the fly: its groups' extents in order, then pad groups; pages carry
//! their ids, and the bodies given for (file, page). A pass of any size costs nothing to hold.
class ComputedPass : public RandomAccess {
public:
	std::vector<ExtentId> groups;
	size_t pad_groups = 0;
	std::vector<std::pair<std::pair<uint16_t, uint32_t>, const Bytes *>> bodies;
	uint64_t throw_past = UINT64_MAX;  // a read past this offset fails
	std::string name = "computed.bak";
	mutable std::map<uint64_t, int> group_reads;  // the reads that touched each group (spec 097 task 10)
	uint64_t fail_in_warm_up = UINT64_MAX;		  // a read of it in a run before the marker: an I/O error (task 10)

	uint64_t Size() const override {
		return 2 + (groups.size() + pad_groups) * 8 * 8192ull;
	}
	const std::string &Name() const override {
		return name;
	}
	void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override {
		if (offset + count > throw_past) {
			throw FormatError("computed pass: a read past the test's limit");
		}
		if (count > 0 && offset + count > 2) {
			const uint64_t from = offset < 2 ? 0 : (offset - 2) / (8 * 8192ull);
			const uint64_t to = (offset + count - 1 - 2) / (8 * 8192ull);
			for (uint64_t g = from; g <= to; g++) {
				group_reads[g]++;
				if (!in_run && g == marker_group && runs_at_marker == SIZE_MAX) {
					runs_at_marker = counted_runs.size();
				}
				if (!in_run && g == second_marker_group && runs_at_second_marker == SIZE_MAX) {
					runs_at_second_marker = counted_runs.size();
				}
				if (in_run && runs_at_marker == SIZE_MAX && g == fail_in_warm_up) {
					throw std::runtime_error("computed pass: an I/O error in the warm-up");
				}
			}
		}
		for (size_t i = 0; i < count;) {
			const uint64_t at = offset + i;
			if (at < 2) {
				dest[i++] = 0;
				continue;
			}
			const uint64_t unit = (at - 2) / 8192;
			const size_t within = static_cast<size_t>((at - 2) % 8192);
			const size_t n = std::min(count - i, static_cast<size_t>(8192 - within));
			Bytes page = Unit(unit);
			std::memcpy(dest + i, page.data() + within, n);
			i += n;
		}
	}

private:
	Bytes Unit(uint64_t unit) const {
		Bytes page(8192, 0);
		const uint64_t g = unit / 8;
		page[0] = 1;
		if (g >= groups.size()) {
			page[1] = 101;	// a pad
			return page;
		}
		const ExtentId e = groups[g];
		const uint32_t id = e.extent * 8 + static_cast<uint32_t>(unit % 8);
		page[1] = 1;
		for (int i = 0; i < 4; i++) {
			page[32 + i] = (id >> (8 * i)) & 0xFF;
		}
		page[36] = e.file & 0xFF;
		page[37] = e.file >> 8;
		for (const auto &b : bodies) {
			if (b.first.first == e.file && b.first.second == id) {
				for (size_t i = 0; i < b.second->size(); i++) {
					if ((*b.second)[i]) {
						page[i] = (*b.second)[i];
					}
				}
			}
		}
		return page;
	}
};

//! Spec 097 task 10: CountingRunner over `pass` while it lives, the runs before the pass first reads `marker` outside a
//! run kept apart; the runner and the watch undone however the block is left.
struct CountedRuns {
	CountedRuns(const ComputedPass &pass, uint64_t marker) {
		counted_runs.clear();
		run_log.clear();
		watched_reads = &pass.group_reads;
		marker_group = marker;
		runs_at_marker = SIZE_MAX;
		second_marker_group = UINT64_MAX;
		runs_at_second_marker = SIZE_MAX;
		SetSideBySideRunner(&CountingRunner);
	}
	~CountedRuns() {
		SetSideBySideRunner(nullptr);
		watched_reads = nullptr;
		marker_group = UINT64_MAX;
		second_marker_group = UINT64_MAX;
		in_run = false;
	}
};

//! Two passes in one stream, as a family's file holds them (a read does not cross from one to the other).
class TwoPasses : public RandomAccess {
public:
	TwoPasses(const ComputedPass &a, const ComputedPass &b) : a_(a), b_(b) {}
	uint64_t Size() const override {
		return a_.Size() + b_.Size();
	}
	const std::string &Name() const override {
		return name_;
	}
	void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override {
		if (offset >= a_.Size()) {
			b_.ReadAt(offset - a_.Size(), dest, count);
		} else {
			a_.ReadAt(offset, dest, count);
		}
	}

private:
	const ComputedPass &a_;
	const ComputedPass &b_;
	std::string name_ = "two.bak";
};

}  // namespace

int main() {
	std::cout << "PassMap / PageIndex (spec 085 task 7a)" << std::endl;

	std::vector<Unit> ascending;
	const uint32_t extents[] = {0, 1, 2, 5, 6, 900, 1011};
	for (uint32_t e : extents) {
		AddExtent(ascending, 1, e, e == 5 ? 0x0F : 0);	// extent 5 half allocated: zero units in place
	}
	AddExtent(ascending, 3, 0);
	AddExtent(ascending, 3, 7);
	AddEmpty(ascending, 'P');
	AddEmpty(ascending, 'P');
	auto bytes = Pass(ascending);
	MemoryAccess file("pass.bak", bytes.data(), bytes.size());
	auto map = BuildPassMap(file, 0, bytes.size(), 0);
	Check(map.Ranked() && map.ExtentCount() == 9 && map.GroupCount() == 11,
		  "an ascending pass with trailing pad groups is ranked");
	bool all = true;
	uint64_t g = 0;
	for (size_t i = 0; i < 7; i++) {
		ExtentId e;
		e.file = 1;
		e.extent = extents[i];
		all = all && map.Find(e, g) && g == i;
	}
	ExtentId f3;
	f3.file = 3;
	f3.extent = 7;
	all = all && map.Find(f3, g) && g == 8;
	ExtentId f3_first;
	f3_first.file = 3;
	f3_first.extent = 0;
	all = all && map.Find(f3_first, g) && g == 7;
	ExtentId absent;
	absent.file = 1;
	absent.extent = 3;
	ExtentId other_file;
	other_file.file = 2;
	other_file.extent = 0;
	Check(all && !map.Find(absent, g) && !map.Find(other_file, g),
		  "each extent's group is its rank; an extent the pass lacks is not found");

	{
		std::vector<Unit> units;
		AddExtent(units, 1, 0);
		AddEmpty(units, 'z');
		AddExtent(units, 1, 4);
		auto b = Pass(units);
		MemoryAccess f("gap.bak", b.data(), b.size());
		auto m = BuildPassMap(f, 0, b.size(), 1);
		ExtentId e;
		e.file = 1;
		e.extent = 4;
		Check(!m.Ranked() && m.Find(e, g) && g == 2, "an empty group inside the pass: runs, and the group is right");
	}
	{
		std::vector<Unit> units;
		AddExtent(units, 1, 9);
		AddExtent(units, 1, 10);
		AddExtent(units, 1, 2);
		auto b = Pass(units);
		MemoryAccess f("desc.bak", b.data(), b.size());
		auto m = BuildPassMap(f, 0, b.size(), 1);
		ExtentId e2;
		e2.file = 1;
		e2.extent = 2;
		ExtentId e10;
		e10.file = 1;
		e10.extent = 10;
		uint64_t g2 = 0;
		uint64_t g10 = 0;
		Check(!m.Ranked() && m.Find(e2, g2) && g2 == 2 && m.Find(e10, g10) && g10 == 1,
			  "a pass out of order (a busy backup's second pass): runs");
	}

	// The later pass wins: pass 2 holds extent 1:1 again.
	{
		std::vector<Unit> pass2_units;
		AddExtent(pass2_units, 1, 1);
		auto p1 = Pass(ascending);
		auto p2 = Pass(pass2_units);
		Bytes stream = p1;
		stream.insert(stream.end(), p2.begin(), p2.end());
		MemoryAccess f("two_passes.bak", stream.data(), stream.size());
		MtfLayout layout;
		for (int pass = 0; pass < 2; pass++) {
			MtfBlock block;
			block.type = "MSDA";
			MtfStream data;
			data.id = "MQDA";
			data.data_offset = pass == 0 ? 0 : p1.size();
			data.length = pass == 0 ? p1.size() : p2.size();
			block.streams.push_back(data);
			MtfStream end;
			end.id = "MQDA";
			block.streams.push_back(end);
			layout.blocks.push_back(block);
		}
		auto index = BuildPageIndex(f, layout);
		PageLocation at;
		const bool p2_page = index.Locate(1, 13, at) && at.pass == 1 && at.offset == p1.size() + 2 + 5 * 8192;
		const bool p1_page = index.Locate(1, 900 * 8 + 3, at) && at.pass == 0 && at.offset == 2 + (5 * 8 + 3) * 8192;
		Check(index.PassCount() == 2 && p2_page && p1_page && !index.Locate(1, 3 * 8, at),
			  "the later pass wins; an earlier pass serves the rest; a page in no pass is not found");
		Check(index.MemoryBytes() < 4096, "the index of a small backup is a few KB");
	}

	{
		std::vector<Unit> units;
		AddExtent(units, 1, 0);
		units[3] = Unit{'p', 1, 8 + 3};
		auto b = Pass(units);
		MemoryAccess f("mixed.bak", b.data(), b.size());
		Check(ErrorOf([&]() { BuildPassMap(f, 0, b.size(), 0); }).find("two extents") != std::string::npos,
			  "a group holding pages of two extents is refused");
		units[3] = Unit{'p', 1, 4};
		auto c = Pass(units);
		MemoryAccess h("position.bak", c.data(), c.size());
		Check(ErrorOf([&]() { BuildPassMap(h, 0, c.size(), 0); }).find("at position 3") != std::string::npos,
			  "a page off its position in the group is refused");
	}
	{
		std::vector<Unit> units;
		AddExtent(units, 1, 4);
		AddExtent(units, 1, 2);
		AddExtent(units, 1, 4);
		auto b = Pass(units);
		MemoryAccess f("twice.bak", b.data(), b.size());
		Check(ErrorOf([&]() { BuildPassMap(f, 0, b.size(), 0); }).find("twice") != std::string::npos,
			  "a pass carrying an extent twice is refused");
	}
	{
		auto b = Pass(std::vector<Unit>(5, Unit{'z', 0, 0}));
		MemoryAccess f("partial.bak", b.data(), b.size());
		Check(ErrorOf([&]() { BuildPassMap(f, 0, b.size(), 0); }).find("whole 8-unit") != std::string::npos,
			  "a pass that is not whole 8-unit groups is refused");
		Bytes odd(2 + 8192 + 100, 0);
		MemoryAccess o("odd.bak", odd.data(), odd.size());
		Check(ErrorOf([&]() { BuildPassMap(o, 0, odd.size(), 0); }).find("whole 8 KB units") != std::string::npos,
			  "a data stream that is not whole units is refused");
	}
	{
		// Runs: an extent just past a run, between runs, in a file the pass lacks.
		std::vector<Unit> units;
		AddExtent(units, 1, 20);
		AddExtent(units, 1, 21);
		AddExtent(units, 1, 5);
		AddExtent(units, 2, 1);
		auto b = Pass(units);
		MemoryAccess f("edges.bak", b.data(), b.size());
		auto m = BuildPassMap(f, 0, b.size(), 1);
		ExtentId past;
		past.file = 1;
		past.extent = 22;
		ExtentId between;
		between.file = 1;
		between.extent = 10;
		ExtentId lacking;
		lacking.file = 4;
		lacking.extent = 1;
		ExtentId second;
		second.file = 2;
		second.extent = 1;
		Check(!m.Ranked() && !m.Find(past, g) && !m.Find(between, g) && !m.Find(lacking, g) && m.Find(second, g) &&
				  g == 3,
			  "runs: past a run's end, between runs and in a missing file nothing is found");
	}
	{
		// A sparse pass: one extent near the end of a large file. A bitmap would be 32 MB for one bit.
		std::vector<Unit> units;
		AddExtent(units, 1, 1u << 28);
		auto b = Pass(units);
		MemoryAccess f("sparse.bak", b.data(), b.size());
		auto m = BuildPassMap(f, 0, b.size(), 1);
		ExtentId e;
		e.file = 1;
		e.extent = 1u << 28;
		Check(!m.Ranked() && m.MemoryBytes() < 1024 && m.Find(e, g) && g == 0,
			  "a sparse pass is kept as runs, not a bitmap sized by its highest extent");
	}
	{
		// Crafted: a new file with a huge extent in every group, ascending.
		std::vector<Unit> units;
		for (uint16_t file = 1; file <= 200; file++) {
			AddExtent(units, file, 1u << 24);
		}
		auto b = Pass(units);
		MemoryAccess f("crafted.bak", b.data(), b.size());
		auto m = BuildPassMap(f, 0, b.size(), 1);
		ExtentId e;
		e.file = 150;
		e.extent = 1u << 24;
		Check(!m.Ranked() && m.MemoryBytes() < 64 * 1024 && m.Find(e, g) && g == 149,
			  "a pass that would grow the bitmaps past their budget turns into runs (" +
				  std::to_string(m.MemoryBytes()) + " bytes)");
	}
	{
		std::vector<Unit> units;
		AddExtent(units, 1, 3);
		units[2] = Unit{'v', 1, 3 * 8 + 2};
		auto b = Pass(units);
		MemoryAccess f("formatted.bak", b.data(), b.size());
		auto m = BuildPassMap(f, 0, b.size(), 0);
		Check(m.ExtentCount() == 1, "a version-0 unit carrying a page id is that page's copy, in its extent's group");
		units[2] = Unit{'x', 1, 3 * 8 + 2};
		auto c = Pass(units);
		MemoryAccess h("v2.bak", c.data(), c.size());
		Check(ErrorOf([&]() { BuildPassMap(h, 0, c.size(), 0); }).find("header version 2") != std::string::npos,
			  "a unit of an unknown header version is refused");
	}
	{
		auto p = Pass(ascending);
		MemoryAccess f("layout.bak", p.data(), p.size());
		auto make_block = [&](bool encrypted, int data_streams) {
			MtfBlock block;
			block.type = "MSDA";
			for (int i = 0; i < data_streams; i++) {
				MtfStream data;
				data.id = "MQDA";
				data.data_offset = 0;
				data.length = p.size();
				data.encryption = encrypted ? 1 : 0;
				block.streams.push_back(data);
			}
			return block;
		};
		// Spec 101 E16: a pass in several data streams, a differential's of a database with a file added since its
		// base.
		MtfLayout two_streams;
		two_streams.blocks.push_back(make_block(false, 2));
		const PageIndex twice = BuildPageIndex(f, two_streams);
		Check(twice.PassCount() == 2 && !twice.Pass(0).Searched() && !twice.Pass(1).Searched() &&
				  twice.Pass(0).number == twice.Pass(1).number,
			  "an MSDA block with two data streams is one pass in two runs, mapped by its headers");
		PageLocation at;
		Check(ErrorOf([&]() { twice.Locate(ascending[0].file, ascending[0].page, at); }).find("two data streams") !=
				  std::string::npos,
			  "an extent in two data streams of one pass is refused");
		{
			// Its extents nearly in order, one after its place in the next stream, the last padded with zero groups.
			std::vector<Unit> head, tail;
			AddExtent(head, 1, 0);
			AddExtent(head, 1, 2);
			AddExtent(tail, 1, 5);
			AddExtent(tail, 1, 1);
			AddEmpty(tail, 'z');
			Bytes both = Pass(head);
			const size_t second = both.size();
			const Bytes rest = Pass(tail);
			both.insert(both.end(), rest.begin(), rest.end());
			MtfBlock block;
			block.type = "MSDA";
			for (int i = 0; i < 2; i++) {
				MtfStream data;
				data.id = "MQDA";
				data.data_offset = i == 0 ? 0 : second;
				data.length = i == 0 ? second : rest.size();
				block.streams.push_back(data);
			}
			MtfLayout split;
			split.blocks.push_back(block);
			MemoryAccess file("split.bak", both.data(), both.size());
			const PageIndex index = BuildPageIndex(file, split);
			for (uint32_t extent : {0u, 1u, 2u, 5u}) {
				Bytes page;
				Check(index.ReadPage(1, extent * 8 + 3, page, true) && page[32] == extent * 8 + 3,
					  "a page of a pass in two data streams, extent " + std::to_string(extent));
			}
			Check(!index.Locate(1, 3 * 8, at, true), "an extent in neither stream is in no pass");
		}
		MtfLayout encrypted;
		encrypted.blocks.push_back(make_block(true, 1));
		Check(ErrorOf([&]() { BuildPageIndex(f, encrypted); }).find("encrypted") != std::string::npos,
			  "an encrypted data stream is refused (spec 087)");
		// Spec 101: a file of several backup sets is no refusal here any more -- the layout handed in is one set's
		// (WalkMtfSet), each set read by its position (test_backup_mtf, mssql_backup_sets.test).
	}
	{
		// The rank path (E12): file 1 of 40 pages, GAM-allocated extents 0, 2, 4 (1 holds the boot
		// page); file 3 of 16 pages, extents 0 and 1. The pass carries them in order, then pads.
		Bytes h1 = FileHeader(1, 40);
		Bytes g1 = Gam({0, 2, 4});
		Bytes h3 = FileHeader(3, 16);
		Bytes g3 = Gam({0, 1});
		std::vector<Unit> units;
		AddFirstExtent(units, 1, &h1, &g1);
		AddExtent(units, 1, 1);
		AddExtent(units, 1, 2);
		AddExtent(units, 1, 4);
		AddFirstExtent(units, 3, &h3, &g3);
		AddExtent(units, 3, 1);
		AddEmpty(units, 'P');
		auto b = Pass(units);
		MemoryAccess f("ranked_pass.bak", b.data(), b.size());
		PassMap ranked;
		uint64_t reads = 0;
		const bool ok = BuildRankedPassMap(f, 0, b.size(), ranked, &reads);
		auto scanned = BuildPassMap(f, 0, b.size(), 0);
		bool same = ok && ranked.Ranked() && ranked.ExtentCount() == scanned.ExtentCount();
		for (uint16_t file : {1, 2, 3}) {
			for (uint32_t e = 0; e < 8; e++) {
				ExtentId x;
				x.file = file;
				x.extent = e;
				uint64_t a = 0;
				uint64_t c = 0;
				const bool fa = ranked.Find(x, a);
				const bool fc = scanned.Find(x, c);
				same = same && fa == fc && (!fa || a == c);
			}
		}
		Check(same, "the rank path maps the pass from its allocation pages exactly as the header scan does");
		Check(reads < scanned.GroupCount() + 1,
			  "it reads " + std::to_string(reads) + " of " + std::to_string(scanned.GroupCount()) + " groups");
		// The rule broken: the GAM says extent 3 is allocated, which the pass lacks.
		Bytes g1_wrong = Gam({0, 2, 3, 4});
		units[2].body = &g1_wrong;
		auto w = Pass(units);
		MemoryAccess fw("wrong_gam.bak", w.data(), w.size());
		PassMap refused;
		Check(!BuildRankedPassMap(fw, 0, w.size(), refused),
			  "a pass that disagrees with its GAM is refused by the rank path");
		MtfLayout layout;
		MtfBlock block;
		block.type = "MSDA";
		MtfStream data;
		data.id = "MQDA";
		data.data_offset = 0;
		data.length = w.size();
		block.streams.push_back(data);
		layout.blocks.push_back(block);
		auto index = BuildPageIndex(fw, layout, true);
		PageLocation at;
		Check(index.PassCount() == 1 && index.Locate(1, 4 * 8 + 1, at) && at.offset == 2 + (3 * 8 + 1) * 8192,
			  "and the index searches the pass instead (DQ-41), which locates the pages right");
	}
	{
		// The recorded Size is a lower bound (a header image older than an autogrow, as on a live
		// database; DbReader's PROVENANCE): file 1 records 16 pages, its GAM allocates extents 0, 2 and
		// 4 (pages to 39). The rank path takes every GAM-allocated extent, as the header scan finds.
		Bytes h1 = FileHeader(1, 16);
		Bytes g1 = Gam({0, 2, 4});
		std::vector<Unit> units;
		AddFirstExtent(units, 1, &h1, &g1);
		AddExtent(units, 1, 1);
		AddExtent(units, 1, 2);
		AddExtent(units, 1, 4);
		AddEmpty(units, 'P');
		auto b = Pass(units);
		MemoryAccess f("past_size.bak", b.data(), b.size());
		PassMap ranked;
		const bool ok = BuildRankedPassMap(f, 0, b.size(), ranked);
		auto scanned = BuildPassMap(f, 0, b.size(), 0);
		bool same = ok && ranked.Ranked() && ranked.ExtentCount() == 4 && scanned.ExtentCount() == 4;
		for (uint32_t e : {0u, 1u, 2u, 4u}) {
			ExtentId x;
			x.file = 1;
			x.extent = e;
			uint64_t a = 0;
			uint64_t c = 0;
			same = same && ranked.Find(x, a) && scanned.Find(x, c) && a == c;
		}
		Check(same, "a file whose data runs past its recorded Size is ranked whole (its GAM, not its Size)");
	}
	{
		// Two GAM intervals: file 1 of 511232 + 64 pages. Interval 0's GAM allocates extents 0..20
		// and 30000; interval 1's (page 511232, the interval's first: E17; extent 63904) its first four. The PFS pages
		// 8088 k are copied though not GAM-allocated (E12). File 3 is small. Expected extents computed here.
		const uint32_t size1 = 511232 + 64;
		std::vector<uint32_t> gam0_bits;
		for (uint32_t e = 0; e <= 20; e++) {
			gam0_bits.push_back(e);
		}
		gam0_bits.push_back(30000);
		Bytes gam0 = Gam(gam0_bits);
		Bytes gam1 = Gam({0, 1, 2, 3});
		Bytes header1 = FileHeader(1, size1);
		Bytes header3 = FileHeader(3, 16);
		Bytes gam3 = Gam({0, 1});
		std::vector<uint32_t> expected = gam0_bits;
		for (uint32_t k = 1; 8088ull * k < size1; k++) {
			expected.push_back(8088 * k / 8);
		}
		for (uint32_t e = 63904; e < 63908; e++) {
			expected.push_back(e);
		}
		std::sort(expected.begin(), expected.end());
		expected.erase(std::unique(expected.begin(), expected.end()), expected.end());
		ComputedPass pass;
		for (uint32_t e : expected) {
			ExtentId x;
			x.file = 1;
			x.extent = e;
			pass.groups.push_back(x);
		}
		for (uint32_t e = 0; e < 2; e++) {
			ExtentId x;
			x.file = 3;
			x.extent = e;
			pass.groups.push_back(x);
		}
		pass.pad_groups = 2;
		pass.bodies = {{{1, 0}, &header1}, {{1, 2}, &gam0}, {{1, 511232}, &gam1}, {{3, 0}, &header3}, {{3, 2}, &gam3}};
		PassMap ranked;
		uint64_t reads = 0;
		Check(BuildRankedPassMap(pass, 0, pass.Size(), ranked, &reads), "a file of two GAM intervals is ranked");
		auto scanned = BuildPassMap(pass, 0, pass.Size(), 0);
		bool same = ranked.ExtentCount() == expected.size() + 2 && scanned.ExtentCount() == ranked.ExtentCount();
		for (size_t i = 0; i < expected.size(); i++) {
			ExtentId x;
			x.file = 1;
			x.extent = expected[i];
			uint64_t a = 0;
			uint64_t c = 0;
			same = same && ranked.Find(x, a) && scanned.Find(x, c) && a == i && c == i;
		}
		ExtentId uncopied;
		uncopied.file = 1;
		uncopied.extent = 21;
		Check(same && !ranked.Find(uncopied, g),
			  "every extent's group as the header scan finds it; the PFS extents "
			  "and the second GAM's in place (" +
				  std::to_string(expected.size()) + " extents)");
		Check(reads == 21, "it reads 21 groups (file 1: group 0, the second GAM, 16 checks; file 3: 2; the pad): " +
							   std::to_string(reads));
		// A crafted Size: refused at once, nothing allocated for it.
		Bytes huge = FileHeader(1, 0xFFFFFFFFu);
		pass.bodies[0].second = &huge;
		PassMap refused;
		uint64_t huge_reads = 0;
		Check(!BuildRankedPassMap(pass, 0, pass.Size(), refused, &huge_reads) && huge_reads == 1,
			  "a file header whose Size the pass cannot hold is refused after one read");
		pass.bodies[0].second = &header1;
		// A read that throws: the rank path says no, it does not throw.
		pass.throw_past = 2 + 30 * 8 * 8192ull;
		Check(!BuildRankedPassMap(pass, 0, pass.Size(), refused),
			  "a read that fails turns the rank path down, not the index");
	}
	{
		// Spec 097 task 10, item 4: a file of four GAM intervals or more has its later GAMs read side by side ahead of
		// the chain, in waves of probes each placed by every group the waves before it read; the chain, unchanged, then
		// maps the file as the header scan does. Under four intervals, nothing ahead (no run).
		struct Layout {
			uint32_t intervals = 0;
			std::vector<std::pair<uint32_t, uint32_t>> runs;  // allocated: [first, last) extents, beside each GAM's
			uint32_t missing_gam = 0;						  // this interval's GAM not a GAM page
			uint32_t dropped_extent = 0;					  // allocated, not copied
			bool fail_first_probe = false;					  // an I/O error on the warm-up's first probe
			bool scan = true;								  // also compared with the header scan's map
			uint32_t free_one_in = 0;						  // every extent free whose hash says so (scattered)
			uint64_t warm_bytes = 0;						  // BuildRankedPassMap's: the warm-up's window
		};
		struct Outcome {
			bool ok = false;
			bool same = false;
			bool thrown = false;
			size_t warm_runs = 0;		   // the runs before the chain's last later GAM
			size_t runs_before_tenth = 0;  // the runs before the chain's tenth later GAM
			uint64_t warm_reads = 0;	   // the reads in them
			uint64_t widest_run = 0;	   // the most reads in one of them
			std::vector<int> gam_reads;	   // each later GAM group's reads in them
			bool every_gam_read = false;   // each later GAM group read in them
		};
		auto warm = [&](const Layout &l) {
			Outcome o;
			const uint32_t size = l.intervals * 511232 - 100;
			const uint32_t extents_in_size = (size + 7) / 8;
			std::vector<Bytes> gams(l.intervals);
			std::vector<uint32_t> expected;
			for (uint32_t k = 0; k < l.intervals; k++) {
				std::vector<uint32_t> allocated;
				for (uint32_t e = 0; e < 10; e++) {
					allocated.push_back(e);	 // the interval's first extents, its GAM's among them
				}
				for (const auto &r : l.runs) {
					for (uint32_t e = r.first; e < std::min(r.second, extents_in_size); e++) {
						const bool free =
							l.free_one_in != 0 && e % 63904 >= 10 && (e * 2654435761u) % l.free_one_in == 0;
						if (e / 63904 == k && !free) {
							allocated.push_back(e % 63904);
						}
					}
				}
				std::sort(allocated.begin(), allocated.end());
				allocated.erase(std::unique(allocated.begin(), allocated.end()), allocated.end());
				gams[k] = Gam(allocated);
				for (uint32_t e : allocated) {
					if (k * 63904 + e < extents_in_size) {
						expected.push_back(k * 63904 + e);
					}
				}
			}
			for (uint32_t pfs = 8088; pfs < size; pfs += 8088) {
				expected.push_back(pfs / 8);  // PFS pages' extents, copied though not GAM-allocated (E12)
			}
			std::sort(expected.begin(), expected.end());
			expected.erase(std::unique(expected.begin(), expected.end()), expected.end());
			Bytes header = FileHeader(1, size);
			ComputedPass pass;
			for (uint32_t e : expected) {
				if (l.dropped_extent != 0 && e == l.dropped_extent) {
					continue;  // allocated, not copied: every later GAM a group short of its rank
				}
				ExtentId x;
				x.file = 1;
				x.extent = e;
				pass.groups.push_back(x);
			}
			pass.pad_groups = 2;
			pass.bodies.push_back({{1, 0}, &header});
			pass.bodies.push_back({{1, 2}, &gams[0]});
			for (uint32_t k = 1; k < l.intervals; k++) {
				if (k != l.missing_gam) {
					pass.bodies.push_back({{1, k * 511232}, &gams[k]});
				}
			}
			std::vector<uint64_t> gam_groups;
			for (uint32_t k = 1; k < l.intervals; k++) {
				const auto at = std::lower_bound(expected.begin(), expected.end(), k * 63904u);
				gam_groups.push_back(static_cast<uint64_t>(at - expected.begin()));
			}
			if (l.fail_first_probe) {
				// The first wave's first probe: interval 1's GAM where a packed file would hold it, or below the pass's
				// end by the allocation extents past it (GamProbes' top).
				uint64_t past = 0;
				for (uint32_t e = 63904 + 1; e < extents_in_size; e++) {
					past += e % 63904 == 0 || e % 1011 == 0 ? 1 : 0;
				}
				pass.fail_in_warm_up = std::min<uint64_t>(63904, pass.groups.size() + pass.pad_groups - 1 - past);
			}
			PassMap ranked;
			uint64_t reads = 0;
			{
				// The chain's last GAM: every window of the warm-up runs before the chain reads it, CheckRanks after.
				CountedRuns counting(pass, gam_groups.empty() ? UINT64_MAX : gam_groups.back());
				second_marker_group = gam_groups.size() >= 10 ? gam_groups[9] : UINT64_MAX;
				try {
					o.ok = BuildRankedPassMap(pass, 0, pass.Size(), ranked, &reads, false, l.warm_bytes);
				} catch (...) {
					o.thrown = true;
				}
				o.warm_runs = std::min(runs_at_marker, counted_runs.size());
				o.runs_before_tenth = std::min(runs_at_second_marker, counted_runs.size());
				o.every_gam_read = !gam_groups.empty();
				for (uint64_t g : gam_groups) {
					int n = 0;
					for (size_t r = 0; r < o.warm_runs; r++) {
						auto at = run_log[r].find(g);
						n += at == run_log[r].end() ? 0 : at->second;
					}
					o.gam_reads.push_back(n);
					o.every_gam_read = o.every_gam_read && n >= 1;
				}
				for (size_t r = 0; r < o.warm_runs; r++) {
					uint64_t in_run = 0;
					for (const auto &g : run_log[r]) {
						in_run += static_cast<uint64_t>(g.second);
					}
					o.warm_reads += in_run;
					o.widest_run = std::max(o.widest_run, in_run);
				}
			}
			if (o.thrown || l.missing_gam != 0 || l.dropped_extent != 0) {
				o.same = !o.thrown && !o.ok;  // refused, as interval by interval refuses it
				return o;
			}
			o.same = o.ok && ranked.ExtentCount() == expected.size();
			PassMap scanned;
			if (l.scan) {
				scanned = BuildPassMap(pass, 0, pass.Size(), 0);
				o.same = o.same && scanned.ExtentCount() == expected.size();
			}
			for (size_t i = 0; o.same && i < expected.size(); i++) {
				ExtentId x;
				x.file = 1;
				x.extent = expected[i];
				uint64_t a = 0;
				uint64_t c = i;
				o.same = ranked.Find(x, a) && a == i && (!l.scan || (scanned.Find(x, c) && c == i));
			}
			return o;
		};
		auto said = [](const Outcome &o) {
			std::string all;
			for (int n : o.gam_reads) {
				all += std::to_string(n) + " ";
			}
			return "(" + all + "; " + std::to_string(o.warm_runs) + " waves, " + std::to_string(o.warm_reads) +
				   " reads in them)";
		};
		// Each interval's first ten extents and a run that moves from interval to interval: a file grown ahead of its
		// rows, its intervals nearly empty.
		Layout sparse;
		sparse.intervals = 11;
		for (uint32_t k = 0; k < 11; k++) {
			sparse.runs.push_back({k * 63904 + 500 + 37 * k, k * 63904 + 510 + 37 * k});
		}
		Outcome o = warm(sparse);
		Check(
			o.same && o.every_gam_read && o.warm_runs >= 1 && o.warm_runs <= 3 && o.warm_reads <= 7 * 10,
			"eleven nearly empty intervals: the map the header scan finds, each later GAM read ahead of the chain, in "
			"at most three waves of at most seven reads a GAM in all " +
				said(o));
		// Packed: every extent allocated -- each later GAM where its number puts it, read by the first wave.
		Layout packed;
		packed.intervals = 5;
		packed.runs.push_back({0, 5 * 63904});
		packed.scan = false;
		o = warm(packed);
		Check(o.same && o.every_gam_read && o.warm_runs == 1 && o.warm_reads == 4,
			  "five packed intervals: the same map, the four later GAMs read by one wave of four reads " + said(o));
		// Packed but for two holes (a table dropped, an index rebuilt elsewhere): every GAM after a hole moved down by
		// it, found by the second wave between the first wave's groups.
		Layout holes = packed;
		holes.runs = {{0, 63904 + 10000}, {63904 + 13000, 3 * 63904 + 20000}, {3 * 63904 + 22000, 5 * 63904}};
		o = warm(holes);
		Check(
			o.same && o.every_gam_read && o.warm_runs == 2,
			"five intervals packed but for two holes: the same map, each later GAM read by the second wave " + said(o));
		// Packed but for one extent in 50 free at random: no end of a range holds a GAM, the point between them does.
		Layout scattered = packed;
		scattered.intervals = 11;
		scattered.runs = {{0, 11 * 63904}};
		scattered.free_one_in = 50;
		o = warm(scattered);
		size_t read_ahead = 0;
		for (int n : o.gam_reads) {
			read_ahead += n >= 1 ? 1 : 0;
		}
		Check(o.same && o.warm_runs <= 3 && read_ahead >= 8,
			  "eleven intervals packed but for one extent in 50 free at random: the same map, most later GAMs read "
			  "ahead within three waves, between the groups read below and above them " +
				  said(o));
		// A window of ten GAMs (what the memory share holds of their reads): twenty later GAMs warmed ten at a time,
		// the second window when the chain reaches it -- no wave reads more than three groups a GAM of its window.
		Layout windowed = sparse;
		windowed.intervals = 21;
		windowed.runs.clear();
		for (uint32_t k = 0; k < 21; k++) {
			windowed.runs.push_back({k * 63904 + 500 + 37 * k, k * 63904 + 510 + 37 * k});
		}
		windowed.warm_bytes = 10 * 7 * 65536;
		o = warm(windowed);
		Check(o.same && o.every_gam_read && o.runs_before_tenth >= 1 && o.runs_before_tenth <= 3 &&
				  o.warm_runs > o.runs_before_tenth && o.widest_run <= 3 * 10,
			  "twenty-one intervals, a window of ten GAMs: the same map, each later GAM read ahead, the first window's "
			  "waves before the chain's tenth GAM and the second's after it, no wave past three reads a GAM of its "
			  "window " +
				  said(o) + ", the widest " + std::to_string(o.widest_run) + ", " +
				  std::to_string(o.runs_before_tenth) + " waves before the tenth");
		Layout narrow = windowed;
		narrow.warm_bytes = 8 * 7 * 65536;
		o = warm(narrow);
		Check(o.same && o.warm_runs == 0,
			  "twenty-one intervals, a window of eight GAMs: too few to save the chain a round, nothing read ahead");
		Layout few = sparse;
		few.intervals = 3;
		o = warm(few);
		Check(o.same && o.warm_runs == 0 && o.gam_reads.size() == 2,
			  "three intervals: the same map, interval by interval, nothing read ahead");
		Layout missing = sparse;
		missing.missing_gam = 3;
		o = warm(missing);
		Check(o.same && o.warm_runs >= 1,
			  "eleven intervals, the fourth's GAM not a GAM page: read ahead, refused by the chain, nothing thrown");
		Layout dropped = sparse;
		dropped.dropped_extent = 2 * 63904 + 5;
		o = warm(dropped);
		Check(o.same,
			  "eleven intervals, an allocated extent not copied (every later GAM a group short of its rank): "
			  "refused as the chain refuses it, nothing thrown");
		Layout failing = sparse;
		failing.fail_first_probe = true;
		o = warm(failing);
		Check(
			o.same && o.warm_runs == 1 && o.warm_reads == 1,
			"eleven intervals, an I/O error on the first probe ahead of the chain: the wave's other reads skipped, no "
			"wave after it, nothing thrown, the same map " +
				said(o));
	}
	{
		// DQ-41 revisited: a differential's pass 1 ranked from its own GAM and DCM pages -- the extents its
		// DCM marks that are allocated or hold an allocation page, within the file's size. File 1 of two
		// intervals: GAM 0 allocates 0..20 and 30000, DCM 0 marks 0, 3, 5, 1011 (a PFS page's, not
		// allocated), 30000 and 31000 (freed since: not copied); interval 1's GAM allocates its first four,
		// its DCM marks 63904 (its GAM's own) and 63906. File 3: GAM {0, 1}, DCM {0}.
		const uint32_t size1 = 511232 + 64;
		std::vector<uint32_t> alloc0;
		for (uint32_t e = 0; e <= 20; e++) {
			alloc0.push_back(e);
		}
		alloc0.push_back(30000);
		Bytes header1 = FileHeader(1, size1), gam0 = Gam(alloc0), dcm0 = Dcm({0, 3, 5, 1011, 30000, 31000});
		Bytes gam1 = Gam({0, 1, 2, 3}), dcm1 = Dcm({0, 2});
		Bytes header3 = FileHeader(3, 16), gam3 = Gam({0, 1}), dcm3 = Dcm({0});
		const std::vector<uint32_t> expected = {0, 3, 5, 1011, 30000, 63904, 63906};
		auto diff_pass = [&](const std::vector<uint32_t> &file1) {
			ComputedPass pass;
			for (uint32_t e : file1) {
				ExtentId x;
				x.file = 1;
				x.extent = e;
				pass.groups.push_back(x);
			}
			ExtentId x3;
			x3.file = 3;
			x3.extent = 0;
			pass.groups.push_back(x3);
			pass.pad_groups = 1;
			pass.bodies = {{{1, 0}, &header1},	 {{1, 2}, &gam0},	 {{1, 6}, &dcm0}, {{1, 511232}, &gam1},
						   {{1, 511238}, &dcm1}, {{3, 0}, &header3}, {{3, 2}, &gam3}, {{3, 6}, &dcm3}};
			return pass;
		};
		ComputedPass pass = diff_pass(expected);
		PassMap ranked;
		uint64_t reads = 0;
		Check(BuildRankedPassMap(pass, 0, pass.Size(), ranked, &reads, true),
			  "a differential's pass 1 ranked from its GAM and DCM pages");
		auto scanned = BuildPassMap(pass, 0, pass.Size(), 0);
		bool same = ranked.ExtentCount() == expected.size() + 1 && scanned.ExtentCount() == ranked.ExtentCount();
		for (size_t i = 0; i < expected.size(); i++) {
			ExtentId x;
			x.file = 1;
			x.extent = expected[i];
			uint64_t a = 0, c = 0;
			same = same && ranked.Find(x, a) && scanned.Find(x, c) && a == i && c == i;
		}
		for (uint32_t absent : {4u, 20u, 31000u, 63905u}) {
			ExtentId x;
			x.file = 1;
			x.extent = absent;
			same = same && !ranked.Find(x, g);
		}
		Check(same,
			  "every extent where the header scan finds it; allocated but unmarked, and marked but freed, "
			  "extents absent");
		Check(reads < 2 * expected.size() + 4,
			  "it reads the file's group 0, the second interval's and a few checks, not the pass: " +
				  std::to_string(reads) + " groups");
		// A marked extent the pass does not carry, or one it carries unmarked: the ranks no longer hold.
		ComputedPass missing = diff_pass({0, 3, 1011, 30000, 63904, 63906});
		PassMap refused;
		Check(!BuildRankedPassMap(missing, 0, missing.Size(), refused, nullptr, true),
			  "a pass lacking a marked extent is refused (mapped by its headers instead)");
		ComputedPass extra = diff_pass({0, 3, 4, 5, 1011, 30000, 63904, 63906});
		Check(!BuildRankedPassMap(extra, 0, extra.Size(), refused, nullptr, true),
			  "a pass carrying an unmarked extent is refused");
		// A marked, allocated extent at the tail of the last file the pass does not carry: its rank would
		// land on the pass's pads (review of the DCM map).
		ComputedPass tail = diff_pass({0, 3, 5, 1011, 30000, 63904});
		Check(!BuildRankedPassMap(tail, 0, tail.Size(), refused, nullptr, true),
			  "a pass lacking the last file's marked tail extent is refused");
		// An interval that changed in nothing is left out whole, its GAM and DCM too: the next interval's
		// first extent follows. File 1 of three intervals, the middle one unchanged.
		{
			const uint32_t size3 = 2 * 511232 + 64;
			Bytes h = FileHeader(1, size3), g2 = Gam({0, 1}), d2 = Dcm({0, 1});
			ComputedPass p3;
			for (uint32_t e : {0u, 3u, 5u, 1011u, 30000u, 127808u, 127809u}) {
				ExtentId x;
				x.file = 1;
				x.extent = e;
				p3.groups.push_back(x);
			}
			p3.pad_groups = 1;
			p3.bodies = {{{1, 0}, &h}, {{1, 2}, &gam0}, {{1, 6}, &dcm0}, {{1, 1022464}, &g2}, {{1, 1022470}, &d2}};
			PassMap skipped;
			const bool ok = BuildRankedPassMap(p3, 0, p3.Size(), skipped, nullptr, true);
			ExtentId later;
			later.file = 1;
			later.extent = 127809;
			uint64_t at = 0;
			Check(ok && skipped.Find(later, at) && at == 6 && skipped.ExtentCount() == 7,
				  "an unchanged interval left out: the next interval's extents in place");
		}
		// No DCM page in a file's group 0: not a differential's pass the rule knows.
		ComputedPass no_dcm = diff_pass(expected);
		no_dcm.bodies.erase(no_dcm.bodies.begin() + 2);
		Check(!BuildRankedPassMap(no_dcm, 0, no_dcm.Size(), refused, nullptr, true),
			  "a group 0 with no DCM page is refused");
		// Under load (CheckDifferentialRanks): the backup's pass 2 copies both intervals' allocation pages again,
		// interval 1's DCM marking 63905 by then; pass 1 as its copies say. Interval 1's GAM is its unit 0.
		{
			Bytes dcm1_end = Dcm({0, 1, 2});
			ComputedPass p1 = diff_pass(expected);
			ComputedPass p2;
			for (uint32_t e : {0u, 63904u}) {
				ExtentId x;
				x.file = 1;
				x.extent = e;
				p2.groups.push_back(x);
			}
			p2.bodies = {{{1, 2}, &gam0}, {{1, 6}, &dcm0}, {{1, 511232}, &gam1}, {{1, 511238}, &dcm1_end}};
			TwoPasses both(p1, p2);
			PassMap first;
			const bool ranked = BuildRankedPassMap(both, 0, p1.Size(), first, nullptr, true);
			PassMap second = BuildPassMap(both, p1.Size(), p2.Size(), 1);
			uint64_t checked = 0;
			Check(ranked && CheckDifferentialRanks(both, first, {&second}, &checked) && checked == 11,
				  "under load, two intervals: each one's copies compared, the moved bit checked (" +
					  std::to_string(checked) + " reads)");
		}
	}
	{
		// Pages under TORN_PAGE_DETECTION: the bits it replaced in a GAM and a DCM are those of extents 6632 and 6633
		// (the first sector it marks ends there), in a file header those of its record's offset. A differential of 6633
		// and not of 6632, each page marked with each pattern and with none.
		const uint32_t size = 6640 * 8;
		const Bytes header = FileHeader(1, size), gam = Gam({0, 1, 6632, 6633}), dcm = Dcm({0, 6633});
		ExtentId changed, unchanged;
		changed.file = unchanged.file = 1;
		changed.extent = 6633;
		unchanged.extent = 6632;
		size_t right = 0;
		for (uint32_t way = 0; way < 27; way++) {
			auto as = [](const Bytes &page, uint32_t pattern) { return pattern ? Torn(page, pattern) : page; };
			const Bytes h = as(header, way % 3), g_page = as(gam, way / 3 % 3), d_page = as(dcm, way / 9);
			ComputedPass pass;
			for (uint32_t e : {0u, 6633u}) {
				ExtentId x;
				x.file = 1;
				x.extent = e;
				pass.groups.push_back(x);
			}
			pass.pad_groups = 1;
			pass.bodies = {{{1, 0}, &h}, {{1, 2}, &g_page}, {{1, 6}, &d_page}};
			PassMap ranked;
			uint64_t at = 0;
			right += BuildRankedPassMap(pass, 0, pass.Size(), ranked, nullptr, true) && ranked.ExtentCount() == 2 &&
					 ranked.Find(changed, at) && at == 1 && !ranked.Find(unchanged, at);
		}
		Check(right == 27,
			  "torn page detection: a differential ranked from marked pages, " + std::to_string(right) + " of 27 ways");
	}
	{
		// A differential taken under load (CheckDifferentialRanks): file 1 of 2001 extents, all allocated, pass
		// 1's DCM copy marks all but 1501. Pass 1 carries 1501 where its copies put 1500 -- 1500 freed and 1501
		// written while the backup ran --, a swap the sampled checks pass over. The backup's pass 2 copies 1501
		// again and the interval's GAM and DCM as they ended.
		const uint32_t n = 2001;
		std::vector<uint32_t> all, marked, all_but_1500, marked_final;
		for (uint32_t e = 0; e < n; e++) {
			all.push_back(e);
			if (e != 1500) {
				all_but_1500.push_back(e);
			}
			if (e != 1501) {
				marked.push_back(e);
			}
		}
		Bytes header = FileHeader(1, n * 8), gam_then = Gam(all), dcm_then = Dcm(marked);
		Bytes gam_end = Gam(all_but_1500), dcm_end = Dcm(all);
		auto first_pass = [&](uint32_t carried_for_1500) {
			ComputedPass pass;
			for (uint32_t e = 0; e < n; e++) {
				if (e == 1501) {
					continue;
				}
				ExtentId x;
				x.file = 1;
				x.extent = e == 1500 ? carried_for_1500 : e;
				pass.groups.push_back(x);
			}
			pass.pad_groups = 1;
			pass.bodies = {{{1, 0}, &header}, {{1, 2}, &gam_then}, {{1, 6}, &dcm_then}};
			return pass;
		};
		auto later_pass = [&](std::vector<uint32_t> extents, const Bytes *gam, const Bytes *dcm) {
			ComputedPass pass;
			for (uint32_t e : extents) {
				ExtentId x;
				x.file = 1;
				x.extent = e;
				pass.groups.push_back(x);
			}
			pass.bodies = {{{1, 2}, gam}, {{1, 6}, dcm}};
			return pass;
		};
		auto check = [&](const ComputedPass &p1, const ComputedPass &p2, bool &ranked, uint64_t &reads) {
			TwoPasses stream(p1, p2);
			PassMap first;
			ranked = BuildRankedPassMap(stream, 0, p1.Size(), first, nullptr, true);
			PassMap second = BuildPassMap(stream, p1.Size(), p2.Size(), 1);
			return ranked && CheckDifferentialRanks(stream, first, {&second}, &reads);
		};
		bool ranked = false;
		uint64_t reads = 0;
		ComputedPass swapped = first_pass(1501);
		ComputedPass busy = later_pass({0, 1501}, &gam_end, &dcm_end);
		Check(!check(swapped, busy, ranked, reads) && ranked,
			  "under load: a swap the sampled checks pass over is found where the backup changed");
		// The same swap, the later pass copying only the allocation pages again (the moved bits alone).
		ComputedPass alloc_only = later_pass({0}, &gam_end, &dcm_end);
		Check(!check(swapped, alloc_only, ranked, reads) && ranked, "and by the GAM / DCM bits that moved alone");
		// Pass 1 as its copies say, a written extent copied again: the checks hold, a few groups read.
		ComputedPass right = first_pass(1500);
		ComputedPass rewritten = later_pass({0, 700}, &gam_then, &dcm_then);
		Check(check(right, rewritten, ranked, reads) && reads < 12,
			  "under load, pass 1 right: kept, a few groups read (" + std::to_string(reads) + ")");
		// Quiet: the later pass copies the allocation pages again, unchanged.
		ComputedPass quiet = later_pass({0}, &gam_then, &dcm_then);
		Check(check(right, quiet, ranked, reads) && reads == 4, "quiet: kept, its allocation pages compared only");
		// The same under TORN_PAGE_DETECTION, written again with the other pattern: no bit of theirs moved.
		const Bytes gam_1 = Torn(gam_then, 1), dcm_1 = Torn(dcm_then, 1), gam_2 = Torn(gam_then, 2),
					dcm_2 = Torn(dcm_then, 2);
		ComputedPass torn = first_pass(1500);
		torn.bodies = {{{1, 0}, &header}, {{1, 2}, &gam_1}, {{1, 6}, &dcm_1}};
		ComputedPass torn_quiet = later_pass({0}, &gam_2, &dcm_2);
		Check(check(torn, torn_quiet, ranked, reads) && reads == 4,
			  "quiet under torn page detection: kept, its allocation pages compared only");
		// Pass 1 right, but written all over while the backup ran: the checks would read as much as the pass.
		std::vector<uint32_t> spread = {0};
		for (uint32_t e = 50; e < n; e += 50) {
			spread.push_back(e);
		}
		ComputedPass everywhere = later_pass(spread, &gam_then, &dcm_then);
		Check(!check(right, everywhere, ranked, reads) && ranked, "written everywhere: its headers decide");
	}
	{
		// A striped differential (SearchedDcmBuilder): file 1 of 80 pages, GAM allocating 0..9, DCM marking 0, 1 (the
		// boot page's), 3, 5, 8; family 1 carries 0, 1, 8 and family 2 carries 3 and 5, each then a pad.
		Bytes header = FileHeader(1, 80), gam = Gam({0, 1, 2, 3, 4, 5, 6, 7, 8, 9}), dcm = Dcm({0, 1, 3, 5, 8});
		auto family_bytes = [&](const std::vector<uint32_t> &extents) {
			std::vector<Unit> units;
			for (uint32_t e : extents) {
				if (e == 0) {
					for (uint32_t k = 0; k < 8; k++) {
						Unit u{'p', 1, k};
						u.body = k == 0 ? &header : (k == 2 ? &gam : (k == 6 ? &dcm : nullptr));
						units.push_back(u);
					}
				} else {
					AddExtent(units, 1, e);
				}
			}
			AddEmpty(units, 'P');
			return Pass(units);
		};
		auto layout_of = [](const Bytes &b) {
			MtfLayout layout;
			MtfBlock block;
			block.type = "MSDA";
			MtfStream data;
			data.id = "MQDA";
			data.data_offset = 0;
			data.length = b.size();
			block.streams.push_back(data);
			layout.blocks.push_back(block);
			return layout;
		};
		auto index_of = [&](const Bytes &a, const Bytes &b, const MemoryAccess &fa, const MemoryAccess &fb,
							const MtfLayout &la, const MtfLayout &lb) {
			std::vector<FamilyStream> families(2);
			families[0].stream = &fa;
			families[0].layout = &la;
			families[1].stream = &fb;
			families[1].layout = &lb;
			PageIndexOptions options;
			options.full_backup = false;
			options.data_files.push_back(1);
			return BuildPageIndex(families, options);
		};
		Bytes a = family_bytes({0, 1, 8}), b = family_bytes({3, 5});
		MemoryAccess fa("s1.bak", a.data(), a.size()), fb("s2.bak", b.data(), b.size());
		MtfLayout la = layout_of(a), lb = layout_of(b);
		auto index = index_of(a, b, fa, fb, la, lb);
		PageLocation at;
		Check(index.PassCount() == 2 && index.Pass(0).dcm && index.Pass(0).Searched() &&
				  index.Pass(0).dcm->Count() == 5 && index.Pass(1).dcm == index.Pass(0).dcm,
			  "a striped differential's pass 1: searched, its families' DCM set of 5 extents");
		Check(index.Locate(1, 5 * 8 + 2, at) && at.family == 1 && index.Locate(1, 8 * 8, at) && at.family == 0,
			  "a marked extent located in its family");
		const uint64_t searched = index.Pass(0).search->Reads() + index.Pass(1).search->Reads();
		Check(!index.Locate(1, 4 * 8, at) && !index.Locate(1, 2 * 8, at) &&
				  index.Pass(0).search->Reads() + index.Pass(1).search->Reads() == searched,
			  "an unmarked one (allocated) in none, answered by the set: no family searched");
		// A family lacking a marked extent: the groups are fewer than the set; mapped by the headers.
		Bytes b_short = family_bytes({3});
		MemoryAccess fb_short("s2.bak", b_short.data(), b_short.size());
		MtfLayout lb_short = layout_of(b_short);
		auto fewer = index_of(a, b_short, fa, fb_short, la, lb_short);
		Check(!fewer.Pass(0).dcm && !fewer.Pass(0).Searched() && fewer.Locate(1, 3 * 8, at) &&
				  !fewer.Locate(1, 5 * 8, at),
			  "a family lacking a marked extent: mapped by its headers");
		// An unmarked extent in place of a marked one (as many groups): a sampled group names it; headers again.
		Bytes b_swap = family_bytes({3, 4});
		MemoryAccess fb_swap("s2.bak", b_swap.data(), b_swap.size());
		MtfLayout lb_swap = layout_of(b_swap);
		auto swapped = index_of(a, b_swap, fa, fb_swap, la, lb_swap);
		Check(!swapped.Pass(0).dcm && swapped.Locate(1, 4 * 8, at) && at.family == 1,
			  "an unmarked extent in a family: mapped by its headers, which find it");
		// Under load: family 1's pass 2 copies again extent 3 (family 2's, written while the backup ran) and the
		// interval's allocation pages; the set holds 3 and family 2 has it, so the set holds.
		{
			std::vector<Unit> later_units;
			for (uint32_t k = 0; k < 8; k++) {
				Unit u{'p', 1, k};
				u.body = k == 0 ? &header : (k == 2 ? &gam : (k == 6 ? &dcm : nullptr));
				later_units.push_back(u);
			}
			AddExtent(later_units, 1, 3);
			Bytes second = Pass(later_units);
			Bytes both = a;
			both.insert(both.end(), second.begin(), second.end());
			MemoryAccess fboth("s1.bak", both.data(), both.size());
			MtfLayout two;
			for (int pass = 0; pass < 2; pass++) {
				MtfBlock block;
				block.type = "MSDA";
				MtfStream data;
				data.id = "MQDA";
				data.data_offset = pass == 0 ? 0 : a.size();
				data.length = pass == 0 ? a.size() : second.size();
				block.streams.push_back(data);
				two.blocks.push_back(block);
			}
			auto loaded = index_of(both, b, fboth, fb, two, lb);
			Check(loaded.PassCount() == 3 && loaded.Pass(0).dcm && loaded.Locate(1, 3 * 8, at) && at.pass == 1,
				  "under load: the set checked where the backup changed and kept; extent 3's latest copy pass 2's");
			// Extent 3 written between pass 1's copy of the DCM and of the extent: its DCM does not mark it, family 2
			// carries it, pass 2 copies it again. Asked for, it is put in the set, which then counts right.
			const Bytes dcm_whole = dcm;
			dcm = Dcm({0, 1, 5, 8});
			Bytes stale = family_bytes({0, 1, 8});
			dcm = dcm_whole;
			stale.insert(stale.end(), second.begin(), second.end());
			MemoryAccess fstale("s1.bak", stale.data(), stale.size());
			auto corrected = index_of(stale, b, fstale, fb, two, lb);
			ExtentId three;
			three.file = 1;
			three.extent = 3;
			Check(
				corrected.Pass(0).dcm && corrected.Pass(0).dcm->Count() == 5 && corrected.Pass(0).dcm->Contains(three),
				"under load: an extent pass 1's DCM does not mark yet and a family carries, put in the set");
		}
		// Two groups of a family in each other's place where no sample looks: the set is right, and a search can miss
		// an extent the set holds. A live page is then looked for by the headers, not left to the full's older copy, on
		// every way to it (the scan's is ReadExtent); every family's pass is given up with the one.
		{
			std::vector<uint32_t> all, even, odd;
			for (uint32_t e = 0; e < 200; e++) {
				all.push_back(e);
				(e % 2 ? odd : even).push_back(e);
			}
			const Bytes header_was = header, gam_was = gam, dcm_was = dcm;
			header = FileHeader(1, 1600);
			gam = Gam(all);
			dcm = Dcm(all);
			const Bytes whole = family_bytes(all), two_of = family_bytes(odd);
			MemoryAccess fwhole("full.bak", whole.data(), whole.size()), ftwo("s2.bak", two_of.data(), two_of.size());
			const MtfLayout lwhole = layout_of(whole), ltwo = layout_of(two_of);
			std::vector<FamilyStream> full(1);
			full[0].stream = &fwhole;
			full[0].layout = &lwhole;
			PageIndexOptions headers;
			headers.by_headers = true;
			const PageIndex base = BuildPageIndex(full, headers);
			size_t kept = 0, missed = 0, stale_extents = 0, stale_pages = 0, half_fallen = 0;
			for (size_t k = 20; k < 32; k++) {
				auto order = even;
				std::swap(order[k], order[k + 1]);
				const Bytes one = family_bytes(order);
				MemoryAccess fone("s1.bak", one.data(), one.size());
				const MtfLayout lone = layout_of(one);
				for (uint32_t extent : {even[k], even[k + 1]}) {
					for (const bool by_extent : {true, false}) {
						auto diff = index_of(one, two_of, fone, ftwo, lone, ltwo);
						diff.SetBase(&base);
						if (!diff.Pass(0).dcm || !diff.Pass(0).Searched()) {
							continue;
						}
						kept++;
						ExtentCopy own, copy;
						diff.ReadExtent(1, 0, own, true);
						if (by_extent) {
							stale_extents += !diff.ReadExtent(1, extent * 8, copy, true) || copy.index != own.index;
						} else {
							// Its own copy or the full's: the families are the differential's two, the full's one.
							PageLocation found;
							const bool got = diff.Locate(1, extent * 8, found, true);
							PageLocation right;
							PageIndexOptions mapped_options;
							mapped_options.by_headers = true;
							std::vector<FamilyStream> families(2);
							families[0].stream = &fone;
							families[0].layout = &lone;
							families[1].stream = &ftwo;
							families[1].layout = &ltwo;
							const PageIndex mapped = BuildPageIndex(families, mapped_options);
							mapped.Locate(1, extent * 8, right);
							stale_pages += !got || found.offset != right.offset || found.family != right.family;
						}
						missed += !diff.Pass(0).Searched();
						half_fallen += diff.Pass(0).Searched() != diff.Pass(1).Searched();
					}
				}
			}
			Check(kept > 0 && missed > 0 && stale_extents == 0 && stale_pages == 0 && half_fallen == 0,
				  "two groups out of order, no sample there (" + std::to_string(kept) +
					  " tries, the search given up in " + std::to_string(missed) +
					  "): never the full's copy, by extent (" + std::to_string(stale_extents) + ") or by page (" +
					  std::to_string(stale_pages) + "), both families given up together");
			header = header_was;
			gam = gam_was;
			dcm = dcm_was;
		}
		// Three GAM intervals, the middle one unchanged (left out whole): family 1 carries 0, 1 and 127808, family
		// 2 carries 3 and 127809.
		{
			const uint32_t size3 = 2 * 511232 + 64;
			Bytes h3 = FileHeader(1, size3), g0 = Gam({0, 1, 2, 3}), d0 = Dcm({0, 1, 3}), g2 = Gam({0, 1}),
				  d2 = Dcm({0, 1});
			auto computed = [&](const std::vector<uint32_t> &extents) {
				ComputedPass pass;
				for (uint32_t e : extents) {
					ExtentId x;
					x.file = 1;
					x.extent = e;
					pass.groups.push_back(x);
				}
				pass.pad_groups = 1;
				pass.bodies = {{{1, 0}, &h3}, {{1, 2}, &g0}, {{1, 6}, &d0}, {{1, 1022464}, &g2}, {{1, 1022470}, &d2}};
				return pass;
			};
			ComputedPass p1 = computed({0, 1, 127808}), p2 = computed({3, 127809});
			auto layout_computed = [](const ComputedPass &p) {
				MtfLayout layout;
				MtfBlock block;
				block.type = "MSDA";
				MtfStream data;
				data.id = "MQDA";
				data.data_offset = 0;
				data.length = p.Size();
				block.streams.push_back(data);
				layout.blocks.push_back(block);
				return layout;
			};
			MtfLayout l1 = layout_computed(p1), l2 = layout_computed(p2);
			std::vector<FamilyStream> families(2);
			families[0].stream = &p1;
			families[0].layout = &l1;
			families[1].stream = &p2;
			families[1].layout = &l2;
			PageIndexOptions options;
			options.full_backup = false;
			options.data_files.push_back(1);
			auto three = BuildPageIndex(families, options);
			Check(three.Pass(0).dcm && three.Pass(0).dcm->Count() == 5 && three.Locate(1, 127809 * 8, at) &&
					  at.family == 1 && !three.Locate(1, 63904 * 8, at),
				  "three intervals, the middle one left out: the set of 5, the last interval's extents found");
		}
	}
	{
		ExtentBitmap bm;
		for (uint32_t e = 0; e < 5000; e += 3) {
			bm.Add(e);
		}
		bm.Seal();
		bool ranks = true;
		for (uint32_t e = 0; e < 5000; e += 3) {
			ranks = ranks && bm.Rank(e) == e / 3 && bm.Contains(e) && !bm.Contains(e + 1);
		}
		Check(ranks && bm.Count() == 1667 && bm.Rank(1000000) == 1667,
			  "the bitmap's rank directory counts across its 512-extent blocks");
	}

	std::cout << (failures ? "FAILED: " + std::to_string(failures) + " check(s)" : "all checks passed") << std::endl;
	return failures ? 1 : 0;
}
