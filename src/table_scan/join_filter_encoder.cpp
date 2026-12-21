// Spec 094 P0: the filters a join pushes into a catalog scan once its build side is known, sent to the server as
// a superset of the rows the join matches (FilterEncoder::EncodeJoinFilters). The join re-checks every row it
// gets, so a filter may let more rows through than DuckDB's would and never fewer; one that cannot be sent so is
// dropped -- neither sent nor run on the client.

#include "table_scan/filter_encoder.hpp"

#include "catalog/mssql_column_info.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/function/scalar/tablefilter_functions.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "query/mssql_identifier.hpp"
#include "query/mssql_sql_params.hpp"

// MSSQL_DEBUG >= 1: each join filter and what was sent for it.
static int GetJoinFilterDebugLevel() {
	static const int level = []() {
		const char *env = std::getenv("MSSQL_DEBUG");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

namespace duckdb {
namespace mssql {

bool FilterEncoder::SendsJoinRange(const MSSQLColumnInfo &col) {
	if (col.OrdersLikeDuckDB()) {
		return true;
	}
	const auto type = StringUtil::Lower(col.sql_type_name);
	return type == "binary" || type == "varbinary";
}

namespace {

//! Virtual / special column identifiers (rowid) start at 2^63, as in FilterEncoder::Encode.
constexpr column_t VIRTUAL_COLUMN_START = UINT64_C(9223372036854775808);

bool IsEquality(ExpressionType type) {
	return type == ExpressionType::COMPARE_EQUAL || type == ExpressionType::COMPARE_NOT_DISTINCT_FROM;
}

bool IsRange(ExpressionType type) {
	return type == ExpressionType::COMPARE_LESSTHAN || type == ExpressionType::COMPARE_LESSTHANOREQUALTO ||
		   type == ExpressionType::COMPARE_GREATERTHAN || type == ExpressionType::COMPARE_GREATERTHANOREQUALTO;
}

bool IsLowerBound(ExpressionType type) {
	return type == ExpressionType::COMPARE_GREATERTHAN || type == ExpressionType::COMPARE_GREATERTHANOREQUALTO;
}

//! `c op x` seen from the column: `x op' c`.
ExpressionType Flipped(ExpressionType type) {
	switch (type) {
	case ExpressionType::COMPARE_LESSTHAN:
		return ExpressionType::COMPARE_GREATERTHAN;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return ExpressionType::COMPARE_GREATERTHANOREQUALTO;
	case ExpressionType::COMPARE_GREATERTHAN:
		return ExpressionType::COMPARE_LESSTHAN;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return ExpressionType::COMPARE_LESSTHANOREQUALTO;
	default:
		return type;
	}
}

bool IsStringColumn(const MSSQLColumnInfo &col) {
	const auto type = StringUtil::Lower(col.sql_type_name);
	return type == "char" || type == "varchar" || type == "nchar" || type == "nvarchar";
}

bool IsBlankPadded(const MSSQLColumnInfo &col) {
	const auto type = StringUtil::Lower(col.sql_type_name);
	return type == "char" || type == "nchar";
}

bool IsIntegral(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
		return true;
	default:
		return false;
	}
}

//! `name(k)`, or `name(max)` for a MAX column or past `bound`.
std::string SizedOrMax(const char *name, size_t k, bool is_max, size_t bound) {
	if (is_max || k > bound) {
		return std::string(name) + "(max)";
	}
	return std::string(name) + "(" + std::to_string(k == 0 ? 1 : k) + ")";
}

hugeint_t AsHugeint(const Value &value) {
	return value.DefaultCastAs(LogicalType::HUGEINT).GetValue<hugeint_t>();
}

Value OfType(const hugeint_t &value, const LogicalType &type) {
	return Value::HUGEINT(value).DefaultCastAs(type);
}

//! One column's join filter, rendered; empty when it is dropped.
class JoinFilterRenderer {
public:
	JoinFilterRenderer(const ExpressionEncodeContext &ctx, const MSSQLColumnInfo &column,
					   const LogicalType &column_type, const FilterEncoder::JoinFilterOptions &options)
		: ctx_(ctx), column_(column), column_type_(column_type), options_(options) {}

	std::string Render(const Expression &expr) const {
		if (auto child = ExpressionFilter::GetOptionalFilterChild(expr)) {
			// An optional / selectivity-optional wrapper: DuckDB evaluates it as true (or may skip it), so what it
			// holds is a hint. Unwrapped only when the setting says so; #758 left them unsent.
			if (GetJoinFilterDebugLevel() >= 2) {
				fprintf(stderr, "[MSSQL JOIN FILTER]   optional holds: %s (class %d, function %s)\n",
						child->ToString().c_str(), (int)child->GetExpressionClass(),
						child->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION
							? child->Cast<BoundFunctionExpression>().Function().GetName().c_str()
							: "-");
			}
			return options_.pushdown ? Render(*child) : std::string();
		}
		bool within_distance = false;
		const bool spatial_predicate =
			expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
			FilterEncoder::IsSpatialSupersetPredicate(
				StringUtil::Lower(expr.Cast<BoundFunctionExpression>().Function().GetName().GetIdentifierName()),
				within_distance);
		if (column_.IsSpatial() && !spatial_predicate &&
			expr.GetExpressionClass() != ExpressionClass::BOUND_CONJUNCTION) {
			// A spatial column takes a spatial join's box alone: an equality / IN / range a hash join pushes (a
			// geometry key) has no `=` on the server (403) -- it was never sent before P3 (review of P3).
			return std::string();
		}
		switch (expr.GetExpressionType()) {
		case ExpressionType::CONJUNCTION_AND: {
			// A conjunct dropped makes the AND wider: still a superset.
			std::string out;
			for (const auto &child : expr.Cast<BoundConjunctionExpression>().GetChildren()) {
				auto part = Render(*child);
				if (!part.empty()) {
					out += (out.empty() ? "" : " AND ") + part;
				}
			}
			return out.empty() ? out : "(" + out + ")";
		}
		case ExpressionType::CONJUNCTION_OR: {
			// A disjunct dropped would make the OR narrower: all of them, or none (and then no parameter left).
			const size_t mark = Mark();
			std::string out;
			for (const auto &child : expr.Cast<BoundConjunctionExpression>().GetChildren()) {
				auto part = Render(*child);
				if (part.empty()) {
					Rollback(mark);
					return std::string();
				}
				out += (out.empty() ? "" : " OR ") + part;
			}
			return out.empty() ? out : "(" + out + ")";
		}
		case ExpressionType::COMPARE_IN:
			// An IN list from the join: equalities, which the server decides only wider (a CI collation, trailing
			// spaces) or as DuckDB does (#642's arms: a uniqueidentifier, a binary with its length pinned).
			return HoldsReplacementCharacter(expr) ? std::string() : Encoded(expr);
		default:
			break;
		}
		if (BoundComparisonExpression::IsComparison(expr)) {
			return Comparison(expr.Cast<BoundFunctionExpression>());
		}
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
			auto &function = expr.Cast<BoundFunctionExpression>();
			if (spatial_predicate) {
				// Spec 094 P3: a spatial join's bounding-box hint, as P2a's envelope test -- a superset, which the
				// join re-checks.
				if (!options_.spatial) {
					return std::string();
				}
				auto ctx = ctx_;
				ctx.allow_superset = true;
				ctx.spatial_pushdown = true;
				const size_t mark = Mark();
				auto result = FilterEncoder::EncodeExpression(expr, ctx);
				if (!result.supported) {
					Rollback(mark);
					return std::string();
				}
				return result.sql;
			}
			if (function.Function().GetName() == TableFilterPrefixRangeFun::Name) {
				return PrefixRangeBounds(function);
			}
		}
		// A bloom filter, and any shape not known here: a join's filter is a hint, not sent on trust.
		return std::string();
	}

private:
	//! Spec 076: a refused part leaves no parameter in the sink (EncodeExpression does so for one expression).
	size_t Mark() const {
		return ctx_.params ? ctx_.params->params.size() : 0;
	}
	void Rollback(size_t mark) const {
		if (ctx_.params && ctx_.params->params.size() > mark) {
			ctx_.params->params.resize(mark);
		}
	}

	//! A string constant holding U+FFFD, on a string column. The reader decodes a lone surrogate in an nvarchar
	//! as U+FFFD, and the server does not take the stored value as equal to it under a _100_ / BIN2 / _SC
	//! collation (measured on 2025: `N'a' + NCHAR(0xD800) + N'b' = N'a' + NCHAR(0xFFFD) + N'b'` is false
	//! there), so an equality with the value read back would lose its row. The range's UTF-8 form converts
	//! the stored value to U+FFFD on the server as well, and needs no such care.
	bool HoldsReplacementCharacter(const Expression &expr) const {
		if (!IsStringColumn(column_)) {
			return false;
		}
		bool found = false;
		ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
			if (found || child.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
				return;
			}
			const auto &value = child.Cast<BoundConstantExpression>().GetValue();
			found = !value.IsNull() && value.type().InternalType() == PhysicalType::VARCHAR &&
					StringValue::Get(value).find("\xEF\xBF\xBD") != std::string::npos;
		});
		return found;
	}

	std::string Encoded(const Expression &expr) const {
		auto result = FilterEncoder::EncodeSearchCondition(expr, ctx_);
		return result.supported ? result.sql : std::string();
	}

	std::string Comparison(const BoundFunctionExpression &comparison) const {
		const auto &left = BoundComparisonExpression::Left(comparison);
		const auto &right = BoundComparisonExpression::Right(comparison);
		const bool column_left = left.GetExpressionClass() == ExpressionClass::BOUND_REF &&
								 right.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT;
		const bool column_right = right.GetExpressionClass() == ExpressionClass::BOUND_REF &&
								  left.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT;
		auto type = comparison.GetExpressionType();
		if (IsEquality(type)) {
			return HoldsReplacementCharacter(comparison) ? std::string() : Encoded(comparison);
		}
		if (!IsRange(type)) {
			// A `<>` the server decides narrower under a CI collation; DuckDB pushes none anyway.
			return std::string();
		}
		if (FilterEncoder::SendsJoinRange(column_)) {
			return Encoded(comparison);
		}
		if (!options_.pushdown || (!column_left && !column_right)) {
			return std::string();  // the column under a cast: not reasoned about here
		}
		if (column_right) {
			type = Flipped(type);
		}
		const auto &constant = (column_left ? right : left).Cast<BoundConstantExpression>().GetValue();
		if (constant.IsNull()) {
			return std::string();
		}
		if (IsStringColumn(column_) && options_.utf8_bytes && constant.type().InternalType() == PhysicalType::VARCHAR) {
			return Utf8BytesRange(type, constant);
		}
		if (StringUtil::CIEquals(column_.sql_type_name, "datetime2") &&
			column_type_.id() == LogicalTypeId::TIMESTAMP_NS && constant.type().id() == LogicalTypeId::TIMESTAMP_NS) {
			return NanosecondRange(type, constant);
		}
		return std::string();
	}

	//! A string's range as its UTF-8 bytes, the order DuckDB compares strings in, with the bound non-strict. The
	//! server converts the column to UTF-8 (a code-page varchar through nvarchar; a UTF-8 varchar is that already)
	//! and compares varbinary, which pads the shorter value with zero bytes: two values that differ only in
	//! trailing NULs compare equal there, and the non-strict bound keeps both. A lone surrogate in an nvarchar
	//! converts to U+FFFD, as the reader decodes it (measured on 2025: 0x61EFBFBD62 for 'a' + 0xD800 + 'b'). A
	//! char(n) is compared trimmed, as it is read. Not sargable: the server reads the table and sends what passes.
	//! The conversions are sized from the column -- n characters are at most 3n UTF-8 bytes -- and (max) only past
	//! 8000 bytes: through (max) types the server spent 3 s of CPU on 2M rows of a varchar(20), sized 0.95 s
	//! (2025, spec 094 X6). The constant is declared varbinary(8000), so the text is one per column.
	std::string Utf8BytesRange(ExpressionType type, const Value &constant) const {
		std::string column_sql = *ctx_.filter_column;
		if (IsBlankPadded(column_)) {
			column_sql = "RTRIM(" + column_sql + ")";
		}
		const bool is_max = column_.max_length < 0;
		const size_t length = is_max ? 0 : static_cast<size_t>(column_.max_length);
		std::string bytes;
		if (!column_.is_unicode && column_.is_utf8) {
			bytes = "CAST(" + column_sql + " AS " + SizedOrMax("varbinary", length, is_max, 8000) + ")";
		} else {
			const size_t chars = column_.is_unicode ? length / 2 : length;
			bytes = "CAST(CAST(CAST(" + column_sql + " AS " + SizedOrMax("nvarchar", chars, is_max, 4000) +
					") COLLATE Latin1_General_100_BIN2_UTF8 AS " + SizedOrMax("varchar", 3 * chars, is_max, 8000) +
					") AS " + SizedOrMax("varbinary", 3 * chars, is_max, 8000) + ")";
		}
		static const MSSQLColumnInfo BYTES_PEER("", 0, "varbinary", 8000, 0, 0, true, "", "",
												MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
		auto constant_ctx = ctx_;
		constant_ctx.constant_peer = nullptr;
		const auto value = FilterEncoder::EncodeConstantValue(Value::BLOB_RAW(StringValue::Get(constant)),
															  LogicalType::BLOB, constant_ctx, &BYTES_PEER);
		return "(" + bytes + (IsLowerBound(type) ? " >= " : " <= ") + value + ")";
	}

	//! A datetime2(7) read as TIMESTAMP_NS: the column holds 100 ns steps and the bound may lie between two, where a
	//! parameter declared datetime2(7) would be rounded to the nearer -- the wrong side for one of `>` / `<`. The
	//! bound is moved outward onto a step (a lower one down, an upper one up) and made non-strict.
	//! `infinity` / `-infinity` (and a value within a step of them) are dropped: rounded, they would wrap.
	std::string NanosecondRange(ExpressionType type, const Value &constant) const {
		const int64_t ns = constant.GetValue<timestamp_ns_t>().value;
		const int64_t step = 100;
		if (ns <= NumericLimits<int64_t>::Minimum() + step || ns >= NumericLimits<int64_t>::Maximum() - step) {
			return std::string();
		}
		const int64_t below = ns - ((ns % step) + step) % step;
		const int64_t bound = (!IsLowerBound(type) && below != ns) ? below + step : below;
		const auto comparison_type = IsLowerBound(type) ? ExpressionType::COMPARE_GREATERTHANOREQUALTO
														: ExpressionType::COMPARE_LESSTHANOREQUALTO;
		auto comparison = BoundComparisonExpression::Create(
			comparison_type, make_uniq<BoundReferenceExpression>(column_type_, 0ULL),
			make_uniq<BoundConstantExpression>(Value::TIMESTAMPNS(timestamp_ns_t(bound))));
		return Encoded(*comparison);
	}

	//! A prefix range over an integer key (consecutive build keys, or few of them over a small span: then DuckDB
	//! pushes neither an IN list nor min / max): the lowest and the highest key it holds, by a binary search over
	//! LookupRange in the key's type -- FILTER_ALWAYS_FALSE only for a range that holds no key (spec 094 X6:
	//! 236,374 checks over every integer type, dense, sparse and at the type's ends) -- clamped to the column's
	//! range. Every key the join can match lies between them.
	std::string PrefixRangeBounds(const BoundFunctionExpression &function) const {
		if (!function.BindInfo() || function.GetChildren().empty() || !options_.pushdown ||
			!FilterEncoder::SendsJoinRange(column_) || !IsIntegral(column_type_)) {
			return std::string();
		}
		auto &data = function.BindInfo()->Cast<PrefixRangeFunctionData>();
		if (!data.filter || !data.filter->IsInitialized() || !IsIntegral(data.key_type)) {
			return std::string();
		}
		// A join that matches NULL keys (IS NOT DISTINCT FROM, a one-column INTERSECT: DuckDB v2.0.1 builds them a
		// prefix range that lets NULLs through) is not narrowed: the server's range would lose its NULL rows.
		if (!data.filters_null_values) {
			return std::string();
		}
		const auto &key_type = data.key_type;
		const hugeint_t key_min = AsHugeint(Value::MinimumValue(key_type));
		const hugeint_t key_max = AsHugeint(Value::MaximumValue(key_type));
		const hugeint_t column_min = AsHugeint(Value::MinimumValue(column_type_));
		const hugeint_t column_max = AsHugeint(Value::MaximumValue(column_type_));
		// The key is the column, or the column cast to the join's key type -- an INTEGER column joined with BIGINT
		// keys is probed as CAST(k AS BIGINT) -- where the cast holds every value of the column, so a key and the
		// column's value are the same number.
		const auto &key = *function.GetChildren()[0];
		const Expression *column_ref = &key;
		if (BoundCastExpression::IsCast(key)) {
			auto &cast = key.Cast<BoundFunctionExpression>();
			if (BoundCastExpression::IsTryCast(cast) || column_min < key_min || column_max > key_max) {
				return std::string();
			}
			column_ref = &BoundCastExpression::Child(cast);
		}
		if (column_ref->GetExpressionClass() != ExpressionClass::BOUND_REF ||
			column_ref->GetReturnType() != column_type_) {
			return std::string();
		}
		auto holds = [&](const hugeint_t &lo, const hugeint_t &hi) {
			return data.filter->LookupRange(OfType(lo, key_type), OfType(hi, key_type)) !=
				   FilterPropagateResult::FILTER_ALWAYS_FALSE;
		};
		if (!holds(key_min, key_max)) {
			return "(1 = 0)";  // no key: the join matches no row
		}
		// The lowest x with a key in [key_min, x], and the highest with one in [x, key_max].
		hugeint_t lo = key_min, hi = key_max;
		while (lo < hi) {
			const hugeint_t mid = lo + (hi - lo) / hugeint_t(2);
			if (holds(key_min, mid)) {
				hi = mid;
			} else {
				lo = mid + hugeint_t(1);
			}
		}
		const hugeint_t lowest = lo;
		lo = lowest;
		hi = key_max;
		while (lo < hi) {
			const hugeint_t mid = hi - (hi - lo) / hugeint_t(2);
			if (holds(mid, key_max)) {
				lo = mid;
			} else {
				hi = mid - hugeint_t(1);
			}
		}
		const hugeint_t highest = lo;
		if (lowest > column_max || highest < column_min) {
			return "(1 = 0)";
		}
		const hugeint_t from = lowest < column_min ? column_min : lowest;
		const hugeint_t to = highest > column_max ? column_max : highest;
		auto ge = BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHANOREQUALTO,
													make_uniq<BoundReferenceExpression>(column_type_, 0ULL),
													make_uniq<BoundConstantExpression>(OfType(from, column_type_)));
		auto le = BoundComparisonExpression::Create(ExpressionType::COMPARE_LESSTHANOREQUALTO,
													make_uniq<BoundReferenceExpression>(column_type_, 0ULL),
													make_uniq<BoundConstantExpression>(OfType(to, column_type_)));
		const size_t mark = Mark();
		const auto lower = Encoded(*ge);
		const auto upper = Encoded(*le);
		if (lower.empty() || upper.empty()) {
			Rollback(mark);
			return std::string();
		}
		return "(" + lower + " AND " + upper + ")";
	}

	const ExpressionEncodeContext &ctx_;
	const MSSQLColumnInfo &column_;
	const LogicalType &column_type_;
	const FilterEncoder::JoinFilterOptions &options_;
};

}  // namespace

