// Spec 089 D12: the transforms proposed from a partition function, against E7's table (spec 085,
// research/experiments/E7-partitioning.md §3): the finest of identity / epoch_day / epoch_month / epoch_year that keeps
// every inner partition in one value, then the coarser ones that do too.

#include <iostream>
#include <string>
#include <vector>

#include "backup/backup_apply_partitions.hpp"

using namespace duckdb::mssql::backup;

namespace {

int failures = 0;

//! Days since 1970-01-01, counted a year and a month at a time: not the rule's own arithmetic.
int64_t Day(int y, int m, int d) {
	auto leap = [](int year) { return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0; };
	const int lengths[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	int64_t days = 0;
	for (int year = 1970; year < y; year++) {
		days += leap(year) ? 366 : 365;
	}
	for (int year = y; year < 1970; year++) {
		days -= leap(year) ? 366 : 365;
	}
	for (int month = 1; month < m; month++) {
		days += lengths[month - 1] + (month == 2 && leap(y) ? 1 : 0);
	}
	return days + d - 1;
}

constexpr int64_t DAY = 86400000000LL;

int64_t At(int y, int m, int d, int64_t micros = 0) {
	return Day(y, m, d) * DAY + micros;
}

void Check(const std::string &what, const std::string &type, bool right, const std::vector<int64_t> &values,
		   const std::string &expected) {
	PartitionBoundaries b;
	BoundaryUnitOf(type, b);
	b.range_right = right;
	b.values = values;
	std::string got;
	for (const auto &t : PartitionTransforms(b)) {
		got += (got.empty() ? "" : " ") + (t.empty() ? std::string("identity") : t);
	}
	const bool ok = got == expected;
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << ": " << (got.empty() ? "none" : got) << std::endl;
	failures += ok ? 0 : 1;
}

}  // namespace

int main() {
	// E7's functions
	Check("int LEFT", "int", false, {100, 200, 300}, "");
	Check("int RIGHT", "int", true, {0, 1000, 2000, 3000}, "");
	Check("int RIGHT consecutive", "int", true, {1, 2, 3, 4, 5}, "identity");
	Check("int LEFT consecutive", "int", false, {-1, 0, 1}, "identity");
	Check("bigint RIGHT", "bigint", true, {10000000000, 20000000000, 30000000000}, "");
	Check("no boundary", "int", true, {}, "");
	Check("one boundary", "date", true, {Day(2026, 1, 1)}, "");
	Check("date RIGHT monthly", "date", true, {Day(2026, 1, 1), Day(2026, 2, 1), Day(2026, 3, 1), Day(2026, 4, 1)},
		  "epoch_month epoch_year");
	Check("date LEFT month ends", "date", false, {Day(2026, 1, 31), Day(2026, 2, 28), Day(2026, 3, 31)},
		  "epoch_month epoch_year");
	Check("date LEFT month starts", "date", false, {Day(2026, 1, 1), Day(2026, 2, 1), Day(2026, 3, 1)}, "epoch_year");
	Check("date RIGHT daily", "date", true, {Day(2026, 3, 1), Day(2026, 3, 2), Day(2026, 3, 3)},
		  "epoch_day epoch_month epoch_year");
	Check("date RIGHT yearly", "date", true, {Day(2023, 1, 1), Day(2024, 1, 1), Day(2025, 1, 1)}, "epoch_year");
	Check("date RIGHT yearly before 1970 and over 1900", "date", true,
		  {Day(1899, 1, 1), Day(1900, 1, 1), Day(1901, 1, 1), Day(1902, 1, 1)}, "epoch_year");
	Check("date RIGHT leap February", "date", true, {Day(2024, 2, 1), Day(2024, 3, 1), Day(2024, 4, 1)},
		  "epoch_month epoch_year");
	Check("datetime2(3) RIGHT quarterly", "datetime2(3)", true,
		  {At(2025, 1, 1), At(2025, 4, 1), At(2025, 7, 1), At(2025, 10, 1), At(2026, 1, 1)}, "epoch_year");
	// A datetime is read truncated to the microsecond: .997 as .996666
	Check("datetime LEFT .997 ends", "datetime", false,
		  {At(2026, 1, 31, DAY - 3334), At(2026, 2, 28, DAY - 3334), At(2026, 3, 31, DAY - 3334)},
		  "epoch_month epoch_year");
	Check("datetime RIGHT monthly", "datetime", true, {At(2025, 12, 1), At(2026, 1, 1), At(2026, 2, 1)},
		  "epoch_month epoch_year");
	Check("smalldatetime LEFT 23:59 ends", "smalldatetime", false,
		  {At(2026, 1, 31, DAY - 60000000), At(2026, 2, 28, DAY - 60000000), At(2026, 3, 31, DAY - 60000000)},
		  "epoch_month epoch_year");
	Check("datetime2(7) LEFT .9999999 ends", "datetime2(7)", false,
		  {At(2026, 2, 1) * 10 - 1, At(2026, 3, 1) * 10 - 1, At(2026, 4, 1) * 10 - 1}, "epoch_month epoch_year");
	Check("datetime2(7) RIGHT monthly", "datetime2(7)", true,
		  {At(2025, 11, 1) * 10, At(2025, 12, 1) * 10, At(2026, 1, 1) * 10, At(2026, 2, 1) * 10},
		  "epoch_month epoch_year");
	Check("datetime2(0) LEFT with period starts", "datetime2(0)", false,
		  {At(2025, 11, 1), At(2025, 12, 1), At(2026, 1, 1), At(2026, 2, 1)}, "");
	Check("datetime2(3) not aligned, crossing a year", "datetime2(3)", true,
		  {At(2025, 12, 15), At(2026, 1, 15), At(2026, 2, 10), At(2026, 4, 1)}, "");
	Check("datetimeoffset(0), a boundary at 22:00 UTC", "datetimeoffset(0)", true,
		  {At(2026, 1, 1), At(2026, 1, 31, 22 * 3600000000LL), At(2026, 3, 1)}, "epoch_year");
	Check("varchar", "varchar(10)", true, {1, 2, 3}, "");
	Check("decimal", "decimal(10,2)", true, {1, 2, 3}, "");
	Check("time", "time(3)", true, {1, 2, 3}, "");
	Check("bit", "bit", true, {0, 1}, "");
	std::cout << (failures ? "FAILED" : "PASSED") << std::endl;
	return failures ? 1 : 0;
}
