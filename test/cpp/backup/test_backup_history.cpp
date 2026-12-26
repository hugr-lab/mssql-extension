// Spec 085 task 24b (PR 4c-2, DQ-48): BuildHistory over synthetic headers -- the cases the committed
// samples do not hold: a restore between two states (history_break), a differential whose full is not
// among the files, a stripe missing a family, files of two databases, no full at all, and the order of
// states finished within one second (by LastLSN, then checkpoint LSN). Spec 090 C1: log backups as
// versions -- a base and a path for each, a copy-only one, a full mid-chain, a hole and a base past it,
// a log backup before every base, another recovery fork, one ending where a differential does.

#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_history.hpp"

using namespace duckdb::mssql::backup;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

std::string ErrorOf(const std::function<void()> &f) {
	try {
		f();
	} catch (std::exception &e) {
		return e.what();
	}
	return std::string();
}

Guid G(uint8_t n) {
	Guid g;
	g.bytes[0] = n;
	return g;
}

MtfDate At(int minute, int second = 0) {
	MtfDate d;
	d.year = 2026;
	d.month = 11;
	d.day = 17;
	d.hour = 10;
	d.minute = minute;
	d.second = second;
	return d;
}

HistoryFamily Backup(const std::string &path, BackupKind kind, uint8_t set, MtfDate finish, uint32_t lsn_block,
					 uint8_t base = 0, uint8_t fork = 1, uint8_t database = 7, uint32_t family = 1,
					 uint32_t families = 1) {
	HistoryFamily f;
	f.path = path;
	f.set.kind = kind;
	f.set.backup_set_guid = G(set);
	f.set.differential_base_guid = G(base);
	f.set.recovery_fork_id = G(fork);
	f.set.family_guid = G(database);
	f.set.database_name = database == 7 ? "sales" : "db" + std::to_string(database);
	f.set.backup_finish_date = finish;
	f.set.checkpoint_lsn.vlf = 1;
	f.set.checkpoint_lsn.block = lsn_block;
	// A data backup's log runs from its checkpoint to past it, within the block.
	f.set.first_lsn = f.set.checkpoint_lsn;
	f.set.last_lsn = f.set.checkpoint_lsn;
	f.set.last_lsn.slot = 5;
	f.set.family_sequence_number = family;
	f.set.family_count = families;
	return f;
}

Lsn L(uint32_t block, uint16_t slot = 0) {
	Lsn lsn;
	lsn.vlf = 1;
	lsn.block = block;
	lsn.slot = slot;
	return lsn;
}

//! A log backup of [first, last): its CheckpointLSN one for all, as a log backup's can equal its base's (E25 §1).
HistoryFamily Log(const std::string &path, uint8_t set, MtfDate finish, uint32_t first, uint32_t last,
				  bool copy_only = false, uint8_t fork = 1) {
	auto f = Backup(path, BackupKind::Log, set, finish, 1, 0, fork);
	f.set.first_lsn = L(first);
	f.set.last_lsn = L(last);
	f.set.is_copy_only = copy_only;
	return f;
}

bool SameLsn(const Lsn &a, const Lsn &b) {
	return a <= b && b <= a;
}

std::vector<std::string> PathOf(const BackupHistory &h, const HistoryVersion &v) {
	std::vector<std::string> paths;
	for (const auto log : v.logs) {
		paths.push_back(h.backups[log].paths.front());
	}
	return paths;
}

std::string Reason(const BackupHistory &h, const std::string &path) {
	for (const auto &s : h.skipped) {
		if (s.path == path) {
			return s.reason;
		}
	}
	return std::string();
}

}  // namespace

