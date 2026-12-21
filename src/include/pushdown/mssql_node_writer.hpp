#pragma once

//===----------------------------------------------------------------------===//
// Spec 079: the node writer behind SQLWriter -- INTERNAL to src/pushdown.
// Its methods are split by concern: mssql_node_writer_from.cpp (relations,
// column resolution, FROM, derived tables, CTEs, keys and the gain),
// _select.cpp (a SELECT node: its steps, its select list, LIMIT / OFFSET),
// _aggregates.cpp (GROUP BY and the aggregates), _order.cpp (ORDER BY, and the
// sort keys of an ordered aggregate or a window), _setops.cpp (set
// operations), _values.cpp (constants, arithmetic, casts, CASE,
// comparisons, IN / BETWEEN / LIKE, predicates), _subqueries.cpp (correlation
// and subquery expressions); the free helpers below in mssql_node_writer.cpp.
// The public SQLWriter, ColumnTypeName, the counters and PushesMoreThanScan
// stay in mssql_sql_writer.cpp.
//===----------------------------------------------------------------------===//

#include "catalog/mssql_column_info.hpp"
#include "pushdown/mssql_sql_writer.hpp"
#include "pushdown/mssql_year_range.hpp"
#include "query/mssql_identifier.hpp"
#include "query/mssql_sql_params.hpp"

#include <deque>
#include <functional>
#include <limits>

#include "duckdb/common/enums/date_part_specifier.hpp"
#include "duckdb/parser/expression/between_expression.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

