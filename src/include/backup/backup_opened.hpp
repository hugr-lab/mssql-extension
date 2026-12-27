//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_opened.hpp
//
// Spec 085 task 9: stage 1 of an opened backup (§ Data structures, OpenedBackup): the files of one
// media set opened through DuckDB's file system (ByteSource), each a plain MTF family or a
// compressed container (located from its tail, DQ-41), walked for its headers and its backup set;
// the families checked to be one complete set: enough for mssql_backup_info. Then the later stages:
// the pages (OpenBackupPages) and the bootstrap tables. Task 22 (D9): an OpenedBackup holds them
// for every statement that opens the same files, in the DuckDB instance's ObjectCache; a statement
// reads it through its own files (backup_files.hpp), and builds its catalog model (OpenBackupCatalog).
// [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_catalog_model.hpp"
#include "backup/backup_container.hpp"
#include "backup/backup_files.hpp"
#include "backup/backup_filestream.hpp"
#include "backup/backup_fuzzy.hpp"
#include "backup/backup_history.hpp"
#include "backup/backup_in_memory_table.hpp"
#include "backup/backup_mtf.hpp"
#include "backup/backup_open_pass.hpp"
#include "backup/backup_page.hpp"
#include "backup/backup_page_spill.hpp"
#include "backup/backup_recovery.hpp"
#include "backup/backup_set.hpp"
#include "backup/backup_source.hpp"
#include "backup/backup_system_tables.hpp"
#include "backup/columnstore/cs_catalog.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "mssql_reserved_bytes.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace duckdb {
class BufferManager;
}

namespace duckdb {
class ClientContext;

namespace mssql {
namespace backup {

class UnwrapCache;	// backup_key_secret.hpp

//! One family of the set: its file, and for a container its chain and data set.
struct OpenedFamily {
	size_t file = 0;  // its number in the backup (OpenedHeaders::files)
	std::unique_ptr<BoundFile> access;
	bool container = false;
	ContainerHeader container_header;
	//! A container's media label (ReadContainerTape): read at the open, for its block size and its media fields.
	std::vector<uint8_t> tape;
	BlockChain chain;
	std::vector<SeekEntry> seek;
	BlockDecoder decoder;
	//! Spec 097 D8: the first bytes of a block's output only, for a search that reads a block's extent.
	BlockDecoder prefix_decoder;
	//! Spec 087: an encrypted container's content keys -- the backup's, and a TDE database's DEK when its backup
	//! is compressed (E4c) -- unwrapped by the secrets D3 selected; zeroised with the family (the opened-file
	//! cache's entry), D4 selecting again before a cached entry is used.
	ContainerKeys keys;
	std::unique_ptr<ContainerStream> data_set;
	//! The blocks of its backup set alone (spec 101 D2: WalkMtfSet, a container's set by LocateFilemarks).
	MtfLayout layout;
	BackupSetHeader set;
	//! Spec 101: how many backup sets the file holds (NOINIT appends them). When its last block lists none, the sets
	//! placed: a container's first, a plain file's whole ones (WalkMtfSet).
	uint32_t sets = 1;
	//! Whether `sets` is every set of the file: false when its last block lists no filemarks (cut short, or a set still
	//! being appended) and sets past those read cannot be placed -- a container's past its first, a plain file's past
	//! its last whole one (its walk stopped at a block that did not read).
	bool sets_known = true;
	//! Any data or log stream carries media-format attribute 0x100 (BACKUP … WITH CHECKSUM, E2§7).
	bool checksums = false;

	//! The MTF stream the parsers read: the file, or a container's data set.
	const RandomAccess &Stream() const;
};

//! A file of a backup as it was opened: what the cache key and a statement's binding match.
struct BackupFileKey {
	std::string path;
	uint64_t size = 0;
	std::string version;  // ByteSource::VersionTag
};

//! A media set's families, ordered by family sequence number (a container's from its media label).
struct OpenedHeaders {
	//! This backup among every one opened: what its files' bindings name (FileBinding::backup).
	uint64_t id = 0;
	//! Spec 101 D1: which backup set of its files it is (RESTORE's FILE = n, from 1): the same in every family.
	uint32_t position = 1;
	//! Its files by number, in the order they were opened.
	std::vector<BackupFileKey> files;
	//! A backup opened for one call keeps its statement's files, and reads through them on any thread
	//! (BoundFile's `own`); one held for every statement (OpenedBackup) keeps none. Before the families,
	//! which read through them.
	std::unique_ptr<StatementFiles> own_files;
	std::unique_ptr<FileBinding> own_binding;
	std::vector<std::unique_ptr<OpenedFamily>> families;

	const std::string &Path(size_t file) const {
		return files[file].path;
	}

	const BackupSetHeader &Set() const {
		return families.front()->set;
	}
	bool Compressed() const {
		return families.front()->container;
	}
	//! Spec 087: a TDE database's backup -- its container header names the DEK (a compressed one, E4c) or an
	//! SFIN of its data files does (D10) -- and, when it is, the certificate's thumbprint that wraps the DEK.
	bool Tde(Thumbprint *thumbprint = nullptr) const;
	//! Spec 101 part 5: a TDE database's DEK as the backup carries it -- the certificate's thumbprint and the wrapped
	//! key, from a compressed one's container header (E4c) or an SFIN of its files (087 D10; a log backup has no boot
	//! page). False for a backup of no TDE database; true with `wrapped` empty when it is one and names no DEK.
	bool TdeDek(Thumbprint &thumbprint, std::vector<uint8_t> &wrapped) const;
	//! Spec 101 part 5 (E3): the DEKs its VLFs' MSTL blocks name, one a VLF (the first family's: every family lists
	//! the same); none for a backup whose log is all in clear.
	std::vector<LogDek> LogDeks() const;
	//! The DEK the last VLF of its log names, once RequireLogKey gave it: its database's as the backup ended; with no
	//! VLF naming one, the one its file list names. Null when none is named.
	std::shared_ptr<const ContentKey> LatestLogKey() const;
	//! Spec 101 part 4: the stream its log is read through, in log order -- the first family's for a set of one
	//! family, the families' units dealt back (StripedLog, from their MSTL blocks, made at the first call) for a
	//! striped one -- and, for a TDE database's or one whose VLFs name a DEK (part 5), a TdeLog over it decrypting each
	//! encrypted block under its VLF's DEK, as HoldLogKeys gave them. What every reader of the log reads, and its log
	//! map's positions are offsets in.
	const RandomAccess &LogStream() const;
	//! The log tail over LogStream(): the first family's MQTL streams, or the striped log's ranges.
	LogTailReader LogTail() const;
	//! Spec 101 part 5: the DEKs LogStream()'s TdeLog decrypts with -- by VLF, the database's for a VLF naming none,
	//! and by wrapped key -- as OpenedBackup::RequireLogKey selected them for the latest statement.
	struct HeldKey {
		std::vector<uint8_t> wrapped;
		Thumbprint thumbprint;	// the certificate wrapping it: its secret asked again (OpenedBackup::RequireKeysHeld)
		std::shared_ptr<const ContentKey> key;
	};
	struct LogKeys {
		std::map<uint32_t, std::shared_ptr<const ContentKey>> by_vlf;
		std::shared_ptr<const ContentKey> database;
		std::vector<HeldKey> by_wrapped;
	};
	void HoldLogKeys(std::shared_ptr<const LogKeys> keys) const;
	//! The keys the latest statement selected (HoldLogKeys), null when none did.
	std::shared_ptr<const LogKeys> HeldLogKeys() const;
	//! The key a previous statement selected for `wrapped`, null when none did.
	std::shared_ptr<const ContentKey> HeldLogKey(const std::vector<uint8_t> &wrapped) const;
	//! Whether its log may hold encrypted blocks: a TDE database's backup, or one whose VLFs name a DEK. Asked once.
	bool EncryptedLog() const;

private:
	//! The stream of LogStream() before a TDE database's decryption: the first family's, or the StripedLog.
	const RandomAccess &PlainLogStream() const;

