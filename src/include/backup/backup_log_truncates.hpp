//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_log_truncates.hpp
//
// Spec 089 PR 1c (review of #823): the TRUNCATEs the logs between two states hold. A TRUNCATE whose reload takes back
// the first page it freed leaves its allocation units as they were but for the first IAM page, which a shrink moves too
// (Truncated, backup_schema_changes): the units cannot tell it, the log can. DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_log_tail.hpp"
#include "backup/backup_lsn.hpp"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

struct CatalogTable;

//! What one backup's log -- a log backup's whole log, a data backup's tail -- says of TRUNCATEs. Measured with fn_dblog
//! on 2017, 2019, 2022 and 2025: a TRUNCATE logs, in one transaction, a HOBT_DDL ALTER_HOBT for each rowset it empties
//! and a SET_BITS in an IAM context clearing the bits of the extents it frees of the rowset's units (TRUNCATE ... WITH
//! (PARTITIONS) too, and one inside an explicit transaction, named user_transaction where the others are named TRUNCATE
//! TABLE), and modifies the rowset's rows of sys.sysrowsets and sys.sysallocunits; an ALTER COLUMN logs the first
//! alone, a DELETE that frees extents the second alone, and a REBUILD, a DROP TABLE or a partition MERGE both -- but
//! deletes the rowset's rows of sys.sysrowsets and sys.sysallocunits in the same transaction (measured on the moves
//! fixture's log, 2025), which a TRUNCATE never does. So a rowset whose catalog rows its transaction deletes is no
//! TRUNCATE here, the transaction's other rowsets still may be (second review of #823: a REBUILD in an ETL transaction
//! hid a TRUNCATE of another table); a deletion whose row is not read leaves the whole transaction to the units
//! (Truncated). A TRUNCATE rolled back to a savepoint sets the freed extents' bits again in compensation records: a
//! unit whose last word in the transaction is such a record is none, one freed again after it (a second TRUNCATE) is --
//! by unit, not by extent: a DELETE's free of the same unit rolled back after a TRUNCATE hides the TRUNCATE. One
//! transaction that alters a rowset (an ALTER COLUMN) and frees its extents (a DELETE) reads as its TRUNCATE: the
//! rowset read whole, the feed still exact, its rows deleted for a truncate and inserted again. A TRUNCATE past 128
//! extents gives the rowset new units and frees the old ones by a deferred drop, in transactions of their own: its own
//! frees no extent (measured on the moves fixture's log, 2025), so it is none here, and the units replaced say it
//! (Truncated).
struct BackupTruncates {
	//! A transaction's evidence: the rowsets it altered (SysRowset::rowset_id's form: index << 48 | object << 16 |
	//! partition), the units whose extents it freed (SysAllocUnit::auid's form) and those a compensation record (a
	//! savepoint's) set again since -- each unit in one of the two, by its last record here --, the rowsets whose rows
	//! of sys.sysrowsets or sys.sysallocunits it deleted and the units whose rows of sys.sysallocunits it deleted (a
	//! REBUILD frees the units it drops, a TRUNCATE ones it keeps), whether this log holds its BEGIN (`begin`, its
	//! LSN), and how it ended here (`end` zero: not in this log).
	struct Transaction {
		std::vector<uint64_t> rowsets;
		std::vector<uint64_t> units;
		std::vector<uint64_t> undone;
		std::vector<uint64_t> dropped;
		std::vector<uint64_t> dropped_units;
		//! Units whose first word here is an allocation (spec 089 PR 1d: a clustered columnstore's ADD COLUMN alters
		//! its rowset, then allocates and frees its LOB unit's extents -- measured on the moves fixture's log, 2025 --,
		//! where a TRUNCATE frees first): their frees, in `units` too, are none -- unless a part of the transaction an
		//! earlier log holds spoke of the unit first (Merge decides by the first word over the parts).
		std::vector<uint64_t> allocated;
		bool drops = false;	 // it deletes a row of sys.sysrowsets or sys.sysallocunits not read here
		bool begun = false;
		bool committed = false;
		Lsn begin;
		Lsn end;
	};
	//! Kept: a transaction this log began and committed with both kinds of evidence; one it began that is open at its
	//! LastLSN (a later log ends it), evidence or none; and one it did not begin (its first records in an earlier log),
	//! with what it holds here and how it ended, if it did. By transaction id: one across a database's logs.
	std::unordered_map<uint64_t, Transaction> transactions;
	//! The transactions this log holds whole -- begun and ended here -- that are no TRUNCATE and hold some evidence:
	//! their verdict stands, whatever part of them another log holds (second review of #823: a data backup's tail over
	//! a log backup).
	std::vector<uint64_t> refused;
	//! The records it read: [first, last) in LSN order, zero for no bound (FirstLSN or the first record read, whichever
	//! is lower; LastLSN). A transaction put together from several logs counts only where they leave no gap between its
	//! BEGIN and its end (LoggedTruncates::Merge).
	Lsn first, last;
	//! The deletions of rows of sys.sysrowsets and sys.sysallocunits it met, and those whose row it could not read (a
	//! transaction of such is left to the units whole): what the tests check the row's reading by.
	uint64_t catalog_deletions = 0;
	uint64_t catalog_deletions_unread = 0;

