#include "backup/backup_opened.hpp"

#include "backup/backup_key_secret.hpp"

#include "backup/backup_boot.hpp"
#include "backup/backup_deflate.hpp"
#include "backup/backup_function_common.hpp"
#include "backup/backup_iam.hpp"
#include "backup/backup_pass_search.hpp"
#include "backup/backup_xpress.hpp"
#include "backup/backup_zstd.hpp"
#include "connection/mssql_settings.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/storage/buffer_manager.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <map>
#include <mutex>
#include <new>
#include <set>

namespace duckdb {
namespace mssql {
namespace backup {

// Spec 087 (TDE): what a page TDE leaves in clear is told by its header -- version 1, then the type: the
// boot page (13) and the file header (15) are not encrypted, nor the 96-byte header of any page.
static constexpr uint8_t TDE_PAGE_VERSION = 1;
static constexpr uint8_t TDE_PAGE_BOOT = 13;
static constexpr uint8_t TDE_PAGE_FILE_HEADER = 15;
static constexpr size_t TDE_PAGE_HEADER = 96;

static constexpr uint16_t MEDIA_ATTRIBUTE_CHECKSUM = 0x100;

const RandomAccess &OpenedFamily::Stream() const {
	if (data_set) {
		return *data_set;
	}
	return *access;
}

static BlockDecoder DecoderFor(CompressionAlgorithm algorithm) {
	switch (algorithm) {
	case CompressionAlgorithm::Zstd:
		return [](const uint8_t *in, size_t in_size, uint8_t *out, size_t out_size) {
			ZstdDecode(in, in_size, out, out_size);
		};
	case CompressionAlgorithm::QatDeflate:
		return [](const uint8_t *in, size_t in_size, uint8_t *out, size_t out_size) {
			GzipDecode(in, in_size, out, out_size);
		};
	case CompressionAlgorithm::MsXpress:
		return [](const uint8_t *in, size_t in_size, uint8_t *out, size_t out_size) {
			XpressHuffmanDecode(in, in_size, out, out_size);
		};
	default:
		return BlockDecoder();
	}
}

// Spec 097 D8: a block's first `out_size` bytes only (a search reads a block's extent from its first page's header).
// MS_XPRESS only: zstd decodes a 64 KB frame's one block whole whatever is asked of it (measured: no gain), so a
// ZSTD block is decoded whole, its frame checked as ZstdDecode checks it. So is a QAT_DEFLATE one: libdeflate decodes
// whole members only.
static BlockDecoder PrefixDecoderFor(CompressionAlgorithm algorithm) {
	switch (algorithm) {
	case CompressionAlgorithm::MsXpress:
		return [](const uint8_t *in, size_t in_size, uint8_t *out, size_t out_size) {
			XpressHuffmanDecodePrefix(in, in_size, out, out_size);
		};
	default:
		return BlockDecoder();
	}
}

static uint64_t NextBackupId() {
	static std::atomic<uint64_t> next{1};
	return next.fetch_add(1);
}

//! A family file's sets, located once for every set opened of it (oluies's review of #815: (3) a history's count of
//! them is the file's, not its first set's open; (4) a position does not locate them again). A container's header, its
//! keys and its media label are read once with them.
struct FamilySets {
	bool container = false;
	ContainerHeader header;
	ContainerKeys keys;
	BlockDecoder decoder;
	BlockDecoder prefix_decoder;
	std::vector<uint8_t> tape;
	uint32_t block_size = 0;
	std::vector<MtfSetBounds> bounds;  // a container's (LocateContainerSets)
	MtfFileSets plain;
	//! The file's count of sets, and whether they are all of them: a plain file's as OpenedFamily::sets / sets_known
	//! give it; a container's its list's, or 1 and not known with none.
	uint32_t count = 1;
	bool known = true;
};

//! File `file` of `headers`, as a family reads it.
static std::unique_ptr<BoundFile> FamilyFile(const OpenedHeaders &headers, size_t file) {
	const auto &key = headers.files[file];
	return std::unique_ptr<BoundFile>(new BoundFile(headers.id, file, key.path, key.size, headers.own_binding.get()));
}

//! `cache`: the unwraps of this open, so a striped set's families (one wrapped key) cost one unwrap a layer.
static FamilySets LocateFamilySets(ClientContext &context, const OpenedHeaders &headers, size_t file,
								   UnwrapCache *cache) {
	FamilySets located;
	const auto access = FamilyFile(headers, file);
	const std::string &path = headers.files[file].path;
	if (!IsContainer(*access)) {
		located.plain = LocateMtfFileSets(*access);
		located.count = located.plain.count;
		located.known = located.plain.all;
		return located;
	}
	located.container = true;
	located.header = ReadContainerHeader(*access);
	if (located.header.encrypted) {
		// Spec 087 D3: the secret whose scope and thumbprint select it; its private key unwraps the
		// backup's key (a named error when none does).
		located.keys.backup = SelectContentKey(context, path, located.header.encryptor_thumbprint,
											   located.header.wrapped_key, "a backup", cache);
	}
	if (located.header.tde) {
		// E4c: a TDE database's compressed backup -- its blocks under the DEK the header keeps wrapped.
		located.keys.dek = SelectContentKey(context, path, located.header.tde_thumbprint, located.header.wrapped_dek,
											"a backup of a TDE database, its DEK", cache);
	}
	located.decoder = DecoderFor(located.header.algorithm);
	located.prefix_decoder = PrefixDecoderFor(located.header.algorithm);
	// The container's layout is in the backup's blocks, which its media label names (BLOCKSIZE: 64 KB for a
	// BACKUP TO URL, 2026-11-29): read before the chain.
	located.tape = ReadContainerTape(*access, located.decoder, located.keys, located.header.tde);
	located.block_size = ContainerBlockSize(located.tape);
	// The count is the list's, no set's filemarks probed: an open checks its own set's (LocateFilemarks).
	located.bounds = LocateContainerSets(*access, located.block_size);
	located.count = located.bounds.empty() ? 1 : static_cast<uint32_t>(located.bounds.size());
	located.known = !located.bounds.empty();
	return located;
}

//! Set `headers.position` of file `file`, its sets `located` (LocateFamilySets).
static std::unique_ptr<OpenedFamily> OpenFamily(const OpenedHeaders &headers, size_t file, const FamilySets &located) {
	std::unique_ptr<OpenedFamily> f(new OpenedFamily());
	f->file = file;
	f->access = FamilyFile(headers, file);
	const RandomAccess &access = *f->access;
	if (located.container) {
		f->container = true;
		f->container_header = located.header;
		f->keys = located.keys;
		f->decoder = located.decoder;
		f->prefix_decoder = located.prefix_decoder;
		const auto marks = LocateFilemarks(access, located.block_size, located.bounds, headers.position);
		f->sets = marks.sets;
		f->sets_known = marks.listed;
		// DQ-41: the chain located from the file's tail, walked only where it is read; a tail of
		// another layout is walked whole.
		if (!OpenChainFromTail(access, marks, f->chain, f->seek)) {
			f->chain = WalkChain(access, marks);
			f->seek = ReadSeekIndex(access, f->chain);
		}
		ChainBlock first;
		if (f->container_header.tde && FirstBlockWithOutput(access, f->chain, first) && !first.DekLayer()) {
			// Spec 101 E14: SQL Server 2017 writes a set appended to a TDE database's compressed backup as any
			// compressed one, a TDE database's pages in it still under their DEK (its boot page names it: ApplyTde) --
			// of any database. The header's DEK is the first set's and the media label's alone.
			f->container_header.tde = false;
		}
		f->tape = located.tape;
		f->data_set.reset(new ContainerStream(access, f->chain, f->decoder, f->keys));
		f->layout = WalkMtfDataSet(*f->data_set, located.block_size);
		const MtfBlock *sset = f->layout.Find("SSET");
		if (sset && DataSetNumber(*sset) != headers.position) {
			throw FormatError("backup file \"" + access.Name() + "\": backup set " + std::to_string(headers.position) +
							  " is found where the file's filemarks place it, but its SSET says it is set " +
							  std::to_string(DataSetNumber(*sset)));
		}
	} else {
		f->layout = WalkMtfSet(access, located.plain, headers.position);
		f->sets = located.count;
		f->sets_known = located.known;
	}
	const RandomAccess &stream = f->Stream();
	f->set = ReadBackupSet(stream, f->layout);
	if (f->container) {
		// The container keeps its media label in its header, outside its data set (read at the open, above).
		const auto &tape = f->tape;
		MemoryAccess label(access.Name() + " (media label)", tape.data(), tape.size());
		ReadMediaFields(label, WalkMtfTape(label), f->set);
	}
	// One place for a plain file and a container alike (oluies's re-review of cff64c5f): either kind's family count is
	// known here -- a container's is its label's, read just above; asked before it, a streamless container family
	// finds a count of 0 and is refused (stripe_log_enc_short_2.trn).
	RequireStripedIfStreamless(access.Name(), f->set);
	for (const auto &block : f->layout.blocks) {
		for (const auto &s : block.streams) {
			if ((s.id == "MQDA" || s.id == "MQTL") && (s.media_attributes & MEDIA_ATTRIBUTE_CHECKSUM)) {
				f->checksums = true;
			}
		}
	}
	return f;
}

static FileBinding IdentityBinding(const OpenedHeaders &headers, const StatementFiles &files) {
	FileBinding binding;
	binding.backup = headers.id;
	binding.files = &files;
	for (size_t i = 0; i < headers.files.size(); i++) {
		binding.file_of.push_back(i);
	}
	return binding;
}

//! `opened`'s files and families, read through `files` (bound to the thread meanwhile).
static void FillHeaders(OpenedHeaders *opened, const StatementFiles &files, uint32_t position) {
	const auto &source = files.Source();
	opened->id = NextBackupId();
	opened->position = position;
	for (size_t i = 0; i < source.FileCount(); i++) {
		BackupFileKey key;
		key.path = source.Path(i);
		key.size = source.FileSize(i);
		key.version = source.VersionTag(i);
		opened->files.push_back(std::move(key));
	}
	if (opened->own_binding) {
		*opened->own_binding = IdentityBinding(*opened, files);
	}
	const FileBinding binding = IdentityBinding(*opened, files);
	BindFiles bound(binding);
	UnwrapCache unwrapped;
	std::vector<size_t> all(opened->files.size());
	for (size_t i = 0; i < all.size(); i++) {
		all[i] = i;
	}
	files.FetchEdges(all);
	for (size_t i = 0; i < opened->files.size(); i++) {
		try {
			opened->families.push_back(
				OpenFamily(*opened, i, LocateFamilySets(files.Context(), *opened, i, &unwrapped)));
		} catch (FormatError &e) {
			// Name the file where the parser below could not (a ByteReader knows offsets only).
			const std::string &path = opened->Path(i);
			if (std::string(e.what()).find(path) != std::string::npos) {
				throw;
			}
			throw FormatError("backup file \"" + path + "\": " + e.what());
		}
	}
	auto &families = opened->families;
	const auto &first = *families.front();
	for (const auto &f : families) {
		if (f->container != first.container) {
			throw FormatError("backup files \"" + opened->Path(first.file) + "\" and \"" + opened->Path(f->file) +
							  "\": one is a compressed container and the other is not, not one media set");
		}
		if (f->set.backup_set_guid.bytes != first.set.backup_set_guid.bytes) {
			throw FormatError("backup files \"" + opened->Path(first.file) + "\" and \"" + opened->Path(f->file) +
							  "\" belong to different backup sets (" + first.set.backup_set_guid.ToString() + ", " +
							  f->set.backup_set_guid.ToString() + ")");
		}
	}
	if (first.set.family_count == 0) {
		throw FormatError("backup file \"" + opened->Path(first.file) +
						  "\": its TAPE block carries no RAID stream, so its media set's families are unknown");
	}
	// E2 R9: every family of the media set, once.
	const uint32_t count = first.set.family_count;
	std::map<uint32_t, size_t> by_sequence;
	for (size_t i = 0; i < families.size(); i++) {
		const auto &set = families[i]->set;
		const std::string &path = opened->Path(families[i]->file);
		if (set.media_set_guid.bytes != first.set.media_set_guid.bytes || set.family_count != count) {
			throw FormatError("backup file \"" + path + "\" is a family of another media set than \"" +
							  opened->Path(first.file) + "\"");
		}
		if (set.family_sequence_number == 0 || set.family_sequence_number > count) {
			throw FormatError("backup file \"" + path + "\" says it is family " +
							  std::to_string(set.family_sequence_number) + " of " + std::to_string(count));
		}
		if (!by_sequence.emplace(set.family_sequence_number, i).second) {
			throw FormatError("backup files \"" +
							  opened->Path(families[by_sequence[set.family_sequence_number]]->file) + "\" and \"" +
							  path + "\" are both family " + std::to_string(set.family_sequence_number) +
							  " of the media set");
		}
	}
	if (by_sequence.size() != count) {
		std::string missing;
		for (uint32_t n = 1; n <= count; n++) {
			if (!by_sequence.count(n)) {
				missing += (missing.empty() ? "" : ", ") + std::to_string(n);
			}
		}
		throw FormatError("backup file \"" + opened->Path(first.file) + "\" is one family of a media set of " +
						  std::to_string(count) + ": the families with FamilySequenceNumber " + missing +
						  " are missing (give every file of the set)");
	}
	std::vector<std::unique_ptr<OpenedFamily>> ordered;
	for (auto &entry : by_sequence) {
		ordered.push_back(std::move(families[entry.second]));
	}
	// The BackupSize the trailer records (the set's, alike in every family) against the one the files'
	// layout gives (the families' MSLS offsets, task 3): two readings of one number. A backup made WITH INIT over
	// files that were there records it less every family's media label (`head_filemark`): the media's header stayed as
	// it was, and the server counts what it wrote. All of them or none: it refuses INIT over a media set of another
	// count.
	uint64_t computed = 0;
	uint64_t head_filemarks = 0;
	for (const auto &f : ordered) {
		computed += f->set.backup_size;
		head_filemarks += f->set.head_filemark;
		if (f->set.recorded_backup_size != ordered.front()->set.recorded_backup_size) {
			throw FormatError("backup files \"" + opened->Path(ordered.front()->file) + "\" and \"" +
							  opened->Path(f->file) + "\" record different sizes of their backup set (BackupSize)");
		}
	}
	const uint64_t recorded = ordered.front()->set.recorded_backup_size;
	if (recorded != 0 && recorded != computed && recorded != computed - head_filemarks) {
		throw FormatError("backup file \"" + opened->Path(ordered.front()->file) +
						  "\": its trailer records a BackupSize of " + std::to_string(recorded) +
						  " bytes, its layout gives " + std::to_string(computed));
	}
	families = std::move(ordered);
}

//! The media fields of the family file `access`, its sets `located` (its TAPE, a container's media label): which family
//! of which media set it is. False when they do not read.
static bool MediaOf(const RandomAccess &access, const FamilySets &located, BackupSetHeader &media) {
	try {
		if (located.container) {
			MemoryAccess label(access.Name() + " (media label)", located.tape.data(), located.tape.size());
			ReadMediaFields(label, WalkMtfTape(label), media);
		} else {
			ReadMediaFields(access, located.plain.tape, media);
		}
		return true;
	} catch (FormatError &) {
		return false;
	}
}

//! Whether set `position` of `access` -- its sets `located`, its media fields `media` -- is the set `before` describes:
//! the same family of the same media set, and its SSET, read where the file now places it, carries `before`'s backup
//! set GUID and position (oluies's review of #815, (4); the families of a striped set share their SSET's GUID, so the
//! family is compared too). False when it does not read.
static bool SameSet(const RandomAccess &access, const FamilySets &located, const BackupSetHeader &media,
					uint32_t position, const BackupSetHeader &before) {
	if (before.backup_set_guid.IsZero() || media.media_family_id != before.media_family_id ||
		media.media_set_guid.bytes != before.media_set_guid.bytes ||
		media.family_sequence_number != before.family_sequence_number || media.family_count != before.family_count) {
		return false;
	}
	try {
		const auto sset =
			located.container
				? ReadChainHead(access, LocateFilemarks(access, located.block_size, located.bounds, position),
								located.decoder, located.keys)
				: SsetHeaderOf(access, located.plain, position);
		Guid found;
		uint32_t number = 0;
		return ReadSsetIdentity(sset.data(), sset.size(), found, number) && number == position &&
			   found.bytes == before.backup_set_guid.bytes;
	} catch (FormatError &) {
		return false;  // opened instead, which names what does not read
	}
}

//! Whether file `file` still begins with the backup set it was read with (`before`, its first).
static bool SameFirstSet(ClientContext &context, const OpenedHeaders &opened, size_t file, const HistoryFamily &before,
						 UnwrapCache &unwrapped) {
	try {
		const auto located = LocateFamilySets(context, opened, file, &unwrapped);
		const auto access = FamilyFile(opened, file);
		BackupSetHeader media;
		return MediaOf(*access, located, media) && SameSet(*access, located, media, before.position, before.set);
	} catch (MissingBackupKey &) {
		return true;  // its secret dropped since: not told, so kept as it was read
	} catch (FormatError &) {
		return false;
	}
}

BackupHistory ReadBackupHistory(ClientContext &context, const std::vector<std::string> &paths,
								const BackupHistory *previous, bool automatic) {
	std::map<std::string, std::vector<const HistoryFamily *>> known;  // every set read of a file (spec 101 D4)
	if (previous) {
		for (const auto &f : previous->families) {
			known[f.path].push_back(&f);
		}
	}
	// The files a batch at a time (review of #579): a history of thousands of files must not hold a
	// descriptor for each at once.
	constexpr size_t BATCH = 64;
	std::set<std::string> globs;
	if (previous && automatic) {
		globs = previous->globs;
	}
	const auto listed = ByteSource::List(context, vector<std::string>(paths.begin(), paths.end()), &globs);
	std::vector<HistoryFamily> families;
	vector<std::string> expanded;		  // the files to open
	std::map<std::string, size_t> order;  // every file's place in the listing
	std::map<std::string, std::string> listing;
	for (const auto &file : listed) {
		order.emplace(file.path, order.size());
		listing[file.path] = file.listed;
		auto was = known.find(file.path);
		// As a store lists it just as it did when it was read whole: not opened, no request made for it.
		if (!file.listed.empty() && was != known.end() && was->second.front()->whole_file &&
			was->second.front()->listed == file.listed) {
			for (const auto *f : was->second) {
				families.push_back(*f);
			}
			continue;
		}
		expanded.push_back(file.path);
	}
	std::vector<HistorySkipped> keyless;
	std::vector<HistorySkipped> unreadable;
	std::vector<HistorySighting> sighted;
	std::map<std::string, const HistorySighting *> seen;  // by the check before
	if (previous) {
		for (const auto &s : previous->sighted) {
			seen[s.path] = &s;
		}
	}
	const int64_t now = Timestamp::GetEpochMicroSeconds(Timestamp::GetCurrentTimestamp());
	UnwrapCache unwrapped;	// one unwrap per (secret, certificate, blob) for the whole history
	// Spec 090 C1: a file a glob listed whose open fails is gone -- a folder's retention between the listing and the
	// open -- when a listing made now no longer names it. Asked of the listing, never of FileExists (httpfs answers
	// false on any failed request), and never of a path given by name (its failure names it, as before).
	const std::set<std::string> named(paths.begin(), paths.end());
	std::unique_ptr<std::set<std::string>> listed_now;
	auto removed = [&](const std::string &path) {
		if (named.count(path)) {
			return false;
		}
		if (!listed_now) {
			try {
				const auto again = ByteSource::Expand(context, vector<std::string>(paths.begin(), paths.end()));
				listed_now.reset(new std::set<std::string>(again.begin(), again.end()));
			} catch (std::exception &) {
				return false;  // no listing now: the open's own failure stands
			}
		}
		return listed_now->count(path) == 0;
	};
	for (size_t from = 0; from < expanded.size(); from += BATCH) {
		const vector<std::string> batch(expanded.begin() + from,
										expanded.begin() + std::min(expanded.size(), from + BATCH));
		OpenedHeaders opened;
		// A file removed since the listing is not among the files: nothing to say of it.
		vector<std::string> gone;
		opened.own_files.reset(new StatementFiles(context, ByteSource::Open(context, batch, removed, gone)));
		opened.own_binding.reset(new FileBinding());
		const auto &source = opened.own_files->Source();
		opened.id = NextBackupId();
		for (size_t i = 0; i < source.FileCount(); i++) {
			BackupFileKey key;
			key.path = source.Path(i);
			key.size = source.FileSize(i);
			key.version = source.VersionTag(i);
			opened.files.push_back(std::move(key));
		}
		*opened.own_binding = IdentityBinding(opened, *opened.own_files);
		// A refresh takes a file read before as it was when its size and version tag are (nothing of it read).
		std::vector<const std::vector<const HistoryFamily *> *> kept(opened.files.size(), nullptr);
		std::vector<size_t> read;
		for (size_t i = 0; i < opened.files.size(); i++) {
			auto was = known.find(opened.Path(i));
			if (was != known.end() && was->second.front()->size == opened.files[i].size &&
				was->second.front()->version_tag == opened.files[i].version && !opened.files[i].version.empty() &&
				was->second.front()->whole_file) {
				kept[i] = &was->second;
			}
			if (!kept[i] || !source.IsRemote(i)) {
				// A set appended since changes the file's size and tag: its sets located again. A local file kept has
				// its head read again.
				read.push_back(i);
			}
		}
		for (size_t i = 0; i < opened.files.size(); i++) {
			if (!source.Validates(i)) {
				// Its identity may be the cache's, of an object replaced since: the listing says nothing of it, and the
				// next read opens it again.
				listing[opened.Path(i)].clear();
			}
		}
		// The batch's files to read, their heads and tails one round (spec 097 task 5).
		opened.own_files->FetchEdges(read);
		for (size_t i = 0; i < opened.files.size(); i++) {
			if (kept[i] && (source.IsRemote(i) || SameFirstSet(context, opened, i, *kept[i]->front(), unwrapped))) {
				for (const auto *f : *kept[i]) {
					families.push_back(*f);
				}
				continue;
			}
			// Spec 101 D4: every backup set of the file, each its own family of the history, the file's sets located
			// once (oluies's review of #815): their count is the file's, so a set that does not read leaves the sets
			// after it read (3). A set read before is taken as it was when the SSET where the file now places it is the
			// same backup set, by its GUID, of the same family (4): a file appended to reads its new sets, not every
			// set again. A file not read whole is read again by a refresh.
			std::map<uint32_t, const HistoryFamily *> before;
			auto was = known.find(opened.Path(i));
			if (was != known.end()) {
				for (const auto *f : was->second) {
					before[f->position] = f;
				}
			}
			// Spec 090 C6: an automatic check waits for a file still being written or copied.
			bool waits = false;
			if (automatic && !source.IsRemote(i)) {
				const int64_t modified = source.LastModified(i);
				if (modified == 0 || now - modified < SETTLED_SECONDS * Interval::MICROS_PER_SEC) {
					const auto &file = opened.files[i];
					auto saw = seen.find(file.path);
					// The same for as long, whatever its time says (a copy that sets it ahead, a clock apart).
					const bool same =
						saw != seen.end() && saw->second->size == file.size && saw->second->version_tag == file.version;
					const int64_t since = same ? saw->second->since : now;
					waits = now - since < SETTLED_SECONDS * Interval::MICROS_PER_SEC;
					sighted.push_back({file.path, file.size, file.version, since});
				}
			}
			if (waits && before.empty()) {
				DUCKDB_LOG_INFO(context,
								"mssql backup: \"%s\" is new and was modified a moment ago: taken by a later check, "
								"once it was not modified for %lld seconds",
								opened.Path(i), (long long)SETTLED_SECONDS);
				continue;
			}
			bool whole = true;
			const size_t first = families.size();
			// `read`, or the set (or the whole file) named `name` left out and named, the rest read.
			auto attempt = [&](const std::string &name, const std::function<void()> &read) {
				try {
					read();
					return true;
				} catch (MissingBackupKey &e) {
					// An encrypted file no secret holds the key of is left out, as a log is, and named (review of #670,
					// owner 2026-11-28: read the utmost -- the rest of the history is read). A refresh that finds the
					// secret created since takes it: a file is read again unless it was read whole before.
					keyless.push_back({name, ErrorData(e).RawMessage()});
				} catch (FormatError &e) {
					// Spec 090 C1: a file that is no backup the reader reads -- one still being written or copied into
					// a history's folder has no trailer yet -- is left out and named, the rest read; a refresh reads it
					// again (only files read whole are kept).
					unreadable.push_back({name, std::string("not read as a backup (") + e.what() +
													"): left out until a refresh reads it whole (a file "
													"still being written or copied in is read then)"});
				}
				whole = false;
				return false;
			};
			FamilySets located;
			if (!attempt(opened.Path(i), [&]() { located = LocateFamilySets(context, opened, i, &unwrapped); })) {
				continue;
			}
			const auto access = FamilyFile(opened, i);
			BackupSetHeader media;
			const bool media_read = !before.empty() && MediaOf(*access, located, media);
			// No whole set at all: position 1's open names why.
			for (uint32_t position = 1; position <= std::max<uint32_t>(located.count, 1); position++) {
				HistoryFamily family;
				family.path = opened.Path(i);
				family.position = position;
				family.size = opened.files[i].size;
				family.version_tag = opened.files[i].version;
				auto read_before = before.find(position);
				if (read_before != before.end() && media_read &&
					SameSet(*access, located, media, position, read_before->second->set)) {
					family.set = read_before->second->set;
					families.push_back(std::move(family));
					continue;
				}
				if (waits) {
					whole = false;
					if (read_before != before.end()) {
						unreadable.push_back({BackupSetName(opened.Path(i), position),
											  "written over a moment ago: another backup is read there by a later "
											  "check, once the file was not modified for " +
												  std::to_string(SETTLED_SECONDS) + " seconds"});
					}
					continue;
				}
				attempt(BackupSetName(opened.Path(i), position), [&]() {
					opened.position = position;
					family.set = OpenFamily(opened, i, located)->set;
					families.push_back(std::move(family));
				});
			}
			if (waits && !located.known && families.size() > first && !before.empty()) {
				// A set being appended to it. Where the file does not place every set read before until that ends (a
				// compressed one places its first alone), all of them stay as they were read: a version of theirs is
				// refused meanwhile, its file changed, rather than an older one read in its place.
				if (before.rbegin()->first > std::max<uint32_t>(located.count, 1)) {
					families.resize(first);
					for (const auto &b : before) {
						families.push_back(*b.second);
					}
				}
				whole = false;
			} else if (!located.known) {
				// Its last block lists no filemarks and its sets past those read cannot be placed: a container's past
				// its first, a plain file's past its last whole one (the review of #815). Said once a set of it is
				// read: a file none of whose sets read is named by its sets' errors.
				whole = false;
				if (families.size() > first) {
					unreadable.push_back({opened.Path(i), "its backup sets past the first " +
															  std::to_string(located.count) +
															  ": its last block lists no filemarks (the file cut "
															  "short, or a set still being appended), so only those "
															  "are read until a refresh reads it whole"});
				}
			}
			opened.position = 1;
			for (size_t k = first; k < families.size(); k++) {
				families[k].whole_file = whole;
			}
		}
	}
	for (auto &f : families) {
		f.listed = listing[f.path];
	}
	// In the listing's order whichever were opened: two histories of the same files compare equal.
	std::stable_sort(families.begin(), families.end(),
					 [&](const HistoryFamily &a, const HistoryFamily &b) { return order[a.path] < order[b.path]; });
	BackupHistory history;
	try {
		history = BuildHistory(std::move(families), previous);
	} catch (NoStateError &) {
		if (!keyless.empty()) {
			// Every full left out for want of a key: that is the cause, not "no full backup" (review of #670).
			throw MissingBackupKey("backup files \"" + paths.front() + "\": no full backup among them can be read: " +
								   std::to_string(keyless.size()) + " encrypted file(s) left out, \"" +
								   keyless.front().path + "\": " + keyless.front().reason);
		}
		if (!unreadable.empty()) {
			throw FormatError("backup files \"" + paths.front() +
							  "\": no full backup among them can be read: " + std::to_string(unreadable.size()) +
							  " file(s) left out, \"" + unreadable.front().path + "\": " + unreadable.front().reason);
		}
		throw;
	}
	history.skipped.insert(history.skipped.end(), keyless.begin(), keyless.end());
	history.skipped.insert(history.skipped.end(), unreadable.begin(), unreadable.end());
	history.sighted = std::move(sighted);
	history.globs = std::move(globs);
	return history;
}

static std::vector<FileSets> ReadBatchSets(ClientContext &context, const vector<std::string> &batch,
										   UnwrapCache &unwrapped) {
	auto &fs = FileSystem::GetFileSystem(context);
	std::vector<FileSets> files;
	OpenedHeaders opened;
	vector<std::string> gone;
	opened.own_files.reset(new StatementFiles(
		context, ByteSource::Open(
					 context, batch, [&](const std::string &path) { return !fs.FileExists(path); }, gone)));
	opened.own_binding.reset(new FileBinding());
	const auto &source = opened.own_files->Source();
	opened.id = NextBackupId();
	std::vector<size_t> all;
	for (size_t i = 0; i < source.FileCount(); i++) {
		BackupFileKey key;
		key.path = source.Path(i);
		key.size = source.FileSize(i);
		key.version = source.VersionTag(i);
		opened.files.push_back(std::move(key));
		all.push_back(i);
	}
	*opened.own_binding = IdentityBinding(opened, *opened.own_files);
	opened.own_files->FetchEdges(all);
	for (const auto i : all) {
		FileSets file;
		file.path = opened.Path(i);
		try {
			const auto located = LocateFamilySets(context, opened, i, &unwrapped);
			for (uint32_t position = 1; position <= std::max<uint32_t>(located.count, 1); position++) {
				opened.position = position;
				file.sets.push_back(OpenFamily(opened, i, located)->set);
			}
			if (!located.known) {
				file.unread = "its last block lists no filemarks, so it may hold more backup sets";
			}
		} catch (MissingBackupKey &e) {
			file.unread = ErrorData(e).RawMessage();
		} catch (FormatError &e) {
			file.unread = e.what();
		}
		opened.position = 1;
		files.push_back(std::move(file));
	}
	return files;
}

std::vector<FileSets> ReadFileSets(ClientContext &context, const std::vector<std::string> &paths) {
	constexpr size_t BATCH = 64;
	const FileValidationScope validated(1);
	std::vector<FileSets> files;
	UnwrapCache unwrapped;
	auto read = [&](const vector<std::string> &batch) {
		auto got = ReadBatchSets(context, batch, unwrapped);
		files.insert(files.end(), std::make_move_iterator(got.begin()), std::make_move_iterator(got.end()));
	};
	for (size_t from = 0; from < paths.size(); from += BATCH) {
		const vector<std::string> batch(paths.begin() + from, paths.begin() + std::min(paths.size(), from + BATCH));
		try {
			read(batch);
			continue;
		} catch (IOException &) {  // an HTTP error is one too: a file by itself says which
		} catch (PermissionException &) {
		}
		for (const auto &path : batch) {
			try {
				read({path});
			} catch (IOException &e) {
				files.push_back({path, {}, ErrorData(e).RawMessage()});
			} catch (PermissionException &e) {
				files.push_back({path, {}, ErrorData(e).RawMessage()});
			}
		}
	}
	return files;
}

//! The WARNINGs LogHistorySkipped gave in the query running: a statement that reads one history twice -- a
//! bind and its init (mssql_backup_info), the records and then their catalog (mssql_backup_transactions) --
//! says each once.
class HistoryWarningsGiven : public ClientContextState {
public:
	void QueryBegin(ClientContext &) override {
		std::lock_guard<std::mutex> guard(lock);
		given.clear();
	}
	void QueryEnd(ClientContext &) override {
		std::lock_guard<std::mutex> guard(lock);
		given.clear();
	}
	std::mutex lock;
	std::set<std::string> given;
};

void WarnUnnamedBackupSet(ClientContext &context, const OpenedHeaders &headers, bool given, const char *parameter,
						  const std::string &reader) {
	const uint32_t sets = headers.families.front()->sets;
	if (given || sets <= 1) {
		return;
	}
	const std::string message = reader + ": \"" + headers.Path(headers.families.front()->file) + "\" holds " +
								std::to_string(sets) + " backup sets (appended with NOINIT); with no " + parameter +
								" := its first is read, as RESTORE reads FILE = 1. " + parameter +
								" := n reads another, " + parameter +
								" := 1 says this one (mssql_backup_info, position := "
								"n, describes each)";
	auto &state = *context.registered_state->GetOrCreate<HistoryWarningsGiven>("mssql_backup_history_warnings");
	{
		std::lock_guard<std::mutex> guard(state.lock);
		if (!state.given.insert(message).second) {
			return;
		}
	}
	DUCKDB_LOG_WARNING(context, "%s", message);
}

//! The files of `opened` -- a backup, or a differential over its full -- whose sets the call named no position of.
static void WarnUnnamedSets(ClientContext &context, const OpenedForStatement &opened, const BackupAt &at,
							const std::vector<std::string> &paths) {
	const std::string reader = "mssql backup \"" + paths.front() + "\"";
	if (opened.base) {
		WarnUnnamedBackupSet(context, opened.base->backup->Headers(), at.position_given, "position", reader);
		WarnUnnamedBackupSet(context, opened.backup->Headers(), at.diff_position_given, "diff_position", reader);
	} else {
		WarnUnnamedBackupSet(context, opened.backup->Headers(), at.position_given, "position", reader);
	}
}

void LogHistorySkipped(ClientContext &context, const std::string &reader, const BackupHistory &history,
					   const BackupHistory *previous) {
	if (history.skipped.empty()) {
		return;
	}
	std::set<std::pair<std::string, std::string>> said;
	if (previous) {
		for (const auto &skipped : previous->skipped) {
			said.emplace(skipped.path, skipped.reason);
		}
	}
	auto &state = *context.registered_state->GetOrCreate<HistoryWarningsGiven>("mssql_backup_history_warnings");
	for (const auto &skipped : history.skipped) {
		if (said.count({skipped.path, skipped.reason})) {
			continue;
		}
		const std::string message = reader + ": \"" + skipped.path + "\"" +
									(skipped.files_of_version ? ": " : " is left out of the history: ") +
									skipped.reason;
		{
			std::lock_guard<std::mutex> guard(state.lock);
			if (!state.given.insert(message).second) {
				continue;
			}
		}
		DUCKDB_LOG_WARNING(context, "%s", message);
	}
}

bool OpenedHeaders::Tde(Thumbprint *thumbprint) const {
	for (const auto &f : families) {
		if (f->container && f->container_header.tde) {
			if (thumbprint) {
				*thumbprint = f->container_header.tde_thumbprint;
			}
			return true;
		}
	}
	for (const auto &file : Set().files) {
		if (file.tde) {
			if (thumbprint) {
				*thumbprint = file.tde_thumbprint;
			}
			return true;
		}
	}
	return false;
}

bool OpenedHeaders::TdeDek(Thumbprint &thumbprint, std::vector<uint8_t> &wrapped) const {
	for (const auto &f : families) {
		if (f->container && f->container_header.tde) {
			thumbprint = f->container_header.tde_thumbprint;
			wrapped = f->container_header.wrapped_dek;
			return true;
		}
	}
	bool tde = false;
	for (const auto &file : Set().files) {
		if (file.tde) {
			tde = true;
			thumbprint = file.tde_thumbprint;
			if (!file.wrapped_dek.empty()) {
				wrapped = file.wrapped_dek;
				return true;
			}
		}
	}
	wrapped.clear();
	return tde;
}

const RandomAccess &OpenedHeaders::PlainLogStream() const {
	if (families.size() == 1) {
		return families.front()->Stream();
	}
	// Spec 101 part 4 (E2): made at the first read of the log, not at the open (striped_lock_ held by the caller).
	if (!striped_) {
		std::vector<const RandomAccess *> streams;
		std::vector<const MtfLayout *> layouts;
		for (const auto &f : families) {
			streams.push_back(&f->Stream());
			layouts.push_back(&f->layout);
		}
		striped_.reset(new StripedLog(std::move(streams), std::move(layouts)));
	}
	return *striped_;
}

std::vector<LogDek> OpenedHeaders::LogDeks() const {
	std::vector<LogDek> deks;
	for (const auto &block : families.front()->layout.blocks) {
		LogDek dek;
		if (ReadLogDek(block, dek)) {
			deks.push_back(std::move(dek));
		}
	}
	return deks;
}

bool OpenedHeaders::EncryptedLog() const {
	int known = encrypted_log_.load(std::memory_order_acquire);
	if (known < 0) {
		known = Tde() || !LogDeks().empty() ? 1 : 0;
		encrypted_log_.store(known, std::memory_order_release);
	}
	return known == 1;
}

const RandomAccess &OpenedHeaders::LogStream() const {
	const bool encrypted = EncryptedLog();
	std::lock_guard<std::mutex> guard(striped_lock_);
	const RandomAccess &plain = PlainLogStream();
	if (!tde_log_) {
		if (!encrypted) {
			return plain;
		}
		// Spec 101 part 5 (E3): a TDE database's log decrypted block by block, each under its VLF's DEK as
		// RequireLogKey gave them (the database's for a VLF naming none).
		tde_log_.reset(new TdeLog(plain, [this](uint32_t vlf) -> std::shared_ptr<const ContentKey> {
			const auto keys = std::atomic_load(&log_keys_);
			if (!keys) {
				return nullptr;
			}
			auto it = keys->by_vlf.find(vlf);
			return it != keys->by_vlf.end() ? it->second : keys->database;
		}));
	}
	return *tde_log_;
}

void OpenedHeaders::HoldLogKeys(std::shared_ptr<const LogKeys> keys) const {
	std::atomic_store(&log_keys_, std::move(keys));
}

std::shared_ptr<const OpenedHeaders::LogKeys> OpenedHeaders::HeldLogKeys() const {
	return std::atomic_load(&log_keys_);
}

std::shared_ptr<const ContentKey> OpenedHeaders::LatestLogKey() const {
	const auto keys = HeldLogKeys();
	const std::vector<LogDek> deks = LogDeks();
	if (!keys) {
		return nullptr;
	}
	if (deks.empty()) {
		return keys->database;
	}
	auto it = keys->by_vlf.find(deks.back().vlf);
	return it == keys->by_vlf.end() ? nullptr : it->second;
}

std::shared_ptr<const ContentKey> OpenedHeaders::HeldLogKey(const std::vector<uint8_t> &wrapped) const {
	const auto keys = HeldLogKeys();
	if (keys) {
		for (const auto &k : keys->by_wrapped) {
			if (k.wrapped == wrapped) {
				return k.key;
			}
		}
	}
	return nullptr;
}

LogTailReader OpenedHeaders::LogTail() const {
	const size_t header = LogBlockHeaderBytes(Set().software_major);
	const RandomAccess &stream = LogStream();
	if (families.size() == 1) {
		return LogTailReader(stream, families.front()->layout, header);
	}
	std::lock_guard<std::mutex> guard(striped_lock_);
	return LogTailReader(stream, *striped_, header);  // LogStream made it
}

std::vector<ClearFileHeader> ReadClearHeaders(ClientContext &context, const std::vector<std::string> &paths,
											  uint32_t position) {
	OpenedHeaders opened;
	opened.own_files.reset(
		new StatementFiles(context, ByteSource::Open(context, vector<std::string>(paths.begin(), paths.end()))));
	opened.own_binding.reset(new FileBinding());
	const auto &source = opened.own_files->Source();
	opened.id = NextBackupId();
	for (size_t i = 0; i < source.FileCount(); i++) {
		BackupFileKey key;
		key.path = source.Path(i);
		key.size = source.FileSize(i);
		key.version = source.VersionTag(i);
		opened.files.push_back(std::move(key));
	}
	*opened.own_binding = IdentityBinding(opened, *opened.own_files);
	std::vector<ClearFileHeader> out;
	for (size_t i = 0; i < opened.files.size(); i++) {
		ClearFileHeader h;
		h.path = opened.Path(i);
		BoundFile access(opened.id, i, h.path, opened.files[i].size, opened.own_binding.get());
		try {
			if (IsContainer(access)) {
				h.container = true;
				h.header = ReadContainerHeader(access);
				if (position > 1) {
					CheckPositionInClear(access, h.header.tde, position);
				}
			}
		} catch (FormatError &e) {
			if (std::string(e.what()).find(h.path) != std::string::npos) {
				throw;
			}
			throw FormatError("backup file \"" + h.path + "\": " + e.what());
		}
		out.push_back(std::move(h));
	}
	return out;
}

std::unique_ptr<OpenedHeaders> ReadBackupHeaders(const StatementFiles &files, uint32_t position) {
	std::unique_ptr<OpenedHeaders> opened(new OpenedHeaders());
	FillHeaders(opened.get(), files, position);
	return opened;
}

std::unique_ptr<OpenedHeaders> OpenBackupHeaders(ClientContext &context, const std::vector<std::string> &paths,
												 uint32_t position) {
	std::unique_ptr<OpenedHeaders> opened(new OpenedHeaders());
	opened->own_files.reset(
		new StatementFiles(context, ByteSource::Open(context, vector<std::string>(paths.begin(), paths.end()))));
	opened->own_binding.reset(new FileBinding());
	FillHeaders(opened.get(), *opened->own_files, position);
	return opened;
}

FileBinding BindingFor(const OpenedHeaders &headers, const StatementFiles &files) {
	FileBinding binding;
	binding.backup = headers.id;
	binding.files = &files;
	for (const auto &key : headers.files) {
		const size_t file = files.FileOf(key.path);
		if (file == files.Source().FileCount()) {
			throw InternalException("mssql backup: \"%s\" is not among the statement's files", key.path);
		}
		binding.file_of.push_back(file);
	}
	return binding;
}

std::unique_ptr<OpenedPages> OpenBackupPages(ClientContext &, const OpenedHeaders &headers,
											 const OpenPagesOptions &options) {
	return OpenBackupPages(headers, options);
}

//! Spec 087 (TDE): a database under TDE is told by its boot page (9, 1), which TDE leaves in clear: at 912
//! (2025, E4b) u32 20, the certificate's thumbprint, u32 the wrapped DEK's length (the modulus: 256 to 512),
//! the wrapped DEK. Its DEK, from `options.tde_key`, then decrypts the index's own pages as they are read --
//! before the allocation map reads its GAM / PFS / IAM pages, encrypted too (E4§3).
static void ApplyTde(PageIndex &index, const OpenPagesOptions &options, const std::string &path) {
	static constexpr size_t FCB_FILE_DEK = 912;
	if (index.Encrypted()) {
		return;	 // its DEK from the SFIN, before the index was built
	}
	std::vector<uint8_t> boot;
	if (!index.ReadPage(1, 9, boot, true) || boot.size() != PAGE_SIZE || boot[0] != TDE_PAGE_VERSION ||
		boot[1] != TDE_PAGE_BOOT) {
		return;
	}
	ByteReader r(boot.data(), boot.size(), "the boot page's FCBFileDEK");
	const uint32_t wrapped = r.U32(FCB_FILE_DEK + 24);
	if (r.U32(FCB_FILE_DEK) != 20 || wrapped < 256 || wrapped > 512 || FCB_FILE_DEK + 28 + wrapped > PAGE_SIZE) {
		return;
	}
	Thumbprint thumbprint{};
	std::memcpy(thumbprint.data(), boot.data() + FCB_FILE_DEK + 4, 20);
	if (std::all_of(thumbprint.begin(), thumbprint.end(), [](uint8_t b) { return b == 0; })) {
		return;
	}
	if (!options.tde_key) {
		throw FormatError("backup file \"" + path + "\" is of a TDE database (its DEK wrapped by the certificate " +
						  ThumbprintHex(thumbprint) +
						  "): its pages need the certificate's key, a mssql_backup_key secret");
	}
	const std::vector<uint8_t> blob(boot.begin() + FCB_FILE_DEK + 28, boot.begin() + FCB_FILE_DEK + 28 + wrapped);
	index.SetPageKey(options.tde_key(thumbprint, blob));
}

//! Spec 101 E7: a TDE backup taken while the server re-encrypted the database after ALTER DATABASE ENCRYPTION KEY
//! REGENERATE holds pages under both DEKs. Its boot page keeps the earlier one under the new one, 64 bytes at 1372,
//! their length at 1448 (2019, 2022 and 2025, every pair of AES lengths; the server starts no second change before the
//! first ends, error 33110, so there are never three). A log backup carries no boot page: the DEK before its own is the
//! one its base (`log_base`, the version before it on its path) had, or had before the same one; under another
//! DEK nothing names it, so only a page's checksum proves it.
static void ApplyEarlierDek(PageIndex &index, const PageIndex *log_base) {
	static constexpr size_t WRAPPED_LENGTH_AT = 912 + 24;
	static constexpr size_t EARLIER_AT = 1372;
	static constexpr size_t EARLIER_LENGTH_AT = 1448;
	if (!index.Encrypted()) {
		return;
	}
	if (log_base) {
		index.TakeEarlierPageKeyOf(*log_base);
		return;
	}
	std::vector<uint8_t> boot;
	if (index.ReadPage(1, 9, boot, true) && boot.size() == PAGE_SIZE && boot[0] == TDE_PAGE_VERSION &&
		boot[1] == TDE_PAGE_BOOT) {
		ByteReader r(boot.data(), boot.size(), "the boot page's earlier DEK");
		const uint32_t wrapped = r.U32(WRAPPED_LENGTH_AT);
		const uint32_t length = r.U32(EARLIER_LENGTH_AT);
		ContentKey earlier;
		if (wrapped <= EARLIER_AT - WRAPPED_LENGTH_AT - 4 && length <= EARLIER_LENGTH_AT - EARLIER_AT &&
			UnwrapEarlierDek(*index.PageKey(), boot.data() + EARLIER_AT, length, earlier)) {
			index.SetEarlierPageKey(std::make_shared<const ContentKey>(std::move(earlier)), true);
		}
	}
}

//! Spec 101 E11: a backup that leaves data files out is read for what it carries (the model says which tables' rows are
//! not in it), but not without the primary file's catalog.
static void RequireCatalog(const OpenedHeaders &headers) {
	const std::string no_catalog = headers.Set().NoCatalog();
	if (!no_catalog.empty()) {
		throw FormatError("backup file \"" + headers.Path(headers.families.front()->file) + "\" is " + no_catalog);
	}
}

//! By the unique id where both have one: a file's id is given again once the file is removed.
static bool SameFile(const DatabaseFile &a, const DatabaseFile &b) {
	return a.type == b.type && a.file_id == b.file_id &&
		   (a.unique_id.IsZero() || b.unique_id.IsZero() || a.unique_id.bytes == b.unique_id.bytes);
}

//! Whether the data backup under a log version's path holds copies of `file`'s pages, its own or a part's (E12).
static bool CarriedBelow(const DatabaseFile &file, const OpenPagesOptions &options) {
	if (!options.data_set || !options.data_allocation ||
		options.data_allocation->LeftOut(static_cast<uint16_t>(file.file_id))) {
		return false;
	}
	const auto &files = options.data_set->files;
	return std::any_of(files.begin(), files.end(),
					   [&](const DatabaseFile &f) { return !f.marked_removed && SameFile(f, file); });
}

//! Spec 101 E16: whether a data file a log backup lists was added to the database after the data backup its version
//! starts from -- the version below does not list it, or it was added on the path up to it --, and `with`, the index of
//! the log backup it came with (`own`: this one's). By its unique id: a file's id is given again once the file is
//! removed. Not one that data backup, or a file's backup beside it (E15), carries: the path of file backups of
//! different times starts before the newest, so its first log backups may not list a file they hold copies of.
static bool AddedSince(const DatabaseFile &file, const OpenPagesOptions &options, const PageIndex *own,
					   const PageIndex *&with) {
	if (!options.base_set || !options.base_allocation) {
		return false;
	}
	if (CarriedBelow(file, options)) {
		return false;
	}
	const auto &below = options.base_set->files;
	if (std::none_of(below.begin(), below.end(), [&](const DatabaseFile &f) { return SameFile(f, file); })) {
		with = own;
		return true;
	}
	const auto &added = options.base_allocation->Added();
	auto a = added.find(static_cast<uint16_t>(file.file_id));
	if (a == added.end()) {
		return false;
	}
	with = a->second;
	return true;
}

//! Whether the version below a log backup leaves the data file out (spec 101 E11): the file itself, not an earlier one
//! of its id.
static bool LeftOutBelow(const DatabaseFile &file, const OpenPagesOptions &options) {
	const PageIndex *with = nullptr;
	return options.base_allocation && options.base_allocation->LeftOut(static_cast<uint16_t>(file.file_id)) &&
		   !AddedSince(file, options, nullptr, with);
}

std::unique_ptr<OpenedPages> OpenBackupPages(const OpenedHeaders &headers, const OpenPagesOptions &options) {
	const auto &set = headers.Set();
	const std::string &first = headers.Path(headers.families.front()->file);
	const bool log_extents = set.kind == BackupKind::Log && options.log_extents && options.base;
	if (set.kind == BackupKind::Log && !log_extents) {
		throw FormatError("backup file \"" + first + "\" is a log backup: it holds no data pages to read");
	}
	if (!options.as_part) {
		RequireCatalog(headers);
	}
	const bool primary = set.NoCatalog().empty();
	if (set.kind == BackupKind::Differential && !options.base) {
		// It lacks every page that did not change since its base, the catalog's among them (089 D5).
		throw FormatError("backup file \"" + first +
						  "\" is a differential backup: its pages are read over its full backup -- give the full "
						  "as the path and this one as diff := '...'");
	}
	if (set.kind != BackupKind::Differential && options.base && !log_extents) {
		throw FormatError("backup file \"" + first + "\" is not a differential backup, so it is not read over another");
	}
	std::unique_ptr<OpenedPages> pages(new OpenedPages());
	const size_t n = headers.families.size();
	pages->containers.resize(n);
	for (size_t i = 0; i < n; i++) {
		const auto &f = *headers.families[i];
		FamilyStream s;
		s.stream = &f.Stream();
		s.layout = &f.layout;
		if (f.container) {
			auto &c = pages->containers[i];
			c.file = f.access.get();
			c.stream = f.data_set.get();
			c.seek = &f.seek;
			c.chain_end = f.chain.FirstEnd();
			c.decoder = f.decoder;
			c.prefix_decoder = f.prefix_decoder;
			c.keys = f.keys;
			s.container = &c;
		}
		pages->streams.push_back(s);
		for (const auto &block : f.layout.blocks) {
			pages->files.Add(f.Stream(), block.file_streams);
		}
	}
	pages->files.Finish();
	pages->files.SetBase(options.base_files);
	PageIndexOptions index_options;
	// A differential's pass 1 is ranked from its own DCM (DQ-41 revisited) -- a striped one's searched, its
	// extents the DCM set of its data files --, its later passes mapped by their headers (D4a).
	index_options.full_backup = !options.base;
	index_options.by_headers = log_extents;
	index_options.trust_layout = options.trust_layout;
	index_options.verify_checksums = options.verify_checksums;
	if (options.search_memory) {
		// A family's pass 1 is the one searched (D4a): the share split between the families; a share that holds no
		// sample is the least cap (SetMaxSamples), not none -- 0 would leave the default, the largest.
		index_options.search_samples = std::max<size_t>(
			1, static_cast<size_t>(options.search_memory / headers.families.size() / PassSearch::SampleBytes()));
	}
	index_options.region_bytes = options.region_bytes;
	index_options.warm_bytes = options.warm_memory;
	// Spec 090 C2b (review of #814): a log backup's carried pages keep their headers, which its log version's chain
	// map takes their layouts from (ChainMap) without reading them again.
	PassScanOptions scan_options;
	scan_options.keep_pages = log_extents;
	index_options.mapper = BoundPassMapper(scan_options);
	std::vector<uint16_t> data_files;
	std::vector<uint16_t> marked_removed;
	std::map<uint16_t, AllocationMap::LeftOutFile> left_out;
	// Spec 101 E12: the files of `options.parts`, each read through the backup that supplies it.
	std::map<uint32_t, const SuppliedFiles *> supplied;
	std::map<uint16_t, PageIndex::Part> index_parts;
	std::map<uint16_t, PageIndex::Part> file_bases;	 // E13: a differential's file, carried, with a base of its own
	for (const auto &part : options.parts) {
		for (uint32_t file : part.files) {
			supplied[file] = &part;
		}
		pages->files.AddPart(&part.pages->files);
	}
	std::map<uint16_t, const PageIndex *> added;
	// A log backup lists them as present too: a version over a base without one has none of its earlier files.
	std::vector<AllocationMap::LeftOutFile> containers_out;
	if (log_extents && options.base_allocation) {
		containers_out = options.base_allocation->ContainersLeftOut();
	}
	// The data files left out (one flag a file of the list), and the filegroups some file of which is not: each file
	// asked about once, as a database may have thousands. A log backup lists every file as present, whatever the backup
	// its version starts from carries.
	std::vector<bool> file_out;
	std::set<uint32_t> filegroups_held;
	for (const auto &file : set.files) {
		const bool data = file.type == 'D' && !file.marked_removed;
		file_out.push_back(
			data && (log_extents ? LeftOutBelow(file, options) : !file.present && !supplied.count(file.file_id)));
		if (data && !file_out.back()) {
			filegroups_held.insert(file.filegroup_id);
		}
	}
	for (size_t at = 0; at < set.files.size(); at++) {
		const auto &file = set.files[at];
		if (file.type == 'S' && !file.present && !file.marked_removed && !log_extents &&
			!supplied.count(file.file_id)) {
			AllocationMap::LeftOutFile out;
			out.name = "container " + file.logical_name + " (filegroup " +
					   (file.filegroup_name.empty() ? std::to_string(file.filegroup_id) : file.filegroup_name) + ")";
			out.read_only_lsn = file.read_only_lsn;
			out.filegroup_id = file.filegroup_id;
			containers_out.push_back(std::move(out));
		}
		if (file.type != 'D') {
			continue;
		}
		// SQL Server's file ids are 1..32767; a page pointer carries one in 16 bits.
		if (file.file_id == 0 || file.file_id > 32767) {
			throw FormatError("backup file \"" + first + "\" lists data file \"" + file.logical_name + "\" with id " +
							  std::to_string(file.file_id) + ", outside 1..32767");
		}
		if (!file.marked_removed && !log_extents && !file.present && supplied.count(file.file_id)) {
			// As the base has it when that leaves the same file out: its pages are then no change of this backup's.
			const auto *below = options.base_allocation
									? options.base_allocation->LeftOut(static_cast<uint16_t>(file.file_id))
									: nullptr;
			PageIndex::Part part;
			part.index = &supplied[file.file_id]->pages->index;
			part.keys = supplied[file.file_id]->keys;
			part.changed = !below || !(below->read_only_lsn <= file.read_only_lsn) ||
						   !(file.read_only_lsn <= below->read_only_lsn);
			index_parts[static_cast<uint16_t>(file.file_id)] = part;
			continue;
		}
		if (file.present && options.base && !log_extents && supplied.count(file.file_id)) {
			auto &base = file_bases[static_cast<uint16_t>(file.file_id)];
			base.index = &supplied[file.file_id]->pages->index;
			base.keys = supplied[file.file_id]->keys;
		}
		if (!file.marked_removed && file_out[at]) {
			auto &out = left_out[static_cast<uint16_t>(file.file_id)];
			out.name = "data file " + file.logical_name + " (filegroup " +
					   (file.filegroup_name.empty() ? std::to_string(file.filegroup_id) : file.filegroup_name) + ")";
			out.read_only_lsn = file.read_only_lsn;
			out.filegroup_id = file.filegroup_id;
			out.whole_filegroup = !filegroups_held.count(file.filegroup_id);
			continue;
		}
		if (log_extents && !file.marked_removed) {
			const PageIndex *with = nullptr;
			if (AddedSince(file, options, &pages->index, with)) {
				added[static_cast<uint16_t>(file.file_id)] = with;
			}
		}
		(file.marked_removed ? marked_removed : data_files).push_back(static_cast<uint16_t>(file.file_id));
	}
	// By id, as a pass orders its extents.
	index_options.data_files = data_files;
	std::sort(index_options.data_files.begin(), index_options.data_files.end());
	if (log_extents && options.data_set) {
		// Spec 101 E15: and those the data backup holds that this log backup does not list, added to the database after
		// it, or lists as removed: the copies of the catalog's pages are of that backup's time and may point there, and
		// a point in time may be from before the removal.
		for (const auto &file : options.data_set->files) {
			if (file.type == 'D' && file.file_id != 0 && file.file_id <= 32767 && !file.marked_removed &&
				CarriedBelow(file, options) &&
				std::none_of(set.files.begin(), set.files.end(), [&](const DatabaseFile &f) {
					return f.type == 'D' && !f.marked_removed && f.file_id == file.file_id;
				})) {
				data_files.push_back(static_cast<uint16_t>(file.file_id));
			}
		}
	}
	// Spec 087: an uncompressed TDE backup -- a data file's SFIN names its DEK (D10), and no family is a
	// container (the server decrypts pages before it compresses them, E4c) -- is indexed with its DEK from the
	// start, and never from its encrypted allocation bitmaps (review of 087).
	const bool any_container =
		std::any_of(pages->streams.begin(), pages->streams.end(), [](const FamilyStream &s) { return s.container; });
	for (const auto &file : set.files) {
		if (file.type == 'D' && file.tde && !any_container) {
			index_options.encrypted_pages = true;
			if (!options.tde_key) {
				throw FormatError("backup file \"" + first +
								  "\" is of a TDE database (its DEK wrapped by the certificate " +
								  ThumbprintHex(file.tde_thumbprint) +
								  "): its pages need the certificate's key, a mssql_backup_key secret");
			}
			index_options.page_key = options.tde_key(file.tde_thumbprint, file.wrapped_dek);
			break;
		}
	}
	try {
		pages->index = BuildPageIndex(pages->streams, index_options);
		// D12: a page the differential does not carry is its full's; liveness is then the overlaid
		// allocation pages' (the map below reads them through the index), never the full's alone -- a
		// naive overlay doubled every row after a shrink (E2 apply_diff).
		pages->index.SetBase(options.base);
		pages->index.SetFileBases(std::move(file_bases));
		if (primary) {
			// Not asked of a backup without the primary file, a supplier (E12): an expected page that is not there maps
			// every searched pass, a compressed backup read whole for it. Its DEK is its log's or its version's
			// (SetParts). A read-only file has no page under an earlier one (33118); a read-write file's base (E13)
			// taken while the server re-encrypts may, and such a page fails its checksum.
			ApplyTde(pages->index, options, first);
			pages->index.FindKeyFlag();
			ApplyEarlierDek(pages->index, log_extents ? options.base : nullptr);
		}
		// A file marked removed (SFIN flag 0x20, a hint: DatabaseFile::marked_removed) is one only when
		// the backup carries no page 0 of it -- asked as an expected page, so a searched pass is mapped
		// rather than trusted --; else it is a live file, read as any other (its id reused by a later ADD
		// FILE, or the bit meaning something else there; review of #549). The cost: for a file that is
		// removed, the answer "absent" maps every searched pass (a striped set, a container) by its
		// headers -- one read of such a backup's passes per open, paid only by a backup that lists a
		// file marked removed.
		for (uint16_t id : marked_removed) {
			PageLocation at;
			// This backup's own passes: under an overlay, the full's page 0 of a file removed since says nothing.
			if (pages->index.LocateOwn(id, 0, at, true)) {
				const Guid *base = nullptr, *primary_base = nullptr;
				for (const auto &file : set.files) {
					base = file.type == 'D' && file.file_id == id ? &file.differential_base_guid : base;
					primary_base = file.type == 'D' && file.file_id == 1 ? &file.differential_base_guid : primary_base;
				}
				if (set.kind == BackupKind::Differential && set.differential_base_guid.IsZero() && base &&
					!base->IsZero() && primary_base && base->bytes != primary_base->bytes) {
					// Spec 101 E13: its base was not looked for (TakeFileBases), and the full's pages are older.
					throw FormatError("data file " + std::to_string(id) +
									  " is marked removed, yet the backup carries it, and its differential base is not "
									  "the primary data file's: not read");
				}
				data_files.push_back(id);
			}
		}
		// A supplier may carry a FILESTREAM container alone, its filegroup's backup (E12): no page of it is read.
		if (data_files.empty() && !options.as_part) {
			throw FormatError("the set lists no data file");
		}
		for (const auto &part : index_parts) {
			data_files.push_back(part.first);
		}
		// The parts' DEK: its pages', or its container's (from 2019 on compressed pages are not encrypted themselves).
		auto dek = pages->index.PageKey();
		for (size_t i = 0; i < n && !dek; i++) {
			dek = pages->containers[i].keys.dek;
		}
		pages->index.SetParts(std::move(index_parts), std::move(dek));
		pages->allocation.reset(new AllocationMap(pages->index, data_files, std::move(added)));
		pages->allocation->LeaveOut(std::move(left_out));
		pages->allocation->LeaveOutContainers(std::move(containers_out));
		if (log_extents && options.base_allocation) {
			pages->allocation->SetDataBackup(*options.base_allocation);
		}
	} catch (FormatError &e) {
		// Name the backup, as the headers' stage does (a page or file id alone does not say which).
		throw FormatError("backup file \"" + first + "\": " + e.what());
	}
	pages->store.reset(new PageStore(pages->index, *pages->allocation));
	if (log_extents || options.brought) {
		// Spec 090 C2a: its allocation may be newer than its copies; E15: its files' copies are of different times.
		pages->store->MarkLogVersionCopy();
	}
	return pages;
}

std::vector<CarriedPage> CarriedPagesOf(const OpenedHeaders &headers, const std::function<void(uint64_t)> &hold) {
	std::vector<FamilyStream> streams;
	uint64_t units = 0;
	for (const auto &f : headers.families) {
		FamilyStream s;
		s.stream = &f->Stream();
		s.layout = &f->layout;
		streams.push_back(s);
		for (const auto &block : f->layout.blocks) {
			if (block.type != "MSDA") {
				continue;
			}
			for (const auto &stream : block.streams) {
				units += stream.length / PAGE_SIZE;
			}
		}
	}
	hold(2 * units * sizeof(CarriedPage));	// the maps' lists and the one returned
	PageIndexOptions options;
	options.full_backup = false;
	options.by_headers = true;
	PassScanOptions scan;
	scan.keep_pages = true;
	options.mapper = BoundPassMapper(scan);
	const PageIndex index = BuildPageIndex(streams, options);
	std::vector<CarriedPage> pages;
	for (size_t p = 0; p < index.PassCount(); p++) {
		const auto &carried = index.Pass(p).map.pages;
		pages.insert(pages.end(), carried.begin(), carried.end());
	}
	return pages;
}

static std::string WithoutPrefix(const FormatError &e) {
	// The readers' messages start "backup: "; under the file's name that is said already.
	std::string why = e.what();
	if (why.compare(0, 8, "backup: ") == 0) {
		why = why.substr(8);
	}
	return why;
}

//! `e` again, `prefix` naming the backup, its kind kept where a caller asks for it: a file changed under the read, or a
//! page of a file the backup leaves out (with no store: the one it was met through may go with the build that failed).
[[noreturn]] static void ThrowNamed(const FormatError &e, const std::string &prefix) {
	const std::string message = prefix + WithoutPrefix(e);
	if (dynamic_cast<const FileChangedError *>(&e)) {
		throw FileChangedError(message);
	}
	if (dynamic_cast<const LeftOutPageError *>(&e)) {
		throw LeftOutPageError(message, nullptr);
	}
	throw FormatError(message);
}

OpenedBackup::OpenedBackup(std::unique_ptr<OpenedHeaders> headers, shared_ptr<OpenedBackup> base, bool strict_layout,
						   std::vector<Part> parts)
	: headers_(std::move(headers)), base_(std::move(base)), parts_(std::move(parts)), strict_layout_(strict_layout) {}

bool SweepSetting(ClientContext &context) {
	return MSSQLSettingBool(context, "mssql_backup_sweep");
}

//! Spec 097 task 6: a remote file's cache block as DuckDB's external file cache fetches it (its setting), by which a
//! searched pass counts what its reads touched.
static uint64_t RegionBytes(ClientContext &context) {
	Value value;
	if (context.TryGetCurrentSetting("external_file_cache_remote_max_block_size", value) && !value.IsNull()) {
		return value.GetValue<uint64_t>();
	}
	return 0;
}

void OpenedBackup::SweepBuilt(ClientContext &context, bool sweep) {
	// Its passes and its full's (SweepablePasses).
	if (sweep) {
		SweepSearchedPasses(context, pages_->index);
	} else {
		// Between statements: what the statements before read, half a pass's cache blocks, sweeps the rest.
		SweepWhenWanted(pages_->index, std::vector<ExtentId>());
	}
}

void OpenedBackup::TakeAborted(ClientContext &context, PageStore &store) const {
	if (IsLogVersion()) {
		// Its pages are its base's, as they were then: so are the transactions aborted by then. Those of its path are
		// recovery's to tell.
		const PageStore &base = *base_->Pages().store;
		store.UseUndone(base.Undone());
		if (base.RowVersions()) {
			store.NoteRowVersions();
		}
		if (!base.Unresolved().empty()) {
			store.NoteUnresolved(base.Unresolved());
		}
		return;
	}
	store.NoteRowVersions();  // whether the list below reads or not
	std::string why;
	try {
		const AbortedTransactions &aborted = Fuzzy(context).aborted;
		store.UseUndone(&aborted.Undone());
		why = aborted.Doubt();
	} catch (FileChangedError &) {
		throw;
	} catch (FormatError &e) {
		why = e.what();
	} catch (HeldKeyMovedError &) {
		throw;
	} catch (MissingBackupKey &e) {
		why = ErrorData(e).RawMessage();
		aborted_key_missing_.store(true, std::memory_order_release);
	}
	if (!why.empty()) {
		store.NoteUnresolved("the aborted transactions are not known: " + why);
	}
}

std::shared_ptr<const PageKeys> OpenedBackup::OwnPageKeys(ClientContext &context) const {
	auto keys = std::make_shared<PageKeys>();
	if (base_) {
		keys->base = base_->OwnPageKeys(context);
	}
	for (const auto &c : pages_->containers) {
		if (c.keys.dek) {
			return keys;  // compressed in clear and the container encrypted (2019 on): no page needs one
		}
	}
	if (pages_->index.Encrypted()) {
		return keys;  // its boot page or its SFIN names it
	}
	Thumbprint thumbprint{};
	std::vector<uint8_t> wrapped;
	if (!headers_->EncryptedLog() ||
		(headers_->LogDeks().empty() && (!headers_->TdeDek(thumbprint, wrapped) || wrapped.empty()))) {
		return keys;  // none named: the version's
	}
	try {
		RequireLogKey(context);
		keys->key = headers_->LatestLogKey();
		if (const auto log = headers_->HeldLogKeys()) {
			for (const auto &k : log->by_wrapped) {
				keys->known.push_back(k.key);
			}
		}
	} catch (HeldKeyMovedError &) {
		throw;
	} catch (MissingBackupKey &e) {
		// Its log's DEK is wrapped by a certificate no secret has: the version's then, when it is the same one, the
		// certificate alone changed (PageIndex::SetParts asks a page).
		keys->missing = ErrorData(e).RawMessage();
	}
	return keys;
}

bool OpenedBackup::EnsureTables(ClientContext &context, bool sweep, bool pages_only) {
	std::unique_lock<std::mutex> guard(lock_);
	while (building_) {
		// Another statement builds them: wait for it in slices, so an interrupt still ends this one.
		built_.wait_for(guard, std::chrono::milliseconds(100));
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
	}
	if (tables_ || (pages_only && pages_)) {
		guard.unlock();
		if (!pages_only) {
			SweepBuilt(context, sweep);
		}
		return false;
	}
	building_ = true;
	OpenedPages *built = pages_.get();	// by a statement that took its pages alone
	guard.unlock();
	std::unique_ptr<OpenedPages> pages;
	std::unique_ptr<BootstrapTables> tables(new BootstrapTables());
	Thumbprint dek_thumbprint{};
	std::shared_ptr<const ContentKey> dek_key;
	std::vector<uint8_t> dek_wrapped;
	try {
		OpenPagesOptions options;
		// Spec 097 D1 / D2: a container's passes searched by resync unless the backup was opened strict.
		options.trust_layout = !strict_layout_;
		// Spec 097 (owner, 2026-12-01): and under strict_layout every page read through a container verified.
		options.verify_checksums = strict_layout_;
		// Spec 097 task 5 (owner, 2026-12-02): the blocks the searches place are kept lazily as their samples, as many
		// as 1/64 of DuckDB's memory limit holds (16 MB of 1 GB: ~100 K blocks, 6.5 GB of a pass at one a block),
		// thinned over the pass past it; the entry's estimate counts them as the next statement opens it (Reweigh), so
		// the buffer pool can evict the entry. With no limit (memory_limit -1) the search's own cap (PassSearch's
		// MAX_SAMPLES): a share of no limit is none.
		const idx_t max_memory = BufferManager::GetBufferManager(context).GetMaxMemory();
		options.search_memory = max_memory == NumericLimits<idx_t>::Maximum() ? 0 : max_memory / 64;
		// Spec 097 task 10 (item 4): a ranked pass's GAM warm-up brings at most 1/16 of the operator budget into the
		// file layer's cache ahead of its chain at once -- blocks the buffer pool may evict, which the chain reads
		// again right after. The samples above stay on memory_limit: they are the entry's, which every connection reads
		// (spec 099 D9, DQ-6); the warm-up is this statement's.
		const idx_t budget = mssql::OperatorBudget(context);
		options.warm_memory = budget == NumericLimits<idx_t>::Maximum() ? 0 : budget / 16;
		if (base_) {
			// A differential: its full's stages first (the statement's binding names both backups). Spec 090 C2a: a log
			// version's, the version before it on its path; its data section over its base's pages.
			// Its full's pages alone where its files have different bases (spec 101 E13): that may be a backup of the
			// primary data file only, some of the catalog's pages in another file of its filegroup.
			const bool by_file = !IsLogVersion() && headers_->Set().differential_base_guid.IsZero();
			base_->EnsureTables(context, sweep, pages_only || by_file);
			options.base = &base_->Pages().index;
			options.base_files = &base_->Pages().files;
			options.base_allocation = base_->Pages().allocation.get();
			options.base_set = &base_->Headers().Set();
			options.log_extents = IsLogVersion();
			const OpenedBackup *data = base_.get();
			while (data->IsLogVersion()) {
				data = data->base_.get();
			}
			options.data_set = &data->Headers().Set();
			options.data_allocation = data->Pages().allocation.get();
		}
		options.as_part = pages_only;
		const std::string path = headers_->Path(headers_->families.front()->file);
		for (const auto &part : parts_) {
			part.backup->EnsureTables(context, false, true);
			SuppliedFiles supplied;
			supplied.pages = &part.backup->Pages();
			supplied.files = part.files;
			supplied.keys = part.backup->OwnPageKeys(context);
			options.parts.push_back(std::move(supplied));
			options.brought = options.brought || part.brought;
		}
		// The DEK kept for this build, published with its stages when the build succeeds (review of #692: a build that
		// failed after the unwrap left its origin behind, and a rebuild freed the key a concurrent check read).
		options.tde_key = [&context, path, &dek_thumbprint, &dek_key, &dek_wrapped, this](
							  const Thumbprint &thumbprint, const std::vector<uint8_t> &wrapped) {
			const std::string what = "a backup of a TDE database, its DEK";
			// Spec 101 part 5: the key its log's reader selected for the same wrapped key, its secret asked again.
			auto key = headers_->HeldLogKey(wrapped);
			if (key) {
				RequireBackupKeySecret(context, path, thumbprint, what, key.get());
			} else {
				key = SelectContentKey(context, path, thumbprint, wrapped, what);
			}
			dek_thumbprint = thumbprint;
			dek_key = key;
			dek_wrapped = wrapped;
			return key;
		};
		options.region_bytes = RegionBytes(context);
		if (!built) {
			pages = OpenBackupPages(*headers_, options);
			built = pages.get();
		} else if (!pages_only) {
			RequireCatalog(*headers_);	// built as a supplier's (E12), which needs none
		}
		if (sweep) {
			// Before the boot page: the catalog's reads then find every block placed, and fetched.
			SweepSearchedPasses(context, built->index);
		}
		if (pages_only) {
			tables.reset();
		} else
			try {
				Page boot_page;
				built->store->ReadLive(1, 9, boot_page, "the boot page");
				const BootPage boot = ReadBootPage(boot_page);
				if (!IsLogVersion()) {
					// Spec 090 C4: a log version's boot page here is its base's -- a log backup carries no copy of it
					// --, older than its own set when an ALTER DATABASE between them changed a field: checked once
					// recovery redid it (Recovered).
					CheckBootAgainstSet(boot, headers_->Set());
				}
				row_versions_.store(boot.row_versions, std::memory_order_release);
				versions_on_.store(boot.versions_on, std::memory_order_release);
				if (boot.row_versions) {
					TakeAborted(context, *built->store);
				}
				*tables = ReadBootstrapTables(*built->store, boot);
			} catch (FormatError &e) {
				ThrowNamed(e, "backup file \"" + headers_->Path(headers_->families.front()->file) + "\": ");
			}
	} catch (...) {
		guard.lock();
		building_ = false;
		built_.notify_all();
		throw;
	}
	guard.lock();
	if (dek_key && !tde_dek_held_.load(std::memory_order_acquire)) {
		tde_dek_thumbprint_ = dek_thumbprint;
		tde_dek_key_ = std::move(dek_key);
		tde_dek_wrapped_ = std::move(dek_wrapped);
		tde_dek_held_.store(true, std::memory_order_release);
	}
	if (pages) {
		pages_ = std::move(pages);
	}
	tables_ = std::move(tables);
	building_ = false;
	built_.notify_all();
	return true;
}

const LogMap &OpenedBackup::TailMap(ClientContext &context) const {
	Fuzzy(context);	 // builds it, or throws why the tail is not read
	std::lock_guard<std::mutex> guard(fuzzy_lock_);
	return *log_map_;
}

//! a before b (an Lsn orders by operator<= alone).
static bool Less(const Lsn &a, const Lsn &b) {
	return !(b <= a);
}

bool OpenedBackup::IsLogVersion() const {
	return base_ && headers_->Set().kind == BackupKind::Log;
}

uint64_t RecoveryInput::ChangedPages(uint64_t unit) const {
	// The files' sketches united (review of #814): a page changed in many log backups, or in the overlap of the first
	// with its base's tail, is counted once; bounded by the row changes, as one summary's estimate is.
	PageSketch pages;
	uint64_t row_changes = 0;
	for (const FuzzySummary *s : summaries) {
		auto it = s->units.find(unit);
		if (it != s->units.end()) {
			pages.Merge(it->second.pages);
			row_changes += it->second.row_changes;
		}
		// The version store's rows, rows put back or cleaned of their versions: pages redone as the others are.
		auto v = s->version_units.find(unit);
		if (v != s->version_units.end()) {
			pages.Merge(v->second.pages);
			row_changes += v->second.changes;
		}
	}
	return std::min<uint64_t>(pages.Estimate(), row_changes);
}

const OpenedBackup &OpenedBackup::TailSource() const {
	const OpenedBackup *source = this;
	for (const auto &part : parts_) {
		if (!part.brought) {
			continue;
		}
		const auto &set = part.backup->Headers().Set();
		const auto &first = source->Headers().Set();
		// Of two that start together -- one transaction open over both -- the one that ends first, the path's own.
		if (Less(set.first_lsn, first.first_lsn) ||
			(set.first_lsn <= first.first_lsn && Less(set.last_lsn, first.last_lsn))) {
			source = part.backup.get();
		}
	}
	return *source;
}

const OpenedBackup &OpenedBackup::EndsFirst() const {
	const OpenedBackup *ends = this;
	for (const auto &part : parts_) {
		if (part.brought && Less(part.backup->Headers().Set().last_lsn, ends->Headers().Set().last_lsn)) {
			ends = part.backup.get();
		}
	}
	return *ends;
}

//! The LSN each file of a path is read from: up to where those before it hold the log. The first's tail may end past
//! the log backup after it (spec 101 E15: file backups that ran side by side).
static std::vector<Lsn> PathFrom(const std::vector<const OpenedBackup *> &path) {
	std::vector<Lsn> from(1);
	for (size_t i = 1; i < path.size(); i++) {
		const Lsn &last = path[i - 1]->Headers().Set().last_lsn;
		from.push_back(Less(last, from.back()) ? from.back() : last);
	}
	return from;
}

//! An entry's path (spec 090 C2a): the data version first (a full, or a differential: its own tail over its overlay,
//! PR 3; spec 101 E15: or the backup of some of its files whose tail starts first), then each log backup in path order,
//! `e` last; `e` alone for a data version.
static std::vector<const OpenedBackup *> PathOf(const OpenedBackup *last) {
	std::vector<const OpenedBackup *> path;
	for (const OpenedBackup *e = last;; e = e->Base().get()) {
		path.push_back(e->IsLogVersion() || e == last ? e : &e->TailSource());
		if (!e->IsLogVersion()) {
			break;
		}
	}
	std::reverse(path.begin(), path.end());
	return path;
}

size_t OpenedBackup::ReusedFileIdAt(const std::vector<const OpenedBackup *> &path) {
	std::map<const PageIndex *, std::vector<uint16_t>> added;  // the newest entry's, by the log backup they came with
	for (const auto &file : path.back()->pages_->allocation->Added()) {
		added[file.second].push_back(file.first);
	}
	size_t at = 0;
	std::set<uint32_t> known;  // the ids of the entries passed
	for (size_t i = 0; i < path.size() && !added.empty(); i++) {
		auto came = added.find(&path[i]->pages_->index);
		if (came != added.end()) {
			for (uint16_t id : came->second) {
				at = known.count(id) ? i : at;
			}
			added.erase(came);
		}
		for (const auto &file : path[i]->headers_->Set().files) {
			if (file.type == 'D') {
				known.insert(file.file_id);
			}
		}
	}
	return at;
}

std::shared_ptr<const SpilledBytes> OpenedBackup::RedoStage() const {
	std::lock_guard<std::mutex> guard(recovery_lock_);
	return redo_stage_;
}

RecoveryInput OpenedBackup::RecoveryInputOf(ClientContext &context) const {
	const std::vector<const OpenedBackup *> path = PathOf(this);
	const std::vector<Lsn> from = PathFrom(path);
	RecoveryInput input;
	for (size_t i = 0; i < path.size(); i++) {
		const OpenedBackup &e = *path[i];
		const OpenedHeaders &headers = *e.headers_;
		const auto &set = headers.Set();
		e.RequireLogKey(context);					   // a TDE database's log decrypted (spec 101 part 5)
		input.summaries.push_back(&e.Fuzzy(context));  // the log read whole once, its map with it
		ChainFile f;
		f.stream = &headers.LogStream();  // a striped set's families dealt back into log order (spec 101 part 4)
		f.map = &e.TailMap(context);
		f.header_bytes = LogBlockHeaderBytes(set.software_major);
		if (path.size() > 1) {
			// D12, *One record stream*: a log backup from the file before it's LastLSN (the first overlaps its base's
			// tail), each file to its own LastLSN.
			f.from = from[i];
			f.until = set.last_lsn;
		}
		input.files.push_back(f);
	}
	const auto &data = path.front()->headers_->Set();
	input.bounds.first = data.first_lsn;
	input.bounds.last = headers_->Set().last_lsn;
	input.bounds.checkpoint = data.checkpoint_lsn;
	input.bounds.row_versions = row_versions_.load(std::memory_order_acquire);
	input.bounds.versions_on = versions_on_.load(std::memory_order_acquire);
	for (const FuzzySummary *summary : input.summaries) {
		// Turned on by a log on the path: its base's boot page has never had it.
		input.bounds.row_versions = input.bounds.row_versions || summary->row_versions;
		input.bounds.versions_on = summary->versions_on < 0 ? input.bounds.versions_on : summary->versions_on == 1;
	}
	input.map = path.size() == 1 ? input.files.front().map : &ChainMap(context, path);
	if (input.bounds.row_versions) {
		std::lock_guard<std::mutex> guard(undone_lock_);
		if (undone_) {
			input.bounds.undone = undone_;
			return input;
		}
		auto undone = std::make_shared<UndoneTransactions>();
		for (const FuzzySummary *summary : input.summaries) {
			undone->Merge(summary->aborted.Undone());
			for (uint64_t transaction : summary->aborted.Forgotten()) {
				undone->Forget(transaction);  // its rows put back in the log, which recovery redoes
			}
		}
		for (const auto &t : input.map->transactions) {
			if (t.second.Open()) {
				undone->Add(t.first);
			}
		}
		undone_ = std::move(undone);
		input.bounds.undone = undone_;
	}
	return input;
}

const LogMap &OpenedBackup::ChainMap(ClientContext &context, const std::vector<const OpenedBackup *> &path) const {
	{
		std::lock_guard<std::mutex> guard(chain_lock_);
		if (chain_map_) {
			return *chain_map_;
		}
	}
	std::vector<const LogMap *> maps;
	const std::vector<Lsn> from = PathFrom(path);
	for (size_t i = 0; i < path.size(); i++) {
		maps.push_back(&path[i]->TailMap(context));
	}
	std::unique_ptr<LogMap> merged(new LogMap(MergeChainMaps(maps, from)));
	std::unordered_map<uint64_t, std::pair<uint64_t, Lsn>> carried;	 // page -> the unit and m_lsn its copy says
	// The pages a log backup's data section carries (BULK_LOGGED): no record of its log lays them out (measured on
	// bulk_logged: no FORMAT_PAGE nor row record of its 113 data pages), so the copy is their layout -- their unit the
	// one its header names, at its m_lsn -- unless a later record lays them out again (097, 2026-12-18): a page an
	// earlier FORMAT_PAGE gave another unit is the bulk operation's now. Its allocation pages are none of a unit's.
	for (size_t i = 1; i < path.size(); i++) {
		const PageIndex &index = path[i]->pages_->index;
		const auto &set = path[i]->headers_->Set();
		const std::string name = path[i]->headers_->Path(path[i]->headers_->families.front()->file);
		for (size_t p = 0; p < index.PassCount(); p++) {
			// Each page as its header named it when the pass was mapped (spec 090 C2b, review of #814: not read again).
			for (const CarriedPage &c : index.Pass(p).map.pages) {
				if (c.unformatted) {
					continue;  // no header to lay it out by
				}
				const PagePointer id{c.page, c.file};
				if (!(c.lsn <= set.last_lsn)) {
					// D12: a copy is the page as at its log backup's end; one past it would hold changes after its
					// version (assumed never, measured on bulk_logged): its version refused, named.
					throw FormatError("backup file \"" + name + "\": page " + id.ToString() +
									  " of its data section is at LSN " + c.lsn.ToDecimal() +
									  ", past the log backup's LastLSN " + set.last_lsn.ToDecimal());
				}
				if (Less(c.lsn, set.first_lsn)) {
					// A page of a carried extent its bulk operation did not write (a whole extent is copied): its
					// copy is the page as it was, not a layout of this log backup's (review of C2a).
					continue;
				}
				const uint8_t type = c.type;
				if (type != 1 && type != 2 && type != 3 && type != 4 && type != 10) {
					continue;  // an allocation page (GAM, SGAM, PFS, DCM, BCM, the file header): no unit's
				}
				LogFormat f;
				f.unit = c.unit;
				f.lsn = c.lsn;
				f.rowless = type == 2 || type == 10;  // an index page above the leaves or of a nonclustered index
				const uint64_t key = static_cast<uint64_t>(c.file) << 32 | c.page;
				auto it = merged->formats.find(key);
				if (it == merged->formats.end() || !(f.lsn <= it->second.lsn)) {
					merged->formats[key] = f;
					if (!f.rowless) {
						carried[key] = std::make_pair(f.unit, f.lsn);
					}
				}
			}
		}
	}
	// A page a later record laid out again (its format no longer the copy's) is that record's, not the copy's.
	std::unordered_map<uint64_t, std::vector<PagePointer>> extents;
	std::unordered_map<uint64_t, std::pair<Lsn, PagePointer>> newest;  // unit -> its newest carried page
	for (const auto &c : carried) {
		auto f = merged->formats.find(c.first);
		if (f != merged->formats.end() && f->second.unit == c.second.first && c.second.second <= f->second.lsn &&
			f->second.lsn <= c.second.second) {
			PagePointer p;
			p.file = static_cast<uint16_t>(c.first >> 32);
			p.page = static_cast<uint32_t>(c.first);
			extents[c.second.first].push_back(p);
			auto n = newest.find(c.second.first);
			if (n == newest.end() || Less(n->second.first, c.second.second)) {
				newest[c.second.first] = std::make_pair(c.second.second, p);
			}
		}
	}
	// A transaction open at the version's end that allocated for a unit whose carried pages it may have written (one at
	// or after its BEGIN; with no BEGIN on the path, the base's FirstLSN): a minimally logged write leaves no record to
	// undo it by (097), so the unit is unrecoverable, named. Allocation records carry their transaction (review of
	// C2a).
	std::map<uint64_t, std::string> unsafe;
	for (const auto &t : merged->transactions) {
		if (!t.second.Open()) {
			continue;
		}
		auto allocated = merged->allocating.find(t.first);
		if (allocated == merged->allocating.end()) {
			continue;
		}
		const Lsn begin = t.second.begin.IsZero() ? path.front()->headers_->Set().first_lsn : t.second.begin;
		for (uint64_t u : allocated->second) {
			auto n = newest.find(u);
			if (n == newest.end() || Less(n->second.first, begin) || unsafe.count(u)) {
				continue;
			}
			unsafe.emplace(u, "page " + n->second.second.ToString() +
								  ", written by a minimally logged operation (a log " +
								  "backup's data section) at LSN " + n->second.first.ToDecimal() +
								  ", may hold rows of a transaction open at the version's end (begun at " +
								  begin.ToDecimal() + ", it allocated for the table), which no record lets undo");
		}
	}
	std::unique_ptr<ReservedBytes> memory(new ReservedBytes(
		BufferManager::GetBufferManager(*context.db),
		"backup file \"" + headers_->Path(headers_->families.front()->file) + "\": its log version's path"));
	memory->Hold(merged->MemoryBytes() + carried.size() * 16);
	std::lock_guard<std::mutex> guard(chain_lock_);
	if (!chain_map_) {
		chain_map_ = std::move(merged);
		chain_extents_ = std::move(extents);
		chain_unsafe_ = std::move(unsafe);
		chain_memory_ = std::move(memory);
	}
	return *chain_map_;
}

namespace {
//! What ShowingOf holds of a page while it judges a pass: its copy's state and LSN, in a hash map.
constexpr uint64_t SHOWING_PAGE_BYTES = 64;
}  // namespace

uint64_t OpenedBackup::ShowingPageBudget(ClientContext &context) {
	// With no limit (memory_limit -1) no bound: a share of no limit is none (review: a sixteenth of it was reserved).
	// The statement's operator budget (spec 099 D9).
	const idx_t budget = mssql::OperatorBudget(context);
	if (budget == NumericLimits<idx_t>::Maximum()) {
		return 0;
	}
	return std::max<uint64_t>(16ull << 20, budget / 16) / SHOWING_PAGE_BYTES;
}

std::function<void(uint64_t)> OpenedBackup::ShowingHold(ClientContext &context, ReservedBytes &memory) {
	return [&context, &memory](uint64_t bytes) {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		memory.Hold(bytes);
	};
}

UnitRecords OpenedBackup::UnitRecordsOf(ClientContext &context) const {
	RequireLogKey(context);	 // a TDE database's log (spec 101 part 5)
	const LogMap &map = TailMap(context);
	return [this, &context, &map](const std::vector<uint64_t> &units,
								  const std::function<void(const LogRecord &)> &each) {
		const auto &family = *headers_->families.front();
		ReservedBytes memory(BufferManager::GetBufferManager(context), "backup file \"" + headers_->Path(family.file) +
																		   "\": a table's log records for its status");
		memory.Hold(MapRecordCursor::MemoryBound(false));  // the judgement's own memory its caller holds (ShowingHold)
		MapRecordCursor cursor(headers_->LogStream(), map, LogBlockHeaderBytes(headers_->Set().software_major), units,
							   false);
		LogRecord r;
		uint64_t read = 0;
		while (cursor.Next(r)) {
			if (++read % SHOWING_POLL_RECORDS == 0 && context.IsInterrupted()) {
				throw InterruptException();
			}
			each(r);
		}
	};
}

RecordStream OpenedBackup::TailRecordsOf(ClientContext &context) const {
	RequireLogKey(context);	 // a TDE database's log (spec 101 part 5)
	return [this, &context](const std::function<void(const LogRecord &)> &each) {
		const auto &family = *headers_->families.front();
		ReservedBytes memory(BufferManager::GetBufferManager(context),
							 "backup file \"" + headers_->Path(family.file) + "\": its log tail for its status");
		memory.Hold(LOG_CURSOR_BYTES);	// the judgement's own memory its caller holds (ShowingHold)
		LogTailReader tail = headers_->LogTail();
		LogTailCursor cursor(tail);
		LogRecord r;
		uint64_t read = 0;
		while (cursor.Next(r)) {
			if (++read % SHOWING_POLL_RECORDS == 0 && context.IsInterrupted()) {
				throw InterruptException();
			}
			each(r);
		}
	};
}

const FuzzySummary &OpenedBackup::Fuzzy(ClientContext &context, bool *built) const {
	if (built) {
		*built = false;
	}
	// Spec 101 part 5: a TDE database's log is read under its DEKs, and what is kept of it served only to a statement
	// whose secrets hold them (087 D4) -- asked before the lock (a secret's storage may compute the key, 087 D11-D14,
	// and a waiter here cannot be interrupted). A key no secret holds is MissingBackupKey, not kept as the tail's
	// error.
	RequireLogKey(context);
	std::unique_lock<std::mutex> guard(fuzzy_lock_);
	// Another statement reads it: wait for it in slices, so an interrupt still ends this one.
	auto settle = [&]() {
		while (fuzzy_building_) {
			fuzzy_built_.wait_for(guard, std::chrono::milliseconds(100));
			if (context.IsInterrupted()) {
				throw InterruptException();
			}
		}
		if (!fuzzy_ && !fuzzy_error_.empty()) {
			throw FormatError(fuzzy_error_);
		}
	};
	settle();
	if (fuzzy_) {
		return *fuzzy_;
	}
	// Made before the build is marked: nothing may throw between the mark and the try that clears it.
	const auto &family = *headers_->families.front();
	std::unique_ptr<ReservedBytes> memory(
		new ReservedBytes(BufferManager::GetBufferManager(*context.db),
						  "backup file \"" + headers_->Path(family.file) + "\": its log tail's summary"));
	std::unique_ptr<FuzzySummary> summary;
	std::unique_ptr<LogMap> map(new LogMap());
	fuzzy_building_ = true;
	guard.unlock();
	try {
		const auto &set = headers_->Set();
		try {
			LogTailReader tail = headers_->LogTail();
			// The cursor's chunk first, then the summary as it grows (D17; review of #591: built on the heap
			// before anything charged for it). A log backup's whole log is read here: Ctrl-C ends it.
			memory->Hold(LOG_CURSOR_BYTES);
			summary.reset(new FuzzySummary(SummarizeLogTail(
				tail, set.first_lsn, set.last_lsn, set.checkpoint_lsn,
				[&context, &memory](uint64_t bytes) {
					if (context.IsInterrupted()) {
						throw InterruptException();
					}
					memory->Hold(LOG_CURSOR_BYTES + bytes);
				},
				map.get())));
		} catch (FileChangedError &e) {
			// A short read: the file changed under the statement, which may not hold for the next one. Not kept.
			throw FileChangedError("backup file \"" + headers_->Path(family.file) +
								   "\": its log tail: " + WithoutPrefix(e));
		} catch (FormatError &e) {
			const std::string why =
				"backup file \"" + headers_->Path(family.file) + "\": its log tail: " + WithoutPrefix(e);
			// The tail does not change under the entry: the next statement is told the same, not read again.
			guard.lock();
			fuzzy_error_ = why;
			guard.unlock();
			throw FormatError(why);
		}
		memory->Hold(summary->MemoryBytes() + map->MemoryBytes());	// the cursor gone
	} catch (...) {
		guard.lock();
		fuzzy_building_ = false;
		fuzzy_built_.notify_all();
		throw;
	}
	guard.lock();
	fuzzy_ = std::move(summary);
	log_map_ = std::move(map);
	fuzzy_memory_ = std::move(memory);
	fuzzy_building_ = false;
	fuzzy_built_.notify_all();
	if (built) {
		*built = true;
	}
	return *fuzzy_;
}

bool OpenedBackup::FindStop(ClientContext &context, int64_t ticks, const Lsn &from, Lsn &stop) const {
	const std::string key = std::to_string(ticks) + "/" + from.ToDecimal();
	{
		std::lock_guard<std::mutex> guard(stops_lock_);
		auto kept = stops_.find(key);
		if (kept != stops_.end()) {
			stop = kept->second;
			return !stop.IsZero();
		}
	}
	RequireLogKey(context);
	const auto &set = headers_->Set();
	Lsn found;
	try {
		ReservedBytes memory(BufferManager::GetBufferManager(*context.db),
							 "backup file \"" + headers_->Path(headers_->families.front()->file) + "\": its log");
		memory.Hold(LOG_CURSOR_BYTES);
		LogTailReader tail = headers_->LogTail();
		LogTailCursor cursor(tail);
		LogRecord r;
		uint64_t read = 0;
		StopKind kind = StopKind::None;
		while (cursor.Next(r)) {
			if (read++ % 4096 == 0 && context.IsInterrupted()) {
				throw InterruptException();
			}
			if (set.last_lsn <= r.lsn) {
				break;
			}
			if (kind == StopKind::After) {
				found = r.lsn;	// what follows the commit kept last
				break;
			}
			if (from <= r.lsn && (kind = StopsAt(r, ticks)) == StopKind::Before) {
				found = r.lsn;
				break;
			}
		}
		if (kind == StopKind::After && found.IsZero()) {
			found = set.last_lsn;
		}
	} catch (FileChangedError &) {
		throw;
	} catch (FormatError &e) {
		throw FormatError("backup file \"" + headers_->Path(headers_->families.front()->file) +
						  "\": its log: " + WithoutPrefix(e));
	}
	std::lock_guard<std::mutex> guard(stops_lock_);
	if (stops_.size() >= 64) {
		stops_.clear();
	}
	stops_[key] = found;
	stop = found;
	return !found.IsZero();
}

bool OpenedBackup::HoldsReservations() const {
	{
		std::lock_guard<std::mutex> guard(fuzzy_lock_);
		if (fuzzy_memory_) {
			return true;
		}
	}
	for (ColumnstoreSlot *slot : {&columnstore_, &recovered_columnstore_}) {
		std::lock_guard<std::mutex> guard(slot->lock);
		if (slot->memory) {
			return true;
		}
	}
	{
		std::lock_guard<std::mutex> guard(in_memory_.lock);
		if (in_memory_.memory) {
			return true;
		}
	}
	{
		std::lock_guard<std::mutex> guard(chain_lock_);
		if (chain_memory_) {
			return true;
		}
	}
	std::lock_guard<std::mutex> guard(recovery_lock_);
	if (recovery_memory_) {
		return true;
	}
	std::lock_guard<std::mutex> tables(tables_memory_lock_);
	return tables_memory_ != nullptr;
}

//! An upper bound of what reading a clustered columnstore's metadata holds at once (D17: reserved before it is read,
//! the review of #719): its three base tables read side by side, each as decoded rows -- a value per column of every
//! record its pages can hold, at the record's least size (its header, fixed part, column count and null bitmap) --
//! with their pages' bytes for the values' heap, and the window of extents its read holds (32 at most). The pages are
//! counted from the tables' IAM chains (their IAM pages only), walked side by side. A table the bootstrap tables
//! cannot place, or whose chain lists more pages than the backup carries, counts nothing: its read throws, named.
static uint64_t ColumnstoreReadBound(const PageStore &store, const BootstrapTables &tables) {
	constexpr uint64_t EXTENT_BYTES = static_cast<uint64_t>(PAGES_PER_EXTENT) * PAGE_SIZE;
	const char *const names[] = {"syscsrowgroups", "syscscolsegments", "syscsdictionaries"};
	uint64_t bounds[3] = {0, 0, 0};
	std::vector<std::function<void()>> jobs;
	for (size_t k = 0; k < 3; k++) {
		jobs.push_back([&, k]() {
			try {
				const SysObject *object = tables.SystemObject(names[k]);
				if (!object) {
					return;
				}
				const RowsetLayout layout = tables.BaseLayout(object->id);
				const SysAllocUnit *unit = tables.FindInRowUnit(layout.rowset_id);
				if (!unit) {
					return;
				}
				const AuPages chain = ReadIamChain(store, unit->first_iam, unit->auid);
				const uint64_t pages = chain.PageCount();
				if (pages > store.PageCapacity()) {
					return;	 // the read refuses it by name (UnitPages)
				}
				uint64_t fixed_end = 4;
				for (const auto &c : layout.columns) {
					fixed_end = std::max<uint64_t>(fixed_end, c.offset > 0 ? static_cast<uint64_t>(c.offset) + 1 : 0);
				}
				const uint64_t least = fixed_end + 2 + (layout.columns.size() + 7) / 8;
				const uint64_t rows = pages * (PAGE_SIZE / least + 1);
				uint64_t extents = chain.single_pages.empty() ? 0 : 1;
				for (const auto &run : chain.extents) {
					extents += run.count;
				}
				bounds[k] = pages * PAGE_SIZE +
							rows * (sizeof(SystemRow) + layout.columns.size() * sizeof(SystemValue)) +
							std::min<uint64_t>(32, extents) * EXTENT_BYTES;
			} catch (FormatError &) {
				return;	 // raised by the read itself, named
			}
		});
	}
	RunSideBySide(jobs);
	return bounds[0] + bounds[1] + bounds[2];
}

template <class T>
std::shared_ptr<const T> OpenedBackup::Kept(
	ClientContext &context, KeptSlot<T> &slot, bool *built, const std::string &what,
	const std::function<std::shared_ptr<const T>(ReservedBytes &)> &read) const {
	if (built) {
		*built = false;
	}
	std::unique_lock<std::mutex> guard(slot.lock);
	while (slot.building) {
		// Another statement reads it: wait for it in slices, so an interrupt still ends this one.
		slot.built.wait_for(guard, std::chrono::milliseconds(100));
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
	}
	if (slot.metadata) {
		return slot.metadata;
	}
	if (!slot.error.empty()) {
		throw FormatError(slot.error);
	}
	if (!pages_ || !tables_) {
		throw InternalException("backup: %s asked of an entry with no pages (EnsureTables)", what);
	}
	// Made before the build is marked: nothing may throw between the mark and the try that clears it.
	std::unique_ptr<ReservedBytes> memory(
		new ReservedBytes(BufferManager::GetBufferManager(*context.db),
						  "backup file \"" + headers_->Path(headers_->families.front()->file) + "\": " + what));
	std::shared_ptr<const T> metadata;
	slot.building = true;
	guard.unlock();
	try {
		try {
			metadata = read(*memory);
		} catch (FileChangedError &) {
			throw;	// the file changed under the statement, which may not hold for the next one: not kept
		} catch (PendingPageError &) {
			throw;	// the scan's policy decides, statement by statement: not kept
		} catch (ZeroCopyError &) {
			throw;	// likewise (the review of #719: a FormatError, so it was kept for the entry's life)
		} catch (FormatError &e) {
			guard.lock();
			slot.error = e.what();	// it does not change under the entry: told again, not read
			guard.unlock();
			throw;
		}
		memory->Hold(metadata->MemoryBytes());	// memory the pool cannot give: refused by name, nothing kept
	} catch (...) {
		guard.lock();
		slot.building = false;
		slot.built.notify_all();
		throw;
	}
	guard.lock();
	slot.metadata = std::move(metadata);
	slot.memory = std::move(memory);
	slot.building = false;
	slot.built.notify_all();
	if (built) {
		*built = true;
	}
	return slot.metadata;
}

std::shared_ptr<const columnstore::ColumnstoreMetadata> OpenedBackup::Columnstore(ClientContext &context, bool *built,
																				  const RecoveredBackup *stage) const {
	return Kept<columnstore::ColumnstoreMetadata>(
		context, stage ? recovered_columnstore_ : columnstore_, built,
		std::string("its columnstore metadata") + (stage ? " as recovered" : ""), [this, stage](ReservedBytes &memory) {
			// The stage's pages and tables: restore mode's catalog, the rowgroups a tail's tuple mover made among them.
			const PageStore &store = stage ? *stage->store : *pages_->store;
			const BootstrapTables &tables = stage ? *stage->tables : *tables_;
			// Reserved before it is read (D17): a bound from the tables' page counts, then what is kept.
			memory.Hold(ColumnstoreReadBound(store, tables));
			return std::make_shared<const columnstore::ColumnstoreMetadata>(
				columnstore::ColumnstoreMetadata::Read(store, tables, true));
		});
}

//! `headers`' log, its records from `from`, for the readers of LOP_HK.
static InMemoryLog InMemoryLogOf(const OpenedHeaders &headers, const Lsn &from) {
	InMemoryLog log;
	log.tail = std::make_shared<const LogTailReader>(headers.LogTail());
	log.from = from;
	log.stream = &headers.LogStream();
	log.block_header = LogBlockHeaderBytes(headers.Set().software_major);
	log.last = headers.Set().last_lsn;
	return log;
}

//! Up to where the memory-optimized tables of `below` hold the log: its LastLSN; spec 101 E15: its data version's when
//! that is past it, a log backup before the primary file's on the path.
static Lsn InMemoryFrom(const OpenedBackup &below) {
	const OpenedBackup *data = &below;
	while (data->IsLogVersion()) {
		data = data->Base().get();
	}
	const Lsn &from = below.Headers().Set().last_lsn;
	const Lsn &held = data->Headers().Set().last_lsn;
	return Less(from, held) ? held : from;
}

std::vector<InMemoryLog> OpenedBackup::InMemoryLogs() const {
	std::vector<InMemoryLog> logs;
	for (const OpenedBackup *e = this;; e = e->Base().get()) {
		logs.push_back(InMemoryLogOf(e->Headers(), e->IsLogVersion() ? InMemoryFrom(*e->Base()) : Lsn()));
		if (!e->IsLogVersion()) {
			break;
		}
	}
	std::reverse(logs.begin(), logs.end());
	return logs;
}

//! The checkpoint files `headers`' backup carries, and the root its boot page names: none (empty) in a backup from
//! before the database had a memory-optimized filegroup, which one of a log version's path may be (spec 101 E16).
static ContainerFiles CheckpointFilesOf(const OpenedHeaders &headers, const PageStore &store, std::string &root) {
	Page boot;
	store.ReadLive(1, 9, boot, "the boot page");
	ContainerFiles files;
	for (const auto &family : headers.families) {
		for (const auto &block : family->layout.blocks) {
			AddContainerFiles(family->Stream(), block.container_files, files);
		}
	}
	const Guid named = ReadBootPage(boot).in_memory_root;
	root = named.IsZero() && BeforeInMemory(headers.Set(), files) ? std::string() : CheckpointGuid(named.bytes.data());
	return files;
}

std::shared_ptr<const OpenedBackup::CheckpointDeks> OpenedBackup::ReadCheckpointDeks() const {
	auto known = std::atomic_load(&checkpoint_deks_);
	if (known) {
		return known;
	}
	auto found = std::make_shared<CheckpointDeks>();
	std::string guid;
	const ContainerFiles files = CheckpointFilesOf(*headers_, *pages_->store, guid);
	const auto *file = FindCheckpointFile(files, guid);
	// The root is in clear (measured). It names a DEK where its database had one; else no file is encrypted. One the
	// backup does not carry is ReadCheckpointRoot's error, for the listing (InMemoryUnread) as for the scan.
	if (!file || headers_->Tde() || !ReadCheckpointSeal(*file).wrapped.empty()) {
		const CheckpointRoot checkpoint = ReadCheckpointRoot(files, guid);
		for (const auto &entry : checkpoint.files) {
			file = entry.to == CHECKPOINT_NONE ? FindCheckpointFile(files, entry.guid) : nullptr;
			if (!file) {
				continue;
			}
			auto seal = ReadCheckpointSeal(*file);
			if (!seal.sealed) {
				continue;
			}
			if (seal.wrapped.empty()) {
				std::string &keyless =
					entry.kind == CheckpointKind::LARGE_DATA ? found->keyless_large : found->keyless_rows;
				if (keyless.empty()) {
					keyless = file->path;
				}
				continue;
			}
			size_t at = 0;
			while (at < found->deks.size() && found->deks[at].wrapped != seal.wrapped) {
				at++;
			}
			if (at == found->deks.size()) {
				OpenedHeaders::HeldKey dek;
				dek.wrapped = std::move(seal.wrapped);
				dek.thumbprint = seal.thumbprint;
				found->deks.push_back(std::move(dek));
			}
			found->files[entry.guid] = at;
		}
		if (!found->keyless_rows.empty() || !found->keyless_large.empty()) {
			std::set<uint32_t> large;
			for (const auto &table : checkpoint.tables) {
				if (table.fixed_schema == XTP_LARGE_SCHEMA) {
					large.insert(table.xtp_id);
				}
			}
			for (const auto &table : checkpoint.tables) {
				if (table.fixed_schema != 0) {
					continue;
				}
				if (!table.durable) {
					found->schema_only.insert(table.object_id);
				}
				for (const auto &column : table.columns) {
					if (large.count(column.off_row_table_id)) {
						found->large.insert(table.object_id);
					}
				}
			}
		}
	}
	known = std::move(found);
	std::atomic_store(&checkpoint_deks_, known);
	return known;
}

std::string OpenedBackup::InMemoryKeyless(int32_t object_id) const {
	if (IsLogVersion()) {
		return base_->InMemoryKeyless(object_id);  // the checkpoint files are its path's full's or differential's
	}
	const auto known = ReadCheckpointDeks();
	if (known->schema_only.count(object_id)) {
		return std::string();
	}
	const std::string &file =
		known->keyless_rows.empty() && known->large.count(object_id) ? known->keyless_large : known->keyless_rows;
	return file.empty() ? file
						: "its rows are not read: checkpoint file " + file + " is encrypted under TDE and names no DEK";
}

void OpenedBackup::RequireCheckpointKeys(ClientContext &context) const {
	if (IsLogVersion()) {
		base_->RequireCheckpointKeys(context);
		return;
	}
	const auto wanted = ReadCheckpointDeks();
	if (wanted->deks.empty()) {
		return;
	}
	UnwrapCache cache;
	auto keys = std::make_shared<std::vector<OpenedHeaders::HeldKey>>();
	for (const auto &dek : wanted->deks) {
		DekOf(context, dek.thumbprint, dek.wrapped, *keys, cache);
	}
	std::atomic_store(&checkpoint_keys_, std::shared_ptr<const std::vector<OpenedHeaders::HeldKey>>(std::move(keys)));
}

std::shared_ptr<const InMemoryTables> OpenedBackup::InMemory(ClientContext &context, bool *built) const {
	RequireLogKey(context);	 // before the lock, as Fuzzy asks it
	// A log version's (step B-3): the version before it, asked every statement for its keys, and its own log over it.
	const auto below = IsLogVersion() ? base_->InMemory(context) : nullptr;
	const auto in_memory_error = [this](const FormatError &e) {
		return FormatError("backup file \"" + headers_->Path(headers_->families.front()->file) +
						   "\": its memory-optimized tables: " + WithoutPrefix(e));
	};
	try {
		if (!below) {
			RequireCheckpointKeys(context);
		}
	} catch (FileChangedError &) {
		throw;
	} catch (FormatError &e) {
		throw in_memory_error(e);
	}
	return Kept<InMemoryTables>(context, in_memory_, built, "its memory-optimized tables",
								[this, &context, &in_memory_error, &below](ReservedBytes &memory) {
									memory.Hold(LOG_CURSOR_BYTES);
									const auto poll = [&context]() {
										if (context.IsInterrupted()) {
											throw InterruptException();
										}
									};
									if (below) {
										try {
											return std::make_shared<const InMemoryTables>(
												*below, InMemoryLogOf(*headers_, InMemoryFrom(*base_)), poll);
										} catch (FileChangedError &) {
											throw;
										} catch (FormatError &e) {
											throw in_memory_error(e);
										}
									}
									std::string root;
									ContainerFiles files = CheckpointFilesOf(*headers_, *pages_->store, root);
									if (const auto keys = std::atomic_load(&checkpoint_keys_)) {
										for (const auto &file : ReadCheckpointDeks()->files) {
											files.at(file.first).key = keys->at(file.second).key;
										}
									}
									try {
										return std::make_shared<const InMemoryTables>(
											std::move(files), root, InMemoryLogOf(*headers_, Lsn()), poll);
									} catch (FileChangedError &) {
										throw;
									} catch (FormatError &e) {
										throw in_memory_error(e);
									}
								});
}

void PutInCache(ObjectCache &cache, const std::string &key, const shared_ptr<OpenedBackup> &backup) {
	// A summary the entry still holds reserved is weighed in first, so the cache's reservation counts it, and
	// given back after (review: an entry put by a later statement, an attached one with the setting turned
	// back on, was charged twice).
	const bool holds = backup->HoldsReservations();
	if (holds) {
		backup->Reweigh();
	}
	cache.Put(key, backup);
	if (holds) {
		backup->ReleaseReservations();
	}
}

uint64_t RecoveredBackup::MemoryBytes() const {
	uint64_t bytes = sizeof(*this) + pages.pages.size() * (PAGE_SIZE + 64) + (versions ? versions->IndexBytes() : 0) +
					 pages.allocated.size() * 32 + pages.owner.size() * 40 + pages.laid_out_at.size() * 48 +
					 pages.rowless.size() * 32 + pages.laid_out.size() * 24 + units.size() * 32 +
					 (row_count_base.size() + rows_logged.size()) * 48;
	for (const auto &f : pages.formatted) {
		bytes += 64 + f.second.capacity() * sizeof(PagePointer);
	}
	if (tables) {
		// As the entry's estimate counts the copies' (Reweigh), and a table's description in the model.
		bytes += (tables->allocation_units.size() + tables->rowsets.size() + tables->objects.size() +
				  tables->columns.size() + tables->rscols.size()) *
				 256;
	}
	if (model) {
		bytes += (model->tables.size() + model->indexed_views.size()) * 4096;
	}
	if (rows) {
		bytes += rows->units.size() * 160 + rows->defining.size() * 96 + rows->guarded.size() * 160;
	}
	for (const auto &u : unrecoverable) {
		bytes += 64 + u.second.capacity();
	}
	for (const auto &u : guarded) {
		bytes += 64 + u.second.capacity();
	}
	return bytes + untouched.size() * 32;
}

bool KeepsFromRecovery(const RecoveredBackup &s, uint64_t unit) {
	if (s.guarded.count(unit)) {
		return !s.untouched.count(unit);
	}
	return !s.units.count(unit);
}

uint64_t RecoveredTable::MemoryBytes() const {
	uint64_t bytes = sizeof(*this) + pages.pages.size() * (PAGE_SIZE + 64) + (spilled ? spilled->IndexBytes() : 0) +
					 row_delta.size() * 48;
	for (const auto &f : pages.formatted) {
		bytes += 64 + f.second.capacity() * sizeof(PagePointer);
	}
	for (const auto &u : unrecoverable) {
		bytes += 64 + u.second.size();
	}
	return bytes;
}

//! Spec 090 D11 step 1.5b: what a page's state under recovery holds on the heap at most (its records as strings, its
//! header: about 1.5 pages measured on long_tail, up to 3 for short rows: review).
static constexpr uint64_t PAGE_STATE_BYTES = 24ull << 10;
//! Spec 090 PR 4c (D9 as amended): a PAGE-compressed unit's page holds its records in ROW form, about twice the PAGE
//! form on E26's p_c (a dictionary symbol for a long value expands more): its state taken at twice the estimate.
static constexpr uint64_t PAGED_PAGE_STATE_BYTES = 2 * PAGE_STATE_BYTES;

//! What RecoverRows gives: the state (its `pages` empty) and the pages it recovered, rendered, in DuckDB's memory.
struct RecoveredRows {
	RecoveredState state;
	std::shared_ptr<SpilledPages> pages;
};

namespace {

//! Spec 090 C3: a table's redo over a remote backup met its pages' copies one at a time, a request each, one after
//! another (measured at 100 ms each way: 85 requests, 19 of a read's 21 s). Their extents are fetched ahead of it side
//! by side (FetchAhead: DuckDB's ASYNC pool, into its external file cache), a window at a time: a second
//! cursor over the same records, which the file cache then holds, runs before redo's and notes the pages they name.
//! By page (a spill), redo gives each bucket's pages itself. The pages are `units`' alone: the catalog base
//! tables' records the cursor reads beside them (RecoveryPlan::defining) are judged by what they hold
//! (NoteDefining), no page of theirs read. What fails here is dropped, one that is no damage or I/O logged
//! (ReportWarmUpErrors): redo meets it again, in its own words.
class RedoReadAhead {
public:
	RedoReadAhead(ClientContext &context, const PageStore &store, const TailBounds &bounds,
				  const std::vector<uint64_t> &units, const std::string &name)
		: context_(context), name_(name), store_(store), last_(bounds.last), units_(units), window_(context) {}