	mutable std::mutex striped_lock_;
	mutable std::unique_ptr<StripedLog> striped_;
	mutable std::unique_ptr<TdeLog> tde_log_;
	mutable std::shared_ptr<const LogKeys> log_keys_;  // std::atomic_load / _store
	mutable std::atomic<int> encrypted_log_{-1};	   // -1 not asked yet
};

//! Spec 087 D10: what a file of a backup says in clear, read without a key -- whether it is a container, and
//! its header (the flags, the encryptor's and the DEK's thumbprints). Nothing past the header is read for the first
//! set; for a later `position` the file's filemarks too: one the file has not is a FormatError, as with the key.
struct ClearFileHeader {
	std::string path;
	bool container = false;
	ContainerHeader header;
};
std::vector<ClearFileHeader> ReadClearHeaders(ClientContext &context, const std::vector<std::string> &paths,
											  uint32_t position = 1);

//! Stages 2 and 3 of an opened backup (spec 085 § Data structures, task 11b): where each page's
//! latest copy lies (the page index, D4a, DQ-41) and which pages are live (the allocation map), and
//! the PageStore over both. Keeps `headers` (its streams) by reference.
struct OpenedPages {
	std::vector<ContainerFamily> containers;  // one per family; a plain family's is empty
	std::vector<FamilyStream> streams;
	PageIndex index;
	std::unique_ptr<AllocationMap> allocation;
	std::unique_ptr<PageStore> store;
	//! Its FILESTREAM columns' values' files, over its base's (spec 101 E8).
	FileStreams files;
};

//! Spec 090 C3's speed-ups (PR 6): the pages a log backup's data section carries (BULK_LOGGED's extents, whole ones,
//! E25), as their headers name them -- its allocation pages too --, with no backup under it: what a minimally logged
//! operation wrote, which no record of the log says. The section is read once, through the statement's files bound to
//! the thread; `hold` is given the bytes the lists take before they are built. None for one with no data section.
std::vector<CarriedPage> CarriedPagesOf(const OpenedHeaders &headers, const std::function<void(uint64_t)> &hold);

//! Spec 101 E12: data files (and FILESTREAM containers), by id, that a backup leaves out and `pages`, another's, carry.
struct SuppliedFiles {
	const OpenedPages *pages = nullptr;
	std::vector<uint32_t> files;
	std::shared_ptr<const PageKeys> keys;  // OpenedBackup::OwnPageKeys
};

struct OpenPagesOptions {
	//! DQ-41: a container's pass searched by resync from any offset (trusted row data only).
	bool trust_layout = false;
	//! Spec 097 task 6: PageIndexOptions::region_bytes (a remote file's cache block); 0: none counted.
	uint64_t region_bytes = 0;
	//! Spec 097 (owner, 2026-12-01): PageIndexOptions::verify_checksums, set under strict_layout.
	bool verify_checksums = false;
	//! Spec 097 task 5: the bytes the searches' samples may take, all passes together (0: PassSearch's default cap);
	//! a share of DuckDB's memory limit. Their memory counts in the cache entry's estimate (Reweigh, as a statement
	//! opens it).
	uint64_t search_memory = 0;
	//! Spec 097 task 10 (item 4): PageIndexOptions::warm_bytes; a share of DuckDB's memory limit, 0: no cap.
	uint64_t warm_memory = 0;
	//! Task 24 (D12): a differential's pages over these, its full's (chain checked by the caller):
	//! its own passes win, liveness from the overlaid allocation pages. Must outlive the pages.
	const PageIndex *base = nullptr;
	//! And its files (OpenedPages::files), set with it.
	const FileStreams *base_files = nullptr;
	//! And its allocation, set with it: a data file it leaves out (spec 101 E11) is left out of a log version too.
	const AllocationMap *base_allocation = nullptr;
	//! And its backup set, set with it: a data file it does not list was added since (spec 101 E16).
	const BackupSetHeader *base_set = nullptr;
	//! And the data backup under it all, `base` or below it on a log version's path, with its allocation: a data file
	//! it holds copies of was not added since, though a log backup between does not list it.
	const BackupSetHeader *data_set = nullptr;
	const AllocationMap *data_allocation = nullptr;
	//! Spec 101 E12: the files the backup leaves out that others supply. Must outlive the pages.
	std::vector<SuppliedFiles> parts;
	//! Spec 101 E15: some of them are of another time than the backup, for a log version to bring to one: its copies
	//! are no state (PageStore::LogVersionCopy).
	bool brought = false;
	//! Spec 101 E12: the backup is opened to supply files to another, so it may be one without the primary file.
	bool as_part = false;
	//! Spec 090 C2a: a log backup's data section over `base` -- the version before it on a log version's path --, as
	//! a differential's pages are over its full's: under BULK_LOGGED the extents its bulk operations changed, as the
	//! log backup copied them, and their GAM intervals' allocation pages (spec 090 D12, measured on bulk_logged).
	//! Its passes are mapped by their headers (PageIndexOptions::by_headers).
	bool log_extents = false;
	//! Spec 087 (TDE): the database's DEK, given the certificate's thumbprint and the wrapped key its boot page
	//! holds (FCBFileDEK); the caller's selection of a secret (D3). Unset, a TDE backup is refused by name.
	std::function<std::shared_ptr<const ContentKey>(const Thumbprint &, const std::vector<uint8_t> &)> tde_key;
};

//! The pages of the full backup `headers` holds, or of a differential over its full's
//! (`options.base`, task 24). A log backup has no data pages, and a differential with no base is
//! refused by name. The header scans read the
//! families as parallel ranges (D3a) through the statement files read on the thread, and so does a
//! searched pass's fallback later (BoundPassMapper): the pages live as long as `headers`.
std::unique_ptr<OpenedPages> OpenBackupPages(const OpenedHeaders &headers,
											 const OpenPagesOptions &options = OpenPagesOptions());
//! As above, for a backup opened for one call (the tests). `context` is not kept.
std::unique_ptr<OpenedPages> OpenBackupPages(ClientContext &context, const OpenedHeaders &headers,
											 const OpenPagesOptions &options = OpenPagesOptions());

//! The pages each in-row allocation unit's IAM chain lists, in page order, each once: walked at a
//! table's first scan and kept with the opened backup (task 23), so a later scan reads no IAM page
//! again. Its bytes count in the cache entry's estimate.
class UnitPageCache {
public:
	//! The unit's list, `build`'s answer the first time it is asked for.
	std::shared_ptr<const std::vector<PagePointer>> Get(uint64_t auid,
														const std::function<std::vector<PagePointer>()> &build);
	//! The pages a unit's IAM chain lists, counted (`count`'s answer the first time): an off-row unit's size, which
	//! sizes the scan's units (spec 097 D8, UnitPagesOf) with no list kept and no chain walked again (review of #711).
	uint64_t PageCount(uint64_t auid, const std::function<uint64_t()> &count);
	size_t MemoryBytes();

private:
	std::mutex lock_;
	std::unordered_map<uint64_t, std::shared_ptr<const std::vector<PagePointer>>> units_;
	std::unordered_map<uint64_t, uint64_t> counts_;
};

//! Memory the reader allocates itself -- the log tail's summary, the chunk its cursor reads (D17) -- held against
//! DuckDB's memory_limit: mssql::ReservedBytes, shared with the TDS paths since spec 099.
using mssql::ReservedBytes;

//! Spec 090 restore mode: what recovering a full backup's own tail gave (OpenedBackup::Recovered) -- its pages as
//! RESTORE ... WITH RECOVERY leaves them, read through `store` (the entry's index and allocation, with `pages`
//! before the copies), the pages the tail laid out by allocation unit (beside the units' IAM chains, which stop at an
//! IAM page the tail laid out), and the units it could not make exact (D7), each with why.
struct RecoveredBackup {
	//! The pages recovered, the allocation the tail set, each laid-out page's unit, the pages laid out by unit.
	RecoveredPages pages;
	//! Spec 090 PR 2 (D10): the catalog as RESTORE gives it -- its base tables read over the pages pass 1 recovered,
	//! the model built from them: a table created, dropped, renamed or altered by a transaction the tail commits is
	//! here as it is at LastLSN.
	std::unique_ptr<BootstrapTables> tables;
	std::shared_ptr<const CatalogModel> model;
	//! The units recovery plans (the catalog's and the rows' RecoveryPlan::units): a table any of whose base units is
	//! not among them -- an internal table, a guarded one -- is read as the backup copied it, in the copy's catalog,
	//! with D11's status.
	std::unordered_set<uint64_t> units;
	//! The catalog's units pass 1 could not make exact, each with why (D7); a table's own are its RecoveredTable's.
	std::map<uint64_t, std::string> unrecoverable;
	//! Spec 090 D11: the plan of the final catalog's tables (PlanRecovery; its defining units those pass 1 could not
	//! recover), a table's recovery takes its units' from (OpenedBackup::RecoveredTableOf).
	std::unique_ptr<RecoveryPlan> rows;
	//! The units of the tables recovery does not cover (RecoveryPlan::guarded: ROW / PAGE, a columnstore's delete
	//! bitmap, a layout), each with why: read as copied, D11's status deciding (spec 090's guards apply "with tail
	//! records").
	std::map<uint64_t, std::string> guarded;
	//! Spec 090 PR 4: those of them the tail holds no record of (none in its log map, an allocation record filed under
	//! the unit included): exact as copied, they keep no table from being recovered (KeepsFromRecovery).
	std::unordered_set<uint64_t> untouched;
	//! Spec 090 (row counts): pass 1's -- by rowset, where the log last set its count (the final catalog's rcrows), and
	//! the rows a LOP_HOBT_DELTA logged after it (RecoveredState::row_count_base, rows_logged). A recovered table's
	//! count is its rowsets' rcrows, those rows, and its RecoveredTable::row_delta (RecoveredRowCount).
	std::unordered_map<uint64_t, Lsn> row_count_base;
	std::unordered_map<uint64_t, int64_t> rows_logged;
	//! Whether pass 1 recovered sysrowsets, so the final catalog's rcrows are the counts these bases name: else the
	//! catalog's count stands (RecoveredRowCount).
	bool row_counts = false;
	uint64_t redone = 0;
	uint64_t undone = 0;
	size_t open_transactions = 0;
	//! Spec 089 D2: W of this state -- the lower of its LastLSN and the BEGIN of the oldest transaction open at it (one
	//! recovery undoes). A page of a later state whose LSN lies below W holds what it holds here, so a change between
	//! this state and a later one lies on a page written at W or past it (LastLSN is the next record's, not this
	//! state's): a transaction undone here that commits later leaves its pages at LSNs below LastLSN (files-as-base,
	//! E25 §4). A transaction open at LastLSN with no BEGIN in the tail began before it, somewhere unknown: W is then
	//! no higher than the tail's start (BackupSetHeader::TailStart), as a copy read without recovery has it. Spec 090
	//! C2a: a log version's over its path's merged map -- its own LastLSN, and with no BEGIN on the path its base's
	//! tail's start.
	Lsn watermark;
	//! Under accelerated database recovery: the transactions this state is without -- those aborted on its path, its
	//! data backup's log and each log backup's, and those open at its LastLSN --, by which its stores resolve a row
	//! (PageStore::UseUndone). Null otherwise.
	std::shared_ptr<const UndoneTransactions> undone_transactions;
	//! The version store's pages recovery changed (`pages.source`), in DuckDB's buffer-managed memory. Null when none.
	std::shared_ptr<const SpilledPages> versions;
	std::unique_ptr<PageStore> store;

