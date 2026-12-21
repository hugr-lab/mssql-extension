// Filter Encoder Implementation
// Feature: 013-table-scan-filter-refactor
//
// This is the initial minimal implementation for backward compatibility.
// Enhanced expression support (LIKE patterns, functions, CASE, arithmetic)
// will be added in subsequent phases.

#include "table_scan/filter_encoder.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include "catalog/mssql_column_info.hpp"
#include "catalog/mssql_rowid_key_choice.hpp"
#include "codec/datetime_codec.hpp"
#include "codec/literal_format.hpp"
#include "codec/sql_vector/vector_codec.hpp"
#include "duckdb/common/enums/date_part_specifier.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/geometry.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/conjunction_filter.hpp"
#include "duckdb/planner/filter/constant_filter.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/null_filter.hpp"
#include "pushdown/mssql_decimal_arithmetic.hpp"
#include "pushdown/mssql_expression_vocabulary.hpp"
#include "pushdown/mssql_vector_distance.hpp"
#include "pushdown/mssql_year_range.hpp"
#include "query/mssql_identifier.hpp"
#include "query/mssql_sql_params.hpp"
#include "table_scan/function_mapping.hpp"
#include "tds/encoding/datetime_encoding.hpp"

// Debug logging controlled by MSSQL_DEBUG environment variable
static int GetDebugLevel() {
	static const int level = []() {
		const char *env = std::getenv("MSSQL_DEBUG");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

#define MSSQL_FILTER_DEBUG_LOG(level, fmt, ...)                         \
	do {                                                                \
		if (GetDebugLevel() >= level) {                                 \
			fprintf(stderr, "[MSSQL FILTER] " fmt "\n", ##__VA_ARGS__); \
		}                                                               \
	} while (0)

namespace duckdb {
namespace mssql {

namespace {
//! What a spatial predicate's matches imply (D3): that the two shapes' envelopes meet, or (ST_DWithin) that they
//! come within its distance of each other.
enum class SpatialPredicate { Meets, WithinDistance };

//! The predicates pushed, by DuckDB's lowercase name: core's `&&` / st_intersects_extent and the spatial
//! extension's. Never ST_Disjoint or a negation: their superset is every row.
bool SpatialPredicateOf(const std::string &lower_name, SpatialPredicate &predicate) {
	static const char *const MEETS[] = {
		"st_intersects", "st_within", "st_contains",		  "st_covers", "st_coveredby", "st_touches", "st_overlaps",
		"st_crosses",	 "st_equals", "st_intersects_extent", "&&"};
	for (const auto *name : MEETS) {
		if (lower_name == name) {
			predicate = SpatialPredicate::Meets;
			return true;
		}
	}
	if (lower_name == "st_dwithin") {
		predicate = SpatialPredicate::WithinDistance;
		return true;
	}
	return false;
}

// Does this expression already encode to a T-SQL search condition (a predicate
// valid after WHERE), as opposed to a bit-valued expression? A BOOLEAN column,
// constant or cast is a VALUE — `WHERE [b]` is a syntax error (SQL Server 4145),
// the predicate is `WHERE [b] = 1`. Comparisons, conjunctions, BETWEEN/IN,
// IS [NOT] NULL, NOT and the LIKE-pattern functions already encode as
// conditions and must not be wrapped again. Used only in predicate position;
// a boolean OPERAND (e.g. bit = bit) is never coerced (issue: bool pushdown).
bool EncodesAsSearchCondition(const Expression &expr) {
	if (BoundComparisonExpression::IsComparison(expr)) {
		return true;
	}
	switch (expr.GetExpressionType()) {
	case ExpressionType::COMPARE_BETWEEN:
	case ExpressionType::COMPARE_IN:
	case ExpressionType::COMPARE_NOT_IN:
	case ExpressionType::OPERATOR_IS_NULL:
	case ExpressionType::OPERATOR_IS_NOT_NULL:
	case ExpressionType::OPERATOR_NOT:
	case ExpressionType::CONJUNCTION_AND:
	case ExpressionType::CONJUNCTION_OR:
		return true;
	default:
		break;
	}
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		const auto &name = expr.Cast<BoundFunctionExpression>().Function().GetName().GetIdentifierName();
		// Spec 094 P2: a spatial predicate is sent as a search condition (its superset), never as a value.
		SpatialPredicate predicate;
		if (IsLikePatternFunction(name) || SpatialPredicateOf(StringUtil::Lower(name), predicate)) {
			return true;
		}
	}
	return false;
}
}  // namespace

// Every VALUE position goes through here (job 1191). T-SQL has no boolean value
// type, so a search condition is illegal anywhere a value is expected —
// `CASE … THEN [id] > 5`, `([a] > 1) IS NULL`, `[flag] = ([id] > 5)`,
// `[x] BETWEEN ([a] > 1) AND …`, `LOWER([a] > 1)`. Each produces T-SQL the
// server REJECTS, and because ComplexFilterPushdown erases the expression from
// the DuckDB plan the query FAILS rather than degrading to the client net.
//
// The first fix guarded four such positions individually and left comparison
// operands, BETWEEN and function arguments open — the same bug, three doors
// down. One helper, routed everywhere, so the next value position cannot be
// added without it. Predicate positions use EncodeSearchCondition instead.
static ExpressionEncodeResult EncodeValueExpression(const Expression &expr, const ExpressionEncodeContext &ctx) {
	if (EncodesAsSearchCondition(expr)) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeValueExpression: refusing a search condition in value position");
		return {"", false};
	}
	return FilterEncoder::EncodeExpression(expr, ctx);
}

//------------------------------------------------------------------------------
// Utility Functions
//------------------------------------------------------------------------------

std::string FilterEncoder::EscapeLikePattern(const std::string &pattern) {
	return ExpressionVocabulary::EscapeLikePattern(pattern);
}

bool FilterEncoder::GetComparisonOperator(ExpressionType type, std::string &out_operator) {
	return ExpressionVocabulary::ComparisonOperator(type, out_operator);
}

bool FilterEncoder::GetArithmeticOperator(ExpressionType type, std::string &out_operator) {
	// In DuckDB stable, arithmetic operations are handled as BoundFunctionExpression
	// with function names like "+", "-", "*", "/", not as ExpressionType operators.
	// This function is kept for potential future use but returns false for now.
	(void)type;
	(void)out_operator;
	return false;
}

std::string FilterEncoder::ValueToSQLLiteral(const Value &value, const LogicalType &type) {
	return ExpressionVocabulary::ValueToSQLLiteral(value, type);
}

//------------------------------------------------------------------------------
// Spec 076: constants as parameters, declared from the column
//------------------------------------------------------------------------------

std::string FilterEncoder::DeclarationForColumn(const MSSQLColumnInfo &column, const Value &value,
												const LogicalType &type) {
	return ExpressionVocabulary::DeclarationForColumn(column, value, type);
}

//! Issue #426 (#358 for a rowid key): a constant compared with a DATETIME
//! column, as the tick the comparison is decided by. DuckDB compares the
//! values ConvertDatetime READ -- a 1/300 s tick truncated to the microsecond,
//! .003333 for the server's .00333... -- while the server compared the column
//! with the constant as datetime2, exactly: a value read back matched only on
//! a whole 10 ms (200 of 603), and `>` / `<=` disagreed on it the same way.
//! So `>` / `<=` take the tick read at or below the constant, `>=` / `<` the
//! one read at or above it, and `=` / `<>` / an IN item the one read AS it.
//! Sent as datetime (`as_datetime`), the bound lands on its tick (it is within
//! a microsecond of it), and the server's comparison in the column's own type
//! is DuckDB's.
//! Where no tick decides it the answer is the same for every row, and `out`
//! is a datetime2 value that gives it at any compatibility level -- below 130
//! the server converts a datetime to datetime2 at the millisecond (.003 is
//! .0030000), at 130 and above exactly (.0033333...):
//! - `=` / `<>` between two reads: no read equals the constant. A whole
//!   millisecond plus one microsecond equals no datetime either way (`= '.003'`
//!   matched the .003 row below 130).
//! - `>=` / `<` past the last read (9999-12-31 23:59:59.996666): every read is
//!   below it; so is every datetime below 9999-12-31 23:59:59.999999.
//! False -- the constant as it is, as datetime2 -- for a bound before the
//! first datetime (1753-01-01, exact either way: every value is above it), and
//! for any type but TIMESTAMP, which a constant compared with the column
//! itself always has.
static bool DatetimeComparand(const Value &value, const LogicalType &type, ExpressionType comparison, Value &out,
							  bool &as_datetime) {
	using tds::encoding::DateTimeEncoding;
	if (value.IsNull() || type.id() != LogicalTypeId::TIMESTAMP) {
		return false;
	}
	const auto constant = value.GetValue<timestamp_t>();
	const auto first = Timestamp::FromDatetime(Date::FromDate(1753, 1, 1), dtime_t(0));
	const auto end_of_range = Timestamp::FromDatetime(Date::FromDate(9999, 12, 31), Time::FromTime(23, 59, 59, 999999));
	const auto last = DateTimeEncoding::DatetimeTickBound(end_of_range, false);
	timestamp_t bound;
	switch (comparison) {
	case ExpressionType::COMPARE_EQUAL:
	case ExpressionType::COMPARE_NOTEQUAL:
		bound = DateTimeEncoding::DatetimeTickBound(constant, false);
		if (bound != constant || bound < first) {
			int64_t within_ms = constant.value % Interval::MICROS_PER_MSEC;
			if (within_ms < 0) {
				within_ms += Interval::MICROS_PER_MSEC;
			}
			out = Value::TIMESTAMP(timestamp_t(constant.value - within_ms + 1));
			as_datetime = false;
			return true;
		}
		break;
	case ExpressionType::COMPARE_GREATERTHAN:
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		bound = DateTimeEncoding::DatetimeTickBound(constant, false);
		break;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
	case ExpressionType::COMPARE_LESSTHAN:
		bound = DateTimeEncoding::DatetimeTickBound(constant, true);
		if (bound > last) {
			out = Value::TIMESTAMP(end_of_range);
			as_datetime = false;
			return true;
		}
		break;
	default:
		return false;
	}
	if (bound < first) {
		return false;
	}
	out = Value::TIMESTAMP(bound);
	as_datetime = true;
	return true;
}

static bool IsDatetimeColumn(const MSSQLColumnInfo *column) {
	return column && StringUtil::Lower(column->sql_type_name) == "datetime";
}

//! A rowid key component's constant: equality with its key column.
static std::string EncodeKeyConstant(const Value &value, const LogicalType &type, const ExpressionEncodeContext &ctx,
									 const MSSQLColumnInfo *peer) {
	auto key_ctx = ctx;
	key_ctx.constant_comparison = ExpressionType::COMPARE_EQUAL;
	return FilterEncoder::EncodeConstantValue(value, type, key_ctx, peer);
}

std::string FilterEncoder::EncodeConstantValue(const Value &value, const LogicalType &type,
											   const ExpressionEncodeContext &ctx, const MSSQLColumnInfo *peer) {
	Value tick;
	bool as_datetime = false;
	if (IsDatetimeColumn(peer) && DatetimeComparand(value, type, ctx.constant_comparison, tick, as_datetime)) {
		if (!as_datetime) {
			// On the right side of every datetime: declared from itself.
			return EncodeConstantValue(tick, type, ctx, nullptr);
		}
		// The bound, in the column's type: a datetime parameter (sent as
		// datetime2(7), converted by the server as the literal is), or that
		// conversion written out.
		auto literal = ExpressionVocabulary::ValueToSQLLiteral(tick, LogicalType::TIMESTAMP);
		if (ctx.params && ctx.params->params.size() < SqlParamSet::MAX_PARAMS) {
			const auto name = ctx.params->Add("datetime", literal, tick);
			MSSQL_FILTER_DEBUG_LOG(2, "EncodeConstantValue: @%s datetime = %s (#426, %s)", name.c_str(),
								   literal.c_str(), value.ToString().c_str());
			return "@" + name;
		}
		return "CAST(" + literal + " AS datetime)";
	}
	const size_t before = ctx.params ? ctx.params->params.size() : 0;
	std::string sql = ExpressionVocabulary::Constant(value, type, ctx.params, peer);
	if (ctx.params && ctx.params->params.size() > before) {
		const auto &param = ctx.params->params.back();
		MSSQL_FILTER_DEBUG_LOG(2, "EncodeConstantValue: @%s %s = %s", param.name.c_str(), param.declaration.c_str(),
							   param.literal.c_str());
	} else {
		MSSQL_FILTER_DEBUG_LOG(2, "EncodeConstantValue: literal %s", sql.c_str());
	}
	return sql;
}

static const MSSQLColumnInfo *ColumnInfoOf(const Expression &expr_in, const ExpressionEncodeContext &ctx);

// Whether an expression reads a char(n) / nchar(n) column anywhere in it (a CASE's branch, a COALESCE's argument).
static bool HoldsBlankPaddedColumn(const Expression &expr, const ExpressionEncodeContext &ctx) {
	const auto *column = ColumnInfoOf(expr, ctx);
	if (column) {
		return column->IsBlankPadded();
	}
	bool holds = false;
	ExpressionIterator::EnumerateChildren(
		expr, [&](const Expression &child) { holds = holds || HoldsBlankPaddedColumn(child, ctx); });
	return holds;
}

// The SQL Server column an expression IS, when it is a plain reference to
// one: the peer a constant compared with it is declared from.
static const MSSQLColumnInfo *ColumnInfoOf(const Expression &expr_in, const ExpressionEncodeContext &ctx) {
	if (!ctx.mssql_columns && !ctx.resolver) {
		return nullptr;
	}
	// Spec 060 reports MSSQL_VARCHAR(n) / MSSQL_NVARCHAR(n) for string columns
	// and DuckDB reaches the plain VARCHAR operators through an implicit no-op
	// cast over the column: the column under it is still the peer.
	const Expression *expr = &expr_in;
	while (expr->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION && BoundCastExpression::IsCast(*expr)) {
		expr = &BoundCastExpression::Child(expr->Cast<BoundFunctionExpression>());
	}
	if (expr->GetExpressionClass() == ExpressionClass::BOUND_REF) {
		// Inside an EXPRESSION_FILTER the combiner replaced the column reference
		// with BoundReference(0): the filter's own column.
		return ctx.filter_column_info;
	}
	if (expr->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return nullptr;
	}
	if (ctx.resolver) {
		std::string sql;
		const MSSQLColumnInfo *column = nullptr;
		return ctx.resolver->Resolve(expr->Cast<BoundColumnRefExpression>(), sql, column) ? column : nullptr;
	}
	const auto &binding = expr->Cast<BoundColumnRefExpression>().Binding();
	column_t table_col_idx;
	if (ctx.column_ids.empty()) {
		table_col_idx = binding.column_index;
	} else if (binding.column_index < ctx.column_ids.size()) {
		table_col_idx = ctx.column_ids[binding.column_index];
	} else {
		return nullptr;
	}
	if (table_col_idx == COLUMN_IDENTIFIER_ROW_ID) {
		// rowid IS the scalar primary-key column (EncodeColumnRef renders it as
		// such), so a constant compared with it is declared from that column --
		// a varchar key stays varchar (review of #345).
		if (ctx.HasPKInfo() && !ctx.pk_is_composite) {
			for (const auto &col : *ctx.mssql_columns) {
				if (col.name == (*ctx.pk_column_names)[0]) {
					return &col;
				}
			}
		}
		return nullptr;
	}
	if (table_col_idx < ctx.mssql_columns->size()) {
		return &(*ctx.mssql_columns)[table_col_idx];
	}
	return nullptr;
}

static const MSSQLColumnInfo *ColumnInfoByName(const std::string &name, const ExpressionEncodeContext &ctx) {
	if (!ctx.mssql_columns) {
		return nullptr;
	}
	for (const auto &col : *ctx.mssql_columns) {
		if (col.name == name) {
			return &col;
		}
	}
	return nullptr;
}

//! time(7) / datetimeoffset(7) -- and a datetime2(7) its catalog reads in
//! microseconds (spec 093 D8) --: read as microseconds, their 100 ns digit
//! TRUNCATED (ConvertTime / ConvertDatetimeOffset / Datetime2WireToNativeUnit). Unlike a datetime's read,
//! not one-to-one: .1234567 and .1234561 are two values there and one here.
//! The rowid key choice's question too (read, but not round-trip exact), so
//! the two cannot disagree on which columns these are.
static bool IsTruncatedReadColumn(const MSSQLColumnInfo *column) {
	return column && IsRoundTripExactForKey(column->sql_type_name, column->scale, column->comparison_differs,
											column->ReadsDatetime2Truncated()) == KeyFidelity::NotRoundTrip;
}

//! IS [NOT] NULL on the filter's own column: what a column read through a cast may still push
//! (issue #514), since the cast is NULL exactly when the column is.
static bool IsNullTestFilter(const TableFilter &filter) {
	if (filter.filter_type == TableFilterType::LEGACY_IS_NULL ||
		filter.filter_type == TableFilterType::LEGACY_IS_NOT_NULL) {
		return true;
	}
	if (filter.filter_type != TableFilterType::EXPRESSION_FILTER) {
		return false;
	}
	const auto &expr = filter.Cast<ExpressionFilter>().expr;
	if (!expr || (expr->GetExpressionType() != ExpressionType::OPERATOR_IS_NULL &&
				  expr->GetExpressionType() != ExpressionType::OPERATOR_IS_NOT_NULL)) {
		return false;
	}
	const auto &children = expr->Cast<BoundOperatorExpression>().GetChildren();
	return children.size() == 1 && children[0]->GetExpressionClass() == ExpressionClass::BOUND_REF;
}

//! A column whose value DuckDB reads is not the server's (issue #426).
static bool IsLossyReadColumn(const MSSQLColumnInfo *column) {
	return IsDatetimeColumn(column) || IsTruncatedReadColumn(column);
}

//! #806: a column reference as the server must read it to answer as DuckDB does. A datetime2(7) read as TIMESTAMP_NS
//! is NULL past 1677-2262 in DuckDB, so the server reads it so too (TimestampNsReadValue), unless the caller tests
//! the range around the whole condition (timestamp_ns_as_stored).
static std::string ReadValueSql(const MSSQLColumnInfo &column, const std::string &sql,
								const ExpressionEncodeContext &ctx) {
	if (!column.ReadsTimestampNsRange() || ctx.timestamp_ns_as_stored) {
		return sql;
	}
	return MSSQLColumnInfo::TimestampNsReadValue(sql);
}

//! #806: whether DuckDB keeps a row whose column is NULL under `condition`, written over BoundReference(0) -- its own
//! answer, as a scan's zone map asks it (ExpressionFilter::EvaluateWithConstant). False when it cannot say.
static bool KeepsNullRow(ClientContext &context, unique_ptr<Expression> condition, const LogicalType &type,
						 bool &keeps) {
	try {
		keeps = ExpressionFilter(std::move(condition)).EvaluateWithConstant(context, Value(type));
		return true;
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &) {
		return false;
	}
}

//! #806: a condition written over a datetime2(7)'s stored value (`sql`), TRUE where DuckDB's is over the value it
//! reads -- NULL outside the read's range: there the condition is what it is on NULL (`keeps_null`). Sargable.
static std::string AroundTimestampNsRead(const std::string &sql, const std::string &column_sql, bool keeps_null) {
	return keeps_null ? "(" + sql + " OR " + MSSQLColumnInfo::TimestampNsNullTest(column_sql) + ")"
					  : "(" + sql + " AND " + MSSQLColumnInfo::TimestampNsReadTest(column_sql) + ")";
}

// A plain reference to a column (a scalar rowid over one counts): its info.
static const MSSQLColumnInfo *ColumnRefInfo(const Expression &expr, const ExpressionEncodeContext &ctx) {
	const auto cls = expr.GetExpressionClass();
	if (cls != ExpressionClass::BOUND_COLUMN_REF && cls != ExpressionClass::BOUND_REF) {
		return nullptr;
	}
	return ColumnInfoOf(expr, ctx);
}

//! The bits and signedness of an integer type; false for any other type.
static bool IntegerShape(const LogicalType &type, idx_t &bits, bool &is_signed) {
	switch (type.id()) {
	case LogicalTypeId::TINYINT:
		bits = 8, is_signed = true;
		return true;
	case LogicalTypeId::SMALLINT:
		bits = 16, is_signed = true;
		return true;
	case LogicalTypeId::INTEGER:
		bits = 32, is_signed = true;
		return true;
	case LogicalTypeId::BIGINT:
		bits = 64, is_signed = true;
		return true;
	case LogicalTypeId::HUGEINT:
		bits = 128, is_signed = true;
		return true;
	case LogicalTypeId::UTINYINT:
		bits = 8, is_signed = false;
		return true;
	case LogicalTypeId::USMALLINT:
		bits = 16, is_signed = false;
		return true;
	case LogicalTypeId::UINTEGER:
		bits = 32, is_signed = false;
		return true;
	case LogicalTypeId::UBIGINT:
		bits = 64, is_signed = false;
		return true;
	default:
		return false;
	}
}

//! Spec 080 PR 4b (ExpressionEncodeContext::widening_casts): the T-SQL type an
//! exact numeric widening cast from `source` to `target` is written as, or
//! empty when the cast is not one. Every value of `source` is a value of
//! `target`, so the server's CAST computes what DuckDB's does.
static std::string WideningCastType(const LogicalType &source, const LogicalType &target) {
	idx_t source_bits = 0;
	bool source_signed = false;
	const bool source_integer = IntegerShape(source, source_bits, source_signed);
	// The decimal digits a source integer can need.
	const idx_t source_digits = source_bits == 8 ? 3 : source_bits == 16 ? 5 : source_bits == 32 ? 10 : 20;
	idx_t target_bits = 0;
	bool target_signed = false;
	if (IntegerShape(target, target_bits, target_signed)) {
		if (!source_integer) {
			return std::string();
		}
		const bool holds = source_signed == target_signed
							   ? target_bits >= source_bits
							   : (!source_signed && target_signed && target_bits > source_bits);
		if (!holds) {
			return std::string();
		}
		switch (target.id()) {
		case LogicalTypeId::TINYINT:
		case LogicalTypeId::SMALLINT:
			return "smallint";
		case LogicalTypeId::UTINYINT:
			return "tinyint";
		case LogicalTypeId::INTEGER:
		case LogicalTypeId::USMALLINT:
			return "int";
		case LogicalTypeId::BIGINT:
		case LogicalTypeId::UINTEGER:
			return "bigint";
		case LogicalTypeId::UBIGINT:
			return "decimal(20,0)";
		default:
			return "decimal(38,0)";
		}
	}
	if (target.id() != LogicalTypeId::DECIMAL) {
		return std::string();
	}
	const auto width = DecimalType::GetWidth(target);
	const auto scale = DecimalType::GetScale(target);
	if (source_integer) {
		if (source_bits > 64 || source_digits > idx_t(width - scale)) {
			return std::string();
		}
	} else if (source.id() == LogicalTypeId::DECIMAL) {
		const auto source_width = DecimalType::GetWidth(source);
		const auto source_scale = DecimalType::GetScale(source);
		if (scale < source_scale || width - scale < source_width - source_scale) {
			return std::string();
		}
	} else {
		return std::string();
	}
	return "decimal(" + std::to_string(width) + "," + std::to_string(scale) + ")";
}

static bool ReadsLossyColumn(const Expression &expr, const ExpressionEncodeContext &ctx) {
	if (IsLossyReadColumn(ColumnRefInfo(expr, ctx))) {
		return true;
	}
	bool reads = false;
	ExpressionIterator::EnumerateChildren(
		expr, [&](const Expression &child) { reads = reads || ReadsLossyColumn(child, ctx); });
	return reads;
}

//! Issue #639: how the server compares two values of a DuckDB type unlike DuckDB. A uniqueidentifier
//! (UUID) is ordered by the server's own byte groups (bytes 10-15 first; measured: `g > k` found 923 rows
//! where DuckDB finds 999), so only its equality is DuckDB's. A binary / varbinary (BLOB) is compared with
//! the shorter value padded by zero bytes (`0x01 = 0x0100` is true; measured); DuckDB's comparison is the
//! padded one with the lengths deciding a tie (ComparisonSql).
enum class ServerComparison : uint8_t {
	Like,		   //!< as DuckDB compares
	EqualityOnly,  //!< `=` / `<>` / IN as DuckDB, no order
	LengthPinned   //!< every comparison, with the lengths deciding a tie
};

static ServerComparison ServerComparisonOf(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::UUID:
		return ServerComparison::EqualityOnly;
	case LogicalTypeId::BLOB:
		return ServerComparison::LengthPinned;
	default:
		return ServerComparison::Like;
	}
}

static bool IsEqualityComparison(ExpressionType type) {
	return type == ExpressionType::COMPARE_EQUAL || type == ExpressionType::COMPARE_NOTEQUAL;
}

//! Whether `left type right` of values of `type` may be sent at all (ComparisonSql renders it).
static bool ServerComparesLike(const LogicalType &type, ExpressionType comparison) {
	return ServerComparisonOf(type) != ServerComparison::EqualityOnly || IsEqualityComparison(comparison);
}

//! `left op right` as DuckDB decides it, for a comparison ServerComparesLike admits. For a binary: where
//! the padded values differ the server's order is DuckDB's (the first difference is a byte both hold, or a
//! non-zero byte of the longer one against the shorter's padding: the longer is greater on both sides);
//! where they tie, the longer value -- trailing zero bytes -- is the greater in DuckDB. So `=` is the tie
//! with equal lengths, `>` a greater padded value or a tie with a longer one (`a >= b AND (a > b OR
//! DATALENGTH(a) > DATALENGTH(b))`), and so on; a NULL side is unknown, as DuckDB's.
static std::string ComparisonSql(const LogicalType &type, ExpressionType comparison, const std::string &op,
								 const std::string &left, const std::string &right) {
	if (ServerComparisonOf(type) != ServerComparison::LengthPinned) {
		return ExpressionVocabulary::Comparison(op, left, right);
	}
	const std::string left_length = "DATALENGTH(" + left + ")";
	const std::string right_length = "DATALENGTH(" + right + ")";
	switch (comparison) {
	case ExpressionType::COMPARE_EQUAL:
		return "(" + left + " = " + right + " AND " + left_length + " = " + right_length + ")";
	case ExpressionType::COMPARE_NOTEQUAL:
		return "(" + left + " <> " + right + " OR " + left_length + " <> " + right_length + ")";
	default: {
		const bool greater = comparison == ExpressionType::COMPARE_GREATERTHAN ||
							 comparison == ExpressionType::COMPARE_GREATERTHANOREQUALTO;
		std::string length_op;
		ExpressionVocabulary::ComparisonOperator(comparison, length_op);
		// A plain range first, so the server can seek on it; the lengths decide inside the tie.
		return "(" + left + (greater ? " >= " : " <= ") + right + " AND (" + left + (greater ? " > " : " < ") + right +
			   " OR " + left_length + length_op + right_length + "))";
	}
	}
}

//! `operand IN (items)` / NOT IN as DuckDB decides it for values of `type`: a binary's as its pinned
//! equalities (an OR; NOT IN an AND of the inequalities), anything else as the server's IN.
static std::string InSql(const LogicalType &type, const std::string &operand, const std::vector<std::string> &items,
						 bool negated) {
	if (ServerComparisonOf(type) != ServerComparison::LengthPinned) {
		return ExpressionVocabulary::In(operand, items, negated);
	}
	std::vector<std::string> terms;
	for (const auto &item : items) {
		terms.push_back(ComparisonSql(type, negated ? ExpressionType::COMPARE_NOTEQUAL : ExpressionType::COMPARE_EQUAL,
									  negated ? " <> " : " = ", operand, item));
	}
	return ExpressionVocabulary::Conjunction(terms, negated);
}

//! Issue #635: two string columns of different collations meeting in a comparison are the server's error
//! 468 ("Cannot resolve the collation conflict"), so such a comparison stays with DuckDB. The operands are
//! read through the no-op casts DuckDB puts over a column (ColumnInfoOf: MSSQL_VARCHAR(n) of two lengths, or
//! nvarchar beside varchar, get one), in any order; a constant takes its peer's collation and is left out.
//! A CASE carries its THEN / ELSE branches' collation (review of #647: `CASE WHEN c THEN v ELSE w END < u`
//! is the same 468), so its branches are operands too, through the cast DuckDB puts over it.
//! An operand whose collation is not known here (a staged MERGE's CTAS-typed #src column, declared
//! COLLATE DATABASE_DEFAULT) does not refuse: only two known, different collations do, which is the 468.
static bool AgreesOnCollation(const Expression &operand_in, const std::string *&collation,
							  const ExpressionEncodeContext &ctx) {
	const Expression *operand = &operand_in;
	while (operand->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION && BoundCastExpression::IsCast(*operand)) {
		operand = &BoundCastExpression::Child(operand->Cast<BoundFunctionExpression>());
	}
	if (operand->GetExpressionClass() == ExpressionClass::BOUND_CASE) {
		const auto &branches = operand->Cast<BoundCaseExpression>();
		for (const auto &check : branches.CaseChecks()) {
			if (!AgreesOnCollation(*check.then_expr, collation, ctx)) {
				return false;
			}
		}
		return AgreesOnCollation(branches.Else(), collation, ctx);
	}
	const MSSQLColumnInfo *column = ColumnInfoOf(*operand, ctx);
	if (!column || column->collation_name.empty()) {
		return true;
	}
	if (!collation) {
		collation = &column->collation_name;
		return true;
	}
	return *collation == column->collation_name;
}

static bool StringOperandsShareCollation(const Expression &subject, const vector<const Expression *> &others,
										 const ExpressionEncodeContext &ctx) {
	if (subject.GetReturnType().id() != LogicalTypeId::VARCHAR) {
		return true;
	}
	const std::string *collation = nullptr;
	if (!AgreesOnCollation(subject, collation, ctx)) {
		return false;
	}
	for (auto other : others) {
		if (!AgreesOnCollation(*other, collation, ctx)) {
			return false;
		}
	}
	return true;
}

//! Issue #426: a column DuckDB does not read exactly is compared on the server
//! only as itself against constants -- each made to decide as DuckDB's
//! comparison of the read value does -- and a DATETIME column also against
//! another DATETIME column (its read is one-to-one, so ticks against ticks
//! is DuckDB's answer; a truncated read is not: two time(7) values 100 ns
//! apart are equal here). Anything else reading one -- a datetime2 column
//! beside it, a CASE over it, a constant with it in its IN list -- the server
//! compares at the stored value and DuckDB at the value it reads (measured:
//! `dt = dt2` against a datetime2(6) copy of the read value found nothing),
//! so the predicate stays with DuckDB. Only a comparison of the column's own
//! types: a date part of it (`year(dt)`) is the same on both sides.
static bool LossyOperandsPushable(const Expression &subject, const vector<const Expression *> &others,
								  const ExpressionEncodeContext &ctx) {
	const auto id = subject.GetReturnType().id();
	if (id != LogicalTypeId::TIMESTAMP && id != LogicalTypeId::TIME && id != LogicalTypeId::TIMESTAMP_TZ) {
		return true;
	}
	bool reads = ReadsLossyColumn(subject, ctx);
	for (auto other : others) {
		reads = reads || ReadsLossyColumn(*other, ctx);
	}
	if (!reads) {
		return true;
	}
	const auto column = ColumnRefInfo(subject, ctx);
	if (!IsLossyReadColumn(column)) {
		return false;
	}
	for (auto other : others) {
		if (other->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			continue;
		}
		if (!IsDatetimeColumn(column) || !IsDatetimeColumn(ColumnRefInfo(*other, ctx))) {
			return false;
		}
	}
	return true;
}

//! Issue #426: `column OP c` for a time(7) / datetimeoffset(7) column (and a datetime2(7) read in
//! microseconds, spec 093 D8, its constant a TIMESTAMP), as
//! DuckDB decides it over the read value -- the stored value with its 100 ns
//! digit dropped, so the read equals c for every stored value in
//! [c, c + 1 us). `=` is that range, `<>` its complement, `>` starts at
//! c + 1 us, `<=` ends before it; `>=` and `<` are the stored values' own.
//! Constants declared from the column (time(7) / datetimeoffset(7)). At the
//! top of the type's range c + 1 us does not exist (24:00:00,
//! 10000-01-01, for datetime2 too) and is never sent: what lies beyond it is nothing, so `>`
//! is false and `<=` true for every row -- written `k <> k` / `k = k`, NULL
//! for a NULL as the comparison is. False -- not pushed -- for a constant
//! the server cannot hold (ServerHoldsTemporal) or of another type.
static bool TruncatedReadComparison(const std::string &column_sql, ExpressionType comparison, const Value &constant,
									const ExpressionEncodeContext &ctx, const MSSQLColumnInfo &column,
									std::string &out) {
	const auto id = constant.type().id();
	// The constant of the column's own read type (TIME, TIMESTAMP_TZ, TIMESTAMP): a naive TIMESTAMP
	// beside a datetimeoffset would be sent as +00:00 where DuckDB compares in the session's zone.
	if (constant.IsNull() || id != column.duckdb_type.id() ||
		(id != LogicalTypeId::TIME && id != LogicalTypeId::TIMESTAMP_TZ && id != LogicalTypeId::TIMESTAMP) ||
		!codec::datetime::ServerHoldsTemporal(constant)) {
		return false;
	}
	Value next;
	bool next_exists;
	if (id == LogicalTypeId::TIME) {
		const auto micros = TimeValue::Get(constant).value + 1;
		next_exists = micros < Interval::MICROS_PER_DAY;
		next = Value::TIME(dtime_t(micros));
	} else if (id == LogicalTypeId::TIMESTAMP_TZ) {
		const auto micros = TimestampValue::Get(constant).value + 1;
		next = Value::TIMESTAMPTZ(timestamp_tz_t(micros));
		next_exists = codec::datetime::ServerHoldsTemporal(next);
	} else {
		const auto micros = TimestampValue::Get(constant).value + 1;
		next = Value::TIMESTAMP(timestamp_t(micros));
		next_exists = codec::datetime::ServerHoldsTemporal(next);
	}
	auto constant_ctx = ctx.child();
	const auto at = [&](const Value &v) {
		return FilterEncoder::EncodeConstantValue(v, v.type(), constant_ctx, &column);
	};
	const std::string always_false = "(" + column_sql + " <> " + column_sql + ")";
	const std::string always_true = "(" + column_sql + " = " + column_sql + ")";
	switch (comparison) {
	case ExpressionType::COMPARE_EQUAL:
	case ExpressionType::COMPARE_NOTEQUAL: {
		// One statement per constant: each registers a parameter, and the
		// operands of one `+` chain are evaluated in no fixed order (GCC and
		// Clang number them differently).
		const std::string low = at(constant);
		const bool equal = comparison == ExpressionType::COMPARE_EQUAL;
		if (!next_exists) {
			out = "(" + column_sql + (equal ? " >= " : " < ") + low + ")";
			return true;
		}
		const std::string high = at(next);
		out = equal ? "(" + column_sql + " >= " + low + " AND " + column_sql + " < " + high + ")"
					: "(" + column_sql + " < " + low + " OR " + column_sql + " >= " + high + ")";
		return true;
	}
	case ExpressionType::COMPARE_GREATERTHAN:
		out = next_exists ? "(" + column_sql + " >= " + at(next) + ")" : always_false;
		return true;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		out = next_exists ? "(" + column_sql + " < " + at(next) + ")" : always_true;
		return true;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		out = "(" + column_sql + " >= " + at(constant) + ")";
		return true;
	case ExpressionType::COMPARE_LESSTHAN:
		out = "(" + column_sql + " < " + at(constant) + ")";
		return true;
	default:
		return false;
	}
}

//------------------------------------------------------------------------------
// Main Encode Function
//------------------------------------------------------------------------------

FilterEncoderResult FilterEncoder::Encode(const TableFilterSet *filters, const std::vector<column_t> &column_ids,
										  const std::vector<std::string> &column_names,
										  const std::vector<LogicalType> &column_types) {
	// The convenience overload has no session to ask, so it takes DuckDB's own
	// default for error_on_division_by_zero. Production paths pass the session's.
	return Encode(filters, column_ids, column_names, column_types, nullptr, nullptr,
				  /*division_by_zero_errors=*/true, /*context=*/nullptr);
}

FilterEncoderResult FilterEncoder::Encode(const TableFilterSet *filters, const std::vector<column_t> &column_ids,
										  const std::vector<std::string> &column_names,
										  const std::vector<LogicalType> &column_types,
										  const std::vector<MSSQLColumnInfo> *mssql_columns, mssql::SqlParamSet *params,
										  bool division_by_zero_errors, ClientContext *context) {
	FilterEncoderResult result;
	result.needs_duckdb_filter = false;

	if (!filters || !filters->HasFilters()) {
		MSSQL_FILTER_DEBUG_LOG(1, "Encode: no filters to encode");
		return result;
	}

	MSSQL_FILTER_DEBUG_LOG(1, "Encode: encoding %zu filter(s)", static_cast<size_t>(filters->FilterCount()));

	ExpressionEncodeContext ctx(column_ids, column_names, column_types);
	ctx.mssql_columns = mssql_columns;
	ctx.params = params;
	ctx.division_by_zero_errors = division_by_zero_errors;
	// #515: DuckDB's exact widening casts, as BuildEncodeContext (the dry run) writes them.
	ctx.widening_casts = true;
	std::vector<std::string> where_conditions;

	// Virtual/special column identifiers start at 2^63
	constexpr column_t VIRTUAL_COL_START = UINT64_C(9223372036854775808);

	for (const auto &filter_entry : *filters) {
		idx_t projected_col_idx = filter_entry.GetIndex();

		// Map from projected column index to actual table column index
		idx_t table_col_idx;
		if (column_ids.empty()) {
			// No projection - use filter index directly as table column index
			table_col_idx = projected_col_idx;
		} else if (projected_col_idx >= column_ids.size()) {
			// Cannot map this filter to a column, so it can be neither pushed
			// to the server nor handed to the client-side net (which needs the
			// column type). 2.0 does not re-apply TableFilters behind a
			// filter_pushdown scan, so skipping here would silently return a
			// superset. Fail instead — a filter over a column outside the
			// projection is a malformed plan, not a pushdown limitation.
			throw InternalException("MSSQL scan: filter column %llu outside projection (%llu columns)",
									(unsigned long long)projected_col_idx, (unsigned long long)column_ids.size());
		} else {
			// Map through column_ids to get actual table column index
			table_col_idx = column_ids[projected_col_idx];
		}

		// Skip virtual/special columns (rowid): not pushable as SQL, but the
		// filter still binds to an output column, so the client net can run it.
		if (table_col_idx >= VIRTUAL_COL_START) {
			MSSQL_FILTER_DEBUG_LOG(2, "  skipping virtual column_id=%llu", (unsigned long long)table_col_idx);
			result.needs_duckdb_filter = true;
			result.unhandled.emplace_back(projected_col_idx, &filter_entry.Filter());
			continue;
		}

		if (table_col_idx >= column_names.size()) {
			// Same reasoning as the projection guard above: unmappable means
			// undroppable, or the scan returns rows the filter excluded.
			throw InternalException("MSSQL scan: filter maps to table column %llu, table has %llu",
									(unsigned long long)table_col_idx, (unsigned long long)column_names.size());
		}

		const std::string &col_name = column_names[table_col_idx];
		const LogicalType &col_type = column_types[table_col_idx];
		std::string escaped_col = mssql::QuoteIdentifier(col_name);
		ctx.filter_column_info =
			(mssql_columns && table_col_idx < mssql_columns->size()) ? &(*mssql_columns)[table_col_idx] : nullptr;

		// Issue #514: a column read through a cast (sql_variant, hierarchyid, a CLR type) is
		// compared in DuckDB as the text the cast gave, and on the server as itself, by its own
		// rules: an int 5 in a sql_variant is not N'5' there. json is compared by nothing but
		// IS NULL on the server (J1). The filter runs in DuckDB, over what DuckDB read. An IS NULL test goes to
		// the server, a geometry's too (owner, 2026-11-20): there it matches true NULLs only, where a curve read
		// as GEOMETRY is NULL here (spec 093 T5) -- a DELETE ... WHERE g IS NULL leaves the curves alone.
		if (ctx.filter_column_info && ctx.filter_column_info->comparison_differs &&
			!IsNullTestFilter(filter_entry.Filter())) {
			MSSQL_FILTER_DEBUG_LOG(2, "  %s compares unlike DuckDB on the server: filtered in DuckDB",
								   col_name.c_str());
			result.needs_duckdb_filter = true;
			result.unhandled.emplace_back(projected_col_idx, &filter_entry.Filter());
			continue;
		}

		MSSQL_FILTER_DEBUG_LOG(2, "  encoding filter for column: projected_idx=%llu -> table_idx=%llu -> %s",
							   (unsigned long long)projected_col_idx, (unsigned long long)table_col_idx,
							   col_name.c_str());

		// #806: a datetime2(7) read as TIMESTAMP_NS is NULL past 1677-2262 here. The filter is written over the stored
		// value and the read's range tested around it, as DuckDB answers on a NULL row -- sargable; where DuckDB cannot
		// say, over the value the read gives.
		std::string filter_col = escaped_col;
		bool keeps_null = false;
		bool around_read = false;
		if (ctx.filter_column_info && ctx.filter_column_info->ReadsTimestampNsRange()) {
			around_read =
				context &&
				KeepsNullRow(*context, filter_entry.Filter().ToExpression(BoundReferenceExpression(col_type, 0)),
							 col_type, keeps_null);
			if (!around_read) {
				filter_col = MSSQLColumnInfo::TimestampNsReadValue(escaped_col);
			}
		}
		ctx.timestamp_ns_as_stored = around_read;
		auto encode_result = EncodeFilter(filter_entry.Filter(), filter_col, col_type, ctx);
		ctx.timestamp_ns_as_stored = false;
		if (around_read && !encode_result.sql.empty()) {
			encode_result.sql = AroundTimestampNsRead(encode_result.sql, escaped_col, keeps_null);
		}

		if (encode_result.supported && !encode_result.sql.empty()) {
			where_conditions.push_back(encode_result.sql);
			MSSQL_FILTER_DEBUG_LOG(2, "    encoded: %s", encode_result.sql.c_str());
		}

		if (!encode_result.supported) {
			MSSQL_FILTER_DEBUG_LOG(2, "    filter not fully supported, will need client-side re-filter");
			result.needs_duckdb_filter = true;
			result.unhandled.emplace_back(projected_col_idx, &filter_entry.Filter());
		}
	}

	// Combine all conditions with AND
	if (!where_conditions.empty()) {
		for (idx_t i = 0; i < where_conditions.size(); i++) {
			if (i > 0) {
				result.where_clause += " AND ";
			}
			result.where_clause += where_conditions[i];
		}
		MSSQL_FILTER_DEBUG_LOG(1, "Encode: generated WHERE clause: %s", result.where_clause.c_str());
	}

	MSSQL_FILTER_DEBUG_LOG(1, "Encode: needs_duckdb_filter=%s", result.needs_duckdb_filter ? "true" : "false");
	return result;
}

//------------------------------------------------------------------------------
// TableFilter Encoding
//------------------------------------------------------------------------------

ExpressionEncodeResult FilterEncoder::EncodeFilter(const TableFilter &filter, const std::string &column_name,
												   const LogicalType &column_type, const ExpressionEncodeContext &ctx) {
	switch (filter.filter_type) {
	case TableFilterType::LEGACY_CONSTANT_COMPARISON:
		return EncodeConstantComparison(filter.Cast<LegacyConstantFilter>(), ctx, column_name, column_type);

	case TableFilterType::LEGACY_IS_NULL:
		return EncodeIsNull(column_name);

	case TableFilterType::LEGACY_IS_NOT_NULL:
		return EncodeIsNotNull(column_name);

	case TableFilterType::LEGACY_IN_FILTER:
		return EncodeInFilter(filter.Cast<LegacyInFilter>(), column_name, column_type, ctx);

	case TableFilterType::LEGACY_CONJUNCTION_OR:
		return EncodeConjunctionOr(filter.Cast<LegacyConjunctionOrFilter>(), column_name, column_type, ctx);

	case TableFilterType::LEGACY_CONJUNCTION_AND:
		return EncodeConjunctionAnd(filter.Cast<LegacyConjunctionAndFilter>(), column_name, column_type, ctx);

	case TableFilterType::EXPRESSION_FILTER: {
		// The 2.0 filter combiner rewrites a pushed predicate's column reference
		// into BoundReference(0) before wrapping it in an ExpressionFilter, so
		// the expression no longer names its column — the filter's slot does.
		// Carry the escaped name in the context for the BOUND_REF arm.
		ExpressionEncodeContext expr_ctx = ctx;
		expr_ctx.filter_column = &column_name;
		return EncodeExpressionFilter(filter.Cast<ExpressionFilter>(), expr_ctx);
	}

	case TableFilterType::LEGACY_OPTIONAL_FILTER:
	case TableFilterType::LEGACY_STRUCT_EXTRACT:
	case TableFilterType::LEGACY_DYNAMIC_FILTER:
	default:
		// These filter types cannot be pushed down to SQL Server
		MSSQL_FILTER_DEBUG_LOG(1, "Filter type %d cannot be pushed down", (int)filter.filter_type);
		return {"", false};
	}
}

ExpressionEncodeResult FilterEncoder::EncodeConstantComparison(const LegacyConstantFilter &filter,
															   const ExpressionEncodeContext &ctx,
															   const std::string &column_name,
															   const LogicalType &column_type) {
	std::string op;
	if (!GetComparisonOperator(filter.comparison_type, op) || !codec::ServerHoldsValue(filter.constant) ||
		!ServerComparesLike(column_type, filter.comparison_type)) {	 // #639
		return {"", false};
	}

	if (IsTruncatedReadColumn(ctx.filter_column_info)) {
		std::string sql;
		if (!TruncatedReadComparison(column_name, filter.comparison_type, filter.constant, ctx, *ctx.filter_column_info,
									 sql)) {
			return {"", false};
		}
		return {sql, true};
	}
	auto constant_ctx = ctx;
	constant_ctx.constant_comparison = filter.comparison_type;
	std::string sql =
		ComparisonSql(column_type, filter.comparison_type, op, column_name,
					  EncodeConstantValue(filter.constant, column_type, constant_ctx, ctx.filter_column_info));
	return {sql, true};
}

ExpressionEncodeResult FilterEncoder::EncodeIsNull(const std::string &column_name) {
	return {column_name + " IS NULL", true};
}

ExpressionEncodeResult FilterEncoder::EncodeIsNotNull(const std::string &column_name) {
	return {column_name + " IS NOT NULL", true};
}

ExpressionEncodeResult FilterEncoder::EncodeInFilter(const LegacyInFilter &filter, const std::string &column_name,
													 const LogicalType &column_type,
													 const ExpressionEncodeContext &ctx) {
	for (auto &value : filter.values) {
		if (!codec::ServerHoldsValue(value)) {
			return {"", false};
		}
	}
	// Literals, as this list always was; against a DATETIME column each item
	// is the tick it equals (issue #426). The LEGACY_* filters reach a scan
	// only from a deserialised plan (TableFilterSet fills its map directly
	// there; PushFilter takes ExpressionFilters only), and go through the same
	// EncodeConstantValue as the expression filters.
	auto item_ctx = ctx;
	item_ctx.params = nullptr;
	item_ctx.constant_comparison = ExpressionType::COMPARE_EQUAL;
	if (IsTruncatedReadColumn(ctx.filter_column_info)) {
		std::vector<std::string> ranges;
		for (auto &value : filter.values) {
			std::string range;
			if (!TruncatedReadComparison(column_name, ExpressionType::COMPARE_EQUAL, value, item_ctx,
										 *ctx.filter_column_info, range)) {
				return {"", false};
			}
			ranges.push_back(range);
		}
		return {ExpressionVocabulary::Conjunction(ranges, false), true};
	}
	std::vector<std::string> items;
	for (idx_t i = 0; i < filter.values.size(); i++) {
		items.push_back(IsDatetimeColumn(ctx.filter_column_info)
							? EncodeConstantValue(filter.values[i], column_type, item_ctx, ctx.filter_column_info)
							: ValueToSQLLiteral(filter.values[i], column_type));
	}
	return {InSql(column_type, column_name, items, false), true};  // #639: a binary's as pinned equalities
}

ExpressionEncodeResult FilterEncoder::EncodeConjunctionAnd(const LegacyConjunctionAndFilter &filter,
														   const std::string &column_name,
														   const LogicalType &column_type,
														   const ExpressionEncodeContext &ctx) {
	if (filter.child_filters.empty()) {
		return {"", false};
	}

	std::vector<std::string> conditions;
	bool all_supported = true;

	for (const auto &child : filter.child_filters) {
		auto result = EncodeFilter(*child, column_name, column_type, ctx);
		if (result.supported && !result.sql.empty()) {
			conditions.push_back(result.sql);
		}
		if (!result.supported) {
			all_supported = false;
		}
	}

	if (conditions.empty()) {
		return {"", false};
	}

	return {ExpressionVocabulary::Conjunction(conditions, true), all_supported};
}

ExpressionEncodeResult FilterEncoder::EncodeConjunctionOr(const LegacyConjunctionOrFilter &filter,
														  const std::string &column_name,
														  const LogicalType &column_type,
														  const ExpressionEncodeContext &ctx) {
	if (filter.child_filters.empty()) {
		return {"", false};
	}

	// OR is all-or-nothing: if any child is unsupported, skip entire OR
	std::vector<std::string> conditions;
	for (const auto &child : filter.child_filters) {
		auto result = EncodeFilter(*child, column_name, column_type, ctx);
		if (!result.supported || result.sql.empty()) {
			// Cannot push OR if any child is unsupported
			MSSQL_FILTER_DEBUG_LOG(2, "  OR child not supported, skipping entire OR");
			return {"", false};
		}
		conditions.push_back(result.sql);
	}

	return {ExpressionVocabulary::Conjunction(conditions, false), true};
}

ExpressionEncodeResult FilterEncoder::EncodeExpressionFilter(const ExpressionFilter &filter,
															 const ExpressionEncodeContext &ctx) {
	// Expression filters contain arbitrary expressions. This is predicate
	// position (the expression IS the WHERE clause), so a bare bit value must be
	// coerced to `= 1`.
	MSSQL_FILTER_DEBUG_LOG(1, "EncodeExpressionFilter: encoding expression type %d",
						   (int)filter.expr->GetExpressionType());
	return EncodeSearchCondition(*filter.expr, ctx);
}

ExpressionEncodeResult FilterEncoder::EncodeSearchCondition(const Expression &expr,
															const ExpressionEncodeContext &ctx) {
	auto result = EncodeExpression(expr, ctx);
	// A BOOLEAN value (bit column / constant / cast) is not a T-SQL predicate:
	// `WHERE [b]` errors 4145, `WHERE [b] = 1` is the condition. Expressions that
	// already encode AS a condition (comparison/conjunction/BETWEEN/IN/IS NULL/
	// NOT/LIKE) are left alone. Boolean operands elsewhere (bit = bit) go through
	// EncodeExpression, never here, so they keep their bare form.
	if (result.supported) {
		SqlOperand operand;
		operand.sql = result.sql;
		operand.is_condition = EncodesAsSearchCondition(expr);
		operand.type = expr.GetReturnType();
		result.sql = ExpressionVocabulary::AsCondition(operand);
	}
	return result;
}

ExpressionEncodeResult FilterEncoder::EncodeScanCondition(const Expression &condition,
														  const ExpressionEncodeContext &ctx, ClientContext &context) {
	// The one column the condition reads, when it reads one: a datetime2(7) read as TIMESTAMP_NS is NULL past
	// 1677-2262 here (#806).
	const BoundColumnRefExpression *column_ref = nullptr;
	bool one_column = true;
	ExpressionIterator::VisitExpression<BoundColumnRefExpression>(condition, [&](const BoundColumnRefExpression &ref) {
		one_column = one_column && (!column_ref || column_ref->Binding() == ref.Binding());
		column_ref = column_ref ? column_ref : &ref;
	});
	const auto *column = column_ref ? ColumnInfoOf(*column_ref, ctx) : nullptr;
	if (!one_column || !column || !column->ReadsTimestampNsRange()) {
		// Any other column, or one beside others: read as the read gives it (ReadValueSql), which no index serves.
		return EncodeSearchCondition(condition, ctx);
	}
	// Written over the stored value, sargable, with the read's range tested around it: as DuckDB answers on a NULL
	// row, its own answer (the condition over BoundReference(0), as a filter).
	auto over_ref = condition.Copy();
	ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
		over_ref, [](BoundColumnRefExpression &ref, unique_ptr<Expression> &child) {
			child = make_uniq<BoundReferenceExpression>(ref.GetReturnType(), 0);
		});
	bool keeps_null = false;
	if (!KeepsNullRow(context, std::move(over_ref), column_ref->GetReturnType(), keeps_null)) {
		return EncodeSearchCondition(condition, ctx);
	}
	auto stored = ctx;
	stored.timestamp_ns_as_stored = true;
	const auto column_sql = EncodeColumnRef(*column_ref, stored);
	if (!column_sql.supported) {
		return EncodeSearchCondition(condition, ctx);
	}
	auto result = EncodeSearchCondition(condition, stored);
	if (!result.sql.empty()) {
		result.sql = AroundTimestampNsRead(result.sql, column_sql.sql, keeps_null);
	}
	return result;
}

ExpressionEncodeResult FilterEncoder::EncodeValue(const Expression &expr, const ExpressionEncodeContext &ctx) {
	auto result = EncodeExpression(expr, ctx);
	if (result.supported) {
		SqlOperand operand;
		operand.sql = result.sql;
		operand.is_condition = EncodesAsSearchCondition(expr);
		operand.type = expr.GetReturnType();
		result.sql = ExpressionVocabulary::AsValue(operand);
	}
	return result;
}

//------------------------------------------------------------------------------
// Expression Encoding
//------------------------------------------------------------------------------

ExpressionEncodeResult FilterEncoder::EncodeExpression(const Expression &expr, const ExpressionEncodeContext &ctx) {
	// ColumnResolver's contract: with a resolver the scan's projection and PK
	// are unset, or the rowid paths would resolve a name behind it (review of
	// #477).
	D_ASSERT(!ctx.resolver || (ctx.column_ids.empty() && !ctx.HasPKInfo()));
	// Spec 076: constants register themselves in the sink as they are met, so
	// an expression refused halfway (a comparison whose other side does not
	// encode) would leave its parameters in the DECLARE line -- unused, and a
	// different text per value for nothing. Roll them back on refusal.
	const size_t mark = ctx.params ? ctx.params->params.size() : 0;
	auto result = EncodeExpressionImpl(expr, ctx);
	// Spec 094 D0: a superset where the caller takes the result as exact (a mandatory TableFilter, a MERGE's
	// condition, any parent but AND / OR) would lose rows: refused.
	if (result.supported && result.superset && !ctx.allow_superset) {
		result = {"", false};
	}
	if (!result.supported && ctx.params && ctx.params->params.size() > mark) {
		ctx.params->params.resize(mark);
	}
	return result;
}

ExpressionEncodeResult FilterEncoder::EncodeExpressionImpl(const Expression &expr, const ExpressionEncodeContext &ctx) {
	// Check recursion depth
	if (ctx.at_max_depth()) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeExpression: max depth reached");
		return {"", false};
	}

	MSSQL_FILTER_DEBUG_LOG(2, "EncodeExpression: type=%d class=%d", (int)expr.GetExpressionType(),
						   (int)expr.GetExpressionClass());

	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_COLUMN_REF:
		return EncodeColumnRef(expr.Cast<BoundColumnRefExpression>(), ctx);

	case ExpressionClass::BOUND_REF: {
		// Only inside an EXPRESSION_FILTER, where the combiner replaced the
		// filter column's reference with BoundReference(0) — the combiner
		// rejects multi-column expressions before pushing, so index 0 is the
		// filter's own column and anything else is unencodable.
		auto &ref = expr.Cast<BoundReferenceExpression>();
		if (ctx.filter_column && ref.Index() == 0) {
			return {*ctx.filter_column, true};
		}
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeExpression: BOUND_REF outside a filter context, not pushed");
		return {"", false};
	}

	case ExpressionClass::BOUND_CONSTANT:
		return EncodeConstant(expr.Cast<BoundConstantExpression>(), ctx);

	case ExpressionClass::BOUND_FUNCTION: {
		auto &func_expr = expr.Cast<BoundFunctionExpression>();
		if (BoundCastExpression::IsCast(expr)) {
			// Spec 060: the catalog reports MSSQL_VARCHAR(n) / MSSQL_NVARCHAR(n)
			// for string columns, and DuckDB reaches a plain VARCHAR overload
			// through the implicit no-op cast registered with those types. On the
			// server there is nothing to cast — the column already IS that string
			// — so encode straight through it. Without this arm the cast reads as
			// an unsupported expression, the filter stops being pushed, and the
			// whole column is fetched and filtered on the client instead.
			//
			// VARCHAR to VARCHAR only. A real conversion (INTEGER to VARCHAR) has
			// formatting semantics SQL Server need not reproduce, and stays
			// unpushed.
			const auto &target_type = BoundCastExpression::TargetType(func_expr);
			const auto &cast_child = BoundCastExpression::Child(func_expr);
			if (ExpressionVocabulary::IsTransparentCast(cast_child.GetReturnType(), target_type)) {
				return EncodeExpression(cast_child, ctx);
			}
			if (ctx.widening_casts) {
				const auto tsql_type = WideningCastType(cast_child.GetReturnType(), target_type);
				if (!tsql_type.empty()) {
					auto child_result = EncodeExpression(cast_child, ctx.child());
					if (!child_result.supported) {
						return child_result;
					}
					return {"CAST(" + child_result.sql + " AS " + tsql_type + ")", true};
				}
			}
			// A temporal cast is NOT stripped here. It is a free view only when the
			// surrounding operation is precision-insensitive (a date-part
			// extraction), and only for a naive-timestamp precision change — never
			// in a comparison, where dt::DATE / dt::TIME / dt::TIMESTAMPTZ change
			// which rows match. That narrow, provably-exact strip lives in
			// EncodeFunctionExpression for the date-part functions (spec 070 W1);
			// every other temporal cast falls through to the client filter net.
			MSSQL_FILTER_DEBUG_LOG(1, "EncodeExpression: cast %s -> %s not pushed",
								   cast_child.GetReturnType().ToString().c_str(), target_type.ToString().c_str());
			return {"", false};
		}
		// Comparisons and BETWEEN are BoundFunctionExpressions too (their
		// helper structs only accept that class), dispatched by expression
		// type, not class.
		if (BoundComparisonExpression::IsComparison(expr)) {
			return EncodeComparisonExpression(func_expr, ctx);
		}
		if (expr.GetExpressionType() == ExpressionType::COMPARE_BETWEEN) {
			return EncodeBetweenExpression(func_expr, ctx);
		}
		return EncodeFunctionExpression(func_expr, ctx);
	}

	case ExpressionClass::BOUND_CONJUNCTION:
		return EncodeConjunctionExpression(expr.Cast<BoundConjunctionExpression>(), ctx);

	case ExpressionClass::BOUND_OPERATOR:
		return EncodeOperatorExpression(expr.Cast<BoundOperatorExpression>(), ctx);

	case ExpressionClass::BOUND_CASE:
		return EncodeCaseExpression(expr.Cast<BoundCaseExpression>(), ctx);

	default:
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeExpression: unsupported expression class %d", (int)expr.GetExpressionClass());
		return {"", false};
	}
}

