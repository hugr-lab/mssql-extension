// Fuzz harness: a compressed SQL Server backup's MSSQLBAK container (spec 085 tasks 4 and 7a, DQ-41).
//
// The bytes are a container file: its header, its block chain walked whole and located from its
// tail (seek index, checkpoints), its media label (the TAPE block in its header), its data set read
// across blocks and walked as MTF, and its page index built both ways (DQ-41: galloping through the
// chain walked from known blocks, and trust_layout's resync search over its blocks), its pages read
// and its allocation map asked. Compressed blocks go to the real MS_XPRESS decoder or, when
// the header says ZSTD, to a decoder that copies (the zstd library is fuzzed upstream). Every
// malformed input must end in a FormatError; any sanitizer report, signal, hang or other exception
// is a real bug.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "backup/backup_allocation.hpp"
#include "backup/backup_bytes.hpp"
#include "backup/backup_container.hpp"
#include "backup/backup_mtf.hpp"
#include "backup/backup_page_index.hpp"
#include "backup/backup_pass_search.hpp"
#include "backup/backup_set.hpp"
#include "backup/backup_xpress.hpp"

using namespace duckdb::mssql::backup;

static volatile size_t g_sink = 0;

static void Copy(const uint8_t *in, size_t n, uint8_t *out, size_t m) {
	std::memset(out, 0, m);
	std::memcpy(out, in, std::min(n, m));
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	MemoryAccess file("fuzz_comp.bak", data, size);
	BlockDecoder decoder = Copy;
	BlockDecoder prefix_decoder;
	try {
		if (!IsContainer(file)) {
			return 0;
		}
		auto header = ReadContainerHeader(file);
		if (header.algorithm == CompressionAlgorithm::MsXpress) {
			decoder = [](const uint8_t *in, size_t n, uint8_t *out, size_t m) { XpressHuffmanDecode(in, n, out, m); };
			prefix_decoder = [](const uint8_t *in, size_t n, uint8_t *out, size_t m) {
				XpressHuffmanDecodePrefix(in, n, out, m);
			};
		}
	} catch (FormatError &) {
		return 0;
	}
	uint32_t block_size = 4096;
	try {
		auto tape = ReadContainerTape(file, decoder);
		try {
			block_size = ContainerBlockSize(tape);
		} catch (FormatError &) {
		}
		MemoryAccess label("label", tape.data(), tape.size());
		BackupSetHeader set;
		ReadMediaFields(label, WalkMtfTape(label), set);
		g_sink += set.family_count;
	} catch (FormatError &) {
	}
	// The review of #815, (4): the sets located once, and each one's chain's first block decoded alone -- the SSET
	// identity a refresh checks a set read before by.
	try {
		const auto sets = LocateContainerSets(file, block_size);
		for (uint32_t position = 1; position <= 2; position++) {
			try {
				const auto head = ReadChainHead(file, LocateFilemarks(file, block_size, sets, position), decoder);
				Guid guid;
				uint32_t number = 0;
				if (ReadSsetIdentity(head.data(), head.size(), guid, number)) {
					g_sink += number + guid.bytes[0];
				}
			} catch (FormatError &) {
			}
		}
	} catch (FormatError &) {
	}
	// Spec 101: a later set of a container of several too, placed by the last SFMB's filemark list.
	for (int located = 0; located < 4; located++) {
		try {
			BlockChain chain;
			std::vector<SeekEntry> seek;
			const uint32_t position = located < 2 ? 1 : 2;
			if (located % 2) {
				if (!OpenChainFromTail(file, LocateFilemarks(file, block_size, position), chain, seek)) {
					continue;
				}
			} else {
				chain = WalkChain(file, LocateFilemarks(file, block_size, position));
				seek = ReadSeekIndex(file, chain);
			}
			ContainerStream stream(file, chain, decoder);
			// Reads across blocks, from both ends of the data set.
			std::vector<uint8_t> bytes(std::min<uint64_t>(stream.Size(), 300000));
			if (!bytes.empty()) {
				stream.ReadAt(0, bytes.data(), bytes.size());
				stream.ReadAt(stream.Size() - bytes.size(), bytes.data(), bytes.size());
				g_sink += bytes[0];
			}
			// Spec 097 D3: blocks placed by arithmetic between the chain's checkpoints, on a stream with no decoder
			// (the only one it places for), the run's first MiB read where it puts them.
			{
				ContainerStream stored(file, chain, BlockDecoder());
				for (size_t i = 0; i + 1 < chain.checkpoints.size() && i < 4; i++) {
					const uint64_t from = chain.checkpoints[i].logical + chain.checkpoints[i].output;
					const uint64_t to = chain.checkpoints[i + 1].logical;
					try {
						if (from < to && stored.PlaceByStride(from, to)) {
							std::vector<uint8_t> run(static_cast<size_t>(std::min<uint64_t>(to - from, 1 << 20)));
							// Spec 097 task 4 part 2: the run's blocks read ahead first, as the scan's read-ahead does.
							g_sink += stored.PrefetchPlaced(from, run.size()) ? 1 : 0;
							stored.ReadAt(from, run.data(), run.size());
							g_sink += run[0] + stored.PlacedReads();
						}
					} catch (FormatError &) {
					}
				}
			}
			try {
				auto layout = WalkMtfDataSet(stream, block_size);
				auto set = ReadBackupSet(stream, layout);
				g_sink += set.files.size();
				// The page index both ways (DQ-41): through the chain walked from known blocks
				// (gallop), and trust_layout's resync search over the container's blocks.
				ContainerFamily container;
				container.file = &file;
				container.stream = &stream;
				container.seek = &seek;
				container.chain_end = chain.end;
				container.decoder = decoder;
				container.prefix_decoder = prefix_decoder;	// the search's prefix probes (spec 097 D8)
				FamilyStream family;
				family.stream = &stream;
				family.layout = &layout;
				family.container = &container;
				for (int trust = 0; trust < 2; trust++) {
					try {
						PageIndexOptions options;
						options.full_backup = set.kind == BackupKind::Full;
						options.trust_layout = trust == 1;
						auto index = BuildPageIndex(std::vector<FamilyStream>{family}, options);
						std::vector<uint8_t> page;
						for (uint32_t p = 0; p < 64; p += 5) {
							try {
								g_sink += index.ReadPage(1, p, page, true) ? page[1] : 0;
							} catch (FormatError &) {
							}
						}
						// Spec 097 D8 (review of #702): the extents in ascending order through one copy, as a scan
						// reads them (the chain's next block under trust_layout, the fallback to the headers).
						// Exercised for the sanitizers, not compared with ReadPage: a crafted file can place an extent
						// twice where both placements fit the order, and the default accepts that (spec 085 §
						// Security).
						ExtentCopy extent;
						PrefetchCursor ahead;
						for (uint32_t first = 0; first < 64; first += 8) {
							try {
								// Spec 097 task 4 part 2: read ahead first, as the scan's read-ahead does (its own
								// cursor along the chain's next blocks), then read.
								index.PrefetchExtent(1, first, ahead);
							} catch (FormatError &) {
							}
							try {
								if (index.ReadExtent(1, first, extent, true)) {
									g_sink += extent.units[1] + (extent.failed[0].empty() ? 0 : 1);
								}
							} catch (FormatError &) {
							}
						}
						try {
							AllocationMap allocation(index, {1});
							for (uint32_t p = 0; p < 64; p++) {
								g_sink += allocation.IsLive(1, p) ? 1 : 0;
							}
						} catch (FormatError &) {
						}
					} catch (FormatError &) {
					}
				}
			} catch (FormatError &) {
			}
		} catch (FormatError &) {
		}
	}
	return 0;
}