	uint64_t MemoryBytes() const;
};

//! Spec 090 C2a (D12): what a recovery of an entry reads -- a data backup's own tail, or a log version's path: its
//! base's tail, then its log backups, each file through its own log map, one record stream (ChainRecordCursor).
struct RecoveryInput {
	std::vector<ChainFile> files;
	//! What the recovery's context reads (RecoveryContext::map): the tail's, or the path's merged (MergeChainMaps) with
	//! the layouts of the pages its log backups carry (OpenedBackup::ChainMap).
	const LogMap *map = nullptr;
	//! The base's FirstLSN and CheckpointLSN, the version's LastLSN.
	TailBounds bounds;
	//! Each file's D11 summary: a unit's changed pages, their sketches united (PageSketch::Merge, an estimate bounded
	//! by the row changes, ChangedPages).
	std::vector<const FuzzySummary *> summaries;

	uint64_t ChangedPages(uint64_t unit) const;
	//! The records of `units` (and, `allocation`, the allocation records) along the files, from file `first_file` on
	//! (spec 090 C2b: the files after the redo stage a log version resumes from).
	std::unique_ptr<ChainRecordCursor> Cursor(std::vector<uint64_t> units, bool allocation,
											  size_t first_file = 0) const {
		std::vector<ChainFile> from(files.begin() + static_cast<std::ptrdiff_t>(std::min(first_file, files.size())),
									files.end());
		return std::unique_ptr<ChainRecordCursor>(new ChainRecordCursor(std::move(from), std::move(units), allocation));
	}
};

//! Spec 090 PR 4: whether `unit`, a base unit of a table of `s`'s final catalog, keeps the table from being recovered
//! -- read as copied, D11's status deciding: recovery plans it not (an internal table's), or it is guarded and the tail
//! holds records of it. A guarded unit the tail never touched is exact as copied (the guards apply "with tail
//! records"). The one rule the scan (BindCoverage), RecoveredTableOf and the listing's status ask.
bool KeepsFromRecovery(const RecoveredBackup &s, uint64_t unit);

//! Spec 090 D11: one table recovered alone, at the first statement that binds it under recovery
//! (OpenedBackup::RecoveredTableOf): its units' records read through the log map, redone over the copies and the open
//! transactions' undone, over the catalog stage -- its pages lie over the stage's (RecoveredPages::base).
struct RecoveredTable {
	std::shared_ptr<const RecoveredBackup> stage;  // what its pages lie over, kept alive
	//! Spec 090 D11 step 1.5b: its changed pages in DuckDB's buffer-managed memory (`spilled`, pages.source), alive
	//! while a statement holds the table (a backup is read once in the main cases: owner 2026-12-06); null in a verdict
	//! kept by the entry (OpenedBackup::RecoveredTableOf), which says only what recovery could not make exact.
	RecoveredPages pages;
	std::shared_ptr<const SpilledPages> spilled;
	//! Its units recovery could not make exact, each with why (D7).
	std::map<uint64_t, std::string> unrecoverable;
	//! Spec 090 (row counts): by in-row unit, the rows its records inserted and deleted after its rowset's count was
	//! last set, those undone taken back (RecoveredState::row_delta). Kept in a verdict too.
	std::unordered_map<uint64_t, int64_t> row_delta;
	std::unique_ptr<PageStore> store;
	uint64_t redone = 0;
	uint64_t undone = 0;
	size_t open_transactions = 0;
	//! What it holds on the heap (the pages' index, the layouts), reserved while it lives (the blocks are the buffer
	//! manager's).
	std::unique_ptr<ReservedBytes> memory;

	uint64_t MemoryBytes() const;
};

//! Stages 1-4 but the model, held for every statement that opens the same files (spec 085 D9, task
//! 22): the DuckDB instance's ObjectCache entry, keyed by every file's path, size and version tag,
//! evictable by its memory. Stages 2-4 (the pages, the boot page checked against the trailer, the
//! bootstrap tables) are built by the first statement that needs them, once (EnsureTables). An
//! attached catalog would hold one too. Reads only through a statement's files bound to the thread.
class OpenedBackup : public ObjectCacheEntry {
public:
	//! `base`: a differential's full (task 24, D12), whose stages this one's pages lie over; its chain is
	//! checked by the caller (CheckDifferentialBase). `strict_layout` (spec 097 D2): a container's passes found
	//! by DQ-41's walk, not by resync; an overlay's is its full's.
	//! `parts` (spec 101 E12): the backups that supply files this one leaves out.
	struct Part {
		shared_ptr<OpenedBackup> backup;
		std::vector<uint32_t> files;
		bool brought = false;  // spec 101 E15 (HistoryPart)
	};
	explicit OpenedBackup(std::unique_ptr<OpenedHeaders> headers, shared_ptr<OpenedBackup> base = nullptr,
						  bool strict_layout = false, std::vector<Part> parts = std::vector<Part>());
	//! Spec 101 E15: the backup whose own log tail a log version's path starts with: a data version's own, or its
	//! part's `brought` whose tail starts first, before it. Every record from there on is then on the path once.
	const OpenedBackup &TailSource() const;
	//! And of those the one that ends first: the path's log backups continue it.
	const OpenedBackup &EndsFirst() const;
	//! Spec 097 D2: how its containers' passes are found (part of its ObjectCache key).
	bool StrictLayout() const {
		return strict_layout_;
	}

