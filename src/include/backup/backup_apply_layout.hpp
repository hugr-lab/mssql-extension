//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_layout.hpp
//
// Spec 089, the lake's own settings: the partitions and sort a lake table has now, read from the lake's metadata. The
// registry holds those the applier gave it; an administrator may have set others since, and theirs are kept. [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_apply_session.hpp"
#include "backup/backup_apply_tables.hpp"

#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! Puts the layout each of `tables` has in the lake into its `sorting` / `partitioning` where it is not the registry's,
//! as one a call gave (`layout_reason`), and the options it has into `lake_options`. The registry's stay for a lake
//! whose metadata database is not found (attached under a name and a path of its own).
void ReadLakeLayouts(ApplySession &session, const std::string &lake, std::vector<RegisteredTable> &tables);

//! Whether two layouts, as `SET SORTED BY` / `SET PARTITIONED BY` take them, are the same: names in any case, ASC the
//! default, a NULL order only where `registered` says one.
bool SameLayout(const std::string &registered, const std::string &lake, bool sorting);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
