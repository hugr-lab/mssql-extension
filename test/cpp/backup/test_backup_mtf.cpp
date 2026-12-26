// Spec 085 task 3: WalkMtf and ReadBackupSet over a synthetic MTF image built in memory.
//
// The image has SQL Server's block sequence (TAPE + RAID, SFMB, SSET, VOLB, MSDA, MSLS with the
// trailer MQCI: SCIN, SFGI, SFIN, then SFMB), so the walk, every located field (spec 085 § Rules,
// header fields), the backup kind, the fork rule and the refusals run in CI with no sample file.
// The offsets were located against HEADERONLY / FILELISTONLY on SQL Server 2025 (task 3).

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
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
		// Spec 101 E14: SQL Server 2016 gives a TDE database's compressed backup's log stream the length of the buffer
		// it read the log into and stores the log alone: its MSTL's range says how much. A claim past the end of the
		// file, and one inside it where no stream starts.
		Options o;
		auto image = BuildImage(o);
		MemoryAccess file("image", image.data(), image.size());
		const auto good = WalkMtf(file);
		const uint64_t mstl = good.Find("MSTL")->offset;
		const auto stream = good.Find("MSTL")->streams.front();
		for (const uint64_t claim : {uint64_t(131074 + image.size()), uint64_t(stream.length + 8)}) {
			auto wrong = image;
			for (int i = 0; i < 8; i++) {
				wrong[stream.header_offset + 8 + i] = static_cast<uint8_t>(claim >> (8 * i));
			}
			Put16(wrong, stream.header_offset + 20, Xor16(wrong, stream.header_offset, 20));
			MemoryAccess wf("image", wrong.data(), wrong.size());
			Check(!ErrorOf([&]() { WalkMtf(wf); }).empty(), "a log stream's wrong length, no range to know it by");
			Put32(wrong, mstl + 68, static_cast<uint32_t>(stream.length - 2));
			Put32(wrong, mstl + 92, 35);
			MemoryAccess rf("image", wrong.data(), wrong.size());
			const auto read = WalkMtf(rf);
			Check(read.Find("MSTL")->Stream("MQTL")->length == stream.length &&
					  read.Find("MSTL")->end == good.Find("MSTL")->end && read.blocks.size() == good.blocks.size(),
				  "a log stream claiming " + std::to_string(claim) + " bytes: its length by its MSTL's range");
			Put32(wrong, mstl + 68, static_cast<uint32_t>(stream.length + 510));
			MemoryAccess of("image", wrong.data(), wrong.size());
			Check(!ErrorOf([&]() { WalkMtf(of); }).empty(), "a range no stream follows is not taken");
		}
		// A stream already of its range's length, the one after it claiming past the file's end: refused, not read
		// again for ever; a range and a length at a u64's end do not wrap.
		auto cut = image;
		Put32(cut, mstl + 68, static_cast<uint32_t>(stream.length - 2));
		Put32(cut, mstl + 92, 35);
		const uint64_t spad = good.Find("MSTL")->streams[1].header_offset;
		Put32(cut, spad + 8, 0x7FFFFFFF);
		Put16(cut, spad + 20, Xor16(cut, spad, 20));
		MemoryAccess cf("image", cut.data(), cut.size());
		Check(ErrorOf([&]() { WalkMtf(cf); }).find("the SPAD stream of the MSTL block claims") != std::string::npos,
			  "a log stream of its range's length before a stream cut short is refused");
		for (int i = 0; i < 8; i++) {
			cut[mstl + 68 + i] = i == 0 ? 0xFE : 0xFF;
			cut[stream.header_offset + 8 + i] = 0xFF;
		}
		Put16(cut, stream.header_offset + 20, Xor16(cut, stream.header_offset, 20));
		MemoryAccess uf("image", cut.data(), cut.size());
		Check(ErrorOf([&]() { WalkMtf(uf); }).find("the MQTL stream of the MSTL block claims") != std::string::npos,
			  "a range and a length at a u64's end are refused");
	}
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
				  set.differential_base_guid.ToString() == "6b6a6968-6d6c-6f6e-7071-727374757677",
			  "a differential reports its own base, SCIN +260 / +272, not the last full's (+200)");
		// One whose files have different bases names none (spec 101 E12); +200 still has the last full's.
		const std::string tag = "SCIN";
		const auto scin = std::search(image.begin(), image.end(), tag.begin(), tag.end());
		std::fill(scin + 260, scin + 288, 0);
		MemoryAccess bases("bases.bak", image.data(), image.size());
		set = ReadBackupSet(bases, WalkMtf(bases));
		Check(set.kind == BackupKind::Differential && set.differential_base_lsn.IsZero() &&
				  set.differential_base_guid.IsZero(),
			  "a differential whose files have different bases reports none");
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
		// A backup being written over an older file of the same layout: its start is the new one's, its end the old's.
		Options o;
		o.sset_second = 41;
		auto image = BuildImage(o);
		MemoryAccess file("over.bak", image.data(), image.size());
		const auto error = ErrorOf([&] { ReadBackupSet(file, WalkMtf(file)); });
		Check(error.find("its start is of a backup begun at 2026-11-09 08:40:41") != std::string::npos &&
				  error.find("its end of one begun at 2026-11-09 08:40:38") != std::string::npos,
			  "a start and an end of two backups are refused, both named");
		o.sset_second = -1;
		image = BuildImage(o);
		MemoryAccess undated("undated.bak", image.data(), image.size());
		Check(ErrorOf([&] { ReadBackupSet(undated, WalkMtf(undated)); }).empty(), "an SSET with no date is not judged");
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
		// oluies's review of #821, (1): a family of a striped log backup too short to give it a unit of its log holds
		// no log stream (E2); its trailer's 'L' says what it is. Any other letter is still refused.
		o.type_letter = 'L';
		auto family = BuildImage(o);
		MemoryAccess unitless("unitless.trn", family.data(), family.size());
		const auto striped = ReadBackupSet(unitless, WalkMtf(unitless));
		Check(striped.kind == BackupKind::Log && striped.streamless &&
				  ErrorOf([&]() { RequireStripedIfStreamless("unitless.trn", striped); }).empty(),
			  "a file with neither stream whose trailer says L: a log backup's family that holds no unit");
		// oluies's review of #821 (a nit): taken only as a family of a striped set -- a set of one family keeps its
		// whole log in its one file. OpenFamily asks it of a plain file and a container alike, once the family's media
		// fields are read (a container's from its header, after ReadBackupSet).
		o.family_count = 1;
		auto alone = BuildImage(o);
		MemoryAccess lone("lone.trn", alone.data(), alone.size());
		const auto one = ReadBackupSet(lone, WalkMtf(lone));
		Check(
			one.family_count == 1 && one.streamless &&
				ErrorOf([&]() { RequireStripedIfStreamless("lone.trn", one); })
						.find("\"lone.trn\" is a log backup (its trailer says L) with no log stream (MQTL), and not a "
							  "family of a striped set (its media set's family count is 1)") != std::string::npos,
			"a file with neither stream whose trailer says L, of a media set of one family: refused");
		o.family_count = 2;
		o.type_letter = 'D';
		auto said_full = BuildImage(o);
		MemoryAccess dataless("dataless.bak", said_full.data(), said_full.size());
		Check(ErrorOf([&]() { ReadBackupSet(dataless, WalkMtf(dataless)); }).find("does not say it is a log backup") !=
				  std::string::npos,
			  "a file with neither stream whose trailer says D: refused (a full's every family holds MSDA, measured)");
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

	{
		// Spec 101 part 1 (E1): a plain file of four sets (test/data/backup/sets, SQL Server 2025), every set placed
		// from the filemark list of its last block and walked alone, as a file of that set would be.
		std::ifstream in("test/data/backup/sets/sets_plain.bak", std::ios::binary);
		const Bytes bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		if (bytes.empty()) {
			Check(false, "sets_plain.bak: read (run from the repository's root)");
		} else {
			MemoryAccess file("sets_plain.bak", bytes.data(), bytes.size());
			const auto tape = WalkMtfTape(file);
			const uint32_t mark = tape.soft_filemark_bytes;
			const auto bounds = LocateMtfSets(file, mark, {tape.blocks.front().end});
			Check(bounds.size() == 4, "sets_plain: the last SFMB places 4 sets");
			bool chained = !bounds.empty() && bounds.back().close == bytes.size() - mark;
			for (size_t i = 0; i < bounds.size(); i++) {
				chained = chained && bounds[i].before < bounds[i].tail && bounds[i].tail < bounds[i].close &&
						  (i == 0 || bounds[i - 1].close == bounds[i].before);
			}
			Check(chained,
				  "sets_plain: each set from the previous one's closing filemark, the last closed by the last block");
			for (uint32_t p = 1; p <= bounds.size(); p++) {
				uint32_t sets = 0;
				const auto layout = WalkMtfSet(file, p, &sets);
				const auto ssets = layout.FindAll("SSET");
				Check(sets == 4 && ssets.size() == 1 && DataSetNumber(*ssets.front()) == p &&
						  layout.blocks.size() > 3 && layout.blocks[0].type == "TAPE" &&
						  layout.blocks[1].type == "SFMB" && layout.blocks[2].type == "SSET" &&
						  layout.blocks.back().end == bounds[p - 1].close + mark,
					  "sets_plain set " + std::to_string(p) +
						  ": TAPE, the head SFMB, then its own blocks to its closing one");
				const auto set = ReadBackupSet(file, layout);
				Check(set.position == p && set.backup_name == "sets_plain_" + std::to_string(p),
					  "sets_plain set " + std::to_string(p) + ": its own header");
			}
			// oluies's review of #815, (4): the sets located once, every set walked from them; each set's SSET read
			// where the list places it carries the GUID its header gives -- what a refresh checks a set read before by.
			const auto located = LocateMtfFileSets(file);
			bool identified = located.count == 4 && located.all && located.bounds.size() == 4;
			std::vector<Guid> guids;
			for (uint32_t p = 1; identified && p <= located.count; p++) {
				const auto sset = SsetHeaderOf(file, located, p);
				const auto set = ReadBackupSet(file, WalkMtfSet(file, located, p));
				Guid guid;
				uint32_t number = 0;
				identified = ReadSsetIdentity(sset.data(), sset.size(), guid, number) && number == p &&
							 !guid.IsZero() && guid.bytes == set.backup_set_guid.bytes &&
							 std::none_of(guids.begin(), guids.end(),
										  [&](const Guid &other) { return other.bytes == guid.bytes; });
				guids.push_back(guid);
			}
			Check(identified, "sets_plain: each set's SSET, read where the list places it, gives its own GUID");
			Check(ErrorOf([&] { SsetHeaderOf(file, located, 5); }).find("holds 4 backup sets: position 5") !=
					  std::string::npos,
				  "sets_plain: no SSET read past the sets");
			{
				Bytes broken(bytes.begin(), bytes.begin() + 128);
				Guid guid;
				uint32_t number = 0;
				const auto sset = SsetHeaderOf(file, located, 1);
				Bytes bad_sum(sset.begin(), sset.end());
				bad_sum[20] ^= 1;  // inside the common header's checksummed 50 bytes
				Check(!ReadSsetIdentity(broken.data(), broken.size(), guid, number) &&
						  !ReadSsetIdentity(bad_sum.data(), bad_sum.size(), guid, number) &&
						  !ReadSsetIdentity(sset.data(), 100, guid, number),
					  "no identity read from a TAPE, from an SSET whose checksum fails, or from one cut short");
			}
			Check(ErrorOf([&] { WalkMtfSet(file, 5); }).find("holds 4 backup sets: position 5") != std::string::npos,
				  "sets_plain: a position past the sets is refused, naming their count");
			Check(ErrorOf([&] { WalkMtfSet(file, 0); }).find("numbered from 1") != std::string::npos,
				  "sets_plain: position 0 is refused");
			// Cut at the end of its second set (a third being appended): its last block is the second set's closing
			// SFMB, whose list names the two.
			MemoryAccess cut("sets_plain_cut.bak", bytes.data(), static_cast<size_t>(bounds[1].close + mark));
			uint32_t cut_sets = 0;
			const auto second = WalkMtfSet(cut, 2, &cut_sets);
			Check(cut_sets == 2 && DataSetNumber(*second.Find("SSET")) == 2 &&
					  ReadBackupSet(cut, second).backup_name == "sets_plain_2",
				  "sets_plain cut after its second set: the two sets before the cut read");
			// Cut inside its fourth set (a set being appended, its last block no SFMB): walked as far as it reads, the
			// three whole sets read, the fourth refused by name (the review of #815).
			MemoryAccess inside("sets_plain_inside.bak", bytes.data(), static_cast<size_t>(bounds[3].tail - mark));
			uint32_t inside_sets = 0;
			bool all_sets = true;
			const auto third_whole = WalkMtfSet(inside, 3, &inside_sets, &all_sets);
			Check(inside_sets == 3 && !all_sets && ReadBackupSet(inside, third_whole).backup_name == "sets_plain_3",
				  "sets_plain cut inside its fourth set: its three whole sets read, the file marked not whole");
			Check(ErrorOf([&] { WalkMtfSet(inside, 4); }).find("holds 3 whole backup sets, then is cut short") !=
					  std::string::npos,
				  "sets_plain cut inside its fourth set: position 4 refused by name");
			{
				// With no list, each whole set's SSET is the walk's, the same GUID as the whole file's.
				const auto walked = LocateMtfFileSets(inside);
				bool same = guids.size() == 4 && walked.count == 3 && !walked.all && walked.bounds.empty();
				for (uint32_t p = 1; same && p <= 3; p++) {
					const auto sset = SsetHeaderOf(inside, walked, p);
					Guid guid;
					uint32_t number = 0;
					same = ReadSsetIdentity(sset.data(), sset.size(), guid, number) && number == p &&
						   guid.bytes == guids[p - 1].bytes;
				}
				Check(same && ErrorOf([&] {
								  SsetHeaderOf(inside, walked, 4);
							  }).find("holds 3 whole backup sets, then is cut short") != std::string::npos,
					  "sets_plain cut inside its fourth set: the three whole sets' SSETs from the walk, their GUIDs");
			}
			// The re-review of #815: one whole set, then a second being appended whose SSET block is not whole yet (the
			// first NOINIT append; its SSET is 1 KB, a 152-byte header and its SPAD, cut 512 bytes in): its first set
			// reads, the file marked not whole, the second refused by name. The walk stops at the SSET, so the file
			// shows one SSET and a cut -- the one-set path, which refused the file as a whole.
			MemoryAccess one("sets_plain_one.bak", bytes.data(), static_cast<size_t>(bounds[0].close + mark + 512));
			uint32_t one_sets = 0;
			bool one_all = true;
			const auto only = WalkMtfSet(one, 1, &one_sets, &one_all);
			Check(one_sets == 1 && !one_all && ReadBackupSet(one, only).backup_name == "sets_plain_1",
				  "sets_plain cut inside its second set's SSET: its first set reads, the file marked not whole");
			Check(ErrorOf([&] { WalkMtfSet(one, 2); }).find("holds 1 whole backup set, then is cut short") !=
					  std::string::npos,
				  "sets_plain cut inside its second set's SSET: position 2 refused by name");
			// Cut at block boundaries, the walk ending with no error: before the third set's closing SFMB (its data
			// and ESET whole, the set not), and just after the fourth set's SSET block.
			MemoryAccess unclosed("sets_plain_unclosed.bak", bytes.data(), static_cast<size_t>(bounds[2].close));
			uint32_t unclosed_sets = 0;
			bool unclosed_all = true;
			const auto second_whole = WalkMtfSet(unclosed, 2, &unclosed_sets, &unclosed_all);
			Check(unclosed_sets == 2 && !unclosed_all &&
					  ReadBackupSet(unclosed, second_whole).backup_name == "sets_plain_2" &&
					  ErrorOf([&] { WalkMtfSet(unclosed, 3); }).find("holds 2 whole backup sets, then is cut short") !=
						  std::string::npos,
				  "sets_plain cut before its third set's closing SFMB: two whole sets, the third refused by name");
			const auto fourth = WalkMtfSet(file, 4);
			Check(fourth.blocks.size() > 3 && fourth.blocks[2].type == "SSET",
				  "sets_plain set 4: its SSET follows the head SFMB");
			if (fourth.blocks.size() > 3) {
				MemoryAccess after_sset("sets_plain_after_sset.bak", bytes.data(),
										static_cast<size_t>(fourth.blocks[3].offset));
				uint32_t after_sets = 0;
				bool after_all = true;
				WalkMtfSet(after_sset, 3, &after_sets, &after_all);
				Check(after_sets == 3 && !after_all && ErrorOf([&] {
														   WalkMtfSet(after_sset, 4);
													   }).find("holds 3 whole backup sets") != std::string::npos,
					  "sets_plain cut just after its fourth set's SSET block: three whole sets");
			}
			MemoryAccess first_cut("sets_plain_first.bak", bytes.data(), static_cast<size_t>(bounds[0].tail - mark));
			Check(!ErrorOf([&] { ReadBackupSet(first_cut, WalkMtfSet(first_cut, 1)); }).empty(),
				  "cut inside its first set: refused, as a file cut short was");
			{
				// oluies's review of #819, (1): a file walked whole (no list, one SSET, the walk ending at a block
				// boundary) is position 1 only if its SSET says set 1 -- checked as on every other path.
				const auto first = WalkMtfSet(file, 1);
				const auto *sset = first.Find("SSET");
				const size_t after = first.blocks.size() > 3 ? static_cast<size_t>(first.blocks[3].offset) : 0;
				Bytes alone(bytes.begin(), bytes.begin() + after);
				MemoryAccess own("sets_plain_alone.bak", alone.data(), alone.size());
				const bool reads = after > 0 && sset && LocateMtfFileSets(own).walked_whole &&
								   DataSetNumber(*WalkMtfSet(own, 1).Find("SSET")) == 1;
				Bytes renumbered = alone;
				if (sset && sset->offset + 63 < renumbered.size()) {
					renumbered[sset->offset + 62] = 2;	// the u16 data set number, outside the checksummed 50 bytes
				}
				MemoryAccess other("sets_plain_renumbered.bak", renumbered.data(), renumbered.size());
				Check(reads &&
						  ErrorOf([&] { WalkMtfSet(other, 1); }).find("its SSET says it is set 2") != std::string::npos,
					  "a file walked whole whose one SSET says set 2: refused for position 1");
			}
			// A list that does not ascend is no list: the file is walked whole, the set taken by its SSET.
			Bytes swapped = bytes;
			const size_t last = swapped.size() - mark;
			uint32_t entries_at = 0;
			std::memcpy(&entries_at, swapped.data() + last + 60, 4);
			std::swap_ranges(swapped.begin() + last + entries_at, swapped.begin() + last + entries_at + 8,
							 swapped.begin() + last + entries_at + 8);
			MemoryAccess bad("sets_plain_swapped.bak", swapped.data(), swapped.size());
			Check(LocateMtfSets(bad, mark, {tape.blocks.front().end}).empty(),
				  "a filemark list out of order places nothing");
			uint32_t walked = 0;
			const auto third = WalkMtfSet(bad, 3, &walked);
			Check(walked == 4 && DataSetNumber(*third.Find("SSET")) == 3 &&
					  ReadBackupSet(bad, third).backup_name == "sets_plain_3",
				  "with no list, the file walked whole and set 3 taken by its SSET");
		}
	}

	{
		// Spec 101 (review): an SFMB keeps the latest filemarks its block has room for (503 at 4 KB, E1: 260 log
		// backups in one file), so a file of more sets lists its oldest ones in the SFMBs it keeps. A synthetic file
		// in 512-byte blocks (55 entries an SFMB): 60 sets, two filemarks each, placed by following the oldest SFMB
		// each list keeps back to the head (two hops).
		constexpr uint32_t BLOCK = 512;
		constexpr size_t ROOM = (BLOCK - 72) / 8;
		constexpr size_t SETS = 60;
		std::vector<uint64_t> marks{BLOCK};	 // the head SFMB, one block in
		std::vector<uint64_t> sfmbs{BLOCK};
		uint64_t at = 2 * BLOCK;
		for (size_t k = 0; k < SETS; k++) {
			at += BLOCK;  // the set's data, a block
			marks.push_back(at);
			at += 2 * BLOCK;  // its tail SFMB, then its ESET
			marks.push_back(at);
			at += BLOCK;
		}
		const uint64_t size = marks.back() + BLOCK;	 // the last set's closing SFMB is the file's last block
		marks.pop_back();
		Bytes image(static_cast<size_t>(size), 0);
		auto sfmb = [&](uint64_t offset, size_t before) {  // an SFMB listing the latest ROOM of marks[0, before)
			uint8_t *b = image.data() + offset;
			std::memcpy(b, "SFMB", 4);
			const size_t used = std::min(before, ROOM);
			Put32(image, static_cast<size_t>(offset) + 52, static_cast<uint32_t>(ROOM));
			Put32(image, static_cast<size_t>(offset) + 56, static_cast<uint32_t>(used));
			Put32(image, static_cast<size_t>(offset) + 60, 72);
			for (size_t i = 0; i < used; i++) {
				const uint64_t v = marks[before - 1 - i];
				std::memcpy(b + 72 + 8 * i, &v, 8);
			}
			uint16_t x = 0;
			for (size_t i = 0; i < 50; i += 2) {
				x ^= static_cast<uint16_t>(b[i] | (b[i + 1] << 8));
			}
			b[50] = static_cast<uint8_t>(x);
			b[51] = static_cast<uint8_t>(x >> 8);
		};
		for (size_t i = 1; i < marks.size(); i++) {
			sfmb(marks[i], i);
		}
		sfmb(size - BLOCK, marks.size());
		MemoryAccess file("many_sets.bak", image.data(), image.size());
		const auto sets = LocateMtfSets(file, BLOCK, {BLOCK});
		bool placed = sets.size() == SETS;
		for (size_t k = 0; placed && k < SETS; k++) {
			placed = sets[k].before == marks[2 * k] && sets[k].tail == marks[2 * k + 1] &&
					 sets[k].close == (k + 1 < SETS ? marks[2 * k + 2] : size - BLOCK);
		}
		Check(placed,
			  "60 sets in 512-byte blocks: the full lists followed back to the head (two hops), every set placed");
		// A list that does not reach the head and is not full lists no sets: the room claimed larger than used.
		Bytes short_list = image;
		Put32(short_list, static_cast<size_t>(size - BLOCK) + 52, static_cast<uint32_t>(ROOM + 1));
		uint8_t *b = short_list.data() + (size - BLOCK);
		uint16_t x = 0;
		for (size_t i = 0; i < 50; i += 2) {
			x ^= static_cast<uint16_t>(b[i] | (b[i + 1] << 8));
		}
		b[50] = static_cast<uint8_t>(x);
		b[51] = static_cast<uint8_t>(x >> 8);
		MemoryAccess short_file("short_list.bak", short_list.data(), short_list.size());
		Check(LocateMtfSets(short_file, BLOCK, {BLOCK}).empty(),
			  "a list short of the head that is not full places nothing (the file walked whole instead)");
		// Crafted: the oldest SFMB the last list keeps is full, its own oldest entry itself: read once, not for ever.
		Bytes looped = image;
		const uint64_t own = marks[marks.size() - ROOM];
		std::memcpy(looped.data() + own + 72 + 8 * (ROOM - 1), &own, 8);
		MemoryAccess loop_file("looped_list.bak", looped.data(), looped.size());
		Check(LocateMtfSets(loop_file, BLOCK, {BLOCK}).empty(), "a full list that names its own SFMB places nothing");
	}

	{
		// Spec 101 part 2 (E4): a memory-optimized filegroup's container, a PH6S block between the data and the tail --
		// a directory, a file in two pieces (a differential's), an empty file, a gap, the end and its pad -- walked to
		// the end record; MSTL follows where the end record says. A log backup's: the end record alone. SFIN type 7 is
		// the container ('S'), any other type not 1 / 2 refused by name.
		Options o;
		o.container = {{2, 4096, 0, 0, 0, 0}, {1, 4096, 8192, 12288, 0, 0}, {1, 4096, 4096, 12288, 8192, 0},
					   {1, 4096, 0, 0, 0, 0}, {4, 4096, 0, 0, 0, 20480},	{8, 4096, 0, 0, 0, 65536}};
		auto image = BuildImage(o);
		MemoryAccess file("synthetic_ph6s.bak", image.data(), image.size());
		auto layout = WalkMtf(file);
		std::string types;
		for (auto &b : layout.blocks) {
			types += b.type + " ";
		}
		const auto *ph6s = layout.Find("PH6S");
		const auto *mstl = layout.Find("MSTL");
		Check(types == "TAPE SFMB SSET VOLB MSDA PH6S MSTL MSLS SFMB " && ph6s && mstl && ph6s->streams.empty() &&
				  ph6s->end == mstl->offset &&
				  ph6s->end - ph6s->offset == 3072 + 3 * 4096 + 8192 + 2 * 4096 + 20480 + 65536,
			  "PH6S: its tree walked to the end record, the next block where it says (" + types + ")");
		Options log;
		log.with_msda = false;
		log.container = {{8, 4096, 0, 0, 0, 1048576}};
		auto log_image = BuildImage(log);
		MemoryAccess log_file("synthetic_ph6s.trn", log_image.data(), log_image.size());
		auto log_layout = WalkMtf(log_file);
		Check(log_layout.Find("PH6S") && log_layout.Find("PH6S")->end == log_layout.Find("MSTL")->offset,
			  "PH6S: a log backup's, the end record alone");
		auto broken = [&](size_t record, size_t at, const std::vector<uint8_t> &bytes) {
			Bytes b = image;
			size_t off = ph6s->offset + 3072;
			const size_t sizes[] = {4096, 4096 + 8192, 4096 + 4096, 4096, 20480};
			for (size_t i = 0; i < record; i++) {
				off += sizes[i];
			}
			std::copy(bytes.begin(), bytes.end(), b.begin() + off + at);
			MemoryAccess f("synthetic_ph6s_broken.bak", b.data(), b.size());
			return ErrorOf([&]() { WalkMtf(f); });
		};
		Check(broken(1, 2, {3, 0}).find("a PH6S tree record of kind 3") != std::string::npos,
			  "PH6S: a record of a kind not known is refused by name");
		Check(broken(1, 2, {0x11, 0}).empty(), "PH6S: a file the server decrypted (0x11, a TDE database's) is a file");
		Check(broken(1, 2, {0x14, 0}).find("a PH6S tree record of kind 20") != std::string::npos,
			  "PH6S: that flag beside no file is not known");
		Check(broken(2, 0, {0, 0}).find("no record of the PH6S block's tree") != std::string::npos,
			  "PH6S: a record that is not one where the one before ended is refused");
		Check(broken(1, 52, {0xFF, 0xFF, 0xFF, 0x7F}).find("not past itself within") != std::string::npos,
			  "PH6S: a piece past the file's end is refused");
		Check(broken(1, 56, {16, 0, 0, 0}).find("shorter than its fields") != std::string::npos,
			  "PH6S: a header shorter than its fields is refused");
		Check(broken(5, 4, {32, 0, 0, 0}).find("not past itself within") != std::string::npos,
			  "PH6S: an end record whose pad does not cover it is refused");

		o.sfin_type = 7;
		auto container_file = BuildImage(o);
		MemoryAccess cf("synthetic_ph6s_7.bak", container_file.data(), container_file.size());
		auto set = ReadBackupSet(cf, WalkMtf(cf));
		Check(!set.files.empty() && set.files[0].type == 'S', "SFIN type 7: the container, 'S'");
		o.sfin_type = 9;
		auto unknown_file = BuildImage(o);
		MemoryAccess uf("synthetic_ph6s_9.bak", unknown_file.data(), unknown_file.size());
		Check(ErrorOf([&]() {
				  ReadBackupSet(uf, WalkMtf(uf));
			  }).find("has type 9, not data (1), log (2) or a container (7)") != std::string::npos,
			  "SFIN type 9: refused by name");
	}

	std::cout << (failures ? "FAILED: " + std::to_string(failures) + " check(s)" : "all checks passed") << std::endl;
	return failures ? 1 : 0;
}
