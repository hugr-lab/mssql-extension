//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_aborted.cpp
//
// The aborted transactions of a log (backup/backup_aborted.hpp).
//===----------------------------------------------------------------------===//

#include "backup/backup_aborted.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

uint32_t U32(const uint8_t *p) {
	return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
		   (static_cast<uint32_t>(p[3]) << 24);
}
//! A transaction id: its low six bytes, u32 low then u16 high, as a log record's header has them.
uint64_t TransactionId(const uint8_t *p) {
	return static_cast<uint64_t>(U32(p)) | (static_cast<uint64_t>(p[4] | (p[5] << 8)) << 32);
}

//! A checkpoint list's entry, and where a nested one has its first and last id.
constexpr size_t LIST_ENTRY = 80;
constexpr size_t LIST_NESTED = 32;

}  // namespace

void AbortedTransactions::Take(const LogRecord &record) {
	if (record.op == log_op::ABORT_XACT && record.context == log_context::ABORTED) {
		undone_.Add(record.transaction);
		forgotten_.erase(record.transaction);
		return;
	}
	if (record.op == log_op::FORGET_XACT) {
		if (record.context == log_context::ABORTED_CLEANED) {
			forgotten_.insert(record.transaction);
		}
		return;
	}
	if (record.op == log_op::ABORT_NESTED) {
		if (record.fixed_length < 32 || record.length < 32 || U32(record.bytes + 24) > U32(record.bytes + 28)) {
			doubt_ = "a rollback to a savepoint logged in a form not met";
			return;
		}
		undone_.AddNested(record.transaction, U32(record.bytes + 24), U32(record.bytes + 28));
		forgotten_.erase(record.transaction);  // undone again since (not met: one is forgotten after its end)
		return;
	}
	const bool nested = record.context == log_context::ABORTED_NESTED;
	if (record.op != log_op::XACT_CKPT || (!nested && record.context != log_context::ABORTED)) {
		return;
	}
	std::vector<LogElement> lists;
	try {
		lists = RowLogElements(record, "the log's list of aborted transactions");
	} catch (const FormatError &e) {
		doubt_ = e.what();
		return;
	}
	if (lists.empty()) {
		doubt_ = "a list of aborted transactions with no contents";	 // one that names none has an element of no bytes
		return;
	}
	for (auto &list : lists) {
		if (list.length % LIST_ENTRY) {
			doubt_ = "a list of aborted transactions of " + std::to_string(list.length) + " bytes";
			return;
		}
		for (size_t at = 0; at < list.length; at += LIST_ENTRY) {
			const uint8_t *entry = list.data + at;
			const uint64_t transaction = TransactionId(entry);
			if (!nested) {
				undone_.Add(transaction);
				continue;
			}
			const uint32_t first = U32(entry + LIST_NESTED), last = U32(entry + LIST_NESTED + 4);
			if (first > last) {
				doubt_ = "a list of rollbacks to savepoints in a form not met";
				return;
			}
			undone_.AddNested(transaction, first, last);
		}
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
