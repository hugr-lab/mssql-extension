// Filter Encoder
// Feature: 013-table-scan-filter-refactor
//
// NAMING CONVENTION:
// - Namespace: duckdb::mssql (MSSQL-specific module)
// - Types in duckdb::mssql do NOT use MSSQL prefix

#pragma once

#include <string>
#include <vector>
#include "duckdb.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/filter/conjunction_filter.hpp"
#include "duckdb/planner/filter/constant_filter.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/in_filter.hpp"
#include "duckdb/planner/filter/null_filter.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "pushdown/mssql_expression_vocabulary.hpp"

namespace duckdb {
struct MSSQLColumnInfo;
namespace mssql {
struct SqlParamSet;
}
}  // namespace duckdb

namespace duckdb {
namespace mssql {

//------------------------------------------------------------------------------
// Result Structures
//------------------------------------------------------------------------------

/**
 * Result of encoding an entire filter set.
 */
struct FilterEncoderResult {
	std::string where_clause;  // Complete WHERE clause (without "WHERE" keyword)
	// True if some filter was not pushed to the server. DIAGNOSTIC ONLY — it
	// gates nothing. What actually makes a refused filter safe is `unhandled`,
	// which the scan arms as a client-side net; 2.0 does not re-apply
	// TableFilters behind a filter_pushdown scan. Never set this in place of
	// populating `unhandled`.
	bool needs_duckdb_filter;
	// The filters that were not pushed, keyed by projected column index. On 2.0
	// DuckDB does NOT re-apply TableFilters behind a filter_pushdown scan — a
	// refused filter silently returns wrong rows unless the scan applies it
	// itself (the client-filter net in table_scan.cpp). Pointers alias the
	// TableFilterSet owned by the physical operator, which outlives the scan.
	std::vector<std::pair<idx_t, const TableFilter *>> unhandled;
};

//------------------------------------------------------------------------------
// Encoding Context
//------------------------------------------------------------------------------

/**
 * What a column reference stands for, when the expression is not over one
 * scan's projection: spec 080 PR 4b renders a MERGE's conditions and values,
 * whose references are to the target table and to the staged source. Set on
 * ExpressionEncodeContext::resolver, it answers every BoundColumnRefExpression
 * in place of column_ids / column_names / mssql_columns. Such a context
 * leaves column_ids empty and sets no PK info, so no reference is a rowid
 * (asserted in FilterEncoder::EncodeExpression).
 *
 * Resolve is asked several times for one reference (the peer of a constant,
 * the #426 checks, the rendering) and for references in expressions that end
 * up refused, so it must have no side effects; the column it returns is held
 * while the expression is encoded and must outlive the encode.
 */
class ColumnResolver {
public:
	virtual ~ColumnResolver() = default;
	//! The reference's T-SQL in `sql` and the SQL Server column it is in
	//! `column` (nullptr when none: a constant compared with it is then
	//! declared from its own type). False: the reference cannot be rendered,
	//! and neither can the expression holding it.
	virtual bool Resolve(const BoundColumnRefExpression &expr, std::string &sql,
						 const MSSQLColumnInfo *&column) const = 0;
	//! #806: the reference is a value DuckDB wrote (a staged MERGE's `#src`), never one its read gives as NULL, so it
	//! is written as itself whatever `column` says.
	virtual bool IsStagedValue(const BoundColumnRefExpression &expr) const {
		return false;
	}
};

/**
 * Context for expression encoding, passed through recursive calls.
 */
struct ExpressionEncodeContext {
	const std::vector<column_t> &column_ids;	   // Projection mapping
	const std::vector<std::string> &column_names;  // All table column names
	const std::vector<LogicalType> &column_types;  // All table column types
	int depth;									   // Current recursion depth
	static constexpr int MAX_DEPTH = 100;		   // Maximum nesting depth

	// PK info for rowid filter pushdown (Spec 001-pk-rowid-semantics)
	const std::vector<std::string> *pk_column_names = nullptr;
	const std::vector<LogicalType> *pk_column_types = nullptr;
	bool pk_is_composite = false;

	// Inside an EXPRESSION_FILTER: the escaped name of the column the filter is
	// attached to. The 2.0 filter combiner replaces the column reference with
	// BoundReference(0), so the name travels here instead of in the expression.
	const std::string *filter_column = nullptr;

