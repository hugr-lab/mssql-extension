//===----------------------------------------------------------------------===//
//                         DuckDB
//
// codec/day_ticks.hpp
//
// An instant given as a day count from 1970 and a time of day, in a unit's ticks, as a finite DuckDB timestamp:
// the one check of the datetime2 column read (Datetime2WireToNativeUnit), a sql_variant's datetime2
// (variant_envelope's EncodeInstant) and a backup's sql_variant partition boundary (VariantDatetime2), so a value is
// TIMESTAMP_NS in one exactly when it is in the others. DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <limits>

namespace duckdb {
namespace mssql {
namespace codec {

//! out = days * ticks_per_day + sub_day_ticks when it is a finite timestamp -- inside (-INT64_MAX, INT64_MAX), whose
//! ends are DuckDB's -infinity and infinity -- else false. sub_day_ticks is in [0, ticks_per_day); ticks_per_day > 0.
//!
//! A day before 1970 counts from the next midnight down (#654): its midnight can fall before the unit's first instant
//! where the value does not -- TIMESTAMP_NS's first finite instant is 1677-09-21 00:12:43.145224194, and a check by
//! whole days read all of that day NULL, where the upper edge was cut to the tick.
inline bool DayTicksToFinite(int64_t days, int64_t sub_day_ticks, int64_t ticks_per_day, int64_t &out) {
	const int64_t max = std::numeric_limits<int64_t>::max();
	const int64_t whole_days = days >= 0 ? days : days + 1;
	const int64_t rest = days >= 0 ? sub_day_ticks : sub_day_ticks - ticks_per_day;
	if (whole_days > max / ticks_per_day || whole_days < -(max / ticks_per_day)) {
		return false;
	}
	const int64_t base = whole_days * ticks_per_day;  // within [-max, max]
	if (rest >= 0 ? base > max - 1 - rest : base < -max + 1 - rest) {
		return false;
	}
	out = base + rest;
	return true;
}

}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
