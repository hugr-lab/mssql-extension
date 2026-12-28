#include "backup/backup_pass_search.hpp"

#include <algorithm>
#include <cstring>
#include <exception>
#include <iterator>

namespace duckdb {
namespace mssql {
namespace backup {

static constexpr uint64_t GROUP_BYTES = static_cast<uint64_t>(PAGE_SIZE) * PAGES_PER_EXTENT;
static constexpr size_t BLOCK_HEADER = 28;
static constexpr uint32_t BLOCK_OUTPUT = 65536;
static constexpr uint8_t KIND_COMPRESSED = 0x21;
static constexpr uint8_t KIND_STORED = 0x23;
// Spec 087 (E4b): an encrypted container's blocks, the ciphertext's length at 20, the IV at 4.
static constexpr uint8_t KIND_ENCRYPTED_COMPRESSED = 0x31;
static constexpr uint8_t KIND_ENCRYPTED_STORED = 0x33;
// E4c: a TDE database's compressed backup (the DEK's ciphertext; and the backup's key's too).
static constexpr uint8_t KIND_TDE_COMPRESSED = 0x61;
static constexpr uint8_t KIND_TDE_ENCRYPTED_COMPRESSED = 0x71;
static constexpr uint8_t KIND_TDE_STORED = 0x63;
static constexpr uint8_t KIND_TDE_ENCRYPTED_STORED = 0x73;
// A resync takes the fourth of four chained plausible headers: a false start meets the true chain
// within a header or two, and the fourth was a true block in 3.6 M probes (E13).
static constexpr int RESYNC_HEADERS = 4;
// Spec 097 D8: the bytes of a block's output a sample reads its extent from (the first page's header: version @0,
// m_type @1, m_pageId @32, m_fileId @36), and the values it checks.
static constexpr size_t PROBE_PREFIX = 40;
// A compressed block's stream bytes enough for PROBE_PREFIX bytes of output: its 256-byte Huffman table, its first
// word, and 40 symbols' codes with a long match's length bytes, well inside 1 KB.
static constexpr size_t PREFIX_STREAM_BYTES = 1024;
static constexpr uint8_t PAGE_VERSION = 1;
static constexpr uint8_t PAGE_PAD = 101;
// What a probe reads at once: the bytes up to the fourth header past a resync (each block at most
// 64 KB + its header) and the block it then decodes.
static constexpr uint64_t PROBE_BYTES = (RESYNC_HEADERS + 1) * (BLOCK_OUTPUT + BLOCK_HEADER) + BLOCK_OUTPUT;

static std::string WhereIn(const std::string &name, uint64_t at) {
	return "backup file \"" + name + "\" at offset " + std::to_string(at);
}

//===--------------------------------------------------------------------===//
// FilePassMedium
//===--------------------------------------------------------------------===//

FilePassMedium::FilePassMedium(const RandomAccess &file, uint64_t units_offset, uint64_t groups)
	: file_(file), units_offset_(units_offset), groups_(groups) {
	if (units_offset > file.Size() || groups > (file.Size() - units_offset) / GROUP_BYTES) {
		throw FormatError(WhereIn(file.Name(), units_offset) + ": a data pass that does not fit the file");
	}
}

uint64_t FilePassMedium::GroupOffset(uint64_t group) const {
	return units_offset_ + group * GROUP_BYTES;
}

uint64_t FilePassMedium::WindowSpan() const {
	return PassSearch::WINDOW_BYTES / GROUP_BYTES;
}

void FilePassMedium::ReadGroups(uint64_t from, uint64_t count, std::vector<PassSample> &out) const {
	std::vector<uint8_t> bytes(static_cast<size_t>(count * GROUP_BYTES));
	file_.ReadAt(GroupOffset(from), bytes.data(), bytes.size());
	bytes_read_ += bytes.size();
	std::vector<GroupHeader> headers;
	PassHeaderScan::ScanGroups(file_.Name(), GroupOffset(from), bytes.data(), count, headers);
	for (uint64_t g = 0; g < count; g++) {
		if (headers[g].found) {
			PassSample sample;
			sample.position = from + g;
			sample.next = from + g + 1;
			sample.extent = headers[g].extent;
			out.push_back(sample);
		}
	}
}

bool FilePassMedium::Probe(uint64_t at, uint64_t limit, PassSample &sample, uint64_t &resumed) const {
	resumed = at;
	limit = std::min(limit, groups_);
	std::vector<PassSample> found;
	for (uint64_t g = at; g < limit; g += WindowSpan()) {
		ReadGroups(g, std::min(WindowSpan(), limit - g), found);
		if (!found.empty()) {
			sample = found.front();
			return true;
		}
	}
	return false;
}

void FilePassMedium::Window(uint64_t from, uint64_t limit, uint64_t max_groups, std::vector<PassSample> &out) const {
	limit = std::min(limit, groups_);
	if (from < limit && limit - from > max_groups) {
		limit = from + max_groups;
	}
	if (from < limit) {
		ReadGroups(from, limit - from, out);
	}
}

//===--------------------------------------------------------------------===//
// ContainerPassMedium
//===--------------------------------------------------------------------===//

ContainerPassMedium::ContainerPassMedium(const RandomAccess &file, uint64_t begin, uint64_t end, uint64_t chain_end,
										 BlockDecoder decoder, ContainerKeys keys, BlockDecoder prefix_decoder)
	: file_(file),
	  begin_(begin),
	  end_(end),
	  chain_end_(chain_end),
	  decoder_(std::move(decoder)),
	  prefix_decoder_(std::move(prefix_decoder)),
	  keys_(std::move(keys)) {
	if (begin > end || end > chain_end || chain_end > file.Size()) {
		throw FormatError(WhereIn(file.Name(), begin) + ": a data pass that does not fit the container's chain");
	}
}

uint64_t ContainerPassMedium::WindowSpan() const {
	return PassSearch::WINDOW_BYTES;
}

uint64_t ContainerPassMedium::ProbeReach() const {
	return RESYNC_HEADERS * MAX_BLOCK_BYTES;
}

std::vector<uint8_t> ContainerPassMedium::ReadSpan(uint64_t at, uint64_t count) const {
	if (at >= chain_end_) {
		return std::vector<uint8_t>();
	}
	std::vector<uint8_t> bytes(static_cast<size_t>(std::min(count, chain_end_ - at)));
	file_.ReadAt(at, bytes.data(), bytes.size());
	bytes_read_ += bytes.size();
	return bytes;
}

uint64_t ContainerPassMedium::FirstBlockBytes() const {
	const auto bytes = ReadSpan(begin_, BLOCK_HEADER);
	Block block;
	if (bytes.size() < BLOCK_HEADER || !Plausible(bytes.data(), begin_, begin_, block)) {
		return 0;
	}
	return BLOCK_HEADER + block.payload;
}

// No pad (kind 0x20, spec 101 E4) is taken for a block: a data pass holds none. Every sample's one pad comes
// before the tree of its memory-optimized or FILESTREAM container, past the data passes: a resync near the last pass's
// end that runs into it fails, and the pass is mapped by its headers.
bool ContainerPassMedium::Plausible(const uint8_t *bytes, uint64_t base, uint64_t at, Block &block) const {
	if (at + BLOCK_HEADER > chain_end_) {
		return false;
	}
	const uint8_t *h = bytes + (at - base);
	const uint8_t kind = h[0];
	const uint32_t units = h[1];
	if ((kind != KIND_COMPRESSED && kind != KIND_STORED && kind != KIND_ENCRYPTED_COMPRESSED &&
		 kind != KIND_ENCRYPTED_STORED && kind != KIND_TDE_COMPRESSED && kind != KIND_TDE_ENCRYPTED_COMPRESSED &&
		 kind != KIND_TDE_STORED && kind != KIND_TDE_ENCRYPTED_STORED) ||
		units == 0 || units > BLOCK_OUTPUT / 512) {
		return false;
	}
	const uint32_t length = static_cast<uint32_t>(h[2]) | (static_cast<uint32_t>(h[3]) << 8);
	block.kind = kind;
	block.plain = length == 0 ? BLOCK_OUTPUT : length;
	block.payload = block.plain;
	if (block.Encrypted()) {
		block.payload = static_cast<uint32_t>(h[20]) | (static_cast<uint32_t>(h[21]) << 8) |
						(static_cast<uint32_t>(h[22]) << 16) | (static_cast<uint32_t>(h[23]) << 24);
		if (block.payload != (block.plain + 15) / 16 * 16) {
			return false;
		}
		std::memcpy(block.iv, h + 4, 16);
	}
	if (block.Stored() && block.plain != units * 512) {
		return false;
	}
	// A compressed block is shorter than its output, or it is stored (260 000 of 260 000 measured). Without this a run
	// of stored blocks could read as a chain of false ones: each is 65564 bytes on from the last, so bytes alike in
	// their pages -- a LOB value's id, in every page of it -- repeat at the step of a 64 KB block, and `21 0b 00 00`
	// there was four chained headers. A stored header there (`23 80 00 00`) still would be: the pass is then mapped by
	// its headers, which is slow and right.
	if (!block.Stored() && block.plain >= units * 512) {
		return false;
	}
	return block.payload <= chain_end_ - at - BLOCK_HEADER;
}

ContainerPassMedium::Block ContainerPassMedium::BlockAt(const std::vector<uint8_t> &bytes, uint64_t base,
														uint64_t position) const {
	uint8_t header[BLOCK_HEADER];
	const uint8_t *h = header;
	if (position >= base && position - base + BLOCK_HEADER <= bytes.size()) {
		h = bytes.data() + (position - base);
	} else {
		if (position + BLOCK_HEADER > chain_end_) {
			throw FormatError(WhereIn(Name(), position) + ": a block header past the container's chain");
		}
		file_.ReadAt(position, header, BLOCK_HEADER);
		bytes_read_ += BLOCK_HEADER;
	}
	Block block;
	if (!Plausible(h, position, position, block)) {
		throw FormatError(WhereIn(Name(), position) + ": no block header where the chain leads");
	}
	if (h[1] != BLOCK_OUTPUT / 512) {
		throw OrderBroken(WhereIn(Name(), position) + ": a block of a data pass whose output is " +
						  std::to_string(h[1] * 512u) + " bytes, not 64 KB (one extent group, E13)");
	}
	return block;
}

// The extent a group's first unit names, from its first PROBE_PREFIX bytes: when it is a page (version 1, not a pad)
// whose id is its extent's first; false when it tells nothing (a zero unit, a pad, an id not an extent's first).
static bool FirstUnitNames(const uint8_t *head, ExtentId &extent) {
	if (head[0] != PAGE_VERSION || head[1] == PAGE_PAD) {
		return false;
	}
	const uint32_t id = static_cast<uint32_t>(head[32]) | static_cast<uint32_t>(head[33]) << 8 |
						static_cast<uint32_t>(head[34]) << 16 | static_cast<uint32_t>(head[35]) << 24;
	if (id % PAGES_PER_EXTENT != 0) {
		return false;
	}
	extent.file = static_cast<uint16_t>(head[36] | head[37] << 8);
	extent.extent = id / PAGES_PER_EXTENT;
	return true;
}

void ContainerPassMedium::DecodeGroup(uint64_t position, std::vector<uint8_t> &out, uint64_t *next) const {
	Decode(position, nullptr, out, next);
}

bool ContainerPassMedium::DecodeGroupNaming(uint64_t position, const ExtentId &want, std::vector<uint8_t> &out,
											uint64_t *next) const {
	return Decode(position, &want, out, next);
}

bool ContainerPassMedium::Decode(uint64_t position, const ExtentId *want, std::vector<uint8_t> &out,
								 uint64_t *next) const {
	std::vector<uint8_t> none;
	auto block = BlockAt(none, 0, position);
	if (next) {
		*next = position + BLOCK_HEADER + block.payload;  // the chain's next header (spec 097 D8)
	}
	if (want && NamesOther(position, block, *want)) {
		return false;
	}
	std::vector<uint8_t> scratch;
	auto payload = ReadSpan(position + BLOCK_HEADER, block.payload);
	if (payload.size() != block.payload) {
		throw FormatError(WhereIn(Name(), position) + ": a block's payload past the container's chain");
	}
	const uint8_t *plain = Plaintext(block, payload.data(), position, scratch);
	out.resize(BLOCK_OUTPUT);
	if (block.Stored()) {
		std::memcpy(out.data(), plain, BLOCK_OUTPUT);
	} else if (!decoder_) {
		throw FormatError(WhereIn(Name(), position) + ": a compressed block, and no decoder for this container");
	} else {
		decoder_(plain, block.plain, out.data(), BLOCK_OUTPUT);
	}
	return true;
}

bool ContainerPassMedium::NamesOther(uint64_t position, const Block &block, const ExtentId &want) const {
	if (!block.Stored() && !prefix_decoder_) {
		return false;
	}
	// A block of another extent is told by its first page's header before its 64 KB are read and decoded (spec 097
	// D8): from its payload's first bytes (review of #702: a miss read and decrypted the whole payload first), a
	// stored block's at once, a compressed one's through the prefix decoder.
	const size_t count = PrefixInput(block);
	auto head_bytes = ReadSpan(position + BLOCK_HEADER, count);
	if (head_bytes.size() != count) {
		throw FormatError(WhereIn(Name(), position) + ": a block's payload past the container's chain");
	}
	std::vector<uint8_t> scratch;
	const uint8_t *head_plain = PlaintextPrefix(block, head_bytes.data(), count, position, scratch);
	ExtentId named;
	bool told = false;
	if (block.Stored()) {
		told = FirstUnitNames(head_plain, named);
	} else {
		uint8_t head[PROBE_PREFIX];
		try {
			prefix_decoder_(head_plain, std::min<size_t>(block.plain, count), head, PROBE_PREFIX);
			told = FirstUnitNames(head, named);
		} catch (FormatError &) {
			told = false;  // decoded whole where it is read, which says what is wrong
		}
	}
	return told && !(named == want);
}

bool ContainerPassMedium::PrefetchBlock(uint64_t position, const ExtentId *want, uint64_t &next) const {
	std::vector<uint8_t> none;
	auto block = BlockAt(none, 0, position);
	next = position + BLOCK_HEADER + block.payload;
	if (want && NamesOther(position, block, *want)) {
		return false;
	}
	if (ReadSpan(position + BLOCK_HEADER, block.payload).size() != block.payload) {
		throw FormatError(WhereIn(Name(), position) + ": a block's payload past the container's chain");
	}
	return true;
}

size_t ContainerPassMedium::PrefixInput(const Block &block) {
	const size_t want = block.Stored() ? 48 : PREFIX_STREAM_BYTES;	// 48: PROBE_PREFIX in whole cipher blocks
	return std::min<size_t>(want, block.payload);
}

const uint8_t *ContainerPassMedium::Plaintext(const Block &block, const uint8_t *data, uint64_t position,
											  std::vector<uint8_t> &scratch) const {
	return PlaintextPrefix(block, data, block.payload, position, scratch);
}

const uint8_t *ContainerPassMedium::PlaintextPrefix(const Block &block, const uint8_t *data, size_t count,
													uint64_t position, std::vector<uint8_t> &scratch) const {
	if (!block.Encrypted()) {
		return data;
	}
	const bool backup_layer = (block.kind & 0x10) != 0;
	const bool dek_layer = (block.kind & 0x40) != 0;
	if ((backup_layer && !keys_.backup) || (dek_layer && !keys_.dek)) {
		throw FormatError(WhereIn(Name(), position) + ": an encrypted block, and no key to decrypt it");
	}
	scratch.assign(data, data + count);
	// The backup's layer outside, then the DEK's (E4c), each with the header's IV.
	if (backup_layer) {
		DecryptCbc(*keys_.backup, block.iv, scratch.data(), scratch.size());
	}
	if (dek_layer) {
		DecryptCbc(*keys_.dek, block.iv, scratch.data(), scratch.size());
	}
	return scratch.data();
}

bool ContainerPassMedium::GroupOf(const std::vector<uint8_t> &bytes, uint64_t base, uint64_t position,
								  PassSample &sample) const {
	auto block = BlockAt(bytes, base, position);
	std::vector<uint8_t> payload;
	const uint8_t *data = nullptr;
	const uint64_t at = position + BLOCK_HEADER;
	// The payload's bytes, from the probe's buffer when it holds them, else read: its first PrefixInput bytes where
	// the prefix tells the extent (review of #702: a probe read the whole payload it then did not decode), the rest
	// only when the block is decoded whole.
	auto read_payload = [&](size_t count) {
		payload = ReadSpan(at, count);
		if (payload.size() != count) {
			throw FormatError(WhereIn(Name(), position) + ": a block's payload past the container's chain");
		}
		data = payload.data();
	};
	const bool held = at >= base && at - base + block.payload <= bytes.size();
	if (held) {
		data = bytes.data() + (at - base);
	} else {
		read_payload((block.Stored() || prefix_decoder_) ? PrefixInput(block) : block.payload);
	}
	static thread_local std::vector<uint8_t> group;
	static thread_local std::vector<uint8_t> scratch;
	group.resize(BLOCK_OUTPUT);
	sample.position = position;
	sample.next = position + BLOCK_HEADER + block.payload;
	if (block.Stored() || prefix_decoder_) {
		// Spec 097 D8: a sample needs the block's extent, which its first unit names when it is a page: its header's
		// first bytes, not the block's 64 KB -- of an encrypted block only those decrypted (review of #702), of a
		// compressed one through the prefix decoder. Its units are checked whole where the block is read (ReadExtent,
		// then each page by PageStore). A first unit that is no page (a zero unit, a pad) decodes the block whole.
		const size_t count = PrefixInput(block);
		const uint8_t *head_plain = PlaintextPrefix(block, data, count, position, scratch);
		uint8_t head[PROBE_PREFIX];
		bool decoded = true;
		if (block.Stored()) {
			std::memcpy(head, head_plain, PROBE_PREFIX);
		} else {
			try {
				prefix_decoder_(head_plain, std::min<size_t>(block.plain, count), head, PROBE_PREFIX);
			} catch (FormatError &) {
				decoded = false;  // decoded whole below, which says what is wrong
			}
		}
		if (decoded && FirstUnitNames(head, sample.extent)) {
			return true;
		}
	}
	if (!held && payload.size() < block.payload) {
		read_payload(block.payload);
	}
	const uint8_t *plain = Plaintext(block, data, position, scratch);
	if (block.Stored()) {
		std::memcpy(group.data(), plain, BLOCK_OUTPUT);
	} else if (!decoder_) {
		throw FormatError(WhereIn(Name(), position) + ": a compressed block, and no decoder for this container");
	} else {
		decoder_(plain, block.plain, group.data(), BLOCK_OUTPUT);
	}
	std::vector<GroupHeader> header;
	// The units' "offsets" in errors are the block's file offset: their data-set offset is unknown.
	PassHeaderScan::ScanGroups(Name(), position, group.data(), 1, header);
	if (!header[0].found) {
		return false;
	}
	sample.extent = header[0].extent;
	return true;
}

// A probe or a window that meets what is not the chain E13 describes (no four chained headers, a
// header where none can be, a group whose units are not pages of one extent) gives the pass up to
// its header scan rather than failing the open: OrderBroken, not a bare FormatError.
template <class F>
static auto GiveUpOnFormat(F f) -> decltype(f()) {
	try {
		return f();
	} catch (OrderBroken &) {
		throw;
	} catch (FormatError &e) {
		throw OrderBroken(e.what());
	}
}

bool ContainerPassMedium::Probe(uint64_t at, uint64_t limit, PassSample &sample, uint64_t &resumed) const {
	return GiveUpOnFormat([&]() { return ProbeChecked(at, limit, sample, resumed); });
}

void ContainerPassMedium::Window(uint64_t from, uint64_t limit, uint64_t max_groups,
								 std::vector<PassSample> &out) const {
	GiveUpOnFormat([&]() { WindowChecked(from, limit, max_groups, out); });
}

bool ContainerPassMedium::ProbeChecked(uint64_t at, uint64_t limit, PassSample &sample, uint64_t &resumed) const {
	limit = std::min(limit, end_);
	resumed = limit;
	if (at >= limit) {
		return false;
	}
	// Resync: the first offset whose header and the three its chain leads to are plausible; the
	// fourth is the block. Read once, past it by a block, so the decode needs no second read.
	auto bytes = ReadSpan(at, PROBE_BYTES);
	uint64_t found = 0;
	bool synced = false;
	for (uint64_t y = at; !synced && y + BLOCK_HEADER <= at + bytes.size(); y++) {
		uint64_t z = y;
		uint64_t last = y;
		int ok = 0;
		Block block;
		while (ok < RESYNC_HEADERS && z + BLOCK_HEADER <= at + bytes.size() && Plausible(bytes.data(), at, z, block)) {
			last = z;
			z += BLOCK_HEADER + block.payload;
			ok++;
		}
		if (ok == RESYNC_HEADERS) {
			found = last;
			synced = true;
		}
	}
	if (!synced) {
		// No four chained headers in the bytes read: past the pass's last blocks (the probe started
		// within four blocks of the chain's end), or not a chain.
		if (at + bytes.size() >= chain_end_) {
			return false;
		}
		throw FormatError(WhereIn(Name(), at) + ": no block found within " + std::to_string(bytes.size()) +
						  " bytes of the container's chain");
	}
	resumed = std::min(found, limit);
	for (uint64_t position = found; position < limit;) {
		if (GroupOf(bytes, at, position, sample)) {
			return true;
		}
		position = sample.next;
	}
	return false;
}

void ContainerPassMedium::WindowChecked(uint64_t from, uint64_t limit, uint64_t max_groups,
										std::vector<PassSample> &out) const {
	limit = std::min(limit, end_);
	if (from >= limit) {
		return;
	}
	// One read: the blocks that start before `limit`, the last one whole.
	auto bytes = ReadSpan(from, limit - from + BLOCK_HEADER + BLOCK_OUTPUT);
	uint64_t groups = 0;
	for (uint64_t position = from; position < limit && groups < max_groups; groups++) {
		PassSample sample;
		if (GroupOf(bytes, from, position, sample)) {
			out.push_back(sample);
		}
		position = sample.next;
	}
}

uint64_t ContainerPassMedium::Walk(uint64_t from, uint64_t limit, std::vector<PassSample> &out, uint64_t tail_from,
								   std::vector<uint64_t> *tail) const {
	return GiveUpOnFormat([&]() {
		limit = std::min(limit, end_);
		// Nothing held: each block's header and first bytes read through the file, a stream of short reads its
		// read-ahead serves (SourceAccess), from the sweep's pinned ranges.
		static const std::vector<uint8_t> none;
		uint64_t position = from;
		while (position < limit) {
			if (tail && position >= tail_from) {
				tail->push_back(position);
			}
			PassSample sample;
			if (GroupOf(none, position, position, sample)) {
				out.push_back(sample);
			}
			position = sample.next;
		}
		if (tail) {
			tail->push_back(position);
		}
		return position;
	});
}

//===--------------------------------------------------------------------===//
// PassSearch
//===--------------------------------------------------------------------===//

static uint64_t NextSearchId() {
	static std::atomic<uint64_t> next{1};
	return next.fetch_add(1);
}

PassSearch::PassSearch(std::unique_ptr<PassMedium> medium, Strategy strategy)
	: medium_(std::move(medium)), strategy_(strategy), id_(NextSearchId()) {
	if (!medium_) {
		throw FormatError("backup: a pass search over no pass");
	}
}

size_t PassSearch::SampleCount() const {
	std::lock_guard<std::mutex> guard(lock_);
	return by_position_.size();
}

size_t PassSearch::MemoryBytes() const {
	std::lock_guard<std::mutex> guard(lock_);
	// A std::map node: the value and about four pointers of tree bookkeeping.
	const size_t node = 4 * sizeof(void *);
	return by_position_.size() * (sizeof(PassSample) + sizeof(uint64_t) + node) +
		   by_extent_.size() * (sizeof(ExtentId) + sizeof(uint64_t) + node) +
		   empty_.size() * (2 * sizeof(uint64_t) + node) + regions_.size() * sizeof(uint64_t);
}

uint64_t PassSearch::Reads() const {
	std::lock_guard<std::mutex> guard(lock_);
	return reads_;
}

bool PassSearch::Bounds(const ExtentId &extent, uint64_t &from, uint64_t &to, uint64_t &position, PassSample *below,
						PassSample *above_sample) const {
	if (below) {
		below->position = UINT64_MAX;
	}
	if (above_sample) {
		above_sample->position = UINT64_MAX;
	}
	from = medium_->Begin();
	to = medium_->End();
	auto above = by_extent_.upper_bound(extent);
	if (above != by_extent_.end()) {
		to = above->second;
		if (above_sample) {
			*above_sample = by_position_.at(above->second);
		}
	}
	if (above != by_extent_.begin()) {
		auto at_or_below = std::prev(above);
		const auto &sample = by_position_.at(at_or_below->second);
		if (at_or_below->first == extent) {
			position = sample.position;
			return true;
		}
		if (below) {
			*below = sample;
		}
		from = sample.next;
	}
	return false;
}

bool PassSearch::SetCarried(std::shared_ptr<const DcmSet> carried) {
	std::lock_guard<std::mutex> guard(lock_);
	for (const auto &sample : by_position_) {
		if (!carried->Contains(sample.second.extent)) {
			return false;
		}
	}
	carried_ = std::move(carried);
	return true;
}

void PassSearch::Keep(const PassSample &sample) {
	std::lock_guard<std::mutex> guard(lock_);
	if (carried_ && !carried_->Contains(sample.extent)) {
		carried_->Refute();
		throw OrderBroken(WhereIn(medium_->Name(), sample.position) + ": extent " + std::to_string(sample.extent.file) +
						  ":" + std::to_string(sample.extent.extent) +
						  " in a differential whose changed map does not mark it");
	}
	auto same = by_position_.find(sample.position);
	if (same != by_position_.end()) {
		if (!(same->second.extent == sample.extent)) {
			throw OrderBroken(WhereIn(medium_->Name(), sample.position) +
							  ": a group of the pass read twice naming two extents");
		}
		same->second.next = std::max(same->second.next, sample.next);
		MarkRegionLocked(sample.position, same->second.next);
		return;
	}
	auto after = by_position_.upper_bound(sample.position);
	const bool below_next = after == by_position_.end() || sample.extent < after->second.extent;
	const bool above_previous = after == by_position_.begin() || std::prev(after)->second.extent < sample.extent;
	if (!below_next || !above_previous || by_extent_.count(sample.extent)) {
		throw OrderBroken(WhereIn(medium_->Name(), sample.position) + ": extent " + std::to_string(sample.extent.file) +
						  ":" + std::to_string(sample.extent.extent) +
						  " out of order in its data pass, which a search cannot use");
	}
	MarkRegionLocked(sample.position, sample.next);	 // read, whether or not the cap keeps it
	if (spacing_ > 0 && TooCloseLocked(sample.position)) {
		return;
	}
	if (by_position_.size() >= max_samples_) {
		ThinLocked();
		if (TooCloseLocked(sample.position)) {
			return;
		}
	}
	by_position_.emplace(sample.position, sample);
	by_extent_.emplace(sample.extent, sample.position);
}

bool PassSearch::TooCloseLocked(uint64_t position) const {
	auto after = by_position_.upper_bound(position);
	if (after != by_position_.end() && after->first - position < spacing_) {
		return true;
	}
	return after != by_position_.begin() && position - std::prev(after)->first < spacing_;
}

void PassSearch::ThinLocked() {
	// A spacing that leaves at most half the cap over the pass's span (n samples each at least the spacing past the one
	// before span at least (n - 1) x it): the cap is then never met again, every later sample kept at least as far.
	const uint64_t span = medium_->End() - medium_->Begin();
	spacing_ = std::max<uint64_t>(spacing_ * 2, span / std::max<size_t>(max_samples_ / 2, 1) + 1);
	bool any = false;
	uint64_t last = 0;
	for (auto it = by_position_.begin(); it != by_position_.end();) {
		if (any && it->first - last < spacing_) {
			by_extent_.erase(it->second.extent);
			it = by_position_.erase(it);
		} else {
			last = it->first;
			any = true;
			++it;
		}
	}
}

void PassSearch::SetMaxSamples(size_t samples) {
	std::lock_guard<std::mutex> guard(lock_);
	max_samples_ = std::max<size_t>(samples, MIN_SAMPLES);
	if (by_position_.size() > max_samples_) {
		ThinLocked();
	}
}

uint64_t PassSearch::Spacing() const {
	std::lock_guard<std::mutex> guard(lock_);
	return spacing_;
}

size_t PassSearch::SampleBytes() {
	const size_t node = 4 * sizeof(void *);	 // as MemoryBytes counts a map node
	// A sample's node in each map, and an empty span's: the cap bounds the spans too (KeepEmpty).
	return (sizeof(PassSample) + sizeof(uint64_t) + node) + (sizeof(ExtentId) + sizeof(uint64_t) + node) +
		   (2 * sizeof(uint64_t) + node);
}

void PassSearch::KeepEmpty(uint64_t from, uint64_t to) {
	if (from >= to) {
		return;
	}
	std::lock_guard<std::mutex> guard(lock_);
	MarkRegionLocked(from, to);	 // read: groups that name no extent
	// Merge with every span that overlaps or touches [from, to).
	auto it = empty_.upper_bound(from);
	if (it != empty_.begin() && std::prev(it)->second >= from) {
		--it;
	}
	while (it != empty_.end() && it->first <= to) {
		from = std::min(from, it->first);
		to = std::max(to, it->second);
		it = empty_.erase(it);
	}
	if (empty_.size() < max_samples_) {
		empty_.emplace(from, to);
	}
}

void PassSearch::SkipEmptyLocked(uint64_t &from, uint64_t &to) const {
	// A span holding `from` moves it to the span's end; one holding the position just before `to`
	// moves `to` to the span's start. Merged spans do not touch, so one step each suffices.
	auto at_from = empty_.upper_bound(from);
	if (at_from != empty_.begin() && std::prev(at_from)->second > from) {
		from = std::prev(at_from)->second;
	}
	if (from < to) {
		auto at_to = empty_.lower_bound(to);
		if (at_to != empty_.begin() && std::prev(at_to)->second >= to && std::prev(at_to)->first < to) {
			to = std::max(from, std::prev(at_to)->first);
		}
	}
}

bool PassSearch::Find(const ExtentId &extent, uint64_t &position) {
	// The extent this thread found last, by this search's id: a scan reads a page at a time, eight to
	// an extent, and would otherwise take the lock for each (PR 2e: 3.8k of the samples a 16-task scan
	// waited in). A sample kept is never moved, so the answer stays right.
	struct LastFound {
		uint64_t search = 0;
		ExtentId extent;
		uint64_t position = 0;
	};
	static thread_local LastFound last;
	if (last.search == id_ && last.extent == extent) {
		position = last.position;
		return true;
	}
	if (FindLocked(extent, position)) {
		last.search = id_;
		last.extent = extent;
		last.position = position;
		return true;
	}
	return false;
}

//! A sample was found below `extent`, in its file.
static bool IsBelowInFile(const PassSample &below, const ExtentId &extent) {
	return below.position != UINT64_MAX && below.extent.file == extent.file && extent.extent > below.extent.extent;
}

void PassSearch::CountRead() {
	std::lock_guard<std::mutex> guard(lock_);
	reads_++;
}

bool PassSearch::KnownEmpty(uint64_t position) {
	// A group a search found empty is not read again (KeepEmpty).
	std::lock_guard<std::mutex> guard(lock_);
	auto span = empty_.upper_bound(position);
	return span != empty_.begin() && std::prev(span)->second > position;
}

bool PassSearch::Guess(const ExtentId &extent, const PassSample &below, Search &search, uint64_t &position) {
	if (!medium_->GroupPositions() || !IsBelowInFile(below, extent)) {
		return false;
	}
	const uint64_t apart = extent.extent - below.extent.extent;
	const uint64_t guess = below.position + apart;
	const bool known_empty = KnownEmpty(guess);
	if (guess < search.from || guess >= search.to || known_empty) {
		return false;
	}
	PassSample sample;
	uint64_t resumed = 0;
	const bool got = medium_->Probe(guess, guess + 1, sample, resumed);
	CountRead();
	if (!got) {
		KeepEmpty(guess, guess + 1);
		return false;
	}
	Keep(sample);
	if (sample.extent == extent) {
		position = sample.position;
		return true;
	}
	if (extent < sample.extent) {
		search.to = sample.position;
	} else {
		search.from = sample.next;
	}
	return false;
}

bool PassSearch::ReadWindow(const ExtentId &extent, const Search &search, uint64_t &position) {
	std::vector<PassSample> window;
	medium_->Window(search.from, search.to, UINT64_MAX, window);
	CountRead();
	// The window read every group of [from, to): the groups between those that name an extent
	// are empty, so each sample's `next` (and that of the sample ending at `from`) skips them,
	// and a later search for an extent in such a gap reads nothing.
	for (size_t i = 0; i < window.size(); i++) {
		window[i].next = i + 1 < window.size() ? window[i + 1].position : search.to;
	}
	bool found = false;
	for (const auto &sample : window) {
		Keep(sample);
		if (sample.extent == extent) {
			position = sample.position;
			found = true;
		}
	}
	KeepEmpty(search.from, window.empty() ? search.to : window.front().position);
	return found;
}

void PassSearch::SetRegionBytes(uint64_t bytes) {
	std::lock_guard<std::mutex> guard(lock_);
	if (!dynamic_cast<const ContainerPassMedium *>(medium_.get())) {
		return;	 // positions that are groups, not bytes
	}
	region_bytes_ = bytes;
	regions_.assign(bytes ? static_cast<size_t>((RegionCount() + 63) / 64) : 0, 0);
	regions_marked_ = 0;
	for (const auto &sample : by_position_) {
		MarkRegionLocked(sample.first, sample.second.next);
	}
}

uint64_t PassSearch::RegionCount() const {
	const uint64_t begin = medium_->Begin();
	const uint64_t end = medium_->End();
	if (region_bytes_ == 0 || end <= begin) {
		return 0;
	}
	return (end - 1) / region_bytes_ - begin / region_bytes_ + 1;
}

void PassSearch::MarkRegionLocked(uint64_t position, uint64_t next) {
	if (region_bytes_ == 0 || position < medium_->Begin()) {
		return;
	}
	const uint64_t first = medium_->Begin() / region_bytes_;
	const uint64_t count = RegionCount();
	const uint64_t last = std::max(position, next > 0 ? next - 1 : 0) / region_bytes_ - first;
	for (uint64_t region = position / region_bytes_ - first; region <= last && region < count; region++) {
		uint64_t &word = regions_[static_cast<size_t>(region / 64)];
		const uint64_t bit = 1ULL << (region % 64);
		if (!(word & bit)) {
			word |= bit;
			regions_marked_++;
		}
	}
}

uint64_t PassSearch::EstimateLocked(const ExtentId &extent) const {
	auto above = by_extent_.lower_bound(extent);
	if (above != by_extent_.end() && above->first == extent) {
		return above->second;
	}
	if (above == by_extent_.begin()) {
		return medium_->Begin();  // below every group known: the pass's head
	}
	auto below = std::prev(above);
	const auto lo = by_position_.find(below->second);
	const uint64_t from = lo == by_position_.end() ? below->second : lo->second.next;
	if (above == by_extent_.end()) {
		return from;  // above every group known (no tail read): just past the last
	}
	const uint64_t to = std::max(from, above->second);
	if (below->first.file == extent.file && above->first.file == extent.file &&
		above->first.extent > below->first.extent + 1) {
		// The extents between the two stored alike, as the search's own interpolation takes them (Interpolate).
		const double k = static_cast<double>(extent.extent - below->first.extent - 1);
		const double n = static_cast<double>(above->first.extent - below->first.extent - 1);
		return from + static_cast<uint64_t>(static_cast<double>(to - from) * k / n);
	}
	return from + (to - from) / 2;
}

uint64_t PassSearch::Cover(const std::vector<ExtentId> &wanted, uint64_t &marked, uint64_t &count) {
	marked = 0;
	count = 0;
	{
		std::lock_guard<std::mutex> guard(lock_);
		if (region_bytes_ == 0) {
			return 0;
		}
		if (wanted.empty()) {
			marked = regions_marked_;
			count = RegionCount();
			return 0;
		}
	}
	// An extent above every sample is placed between the last and the pass's end only once its tail is read (the open
	// has usually fetched it: the file's last block).
	const ExtentId top = *std::max_element(wanted.begin(), wanted.end());
	bool above = false;
	{
		std::lock_guard<std::mutex> guard(lock_);
		above = by_extent_.empty() || by_extent_.rbegin()->first < top;
	}
	if (above) {
		try {
			PrimeTail();
		} catch (OrderBroken &) {
			// Its searches meet the break where they read.
		}
	}
	std::lock_guard<std::mutex> guard(lock_);
	count = RegionCount();
	marked = regions_marked_;
	if (count == 0) {
		return 0;
	}
	std::vector<uint64_t> marks = regions_;
	const uint64_t first = medium_->Begin() / region_bytes_;
	uint64_t added = 0;
	for (const auto &extent : wanted) {
		const uint64_t region = EstimateLocked(extent) / region_bytes_ - first;
		if (region >= count) {
			continue;
		}
		uint64_t &word = marks[static_cast<size_t>(region / 64)];
		const uint64_t bit = 1ULL << (region % 64);
		if (!(word & bit)) {
			word |= bit;
			added++;
		}
	}
	marked += added;
	return added;
}

double PassSearch::CoveredShare(const std::vector<ExtentId> &wanted) {
	uint64_t marked = 0;
	uint64_t count = 0;
	Cover(wanted, marked, count);
	return count ? static_cast<double>(marked) / static_cast<double>(count) : 0;
}

uint64_t PassSearch::RegionsUnread(const std::vector<ExtentId> &wanted) {
	uint64_t marked = 0;
	uint64_t count = 0;
	return Cover(wanted, marked, count);
}

bool PassSearch::Swept() const {
	return swept_.load(std::memory_order_acquire);
}

void PassSearch::GiveUpSweep() {
	sweep_given_up_.store(true, std::memory_order_release);
}

bool PassSearch::SweepGivenUp() const {
	return sweep_given_up_.load(std::memory_order_acquire);
}

bool PassSearch::NoteSweepSkipped() {
	return !sweep_skip_noted_.exchange(true, std::memory_order_acq_rel);
}

size_t PassSearch::MaxSamples() const {
	std::lock_guard<std::mutex> guard(lock_);
	return max_samples_;
}

bool PassSearch::Sweep(uint64_t range_bytes, size_t in_flight, const SweepFetch &fetch) {
	auto container = dynamic_cast<const ContainerPassMedium *>(medium_.get());
	if (!container || SweepGivenUp()) {
		return false;
	}
	std::unique_lock<std::mutex> once(sweep_lock_, std::try_to_lock);
	if (!once.owns_lock()) {
		return false;  // another thread sweeps it
	}
	if (swept_.load(std::memory_order_acquire)) {
		return true;
	}
	try {
		SweepLocked(*container, range_bytes, in_flight, fetch);
	} catch (OrderBroken &) {
		GiveUpSweep();
		throw;
	}
	{
		// The pass's last groups are kept: a search finding no group above its extent need not read the tail.
		std::lock_guard<std::mutex> tail(tail_lock_);
		tail_done_ = true;
	}
	swept_.store(true, std::memory_order_release);
	return true;
}

void PassSearch::SweepLocked(const ContainerPassMedium &container, uint64_t range_bytes, size_t in_flight,
							 const SweepFetch &fetch) {
	// A range at least the resync's reach twice over, so a walk past its end by the reach stays in the next range.
	const uint64_t reach = container.ProbeReach();
	range_bytes = std::max<uint64_t>(range_bytes, 2 * reach);
	in_flight = std::max<size_t>(in_flight, 1);
	const uint64_t begin = container.Begin();
	const uint64_t end = container.End();
	const uint64_t size = container.File().Size();
	std::vector<uint64_t> starts;
	for (uint64_t at = begin; at < end; at += range_bytes) {
		starts.push_back(at);
	}
	struct Walked {
		uint64_t start = 0;
		std::vector<PassSample> groups;
		std::vector<uint64_t> tail;	 // the blocks walked past the range's end, and where the walk stopped
	};
	std::vector<uint64_t> previous_tail;
	bool has_previous = false;
	uint64_t last_end = begin;	// the end of the last group kept: what lies between it and the next names no extent
	uint64_t last_position = 0;
	bool any = false;
	for (size_t wave = 0; wave < starts.size(); wave += in_flight) {
		const size_t n = std::min(in_flight, starts.size() - wave);
		// The wave's ranges, and as far past the last as its walk reads (the reach, and the last block whole).
		const uint64_t wave_end = wave + n < starts.size() ? starts[wave + n] : end;
		const uint64_t span_end = std::min(size, wave_end + reach + ContainerPassMedium::MAX_BLOCK_BYTES);
		std::vector<std::pair<uint64_t, uint64_t>> span{std::make_pair(starts[wave], span_end - starts[wave])};
		std::shared_ptr<void> pins = fetch ? fetch(container.File(), span) : nullptr;
		std::vector<Walked> walked(n);
		std::vector<std::exception_ptr> errors(n);
		std::vector<std::function<void()>> jobs;
		for (size_t i = 0; i < n; i++) {
			jobs.push_back([&, i]() {
				try {
					const size_t k = wave + i;
					const uint64_t at = starts[k];
					const uint64_t next = k + 1 < starts.size() ? starts[k + 1] : end;
					uint64_t from = at;
					if (at != begin) {
						// A range's first block, by resync: it settles on the fourth of four chained headers, so the
						// blocks before it are the previous range's, whose walk runs past its end by the reach.
						PassSample first;
						uint64_t resumed = next;
						container.Probe(at, next, first, resumed);
						from = resumed;
					}
					walked[i].start = from;
					container.Walk(from, std::min(end, next + reach), walked[i].groups, next, &walked[i].tail);
				} catch (...) {
					errors[i] = std::current_exception();
				}
			});
		}
		RunSideBySide(jobs);
		for (auto &error : errors) {
			if (error) {
				std::rethrow_exception(error);
			}
		}
		for (const auto &w : walked) {
			if (has_previous && std::find(previous_tail.begin(), previous_tail.end(), w.start) == previous_tail.end()) {
				throw OrderBroken(WhereIn(medium_->Name(), w.start) +
								  ": a sweep's range starts at a block the walk before it did not lead to");
			}
			for (const auto &sample : w.groups) {
				if (any && sample.position <= last_position) {
					continue;  // the previous range's walk, past its end, kept it
				}
				KeepEmpty(last_end, sample.position);
				Keep(sample);
				last_end = sample.next;
				last_position = sample.position;
				any = true;
			}
			previous_tail = w.tail;
			has_previous = true;
		}
	}
	KeepEmpty(last_end, end);
}

void PassSearch::Prime(uint64_t span, uint64_t max_groups) {
	const uint64_t from = medium_->Begin();
	const uint64_t to = medium_->End() - from > span ? from + span : medium_->End();
	if (to <= from) {
		return;
	}
	std::vector<PassSample> window;
	medium_->Window(from, to, max_groups, window);
	CountRead();
	// Not ReadWindow's: its window ends at a known group, a head at any byte. The groups between two read are empty;
	// the last keeps its own end (the window read it whole), so nothing past it is taken for empty.
	for (size_t i = 0; i + 1 < window.size(); i++) {
		window[i].next = window[i + 1].position;
		if (!(window[i].extent < window[i + 1].extent)) {
			// A head out of order is kept by none of its samples (review: one kept below a break would confine a
			// later search away from the group past it); the search's own reads meet the break and give up there.
			return;
		}
	}
	for (const auto &sample : window) {
		Keep(sample);
	}
	if (!window.empty()) {
		KeepEmpty(from, window.front().position);
	}
}

bool PassSearch::Interpolate(const ExtentId &extent, const Search &search, double &estimate, double &per_extent) const {
	const bool bounded = search.lo.file == extent.file && search.hi.file == extent.file &&
						 search.lo.extent < extent.extent && extent.extent < search.hi.extent;
	if (!bounded || medium_->GroupPositions() || strategy_ != Strategy::Bisect || search.to <= search.from) {
		return false;
	}
	// The extents strictly between the bounding groups share [from, to); `extent` is the k-th of them, about k / n of
	// the way in, as though they were stored alike (a table's extents, loaded together, nearly are). Doubles: k * span
	// can pass 2^64 for a file of terabytes, and the answer need not be exact.
	const double k = static_cast<double>(extent.extent - search.lo.extent - 1);
	const double n = static_cast<double>(search.hi.extent - search.lo.extent - 1);
	per_extent = static_cast<double>(search.to - search.from) / n;
	estimate = per_extent * k;
	return true;
}

uint64_t PassSearch::ProbeAt(const ExtentId &extent, const Search &search, bool &interpolated) const {
	const uint64_t span = search.to - search.from;
	const uint64_t reach = medium_->ProbeReach();
	double estimate = 0;
	double per_extent = 0;
	interpolated = !search.bisect_next && span > 2 * reach && Interpolate(extent, search, estimate, per_extent);
	if (!interpolated) {
		return search.from + span / 2;
	}
	// Aimed `reach` below the estimate, and never within `reach` of `to`: a probe settles up to `reach` past where it
	// lands, so aimed at the extent's group it returned the third group after it, and aimed into the interval's last
	// blocks it settled past `to` -- and the search then read [from, to) whole (review: 15.7 MB in one buffer). It
	// lands at or below the extent; ReadAhead takes it from there.
	const uint64_t at = static_cast<uint64_t>(std::min(estimate, static_cast<double>(span)));
	const uint64_t into = at > reach ? at - reach : 0;
	return search.from + std::min<uint64_t>(into, span - reach);
}

bool PassSearch::ReadAhead(const ExtentId &extent, const Search &search, uint64_t limit, uint64_t &position) {
	std::vector<PassSample> window;
	medium_->Window(search.from, limit, UINT64_MAX, window);
	CountRead();
	// The groups between two read are empty; the last keeps the end its group has (not `limit`, which may lie inside
	// a block: a later search starts at a group).
	for (size_t i = 0; i + 1 < window.size(); i++) {
		window[i].next = window[i + 1].position;
	}
	bool found = false;
	for (const auto &sample : window) {
		Keep(sample);
		if (sample.extent == extent) {
			position = sample.position;
			found = true;
		}
	}
	if (!window.empty()) {
		KeepEmpty(search.from, window.front().position);
	}
	return found;
}

bool PassSearch::ProbeOnce(const ExtentId &extent, Search &search, uint64_t &position) {
	const uint64_t span = search.to - search.from;
	bool interpolated = false;
	uint64_t mid = ProbeAt(extent, search, interpolated);
	if (search.galloping) {
		mid = search.from + std::min(search.step, (search.to - search.from) / 2);
		search.step = search.step > UINT64_MAX / 2 ? search.step : search.step * 2;
	}
	PassSample sample;
	uint64_t resumed = 0;
	const bool got = medium_->Probe(mid, search.to, sample, resumed);
	CountRead();
	// After an interpolated probe that left more than half the interval, the next one bisects.
	auto settle = [&](bool found) {
		search.bisect_next = interpolated && search.to - search.from > span / 2;
		return found;
	};
	if (!got && resumed >= search.to) {
		// The probe settled past the interval (fewer than four blocks start in [mid, to)): read
		// what is left at once.
		search.window_rest = true;
		return settle(false);
	}
	if (!got) {
		search.galloping = false;
		// Nothing from where the probe settled (`mid` in a file; the block a resync found, past
		// the blocks it passed over, which stay in the interval) to `to` names an extent.
		KeepEmpty(resumed, search.to);
		search.to = resumed;
		return settle(false);
	}
	// The groups between where the probe settled and the one it found name no extent.
	KeepEmpty(resumed, sample.position);
	Keep(sample);
	if (sample.extent == extent) {
		position = sample.position;
		return true;
	}
	if (sample.extent < extent) {
		search.from = sample.next;
		search.lo = sample.extent;
	} else {
		search.galloping = false;
		search.to = resumed;
		search.hi = sample.extent;
	}
	return settle(false);
}

bool PassSearch::NarrowLocked(const ExtentId &extent, Search &search, uint64_t &position) const {
	uint64_t from = 0;
	uint64_t to = 0;
	PassSample below;
	PassSample above;
	if (Bounds(extent, from, to, position, &below, &above)) {
		return true;
	}
	if (from > search.from && from < search.to) {
		search.from = from;
		search.lo = below.extent;
	}
	if (to < search.to && to > search.from) {
		search.to = to;
		search.hi = above.extent;
	}
	return false;
}

void PassSearch::PrimeTail() {
	// Not std::call_once: a callable that throws (a remote read failing) can leave its flag stuck on some libstdc++
	// targets (GCC PR 66146), and the cached search would then wait forever; a read that threw is tried again.
	std::lock_guard<std::mutex> guard(tail_lock_);
	if (tail_done_) {
		return;
	}
	auto read = [this]() {
		const uint64_t begin = medium_->Begin();
		const uint64_t end = medium_->End();
		for (uint64_t span = medium_->WindowSpan(); span > 0; span *= 2) {
			const uint64_t from = end - begin > span ? end - span : begin;
			PassSample first;
			uint64_t resumed = 0;
			const bool got = medium_->Probe(from, end, first, resumed);
			CountRead();
			if (!got) {
				if (from == begin || span >= 4 * medium_->WindowSpan()) {
					return;	 // no group names an extent near the end: the searches bisect
				}
				continue;
			}
			std::vector<PassSample> window;
			medium_->Window(first.position, end, UINT64_MAX, window);
			CountRead();
			// The window read every group to the pass's end: the groups between two read, and past the last, are
			// empty. Out of order, it keeps nothing (as Prime's head): the searches meet the break themselves.
			for (size_t i = 0; i < window.size(); i++) {
				window[i].next = i + 1 < window.size() ? window[i + 1].position : end;
				if (i + 1 < window.size() && !(window[i].extent < window[i + 1].extent)) {
					return;
				}
			}
			try {
				for (const auto &sample : window) {
					Keep(sample);
				}
			} catch (OrderBroken &) {
				return;	 // against the samples kept: the searches meet it themselves
			}
			return;
		}
	};
	read();
	tail_done_ = true;
}

bool PassSearch::FindLocked(const ExtentId &extent, uint64_t &position) {
	Search search;
	PassSample below;
	PassSample above;
	{
		std::lock_guard<std::mutex> guard(lock_);
		if (Bounds(extent, search.from, search.to, position, &below, &above)) {
			return true;
		}
	}
	if (!medium_->GroupPositions() && strategy_ == Strategy::Bisect &&
		(above.position == UINT64_MAX || above.extent.file != extent.file) &&
		search.to - search.from > medium_->WindowSpan()) {
		// Nothing above `extent` in its file to interpolate towards: the pass's end, read once (PrimeTail). Not for an
		// interval one window reads (review of #702: a lookup a local window answers waited on a pass-wide read).
		PrimeTail();
		std::lock_guard<std::mutex> guard(lock_);
		if (Bounds(extent, search.from, search.to, position, &below, &above)) {
			return true;
		}
	}
	if (below.position != UINT64_MAX) {
		search.lo = below.extent;
	}
	if (above.position != UINT64_MAX) {
		search.hi = above.extent;
	}
	// A guess first, where positions are groups: a pass's groups name ascending extents, so with no
	// group between them that names none (zero units, pads), `extent`'s group lies as many groups past
	// the sample below it as their extents are apart -- exactly there for a table whose extents follow
	// one another in the pass. One group read: it is the extent, or it narrows the interval to either
	// side of it and the search goes on. Without it, tasks scanning units ahead of the samples the
	// others have found gallop from those samples through groups of the others' units (measured on
	// 16 tasks: 4.3 decodes a block; PR 2e).
	if (Guess(extent, below, search, position)) {
		return true;
	}
	// Galloping until a probe lands past the target; from then on the interval brackets it.
	search.galloping = strategy_ == Strategy::Gallop;
	for (;;) {
		{
			std::lock_guard<std::mutex> guard(lock_);
			// What other threads' reads found since: a narrower interval, or the extent itself.
			if (NarrowLocked(extent, search, position)) {
				return true;
			}
			SkipEmptyLocked(search.from, search.to);
		}
		if (search.from >= search.to) {
			return false;
		}
		if (search.window_rest || search.to - search.from <= medium_->WindowSpan()) {
			return ReadWindow(extent, search, position);
		}
		// The extent expected within half a window of `from` (an interpolated probe landed just below it): the groups
		// up to a little past where it should be, read at once, where a probe would settle past it. Never twice in a
		// row: a window that did not reach it (groups stored less alike than the estimate took) is followed by a probe.
		double estimate = 0;
		double per_extent = 0;
		if (!search.after_window && Interpolate(extent, search, estimate, per_extent) &&
			estimate <= static_cast<double>(medium_->WindowSpan() / 2)) {
			search.after_window = true;
			const double ahead = estimate + 2 * per_extent + static_cast<double>(medium_->ProbeReach());
			const uint64_t span = search.to - search.from;
			// At most a window (review of #702): `per_extent` is the bounding samples' bytes over their extents, so a
			// sample far above whose extent lies few extents up -- a probe that kept a planted chain's block -- made it
			// the whole distance, one read and one buffer of it. A window that falls short is followed by a probe.
			const uint64_t limit =
				search.from +
				std::min<uint64_t>(std::min<uint64_t>(static_cast<uint64_t>(ahead), span), medium_->WindowSpan());
			if (ReadAhead(extent, search, limit, position)) {
				return true;
			}
			continue;
		}
		search.after_window = false;
		if (ProbeOnce(extent, search, position)) {
			return true;
		}
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
