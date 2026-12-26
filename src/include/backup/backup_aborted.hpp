//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_aborted.hpp
//
// The transactions a log says were aborted with their rows left on the pages (accelerated database recovery): what
// backup_versions.hpp resolves the rows by. DuckDB-free (D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_log_tail.hpp"
#include "backup/backup_versions.hpp"

#include <cstdint>
#include <string>
#include <unordered_set>

namespace duckdb {
namespace mssql {
namespace backup {

//! The aborted transactions of a log, record by record up to the state's end: the checkpoints' lists (LOP_XACT_CKPT of
//! contexts 0x16, whole, and 0x26, nested), and the log's own records of a rollback left to the version store:
//! LOP_ABORT_XACT in context 0x16 (one undone on the pages has no context) and op 0xF4, a rollback to a savepoint, with
//! its nested ids. A chain's logs are taken one after another by the same object: what an earlier one named stays, for
//! a page copied before the server's cleaner came by.
class AbortedTransactions {
public:
	void Take(const LogRecord &record);
	const UndoneTransactions &Undone() const {
		return undone_;
	}
	//! Those the version cleaner had finished with by the log's end. Undone() still names them, for a page copied
	//! before it came by; a state whose pages are redone to that end forgets them -- a row it left tagged with one is
	//! committed (a transaction rolled back to a savepoint, then committed), its earlier version maybe gone with the
	//! version store's page.
	const std::unordered_set<uint64_t> &Forgotten() const {
		return forgotten_;
	}
	//! Why the lists may not be whole (a record of a layout not met): the state's rows cannot be vouched for, and the
	//! caller says so. Empty when they are.
	const std::string &Doubt() const {
		return doubt_;
	}

private:
	UndoneTransactions undone_;
	std::unordered_set<uint64_t> forgotten_;
	std::string doubt_;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