namespace duckdb {
namespace mssql {

struct VectorDistanceSql;

namespace node_writer {

//! A SQL Server type whose values `=`, `<` … compare as DuckDB compares the
//! column's DuckDB type, for a constant cast to that type. PR B's list: exact
//! numerics, bit, date and the character types (D4: their sets are the
//! server's, under the column's collation). Time-of-day and the datetime
//! family wait for PR C: a constant finer than the column's precision is
//! ROUNDED into the parameter on the server and compared exactly by DuckDB
//! (the #358 lesson), which needs its own rule. text / ntext / xml / the
//! cast-required types cannot be compared with `=` at all.
enum class ComparableKind { None, Boolean, ExactNumeric, Float, Date, String };

ComparableKind KindOf(const MSSQLColumnInfo &column);

//! A builtin DuckDB type named by a cast target with no modifiers: what the
//! rewriter's constant folding leaves for `DATE '2024-01-01'`.
bool BuiltinTypeOf(const TypeExpression &type, LogicalTypeId &out);

//! A constant geometry as the rewriter hands it over (it folds any constant GEOMETRY expression first): WKT text
//! (`'POINT(1 2)'`), WKB (`X'…'`), `st_geomfromwkb(…)` of one, `CAST(… AS GEOMETRY[(crs)])`, `st_setcrs(…, 'crs')`,
//! nested. `wkb` its bytes, `crs` the outermost CRS named (empty: none). False for anything else.
bool ReadSpatialConstant(const ParsedExpression &expr, std::string &wkb, std::string &crs, std::string &why);

//! Spec 094 P2b: a DuckDB name (lowercase) of a spatial predicate the writer sends as the server's method, or
//! vetoes by name (ST_Crosses).
bool IsSpatialPredicateName(const std::string &lower_name);

//! Spec 094 P4: a DuckDB name (lowercase) of a spatial function the writer maps (ST_X / ST_Y, ST_IsEmpty,
//! ST_GeometryType -- the last in a condition only), or vetoes by name (ST_NumPoints, ST_Area, ST_Length: X5).
bool IsSpatialFunctionName(const std::string &lower_name);

//! A call in DuckDB's own namespace: unqualified, or the rewriter's "system".main -- never a schema's function
//! of the same name (`dbo.st_x(g)`, a server UDF the writer must not replace with a method).
bool IsBuiltinCall(const FunctionExpression &fn);

//! #515: a date-part call the writer maps -- year / month / day / hour / minute / second (`dayofmonth` too), or
//! date_part / datepart with a constant part naming one -- and its argument. False for anything else, a call
//! qualified by a schema included.
bool DatePartCallOf(const FunctionExpression &fn, DatePartSpecifier &part, const ParsedExpression *&arg);

//! #515: the argument of `year(x)` / `date_part('year', x)` / `extract(year FROM x)`; false for anything else.
bool YearCallArgument(const ParsedExpression &expr, const ParsedExpression *&arg);

//! #515: an integer literal (`2026`, `-5`).
bool IntegerLiteralOf(const ParsedExpression &expr, int64_t &out);

//! Spec 094 P2b: one operand of a spatial predicate -- a geometry / geography column (a geography in its planar
//! form) or a constant shape (a geometry parameter).
struct SpatialShape {
	//! A column's own SQL (the shape as stored) or the constant's parameter / literal.
	std::string sql;
	bool is_column = false;
	bool geography = false;
};

//! An operand of an expression the writer renders, with what its type rules
//! need. A constant has no type of its own in the parsed tree -- the binder
//! gives it one from what it meets -- so it waits (`constant`) until its peer
//! is known, and is then typed as DuckDB would type it or vetoed.
struct Operand {
	std::string sql;
	//! Its DuckDB type; INVALID when the writer cannot know it for sure (a
	//! decimal product: DuckDB's and the server's scales differ).
	LogicalType type;
	//! How a constant compared with / combined with it is typed.
	ComparableKind kind = ComparableKind::None;
	//! The table column it IS, for a plain column reference.
	const MSSQLColumnInfo *column = nullptr;
	//! #806: a datetime2(7) read as TIMESTAMP_NS, whose `sql` is the value the read gives (NULL past 1677-2262,
	//! MSSQLColumnInfo::TimestampNsReadValue): the column itself, which IS [NOT] NULL tests with the read's range
	//! (sargable). Empty otherwise.
	std::string stored_sql;
	//! An untyped constant, awaiting its peer.
	const ParsedExpression *constant = nullptr;
	//! It is (a cast of) a division: NULL at a zero divisor where DuckDB says
	//! inf / NaN -- fine as a selected value, not under COALESCE, which would
	//! turn that NULL into its fallback.
	bool division = false;
	//! A floating-point aggregate (or a value computed from one): DuckDB and
	//! the server accumulate in different orders, so it differs in its last
	//! bits (spec 079 D2) -- recorded for a value, vetoed where it would choose
	//! rows (a condition, an ORDER BY, a DISTINCT).
	bool approximate = false;
	//! An aggregate the server orders as DuckDB does (COUNT, an exact SUM, MIN
	//! / MAX of a column that orders alike): an ORDER BY key.
	bool orderable = false;
	//! Never NULL (COUNT): no NULL placement to emulate when ordered.
	bool not_null = false;
	//! A window function's value (WriteWindow): under DISTINCT an ORDER BY names it by its alias, since the server
	//! does not take it written again for its select-list item (145, #710).
	bool window = false;
	//! The DuckDB type of the value as a result column, when the writer knows
	//! it (an aggregate); INVALID leaves it to the server's describe.
	LogicalType result_type;
	//! `result_type` is not what the wire decodes into: cast after the read.
	bool cast_result = false;
	//! A decimal whose DuckDB type the writer cannot tell: a CASE / COALESCE over a value cast back after the read (an
	//! integer SUM) with a constant beside it. Fine in a condition, not as a result column.
	bool type_uncertain = false;
	//! #515: a constant typed as its own literal (BindOwnTypedConstant), the narrowest DECIMAL holding it
	//! (`0.0001000000` decimal(4,4)) -- what a product past 38 digits is computed over on the server; INVALID
	//! otherwise.
	LogicalType own_digits;
	//! An integer `x + c`, `x - c`, `x * c` or `-x`: DuckDB's optimizer moves
	//! the constant across a comparison with a constant (MoveConstantsRule, on
	//! integral types; MoveUnaryMinusRule: `t - 5 > 3` is `t > 8` there) and
	//! never computes the value the server would -- and overflow on (tinyint
	//! `t - 5`, error 8115). A decimal or a double DuckDB computes as the
	//! server does.
	bool moves_constant = false;
	//! A DOUBLE's bound on its magnitude, from its types (an avg of a DECIMAL(p, s) is under 10^(p - s)) or its value
	//! (a constant); infinity when none is known (a float column). `+ - *` over DOUBLEs whose bounds rule an
	//! overflow out compute alike on both sides (IEEE); an overflow is inf in DuckDB and error 8115 on the server.
	double max_abs = std::numeric_limits<double>::infinity();
	//! A part of a string column (WriteSubstring): `column` describes it -- a varchar / nvarchar of the column's
	//! collation and length --, which a derived table carries out as a column's metadata, so it is grouped, compared
	//! and ordered as one.
	bool string_part = false;
	//! Spec 094 P1b: a vector distance (WriteVectorDistance), `sql` its value -- NULL outside the guard -- and this its
	//! parts, for an ORDER BY key; `approximate` is set too (DQ-1).
	std::shared_ptr<const VectorDistanceSql> distance;
};

struct OutputColumn {
	std::string name;	 // the name DuckDB gives the result column
	idx_t column_index;	 // into the table's columns; INVALID for a computed one
	//! A column read as itself (no CAST in BuildReadExpression): what an ORDER
	//! BY under DISTINCT can name (else T-SQL error 145).
	bool plain_read = false;
	//! A computed column's value.
	Operand value;
};

//! What unifies its operands' types (NodeWriter::Unify). CASE and COALESCE take DuckDB's common type of them, folded
//! from the ELSE for a CASE (bind_case_expression.cpp) and from the first operand for a COALESCE
//! (ResolveCoalesceType); NULLIF and a LAG / LEAD default take the first operand's type. COALESCE and NULLIF consume a
//! NULL (a division's NULL for inf would change their value).
enum class UnifyForm { Case, Coalesce, NullIf, WindowDefault };

//! The largest derived table / inlined CTE the writer renders.
constexpr size_t MAX_DERIVED_SQL = 1 << 20;

//! The aggregates the writer renders, by DuckDB name.
enum class AggregateKind { CountStar, Count, Sum, Avg, Min, Max, Stdev, StdevP, Var, VarP, StringAgg };

bool AggregateFor(const std::string &function_name, AggregateKind &out);

//! One aggregate call as the writer needs it, from a FunctionExpression or
//! from a window's aggregate (spec 079 PR E2): both carry their arguments as
//! FunctionArguments.
struct AggregateCall {
	const std::vector<FunctionArgument> &args;
	bool distinct;
	const ParsedExpression *filter;
	//! An ordered aggregate's ORDER BY (string_agg); null when none.
	const std::vector<OrderByNode> *orders;
	//! Exported state or a qualified name: not one of ours.
	bool foreign;
	std::string name;
	std::string text;
	//! ` OVER (...)` after every aggregate call, for a window's aggregate.
	std::string over;
};

//! Whether `expr` holds one of those aggregates -- what makes a node an
//! aggregate query in DuckDB's binder as in T-SQL.
bool ContainsAggregate(const ParsedExpression &expr);

//! Whether a node's own expressions hold a subquery (PR E1) -- not those of
//! a derived table in its FROM, which its own writer renders.
bool HasSubqueryExpression(const SelectNode &node);

//! A column GROUP BY and DISTINCT may take: one the server compares -- and
//! so groups -- as DuckDB does (strings under D4: their sets are the
//! server's). Geometry, xml and text are not comparable there at all (249,
//! 421); datetime2(7) reads values past 2262 as NULL (#168).
bool IsGroupable(const MSSQLColumnInfo &column);

//! #806: `out`, a reference to `column` written as `out.sql`, made the value DuckDB reads when the column is a
//! datetime2(7) read as TIMESTAMP_NS -- NULL past 1677-2262 (MSSQLColumnInfo::TimestampNsReadValue), the column
//! itself kept in `out.stored_sql`. Any other column is left as it is.
void ReadAsTimestampNs(const MSSQLColumnInfo &column, Operand &out);

//! Integer and exact-decimal types that arithmetic keeps as they are on both
//! sides: same-type operands give that type, overflow an error on both
//! (measured: tinyint UTINYINT, smallint, int, bigint; decimal(10,2) +
//! decimal(10,2) is DECIMAL(11,2) on both).
bool IsArithmeticType(const LogicalType &type);

//! Integer width rank, for a widening cast; -1 for a non-integer.
int IntegerRank(LogicalTypeId id);

//! One table of the FROM.
struct Relation {
	WriterTable table;
	std::string name;		// how the query names it: its alias, else the table's name
	std::string sql;		// how the statement names it: [r1] under a join, empty for one table
	bool nullable = false;	// on the NULL-supplying side of an outer join
	//! The right side of a SEMI / ANTI join: sent as an EXISTS / NOT EXISTS,
	//! its columns visible only in that join's own condition.
	bool semi = false;
	//! A subquery in FROM (PR E1): its node rendered as `(<T-SQL>) AS [rN]`;
	//! its columns are that node's results, already read (a CAST or a cast
	//! back applied inside).
	bool derived = false;
	std::string derived_sql;
	//! A subquery's column aliases (`AS s(a, b)`) as T-SQL's derived column list, ` ([a], [b])`; empty without them.
	std::string derived_columns;
	//! A derived table's total_input_rows / total_size_unknown.
	idx_t total_rows = 0;
	bool total_unknown = false;
};

//! A derived table's column as the outer node sees it. A column of the inner
//! node read as itself keeps that column's metadata -- its type, collation,
//! comparability; a computed one (an aggregate, arithmetic) gets metadata of
//! its type where the type maps to a T-SQL type whose values compare as
//! DuckDB's do, else it is opaque: selectable, never compared nor ordered.
MSSQLColumnInfo DerivedColumn(const std::string &name, const LogicalType &type);

class NodeWriter {
public:
	NodeWriter(const SQLWriterOptions &options, const SQLWriter::TableResolver &resolver, WrittenQuery &out,
			   std::string &why)
		: options_(options),
		  resolver_(resolver),
		  out_(out),
		  why_(why),
		  params_(&own_params_),
		  param_values_(&own_param_values_) {}
	//! A nested node's writer (a derived table): the statement's parameters
	//! are one set, numbered once, whichever node renders them.
	NodeWriter(NodeWriter &parent, WrittenQuery &out)
		: options_(parent.options_),
		  resolver_(parent.resolver_),
		  out_(out),
		  why_(parent.why_),
		  params_(parent.params_),
		  param_values_(parent.param_values_),
		  written_unqualified_(parent.written_unqualified_),
		  cte_parent_(&parent) {}
	//! A subquery in an expression (PR E1): it may name the columns of the
	//! nodes around it (correlation), so its relations are aliased past theirs.
	struct Correlated {};
	NodeWriter(NodeWriter &parent, WrittenQuery &out, Correlated) : NodeWriter(parent, out) {
		outer_ = &parent;
		alias_base_ = parent.alias_base_ + parent.relations_.size();
	}