int main() {
	std::cout << "backup history (spec 085 task 24b)" << std::endl;

	{
		// Two days: a full a day and differentials over each; a log; a stripe given whole; a diff whose
		// full is gone; one second shared by two states.
		auto h = BuildHistory({
			Backup("d2_1400.bak", BackupKind::Differential, 22, At(40), 9, 20),
			Backup("full1.bak", BackupKind::Full, 10, At(0), 1),
			Backup("d1_1100.bak", BackupKind::Differential, 11, At(10), 2, 10),
			Backup("log.trn", BackupKind::Log, 12, At(15), 3),
			Backup("full2_b.bak", BackupKind::Full, 20, At(30), 5, 0, 1, 7, 2, 2),
			Backup("full2_a.bak", BackupKind::Full, 20, At(30), 5, 0, 1, 7, 1, 2),
			Backup("d2_1300.bak", BackupKind::Differential, 21, At(30), 6, 20),
			Backup("orphan.bak", BackupKind::Differential, 30, At(50), 10, 99),
		});
		Check(h.versions.size() == 5, "five versions: two fulls, three differentials over them");
		if (h.versions.size() != 5) {
			std::cout << failures << " FAILED (the rest of this case indexes five versions)" << std::endl;
			return 1;
		}
		std::vector<std::string> last;
		for (const auto &v : h.versions) {
			last.push_back(h.Last(v).paths.front());
		}
		Check(
			last == std::vector<std::string>({"full1.bak", "d1_1100.bak", "full2_a.bak", "d2_1300.bak", "d2_1400.bak"}),
			"ordered by finish, a full before its differential finished in the same second (LSN)");
		Check(h.versions[2].number == 3 &&
				  h.backups[h.versions[2].full].paths == std::vector<std::string>({"full2_a.bak", "full2_b.bak"}),
			  "a stripe's families by sequence number");
		Check(h.versions[4].IsDifferential() && h.backups[h.versions[4].full].paths.front() == "full2_a.bak",
			  "a differential over its own full");
		Check(h.skipped.size() == 2 && Reason(h, "log.trn").find("past a hole") != std::string::npos,
			  "the log (no log backup from its base to it) and the differential with no full left out");
		Check(!h.versions[1].history_break, "one fork: no break");
		Check(h.Version(0) == nullptr && h.Version(6) == nullptr && h.Version(5) == &h.versions[4], "versions 1 to 5");
		Check(h.FinishedBy(At(30)) == &h.versions[3], "finished by 10:30: the last of that second");
		Check(h.FinishedBy(At(29, 59)) == &h.versions[1], "finished by 10:29:59: the differential of day one");
		Check(h.FinishedBy(At(0, 0)) == &h.versions[0] && h.FinishedBy(MtfDate()) == nullptr,
			  "nothing finished before the first");
	}
	{
		auto h = BuildHistory({Backup("full1.bak", BackupKind::Full, 10, At(0), 1),
							   Backup("full2.bak", BackupKind::Full, 20, At(30), 5, 0, 2)});
		Check(h.versions[1].history_break, "a full on another recovery fork: the history breaks there");
	}
	{
		// Recreated under its name: another family GUID, one database name.
		auto other = Backup("full2.bak", BackupKind::Full, 20, At(30), 5, 0, 1, 8);
		other.set.database_name = "sales";
		auto h = BuildHistory({Backup("full1.bak", BackupKind::Full, 10, At(0), 1), other});
		Check(h.versions.size() == 2 && h.versions[1].history_break,
			  "the database recreated under its name: one history, broken there");
	}
	{
		// Two differentials in one second, given in the reverse order: the LSN decides.
		auto h = BuildHistory({Backup("full1.bak", BackupKind::Full, 10, At(0), 1),
							   Backup("d_late.bak", BackupKind::Differential, 12, At(10), 9, 10),
							   Backup("d_early.bak", BackupKind::Differential, 11, At(10), 4, 10)});
		Check(
			h.Last(h.versions[1]).paths.front() == "d_early.bak" && h.Last(h.versions[2]).paths.front() == "d_late.bak",
			"states within one second ordered by checkpoint LSN");
	}
	{
		// A copy of a file beside it: read once, the copy named.
		auto h = BuildHistory({Backup("full_copy.bak", BackupKind::Full, 10, At(0), 1),
							   Backup("full.bak", BackupKind::Full, 10, At(0), 1),
							   Backup("diff.bak", BackupKind::Differential, 11, At(10), 2, 10)});
		Check(h.versions.size() == 2 && h.backups[h.versions[0].full].paths == std::vector<std::string>({"full.bak"}),
			  "a copy of a backup is read once");
		Check(h.skipped.size() == 1 && h.skipped[0].path == "full_copy.bak" &&
				  h.skipped[0].reason.find("a copy of \"full.bak\"") != std::string::npos,
			  "the copy left out, named");
	}
	{
		// Families 1 and 3 of a stripe of 2.
		auto h = BuildHistory({Backup("full1.bak", BackupKind::Full, 10, At(0), 1),
							   Backup("s_1.bak", BackupKind::Full, 20, At(30), 5, 0, 1, 7, 1, 2),
							   Backup("s_3.bak", BackupKind::Full, 20, At(30), 5, 0, 1, 7, 3, 2)});
		Check(h.versions.size() == 1 && h.skipped.size() == 1, "a stripe whose families are not 1..n left out");
	}
	{
		auto h = BuildHistory({Backup("full1.bak", BackupKind::Full, 10, At(0), 1),
							   Backup("half_1.bak", BackupKind::Full, 20, At(30), 5, 0, 1, 7, 1, 2)});
		Check(h.versions.size() == 1 && h.skipped.size() == 1 &&
				  h.skipped[0].reason.find("2 files, 1 of them") != std::string::npos,
			  "a stripe missing a family left out, named");
	}
	{
		// A file differential (one filegroup's): its other data files are not present (SFIN 0x4).
		auto file = [](uint32_t id, const char *name, const char *filegroup, bool present) {
			DatabaseFile f;
			f.file_id = id;
			f.logical_name = name;
			f.filegroup_name = filegroup;
			f.present = present;
			return f;
		};
		auto fg2 = Backup("fg2_diff.bak", BackupKind::Differential, 30, At(40), 7, 10);
		fg2.set.files = {file(1, "db", "PRIMARY", false), file(3, "db_fg2", "fg2", true)};
		auto whole = Backup("diff.bak", BackupKind::Differential, 31, At(41), 8, 10);
		whole.set.files = {file(1, "db", "PRIMARY", true), file(3, "db_fg2", "fg2", true)};
		auto h = BuildHistory({Backup("full1.bak", BackupKind::Full, 10, At(0), 1), fg2, whole});
		Check(h.versions.size() == 2 && h.skipped.size() == 1 && h.skipped[0].path == "fg2_diff.bak" &&
				  h.skipped[0].reason.find("a file differential backup: it carries db_fg2 (fg2), not the "
										   "database's other data files (db (PRIMARY))") != std::string::npos,
			  "a file differential left out of the history, its files named");
		Check(BackupTypeName(fg2.set) == "file differential" && BackupTypeName(whole.set) == "differential",
			  "a file differential named as HEADERONLY's type 6");
		// Spec 101 E11: with no whole full among the files, a backup that carries the primary file is a state; one that
		// does not has no catalog, and is none.
		auto partial = Backup("partial.bak", BackupKind::Full, 40, At(50), 9);
		partial.set.type_letter = 'P';
		partial.set.files = {file(1, "db", "PRIMARY", true), file(3, "db_fg2", "fg2", false)};
		auto only = Backup("fg2.bak", BackupKind::Full, 41, At(51), 10);
		only.set.type_letter = 'F';
		only.set.files = {file(1, "db", "PRIMARY", false), file(3, "db_fg2", "fg2", true)};
		auto parts = BuildHistory({partial, only});
		Check(parts.versions.size() == 1 && parts.Last(parts.versions[0]).paths.front() == "partial.bak" &&
				  Reason(parts, "fg2.bak").find("without the primary data file it holds no catalog of its tables") !=
					  std::string::npos,
			  "a partial backup is a state where no whole full is, a filegroup's without the primary file is not");
		Check(BackupTypeName(partial.set) == "partial" && BackupTypeName(only.set) == "file",
			  "HEADERONLY's types 7 and 4 named");
		auto beside = BuildHistory({Backup("full1.bak", BackupKind::Full, 10, At(0), 1), partial});
		Check(beside.versions.size() == 1 && beside.Last(beside.versions[0]).paths.front() == "full1.bak" &&
				  !Reason(beside, "partial.bak").empty(),
			  "after a whole full a partial backup is left out");
		auto before = BuildHistory({partial, Backup("full2.bak", BackupKind::Full, 50, At(59), 11)});
		Check(before.versions.size() == 2 && before.skipped.empty(),
			  "a full that comes later takes no partial version away");
		auto elsewhere = BuildHistory({partial, Backup("b.bak", BackupKind::Full, 5, At(1), 2, 0, 1, 8)});
		Check(elsewhere.versions.size() == 1 && elsewhere.Last(elsewhere.versions[0]).paths.front() == "partial.bak",
			  "another database's full is none of this one's");
		auto every = Backup("every.bak", BackupKind::Full, 30, At(45), 12);
		every.set.type_letter = 'P';
		every.set.files = {file(1, "db", "PRIMARY", true), file(3, "db_fg2", "fg2", true)};
		Check(BuildHistory({every, partial}).versions.size() == 2,
			  "a partial backup of every file leaves no later one out");
		// Spec 101 E12: a file left out, read-only since an LSN, is another backup's that has it since the same one.
		auto guid = [](uint8_t n) {
			Guid g;
			g.bytes[0] = n;
			return g;
		};
		auto old_file = [&](bool present, uint32_t read_only_since) {
			auto f = file(3, "db_fg2", "fg2", present);
			f.unique_id = guid(3);
			f.read_only_lsn.vlf = read_only_since;
			return f;
		};
		auto with = [&](HistoryFamily b, char letter, bool primary, DatabaseFile other) {
			b.set.type_letter = letter;
			b.set.files = {file(1, "db", "PRIMARY", primary), other};
			return b;
		};
		auto late = with(Backup("late.bak", BackupKind::Full, 40, At(50), 9), 'P', true, old_file(false, 20));
		auto fg = with(Backup("fg2.bak", BackupKind::Full, 41, At(51), 10), 'F', false, old_file(true, 20));
		auto first = with(Backup("full1.bak", BackupKind::Full, 10, At(0), 1), 'D', true, old_file(true, 0));
		auto diff =
			with(Backup("diff.bak", BackupKind::Differential, 30, At(40), 7, 10), 'I', true, old_file(true, 20));
		auto by_fg = BuildHistory({first, late, fg});
		Check(by_fg.versions.size() == 2 && by_fg.skipped.empty() && by_fg.versions[0].parts.empty() &&
				  by_fg.versions[1].parts.size() == 1 && by_fg.versions[1].parts[0].full->paths.front() == "fg2.bak" &&
				  !by_fg.versions[1].parts[0].diff && by_fg.versions[1].parts[0].files == std::vector<uint32_t>{3},
			  "a filegroup's backup supplies the file a partial one leaves out, which is then a version after a full");
		diff.set.files[1].differential_base_guid = G(10);
		auto by_diff = BuildHistory({first, late, diff});
		Check(by_diff.versions.size() == 3 && by_diff.versions[2].parts.size() == 1 &&
				  by_diff.versions[2].parts[0].full->paths.front() == "full1.bak" &&
				  by_diff.versions[2].parts[0].diff && by_diff.versions[2].parts[0].diff->paths.front() == "diff.bak",
			  "a differential over its full supplies it, the full alone having it read-write");
		auto other_base = diff;
		other_base.set.files[1].differential_base_guid = G(41);
		Check(BuildHistory({first, late, other_base}).versions.size() == 2 &&
				  !Reason(BuildHistory({first, late, other_base}), "late.bak").empty(),
			  "nor a differential whose changes to the file are since another backup");
		auto two_bases = diff;
		two_bases.set.files[0].differential_base_guid = G(41);
		Check(BuildHistory({first, late, two_bases}).versions.size() == 2 &&
				  !Reason(BuildHistory({first, late, two_bases}), "late.bak").empty(),
			  "nor one with another file's changes since another backup, which is not read");
		Check(BuildHistory({first, late}).versions.size() == 1, "a full that has it read-write does not");
		auto again = with(Backup("fg2.bak", BackupKind::Full, 41, At(51), 10), 'F', false, old_file(true, 21));
		auto other_time = BuildHistory({first, late, again});
		Check(other_time.versions.size() == 1 && !Reason(other_time, "late.bak").empty() &&
				  !Reason(other_time, "fg2.bak").empty(),
			  "nor one that has it read-only since another LSN");
		auto recreated = old_file(true, 20);
		recreated.unique_id = guid(4);
		Check(BuildHistory(
				  {first, late, with(Backup("fg2.bak", BackupKind::Full, 41, At(51), 10), 'F', false, recreated)})
					  .versions.size() == 1,
			  "nor one of another file under its id");
		auto over_late = Backup("late_diff.bak", BackupKind::Differential, 42, At(53), 12, 40);
		over_late.set.type_letter = 'Q';
		over_late.set.files = {file(1, "db", "PRIMARY", true)};
		Check(Reason(BuildHistory({first, late, over_late}), "late_diff.bak").find("is itself left out") !=
				  std::string::npos,
			  "the differential of a partial backup left out is left out, by that reason");
		// Its recovery fork: another one's LSNs past the fork point are of other changes.
		auto on_fork = [&](HistoryFamily b, uint8_t fork, uint8_t parent, uint32_t point) {
			b.set.recovery_fork_id = G(fork);
			b.set.parent_fork_id = G(parent);
			b.set.fork_point_lsn = Lsn();
			b.set.fork_point_lsn.vlf = point;
			return b;
		};
		auto supplied = [&](const std::vector<HistoryFamily> &backups) {
			const auto h = BuildHistory(backups);
			return h.versions.size() == 1 && h.versions[0].parts.size() == 1;
		};
		Check(supplied({on_fork(late, 2, 1, 21), fg}) && supplied({late, on_fork(fg, 2, 1, 21)}),
			  "a file read-only since before the fork is the same on the fork and its parent");
		Check(!supplied({on_fork(late, 2, 1, 20), fg}) && !supplied({late, on_fork(fg, 2, 1, 19)}),
			  "one made read-only at the fork point or past it is not");
		Check(supplied({on_fork(late, 2, 1, 21), on_fork(fg, 3, 1, 25)}) &&
				  !supplied({on_fork(late, 2, 1, 21), on_fork(fg, 3, 1, 20)}),
			  "nor on two forks of one parent, unless read-only before both");
		// Restored twice in a row: the first restore is known by a backup taken after it.
		const auto between = on_fork(Backup("mid.trn", BackupKind::Log, 61, At(56), 14), 2, 1, 21);
		const auto twice = BuildHistory({on_fork(late, 3, 2, 30), fg, between});
		Check(twice.versions.size() == 1 && twice.versions[0].parts.size() == 1 &&
				  !supplied({on_fork(late, 3, 2, 30), fg}),
			  "a file read-only since before two restores: by a backup of the fork between them, else not");
		Check(Reason(BuildHistory({first, on_fork(late, 2, 1, 20), fg}), "late.bak").find("another recovery fork") !=
				  std::string::npos,
			  "a partial backup left out for the fork: said");
		auto log = Backup("log.trn", BackupKind::Log, 60, At(55), 14);
		log.set.first_lsn = L(8);
		auto over = BuildHistory({late, fg, log});
		Check(over.versions.size() == 2 && over.versions[1].IsLog() && over.versions[1].parts.size() == 1,
			  "a log version has its base's");
	}
	{
		// Spec 101 E15: files backed up at different times, brought to the end of a log backup.
		auto of = [](HistoryFamily b, std::vector<uint32_t> present, uint8_t first) {
			b.set.type_letter = present.size() == 3 ? 'D' : 'F';
			for (uint32_t id : {1, 3, 4}) {
				DatabaseFile f;
				f.type = 'D';
				f.file_id = id;
				f.logical_name = "f" + std::to_string(id);
				f.unique_id.bytes[0] = static_cast<uint8_t>(id);
				f.present = std::find(present.begin(), present.end(), id) != present.end();
				b.set.files.push_back(f);
			}
			b.set.first_lsn = L(first);
			return b;
		};
		const auto a = of(Backup("a.bak", BackupKind::Full, 10, At(1), 12), {3}, 11);
		const auto main = of(Backup("main.bak", BackupKind::Full, 11, At(3), 32), {1}, 31);
		const auto b = of(Backup("b.bak", BackupKind::Full, 12, At(4), 35), {4}, 34);
		const auto log1 = Log("log1.trn", 21, At(2), 5, 20), log2 = Log("log2.trn", 22, At(5), 20, 40),
				   log3 = Log("log3.trn", 23, At(7), 40, 60);
		auto h = BuildHistory({a, main, b, log1, log2, log3});
		Check(
			h.versions.size() == 3 && h.skipped.empty() && h.versions[0].parts.empty() &&
				h.versions[1].parts.size() == 2 && h.versions[1].parts[0].brought &&
				PathOf(h, h.versions[1]) == std::vector<std::string>({"log1.trn", "log2.trn"}) &&
				PathOf(h, h.versions[2]) == std::vector<std::string>({"log1.trn", "log2.trn", "log3.trn"}),
			"a log version reads each file from its own backup, its path from the log that holds the oldest one's end");
		// RESTORE's rule: the log backup that holds a file backup's LastLSN is the first; its own tail has the rest.
		h = BuildHistory({a, main, b, log2, log3});
		Check(
			h.versions.size() == 3 && h.versions[1].parts.size() == 1 &&
				h.versions[1].parts[0].full->paths.front() == "b.bak" &&
				PathOf(h, h.versions[1]) == std::vector<std::string>{"log2.trn"} && h.skipped.size() == 1 &&
				h.skipped[0].files_of_version &&
				Reason(h, "a.bak").find("data files f3 are left out of the version at the end of \"log2.trn\"") == 0 &&
				Reason(h, "a.bak").find("where \"log2.trn\" begins") != std::string::npos,
			"one no log backup continues is left out, the others are read");
		// One transaction open over both: their tails start together, and the path is from the one that ends first all
		// the same, for a bulk-logged log backup's extents are in it alone.
		const auto long_open = of(Backup("main.bak", BackupKind::Full, 11, At(3), 32), {1}, 11);
		h = BuildHistory({a, long_open, b, log1, log2});
		Check(h.versions.size() == 2 && h.versions[1].parts.size() == 2 &&
				  PathOf(h, h.versions[1]) == std::vector<std::string>({"log1.trn", "log2.trn"}),
			  "the path starts from the backup that ends first, whichever tail starts first");
		h = BuildHistory({a, long_open, b, log2});
		Check(h.versions.size() == 2 && h.versions[1].parts.size() == 1 && !Reason(h, "a.bak").empty(),
			  "and one RESTORE would want another log backup for is left out");
		// The newest backup of a file that ends by the version's end.
		const auto a2 = of(Backup("a2.bak", BackupKind::Full, 13, At(6), 50), {3}, 49);
		h = BuildHistory({a, a2, main, b, log1, log2, log3});
		Check(h.versions.size() == 3 && h.versions[1].parts[0].full->paths.front() == "a.bak" &&
				  h.versions[2].parts[1].full->paths.front() == "a2.bak" &&
				  PathOf(h, h.versions[2]) == std::vector<std::string>({"log2.trn", "log3.trn"}),
			  "the newest backup of a file by the version's end");
		// One read in a version before the hole and lost after it, a newer backup of the primary file there: said once.
		const auto main_late = of(Backup("main_late.bak", BackupKind::Full, 14, At(8), 90), {1}, 89);
		const auto log5 = Log("log5.trn", 25, At(9), 80, 100), log6 = Log("log6.trn", 26, At(10), 100, 110);
		h = BuildHistory({a, main, b, log1, log2, main_late, log5, log6});
		Check(h.versions.size() == 5 && h.versions[1].parts.size() == 2 && h.versions[4].parts.empty() &&
				  h.skipped.size() == 2 &&
				  Reason(h, "a.bak").find("\"log5.trn\" and of any after it") != std::string::npos &&
				  Reason(h, "b.bak").find("data files f4") == 0,
			  "files of a version lost past a hole are named, once a backup");
		// Past a full whose log has a hole: the files' backups, no version of their own there.
		const auto full = of(Backup("full.bak", BackupKind::Full, 9, At(0), 2), {1, 3, 4}, 1);
		h = BuildHistory({full, a, main, b, log1, log2, log3});
		Check(
			h.versions.size() == 3 && h.backups[h.versions[1].full].paths.front() == "main.bak" &&
				h.versions[1].parts.size() == 2 && h.versions[1].IsLog() &&
				PathOf(h, h.versions[1]) == std::vector<std::string>({"log1.trn", "log2.trn"}) && h.skipped.empty(),
			"a log backup past a hole is reached from the files' backups, the one before it on its path not left out");
		h = BuildHistory({full, a, main, log1, log2, log3});
		Check(h.versions.size() == 1 && !Reason(h, "log1.trn").empty() && !Reason(h, "log3.trn").empty(),
			  "not when one of the files has none: no state of the whole database, the log backups left out");
		// A file added before the newest backup of the primary one, with no backup of its own. The path's first log
		// backup does not list it: all that was written to it is on the path.
		auto with_new = [](HistoryFamily b, bool present) {
			DatabaseFile f = b.set.files.back();
			f.file_id = 5;
			f.logical_name = "f5";
			f.unique_id.bytes[0] = 5;
			f.present = present;
			b.set.files.push_back(f);
			return b;
		};
		auto listing = [&](HistoryFamily l) {
			const uint8_t first = static_cast<uint8_t>(l.set.first_lsn.block);
			return of(std::move(l), {1, 3, 4}, first);
		};
		const auto old1 = listing(log1), old2 = listing(log2);
		const auto newer = with_new(of(Backup("newer.bak", BackupKind::Full, 14, At(6), 50), {1}, 49), false);
		h = BuildHistory({full, a, main, b, newer, old1, old2, log3});
		Check(h.versions.size() == 3 && h.backups[h.versions[2].full].paths.front() == "newer.bak" &&
				  h.versions[2].parts.size() == 2 && h.versions[2].logs.size() == 3,
			  "a file the path's first log backup does not list is all in the log");
		auto in_primary = newer;
		in_primary.set.files.back().filegroup_id = 1;
		Check(BuildHistory({full, a, main, b, in_primary, old1, old2, log3}).versions.size() == 2,
			  "nor is one of PRIMARY enough so: the catalog's copies point into it");
		Check(BuildHistory({full, a, main, b, newer, with_new(old1, true), old2, log3}).versions.size() == 2,
			  "one it lists is not");
		// The filegroup's differential carries it whole, with no base of its own.
		auto diff = with_new(of(Backup("a_diff.bak", BackupKind::Differential, 15, At(6), 55), {3}, 54), true);
		for (auto &f : diff.set.files) {
			f.differential_base_guid = f.file_id == 3 ? a.set.backup_set_guid : f.differential_base_guid;
		}
		diff.set.differential_base_guid = a.set.backup_set_guid;
		h = BuildHistory({full, a, main, b, newer, diff, with_new(old1, true), old2, log3});
		Check(h.versions.size() == 3 && h.versions[2].parts.size() == 2 && h.versions[2].parts[1].diff &&
				  h.versions[2].parts[1].files == std::vector<uint32_t>({3, 5}),
			  "a file added since a filegroup's backup is in its differential");
		// Points in time: the files by the stop, which none of them may end past.
		auto stop_at = [](uint8_t lsn) {
			return [lsn](const HistoryBackup &log, const Lsn &, Lsn &stop) {
				if (log.set.last_lsn <= L(lsn)) {
					return false;
				}
				stop = L(lsn);
				return true;
			};
		};
		auto all = BuildHistory({full, a, a2, main, b, log1, log2, log3});
		auto p = PointAt(all, At(5, 30), stop_at(45));
		Check(p.state.IsPoint() && p.inexact.empty() && p.state.parts.size() == 2 &&
				  p.state.parts[0].full->paths.front() == "a.bak" &&
				  PathOf(all, p.state) == std::vector<std::string>({"log1.trn", "log2.trn", "log3.trn"}),
			  "a point before a newer backup of a file is over the older one");
		HistoryVersion carried;
		Check(CarryPoint(all, p.state, BuildHistory({full, a, main, b, log1, log2, log3}), carried) &&
				  carried.parts.size() == 2 && carried.logs.size() == 3 &&
				  !CarryPoint(all, p.state, BuildHistory({full, a2, main, b, log1, log2, log3}), carried),
			  "carried while a backup of each file by it is there");
		// Not with another file's backup in place of one that is gone.
		HistoryVersion part = p.state;
		part.parts.pop_back();
		Check(!CarryPoint(all, part, BuildHistory({full, a2, main, b, log1, log2, log3}), carried),
			  "nor carried with another file in place of the one it had");
		// Between two backups of the primary file, the later one every log backup's base.
		const auto main2 = of(Backup("main2.bak", BackupKind::Full, 14, At(6, 30), 55), {1}, 54);
		auto two = BuildHistory({full, a, main, b, main2, log1, Log("long.trn", 24, At(7), 20, 60)});
		p = PointAt(two, At(5, 30), stop_at(45));
		Check(p.state.IsPoint() && p.inexact.empty() && p.state.parts.size() == 2 &&
				  two.backups[p.state.full].paths.front() == "main.bak",
			  "a point over a primary file's backup no log version is over");
		// A differential of the primary file as the base, used and not named as left out.
		auto main_diff = of(Backup("main_diff.bak", BackupKind::Differential, 15, At(6, 40), 56, 11), {1}, 55);
		main_diff.set.files[0].differential_base_guid = G(11);
		h = BuildHistory({full, a, main, b, main_diff, log1, log2, log3});
		Check(h.versions.back().IsDifferential() && h.versions.back().IsLog() && h.versions.back().parts.size() == 2 &&
				  Reason(h, "main_diff.bak").empty(),
			  "a version over the primary file's differential, which is not left out");
	}
	{
		// A differential whose files have different bases names none (spec 101 E12): left out, and a log backup after
		// it has the full for its base, when the log runs from there.
		const auto full = Backup("full.bak", BackupKind::Full, 10, At(0), 1);
		const auto bases = Backup("bases.bak", BackupKind::Differential, 30, At(10), 5);
		auto h = BuildHistory({full, bases, Log("log.trn", 40, At(20), 1, 8)});
		Check(h.versions.size() == 2 && h.versions[1].IsLog() && h.versions[1].diff == HistoryVersion::NONE &&
				  PathOf(h, h.versions[1]) == std::vector<std::string>{"log.trn"} &&
				  Reason(h, "bases.bak").find("files have different bases") != std::string::npos,
			  "a log backup after a differential with no base of its own is read over the full");
		h = BuildHistory({full, bases, Log("log.trn", 40, At(20), 4, 8)});
		Check(h.versions.size() == 1 && !Reason(h, "log.trn").empty(),
			  "and left out when its log begins after the full's, for that differential is no base");
		// E13: read when every base is there: the primary file's the version's full, the others' parts of it.
		auto file = [](uint16_t id, uint8_t base) {
			DatabaseFile f;
			f.type = 'D';
			f.file_id = id;
			f.present = true;
			f.logical_name = "f" + std::to_string(id);
			f.differential_base_guid = G(base);
			return f;
		};
		auto whole = full;
		whole.set.files = {file(1, 0), file(3, 0), file(4, 0)};
		auto fg = Backup("fg.bak", BackupKind::Full, 20, At(5), 3);
		fg.set.type_letter = 'F';
		fg.set.files = {file(1, 10), file(3, 10), file(4, 10)};
		fg.set.files[0].present = fg.set.files[2].present = false;
		auto over = bases;
		over.set.files = {file(1, 10), file(3, 20), file(4, 10), file(5, 0)};  // 5: added since, no base
		h = BuildHistory({whole, over, fg, Log("log.trn", 40, At(20), 4, 8)});
		Check(h.versions.size() == 3 && h.versions[1].IsDifferential() && h.versions[1].parts.size() == 1 &&
				  h.backups[h.versions[1].full].paths.front() == "full.bak" &&
				  h.versions[1].parts[0].full->paths.front() == "fg.bak" &&
				  h.versions[1].parts[0].files == std::vector<uint32_t>{3} && h.versions[2].parts.size() == 1 &&
				  h.skipped.empty(),
			  "a differential whose files have different bases is read over them, and the log after it");
		// A point in time over it: carried to the files read again with its parts, not once a base is gone.
		auto point = h.versions[2];
		point.stop = L(12);
		HistoryVersion out;
		Check(CarryPoint(h, point, h, out) && out.parts.size() == 1 &&
				  !CarryPoint(h, point, BuildHistory({whole, over, Log("log.trn", 40, At(20), 4, 8)}), out),
			  "a point over it is not carried without the base of one of its files");
		h = BuildHistory({whole, over});
		Check(h.versions.size() == 1 && Reason(h, "bases.bak").find("that of data file f3") != std::string::npos,
			  "left out, the file named, while one of its bases is not among the files");
		// The primary file's base is a file backup, no state after the full: the full of this version alone.
		auto primary = Backup("primary.bak", BackupKind::Full, 25, At(7), 4);
		primary.set.type_letter = 'F';
		primary.set.files = {file(1, 10), file(3, 20), file(4, 10)};
		primary.set.files[1].present = primary.set.files[2].present = false;
		over.set.files[0].differential_base_guid = G(25);
		h = BuildHistory({whole, fg, primary, over});
		Check(h.versions.size() == 2 && h.backups[h.versions[1].full].paths.front() == "primary.bak" &&
				  h.versions[1].parts.size() == 2 && h.skipped.empty(),
			  "the primary file's base may be a file backup, which stays no version of its own");
	}
	{
		// Two databases among the files: the newest full's is the history's; a refresh keeps it when a full of
		// the other comes later.
		auto h = BuildHistory({Backup("a.bak", BackupKind::Full, 10, At(0), 1),
							   Backup("b.bak", BackupKind::Full, 20, At(1), 2, 0, 1, 8)});
		Check(h.versions.size() == 1 && h.Last(h.versions[0]).paths.front() == "b.bak" && h.database_name == "db8" &&
				  Reason(h, "a.bak").find("a backup of another database (sales): the history is db8's") !=
					  std::string::npos,
			  "files of two databases: the newest full's read, the other's left out, named");
		auto again = BuildHistory(
			{Backup("a.bak", BackupKind::Full, 10, At(0), 1), Backup("b.bak", BackupKind::Full, 20, At(1), 2, 0, 1, 8),
			 Backup("c.bak", BackupKind::Full, 30, At(2), 3)},
			&h);
		Check(again.versions.size() == 1 && again.database_name == "db8" && !Reason(again, "c.bak").empty(),
			  "a refresh keeps its database when another's newer full comes");
		Check(ErrorOf([&] {
				  BuildHistory({Backup("a.bak", BackupKind::Full, 10, At(0), 1),
								Backup("c.bak", BackupKind::Full, 30, At(2), 3)},
							   &h);
			  }).find("no full backup of db8 among them") != std::string::npos,
			  "a refresh that finds no backup of its database refused, naming it: never another database");
	}
	Check(ErrorOf([] { BuildHistory({Backup("log.trn", BackupKind::Log, 12, At(15), 3)}); }).find("no full backup") !=
			  std::string::npos,
		  "no full among the files refused");

	{
		// Spec 090 C1: a chain. F1, a copy-only log and L1 in one second (one CheckpointLSN: LastLSN orders them),
		// L2, D1 over F1, L3, F2 (not copy-only: the chain goes on), L4, L5, a hole where L6 was, L7, D2 over F2,
		// L8; L0 before every base, one log of another fork, one across a fork point.
		auto across = Log("lf.trn", 41, At(12), 91, 95, false, 2);
		across.set.fork_point_lsn = L(92);
		auto h = BuildHistory({
			Log("l0.trn", 30, At(0), 1, 5),
			Backup("f1.bak", BackupKind::Full, 10, At(0), 10),
			Log("l1.trn", 11, At(1), 5, 20),
			Log("c1.trn", 12, At(1), 5, 18, true),
			Log("l2.trn", 13, At(2), 20, 30),
			Backup("d1.bak", BackupKind::Differential, 14, At(3), 35, 10),
			Log("l3.trn", 15, At(4), 30, 40),
			Backup("f2.bak", BackupKind::Full, 16, At(5), 45),
			Log("l4.trn", 17, At(6), 40, 50),
			Log("l5.trn", 18, At(7), 50, 60),
			Log("l7.trn", 19, At(9), 70, 80),
			Backup("d2.bak", BackupKind::Differential, 20, At(10), 85, 16),
			Log("l8.trn", 21, At(11), 80, 90),
			Log("lx.trn", 40, At(12), 90, 95, false, 2),
			across,
		});
		std::vector<std::string> last;
		for (const auto &v : h.versions) {
			last.push_back(h.Last(v).paths.front());
		}
		Check(last == std::vector<std::string>({"f1.bak", "c1.trn", "l1.trn", "l2.trn", "d1.bak", "l3.trn", "f2.bak",
												"l4.trn", "l5.trn", "d2.bak", "l8.trn"}),
			  "log versions among the others, by finish, then LastLSN (one CheckpointLSN)");
		if (h.versions.size() == 11) {
			auto base = [&](size_t i) {
				const auto &v = h.versions[i];
				return h.backups[v.full].paths.front() +
					   (v.IsDifferential() ? "+" + h.backups[v.diff].paths.front() : std::string());
			};
			Check(h.versions[1].IsLog() && base(1) == "f1.bak" &&
					  PathOf(h, h.versions[1]) == std::vector<std::string>({"c1.trn"}),
				  "a copy-only log backup: a version over its base");
			Check(PathOf(h, h.versions[3]) == std::vector<std::string>({"l1.trn", "l2.trn"}) && base(3) == "f1.bak",
				  "a path through the log backups from the base, the copy-only one on none");
			Check(base(5) == "f1.bak+d1.bak" && PathOf(h, h.versions[5]) == std::vector<std::string>({"l3.trn"}),
				  "the nearest base: a differential");
			Check(base(7) == "f2.bak" && PathOf(h, h.versions[7]) == std::vector<std::string>({"l4.trn"}) &&
					  PathOf(h, h.versions[8]) == std::vector<std::string>({"l4.trn", "l5.trn"}),
				  "a full mid-chain: the base of the log backups after it");
			Check(base(10) == "f2.bak+d2.bak" && PathOf(h, h.versions[10]) == std::vector<std::string>({"l8.trn"}),
				  "past a hole, a differential a base again");
			Check(!h.versions[10].history_break, "one fork: no break");
			Check(&h.Latest() == &h.versions[9] && h.FinishedBy(At(11)) == &h.versions[9] &&
					  h.FinishedBy(At(4)) == &h.versions[4] && !h.Readable(h.versions[10]),
				  "without recovery a log version is listed, not read: the latest is the last data state");
			BackupHistory r = h;
			r.logs_readable = true;	 // spec 090 C2a: read under recovery
			Check(
				r.Readable(r.versions[10]) && &r.Latest() == &r.versions[10] && r.FinishedBy(At(11)) == &r.versions[10],
				"under recovery a log version is read: the latest is the last log backup's");
		}
		Check(Reason(h, "l7.trn").find("past a hole: no log backup among the files ends at LSN") != std::string::npos,
			  "a log backup past a hole left out, named");
		Check(Reason(h, "l0.trn").find("no full or differential backup among the files reaches") != std::string::npos,
			  "a log backup before every base left out");
		Check(!Reason(h, "lx.trn").empty() && Reason(h, "lf.trn").find("recovery fork point") != std::string::npos,
			  "another fork's log backup, and one across a fork point, left out");
	}
	{
		// A log backup that ends where a differential does (test/data/backup/log.trn and diff.bak): the same
		// state; its base is the differential, its path itself; it comes after it.
		auto d = Backup("d.bak", BackupKind::Differential, 11, At(1), 30, 10);
		auto log = Log("l.trn", 12, At(1), 5, 30);
		log.set.last_lsn = d.set.last_lsn;
		log.set.checkpoint_lsn = d.set.checkpoint_lsn;
		auto h = BuildHistory({log, d, Backup("f.bak", BackupKind::Full, 10, At(0), 10)});
		Check(h.versions.size() == 3 && h.Last(h.versions[1]).paths.front() == "d.bak" && h.versions[2].IsLog() &&
				  h.versions[2].diff != HistoryVersion::NONE &&
				  PathOf(h, h.versions[2]) == std::vector<std::string>({"l.trn"}),
			  "a log backup ending where a differential does: over it, after it");
	}
	{
		// A striped log backup missing a family is left out, as any stripe.
		auto h = BuildHistory({Backup("f.bak", BackupKind::Full, 10, At(0), 10), Log("l_1.trn", 11, At(1), 5, 20)});
		auto half = Log("s_1.trn", 12, At(2), 20, 30);
		half.set.family_count = 2;
		auto h2 =
			BuildHistory({Backup("f.bak", BackupKind::Full, 10, At(0), 10), Log("l_1.trn", 11, At(1), 5, 20), half});
		Check(h.versions.size() == 2 && h2.versions.size() == 2 &&
				  Reason(h2, "s_1.trn").find("2 files, 1 of them") != std::string::npos,
			  "a striped log backup missing a family left out");
	}

	{
		// Spec 090 C5: a point in time (PointAt), its stop looked for in the log backups by a finder standing for the
		// log: `log` stops at `stops[its path]`, the first record left out, when that is at or past `from`.
		const std::vector<HistoryFamily> files = {
			Backup("f1.bak", BackupKind::Full, 10, At(0), 10),
			Log("l1.trn", 11, At(1), 5, 20),
			Log("c1.trn", 12, At(1), 5, 18, true),
			Log("l2.trn", 13, At(2), 20, 30),
			Backup("d1.bak", BackupKind::Differential, 14, At(3), 35, 10),
			Log("l3.trn", 15, At(4), 30, 40),
			Log("l4.trn", 16, At(5), 40, 50),
			Log("l6.trn", 17, At(7), 60, 70),
		};
		std::map<std::string, Lsn> stops;
		std::vector<std::string> asked;
		const FindStop find = [&](const HistoryBackup &log, const Lsn &from, Lsn &stop) {
			asked.push_back(log.paths.front());
			auto at = stops.find(log.paths.front());
			if (at == stops.end()) {
				return false;
			}
			stop = at->second <= from ? from : at->second;
			return true;
		};
		auto h = BuildHistory(files);
		h.logs_readable = true;
		auto base = [](const BackupHistory &history, const HistoryVersion &v) {
			return history.backups[v.full].paths.front() +
				   (v.IsDifferential() ? "+" + history.backups[v.diff].paths.front() : std::string());
		};
		stops = {{"l2.trn", L(25)}, {"l3.trn", L(33)}, {"l4.trn", L(40, 1)}};
		auto p = PointAt(h, At(1, 30), find);
		Check(p.state.IsPoint() && SameLsn(p.state.stop, L(25)) && base(h, p.state) == "f1.bak" && p.inexact.empty() &&
				  PathOf(h, p.state) == std::vector<std::string>({"l1.trn", "l2.trn"}) &&
				  h.Last(h.versions[p.state.number - 1]).paths.front() == "l1.trn",
			  "a point inside the second log backup, over the full, numbered by the last version finished by it");
		Check(asked == std::vector<std::string>({"l1.trn", "l2.trn"}),
			  "the log backup finished within the hour before it asked too (a clock set back), no later one");
		stops = {{"l4.trn", L(45)}};
		asked.clear();
		p = PointAt(h, At(4, 30), find);
		Check(SameLsn(p.state.stop, L(45)) && base(h, p.state) == "f1.bak+d1.bak" &&
				  PathOf(h, p.state) == std::vector<std::string>({"l3.trn", "l4.trn"}) &&
				  asked == std::vector<std::string>({"l3.trn", "l4.trn"}),
			  "over the latest differential finished before it");
		// Stops at the edges: every record of l3 kept, then none past l4's start.
		stops = {{"l3.trn", L(40)}};
		p = PointAt(h, At(4), find);
		Check(!p.state.IsPoint() && h.Last(p.state).paths.front() == "l3.trn" && p.inexact.empty(),
			  "a stop at a log backup's end is its version");
		stops = {{"l4.trn", L(40)}};
		p = PointAt(h, At(4, 30), find);
		Check(!p.state.IsPoint() && h.Last(p.state).paths.front() == "l3.trn" && p.inexact.empty(),
			  "a stop at a log backup's first record is the version before it");
		// Past the hole, and past the end.
		stops = {};
		p = PointAt(h, At(6), find);
		Check(!p.state.IsPoint() && h.Last(p.state).paths.front() == "l4.trn" &&
				  p.inexact.find("no log backup among the files holds what followed version") == 0,
			  "a hole before the stop: the last version finished by it, said so");
		// A base finished in the time's own second: asked from the log's start, one that ends past the time said so.
		stops = {{"l1.trn", L(7)}};
		p = PointAt(h, At(0), find);
		Check(!p.state.IsPoint() && h.Last(p.state).paths.front() == "f1.bak" &&
				  p.inexact.find("ends after it") != std::string::npos,
			  "a full that ends after the time, in its second");
		// The files end in the time's second: whether they reach it is not known (review of #901).
		stops = {};
		p = PointAt(h, At(4), find);
		Check(p.inexact.empty() && !p.open_ended, "the hole aside, a later version finished: not open-ended");
		{
			auto last =
				BuildHistory({Backup("f1.bak", BackupKind::Full, 10, At(0), 10), Log("l1.trn", 11, At(1), 5, 20)});
			last.logs_readable = true;
			p = PointAt(last, At(1), find);
			Check(h.Last(p.state).set.kind != BackupKind::Differential && p.inexact.empty() && p.open_ended,
				  "the last log backup finished in the time's second: open-ended, with no reason given");
			p = PointAt(last, At(2), find);
			Check(!p.open_ended && !p.inexact.empty(), "one finished before it: inexact");
		}
		// Two fulls in one second, the second past the time: the first is the base.
		{
			auto same =
				BuildHistory({Backup("f1.bak", BackupKind::Full, 10, At(0), 10), Log("l1.trn", 11, At(0), 5, 20),
							  Backup("f2.bak", BackupKind::Full, 12, At(0), 25), Log("l2.trn", 13, At(0), 20, 30)});
			same.logs_readable = true;
			stops = {{"l2.trn", L(22)}};
			p = PointAt(same, At(0), find);
			Check(SameLsn(p.state.stop, L(22)) && base(same, p.state) == "f1.bak" && p.inexact.empty(),
				  "of two fulls finished in the time's second, the one before the stop");
		}
		// Bulk-logged changes: refused with the versions around it; past its last record its version is read.
		{
			auto bulk = files;
			bulk[3].set.has_bulk_logged_data = true;
			auto b = BuildHistory(bulk);
			b.logs_readable = true;
			stops = {{"l2.trn", L(25)}};
			const auto error = ErrorOf([&]() { PointAt(b, At(1, 30), find); });
			Check(error.find("\"l2.trn\" holds bulk-logged changes") != std::string::npos &&
					  error.find("version 3 (finished at") != std::string::npos &&
					  error.find("version 4 (finished at") != std::string::npos,
				  "a point inside a log backup with bulk-logged changes refused: " + error);
			stops = {{"l3.trn", L(33)}};
			p = PointAt(b, At(2, 30), find);
			Check(SameLsn(p.state.stop, L(33)) && PathOf(b, p.state).size() == 3,
				  "past such a log backup, redone whole");
		}
		// CarryPoint: the same backups in a later reading, whatever their places; one gone, the point goes.
		stops = {{"l2.trn", L(25)}};
		p = PointAt(h, At(1, 30), find);
		auto more = files;
		more.insert(more.begin(), Backup("f0.bak", BackupKind::Full, 9, MtfDate(At(0)), 1));
		more.front().set.backup_finish_date.hour = 9;
		auto after = BuildHistory(more);
		HistoryVersion carried;
		Check(CarryPoint(h, p.state, after, carried) && SameLsn(carried.stop, L(25)) &&
				  base(after, carried) == "f1.bak" &&
				  PathOf(after, carried) == std::vector<std::string>({"l1.trn", "l2.trn"}) &&
				  carried.number == p.state.number + 1,
			  "a point carried over a refresh, renumbered with its version");
		more.erase(more.begin() + 2);
		Check(!CarryPoint(h, p.state, BuildHistory(more), carried), "one whose log backup is gone is not");
	}

	if (failures) {
		std::cout << failures << " FAILED" << std::endl;
		return 1;
	}
	std::cout << "all passed" << std::endl;
	return 0;
}
