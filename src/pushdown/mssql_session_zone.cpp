#include "pushdown/mssql_session_zone.hpp"

#include "codec/datetime_codec.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/main/settings.hpp"
#include "pushdown/mssql_year_range.hpp"

namespace duckdb {
namespace mssql {

namespace {

constexpr const char *ICU_EXTENSION = "icu";

//! A day on each side of a year's start. An offset that goes back within it could take the local time back across
//! midnight, the year with it (local midnight passed twice): no single instant would start the year. No zone's offset
//! moves by a day.
constexpr int64_t AROUND_MICROS = Interval::MICROS_PER_DAY;

//! The local time ICU gives an instant in the session TimeZone (its TIMESTAMP WITH TIME ZONE -> TIMESTAMP cast).
bool LocalOf(ClientContext &context, int64_t instant, timestamp_t &local) {
	const auto value = Value::TIMESTAMPTZ(timestamp_tz_t(instant)).TryCastAs(context, LogicalType::TIMESTAMP);
	if (!value || value->IsNull()) {
		return false;
	}
	local = value->GetValue<timestamp_t>();
	return true;
}

//! The instant ICU casts a local time to in the session TimeZone (TIMESTAMP -> TIMESTAMP WITH TIME ZONE).
bool InstantOf(ClientContext &context, timestamp_t local, int64_t &instant) {
	const auto value = Value::TIMESTAMP(local).TryCastAs(context, LogicalType::TIMESTAMP_TZ);
	if (!value || value->IsNull()) {
		return false;
	}
	instant = value->GetValue<timestamp_tz_t>().value;
	return true;
}

//! The session zone's offset at an instant, in microseconds.
bool OffsetAt(ClientContext &context, int64_t instant, int64_t &offset) {
	timestamp_t local;
	if (!LocalOf(context, instant, local)) {
		return false;
	}
	offset = local.value - instant;
	return true;
}

//! The instant `year` begins in the session TimeZone: where ICU casts local midnight on 1 January, if the local time
//! turns there -- not before midnight at it, before midnight a microsecond earlier (in a gap ICU moves midnight on) --
//! and no offset goes back within a day of it.
bool ZoneYearStart(ClientContext &context, int64_t year, Value &start) {
	const auto midnight = Timestamp::FromDatetime(Date::FromDate(static_cast<int32_t>(year), 1, 1), dtime_t(0));
	int64_t instant;
	timestamp_t at;
	timestamp_t before;
	int64_t offset_before;
	int64_t offset_at;
	int64_t offset_after;
	// The offset never going back across the start: a day before, at it, a day after (a +1 h and a -1 h within the
	// day would cancel out over the day alone; review of #812).
	if (!InstantOf(context, midnight, instant) || !LocalOf(context, instant, at) ||
		!LocalOf(context, instant - 1, before) || at < midnight || before >= midnight ||
		!OffsetAt(context, instant - AROUND_MICROS, offset_before) || !OffsetAt(context, instant, offset_at) ||
		!OffsetAt(context, instant + AROUND_MICROS, offset_after) || offset_at < offset_before ||
		offset_after < offset_at) {
		return false;
	}
	start = Value::TIMESTAMPTZ(timestamp_tz_t(instant));
	return codec::datetime::ServerHoldsTemporal(start);
}

//! ICU, loaded by DuckDB's own autoload where it is not (as binding an ICU function loads it): empty, or why not.
std::string LoadIcu(ClientContext &context) {
	auto &db = *context.db;
	if (db.ExtensionIsLoaded(ICU_EXTENSION)) {
		return "";
	}
	if (!ExtensionHelper::CanAutoloadExtension(db, ICU_EXTENSION)) {
		return "which is not loaded and cannot be auto-loaded";
	}
	try {
		ExtensionHelper::AutoLoadExtension(db, ICU_EXTENSION);
	} catch (std::exception &e) {
		ErrorData error(e);
		return "which could not be loaded: " + error.RawMessage();
	}
	return "";
}

}  // namespace

void RequireIcuForTimestampTz(ClientContext &context, const std::string &table_name) {
	const auto why_not = LoadIcu(context);
	if (!why_not.empty()) {
		throw MissingExtensionException(ExtensionHelper::AddExtensionInstallHintToErrorMsg(
			*context.db,
			"Table " + table_name +
				" has a datetimeoffset column: DuckDB reads it as TIMESTAMP WITH TIME ZONE, whose local time is the "
				"icu extension's, " +
				why_not,
			ICU_EXTENSION));
	}
}

bool SessionZoneYears(ClientContext &context, YearColumn &column) {
	// A statement sent whole binds no table (RequireIcuForTimestampTz has not run): ICU is loaded here. Where it
	// cannot be, nothing is pushed, and DuckDB's own binding of year() says why.
	if (!LoadIcu(context).empty()) {
		return false;
	}
	// The bounds are ICU's casts, which disable_timestamptz_casts refuses (a Binder Error); its year() is not one.
	if (Settings::Get<DisableTimestamptzCastsSetting>(context)) {
		return false;
	}
	// ICU's years are its calendar's: another calendar's (SET Calendar = 'japanese') are not these.
	Value calendar;
	if (context.TryGetCurrentSetting("Calendar", calendar) && !calendar.IsNull() &&
		StringUtil::Lower(calendar.ToString()) != "gregorian") {
		return false;
	}
	// 0001-01-01 00:00 UTC, datetimeoffset's first instant, is in year 1 to ICU in every zone (west of UTC in 1 BC,
	// its era's year 1); its last, 9999-12-31 23:59:59.999999 UTC as read, in 9999, or 10000 east of UTC.
	column.first_year = 1;
	const auto last = Timestamp::FromDatetime(Date::FromDate(9999, 12, 31), dtime_t(Interval::MICROS_PER_DAY - 1));
	timestamp_t local;
	if (!LocalOf(context, last.value, local)) {
		return false;
	}
	column.last_year = Date::ExtractYear(Timestamp::GetDate(local));
	auto *query_context = &context;
	column.zone_year_start = [query_context](int64_t year, Value &start) {
		return ZoneYearStart(*query_context, year, start);
	};
	return true;
}

}  // namespace mssql
}  // namespace duckdb