	// Spec 076: when `params` is set, a constant becomes a @pN parameter
	// registered there instead of a literal in the text (see
	// FilterEncoder::EncodeConstantValue). `mssql_columns` is parallel to
	// column_names and supplies the SQL Server type the parameter is declared
	// from; `filter_column_info` is the LEGACY_* filter's own column;
	// `constant_peer` is the column the constant being encoded is compared
	// with, set by the comparison for the constant side only and not
	// inherited by children (a constant inside `col + 1` has no peer).
	mssql::SqlParamSet *params = nullptr;
	const std::vector<MSSQLColumnInfo> *mssql_columns = nullptr;
	const MSSQLColumnInfo *filter_column_info = nullptr;
	const MSSQLColumnInfo *constant_peer = nullptr;
	// Issue #426: the comparison that constant takes part in, as seen from the
	// column (`5 < k` is COMPARE_GREATERTHAN; an IN item COMPARE_EQUAL), set
	// with `constant_peer` and not inherited either. A DATETIME peer moves the
	// constant onto the tick it decides by (FilterEncoder::EncodeConstantValue).
	ExpressionType constant_comparison = ExpressionType::INVALID;

	// DuckDB's error_on_division_by_zero as the asking session has it. False
	// makes `x % 0` NULL in DuckDB and error 8134 on the server, so `%` must
	// not be pushed -- the same answer the remote-pushdown writer gives
	// (roborev 1819 finding 3). Carried here because the encoder's walk has no
	// ClientContext; set by BuildEncodeContext and inherited by children.
	bool division_by_zero_errors = true;

	// The query's context, where the caller has one (BuildEncodeContext's planner callbacks; inherited): a
	// datetimeoffset's year is the session TimeZone's, its bounds ICU's in this context (mssql_session_zone).
	// Without it such a year is not pushed.
	ClientContext *client_context = nullptr;

	// Spec 080 PR 4b: when set, what every column reference stands for (see
	// ColumnResolver); column_ids / column_names / mssql_columns are not
	// consulted for one. Inherited by children.
	const ColumnResolver *resolver = nullptr;

	// Spec 080 PR 4b: write an exact numeric widening cast -- an integer to a
	// wider integer or to a decimal that holds it, a decimal to a wider one --
	// as CAST(... AS ...) instead of refusing it. The staged MERGE sets it: its
	// values mix the target's columns with the source's wider types
	// (`t.v + len(...)` is `CAST(v AS BIGINT) + ...`). The scan path sets it too
	// (#515: DuckDB casts an integer beside a decimal, a narrower decimal beside a wider one). Inherited by children.
	bool widening_casts = false;
	//! The column reference being encoded is the direct operand of IS [NOT] NULL, which a column
	//! read through a cast answers the same on the server: the cast is NULL exactly when the column
	//! is (issue #514). Not inherited by child(), so it reaches no deeper expression.
	bool null_test_operand = false;
	//! Spec 094 P1: the column reference being encoded is an argument of VECTOR_DISTANCE / VECTOR_NORM, which
	//! read the stored vector itself, not a comparison of the value DuckDB reads: a vector column's
	//! comparison_differs does not apply. Not inherited by child().
	bool vector_operand = false;
	//! Spec 094 P2: the column reference being encoded is the operand of a server spatial method (STIsValid,
	//! STEnvelope), which reads the stored shape itself, not a comparison of the value DuckDB reads. Not inherited
	//! by child().
	bool spatial_operand = false;
	//! Spec 094 D0: the caller keeps the expression in the plan, so DuckDB applies it again, and takes a
	//! superset result (ExpressionEncodeResult::superset) as such: ComplexFilterPushdown alone. Not inherited by
	//! child(): only an AND or an OR hands it to its children, so any other parent refuses a superset.
	bool allow_superset = false;
	//! Spec 094 P1: VectorDistancePushdown, read by the caller (mssql_vector_pushdown, and the catalog reading a
	//! float32 vector as its bytes); a vector distance is not pushed without it. Inherited by children.
	bool vector_pushdown = false;
	//! Spec 094 P2: mssql_spatial_pushdown, read by the caller; a spatial predicate is not pushed without it.
	//! Inherited by children.
	bool spatial_pushdown = false;
	//! #806: a datetime2(7) read as TIMESTAMP_NS (MSSQLColumnInfo::ReadsTimestampNsRange) is written as itself, not
	//! as the value the read gives (TimestampNsReadValue, NULL past 1677-2262): set by a caller that tests the read's
	//! range around the whole condition (FilterEncoder::EncodeScanCondition), or that takes a superset (a join's
	//! filters, which the join checks again against the NULL read). Inherited by children.
	bool timestamp_ns_as_stored = false;