//! The child of a cast of a decimal product's factor to a DECIMAL of the same scale and no less width -- the value
//! unchanged --, else `arg`. Only a decimal or an integer the server holds in DuckDB's range
//! (ArithmeticOperandRefused's), and only a child the server computes in DuckDB's own type: a column, or a decimal
//! product (cast to DuckDB's type below). Not a `+ -`, whose sum the server types one digit wider than DuckDB (review
//! of #817: `(i + d) * r` would pass 38 digits there and round the scale).
static const Expression *ScaleKeepingCastChild(const Expression &arg) {
	if (!BoundCastExpression::IsCast(arg)) {
		return &arg;
	}
	const auto &cast_fn = arg.Cast<BoundFunctionExpression>();
	const auto &target = BoundCastExpression::TargetType(cast_fn);
	const auto &child = BoundCastExpression::Child(cast_fn);
	const auto &source = child.GetReturnType();
	if (BoundCastExpression::IsTryCast(cast_fn) || target.id() != LogicalTypeId::DECIMAL) {
		return &arg;
	}
	const auto child_class = child.GetExpressionClass();
	const bool decimal_product =
		child_class == ExpressionClass::BOUND_FUNCTION && !BoundCastExpression::IsCast(child) &&
		child.Cast<BoundFunctionExpression>().Function().GetName().GetIdentifierName() == "*" &&
		source.id() == LogicalTypeId::DECIMAL;
	if (child_class != ExpressionClass::BOUND_COLUMN_REF && child_class != ExpressionClass::BOUND_REF &&
		!decimal_product) {
		return &arg;
	}
	switch (source.id()) {
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
		break;
	default:
		return &arg;
	}
	uint8_t width;
	uint8_t scale;
	if (!source.GetDecimalProperties(width, scale) || scale != DecimalType::GetScale(target) ||
		width > DecimalType::GetWidth(target)) {
		return &arg;
	}
	return &child;
}