	size_t MemoryBytes() const;
};

//! One backup's records, in log order, into BackupTruncates. It holds only the transactions open at the record read
//! that began in this log (their ids) or hold evidence, and what it keeps: bounded by the transactions open at once,
//! not by the log's size.
class TruncateScanner {
public:
	//! `last`: the backup's LastLSN; a record at or past it is not the backup's (HEADERONLY: the next record after).
	//! `first`: its FirstLSN, where its records start (zero: the first record read).
	explicit TruncateScanner(const Lsn &last) : last_(last) {}
	TruncateScanner(const Lsn &first, const Lsn &last) : first_(first), last_(last) {}

	void Add(const LogRecord &r);
	BackupTruncates Finish();
	//! What it holds now, roughly, in bytes (its reservation).
	uint64_t Bytes() const {
		return bytes_;
	}

private:
	void End(uint64_t transaction, const LogRecord &r);
	void AddId(std::vector<uint64_t> &ids, uint64_t id);
	void RemoveId(std::vector<uint64_t> &ids, uint64_t id);

	Lsn first_;
	Lsn last_;
	bool read_ = false;						   // a record read: first_read_ holds its LSN
	Lsn first_read_;						   // the first record's
	std::unordered_map<uint64_t, Lsn> begun_;  // open, their BEGIN read (its LSN)
	//! An open transaction's evidence, and each unit's state in it: its first word an allocation (FIRST_ALLOCATED),
	//! in `units` (IN_UNITS) or in `undone` (IN_UNDONE) -- one lookup a record, not a search of its lists (a bulk load
	//! allocates extents by the million, of thousands of partitions' units).
	struct Open {
		BackupTruncates::Transaction evidence;
		std::unordered_map<uint64_t, uint8_t> words;
	};
	static constexpr uint8_t FIRST_ALLOCATED = 1;
	static constexpr uint8_t IN_UNITS = 2;
	static constexpr uint8_t IN_UNDONE = 4;
	static constexpr uint64_t WORD_BYTES = 32;	   // a `words` entry, roughly
	std::unordered_map<uint64_t, Open> evidence_;  // open, with evidence
	BackupTruncates out_;
	uint64_t bytes_ = 0;
};

//! The TRUNCATEs the logs between two states hold (Merge): each the rowsets it altered and the units it freed extents
//! of, committed after the older state's LastLSN and by the newer state's.
struct LoggedTruncates {
	struct Truncate {
		std::vector<uint64_t> rowsets;
		std::vector<uint64_t> units;
	};
	std::vector<Truncate> truncates;

	//! A transaction's evidence put together across `logs`, in the order their LastLSNs come (a transaction may span
	//! two log backups; a unit's last word is the latest log's that holds one), kept when one of them holds its BEGIN
	//! and the logs' records reach from it to its end with no gap (the whole of it read: a part alone may lack the
	//! deletion or the rollback that makes it no TRUNCATE), no log that holds it whole refused it, it committed in
	//! [`after`, `upto`) -- a LastLSN is the record after its state's -- and it holds both kinds -- a rowset it altered
	//! and a unit whose extents it freed -- that it did not drop, the unit's extents no compensation gave back.
	static LoggedTruncates Merge(const std::vector<const BackupTruncates *> &logs, const Lsn &after, const Lsn &upto);
	//! Whether one of them altered `rowset` and freed extents of one of its units in `table` (either state's). Merge
	//! keeps candidates: a REBUILD frees extents of the units it builds too (measured on the moves fixture's log), but
	//! its rowsets are new ones, and WholeRowsetsOf asks only of a rowset both states have or one gone since.
	bool Emptied(uint64_t rowset, const CatalogTable &table) const;
	bool Empty() const {
		return truncates.empty();
	}
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
