//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_allocation.hpp
//
// Spec 085 task 8, D4 / D4a: which pages of a backup are live (E2 R3). A page's rows are read, and
// its header allocation-unit id believed, only if the page is live: the allocation pages
// themselves (the file header 0, PFS, GAM / SGAM / DCM / BCM, file 1's boot page 9) below the recorded
// Size, and past it where the backup carries them; any other page iff its extent's GAM bit is 0
// (allocated) and its PFS byte has 0x40 -- past the recorded Size too, which is a lower bound
// (DbReader's PROVENANCE: a live database autogrows during its backup). Full backups carry dead pages
// too (E2 §1.3), which is why this gate exists.
//
// The map reads the latest copy of each allocation page through the page index (PageIndex::ReadPage,
// which may search a pass, DQ-41). It reads each file's header (Size) when it is built; a GAM
// interval's bits (one per extent: about 21 MB for 10 TB in all) are read when a page of that
// interval is first asked about, and kept, so an open reads no GAM it does not need (DQ-41: a
// compressed backup is walked to what it reads); PFS pages are read on demand (one covers 8,088
// pages) and the last few kept. DuckDB-free (D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_mtf.hpp"
#include "backup/backup_page_index.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

class AllocationMap {
public:
	//! The map of data files `files` (their ids: the backup set's data files), read from the latest
	//! copies `index` locates. A file whose header page the backup lacks is refused by name here,
	//! one whose GAM page for an interval it lacks when that interval is first asked about -- but
	//! one of `added` is passed over, and its allocation page with no copy says nothing is in use. A
	//! differential alone lacks the allocation pages that did not change: its map is to be built
	//! over its full (spec 085 D12, the overlay of task 24); alone it fails on the first allocation
	//! page it lacks, named. The map keeps `index` (and so its streams) by reference: they must
	//! outlive it.
	AllocationMap(const PageIndex &index, const std::vector<uint16_t> &files,
				  std::map<uint16_t, const PageIndex *> added = {});
	AllocationMap(PageIndex &&, const std::vector<uint16_t> &, std::map<uint16_t, const PageIndex *> = {}) = delete;
	//! Not copied: a thread's last answers (GamFree, PfsByte) are kept by the map's id.
	AllocationMap(const AllocationMap &) = delete;
	AllocationMap &operator=(const AllocationMap &) = delete;

	//! Spec 101 E11: a data file of the database the backup leaves out: its name in words ("data file ro1 (filegroup
	//! fg_ro)"), and the LSN since which it is read-only (DatabaseFile::read_only_lsn; zero: read-write).
	struct LeftOutFile {
		std::string name;
		Lsn read_only_lsn;
		uint32_t filegroup_id = 0;
		bool whole_filegroup = true;  // the backup leaves out every file of the filegroup
	};
	//! Those files by id: none of their pages is live here, and a read of one is told why (PageStore).
	void LeaveOut(std::map<uint16_t, LeftOutFile> files) {
		left_out_ = std::move(files);
	}
	//! The FILESTREAM containers left out: no page is in one. (No backup with the primary file leaves a
	//! memory-optimized filegroup's out: the server refuses it, 41347.)
	void LeaveOutContainers(std::vector<LeftOutFile> containers) {
		containers_left_out_ = std::move(containers);
	}
	const std::vector<LeftOutFile> &ContainersLeftOut() const {
		return containers_left_out_;
	}
	//! A file of filegroup `filegroup_id` the backup leaves out, else null.
	const LeftOutFile *LeftOutOfFilegroup(uint32_t filegroup_id) const {
		for (const auto &f : left_out_) {
			if (f.second.filegroup_id == filegroup_id) {
				return &f.second;
			}
		}
		return nullptr;
	}
	//! File `file` when the backup leaves it out, else null.
	const LeftOutFile *LeftOut(uint16_t file) const {
		auto f = left_out_.find(file);
		return f == left_out_.end() ? nullptr : &f->second;
	}