	void Follow(std::unique_ptr<ChainRecordCursor> cursor) {
		cursor_ = std::move(cursor);
	}
	//! Before redo reads its next record.
	void Next() {
		if (cursor_ && given_++ == seen_) {
			Window();
		}
	}
	//! A bucket's pages, in the file's order, before its redo: none where they lie in more of the file than the cache
	//! can be counted on to keep until redo, which meets them in the log's order, comes to them.
	void Read(std::vector<PagePointer> pages) {
		std::sort(pages.begin(), pages.end(), [](const PagePointer &a, const PagePointer &b) {
			return a.file != b.file ? a.file < b.file : a.page < b.page;
		});
		size_t stretches = 0;
		for (size_t i = 0; i < pages.size(); i++) {
			stretches += i == 0 || window_.StretchOf(pages[i].file, pages[i].page) !=
									   window_.StretchOf(pages[i - 1].file, pages[i - 1].page)
							 ? 1
							 : 0;
		}
		if (pages.empty() || stretches > window_.most_at_once) {
			return;
		}
		try {
			const uint64_t extents = FetchAhead(context_, store_, pages, 0, &said_error_);
			if (extents > 0 && !said_) {
				said_ = true;
				DUCKDB_LOG_DEBUG(
					context_, "mssql_backup: %s recovered with its pages read ahead, extents in the first window: %llu",
					name_, static_cast<unsigned long long>(extents));
			}
		} catch (...) {	 // dropped: redo reads them itself, and asks whether it was interrupted
			ReportWarmUpErrors({std::current_exception()}, &said_error_);
		}
	}

private:
	// The records after those redo was given, until the pages they name first fill a window, or the log they lie in
	// does (a table changed over and over on few pages: its log is not to leave the cache before redo reads it).
	void Window() {
		const uint64_t log_stretch =
			std::max<uint64_t>(1, window_.stretch_pages * static_cast<uint64_t>(PAGE_SIZE) / 512);
		size_t log_stretches = 0;
		uint64_t last_log = UINT64_MAX;
		std::vector<PagePointer> pages;
		std::unordered_set<uint64_t> stretches;
		try {
			LogRecord r;
			for (uint64_t n = 1; stretches.size() < window_.stretches && log_stretches <= window_.stretches; n++) {
				if ((n % 1024 == 0 && context_.IsInterrupted()) || !cursor_->Next(r) ||
					(!last_.IsZero() && last_ <= r.lsn)) {
					cursor_.reset();
					break;
				}
				seen_++;
				// A log block's number is its offset in the VLF, in sectors.
				const uint64_t log = (static_cast<uint64_t>(r.lsn.vlf) << 32) | (r.lsn.block / log_stretch);
				log_stretches += log != last_log ? 1 : 0;
				last_log = log;
				if ((r.page == 0 && r.file == 0) ||
					!std::binary_search(units_.begin(), units_.end(), r.allocation_unit)) {
					continue;
				}
				const uint64_t key = RecoveredPages::Key(r.file, r.page);
				if (key != last_page_ && named_.insert(key).second) {
					stretches.insert(window_.StretchOf(r.file, r.page));
					pages.push_back(PagePointer{r.page, r.file});
				}
				last_page_ = key;
			}
		} catch (...) {
			ReportWarmUpErrors({std::current_exception()}, &said_error_);
			cursor_.reset();
		}
		Read(std::move(pages));
	}

