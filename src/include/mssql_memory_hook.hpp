//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// mssql_memory_hook.hpp
//
// Spec 099 D1: a buffer the extension allocates itself -- the token parser's, a column's staging -- tells its owner
// before it grows and after it shrinks, so the bytes are reserved against DuckDB's memory_limit before they are
// allocated (mssql::ReservedBytes). DuckDB-free: the TDS layer includes it, and only the owner knows DuckDB.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>

namespace duckdb {
namespace mssql {

class MemoryHook {
public:
	virtual ~MemoryHook() = default;
	//! `bytes` more are about to be allocated. Throws to refuse them (DuckDB's out of memory): the buffer is then left
	//! as it was.
	virtual void Grow(size_t bytes) = 0;
	//! `bytes` were given back. Never throws.
	virtual void Shrink(size_t bytes) = 0;
};

}  // namespace mssql
}  // namespace duckdb
