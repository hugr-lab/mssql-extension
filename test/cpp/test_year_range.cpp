//===----------------------------------------------------------------------===//
// #515: a year compared with constants as a range on the column
// (pushdown/mssql_year_range), shared by the catalog scan's filters and the
// remote-pushdown writer: the years a comparison takes, the bounds each type can
// hold, and where DuckDB's year of a TIMESTAMP_NS turns.
//===----------------------------------------------------------------------===//

#include <cassert>
#include <iostream>
#include <string>
#include <vector>

#include "catalog/mssql_column_info.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "pushdown/mssql_year_range.hpp"

using namespace duckdb;
using namespace duckdb::mssql;

#define ASSERT_TRUE(cond)                                                                    \
	do {                                                                                     \
		if (!(cond)) {                                                                       \
			std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << std::endl; \
			std::cerr << "  Condition was false: " #cond << std::endl;                       \
			assert(false);                                                                   \
		}                                                                                    \
	} while (0)

#define ASSERT_EQ(a, b)                                                                          \
	do {                                                                                         \
		if (!((a) == (b))) {                                                                     \
			std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << std::endl;     \
			std::cerr << "  " #a " = " << (a) << std::endl << "  " #b " = " << (b) << std::endl; \
			assert(false);                                                                       \
		}                                                                                        \
	} while (0)

