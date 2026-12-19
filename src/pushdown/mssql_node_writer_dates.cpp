// #515: date parts in a statement pushed whole.
//
// A date part of a date / datetime / smalldatetime / datetime2 column is a value the server computes as DuckDB does
// (the proleptic Gregorian calendar, no time zone): YEAR / MONTH / DAY / DATEPART(HOUR | MINUTE | SECOND), cast to
// bigint, DuckDB's type for them. A year compared with constants is a range on the column instead
// (pushdown/mssql_year_range), so an index on it is sought: `year(x) = 2026` is `x >= '2026-01-01' AND x <
// '2027-01-01'`. The other parts have no range and go as the function.
//
// A datetimeoffset's year compared with constants is a range too, its bounds the instants ICU casts local midnight to
// in the session TimeZone (pushdown/mssql_session_zone): DuckDB reads a TIMESTAMP WITH TIME ZONE, whose parts are the
// session TimeZone's, where the server's YEAR() is the stored offset's. Not taken: a datetimeoffset's part as a value,
// a datetime2(7) read as TIMESTAMP_NS (a value past 2262 is NULL to DuckDB and a year to the server: #806), a time
// part of a date (DATEPART(HOUR, date) is the server's 9810, DuckDB's 0).

#include "pushdown/mssql_node_writer.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "pushdown/mssql_expression_vocabulary.hpp"

