//===----------------------------------------------------------------------===//
//                         DuckDB
//
// pushdown/mssql_year_range.hpp
//
// A year compared with a constant (`year(x) = 2026`, `extract(year FROM x) > 2020`) as a half-open range on the column
// (#515): `x >= '2026-01-01' AND x < '2027-01-01'`, so the server can seek an index on x, where YEAR(x) reads every
// row. The bounds are midnight on 1 January, exact in every type that holds a date (date, datetime, smalldatetime,
// datetime2(n)); a closed upper bound (`'…-12-31 23:59:59.999…'`) would round into the next day in datetime and
// smalldatetime. A datetimeoffset's year is the session TimeZone's in DuckDB: its bounds are the instants ICU casts
// local midnight to (pushdown/mssql_session_zone). Shared by the catalog scan's filters and the remote-pushdown writer.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/types/value.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace duckdb {

class ClientContext;
struct MSSQLColumnInfo;

namespace mssql {

//! A column whose years the server can bound: its declaration and the years whose 1 January its type holds.
struct YearColumn {
	//! date, datetime, smalldatetime, datetime2(n), datetimeoffset(n): what a bound is declared as.
	std::string declaration;
	bool is_date = false;
	//! The years the server's type holds -- not the narrower ones DuckDB reads (TIMESTAMP_NS): the range must keep
	//! out every stored value YEAR(x) <op> c keeps out. No value lies before 1 January of first_year + 1 but in
	//! first_year, none after the last 1 January but in last_year; 1 January of every year between is a value.
	int64_t first_year = 0;
	int64_t last_year = 0;
	//! A datetime2(7) read as TIMESTAMP_NS (1677 - 2262: a value outside is NULL to DuckDB, #806's), under DuckDB's
	//! cast to TIMESTAMP, which rounds to the microsecond (half away from the epoch): year() / month() / day() bind
	//! that cast, so their year turns half a microsecond before midnight, and the bounds follow -- inside
	//! TIMESTAMP_NS; a bound outside it is midnight. The caller clears it where no such cast is (date_part / extract
	//! bind TIMESTAMP_NS and truncate).
	bool rounds_from_nanoseconds = false;
	//! Read as TIMESTAMP_NS (kept where the caller clears the rounding): spans that miss 1677 - 2262 hold no value
	//! DuckDB reads, so YearSpansSql leaves them to DuckDB rather than return the server's rows there as NULL.
	bool reads_nanoseconds = false;
	//! A datetimeoffset: the instant its year begins in the session TimeZone (a TIMESTAMP WITH TIME ZONE), or false
	//! where no single instant is that (a backward change of offset about it): the range is then not sent. Set by
	//! SessionZoneYears, in the query's context.
	std::function<bool(int64_t year, Value &start)> zone_year_start;
};

//! A date, datetime, smalldatetime or datetime2 column; false for any other. A datetimeoffset too where `context` is
//! given -- its years are the session TimeZone's (SessionZoneYears) --, not without it.
bool YearColumnOf(const MSSQLColumnInfo &column, YearColumn &out);
bool YearColumnOf(const MSSQLColumnInfo &column, ClientContext *context, YearColumn &out);

//! Years first..last, inclusive; INT64_MIN / INT64_MAX leave a side open.
struct YearSpan {
	int64_t first;
	int64_t last;
};

//! The years `year(x) <comparison> constant` takes: one span, two for `<>`. False for another operator, or for a
//! constant no year of any server type is near (the caller keeps the function form).
bool YearSpansOf(ExpressionType comparison, int64_t constant, std::vector<YearSpan> &out);

//! `year(x) BETWEEN low AND high`, each side inclusive or not. False for a constant no year is near, or no year
//! between.
bool YearSpansBetween(int64_t low, bool low_inclusive, int64_t high, bool high_inclusive, std::vector<YearSpan> &out);

//! `year(x) IN (constants)`, or NOT IN: a span per year, or the years between and around them. False for a
//! constant no year is near.
bool YearSpansIn(std::vector<int64_t> constants, bool negated, std::vector<YearSpan> &out);

//! Where the year begins for DuckDB, as the column's constant: midnight on 1 January as a DATE or a TIMESTAMP; for a
//! column read as TIMESTAMP_NS the first value DuckDB rounds into it, a TIMESTAMP_NS 500 ns before (400 ns at or
//! before the epoch, which rounds away from it) -- a TIMESTAMP at midnight for a year whose 1 January TIMESTAMP_NS
//! does not hold (before 1678, after 2262). Not for a datetimeoffset (zone_year_start).
Value YearStart(const YearColumn &column, int64_t year);

//! The column within the spans, in T-SQL over `column_sql`: each span `(x >= b1 AND x < b2)`, a side the type cannot
//! pass dropped (`x = x` if both are: UNKNOWN for NULL, as the comparison is), the spans OR-ed. `bound` renders 1
//! January of a year (YearStart, zone_year_start) as a constant of the column's declaration. False when no value of
//! the type lies in any span, or (read as TIMESTAMP_NS) no value DuckDB reads, or a datetimeoffset's year has no
//! single start: the caller keeps the function form, which is exact.
bool YearSpansSql(const YearColumn &column, const std::string &column_sql, const std::vector<YearSpan> &spans,
				  const std::function<std::string(const Value &)> &bound, std::string &out);

}  // namespace mssql
}  // namespace duckdb