	ExpressionEncodeContext(const std::vector<column_t> &col_ids, const std::vector<std::string> &col_names,
							const std::vector<LogicalType> &col_types)
		: column_ids(col_ids), column_names(col_names), column_types(col_types), depth(0) {}

	// Set PK information for rowid filter pushdown
	void SetPKInfo(const std::vector<std::string> *names, const std::vector<LogicalType> *types, bool composite) {
		pk_column_names = names;
		pk_column_types = types;
		pk_is_composite = composite;
	}

	// Check if PK info is available
	bool HasPKInfo() const {
		return pk_column_names != nullptr && !pk_column_names->empty();
	}

	// Create child context with incremented depth (copies PK info)
	ExpressionEncodeContext child() const {
		ExpressionEncodeContext ctx(column_ids, column_names, column_types);
		ctx.depth = depth + 1;
		ctx.pk_column_names = pk_column_names;
		ctx.pk_column_types = pk_column_types;
		ctx.pk_is_composite = pk_is_composite;
		ctx.filter_column = filter_column;
		ctx.params = params;
		ctx.mssql_columns = mssql_columns;
		ctx.filter_column_info = filter_column_info;
		ctx.division_by_zero_errors = division_by_zero_errors;
		ctx.client_context = client_context;
		ctx.resolver = resolver;
		ctx.widening_casts = widening_casts;
		ctx.vector_pushdown = vector_pushdown;
		ctx.spatial_pushdown = spatial_pushdown;
		ctx.timestamp_ns_as_stored = timestamp_ns_as_stored;
		return ctx;
	}

	bool at_max_depth() const {
		return depth >= MAX_DEPTH;
	}
};

//------------------------------------------------------------------------------
// Filter Encoder Class
//------------------------------------------------------------------------------

/**
 * Main filter encoder class.
 * Converts DuckDB filter expressions to T-SQL WHERE clauses.
 */
class FilterEncoder {
public:
	/**
	 * Encode a TableFilterSet to a T-SQL WHERE clause.
	 *
	 * @param filters The DuckDB filter set (may be nullptr)
	 * @param column_ids Projection mapping: projected index → table column index
	 * @param column_names All table column names
	 * @param column_types All table column types
	 * @return FilterEncoderResult with WHERE clause and re-filter flag
	 *
	 * Contract:
	 * - If filters is nullptr or empty, returns empty where_clause
	 * - If any filter cannot be pushed, needs_duckdb_filter is true
	 * - All column references are bracket-escaped
	 * - All string literals use N'' prefix
	 * - Result is valid T-SQL syntax
	 */
	static FilterEncoderResult Encode(const TableFilterSet *filters, const std::vector<column_t> &column_ids,
									  const std::vector<std::string> &column_names,
									  const std::vector<LogicalType> &column_types);

	/**
	 * Spec 076: the same, with the SQL Server column types and a parameter
	 * sink. With `params` non-null every constant is rendered as @pN and
	 * registered there, declared from the column it is compared with; the
	 * caller wraps the statement with SqlParamSet::ExecuteSqlRequest.
	 */
	//! `division_by_zero_errors` is DuckDB's error_on_division_by_zero as the
	//! asking session has it; it decides whether `%` may be pushed at all (see
	//! ExpressionVocabulary::FunctionFor). **No default on purpose**: the gate
	//! was added to the planner's dry run and missed here, so the execution-time
	//! encode kept pushing a `%` the dry run would refuse. A new call site has
	//! to answer the question rather than inherit a silent `true`.
	//! `context`, the query's (null where there is none): DuckDB's answer to whether a filter keeps a NULL row,
	//! which a datetime2(7) read as TIMESTAMP_NS needs to be filtered by its stored value (#806); without it such a
	//! filter is written over the value the read gives, which no index serves.
	static FilterEncoderResult Encode(const TableFilterSet *filters, const std::vector<column_t> &column_ids,
									  const std::vector<std::string> &column_names,
									  const std::vector<LogicalType> &column_types,
									  const std::vector<MSSQLColumnInfo> *mssql_columns, mssql::SqlParamSet *params,
									  bool division_by_zero_errors, ClientContext *context);

	//! A filter the scan's planner callback pushes (ComplexFilterPushdown), a condition of the WHERE: as
	//! EncodeSearchCondition, but a condition on one datetime2(7) read as TIMESTAMP_NS is written over its stored
	//! value with the read's range tested around it, as DuckDB answers on a NULL row (#806). `context` is the query's.
	static ExpressionEncodeResult EncodeScanCondition(const Expression &condition, const ExpressionEncodeContext &ctx,
													  ClientContext &context);