ExpressionEncodeResult FilterEncoder::EncodeFunctionExpression(const BoundFunctionExpression &expr,
															   const ExpressionEncodeContext &ctx) {
	const std::string &func_name = expr.Function().GetName().GetIdentifierName();
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeFunctionExpression: function=%s, args=%zu", func_name.c_str(),
						   expr.GetChildren().size());

	// Spec 094 P2 (D3): a spatial predicate of a column and a constant, as a superset (D0).
	ExpressionEncodeResult spatial;
	if (EncodeSpatialPredicate(expr, ctx, spatial)) {
		return spatial;
	}

	// Check for LIKE pattern functions (prefix, suffix, contains)
	if (IsLikePatternFunction(func_name)) {
		if (expr.GetChildren().size() >= 2) {
			return EncodeLikePattern(func_name, *expr.GetChildren()[0], *expr.GetChildren()[1], ctx);
		}
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeFunctionExpression: LIKE pattern function %s needs 2 args, got %zu",
							   func_name.c_str(), expr.GetChildren().size());
		return {"", false};
	}

	std::vector<const Expression *> args;
	for (const auto &child : expr.GetChildren()) {
		args.push_back(child.get());
	}
	if (func_name == "*" && args.size() == 2 && expr.GetReturnType().id() == LogicalTypeId::DECIMAL) {
		// #515, review of #817: DuckDB widens the factors of a decimal product to its result's width when their
		// internal types differ (DecimalMultiplyResolveTypes: BIGINT * DECIMAL(18,10) as DECIMAL(37,0) *
		// DECIMAL(37,10)), which on the server would pass 38 digits and round the scale. The factors as they are,
		// when the server keeps the product's scale with them: the same value, cast to DuckDB's type below.
		// At least one factor stays a decimal: two integers multiply as an integer on the server, which overflows at
		// 2^31 where DuckDB's DECIMAL(18, 0) does not (review of #817: `CAST(qty AS DECIMAL(18,0)) * price`).
		const Expression *factors[2] = {ScaleKeepingCastChild(*args[0]), ScaleKeepingCastChild(*args[1])};
		if ((factors[0] != args[0] || factors[1] != args[1]) &&
			(factors[0]->GetReturnType().id() == LogicalTypeId::DECIMAL ||
			 factors[1]->GetReturnType().id() == LogicalTypeId::DECIMAL) &&
			mssql::ServerKeepsScale("*", factors[0]->GetReturnType(), factors[1]->GetReturnType())) {
			args = {factors[0], factors[1]};
		}
	}
	std::vector<LogicalType> arg_types;
	for (const auto *arg : args) {
		arg_types.push_back(arg->GetReturnType());
	}
	std::string why;
	const FunctionMapping *mapping =
		ExpressionVocabulary::FunctionFor(func_name, arg_types, why, ctx.division_by_zero_errors);
	if (!mapping) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeFunctionExpression: %s", why.c_str());
		return {"", false};
	}

	// Encode all arguments
	auto child_ctx = ctx.child();
	const bool datepart = ExpressionVocabulary::IsDatePartFunction(func_name);
	std::vector<std::string> encoded_args;
	for (const Expression *arg : args) {
		// Spec 070 W1: strip the implicit precision cast DuckDB puts over a
		// DATETIME2 column when a date-part function takes it (year() takes
		// TIMESTAMP, the column is TIMESTAMP_NS). SQL Server's YEAR([col])
		// applies to the column's own DATETIME2 and the extraction is invariant
		// to the sub-second precision the cast changed, so encoding the cast's
		// child directly is exact. The ONLY place a temporal cast is stripped.
		if (datepart && BoundCastExpression::IsCast(*arg)) {
			const auto &cast_fn = arg->Cast<BoundFunctionExpression>();
			const auto &cast_child = BoundCastExpression::Child(cast_fn);
			if (ExpressionVocabulary::IsNaiveTimestampCast(cast_child.GetReturnType(),
														   BoundCastExpression::TargetType(cast_fn))) {
				arg = &cast_child;
			}
		}
		auto result = EncodeValueExpression(*arg, child_ctx);
		if (!result.supported) {
			MSSQL_FILTER_DEBUG_LOG(1, "EncodeFunctionExpression: argument encoding failed for %s", func_name.c_str());
			return {"", false};
		}
		if (func_name == "+" || func_name == "-" || func_name == "*") {
			// A money column computed in the DECIMAL DuckDB reads it as, not in money (#653; `/` is not mapped).
			const auto *column = ColumnInfoOf(*arg, ctx);
			if (column) {
				result.sql =
					ExpressionVocabulary::ArithmeticOperand(result.sql, arg->GetReturnType(), column->sql_type_name);
			}
		}
		encoded_args.push_back(result.sql);
	}

	std::string sql = ExpressionVocabulary::ApplyFunction(*mapping, encoded_args);
	if (func_name == "*" && expr.GetReturnType().id() == LogicalTypeId::DECIMAL) {
		// #515: a decimal product is the server's one digit wider, and DuckDB caps it at DECIMAL(18): cast to DuckDB's
		// type, the same value and the same overflow (mssql_decimal_arithmetic).
		sql = ExpressionVocabulary::Cast(sql, DecimalDeclaration(expr.GetReturnType()));
	}
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeFunctionExpression: encoded %s -> %s", func_name.c_str(), sql.c_str());
	return {sql, true};
}

