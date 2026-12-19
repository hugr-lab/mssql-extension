// Spec 097 D8, review of #711: UnitPagesOf, the pages a unit of the backup scan takes -- a task's share of the in-row
// pages where the values stored off row lie on at least as many pages (the `>=` threshold), whole extents and a
// vector's rows otherwise, never more tasks' worth of units than pages. A pure function of the catalog's rows, the
// in-row pages, the off-row pages and the threads.

#include <iostream>
#include <string>

#include "backup/backup_scan_internal.hpp"

using namespace duckdb;
using namespace duckdb::mssql::backup;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

void Is(size_t got, size_t want, const std::string &what) {
	Check(got == want, what + " (" + std::to_string(got) + ", want " + std::to_string(want) + ")");
}

}  // namespace

int main() {
	// Values off row on at least as many pages as the rows': a task's share of the in-row pages.
	Is(UnitPagesOf(10000, 81, 30000, 16), 6, "81 in-row pages, 30,000 LOB pages, 16 tasks: units of 6");
	Is(UnitPagesOf(100, 10, 10, 4), 3, "off-row pages equal to the in-row ones: the share (the threshold is >=)");
	Is(UnitPagesOf(100, 10, 9, 4), 8, "one off-row page fewer: whole extents, the rows' sizing");
	Is(UnitPagesOf(5, 3, 100, 16), 1, "more tasks than in-row pages: a page a unit");
	Is(UnitPagesOf(100, 100, 100, 0), 100, "no thread count: one task's share, the whole partition");
	Is(UnitPagesOf(1000000, 100000, 200000, 16), 256, "a large partition: UNIT_PAGES at most");
	// No values off row: whole extents, sized by the rows per page.
	Is(UnitPagesOf(0, 1000, 0, 1), 256, "rows unknown: UNIT_PAGES");
	Is(UnitPagesOf(1000, 200, 0, 2), 104, "200 pages of 1000 rows on two tasks: a task's share in whole extents");
	Is(UnitPagesOf(1000000, 1000, 0, 1), 256, "many rows a page: UNIT_PAGES");
	Is(UnitPagesOf(1000, 4000, 0, 1), 2048, "few rows a page: a vector's worth, MAX_UNIT_PAGES at most");
	Is(UnitPagesOf(100, 0, 0, 4), 256, "no pages: UNIT_PAGES, nothing to cut");
	std::cout << (failures ? std::to_string(failures) + " FAILED" : std::string("PASSED (0 failure(s))")) << std::endl;
	return failures ? 1 : 0;
}
