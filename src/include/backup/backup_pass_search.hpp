//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_pass_search.hpp
//
// Spec 085 task 7a part 4, DQ-41 / E13: an ordered data pass searched, not read. Every pass of the
// samples is strictly ascending by (file, extent) (210 of 210, each family of a striped set
// included), so the group of an extent is found by bisection over the pass: over its groups in a
// family file (group g at a computed offset), over its blocks in a container (a block, which is one
// extent group there, found from any offset by its next four headers). The groups probed are kept
// as samples, so later searches start between the nearest ones; the last stretch (at most
// `WINDOW_BYTES`) is read once. The order is checked whenever a sample is kept: a pass whose order
// breaks throws OrderBroken, and its caller maps it by its headers instead (D4a). DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_bytes.hpp"
#include "backup/backup_container.hpp"
#include "backup/backup_mtf.hpp"
#include "backup/backup_page_index.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! A pass that is not ascending where a search looked: the caller maps it by its headers.
class OrderBroken : public FormatError {
public:
	explicit OrderBroken(const std::string &message) : FormatError(message) {}
};

//! A group a search knows: its position in the pass's medium and the extent its pages name.
struct PassSample {
	uint64_t position = 0;
	uint64_t next = 0;	// the position just after its group
	ExtentId extent;
};

//! Where a pass's groups lie, in positions that ascend with the stream: a family file's group
//! index, a container's block offsets. The search asks it for groups; it never holds page bytes.
class PassMedium {
public:
	virtual ~PassMedium() {}
	//! The positions the pass spans: [Begin(), End()).
	virtual uint64_t Begin() const = 0;
	virtual uint64_t End() const = 0;
	//! The first group at a position >= `at` and < `limit` whose pages name an extent; false when
	//! none does. `resumed` is the position the probe settled on (a container's resynced block) even
	//! when no group named an extent, so the search can narrow to it.
	virtual bool Probe(uint64_t at, uint64_t limit, PassSample &sample, uint64_t &resumed) const = 0;
	//! Every group from `from` (a group's position) to before `limit`, read at once: each that names
	//! an extent goes to `out`, in order. At most `max_groups` groups are decoded (spec 097, Prime's head):
	//! the window then ends after the last one, whose sample keeps its own end.
	virtual void Window(uint64_t from, uint64_t limit, uint64_t max_groups, std::vector<PassSample> &out) const = 0;
	//! The span of positions read as one window rather than bisected.
	virtual uint64_t WindowSpan() const = 0;
	//! Positions are group indexes, one group a position: the search may then guess a group from
	//! the extents between it and a known sample (PassSearch::Find).
	virtual bool GroupPositions() const {
		return false;
	}
	//! How far past where it lands a probe may settle before the group it returns (a container's resync takes the
	//! fourth of four chained headers: up to four blocks); 0 where a probe reads the group it lands on.
	virtual uint64_t ProbeReach() const {
		return 0;
	}
	virtual const std::string &Name() const = 0;
	//! The file bytes its reads have asked for, for the counters and the tests.
	uint64_t BytesRead() const {
		return bytes_read_.load();
	}

protected:
	mutable std::atomic<uint64_t> bytes_read_{0};
};

//! A family file's pass: positions are group indexes (group g at units_offset + g × 64 KB).
class FilePassMedium : public PassMedium {
public:
	FilePassMedium(const RandomAccess &file, uint64_t units_offset, uint64_t groups);
	uint64_t Begin() const override {
		return 0;
	}
	uint64_t End() const override {
		return groups_;
	}
	bool Probe(uint64_t at, uint64_t limit, PassSample &sample, uint64_t &resumed) const override;
	void Window(uint64_t from, uint64_t limit, uint64_t max_groups, std::vector<PassSample> &out) const override;
	uint64_t WindowSpan() const override;
	bool GroupPositions() const override {
		return true;
	}
	const std::string &Name() const override {
		return file_.Name();
	}
	uint64_t GroupOffset(uint64_t group) const;

private:
	//! Groups [from, from + count) read at once, those that name an extent appended to `out`.
	void ReadGroups(uint64_t from, uint64_t count, std::vector<PassSample> &out) const;

private:
	const RandomAccess &file_;
	uint64_t units_offset_;
	uint64_t groups_;
};