	/**
	 * A constant in the text: its literal, or -- with ctx.params set -- a @pN
	 * registered in the sink and declared from `peer` (the column it is
	 * compared with) or, with no peer, from the constant's own type. A NULL, a
	 * type with no SQL Server declaration, and a set at MAX_PARAMS stay
	 * literal. Against a DATETIME peer, in a comparison ctx names
	 * (`constant_comparison`), the constant is the tick that decides it, in
	 * the column's own type (issue #426). Public for the unit test.
	 */
	static std::string EncodeConstantValue(const Value &value, const LogicalType &type,
										   const ExpressionEncodeContext &ctx, const MSSQLColumnInfo *peer);

	/**
	 * The T-SQL declaration a parameter compared with `column` gets (spec 076
	 * W1): the column's kind, never narrower than the constant. Empty when the
	 * column's type is not one a parameter can carry (xml, sql_variant, a UDT).
	 * Public for the unit test.
	 */
	static std::string DeclarationForColumn(const MSSQLColumnInfo &column, const Value &value, const LogicalType &type);

	//--------------------------------------------------------------------------
	// Utility Functions (public for testing)
	//--------------------------------------------------------------------------

	/**
	 * Convert DuckDB Value to T-SQL literal.
	 */
	static std::string ValueToSQLLiteral(const Value &value, const LogicalType &type);

	/**
	 * Get T-SQL comparison operator for DuckDB ExpressionType.
	 * @param type The ExpressionType
	 * @param out_operator Output: the SQL operator string
	 * @return true if supported, false otherwise
	 */
	static bool GetComparisonOperator(ExpressionType type, std::string &out_operator);

	/**
	 * Get T-SQL arithmetic operator for DuckDB ExpressionType.
	 * @param type The ExpressionType
	 * @param out_operator Output: the SQL operator string
	 * @return true if supported, false otherwise
	 */
	static bool GetArithmeticOperator(ExpressionType type, std::string &out_operator);

	/**
	 * Escape SQL Server LIKE special characters in pattern.
	 * Escapes: % → [%], _ → [_], [ → [[]
	 */
	static std::string EscapeLikePattern(const std::string &pattern);

	/**
	 * Encode a DuckDB Expression to T-SQL.
	 * Used by pushdown_complex_filter callback for expressions that cannot
	 * be represented as simple TableFilter objects (e.g., year(col) = 2024).
	 */
	static ExpressionEncodeResult EncodeExpression(const Expression &expr, const ExpressionEncodeContext &ctx);

	//! Spec 094 P2 / P3: a spatial predicate (DuckDB's lowercase name) whose matches imply the two shapes' envelopes
	//! meet -- or, `within_distance`, that they come within its third argument of each other (ST_DWithin).
	static bool IsSpatialSupersetPredicate(const std::string &lower_name, bool &within_distance);
	//! EncodeExpression's body; the public entry adds the parameter rollback: a
	//! refused expression leaves nothing in the sink (spec 076).
	static ExpressionEncodeResult EncodeExpressionImpl(const Expression &expr, const ExpressionEncodeContext &ctx);

	/**
	 * Encode a DuckDB Expression as a T-SQL SEARCH CONDITION (a predicate valid
	 * directly after WHERE). Identical to EncodeExpression except that a BOOLEAN
	 * *value* (a bit column / constant / cast, which SQL Server rejects after
	 * WHERE — error 4145) is coerced to `(<value> = 1)`. Use this at every
	 * predicate position (top-level filter, AND/OR child, NOT operand, CASE
	 * `WHEN` operand); use EncodeExpression for value operands, where a bare bit
	 * is legal.
	 */
	static ExpressionEncodeResult EncodeSearchCondition(const Expression &expr, const ExpressionEncodeContext &ctx);
	//! A value to assign (issue #636: a staged MERGE's SET and INSERT values): EncodeExpression, but a search condition
	//! -- `t.n < 0`, `t.n IS NULL`, `a AND b` -- written as the bit value DuckDB gives it
	//! (ExpressionVocabulary::AsValue), where T-SQL refuses a predicate (102 / 156).
	static ExpressionEncodeResult EncodeValue(const Expression &expr, const ExpressionEncodeContext &ctx);