	ClientContext &context_;
	const std::string &name_;  // what is recovered, for the log
	bool said_ = false;
	std::atomic<bool> said_error_{false};  // one WARNING for all the windows and buckets
	const PageStore &store_;
	const Lsn last_;
	const std::vector<uint64_t> &units_;  // sorted
	const ReadAheadWindow window_;
	std::unique_ptr<ChainRecordCursor> cursor_;
	uint64_t given_ = 0;  // the records redo asked for, and those the cursor read
	uint64_t seen_ = 0;
	uint64_t last_page_ = 0;
	std::unordered_set<uint64_t> named_;
};

}  // namespace

//! The rows of units `key` (sorted), a table's or the version store's, recovered by `plan` over the copies `store`
//! holds and the allocation of pass 1 (`stage`). `memory` holds what it has on the heap beside `beside`.
static RecoveredRows RecoverRows(ClientContext &context, const RecoveryInput &input, const PageStore &store,
								 const RecoveryPlan &plan, const std::vector<uint64_t> &key,
								 const RecoveredPages &stage, const std::unordered_map<uint64_t, Lsn> *row_count_base,
								 const std::string &name, ReservedBytes &memory, uint64_t beside, bool strict_layout) {
	std::vector<uint64_t> read = key;
	for (const auto &d : plan.defining) {
		read.push_back(d.first);
	}
	const PageFetch fetch = [&store](uint16_t file, uint32_t page, Page &page_out, bool whatever_allocated) {
		return whatever_allocated ? store.FetchAsCopied(file, page, page_out)
								  : store.FetchForRedo(file, page, page_out);
	};
	RecoveryContext ctx;
	ctx.map = input.map;
	ctx.allocated = &stage.allocated;
	ctx.row_count_base = row_count_base;  // spec 090 (row counts): the rows counted after it
	// Step 1.5b: the path by the table's size (owner, 2026-12-07; measured). The pages the tail changed (the
	// summary's estimate, by unit), their states at PAGE_STATE_BYTES each: within an eighth of the memory limit, redo
	// in log order on the heap -- no copy of the records, nothing evicted --; past it, the records redo needs kept by
	// page in DuckDB's buffer-managed memory and the pages redone one at a time (a hot table's records touch its pages
	// at random: an LRU of their states thrashed), the heap holding the pages undo may reach.
	// The instance's: the spilled pages go with the table into the entry (out->spilled), which outlives the statement
	// and its connection (mssql_reserved_bytes.hpp).
	BufferManager &buffers = BufferManager::GetBufferManager(*context.db);
	uint64_t changed = 0;
	uint64_t changed_bytes = 0;	 // their states' estimate: a PAGE unit's at PAGED_PAGE_STATE_BYTES
	for (uint64_t u : key) {
		const uint64_t pages = input.ChangedPages(u);  // estimated (PageSketch), each file's summed
		changed += pages;
		changed_bytes += pages * (plan.units.at(u).paged ? PAGED_PAGE_STATE_BYTES : PAGE_STATE_BYTES);
	}
	// MSSQL_TEST_BACKUP_BY_PAGE=1 (test-only): by page for every table, so the suites run through it too (read once
	// per process).
	static const bool forced = [] {
		const char *v = std::getenv("MSSQL_TEST_BACKUP_BY_PAGE");
		return v && std::string(v) == "1";
	}();
	// Past an eighth of the operator budget (spec 099 D9, the external hash join's analogue).
	const uint64_t budget = mssql::OperatorBudget(context);
	std::unique_ptr<RecoverySpill> spill;
	if (forced || changed_bytes > std::max<uint64_t>(16ull << 20, budget / 8)) {
		// Its buckets as many as keep one bucket's pages' states within budget: a page's records are streamed, so a
		// page changed ten million times costs its state alone (review).
		spill.reset(new RecoverySpill(buffers, budget, changed_bytes));
		ctx.spill = spill.get();
		DUCKDB_LOG_DEBUG(context, "mssql_backup: %s recovered by page (%llu changed pages, %llu buckets)", name,
						 static_cast<unsigned long long>(changed), static_cast<unsigned long long>(spill->Buckets()));
	}
	// Spec 090 C3: the copies redo reads, fetched ahead side by side where they are remote. Not a container's under
	// strict_layout, whose blocks its chain's walk finds as it decodes (PageIndex::PrefetchExtent).
	std::unique_ptr<RedoReadAhead> ahead;
	uint64_t reading = beside + ChainRecordCursor::MemoryBound(false);	// its sources' blocks, before it reads
	if (changed > 1 && !strict_layout && StatementReadsAheadPay()) {
		ahead.reset(new RedoReadAhead(context, store, input.bounds, key, name));
		if (spill) {
			ctx.read_ahead = [&ahead](std::vector<PagePointer> &&pages) { ahead->Read(std::move(pages)); };
		} else {
			reading += ChainRecordCursor::MemoryBound(false) + changed * 40;  // its cursor's blocks, the pages named
		}
	}
	memory.Hold(reading);
	if (ahead && !spill) {
		ahead->Follow(input.Cursor(read, false));
	}
	const auto cursor = input.Cursor(read, false);
	const LogRecordSource next = [&cursor, &ahead](LogRecord &r) {
		if (ahead) {
			ahead->Next();
		}
		return cursor->Next(r);
	};
	auto grow = [&context, &memory, reading](uint64_t bytes) {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		memory.Hold(reading + bytes);
	};
	RecoveredRows out;
	out.state = RecoverRecords(next, fetch, input.bounds, plan, grow, &ctx);
	// The recovered pages, rendered, in DuckDB's buffer-managed memory: handed there by RecoverRecords by page, else
	// rendered from its heap here, each state given back as it goes (a page that did not fit made its unit
	// unrecoverable: none of its pages kept).
	if (spill) {
		out.pages = spill->Pages();
		return out;
	}
	out.pages = std::make_shared<SpilledPages>(buffers);
	std::vector<uint8_t> rendered;
	for (auto it = out.state.pages.begin(); it != out.state.pages.end(); it = out.state.pages.erase(it)) {
		if (it->second.Render(rendered)) {
			out.pages->Put(it->first, rendered.data(), rendered.size());
		}
	}
	out.pages->Seal();
	return out;
}

std::shared_ptr<const RecoveredTable> OpenedBackup::RecoveredTableOf(
	ClientContext &context, const std::shared_ptr<const RecoveredBackup> &stage, const CatalogTable &t, bool *built,
	bool pages) const {
	if (built) {
		*built = false;
	}
	std::vector<uint64_t> key;
	for (const auto &u : t.units) {
		if (stage->rows && stage->rows->units.count(u.unit.auid)) {
			key.push_back(u.unit.auid);
		}
	}
	std::sort(key.begin(), key.end());
	key.erase(std::unique(key.begin(), key.end()), key.end());
	if (key.empty()) {
		return nullptr;	 // recovery plans none of its units: read as copied
	}
	const std::vector<uint64_t> base = BaseUnitsOf(t);
	for (uint64_t u : base) {
		if (stage->guarded.count(u) && KeepsFromRecovery(*stage, u)) {
			// A unit guarded and changed by the tail: the table is read as copied whatever its other units' recovery
			// would say (BindCoverage), so none of them is recovered (spec 090 PR 4: a clustered columnstore whose
			// delete bitmap, of no layout its catalog describes, the tail changed).
			return nullptr;
		}
	}
	const std::string path = headers_->Path(headers_->families.front()->file);
	const std::string what = "backup file \"" + path + "\": the recovery of " + t.schema_name + "." + t.name;
	std::unique_lock<std::mutex> guard(recovery_lock_);
	while (tables_building_.count(key)) {
		recovery_built_.wait_for(guard, std::chrono::milliseconds(100));
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
	}
	auto live = live_tables_.find(key);
	if (live != live_tables_.end()) {
		if (auto table = live->second.lock()) {
			return table;  // a statement holds it, its pages with it
		}
		live_tables_.erase(live);
	}
	auto found = recovered_tables_.find(key);
	const bool known = found != recovered_tables_.end();  // read under recovery_lock_ (review of step 1.5b: a race)
	bool copied = known && found->second->unrecoverable.size() == key.size();
	for (size_t i = 0; known && !copied && i < base.size(); i++) {
		// BindCoverage's rule: a base unit given up -- by the table's recovery or the stage's --, guarded and changed
		// by the tail, or not planned (KeepsFromRecovery) makes the table read as copied; with its verdict known
		// nothing else is asked of it.
		const uint64_t u = base[i];
		copied = found->second->unrecoverable.count(u) || stage->unrecoverable.count(u) || KeepsFromRecovery(*stage, u);
	}
	if (known && (!pages || copied)) {
		// The verdict alone: a listing's status, or a table read as copied -- one of its base units recovery could not
		// make exact (D7) or does not cover (BindCoverage), or none of its units -- whose pages no scan asks for
		// (review of #743: a table with one unit given up of several, or one guarded, was recovered again at every
		// bind).
		return found->second;
	}
	// Made before the build is marked: nothing may throw between the mark and the try that clears it.
	std::unique_ptr<ReservedBytes> memory(new ReservedBytes(BufferManager::GetBufferManager(*context.db), what));
	auto out = std::make_shared<RecoveredTable>();
	out->stage = stage;
	std::shared_ptr<const RecoveredTable> found_verdict;  // what the entry keeps of it
	tables_building_.insert(key);
	guard.unlock();
	try {
		try {
			// Spec 090 C2a: a log version's, its path's files (D12, one record stream).
			const RecoveryInput input = RecoveryInputOf(context);
			const PageStore &store = *pages_->store;
			RecoveryPlan plan;
			for (uint64_t u : key) {
				plan.units[u] = stage->rows->units.at(u);
			}
			plan.defining = stage->rows->defining;
			RecoveredRows rows = RecoverRows(context, input, store, plan, key, stage->pages, &stage->row_count_base,
											 t.schema_name + "." + t.name, *memory, 0, StrictLayout());
			RecoveredState &state = rows.state;
			std::shared_ptr<SpilledPages> spilled = std::move(rows.pages);
			out->spilled = spilled;
			out->pages.source = std::move(spilled);
			for (auto &f : state.formatted) {
				if (std::binary_search(key.begin(), key.end(), f.first)) {
					out->pages.formatted[f.first] = std::move(f.second);
				}
			}
			if (IsLogVersion()) {
				// Spec 090 C2a: its units' pages its log backups carry, laid out with no record (as the stage's): a
				// table's own list is asked before the stage's (RecoveredPages::Formatted), so it holds them too.
				std::lock_guard<std::mutex> chain(chain_lock_);
				for (uint64_t u : key) {
					auto e = chain_extents_.find(u);
					if (e != chain_extents_.end()) {
						auto &to = out->pages.formatted[u];
						to.insert(to.end(), e->second.begin(), e->second.end());
					}
					auto unsafe = chain_unsafe_.find(u);
					if (unsafe != chain_unsafe_.end()) {
						out->unrecoverable.emplace(u, stage->rows->units.at(u).table + ": " + unsafe->second);
					}
				}
			}
			for (auto &u : state.unrecoverable) {
				if (std::binary_search(key.begin(), key.end(), u.first)) {
					out->unrecoverable.emplace(u.first, std::move(u.second));  // another table's verdict is its own
				}
			}
			out->pages.base = &stage->pages;
			out->redone = state.redone;
			out->undone = state.undone;
			out->open_transactions = state.open_transactions;
			for (const auto &d : state.row_delta) {
				if (std::binary_search(key.begin(), key.end(), d.first)) {
					out->row_delta.emplace(d.first, d.second);
				}
			}
			DUCKDB_LOG_DEBUG(context,
							 "mssql_backup: %s.%s recovered (%llu records redone, %llu undone, %llu units given up)",
							 t.schema_name, t.name, static_cast<unsigned long long>(state.redone),
							 static_cast<unsigned long long>(state.undone),
							 static_cast<unsigned long long>(out->unrecoverable.size()));
			out->store.reset(new PageStore(pages_->index, *pages_->allocation, &out->pages));
			out->store->UseUndone(stage->undone_transactions.get());
		} catch (FileChangedError &e) {
			throw FileChangedError(what + ": " + WithoutPrefix(e));
		} catch (FormatError &e) {
			// A page with no copy of its own, or one that does not verify, is not kept (the next statement tries
			// again). Anything else is this table's alone: its verdict, unrecoverable with why, kept -- the listing,
			// the ATTACH and the other tables go on (D7; review).
			if (dynamic_cast<PendingPageError *>(&e) || dynamic_cast<ZeroCopyError *>(&e)) {
				throw;
			}
			const std::string why = what + ": " + WithoutPrefix(e);
			out->pages = RecoveredPages();
			out->spilled.reset();
			out->pages.base = &stage->pages;
			out->unrecoverable.clear();
			for (uint64_t u : key) {
				out->unrecoverable.emplace(u, why);
			}
			out->store.reset(new PageStore(pages_->index, *pages_->allocation, &out->pages));
			out->store->UseUndone(stage->undone_transactions.get());
		}
		// The table's heap reserved while it lives (its own: let go with it, step 1.5b); its verdict kept with the
		// entry, in the verdicts' one reservation, at their exact sum.
		memory->Hold(out->MemoryBytes());
		out->memory = std::move(memory);
		auto verdict = std::make_shared<RecoveredTable>();
		verdict->stage = stage;
		verdict->unrecoverable = out->unrecoverable;
		verdict->row_delta = out->row_delta;
		verdict->redone = out->redone;
		verdict->undone = out->undone;
		verdict->open_transactions = out->open_transactions;
		std::lock_guard<std::mutex> m(tables_memory_lock_);
		if (!tables_memory_) {
			tables_memory_.reset(new ReservedBytes(BufferManager::GetBufferManager(*context.db),
												   "backup file \"" + path + "\": its recovered tables"));
		}
		if (!known) {
			tables_memory_->Hold(tables_bytes_ + verdict->MemoryBytes());
			tables_bytes_ += verdict->MemoryBytes();
		}
		found_verdict = std::move(verdict);
	} catch (...) {
		guard.lock();
		tables_building_.erase(key);
		recovery_built_.notify_all();
		throw;
	}
	guard.lock();
	recovered_tables_[key] = std::move(found_verdict);
	live_tables_[key] = out;
	tables_building_.erase(key);
	recovery_built_.notify_all();
	if (built) {
		*built = true;
	}
	return out;
}

std::shared_ptr<const RecoveredBackup> OpenedBackup::Recovered(ClientContext &context, const CatalogModel &model,
															   bool *built) const {
	if (built) {
		*built = false;
	}
	// Spec 101 part 5: the DEKs of every log its recovered state is made of, asked before its lock and before a kept
	// state is served (087 D4; spec 090 C2b: a stage reaches only a caller holding every key of its path).
	RequirePathLogKeys(context);
	std::unique_lock<std::mutex> guard(recovery_lock_);
	while (recovery_building_) {
		// Another statement recovers it: wait for it in slices, so an interrupt still ends this one.
		recovery_built_.wait_for(guard, std::chrono::milliseconds(100));
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
	}
	if (recovered_) {
		return recovered_;
	}
	if (!recovery_error_.empty()) {
		throw FormatError(recovery_error_);
	}
	const auto &set = headers_->Set();
	const auto &family = *headers_->families.front();
	const std::string path = headers_->Path(family.file);
	if (set.kind == BackupKind::Log && !IsLogVersion()) {
		recovery_error_ = "backup file \"" + path + "\": restore mode recovers a data backup's own tail; a log " +
						  "backup alone is not a state of the database (a log version's path is: spec 090 D12)";
		throw FormatError(recovery_error_);
	}
	if (!pages_ || !tables_) {
		throw InternalException("backup: recovery asked of an entry with no pages (EnsureTables)");
	}
	// Made before the build is marked: nothing may throw between the mark and the try that clears it.
	std::unique_ptr<ReservedBytes> memory(
		new ReservedBytes(BufferManager::GetBufferManager(*context.db), "backup file \"" + path + "\": its recovery"));
	auto out = std::make_shared<RecoveredBackup>();
	std::shared_ptr<const SpilledBytes> redo_stage;	 // spec 090 C2b: a log version's, kept with `out`
	recovery_building_ = true;
	guard.unlock();
	try {
		try {
			// Spec 090 PR 2 (D10), D11: pass 1 recovers the catalog's base tables and the allocation (the IAM pages'
			// bits, the PFS bytes) -- their records alone, read again through the tail's log map --; the final catalog
			// is read over them. A table's rows are recovered alone, when a statement binds it (RecoveredTableOf).
			// Spec 090 C2a: a log version's, its path's files (D12, one record stream).
			const RecoveryInput input = RecoveryInputOf(context);  // each tail read once, whole, with its summary
			const LogMap &map = *input.map;
			memory->Hold(LOG_CURSOR_BYTES);
			const PageStore &store = *pages_->store;
			const TailBounds &bounds = input.bounds;
			uint64_t held = 0;	// what is held beside the state as it grows
			auto grow = [&context, &memory, &held](uint64_t bytes) {
				if (context.IsInterrupted()) {
					throw InterruptException();
				}
				memory->Hold(LOG_CURSOR_BYTES + held + bytes);
			};
			// Each page's state given back as it is rendered; while it runs both forms are reserved for (the state as
			// it was, the rendered pages as they will be), the estimate taken back to the result's after it.
			auto render = [&memory, &held](RecoveredState &state, RecoveredPages &into) {
				memory->Hold(LOG_CURSOR_BYTES + held + state.MemoryBytes() + state.pages.size() * (PAGE_SIZE + 64));
				std::vector<uint8_t> rendered;
				// A page that does not fit was made unrecoverable by RecoverTail.
				for (auto it = state.pages.begin(); it != state.pages.end(); it = state.pages.erase(it)) {
					if (it->second.Render(rendered)) {
						into.pages[it->first] = rendered;
					}
				}
				for (auto &f : state.formatted) {
					auto &to = into.formatted[f.first];
					to.insert(to.end(), f.second.begin(), f.second.end());
				}
				for (const auto &o : state.owner) {
					into.owner[o.first] = o.second;
				}
				for (const auto &o : state.laid_out_at) {
					into.laid_out_at[o.first] = o.second;
				}
				into.laid_out.insert(state.laid_out_iam.begin(), state.laid_out_iam.end());
				into.rowless.insert(state.rowless.begin(), state.rowless.end());
				into.allocated = std::move(state.allocated);
				// Given back once merged: pass 1's state outlives the render for its unrecoverable units only, and
				// `held` counts the merged copies (review of PR 2: a bulk load's FORMAT_PAGEs, tens of MB,
				// unaccounted).
				decltype(state.formatted)().swap(state.formatted);
				decltype(state.owner)().swap(state.owner);
				decltype(state.laid_out_at)().swap(state.laid_out_at);
				decltype(state.laid_out_iam)().swap(state.laid_out_iam);
				decltype(state.rowless)().swap(state.rowless);
				decltype(state.allocated)().swap(state.allocated);
			};
			// Pass 1: the catalog and the allocation, over the copies.
			RecoveryPlan catalog_plan = PlanCatalogRecovery(model);
			std::vector<uint64_t> catalog_units;
			for (const auto &u : catalog_plan.units) {
				if (u.first != BOOT_PAGE_UNIT) {  // its records come among the allocation records (IsBootPageRecord)
					catalog_units.push_back(u.first);
				}
			}
			for (const auto &g : catalog_plan.guarded) {
				catalog_units.push_back(g.first);  // not recovered, but whether the tail changed its rows is told
			}
			held = ChainRecordCursor::MemoryBound(true);  // its sources' blocks, before it reads, beside the state
			memory->Hold(LOG_CURSOR_BYTES + held);
			const PageFetch fetch = [&store](uint16_t file, uint32_t page, Page &out, bool whatever_allocated) {
				return whatever_allocated ? store.FetchAsCopied(file, page, out) : store.FetchForRedo(file, page, out);
			};
			std::unique_ptr<RecoveryRun> run(new RecoveryRun(fetch, catalog_plan, grow, map));
			// Spec 090 C2b (D12): a log version's pass 1 goes on from the nearest redo stage kept on its path below it
			// -- a version's after its records, before its undo --, reading only the log backups after that version;
			// with none it can resume from, from its base along its whole path.
			const std::vector<const OpenedBackup *> chain = PathOf(this);
			size_t covered = 0;	 // the path's files the stage resumed from has read
			if (IsLogVersion()) {
				// The pages the log backups after a stage carry -- every page of every extent their data sections
				// map, a zero unit's too (review of #820: a page there with no copy is one the whole path's run has no
				// base for) --: a stage holding state of one is not resumed from (Load). Grown as the search goes down
				// the path, each file's pages added once.
				std::unordered_set<uint64_t> carried;
				size_t carried_from = chain.size();		  // the files whose pages `carried` holds: [carried_from, size)
				const uint64_t CARRIED_ENTRY_BYTES = 48;  // a node of the set and its bucket
				uint64_t carried_held = 0;	// the set's bytes in `held` while the search runs (Load's Grow counts them)
				// Nor is one from before a data file was added under the id of an earlier file (spec 101 E16): its run
				// read that file's pages, this version's does not, and a unit given up over them would stay so.
				const size_t reused_at = ReusedFileIdAt(chain);
				for (size_t i = chain.size() - 1; i-- > std::max<size_t>(1, reused_at);) {
					const auto below = chain[i]->RedoStage();
					if (!below) {
						continue;
					}
					const std::string below_path = chain[i]->headers_->Path(chain[i]->headers_->families.front()->file);
					bool loaded = false;
					bool carried_whole = true;
					try {
						// Inside the fallback (review of #820): a set that cannot be built or reserved for passes the
						// stage over, as any stage that cannot be read -- and every stage below it, whose set holds
						// more.
						carried_whole = false;
						for (; carried_from > i + 1; carried_from--) {
							ForEachMappedPage(chain[carried_from - 1]->pages_->index,
											  [&carried](uint16_t file, uint32_t page) {
												  carried.insert(RecoveredState::PageKey(file, page));
											  });
						}
						held = held - carried_held + carried.size() * CARRIED_ENTRY_BYTES;
						carried_held = carried.size() * CARRIED_ENTRY_BYTES;
						memory->Hold(LOG_CURSOR_BYTES + held);
						carried_whole = true;  // built and reserved
						SpilledBytes::Reader reader(*below);
						loaded = run->Load([&reader](uint8_t *out, size_t size) { reader.Read(out, size); },
										   [&carried](uint64_t key) { return carried.count(key) != 0; });
					} catch (FormatError &e) {
						// A stage that does not read is passed over, never this version's error: the path reads it.
						DUCKDB_LOG_DEBUG(context, "mssql_backup: the redo stage of \"%s\" is not read: %s", below_path,
										 e.what());
					} catch (OutOfMemoryException &e) {
						// Nor is one whose evicted blocks cannot be pinned again, or read back from temp_directory
						// (review of C2b): as a stage Save could not keep.
						DUCKDB_LOG_DEBUG(context, "mssql_backup: the redo stage of \"%s\" is not read: %s", below_path,
										 e.what());
					} catch (IOException &e) {
						DUCKDB_LOG_DEBUG(context, "mssql_backup: the redo stage of \"%s\" is not read: %s", below_path,
										 e.what());
					} catch (std::bad_alloc &e) {
						DUCKDB_LOG_DEBUG(context, "mssql_backup: the redo stage of \"%s\" is not read: %s", below_path,
										 e.what());
					}
					if (!loaded) {
						run.reset(new RecoveryRun(fetch, catalog_plan, grow, map));
						if (!carried_whole) {
							break;	// its set not built whole: no stage below is checked against it; the whole path
						}
						continue;
					}
					covered = i + 1;
					DUCKDB_LOG_DEBUG(context,
									 "mssql_backup: \"%s\" recovered over the redo stage of \"%s\" (%llu of its path's "
									 "%llu backups read)",
									 path, below_path, static_cast<unsigned long long>(chain.size() - covered),
									 static_cast<unsigned long long>(chain.size()));
					break;
				}
				// The search's carried set is let go at the block's end: out of `held`, its bytes no longer asked for
				// by the next Grow (review of #820; a Hold here would drop the loaded state's reservation too).
				held -= carried_held;
				if (covered == 0) {
					DUCKDB_LOG_DEBUG(context,
									 "mssql_backup: \"%s\" recovered from its base (its path's %llu backups read)",
									 path, static_cast<unsigned long long>(chain.size()));
				}
			}
			{
				const auto catalog_cursor = input.Cursor(catalog_units, true, covered);
				const LogRecordSource catalog_next = [&catalog_cursor](LogRecord &r) {
					return catalog_cursor->Next(r);
				};
				run->Redo(catalog_next, bounds);
			}
			if (IsLogVersion()) {
				// Its own redo stage, for the next version on its path: in the buffer manager's blocks, which it may
				// evict to temp_directory (owner, 2026-12-19), not on the heap. One that cannot be kept (no memory, no
				// room in temp_directory) is not: the version recovers all the same, the next from further down.
				try {
					auto stage = std::make_shared<SpilledBytes>(BufferManager::GetBufferManager(*context.db));
					run->Save([&stage](const uint8_t *bytes, size_t size) { stage->Append(bytes, size); });
					stage->Seal();
					redo_stage = std::move(stage);
				} catch (OutOfMemoryException &e) {
					DUCKDB_LOG_DEBUG(context, "mssql_backup: \"%s\": its redo stage is not kept: %s", path, e.what());
				} catch (IOException &e) {
					DUCKDB_LOG_DEBUG(context, "mssql_backup: \"%s\": its redo stage is not kept: %s", path, e.what());
				} catch (std::bad_alloc &e) {
					// The stage's writer allocates on the heap (review of #820).
					DUCKDB_LOG_DEBUG(context, "mssql_backup: \"%s\": its redo stage is not kept: %s", path, e.what());
				}
			}
			RecoveredState catalog = run->Finish(bounds);
			render(catalog, out->pages);  // pass 1's parsed pages given back as rendered
			if (IsLogVersion()) {
				// Spec 090 C2a: the pages its log backups carry, laid out with no record (097's point 1): a unit made
				// in a bulk-logged window has its IAM page laid out there, so its chain ends before them.
				std::lock_guard<std::mutex> chain(chain_lock_);
				for (const auto &u : chain_extents_) {
					auto &to = out->pages.formatted[u.first];
					to.insert(to.end(), u.second.begin(), u.second.end());
				}
			}
			// A catalog table pass 1 could not recover -- a unit of it failed, or a guarded one whose rows the tail
			// changed (one it did not change is exact as copied) -- is read as copied where the DDL guard covers it
			// (each table's recovery names the tables its changes touch); any other is refused where the final catalog
			// reads it,
			// every unit of it (its LOB and row-overflow units too).
			{
				const auto defining = PlanDefining(model);
				std::map<uint64_t, std::string> failed(catalog.unrecoverable.begin(), catalog.unrecoverable.end());
				for (const auto &g : catalog_plan.guarded) {
					if (catalog.changed_guarded.count(g.first)) {
						failed.emplace(g.first, g.second);
					}
				}
				for (const auto &t : model.tables) {
					if (t.type != "S") {
						continue;
					}
					std::string why;
					bool covered = false;
					for (const auto &u : t.units) {
						auto f = failed.find(u.unit.auid);
						if (f != failed.end()) {
							why = why.empty() ? f->second : why;
							covered = covered || defining.count(u.unit.auid);
						}
					}
					if (why.empty()) {
						continue;
					}
					for (const auto &u : t.units) {
						if (covered) {
							out->pages.as_copied.insert(u.unit.auid);
						} else {
							out->pages.unrecovered.emplace(u.unit.auid, why);
						}
					}
				}
			}
			held = out->pages.pages.size() * (PAGE_SIZE + 64) + out->pages.owner.size() * 40 +
				   out->pages.laid_out_at.size() * 48;
			memory->Hold(LOG_CURSOR_BYTES + held);
			std::map<uint64_t, std::string> versions_lost;	// the version store's units not recovered, each with why
			if (bounds.row_versions) {
				// Accelerated database recovery: the version store, before the final catalog, whose rows are resolved
				// through it as any table's. Recovered as a table's rows are, its pages in DuckDB's buffer-managed
				// memory: a long transaction's versions are as many as the rows it changed.
				const RecoveryPlan versions = PlanVersionStore(model);
				std::vector<uint64_t> key;
				for (const auto &u : versions.units) {
					if (map.units.count(u.first)) {
						key.push_back(u.first);
					}
				}
				for (const auto &g : versions.guarded) {
					if (map.units.count(g.first)) {
						versions_lost.emplace(g.first, g.second);
					}
				}
				if (!key.empty()) {
					std::sort(key.begin(), key.end());
					RecoveredRows rows =
						RecoverRows(context, input, store, versions, key, out->pages, nullptr, "the version store",
									*memory, LOG_CURSOR_BYTES + held, StrictLayout());
					for (auto &f : rows.state.formatted) {
						if (std::binary_search(key.begin(), key.end(), f.first)) {
							out->pages.formatted[f.first] = std::move(f.second);
						}
					}
					versions_lost.insert(rows.state.unrecoverable.begin(), rows.state.unrecoverable.end());
					out->versions = rows.pages;
					out->pages.source = std::move(rows.pages);
					held += out->versions->IndexBytes();
				}
				memory->Hold(LOG_CURSOR_BYTES + held);
			}
			// The final catalog, read through the recovered pages.
			PageStore over_catalog(pages_->index, *pages_->allocation, &out->pages);
			std::string undone_doubt;
			if (bounds.row_versions) {
				out->undone_transactions = bounds.undone;
				for (const FuzzySummary *summary : input.summaries) {
					undone_doubt = undone_doubt.empty() ? summary->aborted.Doubt() : undone_doubt;
					if (undone_doubt.empty() && !out->pages.as_copied.empty() &&
						!summary->aborted.Forgotten().empty()) {
						undone_doubt =
							"a system table is read as copied, its rows of aborted transactions the version cleaner "
							"finished with not told";
					}
				}
			}
			if (undone_doubt.empty() && !versions_lost.empty()) {
				undone_doubt = "the version store is not recovered: " + versions_lost.begin()->second;
			}
			over_catalog.UseUndone(out->undone_transactions.get());
			Page boot_page;
			over_catalog.ReadLive(1, 9, boot_page, "the boot page");
			const BootPage boot = ReadBootPage(boot_page);
			if (IsLogVersion()) {
				// Spec 090 C4: a log version's boot page as redone, against its own set (EnsureTables leaves it: the
				// page there is its base's).
				try {
					CheckBootAgainstSet(boot, set, &Base()->Headers().Set());
				} catch (FormatError &e) {
					// The recovery's own catch names the file.
					auto failed = catalog.unrecoverable.find(BOOT_PAGE_UNIT);
					throw FormatError("backup: " + WithoutPrefix(e) +
									  (failed == catalog.unrecoverable.end()
										   ? std::string()
										   : " (its records were not redone: " + failed->second + ")"));
				}
			}
			out->tables.reset(new BootstrapTables(ReadBootstrapTables(over_catalog, boot)));
			auto final_model = std::make_shared<CatalogModel>(BuildCatalogModel(
				over_catalog, *out->tables,
				[](const SqlVariant &v, const std::string &what) { (void)SqlVariantValue(v, what); }, CatalogScope()));
			for (const auto &t : final_model->tables) {
				// Whatever the backup, the plan is of the copies' catalog. Spec 101 E15: where a PRIMARY filegroup's
				// files are of different times a row a page split moved may be in neither copy: a base table so missed
				// is one read as copied.
				for (const auto &u : t.units) {
					if (t.type == "S" && u.index_id <= 1 && u.unit.type == 1 &&
						!catalog_plan.units.count(u.unit.auid) && !catalog_plan.guarded.count(u.unit.auid)) {
						throw FormatError(
							"backup: the catalog's " + t.name +
							" is in none of the copies recovery starts from, so its rows are not recovered");
					}
				}
			}
			out->model = final_model;
			held = out->MemoryBytes();	// the rendered pages and the final catalog, its tables and model
			memory->Hold(LOG_CURSOR_BYTES + held);
			// The rows' plan of the final catalog's tables, each recovered alone (RecoveredTableOf). A catalog unit
			// pass 1 could not recover keeps D10's floor: a change of its rows names the tables it describes
			// unrecoverable (NoteDefining), so its records are read beside each table's.
			out->rows.reset(new RecoveryPlan(PlanRecovery(*final_model)));
			RecoveryPlan &plan = *out->rows;
			for (auto it = plan.defining.begin(); it != plan.defining.end();) {
				const bool kept = catalog.unrecoverable.count(it->first) || catalog_plan.guarded.count(it->first);
				it = kept ? std::next(it) : plan.defining.erase(it);
			}
			out->unrecoverable = std::move(catalog.unrecoverable);	// an IAM's unit, a catalog table
			out->unrecoverable.insert(versions_lost.begin(), versions_lost.end());
			// Spec 090 (row counts): known only where pass 1 recovered sysrowsets -- its rcrows redone to the bases
			// noted --, not where it was given up, guarded or read as copied (review).
			const uint64_t counts_unit = catalog_plan.row_counts_unit;
			out->row_counts = counts_unit && !out->unrecoverable.count(counts_unit) &&
							  !catalog_plan.guarded.count(counts_unit) && !out->pages.as_copied.count(counts_unit) &&
							  !out->pages.unrecovered.count(counts_unit);
			if (out->row_counts) {
				out->row_count_base = std::move(catalog.row_count_base);
				out->rows_logged = std::move(catalog.rows_logged);
			}
			out->guarded = plan.guarded;
			for (auto &g : catalog_plan.guarded) {
				out->guarded.emplace(g.first, std::move(g.second));
			}
			// Spec 090 PR 4: a unit guarded for its records alone that the tail holds none of is exact as copied
			// (KeepsFromRecovery) -- while the final catalog describes its table as RESTORE does: not once pass 1 left
			// a defining unit as copied (D10's floor, `plan.defining`), whose DDL a table recovered alone would see
			// (NoteDefining) and one read as copied would not.
			if (plan.defining.empty()) {
				for (const RecoveryPlan *p : {&plan, &catalog_plan}) {
					for (uint64_t u : p->guarded_by_records) {
						if (!map.units.count(u)) {
							out->untouched.insert(u);  // no record of it in the tail
						}
					}
				}
			}
			for (const auto &u : plan.units) {
				out->units.insert(u.first);
			}
			for (const auto &u : catalog_plan.units) {
				out->units.insert(u.first);	 // the catalog's own tables, recovered by pass 1
			}
			out->redone = catalog.redone;
			out->undone = catalog.undone;
			// Spec 089 D2: W, below every transaction recovery undid -- and, for one open with no BEGIN in the tail,
			// below the tail's start. Spec 090 C2a: a log version's over its path's merged map, its LastLSN its own and
			// the tail its path's first (a transaction open with no BEGIN on the path began before that tail).
			const OpenedBackup *data_version = this;
			while (data_version->IsLogVersion()) {
				data_version = data_version->base_.get();
			}
			const Lsn tail_start = data_version->TailSource().headers_->Set().TailStart();
			out->watermark = set.last_lsn;
			for (const auto &t : map.transactions) {
				if (!t.second.Open()) {
					continue;
				}
				out->open_transactions += !t.second.begin.IsZero();
				const Lsn &first = t.second.begin.IsZero() ? tail_start : t.second.begin;
				if (first <= out->watermark) {
					out->watermark = first;
				}
			}
			out->store.reset(new PageStore(pages_->index, *pages_->allocation, &out->pages));
			out->store->UseUndone(out->undone_transactions.get());
			const std::string unresolved = over_catalog.Unresolved().empty() ? undone_doubt : over_catalog.Unresolved();
			if (!unresolved.empty()) {
				out->store->NoteUnresolved(unresolved);
			}
		} catch (FileChangedError &e) {
			throw FileChangedError("backup file \"" + path + "\": its log tail: " + WithoutPrefix(e));
		} catch (FormatError &e) {
			// The tail and the copies do not change while the files do not: kept, not read again. A page with no copy
			// of its own, or one that does not verify or decrypt, is not kept (as Columnstore() keeps none):
			// RecoverTail's CopyOf takes them as pages with no base, so one reaching here is thrown as it is, the next
			// statement trying again.
			// A page of a file the backup leaves out is kept: the next statement would meet it again.
			if ((dynamic_cast<PendingPageError *>(&e) && !dynamic_cast<LeftOutPageError *>(&e)) ||
				dynamic_cast<ZeroCopyError *>(&e)) {
				throw;
			}
			const std::string why = "backup file \"" + path + "\": its recovery: " + WithoutPrefix(e);
			guard.lock();
			recovery_error_ = why;
			guard.unlock();
			throw FormatError(why);
		}
		memory->Hold(out->MemoryBytes());  // the cursor gone
	} catch (...) {
		guard.lock();
		recovery_building_ = false;
		recovery_built_.notify_all();
		throw;
	}
	guard.lock();
	recovered_ = out;
	redo_stage_ = std::move(redo_stage);
	recovery_memory_ = std::move(memory);
	recovery_building_ = false;
	recovery_built_.notify_all();
	if (built) {
		*built = true;
	}
	return recovered_;
}

void OpenedBackup::ReleaseReservations() const {
	std::unique_ptr<ReservedBytes> tail;
	std::unique_ptr<ReservedBytes> columnstore;
	std::unique_ptr<ReservedBytes> recovered_columnstore;
	std::unique_ptr<ReservedBytes> in_memory;
	std::unique_ptr<ReservedBytes> recovery;
	std::unique_ptr<ReservedBytes> tables;
	std::unique_ptr<ReservedBytes> chain;
	{
		std::lock_guard<std::mutex> guard(fuzzy_lock_);
		tail = std::move(fuzzy_memory_);
	}
	{
		std::lock_guard<std::mutex> guard(chain_lock_);
		chain = std::move(chain_memory_);
	}
	{
		std::lock_guard<std::mutex> guard(columnstore_.lock);
		columnstore = std::move(columnstore_.memory);
	}
	{
		std::lock_guard<std::mutex> guard(recovered_columnstore_.lock);
		recovered_columnstore = std::move(recovered_columnstore_.memory);
	}
	{
		std::lock_guard<std::mutex> guard(in_memory_.lock);
		in_memory = std::move(in_memory_.memory);
	}
	{
		std::lock_guard<std::mutex> guard(recovery_lock_);
		recovery = std::move(recovery_memory_);
	}
	{
		std::lock_guard<std::mutex> guard(tables_memory_lock_);
		tables = std::move(tables_memory_);
		tables_bytes_ = 0;
	}
	// Given back outside the locks (FreeReservedMemory only adjusts a counter).
}

const FuzzySummary &StatementTail(ClientContext &context, const OpenedForStatement &opened) {
	bool built = false;
	const FuzzySummary &tail = opened.backup->Fuzzy(context, &built);
	if (built && !opened.cache_key.empty()) {
		// The cache's reservation counts the summary from here (PutInCache): not held twice. Not cached, the
		// entry keeps its own for its life (review of #591: it was charged to nothing).
		PutInCache(ObjectCache::GetObjectCache(context), opened.cache_key, opened.backup);
	}
	return tail;
}

std::shared_ptr<const columnstore::ColumnstoreMetadata> StatementColumnstore(ClientContext &context,
																			 const OpenedForStatement &opened,
																			 const RecoveredBackup *stage) {
	bool built = false;
	auto metadata = opened.backup->Columnstore(context, &built, stage);
	if (built && !opened.cache_key.empty()) {
		// As the tail's summary: the cache's reservation counts it from here, not held twice.
		PutInCache(ObjectCache::GetObjectCache(context), opened.cache_key, opened.backup);
	}
	return metadata;
}

std::shared_ptr<const InMemoryTables> StatementInMemory(ClientContext &context, const OpenedForStatement &opened) {
	bool built = false;
	auto tables = opened.backup->InMemory(context, &built);
	if (built && !opened.cache_key.empty()) {
		PutInCache(ObjectCache::GetObjectCache(context), opened.cache_key, opened.backup);
	}
	return tables;
}

std::string InMemoryUnread(ClientContext &context, const OpenedForStatement &opened) {
	try {
		opened.backup->RequirePathLogKeys(context);
		opened.backup->RequireCheckpointKeys(context);
	} catch (FileChangedError &) {
		throw;
	} catch (HeldKeyMovedError &) {
		throw;
	} catch (FormatError &e) {
		return "its rows are not read: " + WithoutPrefix(e);
	} catch (std::exception &e) {
		// A key no secret holds, one that does not unwrap, a secrets service that refuses or is down: these tables'
		// alone.
		const ErrorData error(e);
		if (error.Type() != ExceptionType::INVALID_INPUT && error.Type() != ExceptionType::PERMISSION &&
			error.Type() != ExceptionType::IO && error.Type() != ExceptionType::HTTP) {
			throw;
		}
		return "its rows are encrypted under TDE: " + error.RawMessage();
	}
	return std::string();
}

std::shared_ptr<const RecoveredBackup> StatementRecovered(ClientContext &context, const OpenedForStatement &opened,
														  const CatalogModel &model) {
	bool built = false;
	auto recovered = opened.backup->Recovered(context, model, &built);
	if (built && !opened.cache_key.empty()) {
		PutInCache(ObjectCache::GetObjectCache(context), opened.cache_key, opened.backup);
	}
	return recovered;
}

std::shared_ptr<const RecoveredTable> StatementRecoveredTable(ClientContext &context, const OpenedForStatement &opened,
															  const std::shared_ptr<const RecoveredBackup> &stage,
															  const CatalogTable &t, bool pages) {
	bool built = false;
	auto table = opened.backup->RecoveredTableOf(context, stage, t, &built, pages);
	if (built && !opened.cache_key.empty()) {
		PutInCache(ObjectCache::GetObjectCache(context), opened.cache_key, opened.backup);
	}
	return table;
}

const FuzzySummary *TailOrWarn(ClientContext &context, const OpenedForStatement &opened, const char *function) {
	try {
		return &StatementTail(context, opened);
	} catch (FileChangedError &e) {
		// An error, as everywhere in the reader: no page of a file that changed under the statement is an answer, so
		// no row of it is given with a status unknown (review of #755); worded with the function's name.
		throw InvalidInputException("%s: %s", function, e.what());
	} catch (FormatError &e) {
		DUCKDB_LOG_WARNING(context, "%s: the backup's log tail is not read, its fuzzy status unknown: %s", function,
						   e.what());
		return nullptr;
	} catch (HeldKeyMovedError &) {
		throw;	// D13: the secret to drop or the backup to open again, as for its pages
	} catch (MissingBackupKey &e) {
		// Spec 101 part 5: a TDE database's log is read under its DEK; with no secret holding it, the status is unknown
		// and what the backup says in clear is still given (087 D10), as before E3.
		DUCKDB_LOG_WARNING(context, "%s: the backup's log tail is not read, its fuzzy status unknown: %s", function,
						   ErrorData(e).RawMessage());
		return nullptr;
	}
}

//! What an entry holds, roughly, for the buffer pool's eviction (D9): the page index and the
//! allocation map as they measure themselves, a container family's recent blocks (up to 4 MiB) and
//! its chain, and the bootstrap tables at a few hundred bytes a row.
bool OpenedBackup::Reweigh() {
	std::lock_guard<std::mutex> weighing(weigh_lock_);
	size_t bytes = 64 * 1024 * headers_->families.size();
	for (const auto &f : headers_->families) {
		for (const auto &block : f->layout.blocks) {
			bytes += block.file_streams.capacity() * sizeof(FileStreamPiece);
		}
		if (f->container) {
			bytes += 4 * 1024 * 1024 + f->chain.checkpoints.size() * 64 + f->seek.size() * 32;
		}
	}
	const OpenedPages *pages = nullptr;
	const BootstrapTables *tables = nullptr;
	{
		std::lock_guard<std::mutex> guard(lock_);
		pages = pages_.get();
		tables = tables_.get();
	}
	if (pages) {
		bytes += pages->index.MemoryBytes() + pages->allocation->MemoryBytes() + pages->files.MemoryBytes();
	}
	if (tables) {
		const size_t rows = tables->allocation_units.size() + tables->rowsets.size() + tables->objects.size() +
							tables->columns.size() + tables->rscols.size();
		bytes += rows * 256;
	}
	bytes += unit_pages_.MemoryBytes();
	{
		// Never held for a tail's read (Fuzzy reads outside it): a weigh does not wait for one.
		std::lock_guard<std::mutex> guard(fuzzy_lock_);
		if (fuzzy_) {
			bytes += fuzzy_->MemoryBytes() + (log_map_ ? log_map_->MemoryBytes() : 0);
		}
	}
	for (ColumnstoreSlot *slot : {&columnstore_, &recovered_columnstore_}) {
		std::lock_guard<std::mutex> guard(slot->lock);
		if (slot->metadata) {
			bytes += slot->metadata->MemoryBytes();
		}
	}
	{
		std::lock_guard<std::mutex> guard(in_memory_.lock);
		if (in_memory_.metadata) {
			bytes += in_memory_.metadata->MemoryBytes();
		}
	}
	{
		std::lock_guard<std::mutex> guard(recovery_lock_);
		if (recovered_) {
			bytes += recovered_->MemoryBytes();
		}
		if (redo_stage_) {
			bytes += redo_stage_->IndexBytes();	 // its blocks the buffer manager's
		}
		for (const auto &t : recovered_tables_) {
			bytes += t.second->MemoryBytes();
		}
	}
	{
		std::lock_guard<std::mutex> guard(chain_lock_);
		if (chain_map_) {
			bytes += chain_map_->MemoryBytes();
		}
	}
	bytes += fuzziness_.MemoryBytes();
	return estimate_.exchange(bytes, std::memory_order_relaxed) != bytes;
}

//! Every file's path, size and version tag, in path order: the same files, unchanged, whatever order
//! or glob named them, and (spec 101 D5) the backup set's position among them past the first. Empty when a file has
//! no version tag: an overwrite of the same size could not be told from it, so such a backup is not cached.
static std::string CacheKey(const StatementFiles &files, bool strict_layout, uint32_t position) {
	std::vector<std::string> parts;
	const auto &source = files.Source();
	for (size_t i = 0; i < source.FileCount(); i++) {
		const std::string version = source.VersionTag(i);
		if (version.empty()) {
			return std::string();
		}
		parts.push_back(source.Path(i) + '\x1f' + std::to_string(source.FileSize(i)) + '\x1f' + version);
	}
	std::sort(parts.begin(), parts.end());
	// Spec 097 D2: the two layouts index the same files differently.
	std::string key = strict_layout ? "mssql_backup_strict:" : "mssql_backup:";
	for (const auto &part : parts) {
		key += part;
		key += '\x1e';
	}
	if (position != 1) {
		key += "position=" + std::to_string(position);
	}
	return key;
}

static bool BackupCacheOn(ClientContext &context) {
	return MSSQLSettingBool(context, "mssql_backup_cache");
}

std::shared_ptr<const std::vector<PagePointer>> UnitPageCache::Get(
	uint64_t auid, const std::function<std::vector<PagePointer>()> &build) {
	{
		std::lock_guard<std::mutex> guard(lock_);
		auto found = units_.find(auid);
		if (found != units_.end()) {
			return found->second;
		}
	}
	// Built outside the lock (an IAM walk reads pages); two scans of one unit at once may both build it,
	// and the first kept is the one every later scan takes.
	auto built = std::make_shared<const std::vector<PagePointer>>(build());
	std::lock_guard<std::mutex> guard(lock_);
	return units_.emplace(auid, std::move(built)).first->second;
}

uint64_t UnitPageCache::PageCount(uint64_t auid, const std::function<uint64_t()> &count) {
	{
		std::lock_guard<std::mutex> guard(lock_);
		auto found = counts_.find(auid);
		if (found != counts_.end()) {
			return found->second;
		}
	}
	const uint64_t counted = count();  // outside the lock, as Get builds
	std::lock_guard<std::mutex> guard(lock_);
	return counts_.emplace(auid, counted).first->second;
}

size_t UnitPageCache::MemoryBytes() {
	std::lock_guard<std::mutex> guard(lock_);
	size_t bytes = counts_.size() * (sizeof(uint64_t) * 2 + sizeof(void *));
	for (const auto &unit : units_) {
		bytes += sizeof(unit) + unit.second->capacity() * sizeof(PagePointer);
	}
	return bytes;
}

//! Spec 090 C2a: `log` continues the path of the version `below` ends (a full or differential, or a log version): a log
//! backup of the same database and recovery fork that begins at or before where `below` ends and ends at or past it
//! (C1's history chose the path; this checks the files opened are its).
static void CheckLogOver(const OpenedHeaders &below, const OpenedHeaders &log) {
	const auto &b = below.Set();
	const auto &l = log.Set();
	// By its set (`path (position k)` past 1): one file can hold the full, the differential and the log backups.
	const std::string below_name =
		"\"" + BackupSetName(below.Path(below.families.front()->file), below.position) + "\"";
	const std::string log_name = "\"" + BackupSetName(log.Path(log.families.front()->file), log.position) + "\"";
	if (l.kind != BackupKind::Log) {
		throw FormatError(log_name + " is not a log backup, so it is not on a log version's path");
	}
	if (!b.family_guid.IsZero() && !l.family_guid.IsZero() && b.family_guid.bytes != l.family_guid.bytes) {
		throw FormatError("the log backup " + log_name + " is of another database than " + below_name);
	}
	if (b.recovery_fork_id.bytes != l.recovery_fork_id.bytes || l.HasForkPoint()) {
		throw FormatError("the log backup " + log_name + " is not on the recovery fork of " + below_name +
						  ": a restore lies between them");
	}
	if (!(l.first_lsn <= b.last_lsn) || !(b.last_lsn <= l.last_lsn)) {
		throw FormatError("the log backup " + log_name + " (LSN " + l.first_lsn.ToDecimal() + " to " +
						  l.last_lsn.ToDecimal() + ") does not continue " + below_name + ", which ends at " +
						  b.last_lsn.ToDecimal());
	}
}

//! Spec 101 E13: whether each file the differential carries has its base among `full` and `parts`: the full's for one
//! that no part gives.
static bool BasesGiven(const BackupSetHeader &full, const BackupSetHeader &diff,
					   const std::vector<OpenedBackup::Part> &parts) {
	for (const auto &file : diff.files) {
		if (file.type == 'L' || !file.present || file.marked_removed || file.differential_base_guid.IsZero()) {
			continue;  // a file with no base was added since: the differential carries it whole
		}
		const BackupSetHeader *base = &full;
		for (const auto &part : parts) {
			if (std::find(part.files.begin(), part.files.end(), file.file_id) != part.files.end()) {
				base = &part.backup->Headers().Set();
			}
		}
		if (base->kind != BackupKind::Full || base->backup_set_guid.bytes != file.differential_base_guid.bytes) {
			return false;
		}
	}
	return true;
}

void CheckDifferentialBase(const OpenedHeaders &full, const OpenedHeaders &diff,
						   const std::vector<OpenedBackup::Part> &parts) {
	const auto &f = full.Set();
	const auto &d = diff.Set();
	const std::string full_name = "\"" + BackupSetName(full.Path(full.families.front()->file), full.position) + "\"";
	const std::string diff_name = "\"" + BackupSetName(diff.Path(diff.families.front()->file), diff.position) + "\"";
	auto kind = [](BackupKind k) {
		return k == BackupKind::Full ? "a full" : k == BackupKind::Differential ? "a differential" : "a log";
	};
	if (d.kind != BackupKind::Differential) {
		throw FormatError("diff := " + diff_name + " is " + kind(d.kind) + " backup, not a differential");
	}
	if (f.kind != BackupKind::Full) {
		throw FormatError("backup file " + full_name + " is " + kind(f.kind) +
						  " backup: diff := goes beside the full backup the differential is based on");
	}
	if (!f.family_guid.IsZero() && !d.family_guid.IsZero() && f.family_guid.bytes != d.family_guid.bytes) {
		throw FormatError("the differential " + diff_name + " is of another database than " + full_name +
						  " (family GUID " + d.family_guid.ToString() + ", not " + f.family_guid.ToString() + ")");
	}
	if (d.differential_base_guid.IsZero()) {
		if (BasesGiven(f, d, parts)) {
			return;
		}
		throw FormatError("the differential " + diff_name +
						  " has files with different bases (a file or filegroup backup, not copy-only, was taken since "
						  "the full): give it and all of them as one list of files, a history");
	}
	if (d.differential_base_guid.bytes != f.backup_set_guid.bytes) {
		// E1 rule 1: a differential over another full than its base corrupted the tables it changed.
		throw FormatError("the differential " + diff_name + " is based on backup set " +
						  d.differential_base_guid.ToString() + ", not on " + full_name + " (backup set " +
						  f.backup_set_guid.ToString() + "): give it its own full backup");
	}
}

//! `opened`'s binding names those of the backups it is read with: its parts', each down its own bases, then its base's.
static void LinkBindings(OpenedForStatement &opened) {
	FileBinding *last = &opened.binding;
	for (const auto &part : opened.parts) {
		last->also = &part->binding;
		OpenedForStatement *level = part.get();
		while (level->base) {
			level = level->base.get();
		}
		last = &level->binding;
	}
	last->also = opened.base ? &opened.base->binding : nullptr;
}

//! `backup`'s files opened for this statement, each checked to be as when `backup` was opened (an
//! attached backup's, named `name`), its base's too for a differential.
static OpenedForStatement OpenHeld(ClientContext &context, const shared_ptr<OpenedBackup> &backup,
								   const std::string &cache_key, const std::string &name, bool bases_opened = false) {
	const OpenedHeaders &headers = backup->Headers();
	vector<std::string> paths;
	for (const auto &key : headers.files) {
		paths.push_back(key.path);
	}
	if (!bases_opened && (backup->Base() || !backup->Parts().empty())) {
		// Spec 090 C3's speed-ups (PR 3): every file down to its base -- a log version's path, a differential's full
		// -- opened side by side, one round trip over httpfs where each level's waited on the one above.
		vector<std::string> all;
		std::function<void(const OpenedBackup &)> below = [&](const OpenedBackup &b) {
			for (const auto &key : b.Headers().files) {
				all.push_back(key.path);
			}
			if (b.Base()) {
				below(*b.Base());
			}
			for (const auto &part : b.Parts()) {
				below(*part.backup);
			}
		};
		below(*backup);
		ByteSource::OpenSideBySide(context, all);
	}
	OpenedForStatement opened;
	try {
		opened.files.reset(new StatementFiles(context, ByteSource::Open(context, paths)));
	} catch (IOException &e) {
		throw InvalidInputException(
			"mssql backup: a file of %s is gone or unreadable since it was attached (%s): "
			"refresh a history (mssql_backup_refresh) or DETACH %s and ATTACH it again",
			name, ErrorData(e).RawMessage(), name);
	}
	const auto &source = opened.files->Source();
	for (const auto &key : headers.files) {
		const size_t file = opened.files->FileOf(key.path);
		if (file == source.FileCount() || source.FileSize(file) != key.size || source.VersionTag(file) != key.version) {
			throw InvalidInputException(
				"mssql backup: the file \"%s\" of %s changed since it was attached (its "
				"size or modification time): DETACH %s and ATTACH it again",
				key.path, name, name);
		}
	}
	// D4: a DROP SECRET takes effect at the next statement on an attached backup too.
	backup->RequireKeysHeld(context);
	opened.backup = backup;
	// Re-measured and put again by the statement (OpenBackupCatalog) only while the cache is on.
	opened.cache_key = BackupCacheOn(context) ? cache_key : std::string();
	opened.binding = BindingFor(headers, *opened.files);
	if (backup->Base()) {
		opened.base.reset(new OpenedForStatement(OpenHeld(context, backup->Base(), std::string(), name, true)));
	}
	for (const auto &part : backup->Parts()) {
		opened.parts.emplace_back(new OpenedForStatement(OpenHeld(context, part.backup, std::string(), name, true)));
	}
	LinkBindings(opened);
	return opened;
}

//! The attached backup's files opened for this statement, each checked to be as its ATTACH opened it -- validated as
//! the call says (PR 3b), else as its ATTACH said.
static OpenedForStatement OpenAttached(ClientContext &context, const AttachedBackup &attached,
									   int8_t call_validate = -1) {
	FileValidationScope validation(call_validate >= 0 ? call_validate : attached.validate_cache);
	OpenedForStatement opened = OpenHeld(context, attached.backup, attached.cache_key, attached.name);
	opened.sweep = attached.sweep ? 1 : 0;	// its ATTACH's, not the setting now
	return opened;
}

static OpenedForStatement OpenBackupFiles(ClientContext &context, const std::vector<std::string> &paths,
										  const std::vector<std::string> &diff, bool strict_layout, uint32_t position,
										  uint32_t diff_position, const LogSteps &logs = LogSteps(),
										  const BackupParts &parts = BackupParts());

void CheckVersionFiles(const OpenedBackup &opened, const BackupHistory &history, const HistoryVersion &version,
					   const std::string &name, bool attached) {
	auto check = [&](const OpenedBackup &backup, const HistoryBackup &expected) {
		const auto &headers = backup.Headers();
		for (size_t i = 0; i < expected.paths.size(); i++) {
			bool same = headers.Set().backup_set_guid.bytes == expected.set.backup_set_guid.bytes;
			bool found = false;
			for (const auto &key : headers.files) {
				if (key.path == expected.paths[i]) {
					found = true;
					same = same && key.size == expected.sizes[i] && key.version == expected.version_tags[i];
				}
			}
			if (!found || !same) {
				if (attached) {
					throw InvalidInputException(
						"mssql backup: the file \"%s\" of %s changed since it was attached (its size, modification "
						"time or backup set): refresh a history (mssql_backup_refresh), or DETACH %s and ATTACH it "
						"again",
						expected.paths[i], name, name);
				}
				throw InvalidInputException(
					"mssql backup: the file \"%s\" of %s changed while it was read (its size, "
					"modification time or backup set): run the statement again",
					expected.paths[i], name);
			}
		}
	};
	// Spec 090 C2a: a log version's log backups, the last first, each over the one before it on its path.
	const OpenedBackup *data = &opened;
	for (size_t i = version.logs.size(); i-- > 0;) {
		check(*data, history.backups[version.logs[i]]);
		data = data->Base().get();
	}
	const OpenedBackup *full = data->Base() ? data->Base().get() : data;
	check(*full, history.backups[version.full]);
	if (version.IsDifferential()) {
		check(*data, history.backups[version.diff]);
	}
	for (size_t i = 0; i < version.parts.size() && i < data->Parts().size(); i++) {
		const auto &part = version.parts[i];
		const OpenedBackup &supplier = *data->Parts()[i].backup;
		check(supplier.Base() ? *supplier.Base() : supplier, *part.full);
		if (part.diff) {
			check(supplier, *part.diff);
		}
	}
}

//! `when` to its second, as a backup's header dates.
static MtfDate MtfDateOf(timestamp_t when) {
	date_t day;
	dtime_t time;
	Timestamp::Convert(when, day, time);
	int32_t year, month, mday, hour, minute, second, micros;
	Date::Convert(day, year, month, mday);
	Time::Convert(time, hour, minute, second, micros);
	MtfDate date;
	date.year = year;
	date.month = month;
	date.day = mday;
	date.hour = hour;
	date.minute = minute;
	date.second = second;
	return date;
}

uint64_t ResolveVersion(const BackupHistory &history, optional_ptr<ClientContext> context, const BackupAt &at,
						const std::string &what) {
	const uint64_t count = history.versions.size();
	const uint64_t latest = history.Latest().number;
	if (!at.IsSet()) {
		return latest;
	}
	const std::string unit = StringUtil::Lower(at.unit);
	if (unit != "version" && unit != "timestamp") {
		throw BinderException("%s: AT (%s => …) names no version of a backup history (VERSION or TIMESTAMP)", what,
							  at.unit);
	}
	if (at.value.IsNull()) {
		throw BinderException("%s: %s NULL names no version", what, unit);
	}
	if (unit == "version") {
		// A whole number: 1.6 or '2.5' names no version (a string, as DuckLake's METADATA_PARAMETERS sends
		// one, when it reads as one).
		// Exactly a whole number (review of #579: 1.6 is no version, nor is an exact DECIMAL a hair past
		// 1): the number cast back to the value's own type must be the value.
		int64_t number = 0;
		if (at.value.type().IsIntegral()) {
			number = at.value.DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
		} else {
			const auto as_number = at.value.DefaultTryCastAs(LogicalType::BIGINT, nullptr, true);
			const auto back = as_number ? as_number->DefaultTryCastAs(at.value.type()) : optional<Value>();
			if (!as_number || !back || *back != at.value) {
				throw BinderException("%s: VERSION %s is not a version number (a whole number, 1 the first)", what,
									  at.value.ToString());
			}
			number = as_number->GetValue<int64_t>();
		}
		if (number < 1 || static_cast<uint64_t>(number) > count) {
			throw BinderException("%s has versions 1 to %llu, not %lld (mssql_backup_snapshots lists them)", what,
								  (unsigned long long)count, (long long)number);
		}
		const auto &version = history.versions[number - 1];
		if (!history.Readable(version)) {
			// Spec 090 C2a (owner, 2026-12-18): its state is its path's recovered, so it is read under recovery only.
			throw BinderException(
				"%s: version %lld is the state at the end of the log backup \"%s\", read under recovery only (an "
				"ATTACH with recovery true; over files, a scan's or a listing's recovery := true); without it the full "
				"and differential versions are (mssql_backup_snapshots lists them)",
				what, (long long)number, history.Last(version).Name());
		}
		return static_cast<uint64_t>(number);
	}
	// The backups' times are the server's local time, as RESTORE HEADERONLY gives them: compared as a
	// TIMESTAMP (a TIMESTAMPTZ cast to one in the session's time zone).
	const Value cast =
		context ? at.value.CastAs(*context, LogicalType::TIMESTAMP) : at.value.DefaultCastAs(LogicalType::TIMESTAMP);
	const timestamp_t when = cast.GetValue<timestamp_t>();
	if (when == timestamp_t::infinity()) {
		return latest;
	}
	// The first version that can be read: a log version under recovery only (BackupHistory::Readable).
	const HistoryVersion *first_read = &history.versions.front();
	for (const auto &v : history.versions) {
		if (history.Readable(v)) {
			first_read = &v;
			break;
		}
	}
	const auto &first = history.Last(*first_read).set.backup_finish_date;
	if (!when.IsFinite()) {
		throw BinderException("%s: no version finished by %s (the first finished at %s)", what, cast.ToString(),
							  first.ToString());
	}
	const HistoryVersion *found = history.FinishedBy(MtfDateOf(when));
	if (!found) {
		throw BinderException("%s: no version finished by %s (the first finished at %s)", what, cast.ToString(),
							  first.ToString());
	}
	return found->number;
}

HistoryVersion ResolveState(ClientContext &context, const BackupHistory &history, const BackupAt &at,
							const std::string &what, bool strict_layout, bool *inexact) {
	if (!history.logs_readable || StringUtil::Lower(at.unit) != "timestamp" || at.value.IsNull()) {
		return history.versions[ResolveVersion(history, context, at, what) - 1];
	}
	timestamp_t when = at.value.CastAs(context, LogicalType::TIMESTAMP).GetValue<timestamp_t>();
	if (!when.IsFinite()) {
		return history.versions[ResolveVersion(history, context, at, what) - 1];  // infinity: the latest
	}
	// STOPAT is a datetime: the time at its nearest 1/300 s.
	// One past the year 9999, its last, is after every record: held there, so that nothing below overflows.
	const int64_t to_1900 = 25567LL * Interval::MICROS_PER_DAY;
	const int64_t since_1900 =
		std::min<int64_t>(Timestamp::GetEpochMicroSeconds(when), 2932897LL * Interval::MICROS_PER_DAY) + to_1900;
	const int64_t ticks = (since_1900 * 3 + 5000) / 10000;
	if (ticks % 300 == 0 && ticks / 300 * Interval::MICROS_PER_SEC > since_1900) {
		// Rounded into the next second: the versions are chosen by that one too (review of #901).
		when = Timestamp::FromEpochMicroSeconds(ticks / 300 * Interval::MICROS_PER_SEC - to_1900);
	}
	BackupAt rounded = at;
	rounded.value = Value::TIMESTAMP(when);
	ResolveVersion(history, context, rounded, what);  // refuses a time no version finished by
	const auto point = PointAt(history, MtfDateOf(when), [&](const HistoryBackup &log, const Lsn &from, Lsn &stop) {
		auto opened = OpenBackupFiles(context, log.paths, std::vector<std::string>(), strict_layout, log.position, 1);
		BindFiles bound(opened.binding);
		return opened.backup->FindStop(context, ticks, from, stop);
	});
	if (!point.inexact.empty()) {
		if (inexact) {
			*inexact = true;
		}
		DUCKDB_LOG_WARNING(context, "%s: the state at %s is read as version %llu: %s", what.c_str(),
						   Timestamp::ToString(when).c_str(), (unsigned long long)point.state.number,
						   point.inexact.c_str());
	} else if (point.open_ended && inexact) {
		*inexact = true;
	}
	return point.state;
}

LogSteps LogStepsOf(const BackupHistory &history, const HistoryVersion &version) {
	LogSteps logs;
	for (size_t step : version.logs) {
		LogStep log;
		log.paths = history.backups[step].paths;
		log.position = history.backups[step].position;
		logs.push_back(std::move(log));
	}
	if (version.IsPoint()) {
		logs.back().stop = version.stop;
	}
	return logs;
}

BackupParts PartsOf(const HistoryVersion &version) {
	BackupParts parts;
	for (const auto &p : version.parts) {
		BackupPart part;
		part.paths = p.full->paths;
		part.position = p.full->position;
		if (p.diff) {
			part.diff = p.diff->paths;
			part.diff_position = p.diff->position;
		}
		part.files = p.files;
		part.brought = p.brought;
		parts.push_back(std::move(part));
	}
	return parts;
}

BackupAt BackupAtOf(const named_argument_map_t &named, const char *function) {
	BackupAt at;
	auto strict = named.find("strict_layout");
	if (strict != named.end() && !strict->second.IsNull()) {
		at.strict_layout = BooleanValue::Get(strict->second) ? 1 : 0;
	}
	auto validate = named.find("validate_external_file_cache");
	if (validate != named.end() && !validate->second.IsNull()) {
		at.validate_cache = BooleanValue::Get(validate->second) ? 1 : 0;
	}
	for (const auto &kv : named) {
		if ((kv.first == "position" || kv.first == "diff_position") && !kv.second.IsNull()) {
			// Spec 101 D1 / D3: which backup set of the files (NULL: the first, the default).
			const int64_t n = kv.second.GetValue<int64_t>();
			if (n < 1 || n > 65535) {
				throw BinderException("%s: %s := %lld: backup sets are numbered from 1 (RESTORE's FILE = n)", function,
									  kv.first, (long long)n);
			}
			(kv.first == "position" ? at.position : at.diff_position) = static_cast<uint32_t>(n);
			(kv.first == "position" ? at.position_given : at.diff_position_given) = true;
			continue;
		}
		if ((kv.first != "version" && kv.first != "as_of") || kv.second.IsNull()) {
			continue;
		}
		if (at.IsSet()) {
			throw BinderException("%s: version := and as_of := name a version twice: give one", function);
		}
		at.unit = kv.first == "version" ? "version" : "timestamp";
		at.value = kv.second;
	}
	return at;
}

void AddVersionParameters(TableFunction &function) {
	// ANY, so the value reaches ResolveVersion as given (a BIGINT parameter would round 1.6 to 2 first).
	function.GetSignature().AddKeywordOnly("version", LogicalType::ANY, Value());
	function.GetSignature().AddKeywordOnly("as_of", LogicalType::TIMESTAMP, Value(LogicalType::TIMESTAMP));
	AddLayoutParameter(function);
}

void AddLayoutParameter(TableFunction &function) {
	function.GetSignature().AddKeywordOnly("strict_layout", LogicalType::BOOLEAN, Value(LogicalType::BOOLEAN));
	// Spec 090 C3's speed-ups, PR 3b: DuckDB's per-file validate_external_file_cache for the files the call opens.
	function.GetSignature().AddKeywordOnly("validate_external_file_cache", LogicalType::BOOLEAN,
										   Value(LogicalType::BOOLEAN));
	// Spec 101 D1: which backup set of the files, beside how they are read.
	function.GetSignature().AddKeywordOnly("position", LogicalType::INTEGER, Value(LogicalType::INTEGER));
}

bool StrictLayoutOf(ClientContext &context, const BackupAt &at) {
	if (at.strict_layout >= 0) {
		return at.strict_layout == 1;
	}
	return MSSQLSettingBool(context, "mssql_backup_strict_layout");
}

void RequireLayout(ClientContext &context, const std::string &name, bool strict, bool given, const BackupAt &at) {
	if (at.strict_layout >= 0) {
		if ((at.strict_layout == 1) != strict) {
			throw InvalidInputException(
				"mssql backup: %s is an attached backup read with strict_layout %s: give "
				"strict_layout to its ATTACH",
				name, strict ? "true" : "false");
		}
		return;
	}
	if (!strict && !given && MSSQLSettingBool(context, "mssql_backup_strict_layout")) {
		// Review of PR 1: the setting turned on after the ATTACH took its false. Read on by resync, the session's
		// hardening would be a silent no-op for this catalog.
		throw InvalidInputException(
			"mssql backup: %s is an attached backup read with strict_layout false (the setting "
			"mssql_backup_strict_layout at its ATTACH), and the setting is true now: DETACH %s and ATTACH it again, "
			"or give strict_layout to its ATTACH",
			name, name);
	}
}

void RequireAttachedLayout(ClientContext &context, const AttachedBackup &attached, const std::string &name,
						   const BackupAt &at) {
	RequireLayout(context, name, attached.backup->StrictLayout(), attached.layout_given, at);
}

void ResolveLayout(ClientContext &context, const vector<std::string> &paths, BackupAt &at) {
	bool strict = false;
	bool given = false;
	if (at.strict_layout >= 0 || (paths.size() == 1 && AttachedLayout(context, paths.front(), strict, given))) {
		return;
	}
	at.strict_layout = StrictLayoutOf(context, at) ? 1 : 0;
}

//! The version `at` names in the history of the files on `paths`: its full and differential paths into
//! `paths` / `diff` -- a log version's log backups into `logs` (spec 090 C2a) --, the history and the version kept to
//! check the files opened next against them.
struct ChosenVersion {
	BackupHistory history;
	HistoryVersion version;
	std::string name;
	//! Spec 101 D4: which set of its files the version's full and differential are.
	uint32_t position = 1;
	uint32_t diff_position = 1;
};

static ChosenVersion PathsOfVersion(ClientContext &context, std::vector<std::string> &paths,
									std::vector<std::string> &diff, LogSteps &logs, const BackupAt &at) {
	if (!diff.empty()) {
		throw BinderException(
			"mssql backup: version := / as_of := pick a version of the files' history: diff := "
			"does not go beside them");
	}
	if (at.position != 1 || at.diff_position != 1) {
		throw BinderException(
			"mssql backup: version := / as_of := pick a version of the files' history, every backup "
			"set of every file among them: position := / diff_position := do not go beside them");
	}
	ChosenVersion chosen;
	chosen.name = "the backups \"" + paths.front() + "\"";
	chosen.history = ReadBackupHistory(context, paths);
	chosen.history.logs_readable = at.recovery == 1;  // spec 090 C2a: a log version under recovery only
	LogHistorySkipped(context, chosen.name, chosen.history);
	chosen.version = ResolveState(context, chosen.history, at, chosen.name, StrictLayoutOf(context, at));
	paths = chosen.history.backups[chosen.version.full].paths;
	chosen.position = chosen.history.backups[chosen.version.full].position;
	if (chosen.version.IsDifferential()) {
		diff = chosen.history.backups[chosen.version.diff].paths;
		chosen.diff_position = chosen.history.backups[chosen.version.diff].position;
	}
	logs = LogStepsOf(chosen.history, chosen.version);
	return chosen;
}

//! Spec 101 (review): the call's positions where they apply -- `diff_position :=` only beside `diff :=`, neither
//! beside an attached backup's name (its ATTACH's options say which sets), as `diff :=` is not.
static void RequireSetPositions(const std::vector<std::string> &diff, const BackupAt &at,
								const AttachedBackup *attached) {
	if (attached && (at.position != 1 || at.diff_position != 1)) {
		throw InvalidInputException(
			"mssql backup: %s is an attached backup: give position / diff_position to its ATTACH", attached->name);
	}
	if (diff.empty() && at.diff_position != 1) {
		throw InvalidInputException(
			"mssql backup: diff_position := names a backup set of the differential's files: it goes with diff :=");
	}
}

OpenedForStatement OpenBackup(ClientContext &context, const std::vector<std::string> &paths_p,
							  const std::vector<std::string> &diff_p, const BackupAt &at) {
	FileValidationScope validation(at.validate_cache);	// PR 3b: the call's, over an outer one
	std::vector<std::string> paths = paths_p;
	std::vector<std::string> diff = diff_p;
	RequireSetPositions(diff, at, nullptr);
	if (paths.size() == 1) {
		auto attached = FindAttachedBackup(context, paths.front(), at);
		if (attached) {
			if (!diff.empty()) {
				throw InvalidInputException("mssql backup: %s is an attached backup: give diff := to its ATTACH",
											attached->name);
			}
			RequireSetPositions(diff, at, attached.get());
			RequireAttachedLayout(context, *attached, paths.front(), at);
			return OpenAttached(context, *attached, at.validate_cache);
		}
	}
	if (at.IsSet()) {
		// The files opened must be the ones the history chose (review of #579: one replaced meanwhile).
		LogSteps logs;
		const auto chosen = PathsOfVersion(context, paths, diff, logs, at);
		auto opened = OpenBackupFiles(context, paths, diff, StrictLayoutOf(context, at), chosen.position,
									  chosen.diff_position, logs, PartsOf(chosen.version));
		CheckVersionFiles(*opened.backup, chosen.history, chosen.version, chosen.name, false);
		return opened;
	}
	auto opened = OpenBackupFiles(context, paths, diff, StrictLayoutOf(context, at), at.position, at.diff_position);
	WarnUnnamedSets(context, opened, at, paths);
	return opened;
}

void OpenedBackup::RequirePathLogKeys(ClientContext &context) const {
	for (const OpenedBackup *e = this;; e = e->base_.get()) {
		e->RequireLogKey(context);
		if (!e->IsLogVersion()) {
			e->TailSource().RequireLogKey(context);
			break;
		}
	}
}

static const char *const A_DEK = "a backup of a TDE database, its DEK";

std::shared_ptr<const ContentKey> OpenedBackup::DekOf(ClientContext &context, const Thumbprint &thumbprint,
													  const std::vector<uint8_t> &wrapped,
													  std::vector<OpenedHeaders::HeldKey> &kept,
													  UnwrapCache &cache) const {
	const OpenedHeaders &headers = *headers_;
	auto in = [&](const std::vector<OpenedHeaders::HeldKey> &keys) -> std::shared_ptr<const ContentKey> {
		for (const auto &k : keys) {
			if (k.wrapped == wrapped) {
				return k.key;
			}
		}
		return nullptr;
	};
	if (auto key = in(kept)) {
		return key;
	}
	std::shared_ptr<const ContentKey> key = headers.HeldLogKey(wrapped);
	if (!key) {
		if (const auto keys = std::atomic_load(&checkpoint_keys_)) {
			key = in(*keys);
		}
	}
	for (const auto &f : headers.families) {
		if (!key && f->keys.dek && f->container_header.wrapped_dek == wrapped) {
			key = f->keys.dek;
		}
	}
	if (!key && tde_dek_held_.load(std::memory_order_acquire) && tde_dek_wrapped_ == wrapped) {
		key = tde_dek_key_;
	}
	const std::string path = headers.Path(headers.families.front()->file);
	if (key) {
		RequireBackupKeySecret(context, path, thumbprint, A_DEK, key.get());
	} else {
		key = SelectContentKey(context, path, thumbprint, wrapped, A_DEK, &cache);
	}
	OpenedHeaders::HeldKey held;
	held.wrapped = wrapped;
	held.thumbprint = thumbprint;
	held.key = key;
	kept.push_back(std::move(held));
	return key;
}

void OpenedBackup::RequireNotMoved(ClientContext &context, const std::vector<OpenedHeaders::HeldKey> &keys) const {
	for (const auto &k : keys) {
		try {
			RequireBackupKeySecret(context, headers_->Path(headers_->families.front()->file), k.thumbprint, A_DEK,
								   k.key.get());
		} catch (HeldKeyMovedError &) {
			throw;
		} catch (MissingBackupKey &) {
			// D4's refusal is the statement's that needs the key.
		}
	}
}

void OpenedBackup::RequireLogKey(ClientContext &context) const {
	const OpenedHeaders &headers = *headers_;
	if (!headers.EncryptedLog()) {
		return;	 // its log in clear
	}
	// Once a statement (087 D4: every statement asks; asking again within one costs a secret listing a call).
	idx_t query = DConstants::INVALID_INDEX;
	if (context.transaction.HasActiveTransaction()) {
		query = context.transaction.GetActiveQuery();
		std::lock_guard<std::mutex> guard(log_checked_lock_);
		if (std::find(log_checked_.begin(), log_checked_.end(), query) != log_checked_.end()) {
			return;
		}
	}
	const std::vector<LogDek> deks = headers.LogDeks();
	Thumbprint database_thumbprint{};
	std::vector<uint8_t> database_wrapped;
	const bool tde = headers.TdeDek(database_thumbprint, database_wrapped);
	if (deks.empty() && !tde) {
		return;	 // its log in clear
	}
	const std::string path = headers.Path(headers.families.front()->file);
	if (deks.empty() && database_wrapped.empty()) {
		throw FormatError(
			"backup file \"" + path + "\": its log is a TDE database's (the DEK wrapped by the certificate " +
			ThumbprintHex(database_thumbprint) + "), encrypted, and the backup names no DEK to decrypt it");
	}
	UnwrapCache cache;	// one unwrap a (secret, certificate, wrapped key) in this call
	auto keys = std::make_shared<OpenedHeaders::LogKeys>();
	for (const auto &d : deks) {
		keys->by_vlf[d.vlf] = DekOf(context, d.thumbprint, d.wrapped, keys->by_wrapped, cache);
	}
	if (!database_wrapped.empty()) {
		keys->database = DekOf(context, database_thumbprint, database_wrapped, keys->by_wrapped, cache);
	}
	headers.HoldLogKeys(std::move(keys));
	if (query != DConstants::INVALID_INDEX) {
		std::lock_guard<std::mutex> guard(log_checked_lock_);
		log_checked_.push_back(query);
		if (log_checked_.size() > 64) {
			log_checked_.erase(log_checked_.begin());
		}
	}
}

void OpenedBackup::RequireKeysHeld(ClientContext &context) const {
	// An overlay reads through its full's keys too: a moved one there is the overlay's miss as well (review of #692).
	if (base_) {
		base_->RequireKeysHeld(context);
	}
	// A part's own keys, its log's among them; the pages of one that names none are read under this version's
	// (PageIndex::SetParts), asked for below.
	for (const auto &part : parts_) {
		part.backup->RequireKeysHeld(context);
	}
	// Which of the two it was read under is settled as the pages are opened, by the secrets there were (OwnPageKeys). A
	// secret made or dropped since may settle it otherwise: opened again then, as over a key moved.
	const OpenedPages *pages = nullptr;
	if (!parts_.empty()) {
		std::lock_guard<std::mutex> guard(lock_);
		pages = pages_.get();
	}
	for (size_t i = 0; pages && i < parts_.size(); i++) {
		const auto own = parts_[i].backup->OwnPageKeys(context);
		for (uint32_t file : parts_[i].files) {
			if (!pages->index.ReadsUnder(static_cast<uint16_t>(file), own)) {
				const auto &headers = parts_[i].backup->Headers();
				throw HeldKeyMovedError(
					"backup file \"" + headers.Path(headers.families.front()->file) +
					"\": the secrets there are now give another database encryption key for its "
					"pages than the one they were opened under (a mssql_backup_key secret was made or "
					"dropped since): open the backup again (DETACH / ATTACH)");
			}
		}
	}
	const OpenedHeaders &headers = *headers_;
	for (const auto &f : headers.families) {
		if (f->keys.backup) {
			RequireBackupKeySecret(context, headers.Path(f->file), f->container_header.encryptor_thumbprint, "a backup",
								   f->keys.backup.get());
		}
		if (f->keys.dek) {
			RequireBackupKeySecret(context, headers.Path(f->file), f->container_header.tde_thumbprint,
								   "a backup of a TDE database, its DEK", f->keys.dek.get());
		}
	}
	if (tde_dek_held_.load(std::memory_order_acquire)) {
		RequireBackupKeySecret(context, headers.Path(headers.families.front()->file), tde_dek_thumbprint_,
							   "a backup of a TDE database, its DEK", tde_dek_key_.get());
	}
	// Spec 101 part 5: the log's keys a statement selected (RequireLogKey) are held as the pages' are, so a key moved
	// (D13: unwrapped under a secret D3 no longer selects) is this check's too -- the entry of files opened by path
	// dropped (KeysStillHeld), an attached backup refused -- or every later statement would meet it in RequireLogKey,
	// with nothing to drop the entry (the final review of #829). A secret gone (D4) is not: a statement that reads no
	// log uses none of these keys, and one that does is refused by name in RequireLogKey.
	if (const auto log = headers.HeldLogKeys()) {
		RequireNotMoved(context, log->by_wrapped);
	}
	if (const auto checkpoint = std::atomic_load(&checkpoint_keys_)) {
		RequireNotMoved(context, *checkpoint);
	}
}

//! D4 / D13 on a cached entry of files opened by path: its keys still held by the secrets D3 selects (D4's refusal
//! when none does), true. A key unwrapped under a secret D3 no longer selects (renamed, moved, outranked) is a miss
//! here, not a refusal (review of #692: there is nothing to DETACH): the entry dropped, false, so the files are opened
//! again through the secret selected now. An attached backup refuses instead (OpenHeld).
static bool KeysStillHeld(ClientContext &context, ObjectCache &cache, const std::string &key,
						  const OpenedBackup &backup) {
	if (backup.AbortedKeyMissing()) {
		// Its stages were built without the aborted transactions: opened again, the key may be there now.
		cache.Delete(key);
		return false;
	}
	try {
		backup.RequireKeysHeld(context);
		return true;
	} catch (HeldKeyMovedError &) {
		cache.Delete(key);
		return false;
	}
}

static void AdoptChain(ObjectCache &cache, OpenedForStatement &level, shared_ptr<OpenedBackup> entry);

//! Spec 101 E12: the statement's parts bound to `entry`'s, the same files by its key, as AdoptChain binds a chain.
static void AdoptParts(ObjectCache &cache, std::vector<std::unique_ptr<OpenedForStatement>> &parts,
					   const OpenedBackup &entry) {
	for (size_t i = 0; i < parts.size() && i < entry.Parts().size(); i++) {
		AdoptChain(cache, *parts[i], entry.Parts()[i].backup);
	}
}

//! Spec 101 E12: the backups `parts` names opened for the statement, each as a version's own would be (its entry in the
//! opened-file cache is one with it).
static std::vector<std::unique_ptr<OpenedForStatement>> OpenParts(ClientContext &context, const BackupParts &parts,
																  bool strict_layout) {
	std::vector<std::unique_ptr<OpenedForStatement>> opened;
	for (const auto &p : parts) {
		opened.emplace_back(new OpenedForStatement(
			OpenBackupFiles(context, p.paths, p.diff, strict_layout, p.position, p.diff_position)));
	}
	return opened;
}

//! `key` -- a backup's in the opened-file cache -- with the parts it is read with; empty when one of them has none.
static std::string KeyWithParts(std::string key, const std::vector<std::unique_ptr<OpenedForStatement>> &opened,
								const BackupParts &parts) {
	for (size_t i = 0; i < opened.size() && !key.empty(); i++) {
		if (opened[i]->cache_key.empty()) {
			return std::string();
		}
		key += (parts[i].brought ? "\x1d"
								   "brought:"
								 : "\x1d"
								   "part:") +
			   opened[i]->cache_key;
		for (uint32_t file : parts[i].files) {
			key += '\x1f' + std::to_string(file);
		}
	}
	return key;
}

static std::vector<OpenedBackup::Part> PartEntries(const std::vector<std::unique_ptr<OpenedForStatement>> &opened,
												   const BackupParts &parts) {
	std::vector<OpenedBackup::Part> entries;
	for (size_t i = 0; i < opened.size(); i++) {
		OpenedBackup::Part part;
		part.backup = opened[i]->backup;
		part.files = parts[i].files;
		part.brought = parts[i].brought;
		entries.push_back(std::move(part));
	}
	return entries;
}

//! The differential on `diff` over `full` (opened for the statement): its own files, its entry in the
//! ObjectCache keyed by both backups' files (the full's stages its base), its chain checked.
static OpenedForStatement OpenOverlay(ClientContext &context, OpenedForStatement full,
									  const std::vector<std::string> &diff, uint32_t diff_position,
									  const BackupParts &parts) {
	// An overlay's differential follows its full's layout (spec 097 D2).
	const bool strict = full.backup->StrictLayout();
	OpenedForStatement opened;
	opened.files.reset(
		new StatementFiles(context, ByteSource::Open(context, vector<std::string>(diff.begin(), diff.end()))));
	opened.parts = OpenParts(context, parts, strict);
	auto &cache = ObjectCache::GetObjectCache(context);
	const std::string diff_key = KeyWithParts(CacheKey(*opened.files, strict, diff_position), opened.parts, parts);
	if (!full.cache_key.empty() && !diff_key.empty()) {
		opened.cache_key = "mssql_backup_overlay:" + full.cache_key + '\x1d' + diff_key;
		opened.backup = cache.Get<OpenedBackup>(opened.cache_key);
		if (opened.backup && !KeysStillHeld(context, cache, opened.cache_key, *opened.backup)) {
			opened.backup = nullptr;
		}
	}
	if (opened.backup && opened.backup->Base() != full.backup) {
		// The overlay's entry outlived the full's (each is evicted on its own) or was put by another
		// statement that opened the full meanwhile: its base is the full the overlay was built on, so the
		// statement's files of the full -- the same files, by the key -- are bound to that one, and it is
		// put back as the full's entry (review of #575): the overlay holds it anyway, so one copy of the
		// full is kept and counted, not that one unaccounted beside a second built anew.
		full.backup = opened.backup->Base();
		full.binding = BindingFor(full.backup->Headers(), *full.files);
		if (!full.cache_key.empty()) {
			PutInCache(cache, full.cache_key, full.backup);
		}
	}
	if (opened.backup) {
		AdoptParts(cache, opened.parts, *opened.backup);
	} else {
		auto headers = ReadBackupHeaders(*opened.files, diff_position);
		auto entries = PartEntries(opened.parts, parts);
		CheckDifferentialBase(full.backup->Headers(), *headers, entries);
		opened.backup = make_shared_ptr<OpenedBackup>(std::move(headers), full.backup, strict, std::move(entries));
		if (!opened.cache_key.empty()) {
			opened.backup->Reweigh();
			PutInCache(cache, opened.cache_key, opened.backup);
		}
	}
	opened.binding = BindingFor(opened.backup->Headers(), *opened.files);
	opened.base.reset(new OpenedForStatement(std::move(full)));
	LinkBindings(opened);
	return opened;
}

//! Spec 090 C2b: the statement's chain from `level` down bound to `entry`'s, level by level -- the same files at each
//! (a cached entry's key covers every file below it) --, each entry put back as its level's in the opened-file cache.
//! Stops where the two chains meet.
static void AdoptChain(ObjectCache &cache, OpenedForStatement &level, shared_ptr<OpenedBackup> entry) {
	for (OpenedForStatement *l = &level; l && entry; l = l->base.get()) {
		if (l->backup == entry) {
			break;
		}
		l->backup = entry;
		AdoptParts(cache, l->parts, *entry);
		const FileBinding *also = l->binding.also;
		l->binding = BindingFor(entry->Headers(), *l->files);
		l->binding.also = also;
		if (!l->cache_key.empty()) {
			PutInCache(cache, l->cache_key, entry);
		}
		entry = entry->Base();
	}
}

//! Spec 090 C2a: the log backup on `log` over `below` -- the version before it on a log version's path, opened for the
//! statement --: its own files, its entry in the ObjectCache keyed by every file of the path (the version below its
//! base), its place on the path checked (CheckLogOver). As a differential over its full (OpenOverlay).
static OpenedForStatement OpenLogOver(ClientContext &context, OpenedForStatement below, const LogStep &log) {
	const bool strict = below.backup->StrictLayout();
	OpenedForStatement opened;
	opened.files.reset(new StatementFiles(
		context, ByteSource::Open(context, vector<std::string>(log.paths.begin(), log.paths.end()))));
	auto &cache = ObjectCache::GetObjectCache(context);
	const std::string log_key = CacheKey(*opened.files, strict, log.position);
	if (!below.cache_key.empty() && !log_key.empty()) {
		opened.cache_key = "mssql_backup_log:" + below.cache_key + '\x1d' + log_key;
		if (!log.stop.IsZero()) {
			opened.cache_key += "stop=" + log.stop.ToDecimal();	 // spec 090 C5: another state of the same files
		}
		opened.backup = cache.Get<OpenedBackup>(opened.cache_key);
		if (opened.backup && !KeysStillHeld(context, cache, opened.cache_key, *opened.backup)) {
			opened.backup = nullptr;
		}
	}
	if (opened.backup && opened.backup->Base() != below.backup) {
		// Built over another entry of the version below (evicted since and built again, or put by another statement
		// meanwhile): the cached chain is adopted, as an overlay adopts its full's (OpenOverlay) -- each level of the
		// statement's chain bound to the cached entry's at that level (the same files, by the keys), and put back as
		// that level's entry. Building it anew would read its log again, and keep a second chain beside the one the
		// cached entry holds (spec 090 C2b, review of #814).
		AdoptChain(cache, below, opened.backup->Base());
	}
	if (!opened.backup) {
		auto headers = ReadBackupHeaders(*opened.files, log.position);
		if (!log.stop.IsZero()) {
			// Spec 090 C5: the log ends at the record it stops at, as a log backup taken there would: a transaction
			// open there is undone, and every reader of its LastLSN stops with it.
			for (auto &family : headers->families) {
				family->set.whole_last_lsn = family->set.last_lsn;
				family->set.last_lsn = log.stop;
			}
		}
		CheckLogOver((below.backup->IsLogVersion() ? *below.backup : below.backup->EndsFirst()).Headers(), *headers);
		opened.backup = make_shared_ptr<OpenedBackup>(std::move(headers), below.backup, strict);
		if (!opened.cache_key.empty()) {
			opened.backup->Reweigh();
			PutInCache(cache, opened.cache_key, opened.backup);
		}
	}
	opened.binding = BindingFor(opened.backup->Headers(), *opened.files);
	opened.base.reset(new OpenedForStatement(std::move(below)));
	opened.binding.also = &opened.base->binding;
	return opened;
}

static OpenedForStatement OpenBackupFiles(ClientContext &context, const std::vector<std::string> &paths,
										  const std::vector<std::string> &diff, bool strict_layout, uint32_t position,
										  uint32_t diff_position, const LogSteps &logs, const BackupParts &parts) {
	if (!logs.empty() || !parts.empty()) {
		// Spec 090 C2a: a log version, its log backups each over the version before it. Its files opened side by side
		// first (spec 090 C3's speed-ups, PR 3), each a request over httpfs.
		vector<std::string> all(paths.begin(), paths.end());
		all.insert(all.end(), diff.begin(), diff.end());
		for (const auto &log : logs) {
			all.insert(all.end(), log.paths.begin(), log.paths.end());
		}
		for (const auto &part : parts) {
			all.insert(all.end(), part.paths.begin(), part.paths.end());
			all.insert(all.end(), part.diff.begin(), part.diff.end());
		}
		ByteSource::OpenSideBySide(context, all);
	}
	if (!logs.empty()) {
		OpenedForStatement opened =
			OpenBackupFiles(context, paths, diff, strict_layout, position, diff_position, LogSteps(), parts);
		for (const auto &log : logs) {
			opened = OpenLogOver(context, std::move(opened), log);
		}
		return opened;
	}
	if (!diff.empty()) {
		return OpenOverlay(context,
						   OpenBackupFiles(context, paths, std::vector<std::string>(), strict_layout, position, 1),
						   diff, diff_position, parts);
	}
	OpenedForStatement opened;
	opened.files.reset(
		new StatementFiles(context, ByteSource::Open(context, vector<std::string>(paths.begin(), paths.end()))));
	opened.parts = OpenParts(context, parts, strict_layout);
	auto &cache = ObjectCache::GetObjectCache(context);
	// D9: the key (each file's path, size and version tag) is trusted alone, no header read again on a
	// hit: a file rewritten in place at the same size whose modification time reads as before is taken for
	// the cached one (owner, review of #567; documented, `mssql_backup_cache = false` the way out).
	if (BackupCacheOn(context)) {
		opened.cache_key = KeyWithParts(CacheKey(*opened.files, strict_layout, position), opened.parts, parts);
		opened.backup = cache.Get<OpenedBackup>(opened.cache_key);
		if (opened.backup && !KeysStillHeld(context, cache, opened.cache_key, *opened.backup)) {
			opened.backup = nullptr;
		}
	}
	if (opened.backup) {
		AdoptParts(cache, opened.parts, *opened.backup);
	} else {
		opened.backup = make_shared_ptr<OpenedBackup>(ReadBackupHeaders(*opened.files, position), nullptr,
													  strict_layout, PartEntries(opened.parts, parts));
		if (!opened.cache_key.empty()) {
			opened.backup->Reweigh();
			PutInCache(cache, opened.cache_key, opened.backup);
		}
	}
	opened.binding = BindingFor(opened.backup->Headers(), *opened.files);
	LinkBindings(opened);
	return opened;
}

//! The entries under `opened` -- its bases', its parts' -- measured again and put back where their measure changed.
static void WeighBelow(ObjectCache &cache, const OpenedForStatement &opened) {
	for (const OpenedForStatement *level = &opened; level; level = level->base.get()) {
		if (level != &opened && !level->cache_key.empty() && level->backup->Reweigh()) {
			PutInCache(cache, level->cache_key, level->backup);
		}
		for (const auto &part : level->parts) {
			if (!part->cache_key.empty() && part->backup->Reweigh()) {
				PutInCache(cache, part->cache_key, part->backup);
			}
			WeighBelow(cache, *part);
		}
	}
}

//! The shared stages of the backup `catalog->opened` opened, built now when they are not, into `catalog`.
static void TakeStages(ClientContext &context, OpenedCatalog &catalog) {
	auto &opened = catalog.opened;
	BindFiles bound(opened.binding);
	// Spec 097 task 6: an attached backup as its ATTACH said; a call's under the setting, where the opened-file cache
	// keeps what the sweep placed (a backup opened anew each call would be read whole each call).
	try {
		opened.backup->EnsureTables(
			context, opened.sweep >= 0 ? opened.sweep > 0 : !opened.cache_key.empty() && SweepSetting(context));
	} catch (LeftOutPageError &) {
		// The statement may go on without the catalog (a log's listing): a tail's summary read on the way (row
		// versions) is the cache's reservation from here, as StatementTail's. Its base's too, built first.
		for (const OpenedForStatement *level = &opened; level; level = level->base.get()) {
			if (!level->cache_key.empty() && level->backup->HoldsReservations()) {
				PutInCache(ObjectCache::GetObjectCache(context), level->cache_key, level->backup);
			}
		}
		throw;
	}
	// What it holds grows as statements read it (the stages just built, the searches' samples, GAM
	// intervals, the units' page lists): measured at every open, outside the cache's lock, and put
	// again when it changed, the reservation being taken at a Put.
	if (!opened.cache_key.empty() && opened.backup->Reweigh()) {
		PutInCache(ObjectCache::GetObjectCache(context), opened.cache_key, opened.backup);
	}
	// A differential's full: its stages were built through the overlay, and grow as its reads search it. Spec 090 C2b
	// (review of #820): a log version's every level down to its base -- one built during this version's recovery (its
	// index, its carried pages' headers) is reweighed here or never.
	WeighBelow(ObjectCache::GetObjectCache(context), opened);
	catalog.headers = &opened.backup->Headers();
	catalog.pages = &opened.backup->Pages();
	catalog.tables = &opened.backup->Tables();
	catalog.unit_pages = &opened.backup->UnitPages();
}

void SayUnresolvedRows(ClientContext &context, const OpenedCatalog &catalog, const std::string &why) {
	if (!why.empty() && FuzzyModeOf(context, catalog.fuzzy, "mssql backup") != FuzzyMode::Ignore) {
		DUCKDB_LOG_WARNING(context,
						   "backup file \"%s\": rows of aborted transactions (accelerated database recovery) may be "
						   "read as the pages have them: %s",
						   catalog.headers->Path(catalog.headers->families.front()->file).c_str(), why.c_str());
	}
}

//! Accelerated database recovery: a catalog row whose earlier version was not found, or an aborted transactions' list
//! not known, said once a statement: the tables may then be described, and read, as an aborted transaction left them.
static void SayUnresolved(ClientContext &context, OpenedCatalog &catalog, const std::string &fuzzy) {
	catalog.fuzzy = fuzzy;
	SayUnresolvedRows(context, catalog, catalog.pages->store->Unresolved());
}

std::unique_ptr<OpenedCatalog> OpenAttachedCatalog(ClientContext &context, const AttachedBackup &attached,
												   int8_t call_validate, const std::string &fuzzy) {
	std::unique_ptr<OpenedCatalog> catalog(new OpenedCatalog());
	catalog->opened = OpenAttached(context, attached, call_validate);
	TakeStages(context, *catalog);
	// The copy's model, as the copy's tables TakeStages gave; RecoverCatalog turns to the final one.
	catalog->model = attached.copied_model ? attached.copied_model : attached.model;
	catalog->attached_final = attached.copied_model ? attached.model : nullptr;
	catalog->wants_schema = attached.wants_schema;
	catalog->objects = attached.objects;
	SayUnresolved(context, *catalog, fuzzy.empty() ? AttachedFuzzy(context, attached.name) : fuzzy);
	return catalog;
}

void FilterModel(CatalogModel &model,
				 const std::shared_ptr<const std::function<bool(const std::string &, const std::string &)>> &objects,
				 const std::function<bool(const std::string &)> &wants_schema) {
	if (objects) {
		const auto &wants = *objects;
		auto out_t = [&](const CatalogTable &t) { return !wants(t.schema_name, t.name); };
		model.tables.erase(std::remove_if(model.tables.begin(), model.tables.end(), out_t), model.tables.end());
		model.indexed_views.erase(std::remove_if(model.indexed_views.begin(), model.indexed_views.end(), out_t),
								  model.indexed_views.end());
		model.views.erase(std::remove_if(model.views.begin(), model.views.end(),
										 [&](const CatalogView &v) { return !wants(v.schema_name, v.name); }),
						  model.views.end());
	}
	if (wants_schema) {
		model.schemas.erase(std::remove_if(model.schemas.begin(), model.schemas.end(),
										   [&](const CatalogSchema &s) { return !wants_schema(s.name); }),
							model.schemas.end());
	}
}

std::shared_ptr<const CatalogModel> WholeModel(const OpenedCatalog &catalog, const std::string &what) {
	BindFiles bound(catalog.Binding());	 // the model reads the catalog's pages
	auto model = std::make_shared<CatalogModel>();
	try {
		*model = BuildCatalogModel(
			*catalog.pages->store, *catalog.tables,
			[](const SqlVariant &v, const std::string &what) { (void)SqlVariantValue(v, what); }, CatalogScope());
	} catch (FormatError &e) {
		throw FormatError(what + ": " + WithoutPrefix(e));
	}
	return model;
}

std::unique_ptr<OpenedCatalog> OpenBackupCatalog(ClientContext &context, const std::vector<std::string> &paths_p,
												 bool with_model, const CatalogScope &scope,
												 const std::vector<std::string> &diff_p, const BackupAt &at,
												 const LogSteps &logs_p, const std::string &fuzzy,
												 const BackupParts &parts_p) {
	FileValidationScope validation(at.validate_cache);	// PR 3b: the call's, over an outer one
	std::vector<std::string> paths = paths_p;
	std::vector<std::string> diff = diff_p;
	RequireSetPositions(diff, at, nullptr);
	if (paths.size() == 1) {
		auto attached = FindAttachedBackup(context, paths.front(), at);
		if (attached) {
			if (!diff.empty()) {
				throw InvalidInputException("mssql backup: %s is an attached backup: give diff := to its ATTACH",
											attached->name);
			}
			RequireSetPositions(diff, at, attached.get());
			RequireAttachedLayout(context, *attached, paths.front(), at);
			return OpenAttachedCatalog(context, *attached, at.validate_cache, fuzzy);
		}
	}
	std::unique_ptr<OpenedCatalog> catalog(new OpenedCatalog());
	if (at.IsSet()) {
		LogSteps logs;
		const auto chosen = PathsOfVersion(context, paths, diff, logs, at);
		catalog->opened = OpenBackupFiles(context, paths, diff, StrictLayoutOf(context, at), chosen.position,
										  chosen.diff_position, logs, PartsOf(chosen.version));
		CheckVersionFiles(*catalog->opened.backup, chosen.history, chosen.version, chosen.name, false);
	} else {
		catalog->opened = OpenBackupFiles(context, paths, diff, StrictLayoutOf(context, at), at.position,
										  at.diff_position, logs_p, parts_p);
		WarnUnnamedSets(context, catalog->opened, at, paths);
	}
	TakeStages(context, *catalog);
	auto model = std::make_shared<CatalogModel>();
	catalog->model = model;
	if (with_model) {
		BindFiles bound(catalog->Binding());  // the model reads the catalog's pages
		try {
			// A boundary decodes when the value mssql_backup_tables would give it does: one verdict, the
			// model's (review of #551).
			*model = BuildCatalogModel(
				*catalog->pages->store, *catalog->tables,
				[](const SqlVariant &v, const std::string &what) { (void)SqlVariantValue(v, what); }, scope);
		} catch (FormatError &e) {
			ThrowNamed(e, "backup file \"" + paths.front() + "\"" +
							  (diff.empty() ? std::string() : " with the differential \"" + diff.front() + "\"") +
							  ": ");
		}
	}
	SayUnresolved(context, *catalog, fuzzy);
	return catalog;
}

std::shared_ptr<AttachedBackup> OpenAttachedBackup(
	ClientContext &context, const std::string &name, const std::vector<std::string> &paths,
	std::function<bool(const std::string &schema)> wants_schema,
	std::function<bool(const std::string &schema, const std::string &object)> wants_object,
	const std::vector<std::string> &diff, bool strict_layout, bool layout_given, bool recovery, bool sweep,
	uint32_t position, uint32_t diff_position, const LogSteps &logs, int8_t validate_cache, const BackupParts &parts) {
	// PR 3b: the ATTACH's -- unless the call that opens this version named its own (review: a version first read by a
	// call is opened as the call says; the version keeps the ATTACH's for every later statement).
	FileValidationScope validation(CurrentFileValidation() >= 0 ? int8_t(-1) : validate_cache);
	if (!logs.empty() && !recovery) {
		// Spec 090 C2a (owner, 2026-12-18): a log version's state is its path's recovered; never its base's copy.
		throw FormatError("a log version is read under recovery only (ATTACH ... recovery true)");
	}
	auto attached = std::make_shared<AttachedBackup>();
	attached->name = name;
	attached->layout_given = layout_given;
	attached->sweep = sweep;
	attached->validate_cache = validate_cache;
	attached->wants_schema = std::move(wants_schema);
	OpenedForStatement opened =
		OpenBackupFiles(context, paths, diff, strict_layout, position, diff_position, logs, parts);
	BindFiles bound(opened.binding);
	opened.backup->EnsureTables(context, sweep);
	if (!opened.cache_key.empty() && opened.backup->Reweigh()) {
		PutInCache(ObjectCache::GetObjectCache(context), opened.cache_key, opened.backup);
	}
	CatalogScope scope;
	if (wants_object) {
		scope.objects = std::make_shared<const std::function<bool(const std::string &, const std::string &)>>(
			std::move(wants_object));
	}
	auto model = std::make_shared<CatalogModel>();
	try {
		const BoundaryCheck check = [](const SqlVariant &v, const std::string &what) {
			(void)SqlVariantValue(v, what);
		};
		// A backup whose tail recovery refuses -- a TDE log, a tail not read whole, a final catalog that does not read
		// -- is described by the copy's catalog, as before PR 2: the ATTACH succeeds and what reads it under recovery
		// is refused by name, with why (review of #738: the ATTACH itself failed).
		std::shared_ptr<CatalogModel> whole;
		std::shared_ptr<const RecoveredBackup> stage;
		if (recovery) {
			whole = std::make_shared<CatalogModel>(
				BuildCatalogModel(*opened.backup->Pages().store, opened.backup->Tables(), check, CatalogScope()));
			try {
				stage = StatementRecovered(context, opened, *whole);
			} catch (FileChangedError &) {
				throw;
			} catch (FormatError &) {
				if (!logs.empty()) {
					// Spec 090 C2a: a log version has no copy's catalog of its own time to fall back to.
					throw;
				}
				stage = nullptr;  // kept by the entry, said again where a statement asks for recovery
			}
		}
		if (stage) {
			// Spec 090 PR 2: the final catalog (recovered over the copies' whole model), less what the filters leave
			// out -- the objects the ATTACH keeps, as a model built for its scope holds them; the copy's beside it, for
			// a call's recovery := false.
			*model = *stage->model;
			FilterModel(*model, scope.objects, nullptr);
			std::unordered_map<int32_t, const CatalogTable *> copied;
			for (const auto &c : whole->tables) {
				copied.emplace(c.object_id, &c);
			}
			CopiedModel copy(whole);  // RecoveryStatus' JudgeAsCopied (#813): the copy's whole model, built above
			for (const auto &t : model->tables) {
				auto c = copied.find(t.object_id);
				// Only where the copy's description is not the final one does the verdict change the entry: a table
				// alike in both is described the same either way, and not recovered here (review: ATTACH recovered
				// every table).
				if (c != copied.end() && !SameDescription(*c->second, t) &&
					RecoveryStatus(context, opened, stage, t, copy) != "recovered") {
					CatalogTable as_copied = *c->second;
					as_copied.schema_name = t.schema_name;
					as_copied.name = t.name;
					attached->read_as_copied.emplace(t.object_id, std::move(as_copied));
				}
			}
			FilterModel(*whole, scope.objects, attached->wants_schema);
			attached->copied_model = std::move(whole);
		} else {
			*model = BuildCatalogModel(*opened.backup->Pages().store, opened.backup->Tables(), check, scope);
		}
	} catch (FormatError &e) {
		throw FormatError("backup file \"" + paths.front() + "\"" +
						  (diff.empty() ? std::string() : " with the differential \"" + diff.front() + "\"") +
						  (logs.empty() ? std::string()
										: " and the log backups to \"" +
											  BackupSetName(logs.back().paths.front(), logs.back().position) + "\"") +
						  ": " + WithoutPrefix(e));
	}
	// The schemas a listing of the attached backup shows are the filter's too.
	FilterModel(*model, nullptr, attached->wants_schema);
	attached->backup = opened.backup;
	attached->cache_key = opened.cache_key;
	attached->objects = scope.objects;
	attached->model = std::move(model);
	return attached;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
