#include "pushdown/mssql_sql_writer.hpp"
#include "pushdown/mssql_node_writer.hpp"

#include "catalog/mssql_column_info.hpp"
#include "codec/target_string_type.hpp"
#include "connection/mssql_settings.hpp"
#include "mssql_counters.hpp"
#include "pushdown/mssql_expression_vocabulary.hpp"
#include "pushdown/mssql_order_term.hpp"
#include "pushdown/mssql_vector_distance.hpp"
#include "query/mssql_identifier.hpp"
#include "query/mssql_sql_params.hpp"

#include <atomic>
#include <cstdio>
#include <deque>
#include <stdexcept>

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/between_expression.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

namespace duckdb {
namespace mssql {

using node_writer::ContainsAggregate;
using node_writer::HasSubqueryExpression;
using node_writer::NodeWriter;

std::string WrittenQuery::Declarations() const {
	std::string out;
	for (auto &param : params) {
		if (!out.empty()) {
			out += ", ";
		}
		out += "@" + param.name + " " + param.declaration;
	}
	return out;
}

SQLWriterOptions SQLWriterOptions::FromContext(ClientContext &context) {
	SQLWriterOptions options;
	options.convert_varchar_max = LoadConvertVarcharMax(context);
	options.parameterize = LoadScanParameterizeFilters(context);
	Value ieee;
	if (context.TryGetCurrentSetting("ieee_floating_point_ops", ieee) && !ieee.IsNull()) {
		options.ieee_floating_point_ops = ieee.GetValue<bool>();
	}
	options.division_by_zero_errors = LoadErrorOnDivisionByZero(context);
	Value scalar_errors;
	if (context.TryGetCurrentSetting("scalar_subquery_error_on_multiple_rows", scalar_errors) &&
		!scalar_errors.IsNull()) {
		options.scalar_subquery_errors = scalar_errors.GetValue<bool>();
	}
	auto &config = DBConfig::GetConfig(context);
	options.default_order = config.ResolveOrder(context, OrderType::ORDER_DEFAULT);
	options.default_null_order_asc =
		config.ResolveNullOrder(context, OrderType::ASCENDING, OrderByNullType::ORDER_DEFAULT);
	options.default_null_order_desc =
		config.ResolveNullOrder(context, OrderType::DESCENDING, OrderByNullType::ORDER_DEFAULT);
	return options;
}

namespace {

//! Run `write`; a name it cannot quote (not valid UTF-8, which an alias given through an API can be) is a veto, so the
//! statement runs in DuckDB, which takes such a name.
template <class WRITE>
bool VetoUnquotable(std::string &why, WRITE &&write) {
	try {
		return write();
	} catch (const std::invalid_argument &ex) {
		why = ex.what();
		return false;
	}
}

}  // namespace

SQLWriter::SQLWriter(SQLWriterOptions options, TableResolver resolver)
	: options_(options), resolver_(std::move(resolver)) {}

bool SQLWriter::Write(const QueryNode &node, WrittenQuery &out, std::string &why) {
	out = WrittenQuery();
	NodeWriter writer(options_, resolver_, out, why);
	writer.SetWrittenUnqualified(&written_unqualified_);
	if (!VetoUnquotable(why, [&]() { return writer.WriteQueryNode(node); })) {
		return false;
	}
	writer.TakeParams(out.params);
	return true;
}

bool SQLWriter::WriteDml(const QueryNode &node, WrittenQuery &out, std::string &why) {
	out = WrittenQuery();
	NodeWriter writer(options_, resolver_, out, why);
	writer.SetWrittenUnqualified(&written_unqualified_);
	bool written;
	switch (node.type) {
	case QueryNodeType::UPDATE_QUERY_NODE:
		written = VetoUnquotable(why, [&]() { return writer.WriteUpdate(node.Cast<UpdateQueryNode>()); });
		break;
	case QueryNodeType::DELETE_QUERY_NODE:
		written = VetoUnquotable(why, [&]() { return writer.WriteDelete(node.Cast<DeleteQueryNode>()); });
		break;
	case QueryNodeType::MERGE_QUERY_NODE:
		written = VetoUnquotable(why, [&]() { return writer.WriteMerge(node.Cast<MergeQueryNode>()); });
		break;
	default:
		why = "not an UPDATE / DELETE / MERGE";
		return false;
	}
	if (!written) {
		return false;
	}
	writer.TakeParams(out.params);
	return true;
}

bool SQLWriter::WriteInsert(const QueryNode &node, const BaseTableRef &target, WrittenQuery &out, std::string &why) {
	out = WrittenQuery();
	if (node.type != QueryNodeType::INSERT_QUERY_NODE) {
		why = "not an INSERT";
		return false;
	}
	NodeWriter writer(options_, resolver_, out, why);
	writer.SetWrittenUnqualified(&written_unqualified_);
	if (!VetoUnquotable(why, [&]() { return writer.WriteInsert(node.Cast<InsertQueryNode>(), target); })) {
		return false;
	}
	writer.TakeParams(out.params);
	return true;
}

std::string ColumnTypeName(const LogicalType &type) {
	if (type.id() == LogicalTypeId::INVALID) {
		// A computed column: '' leaves the vehicle the type the server describes.
		return std::string();
	}
	codec::TargetStringType spec;
	if (!codec::TryGetTargetStringType(type, spec)) {
		return type.ToString();
	}
	std::string name = spec.unicode ? "MSSQL_NVARCHAR(" : "MSSQL_VARCHAR(";
	name += codec::IsMaxLength(spec.length) ? std::string("'MAX'") : std::to_string(spec.length);
	if (!spec.collation.empty()) {
		name += ", '" + StringUtil::Replace(spec.collation, "'", "''") + "'";
	}
	return name + ")";
}

void CountRemotePushdown() {
	static std::atomic<uint64_t> statements{0};
	const auto total = ++statements;
	if (CountersEnabled()) {
		fprintf(stderr, "[MSSQL COUNTERS] remote_pushdown: statements=%llu\n", (unsigned long long)total);
	}
}

namespace {

// LIMIT 0: DuckDB plans an empty result and asks the server nothing,
// where a vehicle would cost a describe and an execution. DuckLake's
// attach probes every inlined-data table with one in a UNION ALL, and a
// thousand of them were seconds pushed (#406 bench).
bool IsLimitZero(const ResultModifier &modifier) {
	if (modifier.type != ResultModifierType::LIMIT_MODIFIER) {
		return false;
	}
	auto &limit = modifier.Cast<LimitModifier>();
	if (limit.limit_type != LimitValueType::ROW_COUNT || !limit.limit ||
		limit.limit->GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	int64_t rows;
	const auto &literal = limit.limit->Cast<ConstantExpression>().GetLiteral();
	return literal.kind == LiteralKind::INTEGER && literal.TryGetInt64(rows) && rows == 0;
}

bool HasLimitZero(const QueryNode &node) {
	for (auto &modifier : node.modifiers) {
		if (IsLimitZero(*modifier)) {
			return true;
		}
	}
	return false;
}

// ORDER BY, LIMIT / OFFSET, DISTINCT: fewer rows than the table's, or its
// first N.
bool HasGainingModifier(const QueryNode &node, bool order_and_limit = true) {
	for (auto &modifier : node.modifiers) {
		if ((order_and_limit && (modifier->type == ResultModifierType::ORDER_MODIFIER ||
								 modifier->type == ResultModifierType::LIMIT_MODIFIER)) ||
			modifier->type == ResultModifierType::DISTINCT_MODIFIER) {
			return true;
		}
	}
	return false;
}

// UNION / EXCEPT / INTERSECT compare rows there, not here; a UNION ALL
// gains what its children do (DuckDB pushes a filter into each).
bool SetOperationGains(const SetOperationNode &setop, const SQLWriter::QualificationProbe *probe) {
	if (!(setop.setop_type == SetOperationType::UNION && setop.setop_all)) {
		return true;
	}
	for (auto &child : setop.children) {
		if (SQLWriter::PushesMoreThanScan(*child, probe)) {
			return true;
		}
	}
	return false;
}

// A filter over a derived table's window (`WHERE rn = 1` around
// row_number()): the scan path cannot push it into the scan.
bool FiltersDerivedWindow(const SelectNode &select) {
	if (!select.where_clause || !select.from_table || select.from_table->type != TableReferenceType::SUBQUERY) {
		return false;
	}
	auto &inner = *select.from_table->Cast<SubqueryRef>().subquery->node;
	if (inner.type != QueryNodeType::SELECT_NODE) {
		return false;
	}
	for (auto &item : inner.Cast<SelectNode>().select_list) {
		if (item->IsWindow()) {
			return true;
		}
	}
	return false;
}

// A reference to one of the node's CTEs: its body's gain.
bool CteReferenceGains(const BaseTableRef &base, const SelectNode &select, const SQLWriter::QualificationProbe *probe) {
	auto &name = base.GetQualifiedName();
	const bool unqualified = probe && *probe ? (*probe)(base) : name.Catalog().empty() && name.Schema().empty();
	for (auto &cte : select.cte_map.map) {
		if (unqualified && StringUtil::CIEquals(cte.first.GetIdentifierName(), name.Name().GetIdentifierName()) &&
			cte.second->query_node) {
			return SQLWriter::PushesMoreThanScan(*cte.second->query_node, probe);
		}
	}
	return false;
}

// A subquery in FROM that gains (its aggregate, its TOP) gains for the
// node around it too: pushed whole, rather than handed back with the part.
bool FromGains(const TableRef &ref, const SelectNode &select, const SQLWriter::QualificationProbe *probe) {
	if (ref.type == TableReferenceType::SUBQUERY) {
		return SQLWriter::PushesMoreThanScan(*ref.Cast<SubqueryRef>().subquery->node, probe);
	}
	if (ref.type == TableReferenceType::BASE_TABLE) {
		return CteReferenceGains(ref.Cast<BaseTableRef>(), select, probe);
	}
	if (ref.type == TableReferenceType::JOIN) {
		auto &join = ref.Cast<JoinRef>();
		return FromGains(*join.left, select, probe) || FromGains(*join.right, select, probe);
	}
	return false;
}

// A join with conditions: the server matches the rows, where the scans
// would each send their whole (filtered) table. A CROSS JOIN anywhere in
// the chain -- a comma join included -- can send the product, more rather
// than less, so it is a gain only with one of the others the node is asked
// about.
bool JoinsWithoutCross(const SelectNode &select) {
	bool joined = false;
	bool crossed = false;
	for (auto ref = select.from_table.get(); ref && ref->type == TableReferenceType::JOIN;
		 ref = ref->Cast<JoinRef>().left.get()) {
		joined = true;
		crossed = crossed || ref->Cast<JoinRef>().ref_type == JoinRefType::CROSS;
	}
	return joined && !crossed;
}

// GROUP BY / HAVING, or an aggregate in the select list: one row a group.
bool GroupsOrAggregates(const SelectNode &select) {
	if (!select.groups.group_expressions.empty() || !select.groups.grouping_sets.empty() || select.having ||
		select.aggregate_handling != AggregateHandling::STANDARD_HANDLING) {
		return true;
	}
	for (auto &item : select.select_list) {
		if (ContainsAggregate(*item)) {
			return true;
		}
	}
	return false;
}

// Spec 094 P1b: a vector distance as a result column sends a float a row, where the scan would send the vector.
bool SelectsVectorDistance(const SelectNode &select) {
	for (auto &item : select.select_list) {
		VectorMetric metric;
		bool negated;
		if (item->GetExpressionClass() == ExpressionClass::FUNCTION &&
			VectorDistanceByName(StringUtil::Lower(item->Cast<FunctionExpression>().FunctionName().GetIdentifierName()),
								 metric, negated)) {
			return true;
		}
	}
	return false;
}

bool SelectGains(const SelectNode &select, const SQLWriter::QualificationProbe *probe) {
	// QUALIFY drops rows after a window the scan path computes here (PR E2).
	if (select.qualify) {
		return true;
	}
	if (SelectsVectorDistance(select)) {
		return true;
	}
	if (FiltersDerivedWindow(select)) {
		return true;
	}
	if (select.from_table && FromGains(*select.from_table, select, probe)) {
		return true;
	}
	// A subquery in an expression: the server filters (IN / EXISTS) or looks
	// up (a scalar subquery), where the scan path would read both tables and
	// join them here.
	if (HasSubqueryExpression(select)) {
		return true;
	}
	return JoinsWithoutCross(select) || GroupsOrAggregates(select);
}

}  // namespace

bool SQLWriter::PushesMoreThanScan(const QueryNode &node, const QualificationProbe *probe, bool root_order_and_limit) {
	if (root_order_and_limit && HasLimitZero(node)) {
		return false;
	}
	if (HasGainingModifier(node, root_order_and_limit)) {
		return true;
	}
	if (node.type == QueryNodeType::SET_OPERATION_NODE) {
		return SetOperationGains(node.Cast<SetOperationNode>(), probe);
	}
	if (node.type != QueryNodeType::SELECT_NODE) {
		return false;
	}
	return SelectGains(node.Cast<SelectNode>(), probe);
}

}  // namespace mssql
}  // namespace duckdb
