#include "pushdown/mssql_year_range.hpp"

#include "catalog/mssql_column_info.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "pushdown/mssql_session_zone.hpp"

#include <algorithm>
#include <limits>

namespace duckdb {
namespace mssql {

namespace {

constexpr int64_t OPEN_BELOW = std::numeric_limits<int64_t>::min();
constexpr int64_t OPEN_ABOVE = std::numeric_limits<int64_t>::max();

//! Past every server type's years by a margin: a constant beyond it compares alike with every value, which the
//! function form says without a range.
constexpr int64_t YEAR_CONSTANT_LIMIT = 100000;

//! TIMESTAMP_NS reads 1677-09-21 to 2262-04-11: the years it holds values of, and those whose 1 January it holds.
constexpr int64_t FIRST_READ_NANOSECOND_YEAR = 1677;
constexpr int64_t FIRST_NANOSECOND_YEAR = 1678;
constexpr int64_t LAST_NANOSECOND_YEAR = 2262;

}  // namespace

bool YearColumnOf(const MSSQLColumnInfo &column, YearColumn &out) {
	return YearColumnOf(column, nullptr, out);
}

bool YearColumnOf(const MSSQLColumnInfo &column, ClientContext *context, YearColumn &out) {
	const auto type = StringUtil::Lower(column.sql_type_name);
	out = YearColumn();
	if (type == "date") {
		out.declaration = "date";
		out.is_date = true;
		out.first_year = 1;
		out.last_year = 9999;
		return true;
	}
	if (type == "datetime2") {
		out.declaration = "datetime2(" + std::to_string(column.scale) + ")";
		out.first_year = 1;
		out.last_year = 9999;
		if (column.duckdb_type.id() == LogicalTypeId::TIMESTAMP_NS) {
			// The server's years, not TIMESTAMP_NS's: a value outside 1677-09-21 .. 2262-04-11 is NULL to DuckDB
			// whatever is sent (#806), so the range keeps out what YEAR(x) <op> c keeps out -- a side dropped at
			// 1677 / 2262 let the server's 3000-01-01 through `year(x) = 2262`.
			out.rounds_from_nanoseconds = true;
			out.reads_nanoseconds = true;
		}
		return true;
	}
	if (type == "datetime") {
		out.declaration = "datetime";
		out.first_year = 1753;
		out.last_year = 9999;
		return true;
	}
	if (type == "smalldatetime") {
		// 1900-01-01 to 2079-06-06 23:59: 1 January 2079 is the last it holds.
		out.declaration = "smalldatetime";
		out.first_year = 1900;
		out.last_year = 2079;
		return true;
	}
	if (type == "datetimeoffset" && context && column.duckdb_type.id() == LogicalTypeId::TIMESTAMP_TZ) {
		out.declaration = "datetimeoffset(" + std::to_string(column.scale) + ")";
		return SessionZoneYears(*context, out);
	}
	return false;
}

bool YearSpansOf(ExpressionType comparison, int64_t constant, std::vector<YearSpan> &out) {
	out.clear();
	if (constant <= -YEAR_CONSTANT_LIMIT || constant >= YEAR_CONSTANT_LIMIT) {
		return false;
	}
	switch (comparison) {
	case ExpressionType::COMPARE_EQUAL:
		out.push_back({constant, constant});
		return true;
	case ExpressionType::COMPARE_NOTEQUAL:
		out.push_back({OPEN_BELOW, constant - 1});
		out.push_back({constant + 1, OPEN_ABOVE});
		return true;
	case ExpressionType::COMPARE_LESSTHAN:
		out.push_back({OPEN_BELOW, constant - 1});
		return true;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		out.push_back({OPEN_BELOW, constant});
		return true;
	case ExpressionType::COMPARE_GREATERTHAN:
		out.push_back({constant + 1, OPEN_ABOVE});
		return true;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		out.push_back({constant, OPEN_ABOVE});
		return true;
	default:
		return false;
	}
}

bool YearSpansBetween(int64_t low, bool low_inclusive, int64_t high, bool high_inclusive, std::vector<YearSpan> &out) {
	out.clear();
	if (low <= -YEAR_CONSTANT_LIMIT || low >= YEAR_CONSTANT_LIMIT || high <= -YEAR_CONSTANT_LIMIT ||
		high >= YEAR_CONSTANT_LIMIT) {
		return false;
	}
	const int64_t first = low_inclusive ? low : low + 1;
	const int64_t last = high_inclusive ? high : high - 1;
	if (first > last) {
		return false;
	}
	out.push_back({first, last});
	return true;
}

bool YearSpansIn(std::vector<int64_t> constants, bool negated, std::vector<YearSpan> &out) {
	out.clear();
	if (constants.empty()) {
		return false;
	}
	for (auto constant : constants) {
		if (constant <= -YEAR_CONSTANT_LIMIT || constant >= YEAR_CONSTANT_LIMIT) {
			return false;
		}
	}
	std::sort(constants.begin(), constants.end());
	constants.erase(std::unique(constants.begin(), constants.end()), constants.end());
	if (!negated) {
		for (auto constant : constants) {
			out.push_back({constant, constant});
		}
		return true;
	}
	// The years around the list: below the first, between neighbours, above the last.
	int64_t next = OPEN_BELOW;
	for (auto constant : constants) {
		if (next == OPEN_BELOW || next <= constant - 1) {
			out.push_back({next, constant - 1});
		}
		next = constant + 1;
	}
	out.push_back({next, OPEN_ABOVE});
	return true;
}

Value YearStart(const YearColumn &column, int64_t year) {
	const auto day = Date::FromDate(static_cast<int32_t>(year), 1, 1);
	if (column.is_date) {
		return Value::DATE(day);
	}
	const auto midnight = Timestamp::FromDatetime(day, dtime_t(0));
	if (!column.rounds_from_nanoseconds || year < FIRST_NANOSECOND_YEAR || year > LAST_NANOSECOND_YEAR) {
		// Outside TIMESTAMP_NS the values about the bound read as NULL: no rounding to follow, midnight.
		return Value::TIMESTAMP(midnight);
	}
	// TryCastTimestampBase: ns / 500, one more away from zero, halved -- so B - 500 ns rounds up into B after the
	// epoch, and only B - 499 ns (the 100 ns grid's B - 400) at or before it.
	const int64_t nanos = midnight.value * Interval::NANOS_PER_MICRO;
	return Value::TIMESTAMPNS(timestamp_ns_t(nanos - (nanos > 0 ? 500 : 400)));
}

bool YearSpansSql(const YearColumn &column, const std::string &column_sql, const std::vector<YearSpan> &spans,
				  const std::function<std::string(const Value &)> &bound, std::string &out) {
	if (column.reads_nanoseconds) {
		// Spans wholly outside TIMESTAMP_NS hold only values DuckDB reads as NULL, where its year(x) <op> c is NULL:
		// the server's rows there would come back. Left to DuckDB whole: dropping one such span from an OR would
		// change a NOT of it.
		bool meets = false;
		for (const auto &span : spans) {
			meets = meets || (span.last >= FIRST_READ_NANOSECOND_YEAR && span.first <= LAST_NANOSECOND_YEAR);
		}
		if (!meets) {
			return false;
		}
	}
	// Each span's bounds first: a datetimeoffset's year can have no single start, which refuses the range before any
	// bound is rendered (a rendered bound registers its parameter).
	struct SpanBounds {
		bool lower = false;
		bool upper = false;
		Value from;
		Value below;
	};
	std::vector<SpanBounds> taken;
	for (const auto &span : spans) {
		// No value of the type lies in the span: it adds nothing to an OR.
		if (span.first > column.last_year || span.last < column.first_year) {
			continue;
		}
		// A side is needed only where the type holds values past it: 1 January of `first` above the type's first
		// value, of `last + 1` at or below its last.
		SpanBounds bounds;
		bounds.lower = span.first > column.first_year;
		bounds.upper = span.last < column.last_year;
		if (column.zone_year_start) {
			if ((bounds.lower && !column.zone_year_start(span.first, bounds.from)) ||
				(bounds.upper && !column.zone_year_start(span.last + 1, bounds.below))) {
				return false;
			}
		} else {
			bounds.from = bounds.lower ? YearStart(column, span.first) : Value();
			bounds.below = bounds.upper ? YearStart(column, span.last + 1) : Value();
		}
		taken.push_back(std::move(bounds));
	}
	std::vector<std::string> parts;
	for (const auto &bounds : taken) {
		std::string sql;
		if (bounds.lower) {
			sql = column_sql + " >= " + bound(bounds.from);
		}
		if (bounds.upper) {
			const auto below = column_sql + " < " + bound(bounds.below);
			sql = sql.empty() ? below : sql + " AND " + below;
		}
		if (sql.empty()) {
			// Every value of the type: true, and UNKNOWN for NULL as year(x) <op> c is -- not `IS NOT NULL`, which is
			// FALSE there, so a NOT (NOT BETWEEN, a MERGE action's NOT) or a bit value would turn it into TRUE / 0.
			sql = column_sql + " = " + column_sql;
		}
		parts.push_back("(" + sql + ")");
	}
	if (parts.empty()) {
		return false;
	}
	if (parts.size() == 1) {
		out = parts[0];
		return true;
	}
	std::string joined;
	for (const auto &part : parts) {
		joined += joined.empty() ? part : " OR " + part;
	}
	out = "(" + joined + ")";
	return true;
}

}  // namespace mssql
}  // namespace duckdb