//! A container's pass: positions are the physical offsets of its blocks, from the block whose
//! output starts the pass's units to the block after its last (a seek index entry). Each block of
//! a pass is one extent group (E13); a probe decodes the block it settles on.
class ContainerPassMedium : public PassMedium {
public:
	//! The pass whose blocks start at physical `begin` (a block's header) and end before `end`;
	//! `chain_end` bounds the headers a resync may read.
	//! `keys` (spec 087): an encrypted container's content keys.
	//! `prefix_decoder` (spec 097 D8): a block's first bytes only, for GroupOf to read a block's extent from its first
	//! page's header without decoding the block whole; empty: the whole block.
	ContainerPassMedium(const RandomAccess &file, uint64_t begin, uint64_t end, uint64_t chain_end,
						BlockDecoder decoder, ContainerKeys keys = ContainerKeys(),
						BlockDecoder prefix_decoder = BlockDecoder());
	uint64_t Begin() const override {
		return begin_;
	}
	uint64_t End() const override {
		return end_;
	}
	bool Probe(uint64_t at, uint64_t limit, PassSample &sample, uint64_t &resumed) const override;
	void Window(uint64_t from, uint64_t limit, uint64_t max_groups, std::vector<PassSample> &out) const override;
	uint64_t WindowSpan() const override;
	uint64_t ProbeReach() const override;
	const std::string &Name() const override {
		return file_.Name();
	}
	//! The 64 KB group of the block whose header is at `position`, decoded into `out`.
	//! `next`, when given: where the chain's next block's header is (this block's header and payload past
	//! `position`), for a reader that walks the pass block after block (spec 097 D8).
	void DecodeGroup(uint64_t position, std::vector<uint8_t> &out, uint64_t *next = nullptr) const;
	//! DecodeGroup of a block expected to hold extent `want` (spec 097 D8, the chain's next block): false, its 64 KB
	//! not decoded, when its first page's header names another extent (a stored block's at once, a compressed one's
	//! through the prefix decoder); one that tells nothing is decoded and its caller checks the group.
	bool DecodeGroupNaming(uint64_t position, const ExtentId &want, std::vector<uint8_t> &out,
						   uint64_t *next = nullptr) const;
	//! Spec 097 task 4 part 2 (the scan's read-ahead): the block whose header is at `position` read whole through the
	//! file, not decrypted or decoded, so a decode that follows reads it from the file layer's cache; `next` the
	//! chain's next block. False, its payload past the first bytes not read, when `want` is given and its first page's
	//! header names another extent (DecodeGroupNaming's early refusal).
	bool PrefetchBlock(uint64_t position, const ExtentId *want, uint64_t &next) const;
	//! The most bytes a block takes: a window reads its last block whole, so it reads up to this past its limit.
	static constexpr uint64_t MAX_BLOCK_BYTES = 28 + 65536;
	//! The bytes the pass's first block takes, its header's (spec 097 D4: how far a head of so many groups runs);
	//! 0 when its header is not a block's.
	uint64_t FirstBlockBytes() const;
	//! Spec 097 task 6: the chain walked from the block at `from` through every block that starts before `limit`, each
	//! group that names an extent appended to `out`, its header and first bytes read (the whole block where they tell
	//! nothing); returns where the walk stopped. `tail`, when given: every block it walked at or past `tail_from`, and
	//! where it stopped. OrderBroken as a window's.
	uint64_t Walk(uint64_t from, uint64_t limit, std::vector<PassSample> &out, uint64_t tail_from = UINT64_MAX,
				  std::vector<uint64_t> *tail = nullptr) const;
	const RandomAccess &File() const {
		return file_;
	}

private:
	bool ProbeChecked(uint64_t at, uint64_t limit, PassSample &sample, uint64_t &resumed) const;
	//! DecodeGroup's body; with `want`, DecodeGroupNaming's early refusal.
	bool Decode(uint64_t position, const ExtentId *want, std::vector<uint8_t> &out, uint64_t *next) const;
	void WindowChecked(uint64_t from, uint64_t limit, uint64_t max_groups, std::vector<PassSample> &out) const;
	struct Block {
		uint8_t kind = 0;
		uint32_t payload = 0;  // on disk
		uint32_t plain = 0;	   // the payload's plaintext length (spec 087: an encrypted block's is shorter)
		uint8_t iv[16] = {};
		bool Encrypted() const {
			return (kind & 0x50) != 0;
		}
		bool Stored() const {
			return (kind & 0x0F) == 0x03;
		}
	};
	//! The early refusal: whether the first page's header of `block` (at `position`) names an extent other than
	//! `want`, from its payload's first bytes -- a stored block's at once, a compressed one's through the prefix
	//! decoder; false where they tell nothing (no prefix decoder, a first unit that is no page).
	bool NamesOther(uint64_t position, const Block &block, const ExtentId &want) const;
	//! `block`'s payload `data` as plaintext: decrypted into `scratch` when it is encrypted.
	const uint8_t *Plaintext(const Block &block, const uint8_t *data, uint64_t position,
							 std::vector<uint8_t> &scratch) const;
	//! The first `count` bytes of it so (`count` a whole number of cipher blocks, or the payload's length): CBC
	//! decrypts a prefix from the prefix alone.
	const uint8_t *PlaintextPrefix(const Block &block, const uint8_t *data, size_t count, uint64_t position,
								   std::vector<uint8_t> &scratch) const;
	//! How many payload bytes tell a block's extent (FirstUnitNames, after the prefix decoder for a compressed one):
	//! 48 of a stored block, up to 1 KB of a compressed one's stream (its Huffman table and 40 bytes' codes).
	static size_t PrefixInput(const Block &block);
	//! The header at `at` of the bytes `bytes` (file offset `base`) if it is a plausible block
	//! header whose payload ends inside the chain.
	bool Plausible(const uint8_t *bytes, uint64_t base, uint64_t at, Block &block) const;
	//! The block whose header is at `position` (within `bytes` from `base` when it holds it): a
	//! 64 KB block of the pass, else OrderBroken (E13: every block of a pass outputs 64 KB).
	Block BlockAt(const std::vector<uint8_t> &bytes, uint64_t base, uint64_t position) const;
	//! The group of the block at `position`, decoded: true with its extent, false for one of zero
	//! units and pads.
	bool GroupOf(const std::vector<uint8_t> &bytes, uint64_t base, uint64_t position, PassSample &sample) const;
	//! `count` bytes at `at`, clipped at the chain's end.
	std::vector<uint8_t> ReadSpan(uint64_t at, uint64_t count) const;