//===----------------------------------------------------------------------===//
// Spec 094 P1 (D2): a vector distance compared with a constant, as a superset (D0)
//===----------------------------------------------------------------------===//

namespace {

//! A double for the server: a `float` parameter (exact), or its 17-digit literal.
std::string DoubleOperand(double value, const ExpressionEncodeContext &ctx) {
	const auto literal =
		codec::FormatSqlLiteral(Value::DOUBLE(value), LogicalType::DOUBLE, codec::LiteralContext::Filter);
	if (ctx.params && ctx.params->params.size() < SqlParamSet::MAX_PARAMS) {
		return "@" + ctx.params->Add("float", literal, Value::DOUBLE(value));
	}
	return literal;
}

//! One argument of the distance: a float32 vector(n) column of the scan, or a constant FLOAT[n].
struct DistanceOperand {
	std::string sql;
	bool is_column = false;
	VectorConstantFacts facts;	// a constant's
};

bool EncodeDistanceOperand(const Expression &arg, idx_t dimensions, const ExpressionEncodeContext &ctx,
						   DistanceOperand &out) {
	if (arg.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		const auto &value = arg.Cast<BoundConstantExpression>().GetValue();
		if (!VectorConstantFactsOf(value, out.facts)) {
			return false;
		}
		const auto declaration = "vector(" + std::to_string(dimensions) + ")";
		const auto literal = codec::sql_vector::FormatLiteral(value, "");
		if (ctx.params && ctx.params->params.size() < SqlParamSet::MAX_PARAMS) {
			out.sql = "@" + ctx.params->Add(declaration, literal, value);
		} else {
			out.sql = "CAST(" + literal + " AS " + declaration + ")";
		}
		out.is_column = false;
		return true;
	}
	const auto cls = arg.GetExpressionClass();
	if (cls != ExpressionClass::BOUND_COLUMN_REF && cls != ExpressionClass::BOUND_REF) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeDistanceOperand: class %d (%s)", (int)cls, arg.ToString().c_str());
		return false;
	}
	// A float32 vector(n) only: a float16 one is refused against a float32 q (42243) and is off by its
	// rounding against a float16 one (X1d).
	const auto *column = ColumnInfoOf(arg, ctx);
	if (!column || StringUtil::Lower(column->sql_type_name) != "vector" || column->scale != 0) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeDistanceOperand: column %s type '%s' scale %d", arg.ToString().c_str(),
							   column ? column->sql_type_name.c_str() : "?", column ? (int)column->scale : -1);
		return false;
	}
	auto column_ctx = ctx.child();
	column_ctx.vector_operand = true;
	auto encoded = EncodeValueExpression(arg, column_ctx);
	if (!encoded.supported) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeDistanceOperand: column %s not rendered", arg.ToString().c_str());
		return false;
	}
	out.sql = encoded.sql;
	out.is_column = true;
	return true;
}