	bool Write(const SelectNode &node);
	void SetWrittenUnqualified(const SQLWriter::QualificationProbe *probe) {
		written_unqualified_ = probe;
	}
	//! A SELECT, or a set operation (PR E1: nested in a subquery; the one at
	//! a statement's top stays with DuckDB, see MSSQLCatalog::RemoteExecute).
	bool WriteQueryNode(const QueryNode &node);
	//! Spec 080 D1: a pushed UPDATE / DELETE (mssql_node_writer_dml.cpp).
	bool WriteUpdate(const UpdateQueryNode &node);
	bool WriteDelete(const DeleteQueryNode &node);
	bool WriteInsert(const InsertQueryNode &node, const BaseTableRef &target);
	//! Spec 080 PR 4a: a MERGE whose source is in the same catalog, as one
	//! T-SQL MERGE (mssql_node_writer_dml.cpp).
	bool WriteMerge(const MergeQueryNode &node);

private:
	//! Write's steps, in its order. The CTEs registered, the node's shape checked (GROUP BY ALL, SAMPLE,
	//! no FROM), the select list's aliases noted.
	bool BeginSelect(const SelectNode &node);
	//! The relations collected and aliased, their columns' nullability, and the FROM written.
	bool WriteRelations(const SelectNode &node, std::string &from_sql);
	//! A node's DISTINCT / ORDER BY / LIMIT, as it wrote them.
	struct SelectModifiers {
		const OrderModifier *order = nullptr;
		const LimitModifier *limit = nullptr;
		int64_t limit_value = -1;  // -1: no LIMIT
		int64_t offset_value = 0;
		bool Limited() const {
			return limit_value >= 0;
		}
	};
	//! The modifiers the writer takes (one DISTINCT, one ORDER BY, one LIMIT, in that order); CollectModifiers
	//! finds them, ReadModifiers also reads the LIMIT / OFFSET counts and notes them.
	bool CollectModifiers(const SelectNode &node, SelectModifiers &modifiers);
	bool ReadModifiers(const SelectNode &node, SelectModifiers &modifiers);
	//! Whether the node aggregates: HAVING, or an aggregate in the select list, QUALIFY or ORDER BY.
	void NoteAggregates(const SelectNode &node, const OrderModifier *order);
	//! Under DISTINCT every result column is one the server compares as DuckDB does.
	bool CheckDistinctOutputs();
	bool WriteWhere(const SelectNode &node);
	bool WriteGroupByHaving(const SelectNode &node, const std::string &group_sql);
	//! The node's ORDER BY into `order_sql`, or (the ORDER BY rule, a vehicle's own node under
	//! SQLWriterOptions::sort_in_duckdb) none: a key the server orders otherwise leaves the whole ORDER BY and the
	//! LIMIT / OFFSET to DuckDB (`sorted_here` false, WrittenQuery::sorted_in_duckdb), when every key is a result
	//! column. Else as WriteOrder.
	bool WriteOrderOrLeaveIt(const SelectModifiers &modifiers, std::string &order_sql, bool &sorted_here);
	//! The ORDER BY rule: the 1-based position among the result columns of the column an ORDER BY key names -- a
	//! position, a result column's name (DuckDB looks there first), or a table column read as a result column.
	//! False for anything else (an expression); vetoes nothing.
	bool ResultColumnPosition(const ParsedExpression &key, idx_t &position);
	//! ORDER BY, and OFFSET / FETCH when the node has an OFFSET (a LIMIT alone is the select's TOP); `ORDER BY …
	//! OFFSET 0 ROWS` in a nested node, where T-SQL takes an ORDER BY only with TOP / OFFSET (1033).
	void WritePaging(const SelectModifiers &modifiers, const std::string &order_sql);
	//! The CROSS links no key equality of WHERE bounds.
	void CountUnboundedLinks(const SelectNode &node);
	//! WrittenQuery::gain_uncertain, and its value_divergence and input sizes.
	void NoteGain(bool limited);
	void NoteResultFacts();
	//! A result column whose value the server computes otherwise than DuckDB (a division's NULL for inf / NaN, a
	//! floating-point aggregate's last bits), here or in the derived table it is carried out of.
	bool OutputDiverges(const OutputColumn &output) const;

	bool WriteSetOperation(const SetOperationNode &node);
	//! WriteSetOperation's steps. The T-SQL keyword, spaces around it; a veto for BY NAME and for
	//! EXCEPT ALL / INTERSECT ALL.
	bool SetOperationKeyword(const SetOperationNode &node, const char *&keyword);
	//! Every member written by a writer of its own (kept in `children`, its result in `child_outs`) and
	//! joined by the keyword.
	bool WriteSetOperationMembers(const SetOperationNode &node, const char *keyword,
								  std::vector<WrittenQuery> &child_outs, std::vector<unique_ptr<NodeWriter>> &children,
								  std::string &sql);
	//! What the members say of one result column: every member a plain column of one server shape, any of
	//! them nullable, any of them a value that diverges.
	struct SetOperationColumn {
		bool plain = true;
		bool nullable = false;
		bool divergent = false;
	};
	//! One member's column `i` against the first member's: the vetoes, and `state` updated.
	bool CheckSetOperationMember(const NodeWriter &child, const WrittenQuery &child_out, const NodeWriter &first,
								 const WrittenQuery &first_out, idx_t i, bool compares, SetOperationColumn &state);
	//! Its string and server-converted types: columns of one type and collation, or a veto.
	bool CheckSetOperationServerTypes(const NodeWriter &child, const OutputColumn &output, const NodeWriter &first,
									  const OutputColumn &reference);
	//! The set operation's result column `i`, named and typed by the first member's.
	void AddSetOperationOutput(const NodeWriter &first, const WrittenQuery &first_out, idx_t i,
							   const SetOperationColumn &state);
	//! The members' picks_rows, gain, divergence and input sizes, into this node's.
	void MergeMemberFacts(const std::vector<WrittenQuery> &child_outs);
	//! The column of `columns` (the first `count`) a SET (`role` "SET") or an
	//! INSERT column list ("INSERT") names, by case-insensitive name, and not in
	//! `taken`, which it joins. A veto otherwise: no such column, two of them
	//! (a case-sensitive database), or named twice.
	bool TargetColumn(const std::vector<MSSQLColumnInfo> &columns, idx_t count, const std::string &name,
					  const char *role, std::vector<idx_t> &taken, idx_t &index);
	//! The target and the FROM / USING tables of an UPDATE / DELETE: the
	//! target is relation 0. False with a veto on anything but base tables,
	//! a view target, or a source the platform's form cannot take.
	bool CollectDmlRelations(const TableRef &target, const std::vector<const TableRef *> &sources);
	//! The FROM of the SQL Server form: the target as [r1], then the sources.
	bool WriteDmlFrom(const TableRef &target, const std::vector<const TableRef *> &sources, std::string &sql);
	//! A SET value: computed and typed as DuckDB writes it into the column.
	//! Spec 093 T6: a constant into a geometry / geography column -- a WKT string, or one cast to GEOMETRY -- as
	//! a parameter declared as the column's type (an RPC parameter of the UDT, the write kernel's bytes: no cast),
	//! or, unparameterized, the kernel's bytes as CAST(0x... AS geometry).
	bool WriteSpatialConstant(const ParsedExpression &expr, const MSSQLColumnInfo &column, std::string &sql);
	bool WriteSetValue(const ParsedExpression &expr, idx_t column, std::string &sql);
	//! The WHERE of an UPDATE / DELETE; empty when it has none.
	bool WriteDmlWhere(const ParsedExpression *condition, std::string &sql);
	//! One WHEN clause of a MERGE, `WHEN <when> [AND c] THEN <action>`.
	bool WriteMergeAction(const MergeIntoAction &action, MergeActionCondition when, std::string &sql);
	//! The `INSERT (…) VALUES (…)` / `INSERT DEFAULT VALUES` of a WHEN NOT
	//! MATCHED [BY TARGET] clause.
	bool WriteMergeInsert(const MergeIntoAction &action, std::string &sql);
	//! A CTE of a WITH clause, inlined where it is referenced (PR E1): T-SQL's
	//! WITH stands only at a statement's top, and the server inlines its own
	//! CTEs anyway. DuckDB evaluates one once, so a body that is not the same
	//! on every evaluation -- a LIMIT picks among ties -- is inlined only once,
	//! and never where a subquery expression could evaluate it per row.
	struct CteEntry {
		std::string name;
		const QueryNode *body;
		idx_t uses;
	};
	//! The CTE `name` means here: this node's, then its parents' -- where a CTE
	//! body sees only the CTEs defined before it. `owner` is the writer that
	//! holds it, `index` its place there.
	CteEntry *FindCte(const std::string &name, NodeWriter *&owner, idx_t &index);
	bool IsWrittenUnqualified(const BaseTableRef &ref) const;
	//! `per_row`: an inlined CTE body referenced where a subquery expression
	//! evaluates it per row -- a CTE it reads in turn is evaluated so too.
	//! `picks_rows` (if set) is whether the node holds a LIMIT / OFFSET.
	bool CollectDerivedNode(const QueryNode &node, const std::string &name, bool synthetic, NodeWriter *cte_owner,
							idx_t cte_index, bool per_row, bool *picks_rows, std::vector<idx_t> &members);
	//! Whether a node around this one has relations a column could be of.
	bool HasOuterRelations() const {
		for (auto outer = outer_; outer; outer = outer->outer_) {
			if (!outer->relations_.empty()) {
				return true;
			}
		}
		return false;
	}

