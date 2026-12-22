//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_partitions.hpp
//
// Spec 089 D12 (mssql-ducklake 022 D5): the partitioning proposed for a lake table from its source's partition
// function -- the transforms under which every inner partition (one between two boundaries) holds one value, the finest
// first. The rule was measured on E7's 19 tables (spec 085, E7-partitioning.md §3). DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! How a partition function's boundaries are counted: the unit of `PartitionBoundaries::values`.
enum class BoundaryUnit {
	NONE,		   // a type no transform is proposed for
	INTEGER,	   // the value itself (tinyint ... bigint)
	DAY,		   // days since 1970-01-01 (date)
	MICROSECOND,   // since 1970-01-01, a datetimeoffset's its UTC instant
	HUNDRED_NANOS  // since 1970-01-01 (datetime2(7), a TIMESTAMP_NS in the listing whatever datetime2_7_as)
};

struct PartitionBoundaries {
	BoundaryUnit unit = BoundaryUnit::NONE;
	//! The parameter type's own step, in units: a RANGE LEFT partition starts one past its lower boundary, a RANGE
	//! RIGHT one ends one before its upper. 0: datetime's, a 1/300 s, its boundaries as they are read (truncated to the
	//! microsecond).
	int64_t tick = 1;
	bool range_right = false;
	//! In the function's order, a leading NULL left out (the lowest value: the partition above it is unbounded below).
	std::vector<int64_t> values;
};

//! The unit and tick of a partition function's parameter type (its sql_type).
void BoundaryUnitOf(const std::string &parameter_type, PartitionBoundaries &boundaries);

//! The transforms that keep each inner partition in one value, finest first: "" (the column itself, integers only),
//! epoch_day, epoch_month, epoch_year. None with no inner partition, and where none fits (boundaries off the periods).
std::vector<std::string> PartitionTransforms(const PartitionBoundaries &boundaries);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