	const RandomAccess &file_;
	uint64_t begin_;
	uint64_t end_;
	uint64_t chain_end_;
	BlockDecoder decoder_;
	BlockDecoder prefix_decoder_;
	ContainerKeys keys_;
};

//! The search over one pass, its samples kept between calls; safe from several threads (the
//! medium's reads run outside the lock).
class PassSearch {
public:
	static constexpr uint64_t WINDOW_BYTES = 1 << 20;

	//! Bisect: probe the middle of what is left (a medium where any position costs the same).
	//! Gallop: probe 1, 2, 4 … positions past the lower bound, then bisect the last step (a medium
	//! that walks to what it reads, as a container's chain from its known blocks, DQ-41: it walks at
	//! most about twice as far as the group it finds). Meant for a medium whose positions are group
	//! indexes (a FilePassMedium, over a ContainerStream for a container); over a ContainerPassMedium
	//! its first steps would be bytes, so that medium (`trust_layout`) bisects.
	enum class Strategy { Bisect, Gallop };

	explicit PassSearch(std::unique_ptr<PassMedium> medium, Strategy strategy = Strategy::Bisect);

	//! The position of `extent`'s group, or false when the pass does not carry it. Throws
	//! OrderBroken when what it reads is not ascending.
	bool Find(const ExtentId &extent, uint64_t &position);