	bool Veto(const std::string &reason) {
		why_ = reason;
		return false;
	}

	//! The table column a (possibly qualified) reference names; false for a
	//! name that is not one of them -- rowid, a column of another relation --
	//! or matches two (a case-sensitive database may hold `a` and `A`).
	bool ResolveColumn(const ColumnRefExpression &ref, idx_t &out);
	//! ResolveColumn without the veto: 1 found, 0 not a column of the table,
	//! -1 a reference no lookup can answer (another relation, ambiguous).
	int FindColumn(const ColumnRefExpression &ref, idx_t &out) const;
	//! After grouping (SELECT, HAVING, ORDER BY of an aggregate query), a bare
	//! column must be a GROUP BY key -- DuckDB's binder error otherwise, which
	//! the server's (8120) must not replace.
	bool CheckGrouped(idx_t index);
	bool WriteGroups(const SelectNode &node, std::string &sql);
	bool GroupKeyColumn(const SelectNode &node, const ParsedExpression &key, idx_t &out);
	bool WriteAggregate(const AggregateCall &call, AggregateKind kind, Operand &out);
	//! WriteAggregate's parts. Where an aggregate may stand and which calls are ours; its FILTER's
	//! condition (empty without one); then by kind: count of a constant (the rows), COUNT, MIN / MAX,
	//! and SUM / AVG / STDEV / VAR.
	bool CheckAggregateCall(const AggregateCall &call, AggregateKind kind);
	bool WriteAggregateFilter(const AggregateCall &call, std::string &filter);
	bool WriteCountOfConstant(const AggregateCall &call, AggregateKind kind, const ParsedExpression &constant,
							  const std::string &filter, Operand &out);
	bool WriteCount(const AggregateCall &call, const Operand &arg, Operand &out);
	bool WriteMinMax(const AggregateCall &call, AggregateKind kind, const Operand &arg, Operand &out);
	bool WriteNumericAggregate(const AggregateCall &call, AggregateKind kind, const Operand &arg, Operand &out);
	bool WriteStringAgg(const AggregateCall &call, const Operand &arg, const std::string &filter, Operand &out);
	//! A window function (spec 079 PR E2): mssql_node_writer_windows.cpp.
	bool WriteWindow(const WindowExpression &window, Operand &out);
	//! WriteWindow's steps. Where a window may stand, and the forms the server has none of.
	bool CheckWindow(const WindowExpression &window);
	bool WritePartitionBy(const WindowExpression &window, std::string &partition);
	//! A window's OVER clause as written (" OVER (...)"), and whether it has an ORDER BY and a frame.
	struct WindowOver {
		std::string sql;
		bool ordered = false;
		bool framed = false;
	};
	bool WriteOver(const WindowExpression &window, WindowOver &over);
	//! By the function's kind: an aggregate OVER; ROW_NUMBER / RANK / DENSE_RANK / NTILE; LAG / LEAD /
	//! FIRST_VALUE / LAST_VALUE.
	bool WriteWindowAggregate(const WindowExpression &window, const WindowOver &over, Operand &out);
	bool WriteRankingWindow(const WindowExpression &window, const WindowOver &over, Operand &out);
	bool WriteValueWindow(const WindowExpression &window, const WindowOver &over, Operand &out);
	bool WriteWindowFrame(const WindowExpression &window, std::string &sql);
	bool WriteFrameBound(const WindowExpression &window, WindowBoundary boundary,
						 const unique_ptr<ParsedExpression> &expr, bool &rows, std::string &text);
	//! A node with QUALIFY (PR E2): `SELECT * FROM (<the node, its QUALIFY a
	//! hidden bit column>) WHERE <it>` with the node's DISTINCT / ORDER BY /
	//! LIMIT, which DuckDB applies after QUALIFY.
	bool WriteQualified(const SelectNode &node);
	//! Under QUALIFY the wrapper's ORDER BY takes a result column's name or position only.
	bool CheckQualifyOrder(const SelectNode &node);
	bool WriteQualifyColumn(const SelectNode &node);
	bool WriteSelectList(const SelectNode &node);
	//! One select-list item appended to `list`: a *, a column, an integer constant or a computed value.
	bool WriteSelectItem(const ParsedExpression &item, std::string &list);
	//! Spec 094 P1b (mssql_node_writer_vectors.cpp). Whether `expr` is a call of a DuckDB vector distance (a name
	//! check: whether it can be pushed is WriteVectorDistance's).
	static bool IsVectorDistance(const ParsedExpression &expr);
	//! A distance of a float32 vector(n) column and a constant FLOAT[n] (or of two such columns): its value, NULL
	//! outside the guard, which keeps the server's arithmetic where it is DuckDB's (D2). Only where nothing on the
	//! server computes with it: a result column or an ORDER BY key of the statement's own node (DQ-1).
	bool WriteVectorDistance(const FunctionExpression &fn, Operand &out);
	//! One argument: a vector column of this node's FROM (its flat index in `column`), or a constant FLOAT[n] as a
	//! vector(n) parameter (`column` INVALID, its facts in `facts`).
	struct DistanceArgument {
		std::string sql;
		idx_t column = DConstants::INVALID_INDEX;
		double max_abs = 0;
		double norm2 = 0;
	};
	bool WriteDistanceArgument(const ParsedExpression &arg, idx_t &dimensions, DistanceArgument &out);
	//! The FLOAT[n] value of a constant argument, in the form the rewriter leaves it (`CAST(array_value(CAST(0.5 AS
	//! FLOAT), ...) AS FLOAT[n])`), each element cast to FLOAT as DuckDB casts it; false for any other form.
	bool VectorConstantOf(const ParsedExpression &arg, idx_t &dimensions, Value &out);
	//! A distance as a result column, and the hidden copies of its vectors for the rows outside the guard
	//! (WrittenQuery::restored).
	bool WriteDistanceItem(const FunctionExpression &fn, std::string &list);
	//! The hidden columns' select-list items (`CASE WHEN NOT (<guard>) THEN <vector> END AS [name]`), appended after
	//! the result columns, with their types and names.
	struct HiddenVector {
		std::string sql;
		std::string name;
		LogicalType type;
		//! The vector's read alone (`<read> AS [name]`), and the distance result column it restores: the kNN form
		//! below computes the CASE over the k rows only.
		std::string read_sql;
		std::string distance_output;
	};
	std::vector<HiddenVector> hidden_vectors_;
	//! The distance result column the node's one ORDER BY key is (WriteOrderTerm), else empty.
	std::string ordered_by_distance_;
	//! A kNN -- TOP (k), its one ORDER BY key a distance result column -- whose hidden vectors are computed over the k
	//! rows the server chose, not over every row (X8: the guard in their CASE was a third of its CPU):
	//! `SELECT [x].…, CASE WHEN [x].[d] IS NULL THEN [x].[h] END FROM (SELECT TOP (k) …, <read> AS [h] …) AS [x]
	//! ORDER BY <its classes over [x]>`. False (the statement untouched) for any other shape.
	bool WriteKnnOverTop(const SelectModifiers &modifiers);
	bool WriteStarItem(const StarExpression &star, std::string &list);
	bool WriteConstantItem(const ParsedExpression &item, std::string &list);
	bool WriteComputedItem(const ParsedExpression &item, const std::string &alias, std::string &list);
	//! The relation `r.*` names (INVALID for a bare *); a veto for another relation or a SEMI / ANTI one.
	bool StarRelation(const StarExpression &star, idx_t &only);
	//! Whether a * (of relation `only`, or of every relation) leaves column `index` out.
	bool StarLeavesOut(idx_t index, idx_t only) const;
	//! Table column `index` as a result column, named `alias` (empty: its own name).
	bool AddResultColumn(idx_t index, const std::string &alias, std::string &list);
	//! Its read expression appended to `list`, and whether it is read as itself (`entry.plain_read`).
	void WriteColumnRead(idx_t index, const std::string &output, const std::string &as, std::string &list,
						 OutputColumn &entry);
	//! A veto when a result column is already named `output`.
	bool CheckNewResultName(const std::string &output);
	bool WritePredicate(const ParsedExpression &expr, std::string &sql);
	bool WritePredicateImpl(const ParsedExpression &expr, std::string &sql);
	bool WriteComparison(const ComparisonExpression &cmp, std::string &sql);
	bool ConstantFor(ComparableKind kind, const LogicalType &target, const std::string &peer_name,
					 const ParsedExpression &expr, Value &out);
	std::string Parameter(const MSSQLColumnInfo *column, const Value &value);
	//! A value: a column, a constant (left untyped, see Operand), or an
	//! arithmetic expression over them.
	bool WriteValue(const ParsedExpression &expr, Operand &out);
	bool WriteArithmetic(const FunctionExpression &fn, Operand &out);
	bool WriteDivide(const FunctionExpression &fn, Operand &out);
	//! `substring(col, start[, length])` / `substr` (TPC-H q22) as T-SQL's SUBSTRING: constant start >= 1 and length
	//! >= 0, where DuckDB and the server agree (a negative start counts from the end in DuckDB only); a column whose
	//! SUBSTRING counts characters as DuckDB counts them (code points): a char / varchar under a single-byte page the
	//! client transcodes (a byte a character) or a UTF-8 one, an nchar / nvarchar under a supplementary-character
	//! collation (`_SC`, version 140) -- under any other the server counts UTF-16 code units and cuts a surrogate pair
	//! (measured on 2025). A char(n) / nchar(n) is RTRIMmed first: DuckDB reads it without its padding.
	bool WriteSubstring(const FunctionExpression &fn, Operand &out);
	bool WriteCast(const CastExpression &cast, Operand &out);
	bool WriteCase(const CaseExpression &expr, Operand &out);
	//! COALESCE / NULLIF / CASE branches, a LAG / LEAD default: one type for all, constants typed from the first
	//! operand that has one, a NULL constant kept as NULL -- or, for a CASE / COALESCE over exact numerics,
	//! UnifyExactNumerics.
	bool Unify(std::vector<Operand> &operands, Operand &result, UnifyForm form);
	//! #515: a CASE / COALESCE whose branches are exact numerics (columns, values, numeric and string literals, NULL)
	//! in DuckDB's type of it -- LogicalType::TryGetMaxLogicalType over the branches' types, folded as DuckDB's binder
	//! folds them, a literal typed as its GetExpressionReturnType types it (an integer one INTEGER_LITERAL, a string
	//! one STRING_LITERAL) --, every branch sent in that type: a constant declared so, a value of another type cast to
	//! it. So the server's CASE / COALESCE is of DuckDB's type. `applies` false, nothing vetoed, for any other
	//! branches (a value cast back after the read, a typed or boolean literal, a non-numeric value).
	bool UnifyExactNumerics(std::vector<Operand> &operands, Operand &result, UnifyForm form, bool &applies);
	//! Two operands compared: a constant is typed from the other; two values
	//! must have one type, and two strings one collation (else 468). Exact
	//! numerics of two types compare as DuckDB does; past 38 digits only with
	//! `casts_by_caller`, the caller then casting every value it compares
	//! (CastToComparisonType, #515).
	bool BindPair(Operand &left, Operand &right, const std::string &what, bool casts_by_caller = false);
	//! #515: exact numerics compared in DuckDB's common type past 38 digits (ExactComparisonCast): each value not
	//! already of it cast to it. Nothing within 38 digits, or for values of one type.
	static void CastToComparisonType(const std::vector<Operand *> &operands);
	//! Values compared where one is a DOUBLE (TPC-H q17 / q22: a decimal against an average): DuckDB compares all of
	//! them in DOUBLE, its cast of an exact value correctly rounded where the value fits a double's 53 bits -- a
	//! DECIMAL of up to 15 digits, an integer up to INTEGER --, as the server's conversion is (measured:
	//! CAST(decimal AS float) equal to DuckDB's cast over 3120 values). Every exact one is cast so (`CAST(x AS
	//! float)`), all of them at once for IN / BETWEEN, whose pairs meet the operand one at a time; a wider one
	//! vetoes. Nothing without a DOUBLE.
	bool CastExactToDouble(const std::vector<Operand *> &operands, const std::string &what);
	//! IN / BETWEEN with a DOUBLE among them and a string constant: vetoed unless the first operand (IN's value,
	//! BETWEEN's input), which the pairs bind the string against, is that DOUBLE.
	bool CheckStringConstantsBesideDouble(const std::vector<const Operand *> &operands, const std::string &what);
	bool WriteIn(const OperatorExpression &op, std::string &sql);
	bool WriteBetween(const BetweenExpression &between, std::string &sql);
	bool WriteLike(const FunctionExpression &fn, std::string &sql);
	//! Types `constant` from `peer` and renders it. An operand of arithmetic
	//! keeps its type in literal form too (see the definition).
	bool BindConstant(const Operand &peer, Operand &constant, bool arithmetic = false);
	//! The steps of the functions above (mssql_node_writer_values.cpp). ConstantFor by the constant's
	//! form: a typed literal (`DATE '2024-01-01'`), a string literal, a number.
	bool TypedLiteralFor(const LogicalType &target, const std::string &peer_name, const ParsedExpression &expr,
						 Value &out);
	bool StringLiteralFor(ComparableKind kind, const LogicalType &target, const ParsedExpression &expr, Value &out);
	bool NumericLiteralFor(ComparableKind kind, const LogicalType &target, const std::string &peer_name,
						   const ParsedExpression &expr, Value &out);
	//! WriteValue by the expression's class. A column reference: QUALIFY's select-list alias, a
	//! correlated column of a node around this one, or a column of the node's own.
	bool WriteColumnRef(const ColumnRefExpression &ref, Operand &out);
	const OutputColumn *QualifyAliasOf(const ColumnRefExpression &ref) const;
	bool WriteQualifyAlias(const OutputColumn &alias, Operand &out);
	bool ResolveOwnOrOuter(const ColumnRefExpression &ref, idx_t &index, Operand &out, bool &found);
	bool WriteTableColumn(idx_t index, Operand &out);
	bool WriteOperands(const vector<unique_ptr<ParsedExpression>> &children, std::vector<Operand> &operands);
	bool WriteCoalesceOrNullIf(const OperatorExpression &op, Operand &out);
	bool WriteFunctionValue(const FunctionExpression &fn, Operand &out);
	bool WriteAggregateCall(const FunctionExpression &fn, AggregateKind aggregate, Operand &out);
	bool WriteNullIfFunction(const FunctionExpression &fn, Operand &out);
	//! Unify: what a branch that is not a constant must be beside the peer, and the constants typed from it.
	bool CheckBranch(const Operand &operand, const Operand &peer);
	bool CheckStringBranch(const Operand &operand, const Operand &peer);
	bool BindBranchConstants(std::vector<Operand> &operands, const Operand &peer, bool &typed_constant);
	//! WriteArithmetic: `-x`, and `+ - * %` with a decimal result's type.
	bool WriteNegation(const FunctionExpression &fn, const Operand &operand, Operand &out);
	bool WriteBinaryArithmetic(const FunctionExpression &fn, Operand &left, Operand &right, Operand &out);
	bool BindArithmeticConstant(const FunctionExpression &fn, Operand &left, Operand &right);
	//! #515: a numeric literal as DuckDB types it on its own (INTEGER / BIGINT / DECIMAL(w,s)), declared so.
	bool BindOwnTypedConstant(Operand &constant);
	//! WritePredicateImpl by the expression's class.
	bool WriteConjunction(const ParsedExpression &expr, std::string &sql);
	bool WriteFunctionPredicate(const FunctionExpression &fn, std::string &sql);
	//! Spec 094 P2b: a spatial predicate as the server's method, SRID-blind, a geography planar, an invalid shape
	//! made valid (mssql_node_writer_spatial.cpp).
	bool WriteSpatialPredicate(const FunctionExpression &fn, std::string &sql);
	bool WriteSpatialShape(const ParsedExpression &expr, SpatialShape &out);
	//! Spec 094 P4 (D5, X5): ST_X / ST_Y (NULL where DuckDB raises on a non-point: recorded as a division's NULL is,
	//! vetoed in a condition) and ST_IsEmpty as values of a geometry / geography column, a curve / FullGlobe NULL.
	bool WriteSpatialFunction(const FunctionExpression &fn, Operand &out);
	//! #515: a date part of a date / datetime / smalldatetime / datetime2 column as a value, BIGINT as DuckDB's:
	//! `CAST(YEAR(x) AS bigint)`, MONTH / DAY, DATEPART(HOUR | MINUTE | SECOND, x) -- not of a date (9810), not of a
	//! datetimeoffset (the session TimeZone's in DuckDB), not of a datetime2(7) read as TIMESTAMP_NS (#806)
	//! (mssql_node_writer_dates.cpp).
	bool WriteDatePart(const FunctionExpression &fn, Operand &out);
	//! The column a date part takes, with its years; vetoes what WriteDatePart does not take. A datetimeoffset only
	//! with `zone_context` (its years the session TimeZone's, mssql_session_zone): the range, not a value.
	bool DatePartColumn(const ParsedExpression &arg, DatePartSpecifier part, Operand &column, YearColumn &years,
						ClientContext *zone_context);
	//! #515: the year of `arg` within the spans as a range on the column, its bounds declared as the column is
	//! (midnight on 1 January, exact there; a datetimeoffset's the instants local midnight is in the session
	//! TimeZone), so the server seeks an index on it. `written` false when no value of the column's type lies in the
	//! spans, or a datetimeoffset's year has no single start: the caller writes the function form (vetoed for a
	//! datetimeoffset). False: vetoed.
	bool WriteYearSpans(const ParsedExpression &arg, const std::vector<YearSpan> &spans, std::string &sql,
						bool &written);
	//! A constant of a declaration the vocabulary does not choose (a year bound): `@pN` or `CAST(literal AS …)`.
	std::string TypedParameter(const std::string &declaration, const Value &value);
	//! ST_GeometryType(column) = / <> / IN / NOT IN type names, as a condition: the type from the stored value's WKB
	//! (STGeometryType() refuses an invalid shape) -- POINT EMPTY by its stored first shape --, the names exactly the
	//! spatial extension's labels (anything else not sent: DuckDB compares exactly, and answers it).
	bool WriteGeometryTypeTest(const FunctionExpression &fn, const std::vector<const ParsedExpression *> &names,
							   bool negated, std::string &sql);
	//! The relation a spatial predicate's column operand belongs to: false for a column of a node around this one or a
	//! subquery's result.
	bool SpatialOperandRelation(const ParsedExpression &expr, idx_t &relation) const;
	bool WriteOperatorPredicate(const OperatorExpression &op, std::string &sql);
	bool WriteNot(const OperatorExpression &op, std::string &sql);
	bool WriteIsNull(const OperatorExpression &op, std::string &sql);
	bool WriteBitCondition(const ParsedExpression &expr, std::string &sql);
	//! A column in WHERE / GROUP BY / an expression. One table: its bare
	//! name. A join: qualified by the relation's own alias, `[r1].[c]`, which no
	//! user alias or table name can shadow.
	std::string ColumnSql(idx_t index) const {
		auto &relation = relations_[relation_of_[index]];
		return (relation.sql.empty() ? "" : relation.sql + ".") + QuoteIdentifier(columns_[index].name);
	}
	//! A column as ORDER BY must name it: always qualified, as a bare name there
	//! is a select-list alias first (measured: `SELECT [id] AS [value] ...
	//! ORDER BY [value]` sorts by id).
	std::string OrderColumnSql(idx_t index) const {
		auto &relation = relations_[relation_of_[index]];
		return (relation.sql.empty() ? QuoteIdentifier(relation.table.name) : relation.sql) + "." +
			   QuoteIdentifier(columns_[index].name);
	}
	//! The FROM: every base table resolved (its columns appended to the flat
	//! list), then the join tree rendered with its conditions.
	bool CollectRelations(const TableRef &ref, std::vector<idx_t> &members);
	bool CollectDerived(const SubqueryRef &ref, std::vector<idx_t> &members);
	//! A subquery's column aliases (`AS s(a, b)`, TPC-H q13): its first columns renamed as DuckDB renames them, the
	//! others keeping their names, all of them in T-SQL's derived column list (Relation::derived_columns).
	bool AliasDerivedColumns(const vector<Identifier> &aliases, idx_t first_column);
	//! Read access to a written node's results, for the node around it.
	const std::vector<OutputColumn> &Outputs() const {
		return outputs_;
	}
	const MSSQLColumnInfo &FlatColumn(idx_t index) const {
		return columns_[index];
	}
	bool WriteFrom(const TableRef &ref, std::string &sql);
	//! The steps of FindColumn / ResolveColumn. FindRelation: the relation the
	//! query names `name`, INVALID_INDEX for none. IsOutOfScope: a relation not
	//! joined yet where an ON is written, or a SEMI / ANTI join's table outside
	//! its own condition. IsMergeForbidden: the side a MERGE action's rows do
	//! not have. ColumnAnswers: whether flat column `index` is one a reference
	//! to `name` -- of `relation`, or INVALID_INDEX for an unqualified one --
	//! can mean. VetoUnanswered words FindColumn's -1.
	idx_t FindRelation(const std::string &name) const;
	bool IsOutOfScope(idx_t relation) const;
	bool IsMergeForbidden(idx_t relation) const;
	bool FindUsingColumn(const std::string &name, idx_t &out) const;
	bool ColumnAnswers(idx_t index, idx_t relation, const std::string &name) const;
	int FindColumnIn(idx_t relation, const std::string &name, idx_t &out) const;
	bool IsSelectAliasOrRowid(const ColumnRefExpression &ref) const;
	bool VetoUnanswered(const ColumnRefExpression &ref);
	//! The steps of CollectRelations, by what the FROM holds: a table (or the
	//! CTE its name means, inlined as a derived table) and a join.
	bool CheckRelationName(const std::string &name);
	bool CollectBaseTable(const BaseTableRef &base, std::vector<idx_t> &members);
	bool CollectTable(const BaseTableRef &base, std::vector<idx_t> &members);
	bool IsEvaluatedPerRow(const NodeWriter *owner) const;
	bool CollectCteReference(const BaseTableRef &base, CteEntry &cte, NodeWriter *owner, idx_t index,
							 std::vector<idx_t> &members);
	bool CheckJoinShape(const JoinRef &join);
	bool AnySemi(const std::vector<idx_t> &members) const;
	void MarkNullable(const std::vector<idx_t> &members);
	bool CollectJoin(const JoinRef &join, std::vector<idx_t> &members);
	//! The steps of CollectDerivedNode: the inner writer set up and run, then
	//! its results as a relation and its columns.
	void PrepareDerivedWriter(NodeWriter &inner, bool synthetic, NodeWriter *cte_owner, idx_t cte_index,
							  bool per_row) const;
	bool WriteDerivedBody(NodeWriter &inner, const QueryNode &node, bool synthetic) const;
	static std::vector<std::string> GroupKeyNames(const NodeWriter &inner);
	static std::vector<std::string> DerivedUniqueKey(const NodeWriter &inner);
	void NoteDerivedFacts(const NodeWriter &inner, const WrittenQuery &inner_out);
	static Relation DerivedRelation(const std::string &name, const NodeWriter &inner, const WrittenQuery &inner_out);
	void AppendDerivedColumn(const NodeWriter &inner, const OutputColumn &output);
	//! The steps of WriteFrom's join: its condition (USING or ON) and the gain
	//! check's question, whether the link equates a unique key of one side.
	bool WriteJoin(const JoinRef &join, std::string &sql);
	bool WriteJoinCondition(const JoinRef &join, idx_t left_first, idx_t right_relation, std::string &condition);
	bool WriteUsing(const JoinRef &join, idx_t left_first, idx_t right_relation, std::string &condition);
	bool FindUsingSides(const std::string &name, idx_t left_first, idx_t right_relation, idx_t &left_column,
						idx_t &right_column);
	Operand ColumnOperand(idx_t index) const;
	bool LinkIsBounded(idx_t left_first, idx_t right_relation) const;
	//! The columns of `relation` that a `*` over the whole FROM lists: all, but
	//! a USING column of the right side only once (on the left).
	bool IsHiddenUsingColumn(idx_t index) const;
	bool WriteOrder(const OrderModifier &order, std::string &sql);
	//! WriteOrder's steps for one key. What it names: a table column (`index`), or a value (`computed`,
	//! `index` INVALID) -- a result column by name or position, a column of the FROM, an expression.
	bool ResolveOrderKey(const ParsedExpression &key, idx_t &index, Operand &computed);
	//! Whether the key is a result column the server can name in an ORDER BY under DISTINCT.
	bool IsNamedResultColumn(idx_t index, const Operand &computed) const;
	bool WriteOrderTerm(const OrderByNode &node, idx_t index, const Operand &computed, bool is_last_key,
						std::string &term);
	//! A key's direction and NULL placement, the session's defaults filled in.
	void OrderDirection(const OrderByNode &node, OrderType &type, OrderByNullType &null_order) const;
	//! The ORDER BY of an ordered aggregate (`string_agg(x, ',' ORDER BY k)`)
	//! or of a window: keys named from the FROM, never a result name or a
	//! position. The server sorts these rows whatever the key, so a UTF-8
	//! varchar goes by its bytes and NULL placement is emulated without the
	//! LIMIT a statement's ORDER BY needs for either (spec 079 PR E2).
	//! `bytes`: the size the server counts for the list, at most (a RANGE frame's is bounded: WriteOver).
	bool WriteSortKeys(const std::vector<OrderByNode> &orders, std::string &sql, idx_t &bytes);
	bool WriteSortKeyTerm(const OrderByNode &node, const Operand &key, bool is_last_key, std::string &term,
						  idx_t &bytes);
	bool ConstantCount(const ParsedExpression &expr, int64_t &out, const char *what = "LIMIT / OFFSET");

