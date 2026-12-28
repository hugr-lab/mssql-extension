// Spec 085 task 4: the MSSQLBAK container over a synthetic data set.
//
// The data set (SSET .. MSLS of mtf_builder's image) is packed into stored (0x23) blocks of a
// few 512-byte units, enough of them for several checkpoints (one per 64 blocks, D4a); the seek
// index names three of them. Checked: the chain walk, FindBlock from its checkpoint, the seek
// index (valid, and one that names no block), ContainerStream reads across blocks, the MTF walk
// of the data set and its BackupSize, and the refusals (a compressed block with no decoder, an
// unknown version or flag word, a payload past the end). XPRESS / ZSTD blocks are tasks 5 / 6.

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_container.hpp"
#include "backup/backup_mtf.hpp"
#include "backup/backup_pass_search.hpp"
#include "backup/backup_set.hpp"
#include "backup/backup_xpress.hpp"
#include "mtf_builder.hpp"

using namespace duckdb::mssql::backup;
using namespace mtf_builder;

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

//! The data set of a synthetic backup: its bytes from SSET to the end of MSLS.
Bytes DataSet(size_t msls_pad_to = 0) {
	Options o;
	o.align_blocks = true;
	o.msls_pad_to = msls_pad_to;
	o.mqda_bytes = 3000000;	 // ~6000 blocks of 512 bytes: three checkpoints by the 1 MiB rule
	auto image = BuildImage(o);
	MemoryAccess file("image", image.data(), image.size());
	auto layout = WalkMtf(file);
	const auto *sset = layout.Find("SSET");
	const auto *msls = layout.Find("MSLS");
	return Bytes(image.begin() + sset->offset, image.begin() + msls->end);
}

struct Packed {
	Bytes file;
	std::vector<uint64_t> block_physical;
	std::vector<uint64_t> block_logical;
	uint64_t index_at = 0;				 // the seek index's offset (0: none)
	std::vector<uint64_t> pad_physical;	 // pad blocks' offsets (spec 101 part 2)
};

//! The data set in a container of stored blocks of `units` × 512 bytes each (the last shorter, and
//! the blocks of `block_units` of their own sizes), with a seek index naming `index_blocks`.
Packed Pack(const Bytes &data, uint8_t units, const std::vector<size_t> &index_blocks, uint32_t flags = 0x3,
			bool xor_compress = false, bool tail = false, const std::map<size_t, uint8_t> &block_units = {},
			const std::vector<size_t> &pad_before = {}, size_t pad_size = 0) {
	Packed p;
	p.file.assign(8192, 0);
	std::memcpy(&p.file[0], "MSSQLBAK", 8);
	Put32(p.file, 8, 2);
	Put32(p.file, 0x0C, flags);
	for (int i = 0; i < 20; i++) {
		p.file[0x18 + i] = static_cast<uint8_t>(0xA0 + i);
	}
	if (flags & 0x4) {
		// An encrypted header (E4, spec 087): the thumbprint's length before it, the wrapped key's after.
		Put32(p.file, 0x14, 20);
		Put32(p.file, 0x2C, 384);
	}
	PutTag(p.file, 4096, "SFMB");
	Put16(p.file, 4096 + 50, Xor16(p.file, 4096, 50));
	size_t logical = 0;
	while (logical < data.size()) {
		if (std::find(pad_before.begin(), pad_before.end(), p.block_physical.size()) != pad_before.end()) {
			// Spec 101 part 2 (E4): a pad block, kind 0x20, no output, to the next 4 KB boundary (one past it when
			// fewer than its 24 bytes are left): the next block 24 + its u16 bytes on. With `pad_size` one of that many
			// bytes to a boundary of 512 (BLOCKSIZE = 512), after another that leaves them.
			const auto pad_to = [&p](size_t to) {
				Bytes pad(to - p.file.size(), 0);
				pad[0] = 0x20;
				p.pad_physical.push_back(p.file.size());
				Put16(pad, 2, static_cast<uint16_t>(pad.size() - 24));
				p.file.insert(p.file.end(), pad.begin(), pad.end());
			};
			const size_t boundary = pad_size ? 512 : 4096;
			size_t to = (p.file.size() + boundary - 1) / boundary * boundary;
			if (to - p.file.size() < (pad_size ? pad_size + 28 : 24)) {
				to += boundary;
			}
			if (pad_size) {
				pad_to(to - pad_size);
			}
			pad_to(to);
		}
		const auto own = block_units.find(p.block_physical.size());
		const size_t block_units_here = own == block_units.end() ? units : own->second;
		size_t out = std::min<size_t>(block_units_here * 512, data.size() - logical);
		Bytes header(28, 0);
		// "Compressed" blocks here are the bytes XOR 0x5A, which the test's decoder reverses.
		header[0] = xor_compress ? 0x21 : 0x23;
		header[1] = static_cast<uint8_t>(out / 512);
		Put16(header, 2, static_cast<uint16_t>(out == 65536 ? 0 : out));
		p.block_physical.push_back(p.file.size());
		p.block_logical.push_back(logical);
		p.file.insert(p.file.end(), header.begin(), header.end());
		for (size_t i = 0; i < out; i++) {
			p.file.push_back(xor_compress ? static_cast<uint8_t>(data[logical + i] ^ 0x5A) : data[logical + i]);
		}
		logical += out;
	}
	if (index_blocks.empty()) {
		p.file.insert(p.file.end(), 4096, 0);  // no seek index: what follows the chain is not one
		return p;
	}
	// The seek index: u32 44, u32 0x00010001 at +24, u32 count at +28, entries from +40.
	Bytes index(40 + 16 * index_blocks.size(), 0);
	Put32(index, 0, 44);
	Put32(index, 24, 0x00010001);
	Put32(index, 28, static_cast<uint32_t>(index_blocks.size()));
	for (size_t i = 0; i < index_blocks.size(); i++) {
		Put64(index, 40 + 16 * i, p.block_logical[index_blocks[i]]);
		Put64(index, 48 + 16 * i, p.block_physical[index_blocks[i]]);
	}
	const uint64_t index_at = p.file.size();
	p.index_at = index_at;
	p.file.insert(p.file.end(), index.begin(), index.end());
	if (!tail) {
		p.file.insert(p.file.end(), 4096, 0);
		return p;
	}
	// The tail every sample has (E13): zeros to a record 16 bytes before a 4 KB boundary (u16 1,
	// u16 1, u32 entry count, u32 the distance back to the seek index less 8), then SFMB, a block
	// (the ESET), SFMB, a 4 KB page each, ending the file.
	while ((p.file.size() + 16) % 4096 != 0) {
		p.file.push_back(0);
	}
	Bytes record(16, 0);
	Put16(record, 0, 1);
	Put16(record, 2, 1);
	Put32(record, 4, static_cast<uint32_t>(index_blocks.size()));
	Put32(record, 8, static_cast<uint32_t>(p.file.size() - index_at - 8));
	p.file.insert(p.file.end(), record.begin(), record.end());
	const uint64_t tail_at = p.file.size();
	Bytes page(4096, 0);
	PutTag(page, 0, "SFMB");
	Put16(page, 50, Xor16(page, 0, 50));
	p.file.insert(p.file.end(), page.begin(), page.end());
	Bytes eset(4096, 0);
	eset[0] = 0x23;
	eset[1] = 1;
	Put16(eset, 2, 512);
	p.file.insert(p.file.end(), eset.begin(), eset.end());
	// The last SFMB names the tail's and the head's (u32 used at +56, u32 where the entries start at +60, u64 each,
	// the latest first).
	Bytes last = page;
	Put32(last, 52, 503);
	Put32(last, 56, 2);
	Put32(last, 60, 72);
	Put64(last, 72, tail_at);
	Put64(last, 80, 4096);
	p.file.insert(p.file.end(), last.begin(), last.end());
	return p;
}

}  // namespace