	const PassMedium &Medium() const {
		return *medium_;
	}
	//! Spec 097 D8 (review of #702): a group read by a path that is not this search's (the chain's next block,
	//! PageIndex::ReadNextBlock) kept as a sample, as a probe's is: OrderBroken when it does not fit the samples'
	//! order (a planted chain followed, an extent carried twice), and the caller maps the pass by its headers.
	void Place(const PassSample &sample) {
		Keep(sample);
	}
	//! A searched differential's pass (SearchedDcmBuilder): the extents its DCM marks. A group read from now on that
	//! names another is OrderBroken, as one out of order is: what the set says is absent is read from the full, so a
	//! set at odds with the pass is given up for its headers. False, nothing set, when a sample kept already is one.
	bool SetCarried(std::shared_ptr<const DcmSet> carried);
	//! Spec 097 task 6 (*Many tables*): fetches a wave of a sweep -- the bytes [offset, offset + length) of `file` its
	//! walks read -- and holds them in memory until the token it returns is dropped, so the walks read no byte twice;
	//! null when it cannot (the walks then read as any read does).
	using SweepFetch = std::function<std::shared_ptr<void>(const RandomAccess &file,
														   const std::vector<std::pair<uint64_t, uint64_t>> &ranges)>;
	//! Spec 097 task 6: a container's pass read whole as ranges of `range_bytes`, `in_flight` of them at a time (each
	//! wave fetched by `fetch` as one span -- its ranges, and as far past the last as its walk reads --, its ranges
	//! walked side by side), every group kept as a sample and the spans between them as empty: a reader that wants most
	//! of the pass then needs no probe, and an extent the pass lacks no read (past the samples' cap they are thinned,
	//! as any are). A range's walk starts at a resync and runs past its end by the resync's reach, so its successor's
	//! start must be a block it walked (as D8 checks two pieces that abut): OrderBroken otherwise, as a window's order,
	//! and the sweep is given up for good (SweepGivenUp). Once; false for a medium that is not a container's, for one
	//! given up, and while another thread sweeps it (a reader does not wait for it: its own reads find what it needs).
	bool Sweep(uint64_t range_bytes, size_t in_flight, const SweepFetch &fetch);
	bool Swept() const;
	//! Spec 097 task 6: no sweep of this pass is tried again -- one broke its order (Sweep), or failed otherwise (the
	//! DuckDB layer: a failed fetch, memory it could not have), so a statement does not read the pass to the failure
	//! again. Its searches go on.
	void GiveUpSweep();
	bool SweepGivenUp() const;
	//! True the first time only: an explicit sweep of this pass was skipped (the DuckDB layer: a remote file whose
	//! reads nothing keeps), so it is said once a pass, not at every statement.
	bool NoteSweepSkipped();
	//! The most samples kept (SetMaxSamples): past it a sweep's groups are thinned.
	size_t MaxSamples() const;
	//! Spec 097 task 6: the bytes of a region of a container's pass -- a remote file's cache block, at offsets that are
	//! its multiples, as DuckDB's external file cache fetches them under its default request sizing -- by which
	//! CoveredShare counts what its reads have touched: every group kept as a sample, whether or not the samples' cap
	//! keeps it, and every span known to name no extent. Set when the index is built: the samples kept before it
	//! (Prime's) are counted then.
	void SetRegionBytes(uint64_t bytes);
	//! Spec 097 task 6: the share of the pass's regions that hold a group its reads have kept, and with them those the
	//! groups of extents `wanted` would lie in -- a sample's own place, else one interpolated by extent between the
	//! samples around it (the pass's tail read first when no sample lies above them). 0 with no region size (a medium
	//! whose positions are not bytes).
	double CoveredShare(const std::vector<ExtentId> &wanted);
	//! Spec 097 task 6: of the regions the groups of `wanted` lie in (estimated as CoveredShare estimates them), those
	//! no read has touched: what reading them costs in cache blocks. 0 with no region size.
	uint64_t RegionsUnread(const std::vector<ExtentId> &wanted);
	//! The pass's regions (SetRegionBytes); 0 with no region size.
	uint64_t RegionCount() const;
	//! Spec 097 D4: the pass's head, its first `span` positions (a container's bytes) and at most `max_groups` of its
	//! groups, read as one window and its groups kept as samples -- what an open's catalog pages lie in (the low
	//! extents), so they are found with no probe, as the chain walked from its start found them. OrderBroken as a
	//! window's.
	void Prime(uint64_t span, uint64_t max_groups);
	size_t SampleCount() const;
	//! The samples' and empty spans' memory, roughly (map nodes).
	size_t MemoryBytes() const;
	//! A sample's memory and an empty span's, as MemoryBytes counts them (a node in each map): the cap times it bounds
	//! MemoryBytes, the spans being capped as the samples are.
	static size_t SampleBytes();
	//! Spec 097 task 5: at most `samples` kept (at least MIN_SAMPLES; MAX_SAMPLES until set): the DuckDB layer's share
	//! of its memory limit. Past it the samples are thinned, not stopped (Keep).
	void SetMaxSamples(size_t samples);
	//! The least distance between two samples' positions since the samples were first thinned; 0 before.
	uint64_t Spacing() const;
	//! The medium calls made (probes and windows), for the counters and the tests.
	uint64_t Reads() const;
	uint64_t BytesRead() const {
		return medium_->BytesRead();
	}

private:
	//! Find, past the thread's last answer: the samples, then the medium.
	bool FindLocked(const ExtentId &extent, uint64_t &position);
	//! A search under way (FindLocked): the interval that brackets the extent, and how it is narrowed.
	struct Search {
		uint64_t from = 0;
		uint64_t to = 0;
		bool window_rest = false;  // a probe settled past the interval: what is left is read at once
		bool galloping = false;
		uint64_t step = 1;
		//! Spec 097 task 4: the extents of the groups that bound the interval (`lo` just below `from`, `hi` at `to`),
		//! file 0 when none is known, for the interpolated probe of a container's bytes (ProbeOnce).
		ExtentId lo = {0, 0};
		ExtentId hi = {0, 0};
		bool bisect_next = false;	// the last interpolated probe left more than half: the next one bisects
		bool after_window = false;	// the last step read ahead of `from` (ReadAhead): the next one probes
	};
	//! The group `extent` would be in were the groups past `below` its extents' (one read): true when it
	//! is; else the interval narrowed where the read allows.
	bool Guess(const ExtentId &extent, const PassSample &below, Search &search, uint64_t &position);
	//! Every group of the interval read at once: whether `extent` is among them.
	bool ReadWindow(const ExtentId &extent, const Search &search, uint64_t &position);
	//! One probe of the interval: true when it found `extent`; else the interval narrowed.
	bool ProbeOnce(const ExtentId &extent, Search &search, uint64_t &position);
	//! Where ProbeOnce probes a container's bytes for `extent`: as far into the interval as `extent` lies between the
	//! groups that bound it, less the medium's ProbeReach (spec 097 task 4: a bisection of a 161 MB file took 9
	//! probes in a row, each a GET over R2), else its middle -- the middle again after an interpolated probe that
	//! left more than half, so a pass whose groups do not compress alike costs at most twice the bisection's probes.
	//! `interpolated` says which.
	uint64_t ProbeAt(const ExtentId &extent, const Search &search, bool &interpolated) const;
	//! Where `extent` lies past `from` were the extents between the groups bounding the interval stored alike
	//! (`estimate`, in bytes), and the interval's bytes per extent (`per_extent`); false where the search cannot say
	//! (no bounding groups of its file, or a medium whose positions are groups, or a gallop).
	bool Interpolate(const ExtentId &extent, const Search &search, double &estimate, double &per_extent) const;
	//! Spec 097 task 4: the groups from `from` to `limit` read at once, every one kept (the last with its own end:
	//! `limit` may lie inside a block): true when one is `extent`. For an extent expected within half a window of
	//! `from`, where a probe would settle past it.
	bool ReadAhead(const ExtentId &extent, const Search &search, uint64_t limit, uint64_t &position);
	//! Spec 097 task 4: the pass's last groups kept as samples, once, when a search of a container's bytes finds no
	//! group above its extent (the pass's end then bounds it, an extent the interpolation has none for). Read where
	//! the pass ends: its last window, the tail an open has usually fetched. A tail out of order keeps nothing.
	void PrimeTail();
	//! The search's interval and bounding extents for `extent` from the samples, narrower than `search`'s where
	//! another thread's reads have narrowed it; true with its position when a sample is it. The lock is held.
	bool NarrowLocked(const ExtentId &extent, Search &search, uint64_t &position) const;
	bool KnownEmpty(uint64_t position);
	void CountRead();
	//! The narrowest [from, to) the samples leave for `extent`, or true with its position when a
	//! sample is it. `below`, when given, is the nearest sample below `extent` (position UINT64_MAX
	//! when none).
	bool Bounds(const ExtentId &extent, uint64_t &from, uint64_t &to, uint64_t &position, PassSample *below = nullptr,
				PassSample *above = nullptr) const;
	//! Keeps `sample`, checking it against its neighbours: OrderBroken when the extents do not ascend with the
	//! positions. At the samples' cap they are thinned (ThinLocked): one kept a spacing apart over the whole pass, and
	//! from then on a sample nearer a kept one than that not kept -- the samples stay spread over the pass, where
	//! stopping at the cap left the pass past the first reads with none (a 64 KB block a sample: 16 GB at 256 K).
	void Keep(const PassSample &sample);
	//! The samples one `spacing_` (doubled, or set from the pass's span and the cap) apart; the lock is held.
	void ThinLocked();
	//! Whether a sample at `position` lies nearer a kept one than `spacing_`; the lock is held.
	bool TooCloseLocked(uint64_t position) const;
	//! Records that no group in [from, to) names an extent (merged with the spans it touches), so a
	//! later search narrows past it without reading it again.
	void KeepEmpty(uint64_t from, uint64_t to);
	//! [from, to) narrowed by the known-empty spans at its ends; the lock is held.
	void SkipEmptyLocked(uint64_t &from, uint64_t &to) const;