std::vector<std::string> FilterEncoder::EncodeJoinFilters(const TableFilterSet &filters,
														  const std::vector<column_t> &column_ids,
														  const std::vector<std::string> &column_names,
														  const std::vector<LogicalType> &column_types,
														  const std::vector<MSSQLColumnInfo> *mssql_columns,
														  mssql::SqlParamSet *params, bool division_by_zero_errors,
														  const JoinFilterOptions &options) {
	std::vector<std::string> out;
	for (const auto &entry : filters) {
		const idx_t projected = entry.GetIndex().GetIndex();
		const column_t column = column_ids.empty()
									? projected
									: (projected < column_ids.size() ? column_ids[projected] : VIRTUAL_COLUMN_START);
		if (column >= VIRTUAL_COLUMN_START || column >= column_names.size() || !mssql_columns ||
			column >= mssql_columns->size()) {
			continue;  // the rowid, a column the scan does not know: the join decides alone
		}
		const auto &info = (*mssql_columns)[column];
		if (info.comparison_differs && !info.IsSpatial()) {
			continue;  // sql_variant, json, a CLR type: the server compares them by other rules (#514)
		}
		if (entry.Filter().filter_type != TableFilterType::EXPRESSION_FILTER) {
			continue;  // a join pushes ExpressionFilters on the 2.0 pin; any other kind is not sent on trust
		}
		const std::string escaped = mssql::QuoteIdentifier(column_names[column]);
		ExpressionEncodeContext ctx(column_ids, column_names, column_types);
		ctx.mssql_columns = mssql_columns;
		ctx.params = params;
		ctx.division_by_zero_errors = division_by_zero_errors;
		ctx.filter_column = &escaped;
		ctx.filter_column_info = &info;
		// #806: a superset needs no range test -- the join matches no row a datetime2(7) reads as NULL.
		ctx.timestamp_ns_as_stored = true;
		auto &filter = entry.Filter().Cast<ExpressionFilter>();
		JoinFilterRenderer renderer(ctx, info, column_types[column], options);
		auto sql = renderer.Render(*filter.expr);
		if (GetJoinFilterDebugLevel() >= 1) {
			fprintf(stderr, "[MSSQL JOIN FILTER] %s: %s -> %s\n", column_names[column].c_str(),
					filter.expr->ToString().c_str(), sql.empty() ? "(dropped)" : sql.c_str());
		}
		if (!sql.empty()) {
			out.push_back(std::move(sql));
		}
	}
	return out;
}

}  // namespace mssql
}  // namespace duckdb