//! The bound side of the comparison as a double; false for anything but a non-NULL numeric constant.
bool ThresholdOf(const Expression &constant_side, double &threshold) {
	if (constant_side.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return false;
	}
	const auto &value = constant_side.Cast<BoundConstantExpression>().GetValue();
	if (value.IsNull() || !value.type().IsNumeric()) {
		return false;
	}
	const auto as_double = value.DefaultTryCastAs(LogicalType::DOUBLE, nullptr, true);
	if (!as_double) {
		return false;
	}
	threshold = as_double->GetValue<double>();
	return std::isfinite(threshold);
}

}  // namespace

bool FilterEncoder::EncodeDistanceComparison(const Expression &distance_side, ExpressionType comparison,
											 const Expression &constant_side, const ExpressionEncodeContext &ctx,
											 ExpressionEncodeResult &result) {
	VectorDistanceCall call;
	if (!MatchVectorDistanceCall(distance_side, call)) {
		return false;
	}
	// From here on the comparison is a distance's: refused unless every step below takes it (the generic
	// path has no mapping for it either).
	result = {"", false};
	const auto refuse = [&](const char *why) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeDistanceComparison: %s", why);
		return true;
	};
	if (!ctx.vector_pushdown) {
		return refuse("mssql_vector_pushdown is off, or the catalog reads a vector as text");
	}
	// Only the ordered comparisons have a superset form: `=` / `<>` against DuckDB's NaN (a zero vector's
	// cosine) and the server's 1.0 have none (D2).
	bool upper;
	switch (comparison) {
	case ExpressionType::COMPARE_LESSTHAN:
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		upper = true;
		break;
	case ExpressionType::COMPARE_GREATERTHAN:
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		upper = false;
		break;
	default:
		return refuse("not an ordered comparison");
	}
	double threshold;
	if (!ThresholdOf(constant_side, threshold)) {
		return refuse("the threshold is not a numeric constant");
	}
	// The dot product is VECTOR_DISTANCE('dot') negated: `ip < r` is `dot > -r`.
	std::string op;
	ExpressionType server_comparison = comparison;
	if (call.negated) {
		server_comparison = FlipComparisonExpression(comparison);
		threshold = -threshold;
		upper = !upper;
	}
	if (!GetComparisonOperator(server_comparison, op)) {
		return refuse("no operator");
	}
	// A euclidean distance is never negative: a negative threshold is all rows or none, nothing to push.
	if (call.metric == VectorMetric::Euclidean && threshold < 0) {
		return refuse("a negative euclidean threshold");
	}

	const auto mark = ctx.params ? ctx.params->params.size() : 0;
	const auto rollback = [&](const char *why) {
		if (ctx.params && ctx.params->params.size() > mark) {
			ctx.params->params.resize(mark);
		}
		return refuse(why);
	};
	DistanceOperand left;
	DistanceOperand right;
	if (!EncodeDistanceOperand(*call.left, call.dimensions, ctx, left) ||
		!EncodeDistanceOperand(*call.right, call.dimensions, ctx, right)) {
		return rollback("an argument is neither a float32 vector column nor a constant FLOAT[n]");
	}
	if (!left.is_column && !right.is_column) {
		return rollback("two constants (DuckDB folds them)");
	}
	const VectorConstantFacts *q = !left.is_column ? &left.facts : !right.is_column ? &right.facts : nullptr;
	VectorGuard guard;
	if (!VectorGuardFor(call.metric, call.dimensions, q, guard)) {
		return rollback("the constant lies outside the range the server computes as DuckDB");
	}

	// The guard: a row whose largest magnitude lies outside [lo, hi] is kept, not computed (X1c: 8115, or a
	// cosine of 1.0 / 0.0). VECTOR_NORM(norminf) never fails.
	const auto lo = guard.lo > 0 ? DoubleOperand(guard.lo, ctx) : std::string();
	const auto hi = DoubleOperand(guard.hi, ctx);
	std::string null_tests;
	std::string inside;
	for (const auto *operand : {&left, &right}) {
		if (!operand->is_column) {
			continue;
		}
		null_tests += " WHEN " + operand->sql + " IS NULL THEN 0";
		const auto norm = "VECTOR_NORM(" + operand->sql + ", 'norminf')";
		const auto range = lo.empty() ? norm + " <= " + hi : norm + " BETWEEN " + lo + " AND " + hi;
		inside += inside.empty() ? range : " AND " + range;
	}
	const auto distance =
		std::string("VECTOR_DISTANCE('") + VectorMetricName(call.metric) + "', " + left.sql + ", " + right.sql + ")";
	// The server's double arithmetic of the bound adds a few of its own roundings: these terms widen it.
	const double slack = std::ldexp(1.0, -40);
	const double u = FLOAT32_UNIT_ROUNDOFF;
	// Every number of the condition first: one that is not finite (a threshold near DBL_MAX, squared) is not
	// sent -- a literal of it cannot be written, and nothing is to be gained from it.
	double threshold_term = 0;	// cosine: the widened threshold; dot / euclidean: the constant part
	double k = 0;				// dot / euclidean: the factor of the norms' term
	double under = 0;			// euclidean: the absolute term
	switch (call.metric) {
	case VectorMetric::Cosine: {
		const double bound = CosineBound(call.dimensions) * (1 + slack);
		threshold_term =
			upper ? std::nextafter(threshold + bound, HUGE_VAL) : std::nextafter(threshold - bound, -HUGE_VAL);
		break;
	}
	case VectorMetric::Dot: {
		const double bound = UnderflowTerm(call.dimensions) * (1 + slack);
		threshold_term =
			upper ? std::nextafter(threshold + bound, HUGE_VAL) : std::nextafter(threshold - bound, -HUGE_VAL);
		k = DotFactor(call.dimensions) * (1 + slack);
		break;
	}
	case VectorMetric::Euclidean: {
		// On the squares, each side's float32 square root undone: d < r gives S < r^2 / (1 - u)^2, the
		// server's S within k (|a| + |b|)^2 + U of it, its d^2 within (1 + u)^2 of S (and the mirror for >).
		const double r2 = threshold * threshold;
		threshold_term = upper ? r2 * (1 + u) * (1 + u) / ((1 - u) * (1 - u)) * (1 + slack)
							   : r2 * (1 - u) * (1 - u) / ((1 + u) * (1 + u)) * (1 - slack);
		const double grow = upper ? (1 + u) * (1 + u) * (1 + slack) : 1 + slack;
		k = SquaredEuclideanFactor(call.dimensions) * grow;
		under = UnderflowTerm(call.dimensions) * grow;
		break;
	}
	}
	if (!std::isfinite(threshold_term) || !std::isfinite(k) || !std::isfinite(under)) {
		return rollback("a bound of the condition is not finite");
	}
	// Upper bounds of |a| and |b|: a constant's norm from its elements; a column's sqrt(n) |v|inf, which
	// VECTOR_NORM(norminf) gives exactly and never fails (the server's norm2 can overflow, X1c, and may
	// underflow, which would shrink the bound).
	const double root_n = std::nextafter(std::sqrt(static_cast<double>(call.dimensions)), HUGE_VAL);
	std::string root_n_sql;
	const auto norm = [&](const DistanceOperand &operand) {
		if (!operand.is_column) {
			return DoubleOperand(operand.facts.norm2 * (1 + slack), ctx);
		}
		if (root_n_sql.empty()) {
			root_n_sql = DoubleOperand(root_n, ctx);
		}
		return root_n_sql + " * VECTOR_NORM(" + operand.sql + ", 'norminf')";
	};
	std::string condition;
	switch (call.metric) {
	case VectorMetric::Cosine:
		condition = distance + op + DoubleOperand(threshold_term, ctx);
		break;
	case VectorMetric::Dot:
		// |DuckDB - server| <= k |a| |b| + U.
		condition = distance + op + DoubleOperand(threshold_term, ctx) + (upper ? " + " : " - ") +
					DoubleOperand(k, ctx) + " * " + norm(left) + " * " + norm(right);
		break;
	case VectorMetric::Euclidean: {
		const auto sign = upper ? " + " : " - ";
		condition = "SQUARE(" + distance + ")" + op + DoubleOperand(threshold_term, ctx) + sign +
					DoubleOperand(k, ctx) + " * SQUARE(" + norm(left) + " + " + norm(right) + ")" + sign +
					DoubleOperand(under, ctx);
		break;
	}
	}
	// A CASE, not AND / OR: the server does not promise to short-circuit those, and the distance must not be
	// computed outside the guard.
	result.sql =
		"(CASE" + null_tests + " WHEN NOT (" + inside + ") THEN 1 WHEN " + condition + " THEN 1 ELSE 0 END = 1)";
	result.supported = true;
	result.superset = true;
	MSSQL_FILTER_DEBUG_LOG(1, "EncodeDistanceComparison: superset %s", result.sql.c_str());
	return true;
}

//===----------------------------------------------------------------------===//
// Spec 094 P2 (D3): a spatial predicate of a column and a constant, as a superset (D0)
//===----------------------------------------------------------------------===//

namespace {

//! The expression under DuckDB's casts between GEOMETRY types, which change only the CRS (a geography column,
//! GEOMETRY('OGC:CRS84'), against a constant of none): the shape is the same, and every predicate here ignores
//! the CRS, as DuckDB does.
const Expression &UnderCrsCasts(const Expression &expr) {
	const Expression *current = &expr;
	while (current->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION && BoundCastExpression::IsCast(*current)) {
		const auto &child = BoundCastExpression::Child(current->Cast<BoundFunctionExpression>());
		if (current->GetReturnType().id() != LogicalTypeId::GEOMETRY ||
			child.GetReturnType().id() != LogicalTypeId::GEOMETRY) {
			break;
		}
		current = &child;
	}
	return *current;
}

//! A constant GEOMETRY's 2D extent; false for NULL, EMPTY, a WKB DuckDB cannot read, or a non-finite extent --
//! nothing to compare with, so nothing is pushed (D3).
bool ExtentOfConstant(const Expression &expr, GeometryExtent &extent) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return false;
	}
	const auto &value = expr.Cast<BoundConstantExpression>().GetValue();
	if (value.IsNull() || value.type().id() != LogicalTypeId::GEOMETRY) {
		return false;
	}
	const auto &wkb = StringValue::Get(value);
	extent = GeometryExtent::Empty();
	try {
		Geometry::GetExtent(string_t(wkb.data(), static_cast<uint32_t>(wkb.size())), extent);
	} catch (std::exception &) {
		return false;
	}
	return extent.HasXY();
}

}  // namespace

bool FilterEncoder::IsSpatialSupersetPredicate(const std::string &lower_name, bool &within_distance) {
	SpatialPredicate predicate;
	if (!SpatialPredicateOf(lower_name, predicate)) {
		return false;
	}
	within_distance = predicate == SpatialPredicate::WithinDistance;
	return true;
}

