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
//! deletes rows of sys.sysrowsets and sys.sysallocunits in the same transaction (the rowset it drops; measured on the
//! moves fixture's log, 2025), which a TRUNCATE never does. So a transaction that deletes such rows is no TRUNCATE
//! here: a TRUNCATE in one transaction with a REBUILD or a DROP is left to the units (Truncated). A TRUNCATE rolled
//! back to a savepoint sets the freed extents' bits again in compensation records: those units are none. One
//! transaction that alters a rowset (an ALTER COLUMN) and frees its extents (a DELETE) reads as its TRUNCATE: the
//! rowset read whole, the feed still exact, its rows deleted for a truncate and inserted again.
struct BackupTruncates {
	//! A transaction's evidence: the rowsets it altered (SysRowset::rowset_id's form: index << 48 | object << 16 |
	//! partition), the units whose extents it freed (SysAllocUnit::auid's form), whether this log holds its BEGIN, and
	//! how it ended here (`end` zero: not in this log).
	struct Transaction {
		std::vector<uint64_t> rowsets;
		std::vector<uint64_t> units;
		std::vector<uint64_t> undone;  // units whose freed extents a compensation record (a savepoint's) set again
		bool drops = false;			   // it deletes a row of sys.sysrowsets or sys.sysallocunits
		bool begun = false;
		bool committed = false;
		Lsn end;
	};
	//! Kept: a transaction this log began and committed with both kinds of evidence; one it began with evidence that is
	//! open at its LastLSN (a later log ends it); and one it did not begin (its first records in an earlier log), with
	//! what it holds here and how it ended, if it did. By transaction id: one across a database's logs.
	std::unordered_map<uint64_t, Transaction> transactions;

	size_t MemoryBytes() const;
};

//! One backup's records, in log order, into BackupTruncates. It holds only the transactions open at the record read
//! that began in this log (their ids) or hold evidence, and what it keeps: bounded by the transactions open at once,
//! not by the log's size.
class TruncateScanner {
public:
	//! `last`: the backup's LastLSN; a record at or past it is not the backup's (HEADERONLY: the next record after).
	explicit TruncateScanner(const Lsn &last) : last_(last) {}

	void Add(const LogRecord &r);
	BackupTruncates Finish();
	//! What it holds now, roughly, in bytes (its reservation).
	uint64_t Bytes() const {
		return bytes_;
	}

private:
	void End(uint64_t transaction, const LogRecord &r);
	void AddId(std::vector<uint64_t> &ids, uint64_t id);

	Lsn last_;
	std::unordered_set<uint64_t> begun_;								   // open, their BEGIN read
	std::unordered_map<uint64_t, BackupTruncates::Transaction> evidence_;  // open, with evidence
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

	//! A transaction's evidence put together across `logs` (a transaction may span two log backups), kept when one of
	//! them holds its BEGIN (the whole of it read: a part alone may lack the deletion that makes it no TRUNCATE), it
	//! committed in [`after`, `upto`) -- a LastLSN is the record after its state's -- and it holds both kinds for a
	//! unit no compensation gave back.
	static LoggedTruncates Merge(const std::vector<const BackupTruncates *> &logs, const Lsn &after, const Lsn &upto);
	//! Whether one of them altered `rowset` and freed extents of one of its units in `table` (either state's).
	bool Emptied(uint64_t rowset, const CatalogTable &table) const;
	bool Empty() const {
		return truncates.empty();
	}
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