	const SQLWriterOptions &options_;
	const SQLWriter::TableResolver &resolver_;
	std::vector<Relation> relations_;
	//! Every column of every relation, in FROM order -- copies, so a column on
	//! the NULL-supplying side of an outer join can say it is nullable.
	std::vector<MSSQLColumnInfo> columns_;
	//! The DuckDB type the catalog reports for each, parallel to columns_.
	std::vector<LogicalType> types_;
	std::vector<idx_t> relation_of_;
	//! Per flat column: the type a derived table's column is cast to after the
	//! read (an integer SUM read as decimal(38,0), HUGEINT here); INVALID else.
	std::vector<LogicalType> cast_of_;
	//! Per flat column: a derived table's column, already read by its node.
	std::vector<bool> already_read_;
	//! Per flat column: a derived table's division or floating-point
	//! aggregate -- a value, never a condition's or an aggregate's operand
	//! outside its node (WriteTableColumn sets the operand's flags from it).
	std::vector<bool> divergent_of_;
	//! A USING column's name -> the column an unqualified reference to it
	//! means: the left side's (USING in a RIGHT / FULL join is vetoed).
	std::vector<std::pair<std::string, idx_t>> using_columns_;
	//! The right side's USING columns, which `*` leaves out.
	std::vector<idx_t> hidden_using_;
	//! The relations a column reference can see: while the FROM is written,
	//! those joined so far (an ON condition cannot name a later one).
	idx_t visible_ = DConstants::INVALID_INDEX;
	//! The node around a subquery in an expression, for a correlated column;
	//! null for a statement's node and for a derived table (not correlated).
	NodeWriter *outer_ = nullptr;
	//! Relations are aliased [r<alias_base_ + 1>], ...: a correlated subquery's
	//! aliases must not shadow the outer node's.
	idx_t alias_base_ = 0;
	//! Spec 080 PR 4a: the relations [first, last) a MERGE action's
	//! expressions may not name -- the target in WHEN NOT MATCHED BY TARGET,
	//! the source in WHEN NOT MATCHED BY SOURCE. DuckDB binds such an action
	//! against the other side alone (bind_merge_into.cpp): an unqualified name
	//! is looked up there only (FindColumn), a qualified one naming the
	//! forbidden side is refused (ResolveColumn).
	idx_t merge_forbidden_first_ = DConstants::INVALID_INDEX;
	idx_t merge_forbidden_last_ = DConstants::INVALID_INDEX;
	//! A MERGE's USING (c, …): each name with its column on the target and on
	//! the source. An action's unqualified c is the side its rows have.
	struct MergeUsing {
		std::string name;
		idx_t target;
		idx_t source;
	};
	std::vector<MergeUsing> merge_using_;
	//! Which NOT MATCHED kinds the MERGE has: they set DuckDB's join type, and
	//! with it the side a USING column means in WHEN MATCHED.
	bool merge_has_by_source_ = false;
	bool merge_has_by_target_ = false;
	//! It names a column of a node around it (set on every writer between).
	bool correlated_ = false;
	//! It wrote an average by DuckDB's formula (SUM and COUNT_BIG, WriteNumericAggregate): in a correlated subquery
	//! that SQL Server does not decorrelate (SubqueryOperand).
	bool exact_average_ = false;
	//! The node's LIMIT, -1 without one.
	int64_t limit_ = -1;
	//! Spec 094 P2b: the spatial predicates written, which number their derived tables' aliases.
	idx_t spatial_predicates_ = 0;
	//! Writing a MERGE (WriteMerge): a spatial predicate's subquery is refused there, as a parsed one is.
	bool writing_merge_ = false;
	//! The select list's aliases: a name matching one is DuckDB's alias
	//! reference, never a correlated column.
	std::vector<std::string> select_aliases_;
	//! Whether an unresolved reference may be a correlated one: an unqualified
	//! name no column here answers, or a qualifier no relation here has.
	bool MayBeOuter(const ColumnRefExpression &ref, int found) const;
	//! A column of a node around this one (correlation); `found` false when no
	//! enclosing node has it either.
	bool WriteOuterColumn(const ColumnRefExpression &ref, Operand &out, bool &found);
	bool WriteSubqueryCondition(const SubqueryExpression &subquery, std::string &sql);
	bool WriteScalarSubquery(const SubqueryExpression &subquery, Operand &out);
	//! A subquery's node written by a correlated writer: a SELECT, no ORDER BY
	//! without LIMIT (1033); `columns` its result columns required (0: any).
	bool WriteSubqueryNode(const SubqueryExpression &subquery, NodeWriter &inner, idx_t columns);
	//! Not where `inner`, a correlated subquery, holds an average by DuckDB's formula (exact_average_): a veto, for a
	//! condition on it.
	bool AllowsCorrelatedAverage(const NodeWriter &inner);
	//! A written subquery's single result as an operand of the node around it.
	bool SubqueryOperand(const NodeWriter &inner, const WrittenQuery &inner_out, const std::string &sql, Operand &out);
	//! Copies of the columns a subquery's result is, owned for its operand.
	std::deque<MSSQLColumnInfo> subquery_columns_;
	//! Whether a table was written unqualified (the SQLWriter's probe).
	const SQLWriter::QualificationProbe *written_unqualified_ = nullptr;
	//! This node's CTEs, in their WITH order.
	std::vector<CteEntry> ctes_;
	//! The writer this one was made by, for CTE lookups; a CTE body's is the
	//! writer holding the CTE, of whose CTEs it sees the first
	//! `cte_parent_limit_`.
	NodeWriter *cte_parent_ = nullptr;
	idx_t cte_parent_limit_ = DConstants::INVALID_INDEX;
	//! A subquery expression's node: evaluated per row of the node around it.
	bool in_expression_ = false;
	//! A scalar subquery's node: its result is a value the node around it computes with, compares or stores -- a
	//! datetime2(7) read as TIMESTAMP_NS is the value the read gives there (#806). Selected as a result itself it
	//! comes back NULL from the server, with no WARNING from the read.
	bool result_computed_with_ = false;
	//! A derived table (or inlined CTE) whose own joins are of uncertain gain:
	//! this node's gain is uncertain too unless it reduces the rows.
	bool derived_uncertain_ = false;
	//! Whether the written node returns at most one row for each row of the
	//! node around it: an equality on every column of its single table's
	//! unique key, with a constant or a column of a node around it.
	bool KeyedToOneRow(const SelectNode &node) const;
	//! The SELECT * wrapper a set operation's ORDER BY / LIMIT is written
	//! through, kept while the writer lives.
	unique_ptr<SelectNode> synthetic_node_;
	//! The wrapper's subquery and the set operation it stands for: its tables
	//! are the original's (the resolver knows those objects, not a copy's).
	const SubqueryRef *synthetic_ref_ = nullptr;
	const SetOperationNode *synthetic_setop_ = nullptr;
	//! The node a QUALIFY wrapper stands for, written by the inner writer.
	const SelectNode *synthetic_select_ = nullptr;
	//! Writing the node inside a QUALIFY wrapper: no modifiers (the wrapper's),
	//! the QUALIFY condition as a hidden result column.
	bool qualifying_ = false;
	//! Writing that condition: a name that is no FROM column may be a
	//! select-list alias (DuckDB's order: the column first).
	bool qualify_aliases_ = false;
	//! The wrapper's hidden column, left out of its `*`.
	std::string hidden_column_;
	//! A QUALIFY on select-list aliases only, filtered by the wrapper on its
	//! columns: the names, none of which may be a FROM column.
	std::vector<std::string> qualify_names_;
	//! Tie-dependent windows written (WriteWindow), and whether the QUALIFY
	//! condition named a computed alias: a window evaluated twice could break
	//! its ties two ways.
	idx_t tie_windows_ = 0;
	bool qualify_named_alias_ = false;
	//! The SEMI / ANTI relation whose condition is being written: the one
	//! place its columns can be named.
	idx_t semi_scope_ = DConstants::INVALID_INDEX;
	//! The EXISTS / NOT EXISTS a SEMI / ANTI join becomes, ANDed to WHERE.
	std::vector<std::string> semi_filters_;
	//! Join links that equate no unique key of either side (PR E1 gain check).
	idx_t unbounded_links_ = 0;
	//! CROSS links (a comma join included), judged once WHERE is known: its
	//! equalities bound them as an ON would. {left_first, right_relation}.
	std::vector<std::pair<idx_t, idx_t>> cross_links_;
	//! Whether `columns` (flat indexes) cover the unique key of every relation
	//! the node joins -- then a GROUP BY / DISTINCT over them reduces nothing.
	bool CoversEveryKey(const std::vector<idx_t> &columns) const;
	//! Column pairs a link's condition equates (flat column indexes).
	std::vector<std::pair<idx_t, idx_t>> link_equalities_;
	void CollectEqualities(const ParsedExpression &condition);
	//! Whether every column of `relation`'s unique key is equated, by one of `equalities`, with a column of a relation
	//! `other_side` takes.
	bool KeyEquated(idx_t relation, const std::vector<std::pair<idx_t, idx_t>> &equalities,
					const std::function<bool(idx_t)> &other_side) const;
	bool KeyCovered(idx_t relation, idx_t other_first, idx_t other_last) const;
	//! The column pairs every inner link's condition and the WHERE equate, for JoinTreeBounded.
	std::vector<std::pair<idx_t, idx_t>> join_equalities_;
	//! A LEFT / RIGHT / FULL join in the node: its unmatched rows are no table's, so only the links one by one judge.
	bool outer_join_ = false;
	//! Whether the node's inner joins cannot return more rows than one of their tables has: from some table (the root),
	//! every other one is reached by its whole unique key, equated with a column of a table already reached -- an FK
	//! -> PK tree, in any FROM order. SEMI / ANTI relations are not counted (they never add rows).
	bool JoinTreeBounded() const;
	WrittenQuery &out_;
	std::string &why_;
	std::vector<OutputColumn> outputs_;
	//! Inside WHERE / a WHEN: a division there is vetoed (see WriteDivide).
	int predicate_depth_ = 0;
	//! #515: the ORDER BY being written may order a char / nvarchar / nchar / code-page varchar by its UTF-8 bytes
	//! (SQLWriterOptions::utf8_collations): false only for a vehicle's own ORDER BY with no LIMIT / OFFSET, which
	//! DuckDB sorts as well once every row is here (WriteOrderOrLeaveIt).
	bool own_order_converts_ = true;
	//! Spec 080 PR 3d: the SELECT of an INSERT ... SELECT, whose values never
	//! leave the server -- a column is written as itself, not through the read
	//! expression a client needs (a code-page varchar's NVARCHAR cast).
	bool raw_columns_ = false;
	//! GROUP BY, HAVING or an aggregate: the node is an aggregate query.
	bool aggregated_ = false;
	//! The columns GROUP BY names.
	std::vector<idx_t> group_keys_;
	//! Writing SELECT / HAVING / ORDER BY -- evaluated after grouping, where an
	//! aggregate may appear -- rather than WHERE.
	bool after_grouping_ = false;
	//! Writing an aggregate's argument.
	bool in_aggregate_ = false;
	bool distinct_ = false;
	//! The WITHIN GROUP order of the node's first ordered string_agg: the
	//! server refuses two different ones in one scope (8711).
	bool string_agg_ordered_ = false;
	std::string string_agg_order_;
	SqlParamSet own_params_;
	std::vector<Value> own_param_values_;
	SqlParamSet *params_;
	std::vector<Value> *param_values_;

public:
	//! The statement's parameters, once written.
	void TakeParams(std::vector<WrittenParam> &out) {
		for (size_t i = 0; i < params_->params.size(); i++) {
			WrittenParam param;
			param.name = params_->params[i].name;
			param.declaration = params_->params[i].declaration;
			param.value = (*param_values_)[i];
			out.push_back(std::move(param));
		}
	}
};

}  // namespace node_writer
}  // namespace mssql
}  // namespace duckdb
