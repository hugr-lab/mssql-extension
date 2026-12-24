#include "backup/backup_set.hpp"

#include "backup/backup_bytes.hpp"

#include <cstdio>
#include <cstring>

namespace duckdb {
namespace mssql {
namespace backup {

// The trailer MQCI stream is a few KB (2.9 KB seen); bounded so a corrupt length cannot allocate.
static constexpr size_t MAX_HEADER_STREAM = 1 << 20;
// The RAID stream of TAPE: 32 bytes seen.
static constexpr size_t MAX_RAID_STREAM = 4096;
// The SCIN fields read below end at +288.
static constexpr size_t SCIN_MIN = 288;
// CompressedBackupSize, a u64 past the fixed part (444-byte SCIN records in 2025; a shorter one has none).
static constexpr size_t SCIN_COMPRESSED_SIZE_AT = 344;
// The backup's type as msdb.backupset.type's letter (spec 085 § Rules, SCIN +87; E25: D full, I differential, L log;
// F / G file and P / Q partial as msdb documents them).
static constexpr size_t SCIN_TYPE_AT = 87;
// An SFIN's fixed part ends at +202 (UniqueId).
static constexpr size_t SFIN_MIN = 202;
static constexpr uint32_t SFIN_REMOVED = 0x20;
static constexpr uint32_t SFIN_PRESENT = 0x4;
static constexpr uint32_t SFIN_READ_ONLY = 0x40;
static constexpr size_t SFIN_READ_ONLY_LSN_AT = 274;
// Spec 087 D10: a TDE data file's DEK in its SFIN (DatabaseFile::tde).
static constexpr size_t SFIN_TDE_AT = 452;

std::string Lsn::ToDecimal() const {
	if (IsZero()) {
		return "0";
	}
	char buf[48];
	snprintf(buf, sizeof(buf), "%u%010u%05u", vlf, block, static_cast<unsigned>(slot));
	// A VLF of 0 would print a leading 0 before the block's digits: the number has none.
	const char *digits = buf;
	while (digits[0] == '0' && digits[1] != '\0') {
		digits++;
	}
	return digits;
}

bool Lsn::operator<=(const Lsn &other) const {
	if (vlf != other.vlf) {
		return vlf < other.vlf;
	}
	if (block != other.block) {
		return block < other.block;
	}
	return slot <= other.slot;
}

bool Guid::IsZero() const {
	for (auto b : bytes) {
		if (b != 0) {
			return false;
		}
	}
	return true;
}

std::string Guid::ToString() const {
	const auto &b = bytes;
	char buf[40];
	snprintf(buf, sizeof(buf), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[3], b[2], b[1],
			 b[0], b[5], b[4], b[7], b[6], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
	return buf;
}

std::string MtfDate::ToString() const {
	char buf[32];
	snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d", year, month, day, hour, minute, second);
	return buf;
}

std::vector<const DatabaseFile *> BackupSetHeader::AbsentDataFiles() const {
	std::vector<const DatabaseFile *> absent;
	for (const auto &f : files) {
		if (f.type != 'L' && !f.present && !f.marked_removed) {
			absent.push_back(&f);
		}
	}
	return absent;
}

static bool IsPartialLetter(char letter) {
	return letter == 'P' || letter == 'Q';
}

//! "a partial backup: it carries p1 (PRIMARY), ..., not the database's other data files (...)".
static std::string CarriedText(const BackupSetHeader &set) {
	std::string carried, left_out;
	for (const auto &f : set.files) {
		if (f.type == 'L' || f.marked_removed) {
			continue;
		}
		std::string &list = f.present ? carried : left_out;
		list +=
			(list.empty() ? "" : ", ") + f.logical_name + " (" +
			(f.filegroup_name.empty() ? std::string("filegroup ") + std::to_string(f.filegroup_id) : f.filegroup_name) +
			")";
	}
	return "a " + BackupTypeName(set) + " backup: it carries " +
		   (carried.empty() ? std::string("no data file") : carried) + ", not the database's other data files (" +
		   left_out + ")";
}

std::string BackupSetHeader::NotWholeDatabase() const {
	if (kind == BackupKind::Log || AbsentDataFiles().empty()) {
		return std::string();
	}
	return CarriedText(*this) + ", so it is no state of the whole database";
}

std::string BackupSetHeader::NoCatalog() const {
	if (kind == BackupKind::Log) {
		return std::string();
	}
	for (const DatabaseFile *f : AbsentDataFiles()) {
		if (f->file_id == 1) {
			return CarriedText(*this) + ": without the primary data file it holds no catalog of its tables";
		}
	}
	return std::string();
}

std::string BackupTypeName(const BackupSetHeader &set) {
	if (set.kind != BackupKind::Log && (IsPartialLetter(set.type_letter) || !set.AbsentDataFiles().empty() ||
										set.type_letter == 'F' || set.type_letter == 'G')) {
		const std::string name = IsPartialLetter(set.type_letter) ? "partial" : "file";
		return set.kind == BackupKind::Differential ? name + " differential" : name;
	}
	return BackupKindName(set.kind);
}

const char *BackupKindName(BackupKind kind) {
	switch (kind) {
	case BackupKind::Full:
		return "full";
	case BackupKind::Differential:
		return "differential";
	default:
		return "log";
	}
}

const char *RecoveryModelName(RecoveryModel model) {
	switch (model) {
	case RecoveryModel::Simple:
		return "SIMPLE";
	case RecoveryModel::BulkLogged:
		return "BULK_LOGGED";
	default:
		return "FULL";
	}
}

const Guid &BackupSetHeader::FirstRecoveryForkId() const {
	return HasForkPoint() ? parent_fork_id : recovery_fork_id;
}

bool BackupSetHeader::HasForkPoint() const {
	// A log backup whose first LSN is not past the fork point spans it (one case, spec 085 § Rules).
	return kind == BackupKind::Log && !fork_point_lsn.IsZero() && !first_lsn.IsZero() && first_lsn <= fork_point_lsn;
}

static Lsn ReadLsn(const ByteReader &r, size_t at) {
	Lsn lsn;
	lsn.vlf = r.U32(at);
	lsn.block = r.U32(at + 4);
	lsn.slot = r.U16(at + 8);
	return lsn;
}

static Guid ReadGuid(const ByteReader &r, size_t at) {
	Guid guid;
	const uint8_t *bytes = r.Bytes(at, 16);
	for (size_t i = 0; i < 16; i++) {
		guid.bytes[i] = bytes[i];
	}
	return guid;
}

static MtfDate ReadMtfDate(const ByteReader &r, size_t at) {
	const uint8_t *b = r.Bytes(at, 5);
	uint64_t v = 0;
	for (size_t i = 0; i < 5; i++) {
		v = (v << 8) | b[i];
	}
	MtfDate date;
	date.second = static_cast<int>(v & 0x3F);
	v >>= 6;
	date.minute = static_cast<int>(v & 0x3F);
	v >>= 6;
	date.hour = static_cast<int>(v & 0x1F);
	v >>= 5;
	date.day = static_cast<int>(v & 0x1F);
	v >>= 5;
	date.month = static_cast<int>(v & 0x0F);
	v >>= 4;
	date.year = static_cast<int>(v & 0x3FFF);
	return date;
}

//! An MTF tape address at `at` of a block: u16 size, u16 offset from the block's start.
static std::string ReadTapeString(const ByteReader &block, size_t at, uint8_t string_type) {
	const uint16_t size = block.U16(at);
	const uint16_t offset = block.U16(at + 2);
	if (size == 0) {
		return std::string();
	}
	const uint8_t *bytes = block.Bytes(offset, size);
	if (string_type == 2) {
		return Utf16LeToUtf8(bytes, size);
	}
	if (string_type != 1) {
		block.Fail(at, "a string of type " + std::to_string(string_type) +
						   ", neither ANSI (1) nor UTF-16 (2): a string type the reader does not know");
	}
	// Type 1: ANSI, read as Windows-1252 (its 0x80-0x9F are not Latin-1's C1 controls), trailing
	// NULs dropped; the five bytes 1252 leaves unassigned become U+FFFD.
	static const uint16_t CP1252_80[32] = {0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
										   0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0xFFFD, 0x017D, 0xFFFD,
										   0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
										   0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0xFFFD, 0x017E, 0x0178};
	std::string out;
	size_t n = size;
	while (n > 0 && bytes[n - 1] == 0) {
		n--;
	}
	for (size_t i = 0; i < n; i++) {
		const uint8_t c = bytes[i];
		uint8_t units[2];
		const uint32_t cp = (c >= 0x80 && c < 0xA0) ? CP1252_80[c - 0x80] : c;
		units[0] = static_cast<uint8_t>(cp & 0xFF);
		units[1] = static_cast<uint8_t>(cp >> 8);
		out += Utf16LeToUtf8(units, 2);
	}
	return out;
}

//! A UTF-16LE string of a trailer record: a descriptor (u16 byte length, u16 offset) at `at`.
static std::string ReadRecordString(const ByteReader &record, size_t at) {
	const uint16_t size = record.U16(at);
	const uint16_t offset = record.U16(at + 2);
	if (size == 0) {
		return std::string();
	}
	return Utf16LeToUtf8(record.Bytes(offset, size), size);
}

static const MtfBlock &Require(const RandomAccess &file, const MtfLayout &layout, const char *type) {
	auto block = layout.Find(type);
	if (!block) {
		throw FormatError("backup file \"" + file.Name() + "\" has no " + type + " block");
	}
	return *block;
}

//! The MQCI stream of `block` (the trailer's MSLS, or the MSCI before the data) into `set`: its SFGI
//! and SFIN records, and in the trailer (`trailer`) its SCIN, which it must hold.
static void ReadTrailer(const RandomAccess &file, const MtfBlock &block, BackupSetHeader &set, bool trailer = true) {
	auto stream = block.Stream("MQCI");
	if (!stream) {
		throw FormatError("backup file \"" + file.Name() + "\": its " + block.type + " block carries no MQCI stream");
	}
	auto data = ReadStreamData(file, *stream, MAX_HEADER_STREAM);
	ByteReader mqci(data.data(), data.size(), trailer ? "the trailer MQCI stream" : "the MSCI block's MQCI stream",
					stream->data_offset);
	size_t at = 0;
	std::vector<std::pair<uint32_t, std::string>> filegroups;
	bool scin = false;
	while (at < mqci.Size()) {
		const std::string tag(reinterpret_cast<const char *>(mqci.Bytes(at, 4)), 4);
		const uint32_t length = mqci.U32(at + 4);
		if (length < 8) {
			mqci.Fail(at, "a " + tag + " record of " + std::to_string(length) + " bytes");
		}
		auto record = mqci.Sub(at, length, "a trailer record");
		if (tag == "SCIN" && trailer) {
			if (length < SCIN_MIN) {
				mqci.Fail(at, "a SCIN record of " + std::to_string(length) + " bytes, shorter than its fixed part");
			}
			if (length >= SCIN_COMPRESSED_SIZE_AT + 8) {
				set.compressed_backup_size = record.U64(SCIN_COMPRESSED_SIZE_AT);
				set.has_compressed_backup_size = true;
			}
			// The kind as the server records it. The streams tell it apart only while a log backup has no data
			// stream, and one whose log holds bulk-logged changes carries their extents as one (E25: it read as a
			// full). An unknown letter leaves the streams' kind.
			set.type_letter = static_cast<char>(record.U8(SCIN_TYPE_AT));
			switch (set.type_letter) {
			case 'D':
			case 'F':
			case 'P':
				set.kind = BackupKind::Full;
				set.kind_recorded = true;
				break;
			case 'I':
			case 'G':
			case 'Q':
				set.kind = BackupKind::Differential;
				set.kind_recorded = true;
				break;
			case 'L':
				set.kind = BackupKind::Log;
				set.kind_recorded = true;
				break;
			default:
				set.type_letter = 0;
				break;
			}
			set.server_version = record.U32(24);
			set.compatibility_level = record.U8(91);
			set.database_version = record.U16(94);
			set.recorded_backup_size = record.U64(96);
			set.collation_info = record.U32(216);
			set.collation_sort_id = record.U8(220);
			set.database_name = ReadRecordString(record, 104);
			set.server_name = ReadRecordString(record, 108);
			set.first_lsn = ReadLsn(record, 32);
			set.last_lsn = ReadLsn(record, 42);
			set.checkpoint_lsn = ReadLsn(record, 52);
			set.database_backup_lsn = ReadLsn(record, 62);
			set.database_creation_date = ReadMtfDate(record, 72);
			set.backup_start_date = ReadMtfDate(record, 77);
			set.backup_finish_date = ReadMtfDate(record, 82);
			set.binding_id = ReadGuid(record, 124);
			set.recovery_fork_id = ReadGuid(record, 156);
			set.fork_point_lsn = ReadLsn(record, 172);
			set.parent_fork_id = ReadGuid(record, 184);
			set.family_guid = ReadGuid(record, 224);
			// HEADERONLY's Flags at +8 (its low 16 bits; measured on every committed sample that has the record):
			// 0x01 HasBulkLoggedData, 0x10 HasBackupChecksums, 0x80 HasIncompleteMetaData (chain_damaged), 0x100 a
			// tail-log backup WITH NORECOVERY, 0x400 COPY_ONLY (chain_shapes); 0x20 IsDamaged as documented.
			const uint32_t flags = record.U32(8);
			set.has_bulk_logged_data = (flags & 0x01) != 0;
			set.is_damaged = (flags & 0x20) != 0;
			set.has_incomplete_metadata = (flags & 0x80) != 0;
			const uint8_t model = record.U8(244);
			set.recovery_model = (model & 0x08)	  ? RecoveryModel::Simple
								 : (model & 0x04) ? RecoveryModel::BulkLogged
												  : RecoveryModel::Full;
			if (set.kind == BackupKind::Differential) {
				// Its own base, HEADERONLY's DifferentialBaseGUID. +200 is the database's last full, another set where
				// the files were backed up by themselves since (FILEGROUP, READ_WRITE_FILEGROUPS; not COPY_ONLY):
				// RESTORE refuses the differential over that full (3136, measured on 2017 and 2022). Both are zero, as
				// HEADERONLY's are NULL, where its files have different bases (each file's own is in its SFIN; E12).
				set.differential_base_guid = ReadGuid(record, 272);
				set.differential_base_lsn = ReadLsn(record, 260);
			}
			scin = true;
		} else if (tag == "SFGI") {
			filegroups.emplace_back(record.U32(12), ReadRecordString(record, 16));
		} else if (tag == "SFIN") {
			if (length < SFIN_MIN) {
				mqci.Fail(at, "an SFIN record of " + std::to_string(length) + " bytes, shorter than its fixed part");
			}
			DatabaseFile f;
			// Flags at +8: 0x20 on a file emptied and removed in the files fixture (2022); a hint, not
			// a fact (DatabaseFile::marked_removed).
			f.marked_removed = (record.U32(8) & SFIN_REMOVED) != 0;
			f.present = (record.U32(8) & SFIN_PRESENT) != 0;
			f.file_id = record.U32(20);
			const uint32_t type = record.U32(28);
			// Spec 101 part 2 (E4): 7 is a memory-optimized filegroup's container (FILELISTONLY's S, file id 65537
			// on 2022 and 2025), its content the PH6S block's tree, not pages.
			if (type != 1 && type != 2 && type != 7) {
				record.Fail(28, "file " + std::to_string(f.file_id) + " has type " + std::to_string(type) +
									", not data (1), log (2) or a container (7): a file type the reader does not know");
			}
			f.type = type == 1 ? 'D' : type == 2 ? 'L' : 'S';
			f.filegroup_id = record.U32(36);
			f.size_bytes = record.U64(40);
			f.logical_name = ReadRecordString(record, 48);
			f.physical_name = ReadRecordString(record, 52);
			f.max_size_bytes = record.U64(86);
			f.create_lsn = ReadLsn(record, 138);
			f.unique_id = ReadGuid(record, 186);
			f.differential_base_guid = ReadGuid(record, 170);
			if ((record.U32(8) & SFIN_READ_ONLY) != 0 && length >= SFIN_READ_ONLY_LSN_AT + 10) {
				f.read_only_lsn = ReadLsn(record, SFIN_READ_ONLY_LSN_AT);
			}
			// The DEK at +452 was measured on 2025 only (D10): a record that does not hold one in that form is
			// read as naming none (review of 087), never refused -- the boot page names the DEK too (ApplyTde).
			const uint32_t wrapped = length >= SFIN_TDE_AT + 28 ? record.U32(SFIN_TDE_AT + 24) : 0;
			if (length >= SFIN_TDE_AT + 28 && record.U32(SFIN_TDE_AT) == 20 && wrapped >= 128 && wrapped <= 1024 &&
				SFIN_TDE_AT + 28 + wrapped <= length) {
				f.tde = true;
				std::memcpy(f.tde_thumbprint.data(), record.Bytes(SFIN_TDE_AT + 4, 20), 20);
				const uint8_t *blob = record.Bytes(SFIN_TDE_AT + 28, wrapped);
				f.wrapped_dek.assign(blob, blob + wrapped);
			}
			set.files.push_back(std::move(f));
		}
		at += length;
	}
	if (trailer && !scin) {
		throw FormatError("backup file \"" + file.Name() + "\": its trailer MQCI stream has no SCIN record");
	}
	for (auto &f : set.files) {
		for (const auto &fg : filegroups) {
			if (f.filegroup_id != 0 && fg.first == f.filegroup_id) {
				f.filegroup_name = fg.second;
			}
		}
		if (f.filegroup_id == 1) {
			// The primary filegroup (data space 1) is PRIMARY, as FILELISTONLY names it, whatever the SFGI record says:
			// a tail-log backup with incomplete metadata names it DEFAULT (spec 090 C4b-2, chain_damaged's cdm_tail).
			f.filegroup_name = "PRIMARY";
		}
	}
}

void ReadMediaFields(const RandomAccess &file, const MtfLayout &layout, BackupSetHeader &set) {
	const auto &tape = Require(file, layout, "TAPE");
	ByteReader tape_header(tape.header.data(), tape.header.size(), "the TAPE block", tape.offset);
	set.media_family_id = tape_header.U32(52);
	if (auto raid = tape.Stream("RAID")) {
		auto data = ReadStreamData(file, *raid, MAX_RAID_STREAM);
		ByteReader r(data.data(), data.size(), "the TAPE block's RAID stream", raid->data_offset);
		set.media_set_guid = ReadGuid(r, 0);
		// u16, as E2 checked against LABELONLY: the u16 after it is 1 in every sample; read
		// as one u32 the two said 65537 for a single family.
		set.family_count = r.U16(20);
		set.family_sequence_number = r.U16(24);
	}
}

bool ReadSsetIdentity(const uint8_t *bytes, size_t size, Guid &guid, uint32_t &position) {
	static constexpr size_t CHECKSUM_AT = 50;
	static constexpr size_t GUID_AT = 100;
	if (size < GUID_AT + 16 || std::memcmp(bytes, "SSET", 4) != 0) {
		return false;
	}
	ByteReader r(bytes, size, "an SSET block", 0);
	if (MtfChecksum(bytes, CHECKSUM_AT) != r.U16(CHECKSUM_AT)) {
		return false;
	}
	guid = ReadGuid(r, GUID_AT);
	position = r.U16(62);
	return true;
}

void RequireStripedIfStreamless(const std::string &file_name, const BackupSetHeader &set) {
	// oluies's review of #821 (a nit): the trailer's L is taken for a file with no log stream because a striped log
	// backup's later families can hold no unit of it; a set of one family has nowhere else to keep its log.
	if (set.streamless && set.family_count < 2) {
		throw FormatError("backup file \"" + file_name +
						  "\" is a log backup (its trailer says L) with no log stream (MQTL), and not a family of a "
						  "striped set (its media set's family count is " +
						  std::to_string(set.family_count) + "): no file holds its log");
	}
}

//! A BACKUP ... WITH INIT (or FORMAT) over a file that is there writes from its start and leaves the old file's end
//! until it finishes (measured, 2022): read meanwhile, the blocks of two backups of one layout make one that walks
//! whole, the new one's backup set GUID (SSET) beside the old one's LSNs and dates (the trailer). The SSET's date is
//! the trailer's BackupStartDate in every finished backup measured (1,600 sets of 2017 - 2025: plain, compressed,
//! encrypted, striped, appended), to the second. A head with no date is not judged.
static void RequireOneBackup(const RandomAccess &file, const MtfDate &head, const BackupSetHeader &set) {
	if (head.IsZero() || set.backup_start_date.IsZero() || head.ToString() == set.backup_start_date.ToString()) {
		return;
	}
	throw FormatError("backup file \"" + file.Name() + "\": its start is of a backup begun at " + head.ToString() +
					  " (backup set " + set.backup_set_guid.ToString() + "), its end of one begun at " +
					  set.backup_start_date.ToString() +
					  ": a backup still being written, or copied, over an older file");
}

BackupSetHeader ReadBackupSet(const RandomAccess &file, const MtfLayout &layout) {
	BackupSetHeader set;
	set.soft_filemark_bytes = layout.soft_filemark_bytes;

	// A compressed container's data set has no TAPE: its media fields are read from the
	// container's header (ReadContainerTape, ReadMediaFields) by the caller.
	if (layout.has_tape) {
		ReadMediaFields(file, layout, set);
	}

	const auto &sset = Require(file, layout, "SSET");
	ByteReader s(sset.header.data(), sset.header.size(), "the SSET block", sset.offset);
	set.sset_attributes = s.U32(52);
	// 0x8 marks a differential; a full and a log backup both carry 0x4, and a log backup is the one
	// with no data stream (no MSDA block, spec 085 § Rules, MTF) -- unless its log holds bulk-logged
	// changes, whose extents it carries as one. The trailer's SCIN letter settles it (ReadTrailer).
	bool has_log_stream = false;
	for (const auto &block : layout.blocks) {
		has_log_stream = has_log_stream || block.Stream("MQTL") != nullptr;
	}
	// Neither stream: a family of a striped log backup too short to give it a unit of its log holds the log's MSTL
	// blocks and no MQTL stream (E2; oluies's review of #821, (1)). Its trailer's letter must then say it is a log
	// backup: measured (2022), a full of a 386-page database striped over 8 and over 64 files, plain and compressed,
	// and a differential over 8 keep an MSDA block in every file; a log backup over 8 left 6 files no stream.
	bool streams_tell = true;
	if (set.sset_attributes & 0x8) {
		set.kind = BackupKind::Differential;
	} else if (layout.Find("MSDA")) {
		set.kind = BackupKind::Full;
	} else if (has_log_stream) {
		// No data stream, and a log stream: what a log backup is (its SSET carries 0x4 like a full).
		set.kind = BackupKind::Log;
	} else {
		streams_tell = false;
	}
	set.is_copy_only = (set.sset_attributes & 0x2) != 0;
	set.position = s.U16(62);
	set.backup_name = ReadTapeString(s, 64, sset.string_type);
	set.description = ReadTapeString(s, 68, sset.string_type);
	set.user_name = ReadTapeString(s, 76, sset.string_type);
	set.software_major = s.U8(93);
	set.software_minor = s.U8(94);
	set.backup_set_guid = ReadGuid(s, 100);

	if (auto volb = layout.Find("VOLB")) {
		ByteReader v(volb->header.data(), volb->header.size(), "the VOLB block", volb->offset);
		set.machine_name = ReadTapeString(v, 64, volb->string_type);
	}

	const auto &msls = Require(file, layout, "MSLS");
	set.head_filemark = set.position == 1 ? layout.soft_filemark_bytes : 0;
	if (!layout.has_tape) {
		// A compressed container's soft filemark is its block size (its media label's, which the caller puts in the
		// data set's layout: its plain SFMB one block in, the chain at two): BackupSize is the MSLS offset in the
		// data set plus it, the same rule as a family file's (MSLS - SSET + filemark, SSET at two filemarks). Not the
		// data set's length: a busy backup's MSLS block is longer than 4 KB (E3 r1: 6 KB).
		if (layout.soft_filemark_bytes == 0) {
			throw FormatError("backup file \"" + file.Name() + "\": a container's data set with no block size");
		}
		// Spec 101 (E1): the media's head filemark is the first set's alone -- a later set's BackupSize is its MSLS
		// offset in its own data set, with no filemark added.
		set.backup_size = msls.offset + set.head_filemark;
	} else {
		// MSLS - SSET, and the media's head filemark for the first set (MSLS - SSET + filemark, SSET at two
		// filemarks: MSLS less the head's). Spec 101 (E1): a later set's from its own SSET, equal to HEADERONLY's.
		if (msls.offset < sset.offset) {
			throw FormatError("backup file \"" + file.Name() + "\": its MSLS block lies before its SSET");
		}
		set.backup_size = msls.offset - sset.offset + set.head_filemark;
	}
	ReadTrailer(file, msls, set);
	RequireOneBackup(file, ReadMtfDate(s, 88), set);
	if (!streams_tell && !(set.kind_recorded && set.kind == BackupKind::Log)) {
		throw FormatError("backup file \"" + file.Name() +
						  "\" carries neither a data stream (MSDA) nor a log stream (MQTL), and its trailer does not "
						  "say it is a log backup: not a data or log backup the reader knows");
	}
	set.streamless = !streams_tell;
	// The files as the backup began: what FILELISTONLY lists. Their sizes are the start's; the
	// trailer's are the end's, larger once a file grew while the backup ran (load fixture: 46080 pages
	// at the start, 47104 at the end, FILELISTONLY 46080).
	if (auto msci = layout.Find("MSCI")) {
		if (msci->Stream("MQCI")) {
			BackupSetHeader start;
			ReadTrailer(file, *msci, start, false);
			set.start_files = std::move(start.files);
		}
	}

	for (const auto &block : layout.blocks) {
		for (const auto &stream : block.streams) {
			if (stream.id == "MQTL" && stream.length > 2) {
				// The log's bytes: a stream's 2-byte lead-in is not log (§ Rules, MTF).
				set.log_tail_bytes += stream.length - 2;
			}
		}
	}
	return set;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