	const OpenedHeaders &Headers() const {
		return *headers_;
	}
	//! Stages 2-4, built now when they are not; true when this call built them. A second statement
	//! waits for the first's build, asking `context` for an interrupt meanwhile. FormatError naming the
	//! backup when they cannot be (a log backup, a differential); asked again, they are tried again.
	//! Spec 097 task 6: `sweep` (mssql_backup_sweep, an ATTACH's sweep): its searched passes -- and its full's --
	//! swept (SweepSearchedPasses) before the bootstrap tables are read, or now when they were. Without it, stages
	//! built before are swept where their reads cover half a pass and the sweep pays (SweepWhenWanted).
	//! Spec 101 E12: `pages_only`, for a backup that supplies files to another: its pages alone (Pages, not Tables),
	//! which a backup without the primary data file has too.
	bool EnsureTables(ClientContext &context, bool sweep = false, bool pages_only = false);
	//! Spec 101 E15: the DEKs of its pages, its full's below it, where the backup itself names none -- a compressed
	//! backup of encrypted pages (2017) names it in the boot page, which one without the primary file has not --: those
	//! its own logs' last VLFs name, null where none does or no secret has it (the version's then,
	//! PageIndex::SetParts). Its pages are open.
	std::shared_ptr<const PageKeys> OwnPageKeys(ClientContext &context) const;
	//! Measures what the entry holds now (the searches' samples, the GAM intervals and PFS pages grow
	//! as statements read) and keeps it for GetEstimatedCacheMemory; true when it changed. Never called
	//! under the ObjectCache's lock: the measures take the index's and the searches' locks, and a
	//! fallback holding them reads through the buffer pool, whose eviction takes the cache's.
	bool Reweigh();
	//! After EnsureTables.
	const OpenedPages &Pages() const {
		return *pages_;
	}
	const BootstrapTables &Tables() const {
		return *tables_;
	}
	//! The in-row units' page lists the scans have walked (task 23).
	UnitPageCache &UnitPages() const {
		return unit_pages_;
	}
	//! A differential's full, a log version's version before it (spec 090 C2a), or none.
	const shared_ptr<OpenedBackup> &Base() const {
		return base_;
	}
	const std::vector<Part> &Parts() const {
		return parts_;
	}
	//! Spec 090 C2a (D12): a log version -- a log backup's entry over the version before it on its path (its base: a
	//! log version, or the full or differential the path starts from). Its pages are its base's, with its data section
	//! (BULK_LOGGED's extents, OpenPagesOptions::log_extents) over them; its state is recovered over its path.
	bool IsLogVersion() const;
	//! Spec 090 C2a: what its recovery reads (RecoveryInput): its own tail, or its path's files. Each file's log is
	//! read now when it is not (Fuzzy), through the statement's files bound to the thread; a TDE log is refused by
	//! name.
	RecoveryInput RecoveryInputOf(ClientContext &context) const;
	//! Spec 090 C2b (D12): its redo stage -- a log version's pass 1 at its LastLSN before its undo (RecoveryRun::Save),
	//! in DuckDB's buffer-managed blocks --, once its recovery built it; null otherwise. The next version on its path
	//! resumes from it.
	std::shared_ptr<const SpilledBytes> RedoStage() const;
	//! The place in `path` (PathOf's) of the last log backup with which a data file its newest entry has came under the
	//! id of an earlier file of the path; 0 with none. No redo stage from before it is resumed from (spec 101 E16).
	static size_t ReusedFileIdAt(const std::vector<const OpenedBackup *> &path);
	//! Spec 087 D4: every key this entry has unwrapped -- its containers' (the backup's key, a compressed TDE
	//! backup's DEK) and, once its pages are built, an uncompressed TDE backup's DEK -- still held by the secret
	//! D3 selects, else refused by name. Asked by every statement that opens the entry (from the opened-file
	//! cache, as an attached backup); its base is asked by the base's own open.
	void RequireKeysHeld(ClientContext &context) const;
	//! Spec 101 part 5: a TDE database's log made readable for this statement -- each DEK its VLFs (and its files)
	//! name, one unwrap a wrapped key: one a previous statement, the pages' build or the container's open selected,
	//! its secret asked again (087 D4 / D13, RequireBackupKeySecret), else selected now (087 D3, `mssql_backup_key`,
	//! locally or by the secret's storage: MissingBackupKey when no secret holds it) -- given to the headers' log
	//! stream (HoldLogKeys). Nothing for a backup whose log is in clear; a FormatError for a TDE one naming no DEK.
	//! Every reader of the log asks it first -- before it serves what it keeps of the log, the summary or a recovered
	//! state, as much as before it reads -- and it answers once a statement (DuckDB's query number).
	void RequireLogKey(ClientContext &context) const;
	//! Spec 101 part 2 step B-2: the DEKs its live checkpoint files are encrypted under, each file's header naming its
	//! own (an older DEK's or certificate's files stay under it), selected or asked again as RequireLogKey's are.
	//! Nothing for a backup carrying them in clear; a FormatError where the backup lacks the checkpoint's root.
	//! InMemory asks it, every statement.
	void RequireCheckpointKeys(ClientContext &context) const;
	//! Why table `object_id`'s rows are not read though every key asked for is held: a live checkpoint file its scan
	//! opens is encrypted and names no DEK. Empty: they are, a SCHEMA_ONLY table's always.
	std::string InMemoryKeyless(int32_t object_id) const;
	//! RequireLogKey of this backup and of each one before it on its log version's path (spec 090 D12): what a
	//! recovered state of the path was made from (a stage reaches only a caller holding every key of its path).
	void RequirePathLogKeys(ClientContext &context) const;
	//! Stage 5 (D11, task 27): what the backup's log tail says, read now when it is not -- through
	//! OpenedHeaders::LogTail(), a set of one family's MQTL streams or a striped set's families dealt back into log
	//! order (spec 101 part 4, E2), through the statement's files bound to the thread -- and kept. Read outside the
	//! entry's locks; a second statement waits for the first's read in 100 ms slices that ask `context` for an
	//! interrupt. A FormatError naming the backup when the tail is not a log's, or not read whole: kept too and thrown
	//! again whenever asked (review of #591: each statement read the whole tail again only to throw again; the files of
	//! an entry do not change). An interrupt, or memory DuckDB cannot give, keeps nothing. Meaningful for a data backup
	//! (a log backup's records are its whole content, not a tail). `built`: whether this call read it. The summary's
	//! memory, and the cursor's while it reads, is reserved with DuckDB as it grows (D17) and held by the entry
	//! (ReleaseReservations).
	const FuzzySummary &Fuzzy(ClientContext &context, bool *built = nullptr) const;
	//! Spec 090 D11: the tail's log map, built by Fuzzy's pass and kept with its summary (reserved with it).
	const LogMap &TailMap(ClientContext &context) const;
	//! Spec 090 D11 (2026-12-08): what D11's status reads (ShowingOf) -- some units' records through the tail's log
	//! map, or the whole tail's -- in log order, through the statement's files bound to the thread: the cursor's
	//! blocks and the judge's pages (ShowingPageBudget) reserved with DuckDB while it reads, an interrupt asked every
	//! 4,096 records.
	UnitRecords UnitRecordsOf(ClientContext &context) const;
	RecordStream TailRecordsOf(ClientContext &context) const;
	//! The pages whose copies' states a status holds at once (SHOWING_PAGE_BYTES each): a sixteenth of
	//! memory_limit, 16 MB at least; past it ShowingOf reads the records again in passes. 0 (no bound) with no limit.
	static uint64_t ShowingPageBudget(ClientContext &context);
	//! ShowingOf's `hold`: what the judgement holds reserved in `memory` as it grows (D17), an interrupt asked.
	static std::function<void(uint64_t)> ShowingHold(ClientContext &context, ReservedBytes &memory);
	//! Spec 088 task 7b: a clustered columnstore's metadata -- syscsrowgroups, syscscolsegments, syscsdictionaries
	//! -- read at the first scan of one, through the statement's files, and kept for the entry's life (the files do
	//! not change under it). Its memory is reserved with DuckDB before it is read, by a bound from the three tables'
	//! IAM chains, then at the size kept (D17, ReservedBytes): memory the pool cannot give refuses the scan by name.
	//! A FormatError of the metadata is kept and thrown again; a pending or zero-copied page and a changed file are
	//! not (the scan's policy decides, statement by statement). A second statement waits for the first's read in
	//! 100 ms slices that ask `context` for an interrupt. `built`: whether this call read it.
	//! Spec 090 PR 4: `stage` (this entry's Recovered) reads it over restore mode's catalog instead -- the stage's
	//! pages and tables, the rowgroups, segments and dictionaries as RESTORE gives them --, kept beside the copy's.
	std::shared_ptr<const columnstore::ColumnstoreMetadata> Columnstore(ClientContext &context, bool *built = nullptr,
																		const RecoveredBackup *stage = nullptr) const;
	//! Spec 101 part 2: its memory-optimized tables -- the containers' files, the checkpoint the boot page names, what
	//! the log tail did to the tables --, read at the first scan of one and kept, as Columnstore is.
	//! A log version's (step B-3): the version before it, with its own log backup's changes.
	std::shared_ptr<const InMemoryTables> InMemory(ClientContext &context, bool *built = nullptr) const;
	//! The logs InMemory's tables were read from, in its order (a scan's), through the statement's files.
	std::vector<InMemoryLog> InMemoryLogs() const;
	//! Spec 090 D11: table `t` of the final catalog (`stage`'s) recovered alone: its units' records, through the tail's
	//! log map, over the catalog stage. Its pages live while a statement holds it (step 1.5b: a statement after
	//! recovers it again); what recovery could not make exact is kept with the entry, so `pages` false (a listing's
	//! status) answers from it with no pages when it is known. A statement waits for another's build in 100 ms slices
	//! that ask for an interrupt. Null when recovery plans none of `t`'s units (a guarded or an internal table: read as
	//! copied). Through the statement's files bound to the thread.
	std::shared_ptr<const RecoveredTable> RecoveredTableOf(ClientContext &context,
														   const std::shared_ptr<const RecoveredBackup> &stage,
														   const CatalogTable &t, bool *built = nullptr,
														   bool pages = true) const;
	//! Spec 090 restore mode (D1, D10, D11): the catalog stage -- the catalog's base tables and the allocation
	//! recovered from their records alone, read again through the tail's log map (TailMap), the final catalog read
	//! over them, the rows' plan of its tables (each recovered alone: RecoveredTableOf) -- built at the first statement
	//! that asks, through its files bound to the thread, and kept (the tail does not change under the entry). `model`
	//! is the copy's whole catalog model. A full backup or a differential over its full (PR 3); a log backup refused.
	//! As Fuzzy: one build at a time, the others waiting in 100 ms slices that ask for an interrupt; a FormatError kept
	//! and thrown again, a pending or zero-copied page and a changed file not; its memory reserved as it grows (D17)
	//! and given back with the other stages' (ReleaseReservations).
	std::shared_ptr<const RecoveredBackup> Recovered(ClientContext &context, const CatalogModel &model,
													 bool *built = nullptr) const;
	//! The recovered state a statement already built; null when none did. A recovery that failed throws its kept error
	//! here, so a scan does not build the whole catalog model that only a build needs to hear it (review of #724).
	std::shared_ptr<const RecoveredBackup> RecoveredIfBuilt() const {
		std::lock_guard<std::mutex> guard(recovery_lock_);
		if (!recovery_error_.empty()) {
			throw FormatError(recovery_error_);
		}
		return recovered_;	// set only once built
	}
	//! Gives back what the stages hold reserved (the tail's summary, the columnstore metadata, the recovered state):
	//! once the opened-file
	//! cache holds the entry, whose estimate counts them (Reweigh), it is the cache's reservation. An entry not
	//! cached keeps them for its life.
	void ReleaseReservations() const;
	//! Spec 090 C5: the first record a STOPAT of `ticks` (1/300 s since 1900-01-01) leaves out of this log backup's
	//! log, looked for from `from` on (StopsAt), into `stop` -- its LastLSN when that is past its last record --; false
	//! when the STOPAT does not stop in it. The log is read up to it, through the statement's files bound to the
	//! thread; the answers are kept.
	bool FindStop(ClientContext &context, int64_t ticks, const Lsn &from, Lsn &stop) const;
	//! Whether the entry still holds a stage's memory reserved (ReleaseReservations not yet called).
	bool HoldsReservations() const;
	//! The tables' D11 status over this backup's tail and its own pages, kept per unit (FuzzinessMemo).
	FuzzinessMemo &Fuzziness() const {
		return fuzziness_;
	}