bool FilterEncoder::EncodeSpatialPredicate(const BoundFunctionExpression &expr, const ExpressionEncodeContext &ctx,
										   ExpressionEncodeResult &result) {
	SpatialPredicate predicate;
	if (!SpatialPredicateOf(StringUtil::Lower(expr.Function().GetName().GetIdentifierName()), predicate)) {
		return false;
	}
	const auto &children = expr.GetChildren();
	const idx_t arity = predicate == SpatialPredicate::WithinDistance ? 3 : 2;
	if (children.size() != arity || children[0]->GetReturnType().id() != LogicalTypeId::GEOMETRY ||
		children[1]->GetReturnType().id() != LogicalTypeId::GEOMETRY) {
		return false;
	}
	// From here on the call is a spatial predicate's: refused unless every step below takes it (the generic path
	// has no mapping for it either).
	result = {"", false};
	const auto refuse = [&](const char *why) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeSpatialPredicate: %s", why);
		return true;
	};
	if (!ctx.spatial_pushdown) {
		return refuse("mssql_spatial_pushdown is off");
	}
	// One side a column of the scan, the other a constant, in either order: every predicate here implies the
	// envelopes meet whichever side is which.
	const auto &first = UnderCrsCasts(*children[0]);
	const auto &second = UnderCrsCasts(*children[1]);
	const bool first_constant = first.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT;
	const auto &column_side = first_constant ? second : first;
	const auto &constant_side = first_constant ? first : second;
	GeometryExtent extent;
	if (!ExtentOfConstant(constant_side, extent)) {
		return refuse("no constant with a finite extent (NULL, EMPTY, unreadable, or two columns)");
	}
	const auto cls = column_side.GetExpressionClass();
	if (cls != ExpressionClass::BOUND_COLUMN_REF && cls != ExpressionClass::BOUND_REF) {
		return refuse("the other side is not a column");
	}
	const auto *column = ColumnInfoOf(column_side, ctx);
	const auto type_name = column ? StringUtil::Lower(column->sql_type_name) : std::string();
	if (type_name != "geometry" && type_name != "geography") {
		return refuse("not a geometry / geography column");
	}
	double x0 = extent.x_min;
	double y0 = extent.y_min;
	double x1 = extent.x_max;
	double y1 = extent.y_max;
	if (predicate == SpatialPredicate::WithinDistance) {
		double d;
		if (!ThresholdOf(*children[2], d) || d < 0) {
			return refuse("ST_DWithin's distance is not a finite, non-negative constant");
		}
		// The distance between two shapes is at least their envelopes' L-infinity gap, so the extent grown by d
		// on each side is met by every row within d. Grown a little more, by a margin relative to the
		// coordinates: DuckDB's distance is computed in doubles (the spatial extension's own), and a row it keeps
		// at d by a rounding must not fall outside the box by another.
		const double scale = std::max({std::fabs(x0), std::fabs(x1), std::fabs(y0), std::fabs(y1), d, 1.0});
		const double grow = d + scale * std::ldexp(1.0, -40);
		x0 -= grow;
		y0 -= grow;
		x1 += grow;
		y1 += grow;
		if (!std::isfinite(x0) || !std::isfinite(y0) || !std::isfinite(x1) || !std::isfinite(y1)) {
			return refuse("ST_DWithin's grown extent is not finite");
		}
	}

	const auto mark = ctx.params ? ctx.params->params.size() : 0;
	auto column_ctx = ctx.child();
	column_ctx.spatial_operand = true;
	auto encoded = EncodeValueExpression(column_side, column_ctx);
	if (!encoded.supported) {
		if (ctx.params && ctx.params->params.size() > mark) {
			ctx.params->params.resize(mark);
		}
		return refuse("the column is not rendered");
	}
	const auto &g = encoded.sql;
	const bool geography = type_name == "geography";
	// The row's envelope, computed once, in a scalar subquery. The envelope's corner points 1 and 3 are opposite;
	// which is the lower one is not documented, so each bound is compared through both (X4: the order-free form,
	// 1.7x the CPU of trusting the order measured).
	const std::string e = "[__mssql_env].[e]";
	const auto corner = [&](int point, const char *axis) {
		return e + ".STPointN(" + std::to_string(point) + ").ST" + axis;
	};
	const auto px0 = DoubleOperand(x0, ctx);
	const auto py0 = DoubleOperand(y0, ctx);
	const auto px1 = DoubleOperand(x1, ctx);
	const auto py1 = DoubleOperand(y1, ctx);
	const auto meets = "(" + corner(1, "X") + " <= " + px1 + " OR " + corner(3, "X") + " <= " + px1 + ") AND (" +
					   corner(1, "X") + " >= " + px0 + " OR " + corner(3, "X") + " >= " + px0 + ") AND (" +
					   corner(1, "Y") + " <= " + py1 + " OR " + corner(3, "Y") + " <= " + py1 + ") AND (" +
					   corner(1, "Y") + " >= " + py0 + " OR " + corner(3, "Y") + " >= " + py0 + ")";
	// An invalid shape, which the server's methods refuse (6522 / 24144, X2), is let through for DuckDB to
	// decide; a NULL or EMPTY shape's envelope has no corners, so it is not (every predicate here is false or NULL
	// for it in DuckDB). A CASE, not AND / OR: the server does not promise to short-circuit those -- and in a
	// WHERE it may still evaluate a WHEN's own method for a row an earlier WHEN decided (measured: STGeometryType
	// on an invalid geography, 24144), so every method that refuses an invalid shape is inside the subquery,
	// which it evaluates only for the rows that reach it. STX / Long / Lat and STIsValid refuse none.
	std::string sql = "(CASE WHEN " + g + ".STIsValid() = 0 THEN 1";
	// A point is compared by its coordinates, the stored doubles DuckDB reads: an envelope costs 8x the CPU for
	// a geometry point, 4x for a geography one (X4). STX / Lat are NULL for any other shape.
	const auto x = geography ? g + ".Long" : g + ".STX";
	const auto y = geography ? g + ".Lat" : g + ".STY";
	sql += " WHEN " + y + " IS NOT NULL THEN CASE WHEN " + x + " >= " + px0 + " AND " + x + " <= " + px1 + " AND " + y +
		   " >= " + py0 + " AND " + y + " <= " + py1 + " THEN 1 ELSE 0 END";
	const auto envelope_test = [&](const std::string &shape) {
		return "(SELECT CASE WHEN " + meets + " THEN 1 ELSE 0 END FROM (SELECT " + shape +
			   ".STEnvelope() AS [e]) AS [__mssql_env]) = 1";
	};
	if (!geography) {
		sql += " WHEN " + envelope_test(g) + " THEN 1 ELSE 0 END = 1)";
	} else {
		// A geography in its planar form, longitude / latitude as DuckDB reads it (GEOMETRY('OGC:CRS84'), owner
		// 2026-11-24) -- its own envelope methods are geodesic. A FullGlobe has none (24303): not sent, DuckDB reads
		// it as NULL. A shape valid on the sphere can be invalid in the plane -- a multipolygon across the
		// antimeridian, whose parts overlap there (24409) -- where STEnvelope fails (24144): let through, the
		// envelope a subquery deeper, evaluated only for a planar form that is valid (review of P2a).
		const std::string planar = "[__mssql_pl].[p]";
		sql += " WHEN (SELECT CASE WHEN " + planar + ".STIsValid() = 0 THEN 1 WHEN " + envelope_test(planar) +
			   " THEN 1 ELSE 0 END FROM (SELECT CASE WHEN " + g + ".STGeometryType() = 'FullGlobe' THEN NULL ELSE " +
			   "geometry::STGeomFromWKB(" + g +
			   ".STAsBinary(), 0) END AS [p]) AS [__mssql_pl]) = 1 THEN 1 ELSE 0 END = 1)";
	}
	result.sql = sql;
	result.supported = true;
	result.superset = true;
	MSSQL_FILTER_DEBUG_LOG(1, "EncodeSpatialPredicate: superset %s", result.sql.c_str());
	return true;
}

//===----------------------------------------------------------------------===//
// #515: a year compared with constants, as a range on the column
//===----------------------------------------------------------------------===//

namespace {

//! `year(x)` (or `date_part('year', x)`) of a date / datetime / smalldatetime / datetime2 / datetimeoffset column of
//! the scan: the column's expression -- DuckDB's precision cast over a datetime2 stripped, as for any date part -- and
//! its years. DuckDB's own MonotonePreimageRule already turns `year(x) <op> c` into a range for a DATE / TIMESTAMP
//! column; what reaches here is the rest: `extract(year …)`, a datetime2 read as TIMESTAMP_MS / TIMESTAMP_NS, and a
//! datetimeoffset (ICU's year, which the rule does not take).
bool YearCallOf(const Expression &expr, const ExpressionEncodeContext &ctx, const Expression *&column_expr,
				YearColumn &column) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	const auto &fn = expr.Cast<BoundFunctionExpression>();
	const auto name = StringUtil::Lower(fn.Function().GetName().GetIdentifierName());
	const auto &children = fn.GetChildren();
	const Expression *arg = nullptr;
	bool rounded = false;
	if (name == "year" && children.size() == 1) {
		arg = children[0].get();
	} else if ((name == "date_part" || name == "datepart") && children.size() == 2 &&
			   children[0]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		const auto &part = children[0]->Cast<BoundConstantExpression>().GetValue();
		DatePartSpecifier specifier;
		if (part.IsNull() || part.type().id() != LogicalTypeId::VARCHAR ||
			!TryGetDatePartSpecifier(StringValue::Get(part), specifier) || specifier != DatePartSpecifier::YEAR) {
			return false;
		}
		arg = children[1].get();
	} else {
		return false;
	}
	if (BoundCastExpression::IsCast(*arg)) {
		const auto &cast_fn = arg->Cast<BoundFunctionExpression>();
		const auto &cast_child = BoundCastExpression::Child(cast_fn);
		const auto &source = cast_child.GetReturnType();
		const auto &target = BoundCastExpression::TargetType(cast_fn);
		// TIMESTAMP_NS to TIMESTAMP rounds: YearColumn::rounds_from_nanoseconds moves the bounds with it.
		const bool rounds = source.id() == LogicalTypeId::TIMESTAMP_NS && target.id() == LogicalTypeId::TIMESTAMP;
		if (!rounds && !ExpressionVocabulary::IsNaiveTimestampCast(source, target)) {
			return false;
		}
		rounded = rounds;
		arg = &cast_child;
	}
	const auto *info = ColumnRefInfo(*arg, ctx);
	// A datetimeoffset's year (ICU's, over the TIMESTAMP WITH TIME ZONE itself) is the session TimeZone's: its bounds
	// need the query's context.
	if (!info || !YearColumnOf(*info, ctx.client_context, column)) {
		return false;
	}
	if (!rounded) {
		// date_part / extract bind TIMESTAMP_NS itself and truncate: the year of the stored value, midnight bounds.
		column.rounds_from_nanoseconds = false;
	}
	column_expr = arg;
	return true;
}

//! A non-NULL integer constant.
bool YearConstantOf(const Expression &expr, int64_t &out) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return false;
	}
	const auto &value = expr.Cast<BoundConstantExpression>().GetValue();
	if (value.IsNull() || !value.type().IsIntegral()) {
		return false;
	}
	const auto as_bigint = value.DefaultTryCastAs(LogicalType::BIGINT, nullptr, true);
	if (!as_bigint) {
		return false;
	}
	out = as_bigint->GetValue<int64_t>();
	return true;
}

//! The column within the years, its bounds declared as the column is (midnight is exact in each declaration).
bool EncodeYearSpans(const Expression &column_expr, const YearColumn &column, const std::vector<YearSpan> &spans,
					 const ExpressionEncodeContext &ctx, ExpressionEncodeResult &out) {
	auto column_ctx = ctx.child();
	const auto column_sql = EncodeValueExpression(column_expr, column_ctx);
	if (!column_sql.supported) {
		return false;
	}
	const auto bound = [&](const Value &value) -> std::string {
		const auto literal = ExpressionVocabulary::ValueToSQLLiteral(value, value.type());
		if (ctx.params && ctx.params->params.size() < SqlParamSet::MAX_PARAMS) {
			return "@" + ctx.params->Add(column.declaration, literal, value);
		}
		return "CAST(" + literal + " AS " + column.declaration + ")";
	};
	std::string sql;
	if (!YearSpansSql(column, column_sql.sql, spans, bound, sql)) {
		return false;
	}
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeYearSpans: %s", sql.c_str());
	out = {sql, true};
	return true;
}

//! `year(x) <comparison> c`.
bool EncodeYearComparison(const Expression &year_side, ExpressionType comparison, const Expression &constant_side,
						  const ExpressionEncodeContext &ctx, ExpressionEncodeResult &out) {
	const Expression *column_expr = nullptr;
	YearColumn column;
	int64_t constant;
	std::vector<YearSpan> spans;
	return YearCallOf(year_side, ctx, column_expr, column) && YearConstantOf(constant_side, constant) &&
		   YearSpansOf(comparison, constant, spans) && EncodeYearSpans(*column_expr, column, spans, ctx, out);
}

}  // namespace

ExpressionEncodeResult FilterEncoder::EncodeComparisonExpression(const BoundFunctionExpression &expr,
																 const ExpressionEncodeContext &ctx) {
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeComparisonExpression: type=%d", (int)expr.GetExpressionType());

	const auto &left = BoundComparisonExpression::Left(expr);
	const auto &right = BoundComparisonExpression::Right(expr);

	// Spec 094 P1: a vector distance against a constant, a superset (D0).
	ExpressionEncodeResult distance_result;
	if (EncodeDistanceComparison(left, expr.GetExpressionType(), right, ctx, distance_result) ||
		EncodeDistanceComparison(right, FlipComparisonExpression(expr.GetExpressionType()), left, ctx,
								 distance_result)) {
		return distance_result;
	}

	// #515: a year against a constant, as a range on the column (an index on it is sought).
	ExpressionEncodeResult year_result;
	if (EncodeYearComparison(left, expr.GetExpressionType(), right, ctx, year_result) ||
		EncodeYearComparison(right, FlipComparisonExpression(expr.GetExpressionType()), left, ctx, year_result)) {
		return year_result;
	}

	// Check for rowid equality: rowid = value (Spec 001-pk-rowid-semantics)
	if (expr.GetExpressionType() == ExpressionType::COMPARE_EQUAL && ctx.HasPKInfo()) {
		// Check if left is rowid and right is constant
		if (IsRowidColumn(left, ctx)) {
			MSSQL_FILTER_DEBUG_LOG(2, "EncodeComparisonExpression: detected rowid = value");
			return EncodeRowidEquality(right, ctx);
		}
		// Check if right is rowid and left is constant (value = rowid)
		if (IsRowidColumn(right, ctx)) {
			MSSQL_FILTER_DEBUG_LOG(2, "EncodeComparisonExpression: detected value = rowid");
			return EncodeRowidEquality(left, ctx);
		}
	}

	// Get the comparison operator
	std::string op;
	if (!GetComparisonOperator(expr.GetExpressionType(), op)) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeComparisonExpression: unsupported comparison type %d",
							   (int)expr.GetExpressionType());
		return {"", false};
	}

	if (!LossyOperandsPushable(left, {&right}, ctx) && !LossyOperandsPushable(right, {&left}, ctx)) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeComparisonExpression: a lossy-read column against another value");
		return {"", false};
	}
	// #639: a uniqueidentifier's order is not DuckDB's: only its equality is sent (a binary's every
	// comparison is, in DuckDB's terms: ComparisonSql).
	if (!ServerComparesLike(left.GetReturnType(), expr.GetExpressionType())) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeComparisonExpression: the server orders %s otherwise",
							   left.GetReturnType().ToString().c_str());
		return {"", false};
	}
	if (!StringOperandsShareCollation(left, {&right}, ctx)) {  // #635
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeComparisonExpression: string columns of two collations (468)");
		return {"", false};
	}

	// #426: a time(7) / datetimeoffset(7) column against a constant, as DuckDB
	// compares the value it reads.
	for (int side = 0; side < 2; side++) {
		const auto &column_expr = side == 0 ? left : right;
		const auto &constant_expr = side == 0 ? right : left;
		const auto column = ColumnRefInfo(column_expr, ctx);
		if (!IsTruncatedReadColumn(column) || constant_expr.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			continue;
		}
		auto column_ctx = ctx.child();
		auto column_result = EncodeValueExpression(column_expr, column_ctx);
		std::string sql;
		if (!column_result.supported ||
			!TruncatedReadComparison(
				column_result.sql,
				side == 0 ? expr.GetExpressionType() : FlipComparisonExpression(expr.GetExpressionType()),
				constant_expr.Cast<BoundConstantExpression>().GetValue(), ctx, *column, sql)) {
			return {"", false};
		}
		return {sql, true};
	}

	// Encode left and right sides
	// Spec 076: a constant on one side is declared from the column on the other.
	auto left_ctx = ctx.child();
	left_ctx.constant_peer = ColumnInfoOf(right, ctx);
	// #426: as seen from the column -- `5 < k` is `k > 5`.
	left_ctx.constant_comparison = FlipComparisonExpression(expr.GetExpressionType());
	auto right_ctx = ctx.child();
	right_ctx.constant_peer = ColumnInfoOf(left, ctx);
	right_ctx.constant_comparison = expr.GetExpressionType();
	auto left_result = EncodeValueExpression(left, left_ctx);
	if (!left_result.supported) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeComparisonExpression: left side encoding failed");
		return {"", false};
	}

	auto right_result = EncodeValueExpression(right, right_ctx);
	if (!right_result.supported) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeComparisonExpression: right side encoding failed");
		return {"", false};
	}

	std::string sql =
		ComparisonSql(left.GetReturnType(), expr.GetExpressionType(), op, left_result.sql, right_result.sql);
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeComparisonExpression: encoded -> %s", sql.c_str());
	return {sql, true};
}

