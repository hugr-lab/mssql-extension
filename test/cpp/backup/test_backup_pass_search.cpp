// Spec 085 task 7a part 4, DQ-41 / E13: PassSearch over a family file's pass and over a
// container's pass.
//
// A file pass of 300 groups: ascending extents of files 1 and 3 with gaps, and zero groups between
// them. Every carried extent is found at its group; absent ones (in a gap, before the first, after
// the last, of a file the pass lacks) are not; a cold lookup reads at most log2(groups) + 2 times,
// and with the samples kept a second round reads less. A container pass of 64 KB stored blocks
// (one group each) after a lead-in block and before trailer blocks: the same answers, probes
// starting anywhere (a resync takes the fourth of four chained headers). A pass whose order breaks
// throws OrderBroken; so does a block of a pass whose output is not 64 KB.

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_pass_search.hpp"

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

//! One 8-unit group: pages of `e`, or zeros when `e` is NO_EXTENT (file 0).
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

//! The pass: file 1's extents 5, 6, 7, then every third from 20, a zero group every 9th, then
//! file 3's extents 0..39.
std::vector<ExtentId> PassLayout() {
	std::vector<ExtentId> groups;
	for (uint32_t e : {5u, 6u, 7u}) {
		groups.push_back(E(1, e));
	}
	for (uint32_t i = 0; groups.size() < 260; i++) {
		groups.push_back(i % 9 == 4 ? NO_EXTENT : E(1, 20 + 3 * i));
	}
	for (uint32_t e = 0; e < 40; e++) {
		groups.push_back(E(3, e));
	}
	return groups;
}

void Put16(Bytes &b, size_t at, uint16_t v) {
	b[at] = v & 0xFF;
	b[at + 1] = v >> 8;
}

void AppendBlock(Bytes &out, const Bytes &data, std::vector<uint64_t> *starts = nullptr) {
	if (starts) {
		starts->push_back(out.size());
	}
	Bytes h(28, 0);
	h[0] = 0x23;
	h[1] = static_cast<uint8_t>(data.size() / 512);
	Put16(h, 2, data.size() == 65536 ? 0 : static_cast<uint16_t>(data.size()));
	out.insert(out.end(), h.begin(), h.end());
	out.insert(out.end(), data.begin(), data.end());
}

template <class F>
std::string ErrorOf(F f) {
	try {
		f();
	} catch (OrderBroken &e) {
		return std::string("OrderBroken: ") + e.what();
	} catch (FormatError &e) {
		return e.what();
	}
	return "";
}

//! Every carried extent found where it is, and the absent ones not: the count of misses.
size_t Misses(PassSearch &search, const std::vector<ExtentId> &groups, const std::vector<uint64_t> &positions) {
	size_t misses = 0;
	for (size_t g = 0; g < groups.size(); g++) {
		if (groups[g].file == 0) {
			continue;
		}
		uint64_t at = 0;
		if (!search.Find(groups[g], at) || at != positions[g]) {
			misses++;
		}
	}
	for (const auto &absent : {E(1, 0), E(1, 8), E(1, 21), E(1, 100000), E(2, 5), E(3, 40), E(9, 0)}) {
		uint64_t at = 0;
		misses += search.Find(absent, at) ? 1 : 0;
	}
	return misses;
}

//! A pass of `n` groups read from no bytes, group g naming extent (1, 2g): every other extent carried, the ones between
//! absent. A probe answers the group it lands on, a window every group of its span.
class CountedMedium : public PassMedium {
public:
	explicit CountedMedium(uint64_t n) : n_(n), name_("counted") {}
	uint64_t Begin() const override {
		return 0;
	}
	uint64_t End() const override {
		return n_;
	}
	bool Probe(uint64_t at, uint64_t limit, PassSample &sample, uint64_t &resumed) const override {
		resumed = at;
		if (at >= limit || at >= n_) {
			return false;
		}
		sample = Of(at);
		return true;
	}
	void Window(uint64_t from, uint64_t limit, uint64_t max_groups, std::vector<PassSample> &out) const override {
		for (uint64_t g = from; g < std::min(limit, n_) && g - from < max_groups; g++) {
			out.push_back(Of(g));
		}
	}
	uint64_t WindowSpan() const override {
		return 16;
	}
	bool GroupPositions() const override {
		return true;
	}
	const std::string &Name() const override {
		return name_;
	}

private:
	static PassSample Of(uint64_t g) {
		PassSample s;
		s.position = g;
		s.next = g + 1;
		s.extent = E(1, static_cast<uint32_t>(2 * g));
		return s;
	}
	uint64_t n_;
	std::string name_;
};

}  // namespace

