// Spec 085 task 3: WalkMtf and ReadBackupSet over a synthetic MTF image built in memory.
//
// The image has SQL Server's block sequence (TAPE + RAID, SFMB, SSET, VOLB, MSDA, MSLS with the
// trailer MQCI: SCIN, SFGI, SFIN, then SFMB), so the walk, every located field (spec 085 § Rules,
// header fields), the backup kind, the fork rule and the refusals run in CI with no sample file.
// The offsets were located against HEADERONLY / FILELISTONLY on SQL Server 2025 (task 3).

#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_mtf.hpp"
#include "backup/backup_set.hpp"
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

}  // namespace

using namespace mtf_builder;

namespace {

template <class F>
std::string ErrorOf(F f) {
	try {
		f();
	} catch (FormatError &e) {
		return e.what();
	}
	return "";
}

std::string Hex(const Guid &g) {
	return g.ToString();
}

}  // namespace

int main() {
	std::cout << "WalkMtf / ReadBackupSet (spec 085 task 3)" << std::endl;

	{
		Options o;
		auto image = BuildImage(o);
		MemoryAccess file("synthetic.bak", image.data(), image.size());
		auto layout = WalkMtf(file);
		std::string types;
		for (auto &b : layout.blocks) {
			types += b.type + " ";
		}
		Check(types == "TAPE SFMB SSET VOLB MSDA MSTL MSLS SFMB " && layout.blocks.back().end == image.size(),
			  "the walk finds every block and ends exactly at the end: " + types);
		Check(layout.soft_filemark_bytes == 4096, "the soft filemark size comes from TAPE");
		auto set = ReadBackupSet(file, layout);
		Check(set.kind == BackupKind::Full && !set.is_copy_only && set.position == 1, "a full backup, position 1");
		Check(set.backup_name == "nightly" && set.description == "a description" && set.user_name == "sa" &&
				  set.machine_name == "host-1",
			  "the SSET and VOLB strings");
		Check(set.database_name == "salesdb" && set.server_name == "srv1",
			  "the database and server names from the trailer SCIN (+104 / +108)");
		Check(set.log_tail_bytes == 4096, "the log tail: the MQTL stream's 4098 bytes less its 2-byte lead-in");
		Check(set.family_count == 2 && set.family_sequence_number == 1 && set.media_family_id == 0xA010F2F3u,
			  "the RAID stream: family 1 of 2");
		Check(set.backup_set_guid.ToString() == "23222120-2524-2726-2829-2a2b2c2d2e2f",
			  "the backup set GUID's byte order");
		Check(set.first_lsn.ToDecimal() == "47000000040000001" && set.last_lsn.ToDecimal() == "47000000048000001" &&
				  set.database_backup_lsn.ToDecimal() == "46000000010000001",
			  "the LSNs in HEADERONLY's form");
		Check(set.backup_start_date.ToString() == "2026-11-09 08:40:38" &&
				  set.backup_finish_date.ToString() == "2026-11-09 08:40:39" &&
				  set.database_creation_date.ToString() == "2026-11-09 08:40:35",
			  "the three MTF dates");
		Check(set.recovery_model == RecoveryModel::Simple, "the recovery model bit 0x08 is SIMPLE");
		Check(set.differential_base_lsn.IsZero() && set.differential_base_guid.IsZero(),
			  "a full reports no differential base");
		Check(!set.HasForkPoint() && Hex(set.FirstRecoveryForkId()) == Hex(set.recovery_fork_id),
			  "no fork: FirstRecoveryForkID is the current fork");
		Check(set.files.size() == 1 && set.files[0].logical_name == "db_data" &&
				  set.files[0].physical_name == "/data/db.mdf" && set.files[0].type == 'D' &&
				  set.files[0].filegroup_name == "PRIMARY" && set.files[0].size_bytes == 16777216 &&
				  set.files[0].max_size_bytes == 209715200,
			  "the file list from SFIN and SFGI");
		const auto msls = layout.Find("MSLS");
		Check(msls && set.backup_size == msls->offset - 4096, "BackupSize is MSLS's offset less one soft filemark");
		Check(set.start_files.empty() && !set.files[0].marked_removed,
			  "no MSCI: no start list; flags 0x04 do not mark the file removed");
	}
	{
		// The files as the backup began (MSCI) are FILELISTONLY's list only; the page reader keeps the
		// trailer's (review of #549: the start list replaced it, and a file missing from it read empty).
		Options o;
		o.msci_file_size = 8388608;
		const Bytes image = BuildImage(o);
		MemoryAccess access("msci.bak", image.data(), image.size());
		const MtfLayout layout = WalkMtf(access);
		const BackupSetHeader set = ReadBackupSet(access, layout);
		Check(set.files.size() == 1 && set.files[0].size_bytes == 16777216 && set.start_files.size() == 1 &&
				  set.start_files[0].size_bytes == 8388608 && set.start_files[0].logical_name == "db_data",
			  "MSCI's list kept apart, at the start's size; the trailer's list stays the reader's");
	}
	{
		// Flag 0x20 marks a file, it no longer drops it before the file-type check (review of #549).
		Options o;
		o.sfin_flags = 0x20;
		const Bytes image = BuildImage(o);
		MemoryAccess access("removed.bak", image.data(), image.size());
		const BackupSetHeader set = ReadBackupSet(access, WalkMtf(access));
		Check(set.files.size() == 1 && set.files[0].marked_removed, "flag 0x20 marks the file, which stays listed");
		o.sfin_type = 3;
		const Bytes bad = BuildImage(o);
		MemoryAccess bad_access("removed_bad.bak", bad.data(), bad.size());
		Check(ErrorOf([&]() {
				  ReadBackupSet(bad_access, WalkMtf(bad_access));
			  }).find("a file type the reader does not know") != std::string::npos,
			  "and a marked file of an unknown type is still refused");
	}
	{
		Options o;
		o.sset_attributes = 0x8;
		auto image = BuildImage(o);
		MemoryAccess file("diff.bak", image.data(), image.size());
		auto set = ReadBackupSet(file, WalkMtf(file));
		Check(set.kind == BackupKind::Differential && set.differential_base_lsn.ToDecimal() == "46000000010000001" &&
				  !set.differential_base_guid.IsZero(),
			  "a differential reports its base from SCIN +260 / +200");
	}
	{
		Options o;
		o.with_msda = false;
		o.forked = true;
		auto image = BuildImage(o);
		MemoryAccess file("log.trn", image.data(), image.size());
		auto set = ReadBackupSet(file, WalkMtf(file));
		Check(set.kind == BackupKind::Log, "a backup with no MSDA is a log backup (its SSET also carries 0x4)");
		Check(set.HasForkPoint() && Hex(set.FirstRecoveryForkId()) == Hex(set.parent_fork_id) &&
				  set.fork_point_lsn.ToDecimal() == "47000000040000001",
			  "a log backup whose first LSN is the fork point spans the fork");
	}
	{
		// The trailer's type letter decides (E25): a log backup whose log holds bulk-logged changes carries their
		// extents as an MSDA block, and its SSET says 0x4 as a full's does.
		Options o;
		o.type_letter = 'L';
		auto image = BuildImage(o);
		MemoryAccess file("bulk.trn", image.data(), image.size());
		auto set = ReadBackupSet(file, WalkMtf(file));
		Check(set.kind == BackupKind::Log && BackupTypeName(set) == "log",
			  "a backup with an MSDA block and SCIN's letter L is a log backup");
		o.type_letter = 'I';
		image = BuildImage(o);
		MemoryAccess diff("diff_letter.bak", image.data(), image.size());
		set = ReadBackupSet(diff, WalkMtf(diff));
		Check(set.kind == BackupKind::Differential && set.differential_base_lsn.ToDecimal() == "46000000010000001",
			  "the letter I makes a differential, its base read from SCIN, with no SSET 0x8");
		o.type_letter = 'D';
		o.sset_attributes = 0x8;
		image = BuildImage(o);
		MemoryAccess full("full_letter.bak", image.data(), image.size());
		set = ReadBackupSet(full, WalkMtf(full));
		Check(set.kind == BackupKind::Full && set.differential_base_lsn.IsZero(), "the letter D wins over SSET 0x8");
		o.type_letter = 'X';
		image = BuildImage(o);
		MemoryAccess unknown("unknown_letter.bak", image.data(), image.size());
		set = ReadBackupSet(unknown, WalkMtf(unknown));
		Check(set.kind == BackupKind::Differential, "an unknown letter leaves the streams' kind (SSET 0x8 here)");
	}
	{
		Options o;
		o.forked = true;
		auto image = BuildImage(o);
		MemoryAccess file("restored_full.bak", image.data(), image.size());
		auto set = ReadBackupSet(file, WalkMtf(file));
		Check(!set.HasForkPoint() && Hex(set.FirstRecoveryForkId()) == Hex(set.recovery_fork_id),
			  "a full after a restore carries a fork point but reports none");
	}

	// Refusals.
	auto image = BuildImage(Options());
	{
		auto bad = image;
		bad[4096 + 50] ^= 0x01;	 // the SFMB's checksum
		MemoryAccess file("bad.bak", bad.data(), bad.size());
		auto e = ErrorOf([&]() { WalkMtf(file); });
		Check(e.find("bad.bak") != std::string::npos && e.find("offset 4096") != std::string::npos &&
				  e.find("after TAPE") != std::string::npos,
			  "a header whose checksum fails is refused, naming the file, the offset and the block before");
	}
	{
		auto bad = image;
		bad.resize(bad.size() - 100);
		MemoryAccess file("short.bak", bad.data(), bad.size());
		Check(!ErrorOf([&]() { WalkMtf(file); }).empty(), "a truncated file is refused");
	}
	{
		auto bad = image;
		// The MQDA stream's length: make it run past the end, and re-checksum the stream header.
		auto layout = WalkMtf(MemoryAccess("x", image.data(), image.size()));
		const auto *msda = layout.Find("MSDA");
		size_t at = static_cast<size_t>(msda->streams[0].header_offset);
		Put64(bad, at + 8, 1ULL << 40);
		Put16(bad, at + 20, Xor16(bad, at, 20));
		MemoryAccess file("long.bak", bad.data(), bad.size());
		auto e = ErrorOf([&]() { WalkMtf(file); });
		Check(e.find("MQDA") != std::string::npos && e.find("past the end") != std::string::npos,
			  "a stream longer than the file is refused by name");
	}
	{
		Bytes junk(8192);
		for (size_t i = 0; i < junk.size(); i++) {
			junk[i] = static_cast<uint8_t>(i * 7 + 3);
		}
		MemoryAccess file("junk.bak", junk.data(), junk.size());
		Check(ErrorOf([&]() { WalkMtf(file); }).find("not an MTF backup file") != std::string::npos,
			  "a file that is not MTF is refused as such");
		// 'AAAA…' passes the checksum (25 equal words XOR to the word itself): refused as not TAPE.
		Bytes letters(8192, 0x41);
		MemoryAccess lettered("letters.bak", letters.data(), letters.size());
		Check(ErrorOf([&]() { WalkMtf(lettered); }).find("is AAAA, not TAPE") != std::string::npos,
			  "a block that validates but is not TAPE first is refused");
	}
	{
		Options o;
		o.sfin_type = 3;
		auto bad = BuildImage(o);
		MemoryAccess file("filestream.bak", bad.data(), bad.size());
		auto e = ErrorOf([&]() { ReadBackupSet(file, WalkMtf(file)); });
		Check(e.find("type 3") != std::string::npos, "a file type the reader does not know is refused by name");
	}
	{
		Options o;
		o.with_msda = false;
		o.with_log = false;
		auto bad = BuildImage(o);
		MemoryAccess file("neither.bak", bad.data(), bad.size());
		Check(ErrorOf([&]() { ReadBackupSet(file, WalkMtf(file)); }).find("neither a data stream") != std::string::npos,
			  "a file with neither a data nor a log stream is refused, not called a log backup");
	}
	{
		Options o;
		o.scin_size = 200;
		auto bad = BuildImage(o);
		MemoryAccess file("short_scin.bak", bad.data(), bad.size());
		Check(ErrorOf([&]() { ReadBackupSet(file, WalkMtf(file)); }).find("shorter than its fixed part") !=
				  std::string::npos,
			  "a SCIN shorter than its fixed part is refused");
	}
	{
		Options o;
		o.sfgi_name_offset = 0xFFF0;
		auto bad = BuildImage(o);
		MemoryAccess file("bad_string.bak", bad.data(), bad.size());
		Check(ErrorOf([&]() { ReadBackupSet(file, WalkMtf(file)); }).find("runs past the end") != std::string::npos,
			  "a string descriptor pointing outside its record is refused");
	}
	{
		Options o;
		o.string_type = 1;
		auto image1 = BuildImage(o);
		MemoryAccess file("ansi.bak", image1.data(), image1.size());
		auto set = ReadBackupSet(file, WalkMtf(file));
		Check(set.backup_name == "night\xE2\x82\xAC" && set.machine_name == "host-1",
			  "an ANSI string is read as Windows-1252 (0x80 is the euro sign)");
		o.string_type = 7;
		auto image7 = BuildImage(o);
		MemoryAccess file7("type7.bak", image7.data(), image7.size());
		Check(ErrorOf([&]() { ReadBackupSet(file7, WalkMtf(file7)); }).find("string of type 7") != std::string::npos,
			  "an unknown string type is refused by name");
	}
	{
		// Crafted: a 512-byte filemark and an SFMB claiming a 64 KB header.
		Options o;
		o.soft_filemark_units = 1;
		auto bad = BuildImage(o);
		const size_t sfmb = 512;
		Put16(bad, sfmb + 8, 0xFFFF);
		Put16(bad, sfmb + 50, Xor16(bad, sfmb, 50));
		MemoryAccess file("sfmb.bak", bad.data(), bad.size());
		Check(ErrorOf([&]() { WalkMtf(file); }).find("past its own 512 bytes") != std::string::npos,
			  "an SFMB whose header claims more than its own length is refused");
	}
	{
		auto layout = WalkMtf(MemoryAccess("x", image.data(), image.size()));
		auto bad = image;
		size_t at = static_cast<size_t>(layout.Find("SSET")->offset);
		Put16(bad, at + 8, 20);	 // first_event inside the common header
		Put16(bad, at + 50, Xor16(bad, at, 50));
		MemoryAccess file("inside.bak", bad.data(), bad.size());
		Check(ErrorOf([&]() { WalkMtf(file); }).find("inside its own header") != std::string::npos,
			  "a first stream inside the block's own header is refused");
		auto bad2 = image;
		size_t stream = static_cast<size_t>(layout.Find("VOLB")->offset + layout.Find("VOLB")->first_event);
		bad2[stream + 20] ^= 0x01;
		MemoryAccess file2("stream.bak", bad2.data(), bad2.size());
		Check(ErrorOf([&]() { WalkMtf(file2); }).find("no valid stream header in the VOLB") != std::string::npos,
			  "a stream header whose checksum fails is refused, naming its block");
	}
	{
		Bytes sfmb_first(1024, 0);
		PutTag(sfmb_first, 0, "SFMB");
		Put16(sfmb_first, 50, Xor16(sfmb_first, 0, 50));
		MemoryAccess file("sfmb_first.bak", sfmb_first.data(), sfmb_first.size());
		Check(ErrorOf([&]() { WalkMtf(file); }).find("is SFMB, not TAPE") != std::string::npos,
			  "a file that starts with anything but TAPE is refused");
	}
	{
		Lsn lsn;
		lsn.vlf = 0;
		lsn.block = 12;
		lsn.slot = 3;
		Check(lsn.ToDecimal() == "1200003", "an LSN with VLF 0 has no leading zero");
		const uint8_t pair[] = {0x3D, 0xD8, 0x00, 0xDE, 0x41};
		Check(Utf16LeToUtf8(pair, 5) == "\xF0\x9F\x98\x80",
			  "a surrogate pair is one code point; an odd byte is dropped");
	}
	{
		Bytes padded = Utf16("abc");
		padded.push_back(0);
		padded.push_back(0);
		Check(Utf16LeToUtf8(padded.data(), padded.size()) == "abc", "UTF-16 strings drop trailing NULs");
		const uint8_t lone[] = {0x00, 0xD8, 0x41, 0x00};
		Check(Utf16LeToUtf8(lone, 4) ==
				  "\xEF\xBF\xBD"
				  "A",
			  "an unpaired surrogate becomes U+FFFD");
	}

	std::cout << (failures ? "FAILED: " + std::to_string(failures) + " check(s)" : "all checks passed") << std::endl;
	return failures ? 1 : 0;
}
