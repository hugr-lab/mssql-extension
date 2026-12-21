#include "pushdown/mssql_node_writer.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "pushdown/mssql_order_term.hpp"
#include "pushdown/mssql_vector_distance.hpp"
#include "query/mssql_identifier.hpp"

namespace duckdb {
namespace mssql {
namespace node_writer {

void NodeWriter::OrderDirection(const OrderByNode &node, OrderType &type, OrderByNullType &null_order) const {
	type = node.type == OrderType::ORDER_DEFAULT ? options_.default_order : node.type;
	null_order = node.null_order;
	if (null_order == OrderByNullType::ORDER_DEFAULT) {
		null_order = type == OrderType::DESCENDING ? options_.default_null_order_desc : options_.default_null_order_asc;
	}
}

//! Whether `key` is among `keys` already; it joins them when it is not. A key already sorted by cannot
//! reorder anything, and the server refuses a repeated ORDER BY item (169) where DuckDB takes it.
static bool SeenBefore(std::vector<std::string> &keys, const std::string &key) {
	for (auto &seen : keys) {
		if (seen == key) {
			return true;
		}
	}
	keys.push_back(key);
	return false;
}

//! A key other than a string's bytes, at most: a decimal(38)'s 17 bytes, the widest type OrdersLikeDuckDB takes.
static constexpr idx_t FIXED_KEY_BYTES = 17;
//! An int, the type of the term placing NULLs (CASE) and of the one breaking a bytes key's tie (DATALENGTH).
static constexpr idx_t INT_TERM_BYTES = 4;

bool NodeWriter::WriteSortKeyTerm(const OrderByNode &node, const Operand &key, bool is_last_key, std::string &term,
								  idx_t &bytes) {
	OrderType type;
	OrderByNullType null_order;
	OrderDirection(node, type, null_order);
	// A column key only when the key IS the column: MIN / MAX carry their
	// column for typing constants, and their result is nullable whatever
	// the column is (an empty group, a FILTER).
	if (key.column && node.expression->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		std::string fragment;
		if (!OrderKeyFragment(*key.column, key.sql, true, true, options_.utf8_collations, is_last_key, fragment)) {
			return Veto("an ordering by " + key.column->name + ": the server does not order " +
						key.column->sql_type_name + " as DuckDB does");
		}
		if (!OrderTerm(fragment, key.sql, type, null_order, key.column->is_nullable, true, term)) {
			return Veto("an ordering by " + key.column->name + ": NULL placement");
		}
		bytes = fragment == key.sql ? FIXED_KEY_BYTES : key.column->Utf8BytesLength() + INT_TERM_BYTES;
		bytes += StringUtil::StartsWith(term, "CASE WHEN ") ? INT_TERM_BYTES : 0;
		term += BytesTieBreak(fragment, key.sql, *key.column, type == OrderType::DESCENDING);
		return true;
	}
	if (!key.orderable) {
		return Veto(key.approximate ? "an ordering by a floating-point aggregate" : "an ordering by a computed value");
	}
	if (!OrderTerm(key.sql, key.sql, type, null_order, !key.not_null, true, term)) {
		return Veto("an ordering by " + node.expression->ToString() + ": NULL placement");
	}
	bytes = FIXED_KEY_BYTES + INT_TERM_BYTES;
	return true;
}

bool NodeWriter::WriteSortKeys(const std::vector<OrderByNode> &orders, std::string &sql, idx_t &bytes) {
	bytes = 0;
	std::vector<std::string> keys;
	for (idx_t key_index = 0; key_index < orders.size(); key_index++) {
		auto &node = orders[key_index];
		// #556: a truncated-read key only as the last of the order.
		const bool is_last_key = key_index + 1 == orders.size();
		Operand key;
		if (!WriteValue(*node.expression, key)) {
			return false;
		}
		if (key.constant) {
			return Veto("an ordering by a constant");
		}
		if (SeenBefore(keys, key.sql)) {
			continue;
		}
		std::string term;
		idx_t term_bytes = 0;
		if (!WriteSortKeyTerm(node, key, is_last_key, term, term_bytes)) {
			return false;
		}
		bytes += term_bytes;
		sql += (sql.empty() ? "" : ", ") + term;
	}
	return true;
}

bool NodeWriter::ResolveOrderKey(const ParsedExpression &key, idx_t &index, Operand &computed) {
	// DuckDB resolves an ORDER BY name against the select list first, then
	// the FROM; a bare integer is a position in the select list.
	const OutputColumn *output = nullptr;
	index = DConstants::INVALID_INDEX;
	if (key.GetExpressionClass() == ExpressionClass::CONSTANT) {
		int64_t position;
		auto &literal = key.Cast<ConstantExpression>().GetLiteral();
		if (literal.kind != LiteralKind::INTEGER || !literal.TryGetInt64(position) || position < 1 ||
			position > int64_t(outputs_.size())) {
			return Veto("ORDER BY " + key.ToString());
		}
		output = &outputs_[position - 1];
	} else if (key.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &ref = key.Cast<ColumnRefExpression>();
		if (!ref.IsQualified()) {
			for (auto &candidate : outputs_) {
				if (StringUtil::CIEquals(candidate.name, ref.GetColumnName().GetIdentifierName())) {
					output = &candidate;
					break;
				}
			}
		}
		if (!output && (!ResolveColumn(ref, index) || !CheckGrouped(index))) {
			return false;
		}
	} else if (IsVectorDistance(key)) {
		// Spec 094 P1b: a kNN's key, not a result column (`ORDER BY array_distance(v, q) LIMIT k`).
		if (!WriteVectorDistance(key.Cast<FunctionExpression>(), computed)) {
			return false;
		}
	} else {
		// An expression: an aggregate, the top-N shape (`ORDER BY count(*)
		// DESC LIMIT 10`), rendered as a value.
		if (!WriteValue(key, computed)) {
			return false;
		}
		if (computed.constant) {
			return Veto("ORDER BY " + key.ToString());
		}
	}
	if (output) {
		if (output->column_index != DConstants::INVALID_INDEX) {
			index = output->column_index;
		} else {
			computed = output->value;
		}
	}
	return true;
}

bool NodeWriter::IsNamedResultColumn(idx_t index, const Operand &computed) const {
	bool listed = false;
	for (auto &candidate : outputs_) {
		listed = listed || (index != DConstants::INVALID_INDEX ? candidate.column_index == index && candidate.plain_read
															   : candidate.column_index == DConstants::INVALID_INDEX &&
																	 candidate.value.sql == computed.sql);
	}
	return listed;
}

bool NodeWriter::WriteOrderTerm(const OrderByNode &node, idx_t index, const Operand &computed, bool is_last_key,
								std::string &term) {
	const auto &key = *node.expression;
	OrderType type;
	OrderByNullType null_order;
	OrderDirection(node, type, null_order);
	if (index == DConstants::INVALID_INDEX) {
		if (computed.distance) {
			// Spec 094 P1b (DQ-1, DQ-2): the server's order of its own values -- no TopN above a statement pushed
			// whole -- the rows outside the guard after every value, NULL where the query says. A result column's
			// distance is ordered by its name: the server computes it once (X8), and orders by the value it returns.
			std::string value;
			for (auto &output : outputs_) {
				if (output.value.distance == computed.distance) {
					value = QuoteIdentifier(output.name);
					ordered_by_distance_ = output.name;
				}
			}
			term = VectorDistanceOrderTerms(*computed.distance, type == OrderType::DESCENDING,
											null_order == OrderByNullType::NULLS_FIRST, value);
			return true;
		}
		if (!computed.orderable) {
			return Veto(computed.approximate ? "ORDER BY a floating-point aggregate" : "ORDER BY a computed column");
		}
		// Under DISTINCT the term must be the key itself: a CASE placing NULLs
		// is not a result column (145). Elsewhere it is written whatever the LIMIT (the ORDER BY rule).
		if (!OrderTerm(computed.sql, computed.sql, type, null_order, !computed.not_null, !distinct_, term)) {
			return Veto("ORDER BY " + key.ToString() + " under DISTINCT: NULL placement");
		}
		return true;
	}
	const auto &column = columns_[index];
	// Qualified (OrderColumnSql): DuckDB's resolution above already chose
	// the table column, which a bare T-SQL name would not.
	const std::string column_ref = OrderColumnSql(index);
	std::string fragment;
	// Under DISTINCT neither the bytes key nor the NULL-placing CASE is a
	// result column (145): the key must be sent as it is. Elsewhere both are
	// written whatever the LIMIT (the ORDER BY rule, owner 2026-10-21).
	if (!OrderKeyFragment(column, column_ref, true, !distinct_, options_.utf8_collations && own_order_converts_,
						  is_last_key, fragment)) {
		return Veto("ORDER BY " + column.name + ": the server does not order " + column.sql_type_name +
					" as DuckDB does");
	}
	if (!OrderTerm(fragment, column_ref, type, null_order, column.is_nullable, !distinct_, term)) {
		return Veto("ORDER BY " + column.name + " under DISTINCT: NULL placement");
	}
	term += BytesTieBreak(fragment, column_ref, column, type == OrderType::DESCENDING);
	return true;
}

bool NodeWriter::WriteOrder(const OrderModifier &order, std::string &sql) {
	// A key already sorted by is dropped (SeenBefore).
	std::vector<std::string> keys;
	for (idx_t key_index = 0; key_index < order.orders.size(); key_index++) {
		auto &node = order.orders[key_index];
		// #556: a truncated-read key only as the last of the order.
		const bool is_last_key = key_index + 1 == order.orders.size();
		const auto &key = *node.expression;
		idx_t index;
		Operand computed;
		if (!ResolveOrderKey(key, index, computed)) {
			return false;
		}
		// Under DISTINCT the key must be a result column as the server spells
		// it (145) -- a column read through a CAST is not.
		if (distinct_ && !IsNamedResultColumn(index, computed)) {
			return Veto("ORDER BY " + key.ToString() + " under DISTINCT: not a result column the server can name");
		}
		if (SeenBefore(keys, index != DConstants::INVALID_INDEX ? OrderColumnSql(index) : computed.sql)) {
			continue;
		}
		// Under DISTINCT a window function's key is the result column's alias, not its expression written again: the
		// server does not take one repeated for its select-list item (145, whatever is inside it; #710). Only a window:
		// another computed key keeps its expression, which the server matches, where an alias could be ambiguous to it
		// (two result names CheckNewResultName folds apart but the database's collation does not: 209).
		Operand named = computed;
		if (distinct_ && index == DConstants::INVALID_INDEX && computed.window) {
			for (auto &output : outputs_) {
				if (output.column_index == DConstants::INVALID_INDEX && output.value.sql == computed.sql) {
					named.sql = QuoteIdentifier(output.name);
					break;
				}
			}
		}
		std::string term;
		if (!WriteOrderTerm(node, index, named, is_last_key, term)) {
			return false;
		}
		sql += (sql.empty() ? "" : ", ") + term;
	}
	return true;
}

bool NodeWriter::ResultColumnPosition(const ParsedExpression &key, idx_t &position) {
	if (key.GetExpressionClass() == ExpressionClass::CONSTANT) {
		int64_t value;
		auto &literal = key.Cast<ConstantExpression>().GetLiteral();
		if (literal.kind != LiteralKind::INTEGER || !literal.TryGetInt64(value) || value < 1 ||
			value > int64_t(outputs_.size())) {
			return false;
		}
		position = idx_t(value);
		return true;
	}
	if (key.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		return false;
	}
	auto &ref = key.Cast<ColumnRefExpression>();
	if (!ref.IsQualified()) {
		// A result column's name first, as DuckDB's binder resolves it; two of that name are ambiguous.
		idx_t found = 0;
		for (idx_t i = 0; i < outputs_.size(); i++) {
			if (StringUtil::CIEquals(outputs_[i].name, ref.GetColumnName().GetIdentifierName())) {
				if (found) {
					return false;
				}
				found = i + 1;
			}
		}
		if (found) {
			position = found;
			return true;
		}
	}
	// A table column: the result column that reads it.
	const std::string why = why_;
	idx_t index;
	if (!ResolveColumn(ref, index)) {
		why_ = why;
		return false;
	}
	for (idx_t i = 0; i < outputs_.size(); i++) {
		if (outputs_[i].column_index == index) {
			position = i + 1;
			return true;
		}
	}
	return false;
}

bool NodeWriter::WriteOrderOrLeaveIt(const SelectModifiers &modifiers, std::string &order_sql, bool &sorted_here) {
	sorted_here = true;
	const bool may_leave = options_.sort_in_duckdb && !cte_parent_;
	// #515: a string key converted to its UTF-8 bytes costs the server a conversion per row. Where DuckDB can sort the
	// node's rows instead (a vehicle's own ORDER BY with no LIMIT / OFFSET: every row comes here anyway), it does.
	const bool converts = !may_leave || modifiers.Limited() || modifiers.offset_value > 0;
	const auto mark = params_->params.size();
	own_order_converts_ = converts;
	const bool written = !modifiers.order || WriteOrder(*modifiers.order, order_sql);
	own_order_converts_ = true;
	if (written) {
		return true;
	}
	// The ORDER BY rule: a key the server orders otherwise (a string under its collation, D4) -- or any key the
	// server cannot be asked to order by -- is DuckDB's to sort, above a vehicle of this node alone. A nested node's
	// is not: nothing sorts between it and the statement around it.
	if (!may_leave) {
		return false;
	}
	const auto leave_to_duckdb = [&]() {
		std::vector<WrittenQuery::SortKey> keys;
		for (auto &order : modifiers.order->orders) {
			WrittenQuery::SortKey key{0, order.type, order.null_order};
			// A key whose value is the server's otherwise (a division's NULL where DuckDB has inf, a float
			// aggregate's last bits) would be sorted and cut here by that value: other rows (review of #760).
			if (!ResultColumnPosition(*order.expression, key.position) || OutputDiverges(outputs_[key.position - 1])) {
				return false;
			}
			keys.push_back(key);
		}
		// Every key is a column or a position here, which WriteOrder renders with no parameter: none to take back.
		order_sql.clear();
		why_.clear();
		out_.sorted_in_duckdb = std::move(keys);
		sorted_here = false;
		return true;
	};
	if (leave_to_duckdb()) {
		return true;
	}
	if (converts) {
		return false;  // the conversion was tried already
	}
	// #515: DuckDB cannot sort it either (a key that is no result column): the server can, a string key by its UTF-8
	// bytes after all. What the first try wrote is taken back.
	params_->params.resize(mark);
	param_values_->resize(mark);
	order_sql.clear();
	why_.clear();
	return WriteOrder(*modifiers.order, order_sql);
}

}  // namespace node_writer
}  // namespace mssql
}  // namespace duckdb