int main() {
	std::cout << "PassSearch (spec 085 task 7a part 4, DQ-41)" << std::endl;
	const auto groups = PassLayout();
	{
		Bytes file(1000, 0xEE);
		for (const auto &g : groups) {
			auto bytes = Group(g);
			file.insert(file.end(), bytes.begin(), bytes.end());
		}
		MemoryAccess access("pass.bak", file.data(), file.size());
		std::vector<uint64_t> positions;
		for (size_t g = 0; g < groups.size(); g++) {
			positions.push_back(g);
		}
		PassSearch cold(std::unique_ptr<PassMedium>(new FilePassMedium(access, 1000, groups.size())));
		uint64_t at = 0;
		const uint64_t bound = static_cast<uint64_t>(std::ceil(std::log2(groups.size()))) + 2;
		PassSearch one(std::unique_ptr<PassMedium>(new FilePassMedium(access, 1000, groups.size())));
		Check(one.Find(E(1, 20 + 3 * 100), at) && at == 3 + 100 && one.Reads() <= bound,
			  "a file pass: one cold lookup, " + std::to_string(one.Reads()) + " reads (bound " +
				  std::to_string(bound) + ")");
		Check(Misses(cold, groups, positions) == 0, "a file pass: every extent at its group, absent ones absent");
		const uint64_t first_round = cold.Reads();
		Check(Misses(cold, groups, positions) == 0 && cold.Reads() == first_round,
			  "with the samples kept, a second round reads nothing (" + std::to_string(first_round) + " reads, " +
				  std::to_string(cold.SampleCount()) + " samples)");

		{
			// Galloping (a container walked from its known blocks, DQ-41): the same answers, and an
			// extent near the start read no further than about twice its group and a window.
			struct Reach : public RandomAccess {
				const RandomAccess &inner;
				mutable uint64_t furthest = 0;
				explicit Reach(const RandomAccess &i) : inner(i) {}
				uint64_t Size() const override {
					return inner.Size();
				}
				void ReadAt(uint64_t o, uint8_t *d, size_t n) const override {
					furthest = std::max<uint64_t>(furthest, o + n);
					inner.ReadAt(o, d, n);
				}
				const std::string &Name() const override {
					return inner.Name();
				}
			};
			Reach reach(access);
			PassSearch gallop(std::unique_ptr<PassMedium>(new FilePassMedium(reach, 1000, groups.size())),
							  PassSearch::Strategy::Gallop);
			uint64_t a = 0;
			const bool near = gallop.Find(groups[20], a) && a == 20;
			const uint64_t groups_reached = (reach.furthest - 1000 + 65535) / 65536;
			Check(near && groups_reached <= 2 * 20 + 16 + 1, "galloping to group 20 of " +
																 std::to_string(groups.size()) + " read up to group " +
																 std::to_string(groups_reached));
			PassSearch all(std::unique_ptr<PassMedium>(new FilePassMedium(access, 1000, groups.size())),
						   PassSearch::Strategy::Gallop);
			Check(Misses(all, groups, positions) == 0, "galloping: every extent at its group, absent ones absent");
		}

		Bytes reversed(1000, 0xEE);
		for (size_t g = groups.size(); g-- > 0;) {
			auto bytes = Group(groups[g]);
			reversed.insert(reversed.end(), bytes.begin(), bytes.end());
		}
		MemoryAccess rev("reversed.bak", reversed.data(), reversed.size());
		PassSearch broken(std::unique_ptr<PassMedium>(new FilePassMedium(rev, 1000, groups.size())));
		Check(ErrorOf([&]() {
				  uint64_t a;
				  for (const auto &g : groups) {
					  broken.Find(g, a);
				  }
			  }).find("OrderBroken") == 0,
			  "a pass in descending order: OrderBroken, for the caller's header scan");
	}
	{
		// A run of 2000 empty groups between 100 extents and 100 more: forty lookups of extents the
		// gap would hold read it about once, not once each (the empty spans are kept), and a second
		// round reads nothing.
		std::vector<ExtentId> layout;
		for (uint32_t e = 0; e < 100; e++) {
			layout.push_back(E(1, e));
		}
		layout.insert(layout.end(), 2000, NO_EXTENT);
		for (uint32_t e = 0; e < 100; e++) {
			layout.push_back(E(1, 5000 + e));
		}
		Bytes file;
		for (const auto &g : layout) {
			auto bytes = Group(g);
			file.insert(file.end(), bytes.begin(), bytes.end());
		}
		MemoryAccess access("gap.bak", file.data(), file.size());
		PassSearch search(std::unique_ptr<PassMedium>(new FilePassMedium(access, 0, layout.size())));
		uint64_t at = 0;
		bool none = true;
		for (uint32_t i = 0; i < 40; i++) {
			none = none && !search.Find(E(1, 200 + 100 * i), at);
		}
		const uint64_t first = search.BytesRead();
		const uint64_t gap = 2000 * 65536ull;
		for (uint32_t i = 0; i < 40; i++) {
			none = none && !search.Find(E(1, 200 + 100 * i), at);
		}
		Check(none && first <= 2 * gap && search.BytesRead() == first,
			  "a long empty run read about once (" + std::to_string(first >> 20) + " MiB for a " +
				  std::to_string(gap >> 20) + " MiB gap), then not at all");
	}
	{
		// The guess (PR 2e): a table's extents following one another in the pass, an extent far past
		// the only sample is found by reading its own group alone, not the groups of the extents
		// between, which a gallop from the sample would read. With zero
		// groups before it the guess lands short and the search goes on from there: still found.
		std::vector<ExtentId> layout;
		for (uint32_t e = 0; e < 1000; e++) {
			layout.push_back(E(1, e));
		}
		layout.insert(layout.begin() + 600, 5, NO_EXTENT);
		Bytes file;
		for (const auto &g : layout) {
			auto bytes = Group(g);
			file.insert(file.end(), bytes.begin(), bytes.end());
		}
		MemoryAccess access("contiguous.bak", file.data(), file.size());
		PassSearch search(std::unique_ptr<PassMedium>(new FilePassMedium(access, 0, layout.size())));
		uint64_t at = 0;
		const bool first = search.Find(E(1, 0), at) && at == 0;
		const uint64_t before = search.BytesRead();
		const bool far = search.Find(E(1, 400), at) && at == 400;
		const uint64_t read = search.BytesRead() - before;
		const bool past_gap = search.Find(E(1, 900), at) && at == 905;
		Check(first && far && read == 65536 && past_gap,
			  "a guessed group: an extent 400 groups past the sample read as its one group (" +
				  std::to_string(read >> 10) + " KB), and one past zero groups found where it is");
	}
	{
		// A container: a 8 KB lead-in block, the pass's 64 KB blocks, five trailer blocks.
		Bytes file(8192, 0);
		AppendBlock(file, Bytes(8192, 0));
		std::vector<uint64_t> starts;
		for (const auto &g : groups) {
			AppendBlock(file, Group(g), &starts);
		}
		const uint64_t pass_end = file.size();
		for (int i = 0; i < 5; i++) {
			AppendBlock(file, Bytes(4096, 0));
		}
		const uint64_t chain_end = file.size();
		file.insert(file.end(), 4096, 0);
		MemoryAccess access("comp.bak", file.data(), file.size());
		PassSearch search(std::unique_ptr<PassMedium>(
			new ContainerPassMedium(access, starts.front(), pass_end, chain_end, BlockDecoder())));
		Check(Misses(search, groups, starts) == 0, "a container pass: every extent at its block, absent ones absent");
		PassSearch one(std::unique_ptr<PassMedium>(
			new ContainerPassMedium(access, starts.front(), pass_end, chain_end, BlockDecoder())));
		uint64_t at = 0;
		Check(one.Find(E(3, 17), at) && at == starts[groups.size() - 40 + 17],
			  "a container pass: one cold lookup, " + std::to_string(one.Reads()) + " reads");

		Bytes odd = file;
		// Block 100 of the pass claims 32 KB of output: not a pass's block.
		odd[starts[100]] = 0x21;
		odd[starts[100] + 1] = 64;
		// Its payload shorter than that, as a compressed block's is: a longer one is no header at all.
		odd[starts[100] + 2] = 0xE8;
		odd[starts[100] + 3] = 0x03;
		MemoryAccess oa("odd.bak", odd.data(), odd.size());
		PassSearch odd_search(std::unique_ptr<PassMedium>(
			new ContainerPassMedium(oa, starts.front(), pass_end, chain_end, BlockDecoder())));
		const std::string odd_error = ErrorOf([&]() {
			uint64_t a;
			for (const auto &g : groups) {
				odd_search.Find(g, a);
			}
		});
		Check(odd_error.find("OrderBroken") == 0 && odd_error.find("not 64 KB") != std::string::npos,
			  "a block of a pass that is not 64 KB: OrderBroken: " + odd_error);
	}

	{
		// Spec 097 task 4: a container's probe aimed by interpolation. 2,000 extents of one file in 64 KB blocks: a
		// cold lookup reads the pass's tail (a probe and a window: the extents at its end) and then lands where the
		// extent lies between the samples -- a probe or two, where bisecting 125 MiB to its 1 MiB window took seven.
		// And where the groups do not lie alike (a run of 3,000 zero groups between two halves) every extent is still
		// found.
		auto container_of = [](const std::vector<ExtentId> &layout, Bytes &file, std::vector<uint64_t> &starts,
							   uint64_t &pass_end, uint64_t &chain_end) {
			file.assign(8192, 0);
			AppendBlock(file, Bytes(8192, 0));
			for (const auto &g : layout) {
				AppendBlock(file, Group(g), &starts);
			}
			pass_end = file.size();
			for (int i = 0; i < 5; i++) {
				AppendBlock(file, Bytes(4096, 0));
			}
			chain_end = file.size();
			file.insert(file.end(), 4096, 0);
		};
		// Misses' absent extents are present here: each carried one at its block, past the last and another file not.
		auto misses_of = [](PassSearch &search, const std::vector<ExtentId> &layout,
							const std::vector<uint64_t> &positions, uint32_t past, const std::vector<uint32_t> &holes) {
			size_t misses = 0;
			for (size_t g = 0; g < layout.size(); g++) {
				uint64_t at = 0;
				if (layout[g].file != 0 && (!search.Find(layout[g], at) || at != positions[g])) {
					misses++;
				}
			}
			for (const auto &absent : {E(1, past), E(1, past + 1000), E(2, 5), E(3, 0)}) {
				uint64_t at = 0;
				misses += search.Find(absent, at) ? 1 : 0;
			}
			for (uint32_t hole : holes) {
				uint64_t at = 0;
				misses += search.Find(E(1, hole), at) ? 1 : 0;
			}
			return misses;
		};
		std::vector<ExtentId> uniform;
		for (uint32_t e = 0; e < 2000; e++) {
			uniform.push_back(E(1, e));
		}
		Bytes file;
		std::vector<uint64_t> starts;
		uint64_t pass_end = 0;
		uint64_t chain_end = 0;
		container_of(uniform, file, starts, pass_end, chain_end);
		MemoryAccess access("uniform.bak", file.data(), file.size());
		PassSearch one(std::unique_ptr<PassMedium>(
			new ContainerPassMedium(access, starts.front(), pass_end, chain_end, BlockDecoder())));
		uint64_t at = 0;
		const bool found = one.Find(E(1, 1234), at) && at == starts[1234];
		// Bytes too (review): a probe aimed at the extent's own group settles three past it, and the interval then
		// ended within a probe's reach -- the search read [from, to) whole, 15.7 MB of it. Bisecting: 8 reads, 3.7 MB.
		Check(found && one.Reads() <= 5 && one.BytesRead() <= (2800ULL << 10),
			  "an interpolated probe: a cold lookup of 2,000 alike extents in " + std::to_string(one.Reads()) +
				  " reads and " + std::to_string(one.BytesRead() >> 10) +
				  " KB, the tail's 1.4 MB among them (bisecting: 8 reads, 3.7 MB)");
		PassSearch all(std::unique_ptr<PassMedium>(
			new ContainerPassMedium(access, starts.front(), pass_end, chain_end, BlockDecoder())));
		Check(misses_of(all, uniform, starts, 2000, {}) == 0, "an interpolated probe: every extent of the 2,000 found");

		// Extents 1500-1599 not in the pass (no group of theirs): absent between the samples that bound them, and the
		// estimates across them off by a hundred extents.
		std::vector<ExtentId> holed;
		for (uint32_t e = 0; e < 2100; e++) {
			if (e < 1500 || e >= 1600) {
				holed.push_back(E(1, e));
			}
		}
		Bytes holed_file;
		std::vector<uint64_t> holed_starts;
		container_of(holed, holed_file, holed_starts, pass_end, chain_end);
		MemoryAccess holed_access("holed.bak", holed_file.data(), holed_file.size());
		PassSearch holed_all(std::unique_ptr<PassMedium>(
			new ContainerPassMedium(holed_access, holed_starts.front(), pass_end, chain_end, BlockDecoder())));
		Check(misses_of(holed_all, holed, holed_starts, 2100, {1500, 1550, 1599}) == 0,
			  "an interpolated probe over a hole in the extents: every one found, the 100 the pass lacks not");

		std::vector<ExtentId> skewed;
		for (uint32_t e = 0; e < 400; e++) {
			skewed.push_back(E(1, e));
		}
		skewed.insert(skewed.end(), 3000, NO_EXTENT);
		for (uint32_t e = 400; e < 800; e++) {
			skewed.push_back(E(1, e));
		}
		Bytes skewed_file;
		std::vector<uint64_t> skewed_starts;
		container_of(skewed, skewed_file, skewed_starts, pass_end, chain_end);
		MemoryAccess skewed_access("skewed.bak", skewed_file.data(), skewed_file.size());
		PassSearch skewed_one(std::unique_ptr<PassMedium>(
			new ContainerPassMedium(skewed_access, skewed_starts.front(), pass_end, chain_end, BlockDecoder())));
		const bool skewed_found = skewed_one.Find(E(1, 200), at) && at == skewed_starts[200];
		Check(skewed_found && skewed_one.Reads() <= 2 * 9 + 2,
			  "an interpolated probe where the groups do not lie alike: found in " +
				  std::to_string(skewed_one.Reads()) + " reads, within twice the bisection's");
		PassSearch skewed_all(std::unique_ptr<PassMedium>(
			new ContainerPassMedium(skewed_access, skewed_starts.front(), pass_end, chain_end, BlockDecoder())));
		Check(misses_of(skewed_all, skewed, skewed_starts, 800, {}) == 0,
			  "an interpolated probe where the groups do not lie alike: every extent found, the zero groups none");

		// Review of #702, finding 1: a sample far above whose extent lies few extents up -- what a probe keeps from a
		// planted chain's block. The read-ahead toward an extent just past the one below is at most a window, not the
		// distance to that sample (124 MB here; the review's demonstration read 185 MB in one buffer).
		{
			Bytes planted_file;
			std::vector<uint64_t> planted_starts;
			uint64_t planted_end = 0;
			uint64_t planted_chain_end = 0;
			container_of(uniform, planted_file, planted_starts, planted_end, planted_chain_end);
			MemoryAccess planted_access("planted.bak", planted_file.data(), planted_file.size());
			const std::vector<uint64_t> &starts = planted_starts;
			PassSearch planted(std::unique_ptr<PassMedium>(new ContainerPassMedium(
				planted_access, planted_starts.front(), planted_end, planted_chain_end, BlockDecoder())));
			PassSample low;
			low.position = starts[10];
			low.next = starts[11];
			low.extent = E(1, 10);
			PassSample far;
			far.position = starts[1900];
			far.next = starts[1901];
			far.extent = E(1, 12);
			planted.Place(low);
			planted.Place(far);
			uint64_t found_at = 0;
			bool found = false;
			const std::string error = ErrorOf([&]() { found = planted.Find(E(1, 11), found_at); });
			Check(planted.BytesRead() <= PassSearch::WINDOW_BYTES + 2 * ContainerPassMedium::MAX_BLOCK_BYTES &&
					  ((found && found_at == starts[11]) || error.find("OrderBroken") == 0),
				  "a planted far sample: the read-ahead one window (" + std::to_string(planted.BytesRead() >> 10) +
					  " KB read), then " + (error.empty() ? std::string("found") : error.substr(0, 60)));
			// Keep's order check through Place (the chain's next block, review of #702): a block naming an extent
			// below one kept at a lower position is OrderBroken, which the index answers by mapping the pass.
			PassSample back;
			back.position = starts[30];
			back.next = starts[31];
			back.extent = E(1, 5);
			Check(ErrorOf([&]() { planted.Place(back); }).find("OrderBroken") == 0,
				  "a placed block out of the samples' order: OrderBroken");
		}

		// Review of #702, finding 3: extent numbers not spread evenly (each group's about 0.85 % past the one before):
		// every extent found, a cold lookup within twice the bisection's reads.
		{
			std::vector<ExtentId> geometric;
			double x = 10;
			for (uint32_t g = 0; g < 2000; g++) {
				geometric.push_back(E(1, g + static_cast<uint32_t>(x)));
				x *= 1.0085;  // the last near 2.2e8: a page id (extent x 8) fits 32 bits
			}
			Bytes geometric_file;
			std::vector<uint64_t> geometric_starts;
			container_of(geometric, geometric_file, geometric_starts, pass_end, chain_end);
			MemoryAccess geometric_access("geometric.bak", geometric_file.data(), geometric_file.size());
			uint64_t worst = 0;
			bool cold_found = true;
			for (uint32_t g = 7; g < 2000; g += 61) {
				PassSearch cold(std::unique_ptr<PassMedium>(new ContainerPassMedium(
					geometric_access, geometric_starts.front(), pass_end, chain_end, BlockDecoder())));
				uint64_t got = 0;
				cold_found = cold_found && cold.Find(geometric[g], got) && got == geometric_starts[g];
				worst = std::max<uint64_t>(worst, cold.Reads());
			}
			PassSearch geometric_all(std::unique_ptr<PassMedium>(new ContainerPassMedium(
				geometric_access, geometric_starts.front(), pass_end, chain_end, BlockDecoder())));
			Check(cold_found && worst <= 2 * 9 + 2 &&
					  misses_of(geometric_all, geometric, geometric_starts, geometric.back().extent + 1, {}) == 0,
				  "extent numbers spread geometrically: every one found, a cold lookup in at most " +
					  std::to_string(worst) + " reads (bisecting: 9)");
		}
	}

	{
		// Spec 097 task 5: the samples thinned at their cap, not stopped. A pass of a million groups searched for 20000
		// extents spread over it, then for 2000 more past them: at most the cap kept, one a spacing apart, and every
		// extent still found where it is, the absent ones not.
		const uint64_t n = 1000000;
		PassSearch search(std::unique_ptr<PassMedium>(new CountedMedium(n)));
		search.SetMaxSamples(1);  // raised to the least cap
		uint64_t state = 12345;
		auto next = [&]() {
			state = state * 6364136223846793005ULL + 1442695040888963407ULL;
			return state >> 33;
		};
		size_t wrong = 0;
		for (int i = 0; i < 20000; i++) {
			const uint64_t g = next() % n;
			uint64_t at = 0;
			wrong += !(search.Find(E(1, static_cast<uint32_t>(2 * g)), at) && at == g);
			wrong += search.Find(E(1, static_cast<uint32_t>(2 * g + 1)), at) ? 1 : 0;
		}
		const size_t after_first = search.SampleCount();
		const uint64_t spacing = search.Spacing();
		for (uint64_t g = n - 2000; g < n; g++) {
			uint64_t at = 0;
			wrong += !(search.Find(E(1, static_cast<uint32_t>(2 * g)), at) && at == g);
		}
		Check(wrong == 0 && spacing > 0 && after_first <= 4096 && search.SampleCount() <= 4096,
			  "samples thinned at their cap (4096): " + std::to_string(after_first) + " then " +
				  std::to_string(search.SampleCount()) + " kept, one each " + std::to_string(spacing) +
				  " groups, every extent found where it is");
		PassSearch untouched(std::unique_ptr<PassMedium>(new CountedMedium(n)));
		uint64_t at = 0;
		for (uint64_t g = 0; g < 3000; g++) {
			untouched.Find(E(1, static_cast<uint32_t>(2 * g * 300)), at);
		}
		Check(untouched.Spacing() == 0 && untouched.SampleCount() > 3000,
			  "samples under the default cap (256 K) not thinned (" + std::to_string(untouched.SampleCount()) + ")");
	}

	std::cout << (failures ? "FAILED: " + std::to_string(failures) + " check(s)" : "all checks passed") << std::endl;
	return failures ? 1 : 0;
}
