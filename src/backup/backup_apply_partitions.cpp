//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup_apply_partitions.cpp
//
// Spec 089 D12: the partitions proposed for a lake table (backup_apply_partitions.hpp).
//===----------------------------------------------------------------------===//

#include "backup/backup_apply_partitions.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

constexpr int64_t MICROS_PER_DAY = 86400000000LL;

int64_t FloorDiv(int64_t a, int64_t b) {
	return a / b - (a % b < 0 ? 1 : 0);
}

//! Months since January of year 0 of the day `days` after 1970-01-01 (the proleptic Gregorian calendar).
int64_t MonthOfDay(int64_t days) {
	const int64_t z = days + 719468;  // from 0000-03-01, so a leap day ends its year
	const int64_t era = FloorDiv(z, 146097);
	const int64_t day_of_era = z - era * 146097;
	const int64_t year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
	const int64_t day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
	const int64_t month = (5 * day_of_year + 2) / 153;	// from March
	return (year_of_era + era * 400) * 12 + month + 2;
}

//! datetime's 1/300 s ticks: the one `micros`, a tick truncated to the microsecond, was read from, and back.
int64_t DatetimeTick(int64_t micros) {
	return FloorDiv(micros * 3 + 9999, 10000);
}

int64_t DatetimeMicros(int64_t tick) {
	return FloorDiv(tick * 10000, 3);
}

int64_t DayOf(BoundaryUnit unit, int64_t value) {
	switch (unit) {
	case BoundaryUnit::MICROSECOND:
		return FloorDiv(value, MICROS_PER_DAY);
	case BoundaryUnit::HUNDRED_NANOS:
		return FloorDiv(value, MICROS_PER_DAY * 10);
	default:
		return value;
	}
}

}  // namespace

void BoundaryUnitOf(const std::string &parameter_type, PartitionBoundaries &boundaries) {
	const auto parenthesis = parameter_type.find('(');
	const auto name = parameter_type.substr(0, parenthesis);
	boundaries.unit = BoundaryUnit::NONE;
	boundaries.tick = 1;
	if (name == "tinyint" || name == "smallint" || name == "int" || name == "bigint") {
		boundaries.unit = BoundaryUnit::INTEGER;
	} else if (name == "date") {
		boundaries.unit = BoundaryUnit::DAY;
	} else if (name == "datetime") {
		boundaries.unit = BoundaryUnit::MICROSECOND;
		boundaries.tick = 0;
	} else if (name == "smalldatetime") {
		boundaries.unit = BoundaryUnit::MICROSECOND;
		boundaries.tick = 60000000;
	} else if (name == "datetime2" || name == "datetimeoffset") {
		int scale = 7;	// declared without one
		if (parenthesis != std::string::npos && parenthesis + 1 < parameter_type.size()) {
			const char digit = parameter_type[parenthesis + 1];
			scale = digit >= '0' && digit <= '7' ? digit - '0' : 7;
		}
		boundaries.unit = scale == 7 && name == "datetime2" ? BoundaryUnit::HUNDRED_NANOS : BoundaryUnit::MICROSECOND;
		for (int s = scale; s < 6; s++) {
			boundaries.tick *= 10;
		}
	}
}

std::vector<std::string> PartitionTransforms(const PartitionBoundaries &boundaries) {
	if (boundaries.unit == BoundaryUnit::NONE || boundaries.values.size() < 2) {
		return {};
	}
	bool same_value = true;
	bool same_day = true;
	bool same_month = true;
	bool same_year = true;
	for (size_t i = 1; i < boundaries.values.size(); i++) {
		int64_t low = boundaries.values[i - 1];
		int64_t high = boundaries.values[i];
		if (boundaries.tick == 0) {
			low = DatetimeMicros(DatetimeTick(low) + (boundaries.range_right ? 0 : 1));
			high = DatetimeMicros(DatetimeTick(high) - (boundaries.range_right ? 1 : 0));
		} else {
			low += boundaries.range_right ? 0 : boundaries.tick;
			high -= boundaries.range_right ? boundaries.tick : 0;
		}
		same_value = same_value && low == high;
		if (boundaries.unit == BoundaryUnit::INTEGER) {
			continue;
		}
		const auto low_day = DayOf(boundaries.unit, low);
		const auto high_day = DayOf(boundaries.unit, high);
		const auto low_month = MonthOfDay(low_day);
		const auto high_month = MonthOfDay(high_day);
		same_day = same_day && low_day == high_day;
		same_month = same_month && low_month == high_month;
		same_year = same_year && FloorDiv(low_month, 12) == FloorDiv(high_month, 12);
	}
	std::vector<std::string> transforms;
	if (boundaries.unit == BoundaryUnit::INTEGER) {
		if (same_value) {
			transforms.push_back("");
		}
		return transforms;
	}
	// A date's own value is its epoch_day, which still groups by the day should the column become a timestamp.
	if (same_day) {
		transforms.push_back("epoch_day");
	}
	if (same_month) {
		transforms.push_back("epoch_month");
	}
	if (same_year) {
		transforms.push_back("epoch_year");
	}
	return transforms;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