ExpressionEncodeResult FilterEncoder::EncodeOperatorExpression(const BoundOperatorExpression &expr,
															   const ExpressionEncodeContext &ctx) {
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeOperatorExpression: type=%d, children=%zu", (int)expr.GetExpressionType(),
						   expr.GetChildren().size());

	// Handle NOT operator
	if (expr.GetExpressionType() == ExpressionType::OPERATOR_NOT) {
		if (expr.GetChildren().size() != 1) {
			return {"", false};
		}
		auto child_ctx = ctx.child();
		// NOT negates a predicate: its operand is itself predicate position, so a
		// bare bit child (`NOT flag`) becomes `NOT ([flag] = 1)`, not `NOT [flag]`.
		auto child_result = EncodeSearchCondition(*expr.GetChildren()[0], child_ctx);
		if (!child_result.supported) {
			return {"", false};
		}
		return {ExpressionVocabulary::Not(child_result.sql), true};
	}

	// Handle IS NULL / IS NOT NULL operators
	if (expr.GetExpressionType() == ExpressionType::OPERATOR_IS_NULL) {
		if (expr.GetChildren().size() != 1) {
			return {"", false};
		}
		auto child_ctx = ctx.child();
		child_ctx.null_test_operand = true;
		auto child_result = EncodeValueExpression(*expr.GetChildren()[0], child_ctx);
		if (!child_result.supported) {
			return {"", false};
		}
		return {ExpressionVocabulary::IsNull(child_result.sql, false), true};
	}

	if (expr.GetExpressionType() == ExpressionType::OPERATOR_IS_NOT_NULL) {
		if (expr.GetChildren().size() != 1) {
			return {"", false};
		}
		auto child_ctx = ctx.child();
		child_ctx.null_test_operand = true;
		auto child_result = EncodeValueExpression(*expr.GetChildren()[0], child_ctx);
		if (!child_result.supported) {
			return {"", false};
		}
		return {ExpressionVocabulary::IsNull(child_result.sql, true), true};
	}

	// IN arrives here as an operator expression whenever the filter combiner
	// did not turn it into a table filter: always for NOT IN, which DuckDB
	// binds as NOT over COMPARE_IN (the NOT case above wraps this one; there
	// is no NotInFilter, issue #366), and for IN whose operand is not a bare
	// column. COMPARE_NOT_IN is rendered too, should a plan ever carry it.
	// Children: [0] the operand, [1..] the list. The list's constants are
	// declared from the operand's column exactly as a comparison's constant is
	// (spec 076), so a varchar list keeps the seek. A NULL in the list gives
	// the same three-valued answer on both sides (no row for NOT IN), so
	// nothing is special-cased. Without this case NOT IN was the one string
	// predicate evaluated client-side, under DuckDB's equality, while <>,
	// NOT LIKE and the ranges beside it were the server's (spec 079 D4).
	if (expr.GetExpressionType() == ExpressionType::COMPARE_IN ||
		expr.GetExpressionType() == ExpressionType::COMPARE_NOT_IN) {
		const auto &children = expr.GetChildren();
		if (children.size() < 2) {
			return {"", false};
		}
		// A long list stays client-side, as it always was (#367 review): every
		// item is one sp_executesql parameter out of the statement's 2000, or
		// one literal of an unbounded batch with parameterisation off, and a
		// list of thousands is where the server answers 8623/8632 instead of
		// rows. 256 covers the hand-written and the tool-generated lists;
		// above it the whole predicate is refused and DuckDB evaluates it. The
		// cap is per predicate: several lists in one WHERE each get it, and
		// their total is bounded by SqlParamSet::MAX_PARAMS when parameterised
		// (the sink turns the rest into literals) and by their count when not.
		// A bare-column IN is a table filter (EncodeInFilter) and is not capped.
		if (!ExpressionVocabulary::InListFits(children.size() - 1)) {
			MSSQL_FILTER_DEBUG_LOG(1, "EncodeOperatorExpression: IN list of %llu items exceeds %llu, left to DuckDB",
								   (unsigned long long)(children.size() - 1),
								   (unsigned long long)ExpressionVocabulary::MAX_IN_ITEMS);
			return {"", false};
		}
		vector<const Expression *> list;
		for (idx_t i = 1; i < children.size(); i++) {
			list.push_back(children[i].get());
		}
		// #515: a year in a list of constants, as ranges on the column (NOT IN as the years around them).
		{
			const Expression *column_expr = nullptr;
			YearColumn column;
			std::vector<int64_t> years;
			for (auto item : list) {
				int64_t year;
				if (!YearConstantOf(*item, year)) {
					break;
				}
				years.push_back(year);
			}
			std::vector<YearSpan> spans;
			ExpressionEncodeResult year_result;
			if (years.size() == list.size() && YearCallOf(*children[0], ctx, column_expr, column) &&
				YearSpansIn(years, expr.GetExpressionType() == ExpressionType::COMPARE_NOT_IN, spans) &&
				EncodeYearSpans(*column_expr, column, spans, ctx, year_result)) {
				return year_result;
			}
		}
		if (!LossyOperandsPushable(*children[0], list, ctx)) {
			MSSQL_FILTER_DEBUG_LOG(1, "EncodeOperatorExpression: IN over a lossy-read column and another value");
			return {"", false};
		}
		if (!StringOperandsShareCollation(*children[0], list, ctx)) {  // #635
			MSSQL_FILTER_DEBUG_LOG(1, "EncodeOperatorExpression: IN over string columns of two collations (468)");
			return {"", false};
		}
		auto operand_ctx = ctx.child();
		auto operand_result = EncodeValueExpression(*children[0], operand_ctx);
		const auto truncated = ColumnRefInfo(*children[0], ctx);
		if (operand_result.supported && IsTruncatedReadColumn(truncated)) {
			// #426: each item is the range of stored values read as it (the gate
			// above left only constants).
			std::vector<std::string> ranges;
			for (idx_t i = 1; i < children.size(); i++) {
				const auto &item = children[i]->Cast<BoundConstantExpression>().GetValue();
				std::string range;
				if (item.IsNull()) {
					range = "(" + operand_result.sql + " = NULL)";
				} else if (!TruncatedReadComparison(operand_result.sql, ExpressionType::COMPARE_EQUAL, item, ctx,
													*truncated, range)) {
					return {"", false};
				}
				ranges.push_back(range);
			}
			auto sql = ExpressionVocabulary::Conjunction(ranges, false);
			if (expr.GetExpressionType() == ExpressionType::COMPARE_NOT_IN) {
				sql = ExpressionVocabulary::Not(sql);
			}
			return {sql, true};
		}
		if (!operand_result.supported) {
			MSSQL_FILTER_DEBUG_LOG(1, "EncodeOperatorExpression: IN operand encoding failed");
			return {"", false};
		}
		auto item_ctx = ctx.child();
		item_ctx.constant_peer = ColumnInfoOf(*children[0], ctx);
		item_ctx.constant_comparison = ExpressionType::COMPARE_EQUAL;
		const bool negated = expr.GetExpressionType() == ExpressionType::COMPARE_NOT_IN;
		std::vector<std::string> items;
		for (idx_t i = 1; i < children.size(); i++) {
			auto item_result = EncodeValueExpression(*children[i], item_ctx);
			if (!item_result.supported) {
				MSSQL_FILTER_DEBUG_LOG(1, "EncodeOperatorExpression: IN list item %llu encoding failed",
									   (unsigned long long)i);
				return {"", false};
			}
			items.push_back(item_result.sql);
		}
		std::string sql = InSql(children[0]->GetReturnType(), operand_result.sql, items, negated);	// #639
		MSSQL_FILTER_DEBUG_LOG(2, "EncodeOperatorExpression: encoded -> %s", sql.c_str());
		return {sql, true};
	}

	// For other operators, we don't support them yet
	// Arithmetic is handled via BoundFunctionExpression in DuckDB stable
	MSSQL_FILTER_DEBUG_LOG(1, "EncodeOperatorExpression: unsupported operator type %d", (int)expr.GetExpressionType());
	return {"", false};
}

ExpressionEncodeResult FilterEncoder::EncodeCaseExpression(const BoundCaseExpression &expr,
														   const ExpressionEncodeContext &ctx) {
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeCaseExpression: case_checks=%zu", expr.CaseChecks().size());

	// Branches of two collations leave the CASE's own unresolved: the server's 457 wherever it is used,
	// IS NULL included (review of #647).
	if (!StringOperandsShareCollation(expr, {}, ctx)) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeCaseExpression: string branches of two collations (457)");
		return {"", false};
	}

	auto child_ctx = ctx.child();
	std::vector<std::string> whens;
	std::vector<std::string> thens;

	// Encode each WHEN ... THEN clause
	for (const auto &check : expr.CaseChecks()) {
		// A CASE `WHEN` operand is predicate position like any other: a bare bit
		// there emits `CASE WHEN [flag] THEN ...`, which SQL Server rejects with
		// error 4145. Coerce it to `([flag] = 1)` (PR #269 review).
		auto when_result = EncodeSearchCondition(*check.when_expr, child_ctx);
		if (!when_result.supported) {
			MSSQL_FILTER_DEBUG_LOG(1, "EncodeCaseExpression: WHEN clause encoding failed");
			return {"", false};
		}

		// THEN is VALUE position — the mirror of the WHEN case above. T-SQL has no
		// boolean value type, so a search condition is illegal here:
		// `CASE WHEN c THEN [id] > 5 ...` is "Incorrect syntax near '>'". And the
		// failure is the bad kind — ComplexFilterPushdown erases the expression
		// from the plan, so the query FAILS instead of falling to the client net
		// (job 1113).
		auto then_result = EncodeValueExpression(*check.then_expr, child_ctx);
		if (!then_result.supported) {
			MSSQL_FILTER_DEBUG_LOG(1, "EncodeCaseExpression: THEN clause encoding failed");
			return {"", false};
		}

		whens.push_back(when_result.sql);
		thens.push_back(then_result.sql);
	}

	// ELSE is VALUE position too — same refusal as THEN.
	auto else_result = EncodeValueExpression(expr.Else(), child_ctx);
	if (!else_result.supported) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeCaseExpression: ELSE clause encoding failed");
		return {"", false};
	}
	std::string sql = ExpressionVocabulary::Case(whens, thens, else_result.sql);

	MSSQL_FILTER_DEBUG_LOG(2, "EncodeCaseExpression: encoded -> %s", sql.c_str());
	return {sql, true};
}

ExpressionEncodeResult FilterEncoder::EncodeBetweenExpression(const BoundFunctionExpression &expr,
															  const ExpressionEncodeContext &ctx) {
	const bool lower_inclusive = BoundBetweenExpression::LowerInclusive(expr);
	const bool upper_inclusive = BoundBetweenExpression::UpperInclusive(expr);
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeBetweenExpression: lower_inclusive=%s, upper_inclusive=%s",
						   lower_inclusive ? "true" : "false", upper_inclusive ? "true" : "false");

	// Spec 094 P1: a vector distance between two constants is its two comparisons, each a superset (D0).
	ExpressionEncodeResult lower_distance;
	if (EncodeDistanceComparison(
			BoundBetweenExpression::Input(expr),
			lower_inclusive ? ExpressionType::COMPARE_GREATERTHANOREQUALTO : ExpressionType::COMPARE_GREATERTHAN,
			BoundBetweenExpression::LowerBound(expr), ctx, lower_distance)) {
		ExpressionEncodeResult upper_distance;
		if (!lower_distance.supported ||
			!EncodeDistanceComparison(
				BoundBetweenExpression::Input(expr),
				upper_inclusive ? ExpressionType::COMPARE_LESSTHANOREQUALTO : ExpressionType::COMPARE_LESSTHAN,
				BoundBetweenExpression::UpperBound(expr), ctx, upper_distance) ||
			!upper_distance.supported) {
			return {"", false};
		}
		return {"(" + lower_distance.sql + " AND " + upper_distance.sql + ")", true, true};
	}

	// #515: a year between two constants, as a range on the column.
	{
		const Expression *column_expr = nullptr;
		YearColumn column;
		int64_t low;
		int64_t high;
		std::vector<YearSpan> spans;
		ExpressionEncodeResult year_result;
		if (YearCallOf(BoundBetweenExpression::Input(expr), ctx, column_expr, column) &&
			YearConstantOf(BoundBetweenExpression::LowerBound(expr), low) &&
			YearConstantOf(BoundBetweenExpression::UpperBound(expr), high) &&
			YearSpansBetween(low, lower_inclusive, high, upper_inclusive, spans) &&
			EncodeYearSpans(*column_expr, column, spans, ctx, year_result)) {
			return year_result;
		}
	}

	if (!LossyOperandsPushable(BoundBetweenExpression::Input(expr),
							   {&BoundBetweenExpression::LowerBound(expr), &BoundBetweenExpression::UpperBound(expr)},
							   ctx)) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeBetweenExpression: a lossy-read column against another value");
		return {"", false};
	}
	// #639: a uniqueidentifier's order is not the server's.
	const auto &between_type = BoundBetweenExpression::Input(expr).GetReturnType();
	if (ServerComparisonOf(between_type) == ServerComparison::EqualityOnly) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeBetweenExpression: the server orders the input otherwise");
		return {"", false};
	}
	if (!StringOperandsShareCollation(
			BoundBetweenExpression::Input(expr),
			{&BoundBetweenExpression::LowerBound(expr), &BoundBetweenExpression::UpperBound(expr)},
			ctx)) {	 // #635
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeBetweenExpression: string columns of two collations (468)");
		return {"", false};
	}

	const auto truncated = ColumnRefInfo(BoundBetweenExpression::Input(expr), ctx);
	if (IsTruncatedReadColumn(truncated)) {
		// #426: both bounds as comparisons of the read value (the gate above
		// left only constants).
		auto input_ctx = ctx.child();
		auto input = EncodeValueExpression(BoundBetweenExpression::Input(expr), input_ctx);
		std::string lower;
		std::string upper;
		if (!input.supported ||
			!TruncatedReadComparison(
				input.sql,
				lower_inclusive ? ExpressionType::COMPARE_GREATERTHANOREQUALTO : ExpressionType::COMPARE_GREATERTHAN,
				BoundBetweenExpression::LowerBound(expr).Cast<BoundConstantExpression>().GetValue(), ctx, *truncated,
				lower) ||
			!TruncatedReadComparison(
				input.sql,
				upper_inclusive ? ExpressionType::COMPARE_LESSTHANOREQUALTO : ExpressionType::COMPARE_LESSTHAN,
				BoundBetweenExpression::UpperBound(expr).Cast<BoundConstantExpression>().GetValue(), ctx, *truncated,
				upper)) {
			return {"", false};
		}
		return {ExpressionVocabulary::Conjunction({lower, upper}, true), true};
	}

	auto child_ctx = ctx.child();

	// Encode the input expression (the column or expression being checked)
	auto input_result = EncodeValueExpression(BoundBetweenExpression::Input(expr), child_ctx);
	if (!input_result.supported) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeBetweenExpression: input encoding failed");
		return {"", false};
	}

	// Encode the lower bound
	// Spec 076: the bounds are compared with the input column.
	child_ctx.constant_peer = ColumnInfoOf(BoundBetweenExpression::Input(expr), ctx);
	child_ctx.constant_comparison =
		lower_inclusive ? ExpressionType::COMPARE_GREATERTHANOREQUALTO : ExpressionType::COMPARE_GREATERTHAN;
	auto lower_result = EncodeValueExpression(BoundBetweenExpression::LowerBound(expr), child_ctx);
	if (!lower_result.supported) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeBetweenExpression: lower bound encoding failed");
		return {"", false};
	}

	// Encode the upper bound
	child_ctx.constant_comparison =
		upper_inclusive ? ExpressionType::COMPARE_LESSTHANOREQUALTO : ExpressionType::COMPARE_LESSTHAN;
	auto upper_result = EncodeValueExpression(BoundBetweenExpression::UpperBound(expr), child_ctx);
	if (!upper_result.supported) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeBetweenExpression: upper bound encoding failed");
		return {"", false};
	}

	std::string sql;
	if (ServerComparisonOf(between_type) == ServerComparison::LengthPinned) {
		// #639: a binary's bounds as its exact comparisons.
		const auto lower_type =
			lower_inclusive ? ExpressionType::COMPARE_GREATERTHANOREQUALTO : ExpressionType::COMPARE_GREATERTHAN;
		const auto upper_type =
			upper_inclusive ? ExpressionType::COMPARE_LESSTHANOREQUALTO : ExpressionType::COMPARE_LESSTHAN;
		std::string lower_op, upper_op;
		GetComparisonOperator(lower_type, lower_op);
		GetComparisonOperator(upper_type, upper_op);
		sql = ExpressionVocabulary::Conjunction(
			{ComparisonSql(between_type, lower_type, lower_op, input_result.sql, lower_result.sql),
			 ComparisonSql(between_type, upper_type, upper_op, input_result.sql, upper_result.sql)},
			true);
	} else {
		sql = ExpressionVocabulary::Between(input_result.sql, lower_result.sql, upper_result.sql, lower_inclusive,
											upper_inclusive);
	}
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeBetweenExpression: encoded -> %s", sql.c_str());
	return {sql, true};
}