	static std::string ObjectType() {
		return "mssql_backup_opened";
	}
	std::string GetObjectType() override {
		return ObjectType();
	}
	//! The last Reweigh's measure: read under the ObjectCache's lock, so it takes no lock of its own.
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx(estimate_.load(std::memory_order_relaxed));
	}

	//! Accelerated database recovery: the stages were built with the aborted transactions not known for want of a key,
	//! its full's or an earlier version's included: such an entry is not taken from the cache again (KeysStillHeld).
	bool AbortedKeyMissing() const {
		return aborted_key_missing_.load(std::memory_order_acquire) || (base_ && base_->AbortedKeyMissing());
	}

private:
	//! Spec 097 task 6: built stages swept as EnsureTables says, its full's first.
	void SweepBuilt(ClientContext &context, bool sweep);
	//! Accelerated database recovery: the aborted transactions whose rows the pages may hold, from the backup's log
	//! tail (Fuzzy, read here for such a database alone), given to `store` before a row is read through it, the
	//! catalog's among them. A tail not read is noted (PageStore::NoteUnresolved): the rows are then as copied.
	void TakeAborted(ClientContext &context, PageStore &store) const;
	//! No secret held the key of the log TakeAborted read (a TDE database's, its certificate rotated along the log).
	mutable std::atomic<bool> aborted_key_missing_{false};
	//! BootPage::row_versions of the boot page as copied (a log version's: its base's).
	std::atomic<bool> row_versions_{false};
	std::atomic<bool> versions_on_{false};	// BootPage::versions_on, as it