	//! Spec 101 E16: the files of a log version added after the data backup it starts from, each with the index of the
	//! log backup it came with. Copies of their pages are only the extents that log backup and those after it carry
	//! (a minimally logged operation's): what lies below under the same id is another file's. An allocation page not
	//! among them says that nothing is in use; the rest the log laid out, and is recovery's.
	typedef std::map<uint16_t, const PageIndex *> AddedFiles;
	const AddedFiles &Added() const {
		return added_;
	}
	//! A log version's: the map of the data backup it starts from, `base` its base's map (that one, or a log version's
	//! of the same). It must outlive this one, as `index`'s base does. Before the map is shared.
	void SetDataBackup(const AllocationMap &base) {
		data_ = base.data_ ? base.data_ : &base;
	}
	//! Whether the index may be asked for a copy of the page: false for one no backup of a log version's path carries,
	//! where that is no fault of theirs. An added file's (AddedFiles) that no log backup carries; and one past the end
	//! the file had in the data backup (DataEnd), that neither a log backup nor that one's own passes carry: the file
	//! grew in the log alone. (What a full under a differential holds there is of before the file was shrunk.) Below
	//! that end the data backup carries every allocation page (E12): one it lacks is an error.
	bool MayHoldCopy(uint16_t file, uint32_t page) const;
	//! MayHoldCopy of the PFS page that says whether `page` is in use: false when only the log can.
	bool HoldsPfsOf(uint16_t file, uint32_t page) const;
	//! The end of the file's data in pages: its Size, or the end of its last allocated extent when that is later (the
	//! Size is a lower bound). UINT64_MAX for a file that is not one of the map's, and when
	//! the end cannot be told.
	uint64_t DataEnd(uint16_t file) const;

	//! The file's Size in pages as its header records it, or 0 when the file is not one of the map's.
	//! A lower bound, not the end of the data: a backup can carry allocated extents past it (a header
	//! image older than the last autogrow; DbReader's PROVENANCE). Liveness does not stop at it.
	uint32_t FileSize(uint16_t file) const;
	//! True for an allocation page of file `file` (always live). The boot page is file 1's only.
	static bool IsAllocationPage(uint16_t file, uint32_t page);
	//! The liveness rule (E2 R3) for page `page` of file `file`.
	bool IsLive(uint16_t file, uint32_t page) const;
	//! The GAM's answer alone: the page's extent is allocated. Past the recorded Size too: GAM marks
	//! nothing allocated past the end of the data (measured on the lane's 2017-2025 sets of the samples' database, in
	//! R2).
	bool ExtentAllocated(uint16_t file, uint32_t page) const;
	//! Accelerated database recovery: whether the PFS byte of live page `page` says it may hold row versions (0x80,
	//! dm_db_page_info's PFS_HAS_VERSIONS). The server's version cleaner takes the bit off with the aborted
	//! transactions' rows; a load that committed sets it too.
	bool HoldsVersions(uint16_t file, uint32_t page) const;

	size_t MemoryBytes() const;

private:
	struct File {
		uint16_t id = 0;
		uint32_t size = 0;
		uint64_t data_end = 0;	// DataEnd, once asked
		//! Per GAM interval, its extents' bits (1 = free, as the GAM page holds them), read when the
		//! interval is first asked about; empty until then.
		std::vector<std::vector<uint8_t>> gam_free;
		std::vector<bool> gam_loaded;
	};
	struct PfsPage {
		uint16_t file = 0;
		uint32_t page = 0;
		//! Shared with the threads whose last answer it gave, which read it with no lock.
		std::shared_ptr<const std::vector<uint8_t>> bytes;
	};

	const File *Find(uint16_t file) const;
	uint8_t PfsByte(const File &file, uint32_t page) const;
	//! Whether extent `extent` of `file` is GAM-free: its interval's GAM page read first if needed.
	bool GamFree(const File &file, uint32_t extent) const;
	//! The allocation page (file, page), of m_type `type`; FormatError naming `what` otherwise. Empty for a
	//! page no backup should carry (MayHoldCopy).
	std::vector<uint8_t> ReadPage(uint16_t file, uint32_t page, uint8_t type, const char *what) const;

	const PageIndex &index_;
	std::vector<LeftOutFile> containers_left_out_;
	std::map<uint16_t, LeftOutFile> left_out_;	// set before the map is shared
	const AddedFiles added_;
	const AllocationMap *data_ = nullptr;  // SetDataBackup
	//! This map among every one made, so a thread's last answer is never another map's.
	const uint64_t id_;
	mutable std::vector<File> files_;  // the GAM intervals are filled in on demand, under lock_
	mutable std::mutex lock_;
	mutable std::vector<PfsPage> pfs_cache_;  // the last few PFS pages read
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
