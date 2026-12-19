//===----------------------------------------------------------------------===//
// pushdown/mssql_vector_distance.hpp
//
// Spec 094 P1 (D2): DuckDB's vector distances and SQL Server 2025's VECTOR_DISTANCE, which computes them in
// float32 too. What this file knows, shared by the scan's filters and its TOP N (and the 079 writer, P1b):
// which DuckDB call is a distance, where the server answers it as DuckDB does (the guard), and how far the
// two answers can be apart there (D2's a-priori bounds).
//
// Measured (measured/X1c-X1d.md): outside the guard the server fails an overflowing euclidean or dot with
// 8115 where DuckDB answers inf, and answers a cosine whose norms overflow or underflow with 1.0 or 0.0
// where DuckDB rescales and answers exactly. VECTOR_NORM(v, 'norminf') never fails, so it is the guard's
// measure: a row whose largest magnitude lies outside [lo, hi] is not left to the server's arithmetic.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"

namespace duckdb {

struct MSSQLCatalogScanBindData;

namespace mssql {

enum class VectorMetric : uint8_t { Euclidean, Dot, Cosine };

//! Whether a distance over this catalog scan's vectors may go to the server at all -- the scan's filters' and
//! its kNN's one answer: mssql_vector_pushdown on, and the scan's catalog reading a float32 vector as the bytes
//! it is stored in (MSSQLCatalog::ReadsVectorBytes). The bounds below hold for two computations over the same
//! float32 values; a session reading the vector as text computes over values one ulp off (review of #770).
bool VectorDistancePushdown(ClientContext &context, const MSSQLCatalogScanBindData &bind_data);

//! A DuckDB distance between two FLOAT[n] values: array_distance, array_negative_inner_product (or its alias),
//! array_inner_product (or array_dot_product: VECTOR_DISTANCE('dot') negated), array_cosine_distance.
struct VectorDistanceCall {
	VectorMetric metric = VectorMetric::Cosine;
	//! The dot product itself, where the server's 'dot' is its negation.
	bool negated = false;
	//! The two arguments, each a FLOAT[n] of the same n (a column or a constant; the caller decides which it takes).
	const Expression *left = nullptr;
	const Expression *right = nullptr;
	idx_t dimensions = 0;
};

//! The distance call `expr` is, or under a cast of its FLOAT result to DOUBLE (exact): false for anything else,
//! a DOUBLE[n] distance included (a binder's cast of the column to DOUBLE[n]: its value is not float32's, D2).
bool MatchVectorDistanceCall(const Expression &expr, VectorDistanceCall &call);

//! The distance a DuckDB function of this name computes (the bound call's and the parsed one's, spec 094 P1b):
//! false for any other name.
bool VectorDistanceByName(const std::string &name, VectorMetric &metric, bool &negated);

//! VECTOR_DISTANCE's metric name: 'euclidean', 'dot', 'cosine'.
const char *VectorMetricName(VectorMetric metric);

//! A distance as the server is given it, shared by the scan's TOP N and the 079 writer (P1b): the guard over its
//! column operands, their NULL tests, and VECTOR_DISTANCE itself.
struct VectorDistanceSql {
	//! `c IS NULL [OR d IS NULL]`.
	std::string null_tests;
	//! `VECTOR_NORM(c, 'norminf') BETWEEN lo AND hi [AND ...]` (`<= hi` with no lower end); norminf never fails.
	std::string inside;
	//! `VECTOR_DISTANCE('<metric>', a, b)`, negated for the inner product ('dot' is its negation).
	std::string distance;
};
//! From each operand's SQL (a column's, or a constant's parameter) and the guard's ends (`lo` empty: none).
VectorDistanceSql BuildVectorDistanceSql(VectorMetric metric, bool negated, const std::string &left, bool left_column,
										 const std::string &right, bool right_column, const std::string &lo,
										 const std::string &hi);
//! ORDER BY a distance: the rows by class -- the values, then the rows outside the guard, last in either direction so
//! they take no place of a value in TOP (k) (owner, 2026-12-10), and NULL where the query puts it -- then the values
//! in the direction asked. The distance is not computed outside the guard (a CASE). `value`, when given, is the second
//! key instead: a result column's name, so the server computes the distance once (X8: a fifth of its CPU).
std::string VectorDistanceOrderTerms(const VectorDistanceSql &sql, bool descending, bool nulls_first,
									 const std::string &value = std::string());

//! A constant FLOAT[n]'s largest magnitude and its euclidean norm, from its float32 elements in double.
struct VectorConstantFacts {
	double max_abs = 0;
	double norm2 = 0;
};
//! False for a NULL value, a NULL element or a non-finite one (a vector holds none).
bool VectorConstantFactsOf(const Value &value, VectorConstantFacts &facts);

//! The range of VECTOR_NORM(v, 'norminf') inside which the server's float32 arithmetic of `metric` over n
//! dimensions neither overflows nor (cosine) lets the norms' product fall below FLT_MIN: there both sides
//! compute the same formula and differ only by rounding (D2's bounds). `lo` 0 means no lower end. Against a
//! constant its facts narrow the range; between two columns (`q` nullptr) the range holds for either side
//! whatever the other's. False when the constant itself lies outside it: nothing is pushed.
struct VectorGuard {
	double lo = 0;
	double hi = 0;
};
bool VectorGuardFor(VectorMetric metric, idx_t dimensions, const VectorConstantFacts *q, VectorGuard &guard);

//! D2's a-priori bounds on |DuckDB's value - the server's| inside the guard, each with both implementations'
//! float32 rounding (gamma_k = k u / (1 - k u), u = 2^-24) and an absolute term for products and squares that
//! fall below the normal range. |v| and |q| are upper bounds of the norms (the caller's: sqrt(n) |v|inf for a
//! column, exact on the server):
//!   cosine:    CosineBound(n), absolute;
//!   euclidean: on the squared distance, SquaredEuclideanFactor(n) * (|v| + |q|)^2 + UnderflowTerm(n);
//!   dot:       DotFactor(n) * |v| * |q| + UnderflowTerm(n).
double CosineBound(idx_t dimensions);
double SquaredEuclideanFactor(idx_t dimensions);
double DotFactor(idx_t dimensions);
double UnderflowTerm(idx_t dimensions);
//! The relative rounding of one float32 operation, u = 2^-24.
constexpr double FLOAT32_UNIT_ROUNDOFF = 5.9604644775390625e-08;

}  // namespace mssql
}  // namespace duckdb