	std::unique_ptr<OpenedHeaders> headers_;
	shared_ptr<OpenedBackup> base_;
	std::vector<Part> parts_;
	bool strict_layout_ = false;
	mutable std::mutex lock_;
	std::condition_variable built_;
	bool building_ = false;
	std::unique_ptr<OpenedPages> pages_;
	std::unique_ptr<BootstrapTables> tables_;
	mutable UnitPageCache unit_pages_;
	mutable std::mutex fuzzy_lock_;
	mutable std::condition_variable fuzzy_built_;
	mutable bool fuzzy_building_ = false;
	mutable std::unique_ptr<FuzzySummary> fuzzy_;
	mutable std::unique_ptr<LogMap> log_map_;
	//! Why the tail was not read, when it could not be (a FormatError's text): thrown again.
	mutable std::string fuzzy_error_;
	//! The summary's memory reserved with DuckDB, until ReleaseReservations (fuzzy_lock_).
	mutable std::unique_ptr<ReservedBytes> fuzzy_memory_;
	//! What is read once and kept: a columnstore metadata (Columnstore), the memory-optimized tables (InMemory).
	template <class T>
	struct KeptSlot {
		std::mutex lock;
		std::condition_variable built;
		bool building = false;
		std::shared_ptr<const T> metadata;
		std::string error;	// why it was not read (a FormatError's text): thrown again
		//! Its memory reserved with DuckDB, until ReleaseReservations (`lock`).
		std::unique_ptr<ReservedBytes> memory;
	};
	using ColumnstoreSlot = KeptSlot<columnstore::ColumnstoreMetadata>;
	//! The copy's, and (spec 090 PR 4) restore mode's, over the stage (recovered_).
	mutable ColumnstoreSlot columnstore_;
	mutable ColumnstoreSlot recovered_columnstore_;
	mutable KeptSlot<InMemoryTables> in_memory_;
	//! `slot`'s, or `read`'s, one statement reading while the others wait in 100 ms slices that ask for an interrupt.
	//! A FormatError is kept and thrown again; a pending, zero-copied or changed file's page and an interrupt are not.
	template <class T>
	std::shared_ptr<const T> Kept(ClientContext &context, KeptSlot<T> &slot, bool *built, const std::string &what,
								  const std::function<std::shared_ptr<const T>(ReservedBytes &)> &read) const;
	mutable std::mutex recovery_lock_;
	mutable std::condition_variable recovery_built_;
	mutable bool recovery_building_ = false;
	mutable std::shared_ptr<const RecoveredBackup> recovered_;
	mutable std::string recovery_error_;
	mutable std::unique_ptr<ReservedBytes> recovery_memory_;
	//! Spec 090 C2b: a log version's redo stage (RedoStage), set with recovered_ (recovery_lock_). Its blocks are the
	//! buffer manager's, which evicts them to temp_directory under memory_limit (owner, 2026-12-19); its index alone is
	//! on the heap, counted in the entry's weight.
	mutable std::shared_ptr<const SpilledBytes> redo_stage_;
	//! Spec 090 C2a: a log version's path merged (ChainMap), built once and kept, its memory reserved with it.
	const LogMap &ChainMap(ClientContext &context, const std::vector<const OpenedBackup *> &path) const;
	//! Spec 090 C5: FindStop's answers, by the time and where it began (zero: no stop).
	mutable std::mutex stops_lock_;
	mutable std::map<std::string, Lsn> stops_;
	mutable std::mutex chain_lock_;
	mutable std::unique_ptr<LogMap> chain_map_;
	//! Under accelerated database recovery, the transactions its state is without (TailBounds::undone), of its path's
	//! logs: built by the first recovery's input and kept.
	mutable std::mutex undone_lock_;
	mutable std::shared_ptr<const UndoneTransactions> undone_;
	//! The pages its log backups' data sections carry whose last layout is that copy, by the unit their header names:
	//! laid out for that unit's rows with no record of it (RecoveredPages::formatted), as a FORMAT_PAGE's page is.
	mutable std::unordered_map<uint64_t, std::vector<PagePointer>> chain_extents_;
	//! The units such a page of may hold rows of a transaction open at the version's end: its m_lsn at or after that
	//! transaction's BEGIN (the oldest open one's; with no BEGIN on the path, its base's FirstLSN). A minimally logged
	//! write has no record to undo it by (097), so the unit is unrecoverable -- by name, with why.
	mutable std::map<uint64_t, std::string> chain_unsafe_;
	mutable std::unique_ptr<ReservedBytes> chain_memory_;
	//! Spec 090 D11: the tables recovered alone, by their planned units (recovery_lock_): the verdicts, kept, and the
	//! tables with their pages while a statement holds them (step 1.5b); those being built.
	mutable std::map<std::vector<uint64_t>, std::shared_ptr<const RecoveredTable>> recovered_tables_;
	mutable std::map<std::vector<uint64_t>, std::weak_ptr<const RecoveredTable>> live_tables_;
	mutable std::set<std::vector<uint64_t>> tables_building_;
	//! What the verdicts kept since the entry last gave its reservations back hold: one reservation for them all, at
	//! their exact sum (tables_memory_lock_; review: one per table, each rounded to a step, reserved 4 MiB a table).
	mutable std::mutex tables_memory_lock_;
	mutable std::unique_ptr<ReservedBytes> tables_memory_;
	mutable uint64_t tables_bytes_ = 0;
	mutable FuzzinessMemo fuzziness_;
	//! Held from a Reweigh's measure to its publication (review of #591: two at once could publish the
	//! older, smaller measure last, the entry charged for less than it held).
	std::mutex weigh_lock_;
	std::atomic<size_t> estimate_{0};
	//! The certificate that wraps an uncompressed TDE backup's DEK, set by the build that unwrapped it (before
	//! tde_dek_held_, released; read after it, acquired).
	Thumbprint tde_dek_thumbprint_{};
	std::shared_ptr<const ContentKey> tde_dek_key_;	 // and the key, whose origin D13 checks
	//! Spec 101 part 5: the wrapped key it was unwrapped from, so the log reuses it (RequireLogKey).
	std::vector<uint8_t> tde_dek_wrapped_;
	std::atomic<bool> tde_dek_held_{false};
	//! Spec 101 part 5: the statements (query numbers, unique within the database) RequireLogKey answered, the
	//! latest few.
	mutable std::mutex log_checked_lock_;
	mutable std::vector<idx_t> log_checked_;
	//! One key a wrapped DEK, added to `kept`: one already unwrapped -- for the log, the checkpoint files, the pages or
	//! the container --, its secret asked again, as RequireKeysHeld asks the pages' (087 D4: no key is used for a
	//! statement whose session holds no secret for it; D13: under the secret that unwrapped it), else selected now
	//! (087 D3).
	std::shared_ptr<const ContentKey> DekOf(ClientContext &context, const Thumbprint &thumbprint,
											const std::vector<uint8_t> &wrapped,
											std::vector<OpenedHeaders::HeldKey> &kept, UnwrapCache &cache) const;
	//! D4 / D13 of keys a statement selected for what not every statement reads (the log, the checkpoint files): a key
	//! moved is thrown, a secret gone is the refusal of the statement that needs it.
	void RequireNotMoved(ClientContext &context, const std::vector<OpenedHeaders::HeldKey> &keys) const;
	//! Spec 101 part 2 step B-2: the live checkpoint files that are encrypted, by GUID, each one's DEK by its place in
	//! `deks`. Read once; the keys RequireCheckpointKeys selected for them, by the same places. std::atomic_load /
	//! _store.
	struct CheckpointDeks {
		std::map<std::string, size_t> files;
		std::vector<OpenedHeaders::HeldKey> deks;  // their keys null
		//! The first file that is encrypted and names no DEK, by its path (empty: none): of rows or of their ends,
		//! which every table's scan opens but a SCHEMA_ONLY one's, and of MAX values.
		std::string keyless_rows;
		std::string keyless_large;
		//! With either: the SCHEMA_ONLY tables, and those with MAX values.
		std::set<int32_t> schema_only;
		std::set<int32_t> large;
	};
	std::shared_ptr<const CheckpointDeks> ReadCheckpointDeks() const;
	mutable std::shared_ptr<const CheckpointDeks> checkpoint_deks_;
	mutable std::shared_ptr<const std::vector<OpenedHeaders::HeldKey>> checkpoint_keys_;
};

//! `backup` put in the instance's ObjectCache under `key`, its estimate measured first when it still holds
//! its tail's summary reserved, which it then gives back: the cache's reservation counts it. Every Put of an
//! OpenedBackup goes through here; never under the cache's lock (Reweigh, OpenedBackup::Reweigh).
void PutInCache(ObjectCache &cache, const std::string &key, const shared_ptr<OpenedBackup> &backup);

//! A backup as one statement opened it: the shared state (from the cache, or built for it), the
//! statement's files and their binding to it. Reads of the backup run inside a BindFiles of `binding`.
struct OpenedForStatement {
	shared_ptr<OpenedBackup> backup;  // DuckDB's shared_ptr, the ObjectCache's
	std::unique_ptr<StatementFiles> files;
	//! A differential's: its full opened for the statement too, which `binding.also` binds.
	std::unique_ptr<OpenedForStatement> base;
	//! Spec 101 E12: the backups that supply files to it (OpenedBackup::Parts), opened too, in `binding.also`'s chain.
	std::vector<std::unique_ptr<OpenedForStatement>> parts;
	FileBinding binding;
	//! The ObjectCache key of the backup, empty when it is not cached (mssql_backup_cache off, or a file
	//! with no version tag).
	std::string cache_key;
	//! Spec 097 task 6: an attached backup's sweep (its ATTACH's); -1: the setting mssql_backup_sweep, read by the
	//! statement.
	int8_t sweep = -1;
};

//! OpenedBackup::Recovered of the statement's backup, put back in the opened-file cache when this call built it: the
//! cache's reservation counts it from there (as StatementTail does the summary's).
//! Spec 090 D11: OpenedBackup::RecoveredTableOf for a statement: a table built here hands the entry back to the
//! opened-file cache (its reservation given back, its memory weighed in), as StatementRecovered does.
std::shared_ptr<const RecoveredTable> StatementRecoveredTable(ClientContext &context, const OpenedForStatement &opened,
															  const std::shared_ptr<const RecoveredBackup> &stage,
															  const CatalogTable &t, bool pages = true);
std::shared_ptr<const RecoveredBackup> StatementRecovered(ClientContext &context, const OpenedForStatement &opened,
														  const CatalogModel &model);

//! `backup`'s log tail (stage 5, OpenedBackup::Fuzzy), read through the statement's files bound to the
//! thread; when it cannot be read, none, and one WARNING in duckdb_logs naming `function` and why: a
//! listing's status columns are NULL then, its other columns read (D13: refused at the narrowest scope).
//! A file that changed under the statement is an error naming `function` (InvalidInputException), as everywhere
//! in the reader: no page of it is an answer (review of #755).
const FuzzySummary *TailOrWarn(ClientContext &context, const OpenedForStatement &opened, const char *function);
//! `opened`'s log tail (OpenedBackup::Fuzzy); a summary just read is weighed into its cache entry (put
//! again when its measure changed), as the other stages are.
const FuzzySummary &StatementTail(ClientContext &context, const OpenedForStatement &opened);
//! `opened`'s columnstore metadata (OpenedBackup::Columnstore), weighed into its cache entry when just read, as the
//! tail's summary is (StatementTail).
std::shared_ptr<const columnstore::ColumnstoreMetadata> StatementColumnstore(ClientContext &context,
																			 const OpenedForStatement &opened,
																			 const RecoveredBackup *stage = nullptr);
//! `opened`'s memory-optimized tables (OpenedBackup::InMemory), weighed likewise.
std::shared_ptr<const InMemoryTables> StatementInMemory(ClientContext &context, const OpenedForStatement &opened);
//! Why `opened`'s memory-optimized tables are not read, empty when they are: a key they need, their log's or a live
//! checkpoint file's (a TDE backup taken WITH neither COMPRESSION nor CHECKSUM; an earlier certificate's among them),
//! that no secret gives, a root the backup does not carry or name (SQL Server 2014's), or a damaged one. A SCHEMA_ONLY
//! table is as the others: one stage reads them all. The checkpoint's root and, where TDE was ever on, its live files'
//! headers are read; never the log's records.
std::string InMemoryUnread(ClientContext &context, const OpenedForStatement &opened);

//! A backup attached as a catalog (ATTACH … (TYPE mssql_backup), task 23): what its ATTACH opened, held
//! for its life -- the opened backup (the ObjectCache's entry, which stays alive while attached even if
//! the cache evicts it) and its model, built once for the ATTACH's filters and exclusions, its
//! schemas filtered too. The file functions take its name in place of a path and read through it.
struct AttachedBackup {
	std::string name;
	shared_ptr<OpenedBackup> backup;
	std::string cache_key;	// the ObjectCache's, empty when not cached
	std::shared_ptr<const CatalogModel> model;
	//! Spec 090 PR 2: under its ATTACH's `recovery`, `model` is the final catalog's (its entries are) and this the
	//! copy's, filtered alike, which a call's `recovery := false` reads; null without it (`model` is the copy's).
	std::shared_ptr<const CatalogModel> copied_model;
	//! Under `recovery`: the tables recovery does not cover (unrecoverable, guarded, internal) as the copy describes
	//! them, under their final names (by object id): such a table is read as copied, in the copy's schema
	//! (BindCoverage), so its entry's columns are those (review of PR 2: an ALTER in the tail).
	std::map<int32_t, CatalogTable> read_as_copied;
	//! The ATTACH's schema_filter and schema_exclude; none: every schema.
	std::function<bool(const std::string &schema)> wants_schema;
	//! Its table_filter and table_exclude too (the model was built for them); none: every object.
	std::shared_ptr<const std::function<bool(const std::string &schema, const std::string &object)>> objects;
	//! Spec 097 D2: its ATTACH named strict_layout (its layout is `backup->StrictLayout()`); else it took the setting
	//! mssql_backup_strict_layout at the ATTACH.
	bool layout_given = false;
	//! Spec 097 task 6: its ATTACH's sweep, else the setting mssql_backup_sweep at the ATTACH: the backup's searched
	//! passes read whole when it is opened (the ATTACH's, a version's of a history).
	bool sweep = false;
	//! Spec 090 C3's speed-ups, PR 3b: its ATTACH's validate_external_file_cache (-1 none, else 0 / 1), how its files
	//! are opened by every statement that reads it -- unless the call names its own.
	int8_t validate_cache = -1;