	static constexpr size_t MAX_SAMPLES = 1 << 18;	// 256 K samples, ~24 MB: the cap until SetMaxSamples
	static constexpr size_t MIN_SAMPLES = 1 << 12;

	std::unique_ptr<PassMedium> medium_;
	Strategy strategy_;
	//! This search among every one made, for the thread's last answer (Find).
	const uint64_t id_;
	mutable std::mutex lock_;
	std::map<uint64_t, PassSample> by_position_;
	std::map<ExtentId, uint64_t> by_extent_;
	std::map<uint64_t, uint64_t> empty_;	 // start -> end of spans known to name no extent
	std::shared_ptr<const DcmSet> carried_;	 // SetCarried
	size_t max_samples_ = MAX_SAMPLES;
	uint64_t spacing_ = 0;	// 0 until the samples are first thinned
	uint64_t reads_ = 0;
	//! Sweep's reads, under its lock.
	void SweepLocked(const ContainerPassMedium &container, uint64_t range_bytes, size_t in_flight,
					 const SweepFetch &fetch);
	//! Where the group of `extent` lies, or is estimated to (CoveredShare); the lock is held.
	uint64_t EstimateLocked(const ExtentId &extent) const;
	//! The regions read and those `wanted` would add (`marked`, of `count`), and how many it adds: the pass's tail read
	//! first where `wanted` lies above every sample (CoveredShare, RegionsUnread). Takes the lock.
	uint64_t Cover(const std::vector<ExtentId> &wanted, uint64_t &marked, uint64_t &count);
	//! The regions of the pass that a group's bytes [`position`, `next`) lie in marked as read (a block across a cache
	//! block's end is fetched with both); the lock is held.
	void MarkRegionLocked(uint64_t position, uint64_t next);

	uint64_t region_bytes_ = 0;		 // 0: no regions counted
	std::vector<uint64_t> regions_;	 // one bit a region, from the one Begin() lies in
	uint64_t regions_marked_ = 0;
	std::mutex sweep_lock_;						 // Sweep: one at a time
	std::atomic<bool> swept_{false};			 // Sweep done
	std::atomic<bool> sweep_given_up_{false};	 // GiveUpSweep
	std::atomic<bool> sweep_skip_noted_{false};	 // NoteSweepSkipped
	std::mutex tail_lock_;						 // PrimeTail: one thread reads the tail, the others wait for it
	bool tail_done_ = false;					 // read (or found to hold nothing to keep); not after a read that threw
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