	//! Spec 094 P0: how the filters a join pushed into a scan are sent.
	struct JoinFilterOptions {
		//! mssql_join_filter_pushdown. Off: issue #758's rule alone -- a join's plain comparison (min == max) sent
		//! where the server decides it as DuckDB does, nothing unwrapped (IN lists, min / max, a prefix range) and
		//! nothing rewritten (a string's UTF-8 bytes, a datetime2(7) bound).
		bool pushdown = true;
		//! DmlCapabilities::utf8_collations: a string's range is sent as its UTF-8 bytes (else dropped).
		bool utf8_bytes = false;
		//! Spec 094 P3: mssql_spatial_pushdown -- a spatial join's bounding-box hint rendered as P2a's envelope test.
		bool spatial = false;
	};

	/**
	 * Spec 094 P0 (issue #758): the filters a join pushed into this scan (op.dynamic_filters), each as the SQL
	 * the server can narrow the scan by without losing a row the join matches -- a superset, which the join
	 * narrows, as it re-checks every row it gets. A filter that cannot be sent so is dropped: neither sent nor
	 * armed client-side. Per column (join_filter_encoder.cpp):
	 * - an optional wrapper unwrapped (with options.pushdown), a bloom filter dropped;
	 * - an equality and an IN list sent as a written filter is (the server's is only wider);
	 * - a range sent as written where SendsJoinRange holds; on a string as its UTF-8 bytes with the bounds
	 *   made non-strict (options.utf8_bytes); on a datetime2(7) read as TIMESTAMP_NS with the bound rounded
	 *   outward onto the 100 ns step; elsewhere dropped;
	 * - a prefix range over an integer key as the bounds of the keys it holds (PrefixRangeFilter::LookupRange).
	 * Same arguments as Encode; returns the conditions to AND into the WHERE clause.
	 */
	static std::vector<std::string> EncodeJoinFilters(const TableFilterSet &filters,
													  const std::vector<column_t> &column_ids,
													  const std::vector<std::string> &column_names,
													  const std::vector<LogicalType> &column_types,
													  const std::vector<MSSQLColumnInfo> *mssql_columns,
													  mssql::SqlParamSet *params, bool division_by_zero_errors,
													  const JoinFilterOptions &options);

	//! Issue #758: whether a range comparison on `col` is decided on the server as DuckDB decides it: a column that
	//! orders as DuckDB orders it, or a binary / varbinary (its ranges rendered with the lengths deciding a tie,
	//! #639). A string is not, under any collation (BIN2 too: the server pads with spaces, 'ab' < 'ab' + TAB is
	//! false; nvarchar orders by UTF-16 code units, a code-page varchar by its bytes).
	static bool SendsJoinRange(const MSSQLColumnInfo &col);

private:
	//--------------------------------------------------------------------------
	// TableFilter Encoding
	//--------------------------------------------------------------------------

	/**
	 * Encode a single TableFilter to T-SQL.
	 */
	static ExpressionEncodeResult EncodeFilter(const TableFilter &filter, const std::string &column_name,
											   const LogicalType &column_type, const ExpressionEncodeContext &ctx);

	/**
	 * Encode CONSTANT_COMPARISON filter (col OP value).
	 */
	static ExpressionEncodeResult EncodeConstantComparison(const LegacyConstantFilter &filter,
														   const ExpressionEncodeContext &ctx,
														   const std::string &column_name,
														   const LogicalType &column_type);

	/**
	 * Encode IS_NULL filter.
	 */
	static ExpressionEncodeResult EncodeIsNull(const std::string &column_name);

	/**
	 * Encode IS_NOT_NULL filter.
	 */
	static ExpressionEncodeResult EncodeIsNotNull(const std::string &column_name);

	/**
	 * Encode IN_FILTER (col IN (values)).
	 */
	static ExpressionEncodeResult EncodeInFilter(const LegacyInFilter &filter, const std::string &column_name,
												 const LogicalType &column_type, const ExpressionEncodeContext &ctx);

	/**
	 * Encode CONJUNCTION_AND filter.
	 * Partial pushdown allowed: unsupported children are skipped.
	 */
	static ExpressionEncodeResult EncodeConjunctionAnd(const LegacyConjunctionAndFilter &filter,
													   const std::string &column_name, const LogicalType &column_type,
													   const ExpressionEncodeContext &ctx);

	/**
	 * Encode CONJUNCTION_OR filter.
	 * All-or-nothing: if any child unsupported, entire OR is skipped.
	 */
	static ExpressionEncodeResult EncodeConjunctionOr(const LegacyConjunctionOrFilter &filter,
													  const std::string &column_name, const LogicalType &column_type,
													  const ExpressionEncodeContext &ctx);