	bool WantsSchema(const std::string &schema) const {
		return !wants_schema || wants_schema(schema);
	}
	//! What table `t` of `model` is read as: its copy's description where recovery does not cover it.
	const CatalogTable &DescribedAs(const CatalogTable &t) const {
		auto c = read_as_copied.find(t.object_id);
		return c != read_as_copied.end() ? c->second : t;
	}
	bool WantsObject(const std::string &schema, const std::string &object) const {
		return !objects || (*objects)(schema, object);
	}
};

//! Spec 090 C2a: a log version's log backups in path order, each a backup's files (its paths) and, spec 101, its
//! backup set in them (a .trn that NOINIT appends every log backup to holds them all).
struct LogStep {
	std::vector<std::string> paths;
	uint32_t position = 1;
	//! Spec 090 C5: the record it is read up to, left out (HistoryVersion::stop); zero for the whole log.
	Lsn stop;
};
using LogSteps = std::vector<LogStep>;

//! Spec 101 E12: a backup that supplies `files` to a version (HistoryPart): its files and set, and its differential's.
struct BackupPart {
	std::vector<std::string> paths;
	uint32_t position = 1;
	std::vector<std::string> diff;
	uint32_t diff_position = 1;
	std::vector<uint32_t> files;
	bool brought = false;  // spec 101 E15 (HistoryPart)
};
using BackupParts = std::vector<BackupPart>;

//! A version of a history (task 24b, DQ-48), as AT names one: `unit` "version" (a number) or "timestamp"
//! (the last version finished by it); none when `unit` is empty -- the default version. `key`, set when a
//! query over an attached backup is bound (PinAttachedVersion), names the version AT named then by its
//! backups and files (the catalog's StateKey), and wins: a plan run or deserialized after a refresh reads
//! that version, whatever its number now (owner, 2026-11-19).
//! Spec 097 D2: the call's `strict_layout :=` rides along, how the files it names are to be opened: -1 not given
//! (the ATTACH option, then the setting mssql_backup_strict_layout), else 0 / 1.
struct BackupAt {
	std::string unit;
	Value value;
	std::string key;
	int8_t strict_layout = -1;
	//! Spec 090 C2a: the call's recovery (its recovery := or its ATTACH's): -1 none said, else 0 / 1. A log version is
	//! read under recovery only (BackupHistory::logs_readable).
	int8_t recovery = -1;
	//! Spec 101 D1 / D3: the call's `position :=` and `diff_position :=`, which backup set of its files and of its
	//! differential's (RESTORE's FILE = n, from 1). A history's version carries its backups' own.
	uint32_t position = 1;
	uint32_t diff_position = 1;
	//! Whether the call named them: a file of several sets read with none named WARNs once (the review of #815).
	bool position_given = false;
	bool diff_position_given = false;
	//! Spec 090 C3's speed-ups, PR 3b: the call's `validate_external_file_cache :=` (-1 not given, else 0 / 1): how its
	//! files are opened (FileValidationScope); unset on an attached name, its ATTACH's option.
	int8_t validate_cache = -1;
	bool IsSet() const {
		return !unit.empty();
	}
	//! The same version named: a bind data's Equals (two scans of two versions are never one, whatever
	//! DuckDB's plan dedup sees).
	bool Same(const BackupAt &other) const {
		return unit == other.unit && (!IsSet() || value == other.value) && key == other.key &&
			   strict_layout == other.strict_layout && recovery == other.recovery && position == other.position &&
			   diff_position == other.diff_position && validate_cache == other.validate_cache;
	}
};

//! Spec 097 D2: whether the files a call opens are read under DQ-41's strict layout -- the call's
//! `strict_layout :=` when given, else the setting mssql_backup_strict_layout (default false: resync, D1). An
//! attached backup's is its ATTACH's (OpenAttachedBackup).
bool StrictLayoutOf(ClientContext &context, const BackupAt &at);

//! The version `at` names in `history` (the latest when none). A BinderException naming `what` when
//! there is none: a number out of range, a time before the first version finished, another unit.
uint64_t ResolveVersion(const BackupHistory &history, optional_ptr<ClientContext> context, const BackupAt &at,
						const std::string &what);

//! Spec 090 C5: the state `at` names in `history`: ResolveVersion's version, but for a TIMESTAMP under recovery (a
//! history whose log versions are read) the state at that time -- RESTORE's STOPAT, PointAt --, its log backups
//! searched for it through files opened now under `strict_layout`. A state that is not the time's own is said by a
//! WARNING.
//! `inexact`: set when the files do not reach the time (the WARNING).
HistoryVersion ResolveState(ClientContext &context, const BackupHistory &history, const BackupAt &at,
							const std::string &what, bool strict_layout, bool *inexact = nullptr);
//! The log backups of `version` in path order, its last to its stop.
LogSteps LogStepsOf(const BackupHistory &history, const HistoryVersion &version);
//! The backups that supply files to `version` (HistoryVersion::parts).
BackupParts PartsOf(const HistoryVersion &version);

//! `opened`, the backup of `version` opened after the history was read, is the history's: the same
//! files (path, size, version tag) and backup sets. An InvalidInputException naming the file and the
//! catalog `name` otherwise.
//! `attached`: `name` is an attached catalog (refresh or ATTACH again), else a set of files read now.
void CheckVersionFiles(const OpenedBackup &opened, const BackupHistory &history, const HistoryVersion &version,
					   const std::string &name, bool attached);

//! The file functions' `version :=` (ANY: a whole number, checked by ResolveVersion) / `as_of :=` (an attached backup's
//! or a set of files' version), and `strict_layout :=` (spec 097 D2).
BackupAt BackupAtOf(const named_argument_map_t &named, const char *function);
//! Those keyword parameters, on a function's signature.
void AddVersionParameters(TableFunction &function);
//! `strict_layout :=` alone (spec 097 D2), for a function that opens files but takes no version.
void AddLayoutParameter(TableFunction &function);

//! The backup attached as `name` (a catalog of TYPE mssql_backup), or none: its version `at` names (by its
//! key when pinned), its default version when none. [the catalog layer]
std::shared_ptr<const AttachedBackup> FindAttachedBackup(ClientContext &context, const std::string &name,
														 const BackupAt &at = BackupAt());
//! The `fuzzy` ATTACH option of the backup attached as `name` ("" when none, or `name` is no such
//! catalog): what a file function named by it does with a table that is not consistent, after its own
//! fuzzy := and before the setting (review of #591). [the catalog layer]
std::string AttachedFuzzy(ClientContext &context, const std::string &name);
//! Spec 090: the `recovery` ATTACH option of the backup attached as `name` (false when none, or `name` is no such
//! catalog): a scan named by it reads in restore mode unless its own recovery := says. [the catalog layer]
bool AttachedRecovery(ClientContext &context, const std::string &name);
//! Spec 097 D2: when `name` is an attached backup, its layout -- `strict` (its every version opened under the chain
//! walk) and `given` (its ATTACH named strict_layout; else it took the setting at the ATTACH) -- and true; false when
//! it is none. Asks the catalog alone, by the name the call wrote: no version is opened. [the catalog layer]
bool AttachedLayout(ClientContext &context, const std::string &name, bool &strict, bool &given);
//! Spec 090 C3's speed-ups, PR 3b: the validate_external_file_cache of the backup attached as `name` (-1 none, or no
//! such backup). [the catalog layer]
int8_t AttachedValidateCache(ClientContext &context, const std::string &name);
//! The key a version of an attached backup's history is pinned by (BackupAt::key): its backups and their
//! files. A caller that resolved numbers in one `history` (the catalog's versions it read) opens them by
//! these keys, so a refresh between two opens cannot renumber one of them (review of #580's merge).
//! [the catalog layer]
std::string AttachedStateKey(const BackupHistory &history, uint64_t number);
//! At a file function's bind: when `name` is an attached backup, `at`'s version (its default when none)
//! pinned by its key, so the plan reads it whatever a refresh renumbers before it runs. [the catalog layer]
void PinAttachedVersion(ClientContext &context, const std::string &name, BackupAt &at);

//! The backup on `paths` opened for an ATTACH as `name`: OpenBackup's shared stages (the ObjectCache's
//! entry when there is one, never another attached backup's name) and the model of the tables and views
//! `wants_object` keeps, built now. FormatError naming the backup when it cannot be read. `recovery` (spec 090 PR 2,
//! the ATTACH's option): the model is the final catalog's (OpenedBackup::Recovered, read now), the tables a
//! RESTORE has at LastLSN.
//! Spec 090 C2a: `logs`, a log version's log backups in path order (each a backup's files), each over the version
//! before it; such a version is read under `recovery` only, and a recovery that fails fails its open, by name.
std::shared_ptr<AttachedBackup> OpenAttachedBackup(
	ClientContext &context, const std::string &name, const std::vector<std::string> &paths,
	std::function<bool(const std::string &schema)> wants_schema,
	std::function<bool(const std::string &schema, const std::string &object)> wants_object,
	const std::vector<std::string> &diff = std::vector<std::string>(), bool strict_layout = false,
	bool layout_given = false, bool recovery = false, bool sweep = false, uint32_t position = 1,
	uint32_t diff_position = 1, const LogSteps &logs = LogSteps(), int8_t validate_cache = -1,
	const BackupParts &parts = BackupParts());
//! Spec 097 task 6: the setting mssql_backup_sweep.
bool SweepSetting(ClientContext &context);

//! The backup on `paths` (paths or globs: the families of one media set): its files opened for this
//! statement and its headers taken from the DuckDB instance's ObjectCache when `mssql_backup_cache`
//! is on and a backup of exactly these files -- path, size, version tag -- is there, else read now
//! (OpenBackupHeaders' checks) and put there. A file that changed is a new key: never trusted. One
//! path that names an attached backup (FindAttachedBackup) is that backup, its files opened again for
//! the statement and refused by name when one changed since the ATTACH.
//! `diff` (task 24, D12): a differential to lay over the full on `paths` -- the families of one
//! differential backup; its chain checked first (CheckDifferentialBase). Its ObjectCache entry holds
//! the full's, keyed by both backups' files.
//! `at` (task 24b): a version of the attached backup's history, or of the files' (ReadBackupHistory over
//! `paths`, the version's full and differential then opened as above); not beside `diff`.
OpenedForStatement OpenBackup(ClientContext &context, const std::vector<std::string> &paths,
							  const std::vector<std::string> &diff = std::vector<std::string>(),
							  const BackupAt &at = BackupAt());

//! D12's chain: `diff` is a differential whose base is `full`'s backup set, of the same database, and
//! `full` a full backup. A FormatError naming both files otherwise.
//! Spec 101 E13: a differential whose files have different bases, over `full` and the others, its `parts`.
void CheckDifferentialBase(const OpenedHeaders &full, const OpenedHeaders &diff,
						   const std::vector<OpenedBackup::Part> &parts = std::vector<OpenedBackup::Part>());

//! Stages 1-4 of an opened backup for one statement: the shared stages (OpenBackup, EnsureTables)
//! and the catalog model, the statement's own (its scope is the statement's), or an attached backup's.
struct OpenedCatalog {
	OpenedForStatement opened;
	//! The shared stages' (owned by `opened.backup`).
	const OpenedHeaders *headers = nullptr;
	const OpenedPages *pages = nullptr;
	const BootstrapTables *tables = nullptr;
	std::shared_ptr<const CatalogModel> model;
	//! The opened backup's (owned by `opened.backup`).
	UnitPageCache *unit_pages = nullptr;
	//! An attached backup's (OpenAttachedCatalog; `model` is then its copy's model): its final model under its
	//! ATTACH's recovery, and its filters, which RecoverCatalog keeps (spec 090 PR 2).
	std::shared_ptr<const CatalogModel> attached_final;
	std::function<bool(const std::string &schema)> wants_schema;
	std::shared_ptr<const std::function<bool(const std::string &schema, const std::string &object)>> objects;
	//! Under recovery (RecoverCatalog): why rows of aborted transactions may be in the recovered state
	//! (PageStore::Unresolved of its stage: a log backup's list not known, the version store not recovered); empty when
	//! none may.
	std::string recovered_unresolved;
	//! The policy the open said its own under (the call's `fuzzy`, else the ATTACH's; "": the setting's).
	std::string fuzzy;
	//! Whether `model` leaves objects out by an attached backup's filters (its schema and table filters and
	//! exclusions: both set, or neither), whatever the statement's scope (review of #840).
	bool FilteredByAttach() const {
		return objects != nullptr || static_cast<bool>(wants_schema);
	}
	const CatalogModel &Model() const {
		return *model;
	}
	const FileBinding &Binding() const {
		return opened.binding;
	}
};

//! The catalog of the full backup on `paths`: OpenBackup, EnsureTables and BuildCatalogModel, read
//! through the statement's files. FormatError naming the backup otherwise.
//! `with_model` false stops after the bootstrap tables (the model left empty): what a reader of the
//! base tables needs. `scope`: the tables and views the model is built for (task 16e). An attached
//! backup's is its own model, built at its ATTACH (`with_model` and `scope` do not apply). Spec 090 C3: `logs`, a log
//! version's path after its full and differential, from a history the caller read (not with `at`'s version), and
//! `parts`, the backups that supply its files (spec 101 E12). `fuzzy`: the call's own policy, under whose 'ignore' the
//! open says nothing of aborted transactions' rows ("": the ATTACH's, else the setting's).
std::unique_ptr<OpenedCatalog> OpenBackupCatalog(ClientContext &context, const std::vector<std::string> &paths,
												 bool with_model = true, const CatalogScope &scope = CatalogScope(),
												 const std::vector<std::string> &diff = std::vector<std::string>(),
												 const BackupAt &at = BackupAt(), const LogSteps &logs = LogSteps(),
												 const std::string &fuzzy = std::string(),
												 const BackupParts &parts = BackupParts());
//! A WARNING that rows of aborted transactions may be read, with why, unless `catalog.fuzzy` is 'ignore'; none for an
//! empty `why`.
void SayUnresolvedRows(ClientContext &context, const OpenedCatalog &catalog, const std::string &why);
//! The catalog of `attached` for one statement: its files opened again and checked, its model. `fuzzy` as above.
//! Spec 090 C3's speed-ups, PR 3b: its files validated as `call_validate` says (a call's validate_external_file_cache
//! :=), else as its ATTACH said.
std::unique_ptr<OpenedCatalog> OpenAttachedCatalog(ClientContext &context, const AttachedBackup &attached,
												   int8_t call_validate = -1, const std::string &fuzzy = std::string());
//! Spec 097 D2: an attached backup -- `name` as the call names it -- whose layout is `strict` (`given`: its ATTACH
//! named strict_layout, else it took the setting then), read by a call `at`: a call's strict_layout := asking for the
//! other layout is refused by name; with none asked, a backup whose ATTACH took the setting's false is refused by name
//! while the setting is true now (review of PR 1: the unsafe direction is never silent). One attached strict reads on,
//! as does one whose ATTACH said false (the ATTACH's option wins over the setting, D2), and a call's own
//! strict_layout := false reads it. Also asked by the catalog before it opens a version (its Opener).
void RequireLayout(ClientContext &context, const std::string &name, bool strict, bool given, const BackupAt &at);
//! RequireLayout of `attached` by its own layout -- never looked up again by name, which a rename, a DETACH or an
//! ATTACH OR REPLACE since may have given to another catalog or to none (review of the PR 1 fixes).
void RequireAttachedLayout(ClientContext &context, const AttachedBackup &attached, const std::string &name,
						   const BackupAt &at);
//! Spec 097 D2 (review of PR 1): `at`'s strict_layout resolved now -- the setting's value when the call gave none --
//! for files a plan serializes, so a plan deserialized elsewhere reads them as it was bound (fail-safe). Left unset
//! for an attached name, whose layout is its ATTACH's.
void ResolveLayout(ClientContext &context, const vector<std::string> &paths, BackupAt &at);
//! `model` less the objects `objects` leaves out and the schemas `wants_schema` does (an ATTACH's filters; either may
//! be empty: none).
void FilterModel(CatalogModel &model,
				 const std::shared_ptr<const std::function<bool(const std::string &, const std::string &)>> &objects,
				 const std::function<bool(const std::string &)> &wants_schema);
//! The model of every object of `catalog` (opened for the statement), whatever an ATTACH's filters keep:
//! what a rowset's owner is found in (review of #580). `what` names the backup in a FormatError.
std::shared_ptr<const CatalogModel> WholeModel(const OpenedCatalog &catalog, const std::string &what);

//! The headers of the backup whose files `files` opened, read through them: backup set `position` of each file
//! (spec 101: NOINIT appends sets), the same backup set GUID in every family, and for plain families
//! every FamilySequenceNumber of the media set's FamilyCount present once (E2 R9: a missing one is
//! named); a compressed family's media fields come from its container's header (ReadContainerTape).
//! An encrypted backup is refused (spec 087). Keeps no reference to `files`.
std::unique_ptr<OpenedHeaders> ReadBackupHeaders(const StatementFiles &files, uint32_t position = 1);
//! `files`' binding to `headers` (each of the backup's files to the statement file of its path).
FileBinding BindingFor(const OpenedHeaders &headers, const StatementFiles &files);

//! The history of the backups on `paths` (task 24b, DQ-48): each file's header read, and nothing else --
//! no page, no index -- ordered into versions (BuildHistory).
//! `previous` (a refresh): a file it read, at the same path, size and version tag, is taken from it
//! unread, and its database stays the history's.
//! Left out, in `skipped` (spec 090 C1: a folder backups come into and leave): a file that is no backup this
//! reader takes (one still being written, encrypted, appended sets, …), and every encrypted backup no
//! mssql_backup_key secret holds the key of -- unless no full is left: then a MissingBackupKey naming the first
//! such encrypted file, else a FormatError naming the first other. A file removed since the listing is not
//! among the files.
//! A local file is taken from `previous` only when its first backup set is still the one read then: BACKUP ... WITH
//! INIT writes a new one over it without changing its size until the end.
//! `automatic` (spec 090 C6): a check no one asked for, which waits for a local file that is new or changed until it
//! was not modified, or the checks saw it the same (`previous->sighted`), for SETTLED_SECONDS: a copy written out of
//! order can hold a whole head and trailer with a hole between. The sets a changed file still holds are kept.
constexpr int64_t SETTLED_SECONDS = 60;
BackupHistory ReadBackupHistory(ClientContext &context, const std::vector<std::string> &paths,
								const BackupHistory *previous = nullptr, bool automatic = false);
//! Spec 101 (the review of #815): a WARNING, once per query, when the files `headers` holds several backup sets and the
//! call named no `parameter` (position / diff_position): RESTORE's default, the first, is read, and nothing else says
//! the file holds more. `reader` names the call.
void WarnUnnamedBackupSet(ClientContext &context, const OpenedHeaders &headers, bool given, const char *parameter,
						  const std::string &reader);
//! One WARNING per file `history` left out (`skipped`: a log backup no base reaches, an orphan differential, a
//! copy, a backup of another database, a file not read as a backup, an encrypted file with no key), as `reader`
//! names the history: every reader of one logs them (review of #670), each message once in a query.
//! `previous` (an automatic check's): what it left out for the same reason was said then.
void LogHistorySkipped(ClientContext &context, const std::string &reader, const BackupHistory &history,
					   const BackupHistory *previous = nullptr);

//! Spec 089 PR 3: every backup set of one file, as the file is now (nothing of it from a cache unasked).
struct FileSets {
	std::string path;
	std::vector<BackupSetHeader> sets;
	//! Why not every set of it was read: no backup, no key, cut short; empty when all were.
	std::string unread;
};
//! The sets of each of `paths`, a batch of files at a time. A file that is gone is left out.
std::vector<FileSets> ReadFileSets(ClientContext &context, const std::vector<std::string> &paths);

//! A backup opened for one call (the tests, and nothing cached): ReadBackupHeaders over files opened
//! from `paths`, which the headers keep (own_files) and read through on any thread.
std::unique_ptr<OpenedHeaders> OpenBackupHeaders(ClientContext &context, const std::vector<std::string> &paths,
												 uint32_t position = 1);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