namespace duckdb {
namespace mssql {
namespace node_writer {

namespace {

//! The part a function's own name says (`year(x)`), or none.
bool PartOfFunctionName(const std::string &lower_name, DatePartSpecifier &part) {
	if (lower_name == "year") {
		part = DatePartSpecifier::YEAR;
	} else if (lower_name == "month") {
		part = DatePartSpecifier::MONTH;
	} else if (lower_name == "day" || lower_name == "dayofmonth") {
		part = DatePartSpecifier::DAY;
	} else if (lower_name == "hour") {
		part = DatePartSpecifier::HOUR;
	} else if (lower_name == "minute") {
		part = DatePartSpecifier::MINUTE;
	} else if (lower_name == "second") {
		part = DatePartSpecifier::SECOND;
	} else {
		return false;
	}
	return true;
}

//! The server's function of a part, over `sql`.
bool PartSql(DatePartSpecifier part, const std::string &sql, std::string &out) {
	switch (part) {
	case DatePartSpecifier::YEAR:
		out = "YEAR(" + sql + ")";
		return true;
	case DatePartSpecifier::MONTH:
		out = "MONTH(" + sql + ")";
		return true;
	case DatePartSpecifier::DAY:
		out = "DAY(" + sql + ")";
		return true;
	case DatePartSpecifier::HOUR:
		out = "DATEPART(HOUR, " + sql + ")";
		return true;
	case DatePartSpecifier::MINUTE:
		out = "DATEPART(MINUTE, " + sql + ")";
		return true;
	case DatePartSpecifier::SECOND:
		out = "DATEPART(SECOND, " + sql + ")";
		return true;
	default:
		return false;
	}
}

bool IsTimePart(DatePartSpecifier part) {
	return part == DatePartSpecifier::HOUR || part == DatePartSpecifier::MINUTE || part == DatePartSpecifier::SECOND;
}

}  // namespace

bool DatePartCallOf(const FunctionExpression &fn, DatePartSpecifier &part, const ParsedExpression *&arg) {
	if (!IsBuiltinCall(fn) || fn.Distinct() || fn.Filter() || (fn.OrderBy() && !fn.OrderBy()->orders.empty()) ||
		fn.ExportState()) {
		return false;
	}
	const auto name = StringUtil::Lower(fn.FunctionName().GetIdentifierName());
	const auto &args = fn.GetArguments();
	if (args.size() == 1 && PartOfFunctionName(name, part)) {
		arg = &args[0].GetExpression();
		return true;
	}
	if ((name == "date_part" || name == "datepart") && args.size() == 2 &&
		args[0].GetExpression().GetExpressionClass() == ExpressionClass::CONSTANT) {
		const auto &literal = args[0].GetExpression().Cast<ConstantExpression>().GetLiteral();
		if (literal.kind != LiteralKind::STRING || !TryGetDatePartSpecifier(literal.text, part)) {
			return false;
		}
		arg = &args[1].GetExpression();
		return true;
	}
	return false;
}

bool YearCallArgument(const ParsedExpression &expr, const ParsedExpression *&arg) {
	if (expr.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return false;
	}
	DatePartSpecifier part;
	return DatePartCallOf(expr.Cast<FunctionExpression>(), part, arg) && part == DatePartSpecifier::YEAR;
}

bool IntegerLiteralOf(const ParsedExpression &expr, int64_t &out) {
	if (expr.GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	const auto &literal = expr.Cast<ConstantExpression>().GetLiteral();
	return literal.kind == LiteralKind::INTEGER && literal.TryGetInt64(out);
}

bool NodeWriter::DatePartColumn(const ParsedExpression &arg, DatePartSpecifier part, Operand &column, YearColumn &years,
								ClientContext *zone_context) {
	if (!WriteValue(arg, column)) {
		return false;
	}
	if (!column.column) {
		return Veto("a date part of an expression " + arg.ToString());
	}
	const auto &info = *column.column;
	if (!YearColumnOf(info, zone_context, years)) {
		return Veto("a date part of a " + info.sql_type_name + " column");
	}
	if (info.duckdb_type.id() == LogicalTypeId::TIMESTAMP_NS) {
		// Past 2262 DuckDB reads NULL where the server computes the part (#806).
		return Veto("a date part of a datetime2(7) read as TIMESTAMP_NS");
	}
	if (years.is_date && IsTimePart(part)) {
		return Veto("a time part of a date column (the server's 9810)");
	}
	return true;
}

bool NodeWriter::WriteDatePart(const FunctionExpression &fn, Operand &out) {
	DatePartSpecifier part;
	const ParsedExpression *arg = nullptr;
	if (!DatePartCallOf(fn, part, arg)) {
		return Veto("function " + fn.ToString());
	}
	Operand column;
	YearColumn years;
	// No zone: a datetimeoffset's part as a value is the session TimeZone's local time, not computed here.
	if (!DatePartColumn(*arg, part, column, years, nullptr)) {
		return false;
	}
	std::string value;
	if (!PartSql(part, column.sql, value)) {
		return Veto("date part " + fn.ToString());
	}
	out = Operand();
	out.sql = "CAST(" + value + " AS bigint)";
	out.type = LogicalType::BIGINT;
	out.kind = ComparableKind::ExactNumeric;
	// An integer: ordered alike on both sides.
	out.orderable = true;
	return true;
}

std::string NodeWriter::TypedParameter(const std::string &declaration, const Value &value) {
	const auto literal = ExpressionVocabulary::ValueToSQLLiteral(value, value.type());
	if (options_.parameterize && params_->params.size() < SqlParamSet::MAX_PARAMS) {
		const auto name = params_->Add(declaration, literal, value);
		param_values_->push_back(value);
		return "@" + name;
	}
	return "CAST(" + literal + " AS " + declaration + ")";
}

bool NodeWriter::WriteYearSpans(const ParsedExpression &arg, const std::vector<YearSpan> &spans, std::string &sql,
								bool &written) {
	written = false;
	Operand column;
	YearColumn years;
	// A datetimeoffset's year: bounds ICU computes in the session TimeZone, through the rewrite's context -- not in a
	// DML sent whole (SQLWriterOptions::session_zone_dates).
	if (!DatePartColumn(arg, DatePartSpecifier::YEAR, column, years,
						options_.session_zone_dates ? options_.context : nullptr)) {
		return false;
	}
	const auto bound = [&](const Value &value) { return TypedParameter(years.declaration, value); };
	written = YearSpansSql(years, column.sql, spans, bound, sql);
	return true;
}

}  // namespace node_writer
}  // namespace mssql
}  // namespace duckdb