	/**
	 * Encode EXPRESSION_FILTER (arbitrary expression).
	 */
	static ExpressionEncodeResult EncodeExpressionFilter(const ExpressionFilter &filter,
														 const ExpressionEncodeContext &ctx);

	//--------------------------------------------------------------------------
	// Expression Encoding Helpers
	//--------------------------------------------------------------------------

	/**
	 * Encode a function call expression.
	 */
	static ExpressionEncodeResult EncodeFunctionExpression(const BoundFunctionExpression &expr,
														   const ExpressionEncodeContext &ctx);

	/**
	 * Encode a comparison expression (left OP right).
	 */
	static ExpressionEncodeResult EncodeComparisonExpression(const BoundFunctionExpression &expr,
															 const ExpressionEncodeContext &ctx);

	//! Spec 094 P1 (D2): `distance_side` a vector distance (MatchVectorDistanceCall) compared, `comparison` as
	//! seen from it, with `constant_side`. True when it is one: `result` then holds the superset (D0) -- the
	//! guard's CASE, the threshold widened by D2's bound -- or the refusal. False leaves it to the caller.
	static bool EncodeDistanceComparison(const Expression &distance_side, ExpressionType comparison,
										 const Expression &constant_side, const ExpressionEncodeContext &ctx,
										 ExpressionEncodeResult &result);

	//! Spec 094 P2 (D3): `expr` a spatial predicate of a geometry / geography column and a constant GEOMETRY
	//! (SpatialPredicateOf). True when it is one: `result` then holds the superset (D0) -- the row's envelope
	//! against the constant's extent -- or the refusal. False leaves it to the caller.
	static bool EncodeSpatialPredicate(const BoundFunctionExpression &expr, const ExpressionEncodeContext &ctx,
									   ExpressionEncodeResult &result);

	/**
	 * Encode an operator expression (+, -, *, /, etc.).
	 */
	static ExpressionEncodeResult EncodeOperatorExpression(const BoundOperatorExpression &expr,
														   const ExpressionEncodeContext &ctx);

	/**
	 * Encode a CASE expression.
	 */
	static ExpressionEncodeResult EncodeCaseExpression(const BoundCaseExpression &expr,
													   const ExpressionEncodeContext &ctx);

	/**
	 * Encode a BETWEEN expression (input BETWEEN lower AND upper).
	 */
	static ExpressionEncodeResult EncodeBetweenExpression(const BoundFunctionExpression &expr,
														  const ExpressionEncodeContext &ctx);

	/**
	 * Encode a column reference.
	 */
	static ExpressionEncodeResult EncodeColumnRef(const BoundColumnRefExpression &expr,
												  const ExpressionEncodeContext &ctx);

	/**
	 * Encode a constant value.
	 */
	static ExpressionEncodeResult EncodeConstant(const BoundConstantExpression &expr,
												 const ExpressionEncodeContext &ctx);

	/**
	 * Encode a conjunction (AND/OR) expression.
	 */
	static ExpressionEncodeResult EncodeConjunctionExpression(const BoundConjunctionExpression &expr,
															  const ExpressionEncodeContext &ctx);

	//--------------------------------------------------------------------------
	// LIKE Pattern Helpers
	//--------------------------------------------------------------------------

	/**
	 * Encode prefix/suffix/contains pattern function.
	 * @param function_name One of: prefix, suffix, contains
	 * @param column_expr The column expression
	 * @param pattern_expr The pattern expression
	 * @param ctx Encoding context
	 */
	static ExpressionEncodeResult EncodeLikePattern(const std::string &function_name, const Expression &column_expr,
													const Expression &pattern_expr, const ExpressionEncodeContext &ctx);

	//--------------------------------------------------------------------------
	// Rowid Filter Pushdown Helpers (Spec 001-pk-rowid-semantics)
	//--------------------------------------------------------------------------

	/**
	 * Check if an expression is a rowid column reference.
	 */
	static bool IsRowidColumn(const Expression &expr, const ExpressionEncodeContext &ctx);

	/**
	 * Encode rowid = value for scalar or composite PK.
	 * Returns: T-SQL condition using PK columns, or empty if not supported.
	 */
	static ExpressionEncodeResult EncodeRowidEquality(const Expression &value_expr, const ExpressionEncodeContext &ctx);
};

}  // namespace mssql
}  // namespace duckdb
