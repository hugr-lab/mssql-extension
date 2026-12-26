//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// mssql_counted_bytes.hpp
//
// Spec 102 D6: memory the extension's own long-lived objects keep, counted within DuckDB's memory_limit (tag EXTENSION)
// while the object lives. Not every allocation: an object's owner says what it keeps, once, and the count goes with it.
//
// A copy counts nothing until it is told to: it is another object's memory, usually a statement's short-lived one.
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/typedefs.hpp"

namespace duckdb {

struct LogicalType;

namespace mssql {

//! Whose memory is counted, and within what: the catalogs' shared cache (MetadataPool) or one transaction's metadata
//! (TransactionMemory).
class MemoryAccount {
public:
	virtual ~MemoryAccount() = default;
	//! Reserves `bytes`, or throws an OutOfMemoryException that says what to do, nothing taken.
	virtual void Take(idx_t bytes) = 0;
	virtual void Give(idx_t bytes) = 0;
};

class CountedBytes {
public:
	CountedBytes() = default;
	CountedBytes(const CountedBytes &) {}
	CountedBytes(CountedBytes &&other) noexcept;
	CountedBytes &operator=(const CountedBytes &other);
	CountedBytes &operator=(CountedBytes &&other) noexcept;
	~CountedBytes();

	//! `bytes` counted in `account` in place of what this counted before. When refused, what it held stays.
	void Count(const shared_ptr<MemoryAccount> &account, idx_t bytes);
	idx_t Bytes() const {
		return bytes_;
	}

private:
	void Release();

	shared_ptr<MemoryAccount> account_;
	idx_t bytes_ = 0;
};

//! What a string keeps on the heap: nothing for one short enough to be held in the object itself.
idx_t HeapBytes(const std::string &value);
//! What a type of its own keeps: its alias and modifiers (MSSQL_VARCHAR(n)); 0 for a plain one.
idx_t HeapBytes(const LogicalType &type);

}  // namespace mssql
}  // namespace duckdb
