//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// mssql_host_allocator.hpp
//
// Spec 102 D1: one allocator in the process. A loadable extension carries its own copy of DuckDB, and with it its own
// default Allocator -- on Linux a second jemalloc, whose freed pages DuckDB neither counts nor returns to the system.
// DuckDB's own is DBConfig::default_allocator (as duckdb-acl's OneAllocator takes it).
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/main/config.hpp"

namespace duckdb {
namespace mssql {

//! What this copy of DuckDB's code allocates by default (Allocator::DefaultAllocator: vectors, chunks) comes from
//! `config`'s allocator from here on. Once a process, the first instance's: called by the loadable's entry point alone.
//! DuckDB never unloads an extension. A host library unloaded and loaded again beside it (a driver manager's
//! duckdb_odbc) is not served: the allocator taken is the first one's.
void UseHostAllocator(DBConfig &config);

}  // namespace mssql
}  // namespace duckdb