int main() {
	std::cout << "MSSQLBAK container (spec 085 task 4)" << std::endl;
	const Bytes data = DataSet();
	Check(data.size() % 512 == 0, "the synthetic data set is a whole number of 512-byte units");

	auto packed = Pack(data, 1, {10, 70, 140});
	MemoryAccess file("synthetic_comp.bak", packed.file.data(), packed.file.size());
	Check(IsContainer(file), "the magic marks a container");
	auto header = ReadContainerHeader(file);
	Check(header.compressed && !header.encrypted && header.algorithm == CompressionAlgorithm::MsXpress,
		  "flags 0x3: compressed with MS_XPRESS");

	auto chain = WalkChain(file, LocateFilemarks(file, 4096));
	Check(chain.block_count == packed.block_physical.size() && chain.logical_size == data.size(),
		  "the chain walk counts every block and the data set's length");
	bool spaced = chain.checkpoints.size() >= 2 && chain.checkpoints[0].logical == 0;
	for (size_t i = 1; i < chain.checkpoints.size(); i++) {
		spaced = spaced && chain.checkpoints[i].physical - chain.checkpoints[i - 1].physical >= (1u << 20);
	}
	Check(spaced, "checkpoints at least 64 blocks and 1 MiB apart (" + std::to_string(chain.checkpoints.size()) + ")");
	bool found_all = true;
	for (size_t i = 0; i < packed.block_logical.size(); i++) {
		const uint64_t first = packed.block_logical[i];
		const uint64_t last = (i + 1 < packed.block_logical.size() ? packed.block_logical[i + 1] : data.size()) - 1;
		auto a = FindBlock(file, chain, first);
		auto b = FindBlock(file, chain, last);
		found_all = found_all && a.physical == packed.block_physical[i] && b.physical == packed.block_physical[i];
	}
	Check(found_all, "FindBlock finds the first and the last byte of every block from its checkpoint");
	Check(!ErrorOf([&]() { FindBlock(file, chain, data.size()); }).empty(), "an offset past the data set is refused");

	{
		// The walk reads its headers in windows (task 16c: one 28-byte read a header was one range
		// request each on a remote file), and finds the chain a header at a time would.
		struct Counting : public RandomAccess {
			const RandomAccess &inner;
			mutable uint64_t reads = 0;
			explicit Counting(const RandomAccess &inner_p) : inner(inner_p) {}
			uint64_t Size() const override {
				return inner.Size();
			}
			void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override {
				reads++;
				inner.ReadAt(offset, dest, count);
			}
			const std::string &Name() const override {
				return inner.Name();
			}
		} counting(file);
		const auto counted_marks = LocateFilemarks(counting, 4096);
		counting.reads = 0;
		auto counted = WalkChain(counting, counted_marks);
		Check(file.Size() < (4 << 20) && counted.block_count == chain.block_count && counted.end == chain.end &&
				  counted.checkpoints.size() == chain.checkpoints.size() && counting.reads == 1,
			  "the chain walked in 4 MiB windows: " + std::to_string(counting.reads) + " reads for " +
				  std::to_string(chain.block_count) + " blocks");
		counting.reads = 0;
		auto found = FindBlock(counting, chain, packed.block_logical[100] + 7);
		Check(found.physical == packed.block_physical[100] && counting.reads == 1,
			  "a block found from its checkpoint in one window read (" + std::to_string(counting.reads) + ")");
	}

	auto index = ReadSeekIndex(file, chain);
	Check(index.size() == 3 && index[1].logical == 70 * 512 && index[1].physical == packed.block_physical[70],
		  "the seek index's three entries, each a block of the chain");

	{
		auto bad = packed;
		const size_t entry = chain.end + 48 + 16;  // the second entry's physical offset
		Put64(bad.file, entry, packed.block_physical[70] + 1);
		MemoryAccess f("bad_index.bak", bad.file.data(), bad.file.size());
		auto c = WalkChain(f, LocateFilemarks(f, 4096));
		Check(ErrorOf([&]() { ReadSeekIndex(f, c); }).find("names no block") != std::string::npos,
			  "a seek index entry that names no block is refused");
	}

	{
		// oluies's review of #927: the first block with an output, of a chain that starts with a pad and is too short
		// for a second checkpoint, walked or located from its tail.
		const auto padded = Pack(data, 128, {}, 0x3, false, false, {}, {0});
		MemoryAccess f("pad_first.bak", padded.file.data(), padded.file.size());
		const auto c = WalkChain(f, LocateFilemarks(f, 4096));
		ChainBlock first;
		Check(c.checkpoints.size() == 1 && c.checkpoints.front().output == 0 && FirstBlockWithOutput(f, c, first) &&
				  first.physical == padded.block_physical[0] && first.output > 0,
			  "a chain that starts with a pad: its first block with an output is the one after it");
		Check(FirstBlockWithOutput(file, chain, first) && first.physical == packed.block_physical[0],
			  "one that starts with none: its first block");
		const auto ended = Pack(data, 8, {3}, 0x3, false, true, {}, {0});
		MemoryAccess e("pad_first_tail.bak", ended.file.data(), ended.file.size());
		BlockChain t;
		std::vector<SeekEntry> entries;
		Check(OpenChainFromTail(e, LocateFilemarks(e, 4096), t, entries) && FirstBlockWithOutput(e, t, first) &&
				  first.physical == ended.block_physical[0],
			  "and of a chain located from its tail");
	}

	ContainerStream stream(file, chain, BlockDecoder());
	{
		Bytes all(data.size());
		stream.ReadAt(0, all.data(), all.size());
		Bytes middle(1500);
		stream.ReadAt(1000, middle.data(), middle.size());
		Check(all == data && std::memcmp(middle.data(), data.data() + 1000, 1500) == 0,
			  "the stream returns the data set, across block boundaries");
	}
	{
		// Spec 097 task 5: the data set read in order (a log tail), its file read ahead. The file is asked once, from
		// at or before the first read's block to no farther than the chain's end; before each read it is told where
		// the read's blocks start (FileAtOrBefore: reading nothing) and a length that reaches past their end, never
		// going back.
		struct Told : public InOrderReads {
			std::vector<std::pair<uint64_t, uint64_t>> &into;
			explicit Told(std::vector<std::pair<uint64_t, uint64_t>> &into_p) : into(into_p) {}
			void Before(uint64_t offset, uint64_t count) override {
				into.emplace_back(offset, count);
			}
		};
		struct Recording : public RandomAccess {
			const RandomAccess &inner;
			mutable std::vector<std::pair<uint64_t, uint64_t>> asked;
			mutable std::vector<std::pair<uint64_t, uint64_t>> told;
			mutable uint64_t reads = 0;
			explicit Recording(const RandomAccess &inner_p) : inner(inner_p) {}
			uint64_t Size() const override {
				return inner.Size();
			}
			void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override {
				reads++;
				inner.ReadAt(offset, dest, count);
			}
			const std::string &Name() const override {
				return inner.Name();
			}
			std::unique_ptr<InOrderReads> ReadInOrder(uint64_t from, uint64_t to) const override {
				asked.emplace_back(from, to);
				return std::unique_ptr<InOrderReads>(new Told(told));
			}
		} recording(file);
		ContainerStream fresh(recording, WalkChain(file, LocateFilemarks(file, 4096)), BlockDecoder());
		Check(fresh.FileAtOrBefore(packed.block_logical[100]) <= packed.block_physical[100] && recording.reads == 0,
			  "FileAtOrBefore past the walk: the walk's frontier, at or before the block, reading nothing");
		// From a block's start, in steps of 4 KiB.
		const size_t first_block = 20;
		const uint64_t from = packed.block_logical[first_block];
		const uint64_t to = data.size();
		auto ahead = fresh.ReadInOrder(from, to);
		Check(ahead && recording.asked.size() == 1 && recording.asked[0].first <= packed.block_physical[first_block] &&
				  recording.asked[0].second <= chain.end && recording.asked[0].second > packed.block_physical.back(),
			  "the file asked once to read in order, from at or before the first block to the chain's end");
		bool covered = true, ordered = true, same = true;
		Bytes buffer(4096);
		for (uint64_t at = from; ahead && at < to; at += buffer.size()) {
			const size_t n = static_cast<size_t>(std::min<uint64_t>(buffer.size(), to - at));
			ahead->Before(at, n);
			const auto &told = recording.told.back();
			const ChainBlock head = fresh.BlockOf(at);
			const ChainBlock tail = fresh.BlockOf(at + n - 1);
			covered =
				covered && told.first <= head.physical && tail.physical + 28 + tail.payload <= told.first + told.second;
			ordered =
				ordered && (recording.told.size() < 2 || told.first >= recording.told[recording.told.size() - 2].first);
			fresh.ReadAt(at, buffer.data(), n);
			same = same && std::memcmp(buffer.data(), data.data() + at, n) == 0;
		}
		Check(covered,
			  "each read's blocks inside what the file is told (" + std::to_string(recording.told.size()) + " reads)");
		Check(ordered && same, "told in order, the data set's bytes read");
		bool near = true;
		for (size_t i = 0; i < packed.block_logical.size(); i += 7) {
			const uint64_t at = fresh.FileAtOrBefore(packed.block_logical[i] + 1);
			near = near && at <= packed.block_physical[i] && packed.block_physical[i] - at <= (256 << 10) + (64 << 10);
		}
		Check(near, "walked: the mark before the block, within 256 KiB and a block of it");
		MemoryAccess bare("bare.bak", packed.file.data(), packed.file.size());
		ContainerStream unread(bare, chain, BlockDecoder());
		Check(!unread.ReadInOrder(from, to), "a file that reads nothing ahead (memory): nothing asked of the stream");
	}
	{
		// Readers on eight threads at once (the scan's tasks, PR 2e): each its own spans, across block
		// boundaries, every one equal to the data set's bytes. A fresh stream, so its recent blocks
		// and its chain's checkpoints are built under the readers.
		ContainerStream shared(file, WalkChain(file, LocateFilemarks(file, 4096)), BlockDecoder());
		std::atomic<int> wrong{0};
		std::vector<std::thread> readers;
		for (int t = 0; t < 8; t++) {
			readers.emplace_back([&, t]() {
				uint64_t seed = 0x9E3779B97F4A7C15ull * static_cast<uint64_t>(t + 1);
				Bytes got;
				for (int i = 0; i < 2000; i++) {
					seed = seed * 6364136223846793005ull + 1442695040888963407ull;
					const uint64_t at = (seed >> 11) % data.size();
					const size_t n =
						static_cast<size_t>(std::min<uint64_t>(1 + (seed >> 40) % 20000, data.size() - at));
					got.resize(n);
					shared.ReadAt(at, got.data(), n);
					if (std::memcmp(got.data(), data.data() + at, n) != 0) {
						wrong++;
					}
				}
			});
		}
		for (auto &r : readers) {
			r.join();
		}
		Check(wrong == 0, "eight threads reading at once each get the data set's bytes");
	}
	{
		auto layout = WalkMtfDataSet(stream, 4096);
		Check(!layout.has_tape && layout.blocks.front().type == "SSET" && layout.blocks.back().type == "MSLS",
			  "the data set walks from SSET to MSLS");
		auto set = ReadBackupSet(stream, layout);
		Check(set.backup_size == layout.Find("MSLS")->offset + 4096 && set.backup_name == "nightly" &&
				  set.kind == BackupKind::Full,
			  "its backup set: BackupSize is the MSLS offset plus the container's 4 KB filemark");
		Check(ErrorOf([&]() { WalkMtf(stream); }).find("not TAPE") != std::string::npos,
			  "a data set is not a family file");
	}
	{
		// A busy backup's MSLS is longer than the 4 KB filemark (E3 r1: 6 KB): BackupSize is not the
		// data set's length, which runs 2 KB past it.
		const Bytes busy = DataSet(6144);
		auto bp = Pack(busy, 8, {});
		MemoryAccess bf("busy.bak", bp.file.data(), bp.file.size());
		ContainerStream bs(bf, WalkChain(bf, LocateFilemarks(bf, 4096)), BlockDecoder());
		auto bl = WalkMtfDataSet(bs, 4096);
		auto bset = ReadBackupSet(bs, bl);
		Check(bl.Find("MSLS")->end - bl.Find("MSLS")->offset == 6144 && bset.backup_size == busy.size() - 2048,
			  "a 6 KB MSLS: BackupSize is 2 KB short of the data set's length, as HEADERONLY says of E3 r1");
	}
	{
		auto compressed = packed;
		compressed.file[packed.block_physical[3]] = 0x21;
		MemoryAccess f("compressed.bak", compressed.file.data(), compressed.file.size());
		ContainerStream s(f, WalkChain(f, LocateFilemarks(f, 4096)), BlockDecoder());
		Bytes buf(16);
		Check(ErrorOf([&]() { s.ReadAt(packed.block_logical[3], buf.data(), buf.size()); }).find("no decoder") !=
				  std::string::npos,
			  "a compressed block with no decoder is refused by name");
	}
	{
		auto v3 = packed;
		Put32(v3.file, 8, 3);
		MemoryAccess f("v3.bak", v3.file.data(), v3.file.size());
		Check(ErrorOf([&]() { ReadContainerHeader(f); }).find("container version 3") != std::string::npos,
			  "an unknown container version is refused by name");
		auto odd = packed;
		Put32(odd.file, 0x0C, 0x13);
		MemoryAccess g("flags.bak", odd.file.data(), odd.file.size());
		Check(ErrorOf([&]() { ReadContainerHeader(g); }).find("0x13") != std::string::npos,
			  "an unknown flag word is refused naming it");
		for (uint32_t flags : {0x85u, 0x1u, 0xC3u, 0x45u, 0x23u, 0x103u}) {
			auto x = Pack(data, 8, {}, flags);
			MemoryAccess xf("x.bak", x.file.data(), x.file.size());
			Check(!ErrorOf([&]() { ReadContainerHeader(xf); }).empty(),
				  "flags " + std::to_string(flags) + ": a combination not known, refused");
		}
		// Spec 087 E4b: 0x87 is encrypted and ZSTD; E4c: 0x2B / 0xAB / 0x2F, spec 101 E9: 0xAF / 0x6B (0x6F not seen),
		// E14: 0x1B / 0x1F, SQL Server 2016's and 2017's --
		// a TDE database's compressed backup, its wrapped DEK at 0x214.
		auto enc_zstd = Pack(data, 8, {}, 0x87);
		MemoryAccess ez("enc_zstd.bak", enc_zstd.file.data(), enc_zstd.file.size());
		const auto ezh = ReadContainerHeader(ez);
		Check(ezh.encrypted && ezh.algorithm == CompressionAlgorithm::Zstd && ezh.wrapped_key.size() == 384,
			  "flags 0x87: encrypted and ZSTD, a 384-byte wrapped key");
		for (uint32_t flags : {0x2Bu, 0xABu, 0x2Fu, 0xAFu, 0x6Bu, 0x6Fu, 0x1Bu, 0x1Fu}) {
			auto x = Pack(data, 8, {}, flags);
			MemoryAccess bare("tde.bak", x.file.data(), x.file.size());
			Check(ErrorOf([&]() { ReadContainerHeader(bare); }).find("TDE certificate's thumbprint of 0 bytes") !=
					  std::string::npos,
				  "flags " + std::to_string(flags) +
					  ": a TDE database's compressed backup with no DEK at 0x214 is refused");
			Put32(x.file, 0x214, 20);
			Put32(x.file, 0x214 + 24, 384);
			MemoryAccess xf("tde.bak", x.file.data(), x.file.size());
			const auto th = ReadContainerHeader(xf);
			Check(th.tde && th.compressed && th.wrapped_dek.size() == 384 && th.encrypted == ((flags & 0x4) != 0) &&
					  (th.algorithm == CompressionAlgorithm::Zstd) == ((flags & 0x80) != 0) &&
					  (th.algorithm == CompressionAlgorithm::QatDeflate) == ((flags & 0x40) != 0),
				  "flags " + std::to_string(flags) + ": a TDE database's compressed backup, its 384-byte wrapped DEK");
		}
		for (uint32_t flags : {0x43u, 0x47u}) {
			auto x = Pack(data, 8, {}, flags);
			MemoryAccess xf("qat.bak", x.file.data(), x.file.size());
			const auto qh = ReadContainerHeader(xf);
			Check(qh.algorithm == CompressionAlgorithm::QatDeflate && qh.encrypted == (flags == 0x47) && !qh.tde,
				  "flags " + std::to_string(flags) + ": QAT_DEFLATE");
		}
		auto no_length = Pack(data, 8, {}, 0x7);
		Put32(no_length.file, 0x14, 0);
		MemoryAccess nl("nl.bak", no_length.file.data(), no_length.file.size());
		Check(ErrorOf([&]() { ReadContainerHeader(nl); }).find("thumbprint of 0 bytes") != std::string::npos,
			  "an encrypted header whose thumbprint is not 20 bytes is refused");
		auto only_encrypted = Pack(data, 8, {}, 0x5);
		MemoryAccess oe("enc_only.bak", only_encrypted.file.data(), only_encrypted.file.size());
		auto oh = ReadContainerHeader(oe);
		Check(oh.encrypted && !oh.compressed && oh.algorithm == CompressionAlgorithm::None,
			  "flags 0x5: encrypted, not compressed");
		auto zstd = Pack(data, 8, {}, 0x83);
		MemoryAccess z("zstd.bak", zstd.file.data(), zstd.file.size());
		Check(ReadContainerHeader(z).algorithm == CompressionAlgorithm::Zstd, "flags 0x83: ZSTD");
		auto enc = Pack(data, 8, {}, 0x7);
		MemoryAccess en("enc.bak", enc.file.data(), enc.file.size());
		auto eh = ReadContainerHeader(en);
		Check(
			eh.encrypted && eh.compressed && eh.encryptor_thumbprint[0] == 0xA0 && eh.encryptor_thumbprint[19] == 0xB3,
			"flags 0x7: encrypted and compressed, the thumbprint at 0x18");
		Check(ReadSeekIndex(z, WalkChain(z, LocateFilemarks(z, 4096))).empty(),
			  "zeros after the chain: no seek index, no error");
	}
	{
		// The decode path: XOR-"compressed" blocks, and a decoder that fails once.
		auto x = Pack(data, 4, {}, 0x3, true);
		MemoryAccess xf("xor.bak", x.file.data(), x.file.size());
		int calls = 0;
		BlockDecoder decoder = [&calls](const uint8_t *in, size_t n, uint8_t *out, size_t out_size) {
			if (++calls == 1) {
				throw FormatError("decoder: a failure on the first block");
			}
			if (n != out_size) {
				throw FormatError("decoder: sizes differ");
			}
			for (size_t i = 0; i < n; i++) {
				out[i] = in[i] ^ 0x5A;
			}
		};
		ContainerStream xs(xf, WalkChain(xf, LocateFilemarks(xf, 4096)), decoder);
		Bytes buf(3000);
		auto first = ErrorOf([&]() { xs.ReadAt(100, buf.data(), buf.size()); });
		xs.ReadAt(100, buf.data(), buf.size());
		Check(first.find("first block") != std::string::npos && std::memcmp(buf.data(), data.data() + 100, 3000) == 0,
			  "a decoder's failure caches nothing: the next read decodes and returns the data set");
	}
	{
		auto big = Pack(data, 128, {});	 // 65536-byte blocks: the length field 0 means 65536
		MemoryAccess bf("big.bak", big.file.data(), big.file.size());
		auto bc = WalkChain(bf, LocateFilemarks(bf, 4096));
		ContainerStream bs(bf, bc, BlockDecoder());
		Bytes all(data.size());
		bs.ReadAt(0, all.data(), all.size());
		Check(bc.block_count == (data.size() + 65535) / 65536 && all == data,
			  "a payload length of 0 is a 65536-byte block");
	}
	{
		auto cut = packed;
		cut.file.resize(packed.block_physical[5] + 40);
		MemoryAccess f("cut.bak", cut.file.data(), cut.file.size());
		Check(ErrorOf([&]() { WalkChain(f, LocateFilemarks(f, 4096)); }).find("runs past the end") != std::string::npos,
			  "a block whose payload runs past the end of the file is refused");
	}

	{
		// The chain located from its tail (E13, DQ-41): the same data set, its index entries as
		// checkpoints, reads that walk a span only as far as they read, keeping marks as they go.
		const size_t blocks = packed.block_physical.size();
		auto tailed = Pack(data, 1, {10, 70, blocks - 3}, 0x3, false, true);
		MemoryAccess t("tailed.bak", tailed.file.data(), tailed.file.size());
		auto walked = WalkChain(t, LocateFilemarks(t, 4096));
		BlockChain located;
		std::vector<SeekEntry> seek;
		const bool found = OpenChainFromTail(t, LocateFilemarks(t, 4096), located, seek);
		auto walked_seek = ReadSeekIndex(t, walked);
		bool same_seek = found && seek.size() == walked_seek.size();
		for (size_t i = 0; same_seek && i < seek.size(); i++) {
			same_seek = seek[i].logical == walked_seek[i].logical && seek[i].physical == walked_seek[i].physical;
		}
		Check(found && located.logical_size == data.size() && located.end == walked.end && same_seek &&
				  located.checkpoints.size() == 4 && located.block_count == 0,
			  "a chain located from its tail: the data set's size and end, the seek entries, four checkpoints");
		ContainerStream ts(t, located, BlockDecoder());
		{
			// The first read of a span walks it only to its block (review of PR 2e: the open read the
			// whole of pass 1 when a span was walked to its end).
			Bytes first(512);
			ts.ReadAt(0, first.data(), first.size());
			Check(ts.WalkedBytes() == tailed.block_physical[1] - tailed.block_physical[0] &&
					  std::equal(first.begin(), first.end(), data.begin()),
				  "a read of the first block walks the first block only (" + std::to_string(ts.WalkedBytes()) +
					  " bytes)");
		}
		Bytes all(data.size());
		ts.ReadAt(0, all.data(), all.size());
		Check(all == data, "a stream on the located chain reads the whole data set");
		Check(ts.WalkedBytes() == walked.end - tailed.block_physical[0] &&
				  ts.MarkCount() <= 4 + tailed.file.size() / (256 << 10) + 4,
			  "the whole data set read: every span walked, a mark per 256 KiB at most (" +
				  std::to_string(ts.MarkCount()) + " marks)");
		// Every block located where a full walk finds it, the chain itself unchanged (PR 2e).
		bool every_block = ts.Chain().checkpoints.size() == 4;
		for (size_t i = 0; every_block && i < tailed.block_physical.size(); i++) {
			const auto b = ts.BlockOf(tailed.block_logical[i]);
			every_block =
				b.physical == tailed.block_physical[i] && b.logical == tailed.block_logical[i] &&
				b.output == (i + 1 < tailed.block_logical.size() ? tailed.block_logical[i + 1] : data.size()) -
								tailed.block_logical[i];
		}
		Check(every_block,
			  "every block located from its span as a full walk finds it, the chain's checkpoints unchanged");
		auto layout = WalkMtfDataSet(ts, 4096);
		Check(layout.Find("SSET") && layout.Find("MSLS"), "the MTF walk of the data set runs on the located chain");
		{
			// Reads out of order on a fresh stream (forward, back, across checkpoints, the last block
			// then the first): each walks from the nearest mark, or the thread's last block, before it.
			ContainerStream rs(t, located, BlockDecoder());
			const uint64_t n = data.size();
			const uint64_t at[] = {n / 2, n / 2 + 700, n / 4, n - 600, 0, n / 3, n / 2 - 1, n - 1};
			bool same = true;
			for (uint64_t a : at) {
				const size_t count = static_cast<size_t>(std::min<uint64_t>(512, n - a));
				Bytes got(count);
				rs.ReadAt(a, got.data(), count);
				same = same && std::equal(got.begin(), got.end(), data.begin() + static_cast<std::ptrdiff_t>(a));
			}
			Check(same, "reads out of order give the data set's bytes (walks from the marks and the last block)");
		}
		{
			// Eight threads on a fresh stream of the located chain, whose spans are long (one between
			// entries 10 and 70, one past 70): each reads its stretch in order, then at random, while
			// the others walk the spans on (the lock-free walk from a thread's last block and the walk
			// on under a span's lock side by side).
			ContainerStream shared(t, located, BlockDecoder());
			std::atomic<int> wrong{0};
			std::vector<std::thread> readers;
			const uint64_t n = data.size();
			for (int k = 0; k < 8; k++) {
				readers.emplace_back([&, k]() {
					uint64_t seed = 0x9E3779B97F4A7C15ull * static_cast<uint64_t>(k + 1);
					Bytes got(700);
					for (uint64_t at = n / 8 * k; at + got.size() <= n / 8 * (k + 1); at += 650) {
						shared.ReadAt(at, got.data(), got.size());
						if (!std::equal(got.begin(), got.end(), data.begin() + static_cast<std::ptrdiff_t>(at))) {
							wrong++;
						}
					}
					for (int i = 0; i < 500; i++) {
						seed = seed * 6364136223846793005ull + 1442695040888963407ull;
						const uint64_t at = (seed >> 11) % (n - got.size());
						shared.ReadAt(at, got.data(), got.size());
						if (!std::equal(got.begin(), got.end(), data.begin() + static_cast<std::ptrdiff_t>(at))) {
							wrong++;
						}
					}
				});
			}
			for (auto &reader : readers) {
				reader.join();
			}
			Check(wrong == 0, "eight threads on the located chain, in order and at random: the data set's bytes");
		}
		{
			// A header in the middle of a span that is no block's: the read that walks to it is refused
			// naming it, and so is the next (the span stays walked up to it).
			auto broken = tailed.file;
			broken[static_cast<size_t>(tailed.block_physical[40])] = 0x55;
			MemoryAccess br("broken.bak", broken.data(), broken.size());
			ContainerStream bs(br, located, BlockDecoder());
			Bytes byte(1);
			const auto first = ErrorOf([&]() { bs.ReadAt(tailed.block_logical[45], byte.data(), 1); });
			const auto second = ErrorOf([&]() { bs.ReadAt(tailed.block_logical[45], byte.data(), 1); });
			Bytes before(512);
			bs.ReadAt(tailed.block_logical[39], before.data(), before.size());
			Check(first.find("no block of the chain where its span") != std::string::npos && first == second &&
					  std::equal(before.begin(), before.end(),
								 data.begin() + static_cast<std::ptrdiff_t>(tailed.block_logical[39])),
				  "a header mid-span that is no block's: refused, again on the next read; the blocks before it read");
		}

		Check(!OpenChainFromTail(file, LocateFilemarks(file, 4096), located, seek),
			  "a container without the tail: not located (walk it)");
		auto long_trailer = Pack(data, 1, {10, 70, 140}, 0x3, false, true);
		MemoryAccess lt("long_trailer.bak", long_trailer.file.data(), long_trailer.file.size());
		bool long_located = true;
		const auto long_error =
			ErrorOf([&]() { long_located = OpenChainFromTail(lt, LocateFilemarks(lt, 4096), located, seek); });
		Check(!long_located && long_error.empty(),
			  "a last entry thousands of blocks before the end: not located (walk the chain), not an error");
		{
			// An entry's data-set offset a block too high: the blocks walked from the checkpoint before
			// it do not land on it at that offset, and the read that crosses it says so. (One too low
			// is the walk's to catch at open: in a real container the entries are the pass
			// boundaries, where the MTF walk reads a DBLK and checks it; and every page read checks
			// its header's page id, D4.)
			auto shifted = tailed.file;
			Put64(shifted, static_cast<size_t>(walked.end) + 40 + 16, tailed.block_logical[70] + 512);
			MemoryAccess sh("shifted.bak", shifted.data(), shifted.size());
			BlockChain sc;
			std::vector<SeekEntry> ss;
			Check(OpenChainFromTail(sh, LocateFilemarks(sh, 4096), sc, ss),
				  "  (the shifted entry is not caught at open)");
			ContainerStream shifted_stream(sh, sc, BlockDecoder());
			Bytes byte(1);
			Check(ErrorOf([&]() {
					  shifted_stream.ReadAt(tailed.block_logical[70], byte.data(), 1);
				  }).find("do not reach the checkpoint") != std::string::npos,
				  "a seek entry at the wrong data-set offset: refused where a walk reaches it");
			Check(ErrorOf([&]() {
					  shifted_stream.ReadAt(tailed.block_logical[70], byte.data(), 1);
				  }).find("do not reach the checkpoint") != std::string::npos,
				  "the same read again: refused again (a walk that threw leaves its span to be walked on)");
			auto huge = tailed.file;
			Put64(huge, static_cast<size_t>(walked.end) + 40 + 32, uint64_t(1) << 62);
			MemoryAccess hu("huge.bak", huge.data(), huge.size());
			Check(ErrorOf([&]() {
					  OpenChainFromTail(hu, LocateFilemarks(hu, 4096), sc, ss);
				  }).find("more than the blocks before it can hold") != std::string::npos,
				  "a seek entry claiming more data than its blocks can hold is refused");
		}
		auto miscount = tailed.file;
		Put32(miscount, miscount.size() - 12304 + 4, 4);
		MemoryAccess mc("miscount.bak", miscount.data(), miscount.size());
		Check(!OpenChainFromTail(mc, LocateFilemarks(mc, 4096), located, seek),
			  "a tail record whose count disagrees with the seek index: not located");
		auto bad_entry = tailed.file;
		const size_t index_at = static_cast<size_t>(walked.end);
		Put64(bad_entry, index_at + 48 + 16, tailed.block_physical[70] + 1);  // entry 1: not a block's header
		MemoryAccess be("bad_entry.bak", bad_entry.data(), bad_entry.size());
		Check(ErrorOf([&]() {
				  OpenChainFromTail(be, LocateFilemarks(be, 4096), located, seek);
			  }).find("names no block") != std::string::npos,
			  "a seek entry that names no block header is refused");
	}

	{
		// The media label: a compressed backup keeps its TAPE block in its header, a chain block at
		// 0x1E0 with 4 KB of output (task 9). Here the "compression" is a copy padded with zeros.
		Options o;
		auto image = BuildImage(o);
		MemoryAccess plain("image", image.data(), image.size());
		// The TAPE block's bytes up to its SPAD stream's header: the rest is padding, zeros once decoded.
		const auto plain_layout = WalkMtf(plain);
		const auto &tape_block = plain_layout.blocks.front();
		const uint64_t tape_end = tape_block.streams.back().header_offset + 22;
		auto labelled = packed.file;
		Bytes header(28, 0);
		header[0] = 0x21;
		header[1] = 8;
		Put16(header, 2, static_cast<uint16_t>(tape_end));
		std::memcpy(&labelled[0x1E0], header.data(), header.size());
		std::memcpy(&labelled[0x1E0 + 28], image.data(), static_cast<size_t>(tape_end));
		MemoryAccess lf("labelled.bak", labelled.data(), labelled.size());
		BlockDecoder pad = [](const uint8_t *in, size_t n, uint8_t *out, size_t m) {
			std::memset(out, 0, m);
			std::memcpy(out, in, std::min(n, m));
		};
		auto tape = ReadContainerTape(lf, pad);
		MemoryAccess label("label", tape.data(), tape.size());
		auto layout = WalkMtfTape(label);
		BackupSetHeader set;
		ReadMediaFields(label, layout, set);
		Check(tape.size() == 4096 && set.family_count == 2 && set.family_sequence_number == 1,
			  "the media label in the container's header: its TAPE block and RAID stream (family 1 of 2)");
		Check(ErrorOf([&]() { ReadContainerTape(file, pad); }).find("media label") != std::string::npos,
			  "a container header without the media label block is refused by name");
		// The layout unit is the label's soft filemark block size × 512 (BLOCKSIZE, 2026-11-29): 4 KB here; a power
		// of 2 from 512 to 65536, as BACKUP takes it (3253), else refused by name.
		Check(ContainerBlockSize(tape) == 4096, "the label's block size: 8 × 512");
		{
			auto t = tape;
			const uint16_t blocks = 128;
			std::memcpy(t.data() + 64, &blocks, 2);
			Check(ErrorOf([&]() { ContainerBlockSize(t); }).find("the media label's block holds 4096") !=
					  std::string::npos,
				  "a block size the label's own block does not have: refused by name");
			t.resize(65536);
			Check(ContainerBlockSize(t) == 65536, "64 KB, the label's block 64 KB too: taken");
			// Spec 101 E17: the label takes 1 KB at least, two blocks at 512 bytes.
			const uint16_t one = 1;
			std::memcpy(t.data() + 64, &one, 2);
			t.resize(1024);
			Check(ContainerBlockSize(t) == 512, "512 bytes, the label's block two of them: taken");
			const uint16_t two = 2;
			std::memcpy(t.data() + 64, &two, 2);
			Check(ContainerBlockSize(t) == 1024, "1 KB, the label's block one of them: taken");
			std::memcpy(t.data() + 64, &one, 2);
			t.resize(512);
			Check(ErrorOf([&]() { ContainerBlockSize(t); }).find("the media label's block holds 512") !=
					  std::string::npos,
				  "512 bytes and a label of one block: refused by name");
		}
		for (uint16_t blocks : {uint16_t(0), uint16_t(48), uint16_t(256)}) {
			auto t = tape;
			std::memcpy(t.data() + 64, &blocks, 2);
			Check(ErrorOf([&]() { ContainerBlockSize(t); }).find("not a power of 2 from 512 to 65536") !=
					  std::string::npos,
				  "block size " + std::to_string(blocks * 512u) + " refused by name");
		}
	}

	{
		// The committed containers in 4 / 16 / 64 KB blocks (test/data/backup/blocksize, SQL Server 2025): the head's
		// and the tail's SFMB from the last SFMB's entries, the chain one block after the head, located from its
		// tail -- no walk -- and the same data set as the walk finds.
		const char *dir = "test/data/backup/blocksize/";
		for (const char *name : {"bs_full_4k.bak", "bs_full_16k.bak", "bs_full_64k.bak", "bs_zstd_64k.bak"}) {
			std::ifstream in(std::string(dir) + name, std::ios::binary);
			const Bytes bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			if (bytes.empty()) {
				Check(false, std::string(name) + ": read (run from the repository's root)");
				continue;
			}
			MemoryAccess f(name, bytes.data(), bytes.size());
			const uint32_t block_size = name[8] == '4' ? 4096 : name[8] == '1' ? 16384 : 65536;
			const auto marks = LocateFilemarks(f, block_size);
			BlockChain located;
			std::vector<SeekEntry> seek;
			const bool found = OpenChainFromTail(f, marks, located, seek);
			const auto walked = WalkChain(f, marks);
			Check(marks.head == block_size && marks.tail > marks.head && found && located.start == 2 * block_size &&
					  located.logical_size == walked.logical_size && located.end == walked.end,
				  std::string(name) +
					  ": head SFMB one block in, the tail named by the last SFMB, the chain located "
					  "from its tail as the walk finds it");
		}
	}
	{
		// Spec 101 E17: containers in 512-byte blocks (test/data/backup/blocksize_512, SQL Server 2025): the head's
		// SFMB two, three (TDE) or four (encrypted, stored) blocks in, listed by the last one and found with it cut
		// off.
		const std::string dir = "test/data/backup/blocksize_512/";
		for (const auto &sample : {std::make_pair("s512_full_x.bak", 1024u), std::make_pair("s512_tde_x.bak", 1536u),
								   std::make_pair("s512_diff_enc.bak", 2048u)}) {
			const std::string name = sample.first;
			std::ifstream in(dir + name, std::ios::binary);
			const Bytes bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			if (bytes.empty()) {
				Check(false, name + ": read (run from the repository's root)");
				continue;
			}
			MemoryAccess f(name, bytes.data(), bytes.size());
			const auto marks = LocateFilemarks(f, 512);
			BlockChain located;
			std::vector<SeekEntry> seek;
			const bool found = OpenChainFromTail(f, marks, located, seek);
			const auto walked = WalkChain(f, marks);
			Check(marks.listed && marks.head == sample.second && found && located.start == marks.head + 512 &&
					  located.logical_size == walked.logical_size && located.end == walked.end,
				  name + ": 512-byte blocks, its head's SFMB, the chain located from its tail as walked");
			MemoryAccess cut(name, bytes.data(), bytes.size() - 512);
			const auto cut_marks = LocateFilemarks(cut, 512);
			Check(!cut_marks.listed && cut_marks.head == sample.second && WalkChain(cut, cut_marks).end == walked.end,
				  name + " cut short: its head's SFMB found, its chain walked");
			// Without its key: the label's 1 KB is of either size.
			const bool tde = sample.second == 1536;
			Check(
				ErrorOf([&]() { CheckPositionInClear(f, tde, 1); }).empty() &&
					ErrorOf([&]() { CheckPositionInClear(cut, tde, 1); }).empty() &&
					ErrorOf([&]() { CheckPositionInClear(f, tde, 2); }).find("holds 1 backup set") != std::string::npos,
				name + ": a position checked in clear");
		}
	}
	{
		// Spec 101 E17, synthetic: a media label of 1 KB is of 512-byte blocks or of 1 KB ones, and the head's SFMB
		// stands past the label, up to 3 KB in (a TDE database's of long media names, stored: kind 0x63); whole and cut
		// short, no key.
		struct Head {
			uint32_t block;
			uint32_t at;
			bool tde;
		};
		for (const Head &c : {Head{1024, 1024, false}, Head{1024, 2048, false}, Head{1024, 3072, true},
							  Head{512, 1024, false}, Head{512, 2560, true}}) {
			const uint32_t tail = 8192, last = tail + 2 * c.block;
			Bytes b(last + c.block, 0);
			std::memcpy(&b[0], "MSSQLBAK", 8);
			Put32(b, 8, 2);
			Put32(b, 0x0C, c.tde ? 0x2B : 0x3);
			const size_t label = c.tde ? 0x438 : 0x1E0;
			b[label] = c.tde ? 0x63 : 0x21;
			b[label + 1] = 2;
			Put16(b, label + 2, c.tde ? 1024 : 256);
			Put32(b, label + 20, c.tde ? 1024 : 0);
			for (const uint32_t at : {c.at, tail, last}) {
				PutTag(b, at, "SFMB");
				Put16(b, at + 50, Xor16(b, at, 50));
			}
			Put32(b, last + 52, (c.block - 72) / 8);
			Put32(b, last + 56, 2);
			Put32(b, last + 60, 72);
			Put64(b, last + 72, tail);
			Put64(b, last + 80, c.at);
			const std::string what =
				std::to_string(c.block) + "-byte blocks, the head's SFMB at " + std::to_string(c.at) + ": ";
			MemoryAccess f("label_1k.bak", b.data(), b.size());
			MemoryAccess cut("label_1k_cut.bak", b.data(), last);
			const auto marks = LocateFilemarks(f, c.block);
			const auto cut_marks = LocateFilemarks(cut, c.block);
			Check(marks.listed && marks.head == c.at && marks.tail == tail, what + "listed");
			Check(!cut_marks.listed && cut_marks.head == c.at, what + "found in a file cut short");
			Check(ErrorOf([&]() { CheckPositionInClear(f, c.tde, 1); }).empty() &&
					  ErrorOf([&]() { CheckPositionInClear(cut, c.tde, 1); }).empty() &&
					  ErrorOf([&]() { CheckPositionInClear(f, c.tde, 2); }).find("holds 1 backup set") !=
						  std::string::npos,
				  what + "a position checked in clear");
		}
	}
	{
		// A last SFMB that names nothing (its list out of the block, a wrapping offset), or no last SFMB: the head
		// found as the first SFMB one block in, no tail (the chain walked); no SFMB one or two blocks in: refused.
		const size_t blocks = 200;
		auto t = Pack(DataSet(), 1, {10, 70, blocks - 3}, 0x3, false, true);
		Bytes bad = t.file;
		Put32(bad, bad.size() - 4096 + 60, 0xFFFFFFF8u);
		MemoryAccess bf("bad_last.bak", bad.data(), bad.size());
		const auto marks = LocateFilemarks(bf, 4096);
		Check(marks.head == 4096 && marks.tail == 0, "a last SFMB whose list offset wraps: the head, no tail");
		Bytes cut(t.file.begin(), t.file.end() - 4096 * 3);
		MemoryAccess cf("cut.bak", cut.data(), cut.size());
		const auto cut_marks = LocateFilemarks(cf, 4096);
		BlockChain c;
		std::vector<SeekEntry> cs;
		Check(cut_marks.head == 4096 && cut_marks.tail == 0 && !OpenChainFromTail(cf, cut_marks, c, cs),
			  "a file cut short: the head, no tail, not located (walked)");
		Bytes none = t.file;
		none[4096] = 'X';
		MemoryAccess nf("none.bak", none.data(), none.size());
		Check(
			ErrorOf([&]() { LocateFilemarks(nf, 16384); }).find("no SFMB where its head's stands") != std::string::npos,
			"no SFMB where the head's may stand: refused by name");
	}

	{
		// Spec 097 D1 / D2, the strictness fixture: a chain of fake block headers planted in stored blocks' payload
		// (row bytes a writer to the source database chose: a stored block carries them verbatim). Each fake header
		// sits D bytes into a real block's payload, so the fakes chain with the real stride, each fake group's pages
		// in the real pages' bodies. A probe from inside the planted blocks (resync, the default) takes the fake
		// chain -- documented; the chain walked (strict_layout) reads the real data set, the planted bytes as data.
		constexpr size_t D = 100;
		constexpr size_t PLANTED = 6;
		Bytes data = DataSet();
		data.resize((data.size() + 65535) / 65536 * 65536, 0);
		const size_t first_planted = data.size() / 65536;
		for (size_t k = 0; k < PLANTED + 1; k++) {
			Bytes group(65536, 0);
			for (uint32_t u = 0; u < 8; u++) {
				uint8_t *real = group.data() + u * 8192;
				real[0] = 1;
				real[1] = 1;
				const uint32_t page_id = static_cast<uint32_t>((2000 + k) * 8 + u);
				const uint16_t file_id = 1;
				std::memcpy(real + 32, &page_id, 4);
				std::memcpy(real + 36, &file_id, 2);
			}
			if (k < PLANTED) {
				uint8_t *fake = group.data() + D;
				fake[0] = 0x23;
				fake[1] = 128;
				for (uint32_t u = 0; u < 8; u++) {
					uint8_t *page = fake + 28 + u * 8192;
					page[0] = 1;
					page[1] = 1;
					const uint32_t page_id = static_cast<uint32_t>((1000 + k) * 8 + u);
					const uint16_t file_id = 7;
					std::memcpy(page + 32, &page_id, 4);
					std::memcpy(page + 36, &file_id, 2);
				}
			}
			data.insert(data.end(), group.begin(), group.end());
		}
		auto planted = Pack(data, 128, {});
		MemoryAccess pf("planted.bak", planted.file.data(), planted.file.size());
		auto chain = WalkChain(pf, LocateFilemarks(pf, 4096));
		ContainerStream walked(pf, chain, BlockDecoder());
		Bytes read(data.size());
		walked.ReadAt(0, read.data(), read.size());
		Check(read == data, "planted headers, the chain walked (strict_layout): the real data set, fakes as data");

		size_t block = 0;
		while (block < planted.block_logical.size() && planted.block_logical[block] != first_planted * 65536) {
			block++;
		}
		if (block + 3 >= planted.block_physical.size()) {
			Check(false, "planted headers: the planted blocks where Pack put them");
			return 1;
		}
		const uint64_t real_header = planted.block_physical[block];
		ContainerPassMedium medium(pf, real_header, chain.end, chain.end, BlockDecoder());
		PassSample fake;
		uint64_t resumed = 0;
		// A probe's block is the fourth of four chained headers: the fourth fake, in the fourth planted block.
		const bool took = medium.Probe(real_header + 28 + 1, chain.end, fake, resumed);
		Check(took && fake.position == planted.block_physical[block + 3] + 28 + D && fake.extent.file == 7 &&
				  fake.extent.extent == 1003,
			  "planted headers, a probe from inside the planted block (resync): the fake chain taken (documented)");
		PassSample real;
		Check(medium.Probe(real_header, chain.end, real, resumed) &&
				  real.position == planted.block_physical[block + 3] && real.extent.file == 1 &&
				  real.extent.extent == 2003,
			  "planted headers, a probe from a real header: the real block");
	}

	{
		// Stored blocks whose pages hold `21 0b 00 00` at one place, as the id of a LOB value put it in every page of a
		// columnstore's segment and of a heap (2026-12-28): read as headers, compressed blocks of 64 KB each that
		// decode to 5632 bytes, they chain at the real blocks' step. None is one, so a probe finds the real chain,
		// wherever it starts.
		Bytes data;
		for (uint32_t k = 0; k < 12; k++) {
			Bytes group(65536, 0);
			for (uint32_t u = 0; u < 8; u++) {
				uint8_t *page = group.data() + u * 8192;
				page[0] = 1;
				page[1] = 1;
				const uint32_t page_id = (3000 + k) * 8 + u;
				const uint16_t file_id = 1;
				std::memcpy(page + 32, &page_id, 4);
				std::memcpy(page + 36, &file_id, 2);
				page[200] = 0x21;
				page[201] = 0x0B;
			}
			data.insert(data.end(), group.begin(), group.end());
		}
		auto alike = Pack(data, 128, {});
		MemoryAccess af("alike.bak", alike.file.data(), alike.file.size());
		auto chain = WalkChain(af, LocateFilemarks(af, 4096));
		const uint64_t begin = alike.block_physical[0];
		ContainerPassMedium medium(af, begin, chain.end, chain.end, BlockDecoder());
		size_t found = 0;
		std::string error;
		for (uint64_t at = 1; at < 65536; at += 1021) {
			PassSample sample;
			uint64_t resumed = 0;
			error += ErrorOf([&]() {
				found += medium.Probe(begin + at, chain.end, sample, resumed) &&
						 sample.position == alike.block_physical[4] && sample.extent.extent == 3004;
			});
		}
		Check(found == 65 && error.empty(), "stored blocks alike at a header's place: " + std::to_string(found) +
												" of 65 probes on the real chain" + error);
	}

	{
		// Spec 097 D1, the review of PR 1 (finding 2): what a scan gets, at PassSearch::Find's level, from a chain
		// planted with COMPRESSED fake blocks (0x21: any length, so four chained fake headers and a payload that
		// decodes to a whole group take 130 bytes of a row). 401 stored groups name extents 1:1000 .. 1:1400; groups
		// 192 .. 223 are an attacker's value (pages of their own extents, a stored block's bytes verbatim) whose every
		// page body holds the plant: three 4-byte fake blocks, then one whose 6 bytes name the victim, 1:1350. The
		// decoder stands in for MS_XPRESS / ZSTD: a 6-byte payload is a group of 8 pages of the extent it names, each
		// body "FORGED" (the real blocks are stored: nothing else reaches it). The search's first probe lands inside
		// the value (bisection: the middle of block 200), so the default (resync) answers with the forged group, which
		// passes what a page read checks later (page ids, file); the walk (strict_layout) reads the real one. What the
		// default reads here is the owner's accepted risk of D1 (review of #694), documented in backups.md.
		constexpr uint32_t FIRST = 1000;
		constexpr uint32_t GROUPS = 401;
		constexpr uint32_t VALUE_FROM = 192;
		constexpr uint32_t VALUE_TO = 224;
		constexpr uint32_t VICTIM = 1350;
		auto page_named = [](uint8_t *page, uint16_t file, uint32_t id, const char *body) {
			page[0] = 1;
			page[1] = 1;
			std::memcpy(page + 32, &id, 4);
			std::memcpy(page + 36, &file, 2);
			std::memcpy(page + 96, body, std::strlen(body));
		};
		Bytes data = DataSet();
		data.resize((data.size() + 65535) / 65536 * 65536, 0);
		const size_t units_offset = data.size();
		for (uint32_t g = 0; g < GROUPS; g++) {
			Bytes group(65536, 0);
			for (uint32_t u = 0; u < 8; u++) {
				uint8_t *page = group.data() + u * 8192;
				page_named(page, 1, (FIRST + g) * 8 + u, "REAL");
				if (g < VALUE_FROM || g >= VALUE_TO) {
					continue;
				}
				uint8_t *at = page + 104;
				for (int k = 0; k < 3; k++, at += 32) {
					at[0] = 0x21;  // compressed, 1 unit, a 4-byte payload
					at[1] = 1;
					at[2] = 4;
				}
				at[0] = 0x21;  // compressed, 128 units (one group), a 6-byte payload
				at[1] = 128;
				at[2] = 6;
				const uint16_t file = 1;
				const uint32_t extent = VICTIM;
				std::memcpy(at + 28, &file, 2);
				std::memcpy(at + 30, &extent, 4);
			}
			data.insert(data.end(), group.begin(), group.end());
		}
		BlockDecoder forger = [&](const uint8_t *in, size_t n, uint8_t *out, size_t m) {
			if (n != 6 || m != 65536) {
				throw FormatError("the toy decoder: not a forged group");
			}
			uint16_t file;
			uint32_t extent;
			std::memcpy(&file, in, 2);
			std::memcpy(&extent, in + 2, 4);
			std::memset(out, 0, m);
			for (uint32_t u = 0; u < 8; u++) {
				page_named(out + u * 8192, file, extent * 8 + u, "FORGED");
			}
		};
		auto packed_value = Pack(data, 128, {});
		MemoryAccess vf("forged.bak", packed_value.file.data(), packed_value.file.size());
		const auto chain = WalkChain(vf, LocateFilemarks(vf, 4096));
		size_t first_block = 0;
		while (first_block < packed_value.block_logical.size() &&
			   packed_value.block_logical[first_block] != units_offset) {
			first_block++;
		}
		if (first_block + GROUPS != packed_value.block_physical.size()) {
			Check(false, "forged compressed blocks: one stored block a group, where Pack put them");
			return 1;
		}
		ExtentId victim;
		victim.file = 1;
		victim.extent = VICTIM;
		auto names = [](const std::vector<uint8_t> &group, uint32_t extent, const char *body) {
			bool all = true;
			for (uint32_t u = 0; u < 8; u++) {
				const uint8_t *page = group.data() + u * 8192;
				uint32_t id;
				std::memcpy(&id, page + 32, 4);
				all = all && id == extent * 8 + u && std::memcmp(page + 96, body, std::strlen(body)) == 0;
			}
			return all;
		};

		// The default: the pass searched by resync, as PageIndex::FindIn and ReadPage use it.
		PassSearch resync(std::unique_ptr<PassMedium>(
			new ContainerPassMedium(vf, packed_value.block_physical[first_block], chain.end, chain.end, forger)));
		uint64_t position = 0;
		const bool found = resync.Find(victim, position);
		const uint64_t value_begin = packed_value.block_physical[first_block + VALUE_FROM];
		const uint64_t value_end = packed_value.block_physical[first_block + VALUE_TO];
		std::vector<uint8_t> group;
		if (found) {
			static_cast<const ContainerPassMedium &>(resync.Medium()).DecodeGroup(position, group);
		}
		Check(found && position > value_begin && position < value_end && names(group, VICTIM, "FORGED"),
			  "forged compressed blocks, resync (the default): the victim's group found inside the attacker's value, "
			  "its pages forged under the victim's page ids (documented)");
		const uint64_t reads = resync.Reads();
		uint64_t again = 0;
		Check(
			resync.Find(victim, again) && again == position && resync.Reads() == reads,
			"forged compressed blocks, resync: the forged sample kept, the next search answered with it, nothing read");

		// strict_layout: the pass's groups read through the chain walked (SearchFor's FilePassMedium, galloping).
		ContainerStream walked(vf, chain, forger);
		PassSearch strict(std::unique_ptr<PassMedium>(new FilePassMedium(walked, units_offset, GROUPS)),
						  PassSearch::Strategy::Gallop);
		uint64_t index = 0;
		const bool found_strict = strict.Find(victim, index);
		std::vector<uint8_t> real_group(65536);
		if (found_strict) {
			walked.ReadAt(units_offset + index * 65536, real_group.data(), real_group.size());
		}
		Check(found_strict && index == VICTIM - FIRST && names(real_group, VICTIM, "REAL"),
			  "forged compressed blocks, strict_layout (the chain walked): the victim's real group, the plant read as "
			  "row bytes");
	}

	{
		// Spec 097 (owner, 2026-12-01): under strict_layout (PageIndexOptions::verify_checksums) every page read
		// through a container is checked against its checksum when its header says it has one (m_flagBits 0x0200). Two
		// extent groups of file 1, pages 8 .. 23 with a checksum each, but for page 11 (PAGE_VERIFY NONE: no flag) and
		// page 12 (TORN_PAGE_DETECTION's 0x0100); page 17's body damaged after its checksum was taken. Its read is the
		// backup's error, named; the other pages read. Unchecked (the default) and in a plain family (the server's
		// bytes verbatim, read as the default reads them), page 17 reads too.
		Bytes mqda(2, 0);  // the MQDA stream's lead-in
		for (uint32_t u = 0; u < 16; u++) {
			Bytes page(8192, 0);
			const uint32_t id = 8 + u;
			const uint16_t file = 1;
			page[0] = 1;
			page[1] = 1;
			std::memcpy(page.data() + 32, &id, 4);
			std::memcpy(page.data() + 36, &file, 2);
			for (size_t i = 96; i < page.size(); i++) {
				page[i] = static_cast<uint8_t>(i * 7 + u);
			}
			if (id == 12) {
				page[5] |= 0x01;  // torn-page bits, no checksum
			} else if (id != 11) {
				page[5] |= 0x02;
				const uint32_t sum = PageChecksum(page.data());
				std::memcpy(page.data() + 60, &sum, 4);
			}
			if (id == 17) {
				page[200] ^= 0xFF;
			}
			mqda.insert(mqda.end(), page.begin(), page.end());
		}
		Options o;
		o.align_blocks = true;
		o.mqda_content = mqda;
		const Bytes image = BuildImage(o);
		MemoryAccess image_file("checksums_plain.bak", image.data(), image.size());
		const auto image_layout = WalkMtf(image_file);
		const Bytes data_set(image.begin() + image_layout.Find("SSET")->offset,
							 image.begin() + image_layout.Find("MSLS")->end);
		auto packed_pages = Pack(data_set, 16, {});
		MemoryAccess pf("checksums.bak", packed_pages.file.data(), packed_pages.file.size());
		const auto chain = WalkChain(pf, LocateFilemarks(pf, 4096));
		ContainerStream stream(pf, chain, BlockDecoder());
		const auto layout = WalkMtfDataSet(stream, 4096);
		std::vector<SeekEntry> no_seek;
		ContainerFamily container;
		container.file = &pf;
		container.stream = &stream;
		container.seek = &no_seek;
		container.chain_end = chain.end;
		FamilyStream family;
		family.stream = &stream;
		family.layout = &layout;
		family.container = &container;
		PageIndexOptions strict;
		strict.verify_checksums = true;
		const PageIndex checked = BuildPageIndex({family}, strict);
		const PageIndex unchecked = BuildPageIndex({family}, PageIndexOptions());
		std::vector<uint8_t> out;
		bool rest = true;
		for (uint32_t id = 8; id < 24; id++) {
			if (id != 17) {
				rest = rest && checked.ReadPage(1, id, out, true) && out[200] == static_cast<uint8_t>(200 * 7 + id - 8);
			}
		}
		Check(rest,
			  "page checksums under strict_layout: every page that verifies, and pages 11 (no checksum) and 12 "
			  "(torn-page bits), read through the container");
		std::string refused;
		bool unreadable = false;
		try {
			checked.ReadPage(1, 17, out, true);
		} catch (PageVerifyError &e) {
			// An unreadable page (owner, 2026-12-01; review of #699): passed over with a WARNING as a TDE page that
			// does not decrypt is, refused under fuzzy := 'error' -- PageStore makes it an UnreadablePageError.
			refused = e.what();
			unreadable = e.file == 1 && e.page == 17;
		} catch (FormatError &e) {
			refused = e.what();
		}
		Check(
			unreadable && refused.find("page 1:17 does not verify against its checksum") != std::string::npos &&
				refused.find("checksums.bak") != std::string::npos,
			"page checksums under strict_layout: the damaged page 1:17 an unreadable page, by name (" + refused + ")");
		// The scan's read (spec 097 D8, PageIndex::ReadExtent): the extent's units checked alike -- page 17 kept as
		// unreadable for its own read, the extent's seven other pages read (review of #699).
		ExtentCopy extent;
		const bool read = checked.ReadExtent(1, 17, extent, true);
		bool others = read && extent.copied;
		for (uint32_t k = 0; k < PAGES_PER_EXTENT; k++) {
			if (k != 1) {
				others = others && extent.failed[k].empty() &&
						 extent.units[k * 8192 + 200] == static_cast<uint8_t>(200 * 7 + 16 + k - 8);
			}
		}
		Check(others && extent.unreadable[1] &&
				  extent.failed[1].find("page 1:17 does not verify against its checksum") != std::string::npos,
			  "page checksums under strict_layout, an extent read once: page 1:17 unreadable, its seven others read");
		ExtentCopy unchecked_extent;
		Check(unchecked.ReadExtent(1, 17, unchecked_extent, true) && unchecked_extent.failed[1].empty(),
			  "page checksums, unchecked, an extent read once: page 1:17 read as it is");
		Check(unchecked.ReadPage(1, 17, out, true) && out[200] == static_cast<uint8_t>((200 * 7 + 9) ^ 0xFF),
			  "page checksums, unchecked (the default): the damaged page read as it is");
		FamilyStream plain;
		plain.stream = &image_file;
		plain.layout = &image_layout;
		const PageIndex plain_checked = BuildPageIndex({plain}, strict);
		Check(plain_checked.ReadPage(1, 17, out, true),
			  "page checksums under strict_layout, a plain family: the damaged page read as the default reads it");
	}

	{
		// Spec 097 D3: stored blocks of one size placed by arithmetic. The blocks from block 2 to the seek index entry
		// at block 40 are 64 KB each; their sums prove it, and every read lands where the walk would.
		constexpr size_t FROM = 2, TO = 40;
		auto packed = Pack(data, 128, {TO}, 0x3, false, true);
		MemoryAccess file("stride.bak", packed.file.data(), packed.file.size());
		auto open = [&](const MemoryAccess &f, BlockDecoder decoder) {
			BlockChain chain;
			std::vector<SeekEntry> seek;
			if (!OpenChainFromTail(f, LocateFilemarks(f, 4096), chain, seek)) {
				throw FormatError("the stride container's chain is not located from its tail");
			}
			return std::unique_ptr<ContainerStream>(new ContainerStream(f, chain, std::move(decoder)));
		};
		const uint64_t from = packed.block_logical[FROM], to = packed.block_logical[TO];
		auto stream = open(file, BlockDecoder());
		Check(stream->PlaceByStride(from, to), "stride: the blocks from block 2 to the entry at block 40 placed");
		Bytes read(static_cast<size_t>(to - from));
		stream->ReadAt(from, read.data(), read.size());
		Check(read == Bytes(data.begin() + from, data.begin() + to) && stream->PlacedReads() == TO - FROM,
			  "stride: the run read where the arithmetic puts it, each block once, the walk's bytes");
		{
			// Spec 097 task 4 part 2: the scan's read-ahead reads the placed blocks' bytes as ReadAt then reads them --
			// each block's header and payload, one read a block, nothing decoded -- and stops at a block no run places.
			struct Recording : public RandomAccess {
				const RandomAccess &inner;
				mutable std::vector<std::pair<uint64_t, size_t>> reads;
				explicit Recording(const RandomAccess &inner_p) : inner(inner_p) {}
				uint64_t Size() const override {
					return inner.Size();
				}
				void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override {
					reads.emplace_back(offset, count);
					inner.ReadAt(offset, dest, count);
				}
				const std::string &Name() const override {
					return inner.Name();
				}
			} recording(file);
			auto ahead = open(file, BlockDecoder());
			ContainerStream recorded(recording, ahead->Chain(), BlockDecoder());
			Check(recorded.PlaceByStride(from, to), "stride, read ahead: the run placed");
			recording.reads.clear();
			const bool whole = recorded.PrefetchPlaced(from, to - from);
			const auto read_ahead = recording.reads;
			recording.reads.clear();
			Bytes decoded(static_cast<size_t>(to - from));
			recorded.ReadAt(from, decoded.data(), decoded.size());
			Check(whole && read_ahead.size() == TO - FROM && read_ahead == recording.reads &&
					  recorded.PlacedReads() == TO - FROM && decoded == Bytes(data.begin() + from, data.begin() + to),
				  "stride, read ahead: the " + std::to_string(read_ahead.size()) +
					  " placed blocks read as ReadAt then reads them, one read a block");
			recording.reads.clear();
			Check(!recorded.PrefetchPlaced(packed.block_logical[1], 512) && recording.reads.empty(),
				  "stride, read ahead: a block before the run not read ahead (the walk's to find)");
		}
		Bytes before(512);
		stream->ReadAt(packed.block_logical[1], before.data(), before.size());
		Check(stream->PlacedReads() == TO - FROM &&
				  Bytes(data.begin() + packed.block_logical[1], data.begin() + packed.block_logical[1] + 512) == before,
			  "stride: a block before the run walked to");
		Check(!stream->PlaceByStride(from, to + 65536) && !stream->PlaceByStride(from + 512, to) &&
				  !open(file, [](const uint8_t *, size_t, uint8_t *, size_t) {})->PlaceByStride(from, to),
			  "stride: refused at a data-set offset that is no checkpoint, inside a block, and for a container "
			  "with compression (its blocks' sums prove nothing)");

		// A header the run does not expect (its kind byte unknown) where the arithmetic puts block 20: the run is given
		// up there, and the read says what the walk says; the blocks before it read placed, the ones after it walked.
		Bytes damaged_bytes = packed.file;
		damaged_bytes[packed.block_physical[20]] = 0x22;
		MemoryAccess damaged_file("stride_damaged.bak", damaged_bytes.data(), damaged_bytes.size());
		auto damaged = open(damaged_file, BlockDecoder());
		Check(damaged->PlaceByStride(from, to), "stride, a damaged header: the sums still hold, the run placed");
		Bytes one(512);
		damaged->ReadAt(packed.block_logical[19], one.data(), one.size());
		const std::string placed_error = ErrorOf([&]() { damaged->ReadAt(packed.block_logical[20], one.data(), 512); });
		const std::string walked_error =
			ErrorOf([&]() { open(damaged_file, BlockDecoder())->ReadAt(packed.block_logical[20], one.data(), 512); });
		Check(damaged->PlacedReads() == 1 && !placed_error.empty() && placed_error == walked_error,
			  "stride, a damaged header: block 19 placed, block 20 the walk's error (" + placed_error + ")");
		const std::string after = ErrorOf([&]() { damaged->ReadAt(packed.block_logical[21], one.data(), 512); });
		Check(damaged->PlacedReads() == 1 && !after.empty(),
			  "stride, a damaged header: the run given up, a later block walked to (and the walk stops there)");

		// A header the parser takes but the run does not (review: the kind and lengths compared, not only parsed):
		// block 20 says it is a stored block of 32 KB. The run is given up there and every read is the walk's, bytes
		// or error, as a stream that never placed reads it.
		Bytes other_bytes = packed.file;
		other_bytes[packed.block_physical[20] + 1] = 64;
		other_bytes[packed.block_physical[20] + 2] = 0x00;
		other_bytes[packed.block_physical[20] + 3] = 0x80;
		MemoryAccess other_file("stride_other.bak", other_bytes.data(), other_bytes.size());
		auto other = open(other_file, BlockDecoder());
		Check(other->PlaceByStride(from, to), "stride, another block's header: the sums still hold, the run placed");
		auto read_or_error = [](const ContainerStream &s, uint64_t at) {
			Bytes b(512);
			const std::string e = ErrorOf([&]() { s.ReadAt(at, b.data(), b.size()); });
			return e.empty() ? std::string(b.begin(), b.end()) : "error: " + e;
		};
		const std::string at19 = read_or_error(*other, packed.block_logical[19]);
		const std::string at20 = read_or_error(*other, packed.block_logical[20]);
		const std::string at21 = read_or_error(*other, packed.block_logical[21]);
		auto walked = open(other_file, BlockDecoder());
		Check(other->PlacedReads() == 1 && at19 == read_or_error(*walked, packed.block_logical[19]) &&
				  at20 == read_or_error(*walked, packed.block_logical[20]) &&
				  at21 == read_or_error(*walked, packed.block_logical[21]) && walked->PlacedReads() == 0,
			  "stride, another block's header: block 19 placed, block 20 on the walk's, a later block the walk's "
			  "(" +
				  at21.substr(0, 60) + ")");
	}

	{
		// Spec 097 D3, the sums (review), each check alone. Blocks 10 and 20 of 32 KB: their outputs make whole 64 KB
		// blocks, the span's bytes do not (two headers more), so only the physical span refuses it; the full blocks
		// after them are placed.
		constexpr size_t TO = 40;
		auto packed = Pack(data, 128, {TO}, 0x3, false, true, {{10, 64}, {20, 64}});
		MemoryAccess file("stride_half.bak", packed.file.data(), packed.file.size());
		BlockChain chain;
		std::vector<SeekEntry> seek;
		Check(OpenChainFromTail(file, LocateFilemarks(file, 4096), chain, seek), "stride, half blocks: chain located");
		ContainerStream stream(file, chain, BlockDecoder());
		const uint64_t to = packed.block_logical[TO];
		Check((to - packed.block_logical[2]) % 65536 == 0 && !stream.PlaceByStride(packed.block_logical[2], to),
			  "stride, half blocks: a span over two, its outputs whole 64 KB blocks, not placed (its bytes are not)");
		Check(stream.PlaceByStride(packed.block_logical[21], to),
			  "stride, half blocks: the full blocks after them placed");
		Bytes read(static_cast<size_t>(to - packed.block_logical[21]));
		stream.ReadAt(packed.block_logical[21], read.data(), read.size());
		Check(read == Bytes(data.begin() + packed.block_logical[21], data.begin() + to) &&
				  stream.PlacedReads() == TO - 21,
			  "stride, half blocks: the full blocks after them read where the arithmetic puts them, the walk's bytes");

		// Blocks of 32, 64, 16 and 16 KB from block 10 to an entry at block 14: four of the first one's size and output
		// in bytes and in outputs, but not each of them -- only a first block of a full 64 KB proves them one size.
		auto mixed = Pack(data, 128, {14, TO}, 0x3, false, true, {{10, 64}, {12, 32}, {13, 32}});
		MemoryAccess mixed_file("stride_mixed.bak", mixed.file.data(), mixed.file.size());
		BlockChain mixed_chain;
		Check(OpenChainFromTail(mixed_file, LocateFilemarks(mixed_file, 4096), mixed_chain, seek),
			  "stride, mixed blocks: chain located");
		ContainerStream mixed_stream(mixed_file, mixed_chain, BlockDecoder());
		Check(mixed.block_physical[14] - mixed.block_physical[10] == 4 * (28 + 32768) &&
				  mixed.block_logical[14] - mixed.block_logical[10] == 4 * 32768 &&
				  !mixed_stream.PlaceByStride(mixed.block_logical[10], mixed.block_logical[14]),
			  "stride, mixed blocks: a run whose first block is not a full 64 KB not placed, its sums holding");

		// A seek index entry whose physical offset is its block's but whose data-set offset is one block more: the
		// physical span is a whole number of blocks, its outputs one block short of the entry -- not placed.
		auto lying = Pack(data, 128, {TO}, 0x3, false, true);
		Put64(lying.file, lying.index_at + 40, lying.block_logical[TO] + 65536);
		MemoryAccess lying_file("stride_lying.bak", lying.file.data(), lying.file.size());
		BlockChain lying_chain;
		Check(OpenChainFromTail(lying_file, LocateFilemarks(lying_file, 4096), lying_chain, seek),
			  "stride, a lying seek entry: chain located (the entry taken as a checkpoint)");
		ContainerStream lied(lying_file, lying_chain, BlockDecoder());
		Check(!lied.PlaceByStride(lying.block_logical[2], lying.block_logical[TO] + 65536),
			  "stride, a lying seek entry: the outputs do not reach it, nothing placed");
		// One 512 bytes past its block (inside no block the seek index can tell): the outputs reach it but for 512
		// bytes, a whole count of blocks by division -- not placed.
		auto off = Pack(data, 128, {TO}, 0x3, false, true);
		Put64(off.file, off.index_at + 40, off.block_logical[TO] + 512);
		MemoryAccess off_file("stride_off.bak", off.file.data(), off.file.size());
		BlockChain off_chain;
		Check(OpenChainFromTail(off_file, LocateFilemarks(off_file, 4096), off_chain, seek),
			  "stride, a seek entry 512 bytes off: chain located (the entry taken as a checkpoint)");
		ContainerStream off_stream(off_file, off_chain, BlockDecoder());
		Check(!off_stream.PlaceByStride(off.block_logical[2], off.block_logical[TO] + 512),
			  "stride, a seek entry 512 bytes off: the outputs not a whole number of blocks, nothing placed");
	}

	{
		// Spec 101 E14: SQL Server 2017's container of a TDE database's compressed backup -- the end of its first set's
		// data in pieces, a block each after a filemark of its own -- is one chain; the sets appended to it are any
		// container's. t17_block: the same in blocks of 16 KB.
		for (const auto &sample : {std::make_pair("t17_sets.bak", 4096u), std::make_pair("t17_block.bak", 16384u)}) {
			const std::string name = sample.first;
			const uint32_t bs = sample.second;
			std::ifstream in("test/data/backup/tde_2017/" + name, std::ios::binary);
			const Bytes bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			if (bytes.empty()) {
				Check(false, name + ": read (run from the repository's root)");
				continue;
			}
			MemoryAccess f(name, bytes.data(), bytes.size());
			const auto header = ReadContainerHeader(f);
			Check(header.flags == 0x1B && header.tde && header.compressed && !header.encrypted, name + ": flags 0x1B");
			const auto sets = LocateContainerSets(f, bs);
			Check(sets.size() == (bs == 4096 ? 4u : 1u) && sets[0].pieces.size() >= 2 && sets[0].before == bs &&
					  sets[0].pieces.front() > sets[0].before && sets[0].tail > sets[0].pieces.back() &&
					  sets[0].close > sets[0].tail,
				  name + ": its sets, the first's end in pieces");
			for (size_t s = 1; s < sets.size(); s++) {
				Check(sets[s].pieces.empty() && sets[s].before == sets[s - 1].close, name + ": an appended set, whole");
			}
			for (uint32_t p = 1; p <= sets.size(); p++) {
				const auto marks = LocateFilemarks(f, bs, sets, p);
				const auto walked = WalkChain(f, marks);
				BlockChain located;
				std::vector<SeekEntry> seek;
				const bool found = OpenChainFromTail(f, marks, located, seek);
				const std::string what = name + " set " + std::to_string(p);
				Check(found && located.logical_size == walked.logical_size && located.end == walked.end &&
						  walked.end <= marks.tail && located.parts.size() == walked.parts.size() &&
						  walked.parts.size() == (p == 1 ? marks.pieces.size() + 1 : 0),
					  what + ": its chain located from its tail as walked");
				Check(ReadSeekIndex(f, walked).size() == seek.size() && !seek.empty(), what + ": its seek index");
				Check(walked.checkpoints.front().DekLayer() == (p == 1), what + ": its blocks under the DEK, or not");
				// Every block is found, from either chain, up to the last piece's.
				bool same = true;
				uint64_t blocks = 0;
				for (uint64_t at = 0; at < walked.logical_size; blocks++) {
					const auto a = FindBlock(f, walked, at);
					const auto b = FindBlock(f, located, at);
					same = same && a.physical == b.physical && a.logical == at && b.logical == at;
					at += a.output;
				}
				Check(same && blocks == walked.block_count, what + ": every block found from either");
			}
			// Cut short past the first set's end, its last block listing no filemarks: its pieces found one by one. Cut
			// inside them, what there is.
			const auto whole = WalkChain(f, LocateFilemarks(f, bs, sets, 1));
			MemoryAccess cut(name, bytes.data(), static_cast<size_t>(sets[0].tail + 2 * bs));
			const auto cut_marks = LocateFilemarks(cut, bs);
			const auto cut_chain = WalkChain(cut, cut_marks);
			Check(!cut_marks.listed && cut_chain.logical_size == whole.logical_size && cut_chain.end == whole.end &&
					  cut_chain.parts.size() == whole.parts.size(),
				  name + " cut short after its first set: that set's chain whole");
			MemoryAccess inside(name, bytes.data(), static_cast<size_t>(sets[0].pieces[1] + 100));
			Check(WalkChain(inside, LocateFilemarks(inside, bs)).parts.size() == 2,
				  name + " cut short after its first piece: the parts it has");
			// A piece whose filemark is not one, and one that holds no block: refused, not read past.
			auto spoiled = [&](uint64_t at) {
				Bytes b = bytes;
				b[at] ^= 0xFF;
				MemoryAccess sf(name, b.data(), b.size());
				return ErrorOf([&]() { WalkChain(sf, LocateFilemarks(f, bs, sets, 1)); });
			};
			Check(spoiled(sets[0].pieces[1]).find("no filemark between two pieces") != std::string::npos,
				  name + ": a piece with no filemark before it is refused");
			Check(spoiled(sets[0].pieces[1] + bs).find("a piece of a data set's end that is not blocks") !=
					  std::string::npos,
				  name + ": a piece that is not a block is refused");
		}
		// One filemark of the data's kind and one without it, in a container of these flags, is a set as any other.
		auto x = Pack(data, 8, {0, 3}, 0x1B, false, true);
		const uint64_t tail_mark = x.file.size() - 3 * 4096;
		x.file[tail_mark + 6] |= 0x04;
		Put16(x.file, tail_mark + 50, 0);
		Put16(x.file, tail_mark + 50, Xor16(x.file, tail_mark, 50));
		MemoryAccess xf("whole.bak", x.file.data(), x.file.size());
		const auto one = LocateContainerSets(xf, 4096);
		Check(one.size() == 1 && one[0].pieces.empty() && one[0].tail == tail_mark,
			  "flags 0x1B, a set with no pieces: its data's end at its one filemark");
	}

	{
		// Spec 101 E14: SQL Server 2016's seek index names an offset inside a block that is a multiple of 512, by the
		// block the entry before it names: that block is no start of its own.
		auto x = Pack(data, 8, {0, 3, 3}, 0x3, false, true);
		Put64(x.file, x.index_at + 40 + 16 * 0, x.block_logical[2]);
		Put64(x.file, x.index_at + 48 + 16 * 0, x.block_physical[2]);
		Put64(x.file, x.index_at + 40 + 16 * 2, x.block_logical[3] + 1024);
		MemoryAccess xf("inside.bak", x.file.data(), x.file.size());
		const auto marks = LocateFilemarks(xf, 4096);
		BlockChain located;
		std::vector<SeekEntry> seek;
		const bool found = OpenChainFromTail(xf, marks, located, seek);
		const auto walked = ReadSeekIndex(xf, WalkChain(xf, marks));
		Check(found && seek.size() == 3 && walked.size() == 3 && !seek[1].inside && seek[2].inside &&
				  !walked[1].inside && walked[2].inside && located.checkpoints.size() == 3,
			  "a seek index entry inside the block before it: no checkpoint of its own");
		ContainerStream s(xf, located, BlockDecoder());
		Bytes whole(static_cast<size_t>(s.Size()));
		s.ReadAt(0, whole.data(), whole.size());
		Check(whole == data, "... and the data set reads whole");
		Put64(x.file, x.index_at + 40 + 16 * 2, x.block_logical[3] + 65536);
		MemoryAccess past("past.bak", x.file.data(), x.file.size());
		Check(ErrorOf([&]() { OpenChainFromTail(past, marks, located, seek); }).find("outside the block it names") !=
				  std::string::npos,
			  "... one past that block is refused");
	}

	{
		// Spec 101 part 1 (E1): a container of three sets (test/data/backup/sets/sets_comp.bak, SQL Server 2025, 4 KB
		// blocks) holds each as a container body of its own; its last SFMB lists every filemark, so set k's chain is
		// located from its own tail record, one block after the filemark before it, as a container of that set alone.
		std::ifstream in("test/data/backup/sets/sets_comp.bak", std::ios::binary);
		const Bytes bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		if (bytes.empty()) {
			Check(false, "sets_comp.bak: read (run from the repository's root)");
		} else {
			MemoryAccess f("sets_comp.bak", bytes.data(), bytes.size());
			const BlockDecoder xpress = [](const uint8_t *in, size_t in_size, uint8_t *out, size_t out_size) {
				XpressHuffmanDecode(in, in_size, out, out_size);
			};
			Check(ReadContainerHeader(f).algorithm == CompressionAlgorithm::MsXpress, "sets_comp: MS_XPRESS");
			const auto sets = LocateContainerSets(f, 4096);
			Check(sets.size() == 3 && LocateFilemarks(f, 4096, sets, 2).head == LocateFilemarks(f, 4096, 2).head,
				  "sets_comp: the sets located once place a set as locating them again does");
			uint64_t previous_tail = 0;
			for (uint32_t p = 1; p <= 3; p++) {
				const auto marks = LocateFilemarks(f, 4096, p);
				BlockChain located;
				std::vector<SeekEntry> seek;
				const bool found = OpenChainFromTail(f, marks, located, seek);
				const auto walked = WalkChain(f, marks);
				Check(marks.sets == 3 && marks.head > previous_tail && marks.tail > marks.head && found &&
						  located.start == marks.head + 4096 && walked.start == located.start &&
						  walked.logical_size == located.logical_size && walked.end <= marks.tail,
					  "sets_comp set " + std::to_string(p) +
						  ": its chain one block after the filemark before it, located from its tail as walked");
				// oluies's review of #815, (4): the chain's first block decoded alone starts with the set's SSET, its
				// GUID the one the data set's SSET gives (what a refresh checks a set read before by).
				const auto head = ReadChainHead(f, marks, xpress, ContainerKeys());
				ContainerStream data(f, located, xpress);
				const auto set_layout = WalkMtfDataSet(data, 4096);
				const MtfBlock *sset = set_layout.Find("SSET");
				Guid guid;
				uint32_t number = 0;
				Guid expected;
				uint32_t expected_number = 0;
				Check(sset && ReadSsetIdentity(head.data(), head.size(), guid, number) &&
						  ReadSsetIdentity(sset->header.data(), sset->header.size(), expected, expected_number) &&
						  number == p && expected_number == p && guid.bytes == expected.bytes && !guid.IsZero(),
					  "sets_comp set " + std::to_string(p) + ": its chain's first block gives its SSET's GUID");
				previous_tail = marks.tail;
			}
			Check(ErrorOf([&]() { LocateFilemarks(f, 4096, 4); }).find("holds 3 backup sets: position 4") !=
					  std::string::npos,
				  "sets_comp: a position past the sets is refused, naming their count");
			// Cut short inside its last set (being written): no list, only the first set is read.
			MemoryAccess cut("sets_comp_cut.bak", bytes.data(), bytes.size() - 3 * 4096);
			const auto first = LocateFilemarks(cut, 4096, 1);
			Check(first.sets == 1 && first.head == 4096 && first.tail == 0,
				  "sets_comp cut short: its first set, from its head");
			Check(ErrorOf([&]() { LocateFilemarks(cut, 4096, 2); }).find("no filemark list") != std::string::npos,
				  "sets_comp cut short: a later set is refused by name");
		}
	}

	{
		// Spec 101 part 2 (E4): pad blocks (0x20, no output, to a 4 KB boundary) in the chain -- before blocks 1, 20,
		// 21 (two in a row) and 50 -- are walked over: the chain, FindBlock and the stream
		// give the data set as if they were not there.
		Bytes data = DataSet();
		auto packed = Pack(data, 1, {}, 0x3, false, false, {}, {1, 20, 21, 50});
		MemoryAccess file("synthetic_pad.bak", packed.file.data(), packed.file.size());
		auto chain = WalkChain(file, LocateFilemarks(file, 4096));
		Check(chain.block_count == packed.block_physical.size() + 4 && chain.logical_size == data.size(),
			  "pad blocks: walked, counted as blocks, no output");
		bool found_all = true;
		for (size_t i = 0; i < packed.block_logical.size(); i++) {
			const uint64_t first = packed.block_logical[i];
			auto a = FindBlock(file, chain, first);
			found_all = found_all && a.physical == packed.block_physical[i] && a.output > 0;
		}
		Check(found_all, "pad blocks: FindBlock finds every block of output, never a pad");
		ContainerStream padded(file, chain, BlockDecoder());
		Bytes all(data.size());
		padded.ReadAt(0, all.data(), all.size());
		Check(all == data, "pad blocks: the stream returns the data set");
		Check(packed.pad_physical.size() == 4 && packed.block_physical[1] % 4096 == 0,
			  "pad blocks: four, the block after each on a 4 KB boundary");
		// A boundary 24 to 27 bytes on: a pad shorter than any other block's header -- inside a span, before a block
		// the seek index names, and among the blocks after the last of those (OpenChainFromTail's walk to the end).
		for (size_t size = 24; size < 28; size++) {
			const size_t last = packed.block_physical.size() - 2;
			const auto p = Pack(data, 1, {30, last}, 0x3, false, true, {}, {1, 20, 21, 30, last, last + 1}, size);
			MemoryAccess f("synthetic_pad_head.bak", p.file.data(), p.file.size());
			const auto walked = WalkChain(f, LocateFilemarks(f, 4096));
			BlockChain located;
			std::vector<SeekEntry> seek;
			const bool from_tail = OpenChainFromTail(f, LocateFilemarks(f, 4096), located, seek);
			bool same = from_tail && located.end == walked.end && located.logical_size == data.size() &&
						walked.block_count == p.block_physical.size() + 12 && walked.logical_size == data.size();
			for (size_t w = 0; same && w < 2; w++) {
				const BlockChain *c = w ? &located : &walked;
				ContainerStream stream(f, *c, BlockDecoder());
				Bytes read(data.size());
				stream.ReadAt(0, read.data(), read.size());
				same = same && read == data;
				for (size_t b = 0; b < p.block_logical.size(); b++) {
					same = same && FindBlock(f, *c, p.block_logical[b]).physical == p.block_physical[b];
				}
			}
			// With a byte that is no zero, in its head or its last: no block, and the chain ends before it.
			for (const size_t set : {size_t(8), size - 1}) {
				Bytes marked = p.file;
				marked[p.pad_physical[1] + set] = 1;
				MemoryAccess m("synthetic_pad_marked.bak", marked.data(), marked.size());
				same = same && WalkChain(m, LocateFilemarks(m, 4096)).block_count == 2;
			}
			// Nor four bytes on, where it ends off a boundary.
			Bytes moved = p.file;
			const size_t at = p.pad_physical[1];
			moved.insert(moved.begin() + static_cast<std::ptrdiff_t>(at), 4, 0);
			Put16(moved, p.pad_physical[0] + 2, static_cast<uint16_t>(at + 4 - p.pad_physical[0] - 24));
			MemoryAccess off("synthetic_pad_off.bak", moved.data(), moved.size());
			same = same && WalkChain(off, LocateFilemarks(off, 4096)).block_count == 2;
			bool off_4k = false;  // not every one at 4 KB, which a backup in smaller blocks does not keep to
			for (size_t i = 1; i < p.pad_physical.size(); i += 2) {
				off_4k = off_4k || (p.pad_physical[i] + size) % 4096 != 0;
			}
			Check(same && off_4k,
				  "pad blocks: of " + std::to_string(size) +
					  " bytes, walked and located from the tail; one of other bytes or off a boundary is no block");
		}
	}

	std::cout << (failures ? "FAILED: " + std::to_string(failures) + " check(s)" : "all checks passed") << std::endl;
	return failures ? 1 : 0;
}