ExpressionEncodeResult FilterEncoder::EncodeColumnRef(const BoundColumnRefExpression &expr,
													  const ExpressionEncodeContext &ctx) {
	if (ctx.resolver) {
		std::string sql;
		const MSSQLColumnInfo *column = nullptr;
		if (!ctx.resolver->Resolve(expr, sql, column)) {
			return {"", false};
		}
		if (column && column->comparison_differs && !ctx.null_test_operand && !ctx.vector_operand &&
			!ctx.spatial_operand) {
			return {"", false};	 // issue #514: compared as itself on the server, as text here
		}
		return {column && !ctx.resolver->IsStagedValue(expr) ? ReadValueSql(*column, sql, ctx) : sql, true};
	}

	// Get the column binding - this contains the table index and column index
	const auto &binding = expr.Binding();
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeColumnRef: table_idx=%llu, column_idx=%llu",
						   (unsigned long long)binding.table_index.index, (unsigned long long)binding.column_index);

	// Virtual/special column identifiers start at 2^63
	constexpr column_t VIRTUAL_COL_START = UINT64_C(9223372036854775808);

	// The column_index from binding refers to the projected column index
	// We need to map it through column_ids to get the actual table column index
	column_t projected_idx = binding.column_index;

	column_t table_col_idx;
	if (ctx.column_ids.empty()) {
		// No projection - use binding index directly
		table_col_idx = projected_idx;
	} else if (projected_idx >= ctx.column_ids.size()) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeColumnRef: column index %llu out of range (projection has %zu)",
							   (unsigned long long)projected_idx, ctx.column_ids.size());
		return {"", false};
	} else {
		table_col_idx = ctx.column_ids[projected_idx];
	}

	// Handle rowid virtual column (Spec 001-pk-rowid-semantics)
	// For non-equality expressions like rowid > 100, we can use scalar PK
	if (table_col_idx == COLUMN_IDENTIFIER_ROW_ID) {
		// Only scalar PK can be used in arbitrary expressions
		if (ctx.HasPKInfo() && !ctx.pk_is_composite) {
			std::string sql = mssql::QuoteIdentifier((*ctx.pk_column_names)[0]);
			if (const auto *key = ColumnInfoByName((*ctx.pk_column_names)[0], ctx)) {
				sql = ReadValueSql(*key, sql, ctx);	 // #806: a datetime2(7) key read as TIMESTAMP_NS
			}
			MSSQL_FILTER_DEBUG_LOG(2, "EncodeColumnRef: rowid (scalar PK) -> %s", sql.c_str());
			return {sql, true};
		}
		// Composite PK rowid can only be used in equality (handled in EncodeComparisonExpression)
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeColumnRef: rowid not supported for non-equality (composite PK or no PK info)");
		return {"", false};
	}

	// Skip other virtual columns
	if (table_col_idx >= VIRTUAL_COL_START) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeColumnRef: virtual column %llu not supported",
							   (unsigned long long)table_col_idx);
		return {"", false};
	}

	if (table_col_idx >= ctx.column_names.size()) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeColumnRef: table column index %llu out of range (table has %zu)",
							   (unsigned long long)table_col_idx, ctx.column_names.size());
		return {"", false};
	}

	// Issue #514, as in Encode: a column read through a cast is not compared on the server.
	if (ctx.mssql_columns && table_col_idx < ctx.mssql_columns->size() &&
		(*ctx.mssql_columns)[table_col_idx].comparison_differs && !ctx.null_test_operand && !ctx.vector_operand &&
		!ctx.spatial_operand) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeColumnRef: column %llu compares unlike DuckDB, not pushed",
							   (unsigned long long)table_col_idx);
		return {"", false};
	}

	const std::string &col_name = ctx.column_names[table_col_idx];
	std::string sql = mssql::QuoteIdentifier(col_name);
	if (ctx.mssql_columns && table_col_idx < ctx.mssql_columns->size()) {
		sql = ReadValueSql((*ctx.mssql_columns)[table_col_idx], sql, ctx);
	}
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeColumnRef: encoded -> %s", sql.c_str());
	return {sql, true};
}

ExpressionEncodeResult FilterEncoder::EncodeConstant(const BoundConstantExpression &expr,
													 const ExpressionEncodeContext &ctx) {
	if (!codec::ServerHoldsValue(expr.GetValue())) {
		// Issue #447: 'infinity', a year past 9999 -- no server value equals or
		// bounds it as DuckDB's does, and as a parameter it would be refused.
		// The filter stays with DuckDB, whose answer it is. So does a float's
		// NaN / infinity, which no literal says (review of #766).
		return {"", false};
	}
	std::string sql = EncodeConstantValue(expr.GetValue(), expr.GetReturnType(), ctx, ctx.constant_peer);
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeConstant: value=%s, type=%s -> %s", expr.GetValue().ToString().c_str(),
						   expr.GetReturnType().ToString().c_str(), sql.c_str());
	return {sql, true};
}

ExpressionEncodeResult FilterEncoder::EncodeConjunctionExpression(const BoundConjunctionExpression &expr,
																  const ExpressionEncodeContext &ctx) {
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeConjunctionExpression: type=%d, children=%zu", (int)expr.GetExpressionType(),
						   expr.GetChildren().size());

	if (expr.GetChildren().empty()) {
		return {"", false};
	}

	bool is_and = (expr.GetExpressionType() == ExpressionType::CONJUNCTION_AND);

	auto child_ctx = ctx.child();
	// Spec 094 D0: AND and OR pass a superset up (either one with a superset child is one); nothing else does.
	child_ctx.allow_superset = ctx.allow_superset;
	std::vector<std::string> conditions;
	bool all_supported = true;
	bool any_superset = false;

	for (const auto &child : expr.GetChildren()) {
		// Each conjunct is predicate position — a bare bit child needs `= 1`.
		auto result = EncodeSearchCondition(*child, child_ctx);
		any_superset = any_superset || (result.supported && result.superset);
		if (is_and) {
			// AND: partial pushdown allowed - skip unsupported children
			if (result.supported && !result.sql.empty()) {
				conditions.push_back(result.sql);
			}
			if (!result.supported) {
				all_supported = false;
			}
		} else {
			// OR: all-or-nothing - if any child is unsupported, reject entire OR
			if (!result.supported || result.sql.empty()) {
				MSSQL_FILTER_DEBUG_LOG(1, "EncodeConjunctionExpression: OR child not supported, rejecting entire OR");
				return {"", false};
			}
			conditions.push_back(result.sql);
		}
	}

	if (conditions.empty()) {
		return {"", false};
	}

	std::string sql = ExpressionVocabulary::Conjunction(conditions, is_and);
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeConjunctionExpression: encoded -> %s", sql.c_str());
	return {sql, all_supported, any_superset};
}

ExpressionEncodeResult FilterEncoder::EncodeLikePattern(const std::string &function_name, const Expression &column_expr,
														const Expression &pattern_expr,
														const ExpressionEncodeContext &ctx) {
	MSSQL_FILTER_DEBUG_LOG(2, "EncodeLikePattern: function=%s", function_name.c_str());

	// Encode the column expression
	auto child_ctx = ctx.child();
	// Value position like every other (job 1203) — this was the one site the
	// helper did not cover, which contradicted its own stated invariant. No live
	// bug today (reaching it with a condition needs a BOOLEAN->VARCHAR cast, which
	// the cast arm refuses), but it is the same "three doors down" shape.
	auto column_result = EncodeValueExpression(column_expr, child_ctx);
	if (!column_result.supported) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeLikePattern: column encoding failed");
		return {"", false};
	}

	// The pattern must be a constant for us to encode it properly
	// (We need to escape LIKE special characters in the pattern)
	if (pattern_expr.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeLikePattern: pattern is not a constant, cannot push down");
		return {"", false};
	}

	const auto &pattern_const = pattern_expr.Cast<BoundConstantExpression>();
	if (pattern_const.GetValue().IsNull()) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeLikePattern: pattern is NULL");
		return {"", false};
	}

	std::string pattern_text;
	if (!ExpressionVocabulary::LikePatternText(function_name, pattern_const.GetValue().ToString(), pattern_text)) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeLikePattern: unknown LIKE pattern function %s", function_name.c_str());
		return {"", false};
	}
	// Spec 076: the pattern is compared with the column, so it is declared from
	// it (a varchar column keeps a seekable prefix pattern); without a sink this
	// is the N'...' literal it always was.
	const auto *column = ColumnInfoOf(column_expr, ctx);
	// A value computed from a char(n) / nchar(n) column -- a CASE over it -- keeps the padding on the server, whatever
	// type the server's precedence gives it, and DuckDB's value has none; a bare column's is trimmed (RTRIM below), a
	// computed one's cannot be, since its other branches may end in blanks of their own (review of #714; NodeWriter
	// vetoes it too, CheckStringBranch).
	if (!column && HoldsBlankPaddedColumn(column_expr, ctx)) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeLikePattern: a value computed from a char(n) / nchar(n) column");
		return {"", false};
	}
	std::string like_pattern = EncodeConstantValue(Value(pattern_text), LogicalType::VARCHAR, child_ctx, column);
	std::string sql = ExpressionVocabulary::Like(column_result.sql, like_pattern, column && column->IsBlankPadded());

	MSSQL_FILTER_DEBUG_LOG(2, "EncodeLikePattern: encoded -> %s", sql.c_str());
	return {sql, true};
}

//------------------------------------------------------------------------------
// Rowid Filter Pushdown Helpers (Spec 001-pk-rowid-semantics)
//------------------------------------------------------------------------------

bool FilterEncoder::IsRowidColumn(const Expression &expr, const ExpressionEncodeContext &ctx) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return false;
	}
	auto &col_ref = expr.Cast<BoundColumnRefExpression>();
	idx_t projected_idx = col_ref.Binding().column_index;

	if (ctx.column_ids.empty()) {
		// No projection - check if the index is COLUMN_IDENTIFIER_ROW_ID
		return projected_idx == COLUMN_IDENTIFIER_ROW_ID;
	}
	if (projected_idx >= ctx.column_ids.size()) {
		return false;
	}
	return ctx.column_ids[projected_idx] == COLUMN_IDENTIFIER_ROW_ID;
}

ExpressionEncodeResult FilterEncoder::EncodeRowidEquality(const Expression &value_expr,
														  const ExpressionEncodeContext &ctx) {
	if (!ctx.HasPKInfo()) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeRowidEquality: no PK info available");
		return {"", false};
	}

	// Value must be a constant
	if (value_expr.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		MSSQL_FILTER_DEBUG_LOG(1, "EncodeRowidEquality: value is not a constant");
		return {"", false};
	}
	auto &const_expr = value_expr.Cast<BoundConstantExpression>();
	// Issue #447: a key value SQL Server cannot hold matches no row; the filter
	// stays with DuckDB, as any other comparison with one does.
	if (!codec::ServerHoldsValue(const_expr.GetValue())) {
		return {"", false};
	}
	if (const_expr.GetValue().type().id() == LogicalTypeId::STRUCT && !const_expr.GetValue().IsNull()) {
		for (auto &child : StructValue::GetChildren(const_expr.GetValue())) {
			if (!codec::ServerHoldsValue(child)) {
				return {"", false};
			}
		}
	}

	if (ctx.pk_is_composite) {
		// Composite PK: rowid = {'col1': val1, 'col2': val2}
		// Extract struct children and build AND conditions
		if (const_expr.GetValue().type().id() != LogicalTypeId::STRUCT) {
			MSSQL_FILTER_DEBUG_LOG(1, "EncodeRowidEquality: composite PK expects STRUCT value, got %s",
								   const_expr.GetValue().type().ToString().c_str());
			return {"", false};
		}
		auto &children = StructValue::GetChildren(const_expr.GetValue());
		if (children.size() != ctx.pk_column_names->size()) {
			MSSQL_FILTER_DEBUG_LOG(1, "EncodeRowidEquality: STRUCT has %zu children, expected %zu", children.size(),
								   ctx.pk_column_names->size());
			return {"", false};
		}

		std::string sql = "(";
		for (idx_t i = 0; i < children.size(); i++) {
			if (i > 0) {
				sql += " AND ";
			}
			// #639: a binary key component's length pinned.
			sql += ComparisonSql((*ctx.pk_column_types)[i], ExpressionType::COMPARE_EQUAL, " = ",
								 mssql::QuoteIdentifier((*ctx.pk_column_names)[i]),
								 EncodeKeyConstant(children[i], (*ctx.pk_column_types)[i], ctx,
												   ColumnInfoByName((*ctx.pk_column_names)[i], ctx)));
		}
		sql += ")";
		MSSQL_FILTER_DEBUG_LOG(2, "EncodeRowidEquality: composite PK -> %s", sql.c_str());
		return {sql, true};
	} else {
		// Scalar PK: rowid = value
		std::string sql = ComparisonSql((*ctx.pk_column_types)[0], ExpressionType::COMPARE_EQUAL, " = ",
										mssql::QuoteIdentifier((*ctx.pk_column_names)[0]),
										EncodeKeyConstant(const_expr.GetValue(), (*ctx.pk_column_types)[0], ctx,
														  ColumnInfoByName((*ctx.pk_column_names)[0], ctx)));
		MSSQL_FILTER_DEBUG_LOG(2, "EncodeRowidEquality: scalar PK -> %s", sql.c_str());
		return {sql, true};
	}
}

}  // namespace mssql
}  // namespace duckdb
