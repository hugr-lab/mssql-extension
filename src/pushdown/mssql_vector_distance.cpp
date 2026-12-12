#include "pushdown/mssql_vector_distance.hpp"

#include <cmath>

#include "catalog/mssql_catalog.hpp"
#include "connection/mssql_settings.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "mssql_functions.hpp"

namespace duckdb {
namespace mssql {

namespace {

//! gamma_k = k u / (1 - k u): the relative error bound of a k-term float32 sum or product chain.
double Gamma(double k) {
	return k * FLOAT32_UNIT_ROUNDOFF / (1 - k * FLOAT32_UNIT_ROUNDOFF);
}

bool IsFloatArray(const LogicalType &type, idx_t &dimensions) {
	if (type.id() != LogicalTypeId::ARRAY || ArrayType::GetChildType(type).id() != LogicalTypeId::FLOAT) {
		return false;
	}
	dimensions = ArrayType::GetSize(type);
	return true;
}

}  // namespace

bool VectorDistancePushdown(ClientContext &context, const MSSQLCatalogScanBindData &bind_data) {
	if (!LoadVectorPushdown(context) || !bind_data.table_entry) {
		return false;
	}
	// const_cast: Catalog::GetCatalogType is not const; nothing here changes the catalog (as the scan's cardinality).
	auto &catalog = const_cast<TableCatalogEntry &>(*bind_data.table_entry).ParentCatalog();
	return catalog.GetCatalogType() == "mssql" && catalog.Cast<MSSQLCatalog>().ReadsVectorBytes();
}

bool MatchVectorDistanceCall(const Expression &expr_in, VectorDistanceCall &call) {
	const Expression *expr = &expr_in;
	// A FLOAT distance compared with a DOUBLE constant arrives under the binder's widening cast, which is exact.
	if (expr->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION && BoundCastExpression::IsCast(*expr)) {
		const auto &child = BoundCastExpression::Child(expr->Cast<BoundFunctionExpression>());
		if (expr->GetReturnType().id() != LogicalTypeId::DOUBLE || child.GetReturnType().id() != LogicalTypeId::FLOAT) {
			return false;
		}
		expr = &child;
	}
	if (expr->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || BoundCastExpression::IsCast(*expr)) {
		return false;
	}
	const auto &function = expr->Cast<BoundFunctionExpression>();
	VectorDistanceCall result;
	if (!VectorDistanceByName(function.Function().GetName().GetIdentifierName(), result.metric, result.negated)) {
		return false;
	}
	if (function.GetChildren().size() != 2 || function.GetReturnType().id() != LogicalTypeId::FLOAT) {
		return false;
	}
	idx_t left_dims = 0;
	idx_t right_dims = 0;
	if (!IsFloatArray(function.GetChildren()[0]->GetReturnType(), left_dims) ||
		!IsFloatArray(function.GetChildren()[1]->GetReturnType(), right_dims) || left_dims != right_dims) {
		return false;
	}
	result.left = function.GetChildren()[0].get();
	result.right = function.GetChildren()[1].get();
	result.dimensions = left_dims;
	call = result;
	return true;
}

bool VectorDistanceByName(const std::string &name, VectorMetric &metric, bool &negated) {
	negated = false;
	if (name == "array_cosine_distance") {
		metric = VectorMetric::Cosine;
	} else if (name == "array_distance") {
		metric = VectorMetric::Euclidean;
	} else if (name == "array_negative_inner_product" || name == "array_negative_dot_product") {
		metric = VectorMetric::Dot;
	} else if (name == "array_inner_product" || name == "array_dot_product") {
		metric = VectorMetric::Dot;
		negated = true;
	} else {
		return false;
	}
	return true;
}

VectorDistanceSql BuildVectorDistanceSql(VectorMetric metric, bool negated, const std::string &left, bool left_column,
										 const std::string &right, bool right_column, const std::string &lo,
										 const std::string &hi) {
	VectorDistanceSql sql;
	for (const auto &operand : {std::make_pair(&left, left_column), std::make_pair(&right, right_column)}) {
		if (!operand.second) {
			continue;
		}
		const auto &column = *operand.first;
		sql.null_tests += (sql.null_tests.empty() ? "" : " OR ") + column + " IS NULL";
		const auto norm = "VECTOR_NORM(" + column + ", 'norminf')";
		sql.inside += (sql.inside.empty() ? "" : " AND ") +
					  (lo.empty() ? norm + " <= " + hi : norm + " BETWEEN " + lo + " AND " + hi);
	}
	sql.distance = std::string(negated ? "-" : "") + "VECTOR_DISTANCE('" + VectorMetricName(metric) + "', " + left +
				   ", " + right + ")";
	return sql;
}

std::string VectorDistanceOrderTerms(const VectorDistanceSql &sql, bool descending, bool nulls_first,
									 const std::string &value) {
	const int values_rank = nulls_first ? 1 : 0;
	const int outside_rank = nulls_first ? 2 : 1;
	const int null_rank = nulls_first ? 0 : 2;
	return "CASE WHEN " + sql.null_tests + " THEN " + std::to_string(null_rank) + " WHEN NOT (" + sql.inside +
		   ") THEN " + std::to_string(outside_rank) + " ELSE " + std::to_string(values_rank) + " END ASC, " +
		   (value.empty() ? "CASE WHEN " + sql.inside + " THEN " + sql.distance + " END" : value) +
		   (descending ? " DESC" : " ASC");
}

const char *VectorMetricName(VectorMetric metric) {
	switch (metric) {
	case VectorMetric::Euclidean:
		return "euclidean";
	case VectorMetric::Dot:
		return "dot";
	case VectorMetric::Cosine:
		return "cosine";
	}
	return "cosine";
}

bool VectorConstantFactsOf(const Value &value, VectorConstantFacts &facts) {
	if (value.IsNull()) {
		return false;
	}
	double max_abs = 0;
	double sum = 0;
	for (const auto &child : ArrayValue::GetChildren(value)) {
		if (child.IsNull()) {
			return false;
		}
		const double element = static_cast<double>(child.GetValue<float>());
		if (!std::isfinite(element)) {
			return false;
		}
		max_abs = std::max(max_abs, std::fabs(element));
		sum += element * element;  // a float32's square is exact in double; the sum rounds by at most n ulps
	}
	facts.max_abs = max_abs;
	facts.norm2 = std::sqrt(sum);
	return true;
}

bool VectorGuardFor(VectorMetric metric, idx_t dimensions, const VectorConstantFacts *q, VectorGuard &guard) {
	// Every square, product and their sums stay within 2^-120 .. 2^120, well inside float32's normal range
	// (2^-126 .. 2^128): the server computes as DuckDB does, and D2's bounds hold.
	const double root_n = std::sqrt(static_cast<double>(dimensions));
	switch (metric) {
	case VectorMetric::Cosine: {
		// Each norm squared in [2^-60, 2^60]: the norms' product (DuckDB's check against FLT_MIN, the server's
		// divisor) in [2^-120, 2^120]. Scale-free, so both sides of a pair take the same range.
		guard.lo = std::ldexp(1.0, -30);
		guard.hi = std::ldexp(1.0, 30) / root_n;
		return !q || (q->max_abs >= guard.lo && q->max_abs <= guard.hi);
	}
	case VectorMetric::Euclidean: {
		// The squared distance at most n (|v|inf + |q|inf)^2 <= 2^120; the norms the bound reads too.
		guard.lo = 0;
		const double half = std::ldexp(1.0, 59) / root_n;
		if (!q) {
			guard.hi = half;
			return true;
		}
		if (q->max_abs > half) {
			return false;
		}
		guard.hi = std::ldexp(1.0, 60) / root_n - q->max_abs;
		return true;
	}
	case VectorMetric::Dot: {
		// The products' magnitudes sum to at most n |v|inf |q|inf, which both ends at 2^60 / sqrt(n) keep within
		// 2^120; the norms the bound reads too. Symmetric: a column and a constant take the same range.
		guard.lo = 0;
		guard.hi = std::ldexp(1.0, 60) / root_n;
		return !q || q->max_abs <= guard.hi;
	}
	}
	return false;
}

double CosineBound(idx_t dimensions) {
	const double n = static_cast<double>(dimensions);
	// dot / sqrt(nl nr) on one side, dot / (sqrt(nl) sqrt(nr)) on the other: (2n + 3.5) u + (2n + 5) u to first
	// order, within 4 gamma_(n+3) (review of P1a: D2's 4 gamma_(n+2) left half an ulp short). Products below
	// the normal range, against |v| |q| >= 2^-60 inside the guard: n 2^-150 / 2^-60 each side.
	return 4 * Gamma(n + 3) + n * std::ldexp(1.0, -88);
}

double SquaredEuclideanFactor(idx_t dimensions) {
	return 2 * Gamma(static_cast<double>(dimensions) + 2);
}

double DotFactor(idx_t dimensions) {
	return 2 * Gamma(static_cast<double>(dimensions) + 1);
}

double UnderflowTerm(idx_t dimensions) {
	// Each of the 3n operations of either side below the normal range is off by at most 2^-150, absolute.
	return 6 * static_cast<double>(dimensions) * std::ldexp(1.0, -149);
}

}  // namespace mssql
}  // namespace duckdb