namespace {

MSSQLColumnInfo Col(const std::string &sql_type, uint8_t scale = 0,
					MSSQLDatetime2Read datetime2_read = MSSQLDatetime2Read::Nanoseconds) {
	return MSSQLColumnInfo("x", 1, sql_type, 8, 0, scale, true, "", "SQL_Latin1_General_CP1_CI_AS", datetime2_read,
						   tds::GeometryAs::Geometry);
}

YearColumn YearsOf(const MSSQLColumnInfo &column) {
	YearColumn years;
	ASSERT_TRUE(YearColumnOf(column, years));
	return years;
}

//! The bounds as `y` (a year's start) so the SQL reads as the spans.
std::string Sql(const YearColumn &column, const std::vector<YearSpan> &spans) {
	std::string sql;
	if (!YearSpansSql(
			column, "x", spans, [](const Value &v) { return "'" + v.ToString() + "'"; }, sql)) {
		return "<none>";
	}
	return sql;
}

void TestYearColumns() {
	ASSERT_EQ(YearsOf(Col("date")).declaration, std::string("date"));
	ASSERT_TRUE(YearsOf(Col("date")).is_date);
	ASSERT_EQ(YearsOf(Col("datetime")).first_year, 1753);
	ASSERT_EQ(YearsOf(Col("smalldatetime")).last_year, 2079);
	ASSERT_EQ(YearsOf(Col("datetime2", 3)).declaration, std::string("datetime2(3)"));
	ASSERT_TRUE(!YearsOf(Col("datetime2", 3)).rounds_from_nanoseconds);
	// datetime2(7) read as TIMESTAMP_NS: DuckDB's rounding, but the server's years (a value outside TIMESTAMP_NS
	// is NULL to DuckDB; the range must keep it out as YEAR() does).
	const auto ns = YearsOf(Col("datetime2", 7));
	ASSERT_TRUE(ns.rounds_from_nanoseconds);
	ASSERT_EQ(ns.first_year, 1);
	ASSERT_EQ(ns.last_year, 9999);
	// Read as TIMESTAMP (truncated): no rounding, the type's own years.
	const auto us = YearsOf(Col("datetime2", 7, MSSQLDatetime2Read::Microseconds));
	ASSERT_TRUE(!us.rounds_from_nanoseconds);
	ASSERT_EQ(us.first_year, 1);
	YearColumn none;
	ASSERT_TRUE(!YearColumnOf(Col("datetimeoffset", 7), none));
	ASSERT_TRUE(!YearColumnOf(Col("time", 7), none));
	ASSERT_TRUE(!YearColumnOf(Col("int"), none));
	std::cout << "  PASS: TestYearColumns" << std::endl;
}

void TestSpans() {
	std::vector<YearSpan> spans;
	ASSERT_TRUE(YearSpansOf(ExpressionType::COMPARE_EQUAL, 2026, spans));
	ASSERT_EQ(spans.size(), size_t(1));
	ASSERT_EQ(spans[0].first, 2026);
	ASSERT_EQ(spans[0].last, 2026);
	ASSERT_TRUE(YearSpansOf(ExpressionType::COMPARE_NOTEQUAL, 2026, spans));
	ASSERT_EQ(spans.size(), size_t(2));
	ASSERT_EQ(spans[0].last, 2025);
	ASSERT_EQ(spans[1].first, 2027);
	ASSERT_TRUE(YearSpansOf(ExpressionType::COMPARE_GREATERTHAN, 2026, spans) && spans[0].first == 2027);
	ASSERT_TRUE(YearSpansOf(ExpressionType::COMPARE_LESSTHANOREQUALTO, 2026, spans) && spans[0].last == 2026);
	ASSERT_TRUE(!YearSpansOf(ExpressionType::COMPARE_DISTINCT_FROM, 2026, spans));
	ASSERT_TRUE(!YearSpansOf(ExpressionType::COMPARE_EQUAL, 100000, spans));

	ASSERT_TRUE(YearSpansBetween(2026, true, 2027, true, spans) && spans[0].first == 2026 && spans[0].last == 2027);
	ASSERT_TRUE(YearSpansBetween(2026, false, 2028, false, spans) && spans[0].first == 2027 && spans[0].last == 2027);
	ASSERT_TRUE(!YearSpansBetween(2027, true, 2026, true, spans));

	// IN: one span per distinct year; NOT IN: the years around them.
	ASSERT_TRUE(YearSpansIn({2027, 2025, 2027}, false, spans));
	ASSERT_EQ(spans.size(), size_t(2));
	ASSERT_EQ(spans[0].first, 2025);
	ASSERT_TRUE(YearSpansIn({2026, 2027, 2030}, true, spans));
	ASSERT_EQ(spans.size(), size_t(3));
	ASSERT_EQ(spans[0].last, 2025);
	ASSERT_EQ(spans[1].first, 2028);
	ASSERT_EQ(spans[1].last, 2029);
	ASSERT_EQ(spans[2].first, 2031);
	std::cout << "  PASS: TestSpans" << std::endl;
}

void TestSql() {
	const auto date = YearsOf(Col("date"));
	std::vector<YearSpan> spans;
	YearSpansOf(ExpressionType::COMPARE_EQUAL, 2026, spans);
	ASSERT_EQ(Sql(date, spans), std::string("(x >= '2026-01-01' AND x < '2027-01-01')"));
	// The type's first and last years need no bound on that side.
	YearSpansOf(ExpressionType::COMPARE_EQUAL, 9999, spans);
	ASSERT_EQ(Sql(date, spans), std::string("(x >= '9999-01-01')"));
	YearSpansOf(ExpressionType::COMPARE_EQUAL, 1, spans);
	ASSERT_EQ(Sql(date, spans), std::string("(x < '0002-01-01')"));
	YearSpansOf(ExpressionType::COMPARE_NOTEQUAL, 2026, spans);
	ASSERT_EQ(Sql(date, spans), std::string("((x < '2026-01-01') OR (x >= '2027-01-01'))"));

	const auto datetime = YearsOf(Col("datetime"));
	// No year of the type: the caller keeps YEAR(x).
	YearSpansOf(ExpressionType::COMPARE_EQUAL, 1500, spans);
	ASSERT_EQ(Sql(datetime, spans), std::string("<none>"));
	// Every year of the type: any value, UNKNOWN for NULL as the comparison is (not IS NOT NULL, FALSE under NOT).
	YearSpansOf(ExpressionType::COMPARE_GREATERTHAN, 1500, spans);
	ASSERT_EQ(Sql(datetime, spans), std::string("(x = x)"));
	YearSpansOf(ExpressionType::COMPARE_EQUAL, 1753, spans);
	ASSERT_EQ(Sql(datetime, spans), std::string("(x < '1754-01-01 00:00:00')"));
	// <> where one side holds no value of the type: the other alone.
	YearSpansOf(ExpressionType::COMPARE_NOTEQUAL, 1753, spans);
	ASSERT_EQ(Sql(datetime, spans), std::string("(x >= '1754-01-01 00:00:00')"));

	const auto small = YearsOf(Col("smalldatetime"));
	YearSpansIn({2025, 2079}, false, spans);
	ASSERT_EQ(Sql(small, spans), std::string("((x >= '2025-01-01 00:00:00' AND x < '2026-01-01 00:00:00') OR "
											 "(x >= '2079-01-01 00:00:00'))"));
	std::cout << "  PASS: TestSql" << std::endl;
}

void TestNanosecondRounding() {
	// DuckDB's year of a TIMESTAMP_NS is that of the value cast to TIMESTAMP, which rounds half away from the epoch:
	// 2025-12-31 23:59:59.9999995 is in 2026, 1969-12-31 23:59:59.9999995 stays in 1969.
	const auto ns = YearsOf(Col("datetime2", 7));
	const auto after = YearStart(ns, 2026);
	ASSERT_TRUE(after.type().id() == LogicalTypeId::TIMESTAMP_NS);
	const auto midnight_2026 =
		Timestamp::FromDatetime(Date::FromDate(2026, 1, 1), dtime_t(0)).value * Interval::NANOS_PER_MICRO;
	ASSERT_EQ(after.GetValue<timestamp_ns_t>().value, midnight_2026 - 500);
	const auto before = YearStart(ns, 1969);
	const auto midnight_1969 =
		Timestamp::FromDatetime(Date::FromDate(1969, 1, 1), dtime_t(0)).value * Interval::NANOS_PER_MICRO;
	ASSERT_EQ(before.GetValue<timestamp_ns_t>().value, midnight_1969 - 400);
	ASSERT_EQ(YearStart(ns, 1970).GetValue<timestamp_ns_t>().value, int64_t(-400));
	// A year whose 1 January TIMESTAMP_NS does not hold: midnight, a TIMESTAMP (the values about it read as NULL).
	ASSERT_TRUE(YearStart(ns, 1677).type().id() == LogicalTypeId::TIMESTAMP);
	ASSERT_TRUE(YearStart(ns, 1678).type().id() == LogicalTypeId::TIMESTAMP_NS);
	ASSERT_TRUE(YearStart(ns, 2262).type().id() == LogicalTypeId::TIMESTAMP_NS);
	ASSERT_TRUE(YearStart(ns, 2263).type().id() == LogicalTypeId::TIMESTAMP);
	// Spans at TIMESTAMP_NS's edges keep both sides: the server's 1500 / 3000 stay out, as under YEAR().
	std::vector<YearSpan> spans;
	YearSpansOf(ExpressionType::COMPARE_GREATERTHANOREQUALTO, 1678, spans);
	ASSERT_EQ(Sql(ns, spans), std::string("(x >= '1677-12-31 23:59:59.9999996')"));
	YearSpansOf(ExpressionType::COMPARE_GREATERTHANOREQUALTO, 1677, spans);
	ASSERT_EQ(Sql(ns, spans), std::string("(x >= '1677-01-01 00:00:00')"));
	YearSpansOf(ExpressionType::COMPARE_EQUAL, 1677, spans);
	ASSERT_EQ(Sql(ns, spans), std::string("(x >= '1677-01-01 00:00:00' AND x < '1677-12-31 23:59:59.9999996')"));
	YearSpansOf(ExpressionType::COMPARE_EQUAL, 2262, spans);
	ASSERT_EQ(Sql(ns, spans), std::string("(x >= '2261-12-31 23:59:59.9999995' AND x < '2263-01-01 00:00:00')"));
	YearSpansOf(ExpressionType::COMPARE_LESSTHANOREQUALTO, 2262, spans);
	ASSERT_EQ(Sql(ns, spans), std::string("(x < '2263-01-01 00:00:00')"));
	YearSpansBetween(1677, true, 2262, true, spans);
	ASSERT_EQ(Sql(ns, spans), std::string("(x >= '1677-01-01 00:00:00' AND x < '2263-01-01 00:00:00')"));
	// Spans wholly outside TIMESTAMP_NS: no value DuckDB reads, left to DuckDB (the server's rows would read NULL).
	YearSpansOf(ExpressionType::COMPARE_EQUAL, 3000, spans);
	ASSERT_EQ(Sql(ns, spans), std::string("<none>"));
	YearSpansOf(ExpressionType::COMPARE_GREATERTHAN, 2262, spans);
	ASSERT_EQ(Sql(ns, spans), std::string("<none>"));
	YearSpansOf(ExpressionType::COMPARE_LESSTHAN, 1677, spans);
	ASSERT_EQ(Sql(ns, spans), std::string("<none>"));
	YearSpansIn({1500, 9999}, false, spans);
	ASSERT_EQ(Sql(ns, spans), std::string("<none>"));
	// Not for a column read otherwise: datetime2(7) as TIMESTAMP holds 3000.
	YearSpansOf(ExpressionType::COMPARE_EQUAL, 3000, spans);
	ASSERT_EQ(Sql(YearsOf(Col("datetime2", 7, MSSQLDatetime2Read::Microseconds)), spans),
			  std::string("(x >= '3000-01-01 00:00:00' AND x < '3001-01-01 00:00:00')"));
	// Without the rounding: midnight.
	const auto plain = YearStart(YearsOf(Col("datetime2", 3)), 2026);
	ASSERT_TRUE(plain.type().id() == LogicalTypeId::TIMESTAMP);
	ASSERT_TRUE(YearStart(YearsOf(Col("date")), 2026).type().id() == LogicalTypeId::DATE);
	std::cout << "  PASS: TestNanosecondRounding" << std::endl;
}

//! A datetimeoffset's bounds come from the zone's resolver (ICU's, in the query's context: SessionZoneYears), here a
//! stand-in at +01:00 that has no single start for 2027; without a context the column is not a year column.
void TestSessionZoneBounds() {
	YearColumn none;
	ASSERT_TRUE(!YearColumnOf(Col("datetimeoffset", 3), none));
	ASSERT_TRUE(!YearColumnOf(Col("datetimeoffset", 3), nullptr, none));

	YearColumn zone;
	zone.declaration = "datetimeoffset(3)";
	zone.first_year = 1;
	zone.last_year = 10000;
	zone.zone_year_start = [](int64_t year, Value &start) {
		if (year == 2027) {
			return false;
		}
		const auto midnight = Timestamp::FromDatetime(Date::FromDate(static_cast<int32_t>(year), 1, 1), dtime_t(0));
		start = Value::TIMESTAMPTZ(timestamp_tz_t(midnight.value - Interval::MICROS_PER_HOUR));
		return true;
	};
	int rendered = 0;
	const auto bound = [&](const Value &v) {
		rendered++;
		return "'" + v.ToString() + "'";
	};
	std::vector<YearSpan> spans;
	std::string sql;
	YearSpansOf(ExpressionType::COMPARE_EQUAL, 2025, spans);
	ASSERT_TRUE(YearSpansSql(zone, "x", spans, bound, sql));
	ASSERT_EQ(sql, std::string("(x >= '2024-12-31 23:00:00+00' AND x < '2025-12-31 23:00:00+00')"));
	ASSERT_EQ(rendered, 2);
	// 9999's upper side is 10000's start, a year the type holds east of UTC.
	YearSpansOf(ExpressionType::COMPARE_LESSTHANOREQUALTO, 9999, spans);
	ASSERT_TRUE(YearSpansSql(zone, "x", spans, bound, sql));
	ASSERT_EQ(sql, std::string("(x < '9999-12-31 23:00:00+00')"));
	// 2027 has no single start: the range is refused before any bound is rendered (each registers a parameter).
	rendered = 0;
	YearSpansIn({2025, 2026}, false, spans);
	ASSERT_TRUE(!YearSpansSql(zone, "x", spans, bound, sql));
	ASSERT_EQ(rendered, 0);
	std::cout << "  PASS: TestSessionZoneBounds" << std::endl;
}

}  // namespace

int main() {
	std::cout << "test_year_range" << std::endl;
	TestYearColumns();
	TestSpans();
	TestSql();
	TestNanosecondRounding();
	TestSessionZoneBounds();
	std::cout << "All year range tests passed" << std::endl;
	return 0;
}
