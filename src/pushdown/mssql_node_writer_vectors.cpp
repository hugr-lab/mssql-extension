// Spec 094 P1b (D2, DQ-1, DQ-2): a vector distance in a statement pushed whole.
//
// VECTOR_DISTANCE computes in float32 as DuckDB does, inside the guard (pushdown/mssql_vector_distance): there the two
// differ in their last bits only (DQ-1), so a distance goes where nothing on the server computes with it -- a result
// column, an ORDER BY key -- and never where it would choose rows with no re-check (a condition, GROUP BY, DISTINCT, a
// window). Outside the guard the server's arithmetic is not DuckDB's (X1c: 8115, a cosine of 1.0 / 0.0, a zero vector's
// 1.0 where DuckDB has NaN), so it is not asked: a result column is NULL there and DuckDB computes its value over a
// hidden copy of the vectors (WrittenQuery::restored), an ORDER BY puts those rows after every value.

#include "pushdown/mssql_node_writer.hpp"

#include "codec/literal_format.hpp"
#include "codec/sql_vector/vector_codec.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "pushdown/mssql_vector_distance.hpp"
#include "query/mssql_identifier.hpp"

namespace duckdb {
namespace mssql {
namespace node_writer {

namespace {

//! The hidden columns' names (WrittenQuery::restored): a result column of the query by this name vetoes the statement
//! (CheckNewResultName), so the two never meet.
constexpr const char *HIDDEN_VECTOR_PREFIX = "__mssql_vector_";

//! A call in DuckDB's own namespace: unqualified, or the rewriter's "system".main.
bool IsBuiltinCall(const FunctionExpression &fn) {
	const auto &name = fn.GetQualifiedName();
	return (name.Catalog().empty() || StringUtil::CIEquals(name.Catalog().GetIdentifierName(), "system")) &&
		   (name.Schema().empty() || StringUtil::CIEquals(name.Schema().GetIdentifierName(), "main"));
}

//! A cast's target as FLOAT[n]: `array` of FLOAT and a constant size.
bool FloatArrayType(const TypeExpression &type, idx_t &dimensions) {
	if (!StringUtil::CIEquals(type.GetTypeName().GetIdentifierName(), "array") || !type.GetSchema().empty() ||
		!type.GetCatalog().empty() || type.GetChildren().size() != 2) {
		return false;
	}
	auto &element = *type.GetChildren()[0];
	auto &size = *type.GetChildren()[1];
	LogicalTypeId element_id;
	int64_t count;
	if (element.GetExpressionClass() != ExpressionClass::TYPE ||
		!BuiltinTypeOf(element.Cast<TypeExpression>(), element_id) || element_id != LogicalTypeId::FLOAT ||
		size.GetExpressionClass() != ExpressionClass::CONSTANT ||
		size.Cast<ConstantExpression>().GetLiteral().kind != LiteralKind::INTEGER ||
		!size.Cast<ConstantExpression>().GetLiteral().TryGetInt64(count) || count < 1) {
		return false;
	}
	dimensions = idx_t(count);
	return true;
}

//! One element of the constant: `CAST(<number> AS FLOAT)`, as the rewriter folds it, cast as DuckDB casts it.
bool FloatElement(const ParsedExpression &expr, Value &out) {
	if (expr.GetExpressionClass() != ExpressionClass::CAST) {
		return false;
	}
	auto &cast = expr.Cast<CastExpression>();
	LogicalTypeId target;
	if (cast.IsTryCast() || !BuiltinTypeOf(cast.TargetType(), target) || target != LogicalTypeId::FLOAT ||
		cast.Child().GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	// A number, or the string a value prints as where no number literal says it (`CAST('-0.0' AS FLOAT)`; a NaN or an
	// infinity so written is refused after, by VectorConstantFactsOf).
	auto &literal = cast.Child().Cast<ConstantExpression>().GetLiteral();
	if (literal.kind != LiteralKind::INTEGER && literal.kind != LiteralKind::NUMERIC &&
		literal.kind != LiteralKind::STRING) {
		return false;
	}
	auto value = literal.ToValue().DefaultTryCastAs(LogicalType::FLOAT);
	if (!value) {
		return false;
	}
	out = std::move(*value);
	return true;
}

}  // namespace

bool NodeWriter::IsVectorDistance(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return false;
	}
	VectorMetric metric;
	bool negated;
	return VectorDistanceByName(StringUtil::Lower(expr.Cast<FunctionExpression>().FunctionName().GetIdentifierName()),
								metric, negated);
}

bool NodeWriter::VectorConstantOf(const ParsedExpression &arg, idx_t &dimensions, Value &out) {
	if (arg.GetExpressionClass() != ExpressionClass::CAST) {
		return false;
	}
	auto &cast = arg.Cast<CastExpression>();
	if (cast.IsTryCast() || !FloatArrayType(cast.TargetType(), dimensions) ||
		cast.Child().GetExpressionClass() != ExpressionClass::FUNCTION) {
		return false;
	}
	auto &elements = cast.Child().Cast<FunctionExpression>();
	const auto &name = elements.FunctionName().GetIdentifierName();
	if (!IsBuiltinCall(elements) ||
		(!StringUtil::CIEquals(name, "array_value") && !StringUtil::CIEquals(name, "list_value")) ||
		elements.GetArguments().size() != dimensions) {
		return false;
	}
	vector<Value> values;
	for (auto &element : elements.GetArguments()) {
		Value value;
		if (element.HasName() || !FloatElement(element.GetExpression(), value)) {
			return false;
		}
		values.push_back(std::move(value));
	}
	out = Value::ARRAY(LogicalType::FLOAT, std::move(values));
	return true;
}

bool NodeWriter::WriteDistanceArgument(const ParsedExpression &arg, idx_t &dimensions, DistanceArgument &out) {
	if (arg.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		idx_t index;
		if (!ResolveColumn(arg.Cast<ColumnRefExpression>(), index) || !CheckGrouped(index)) {
			return false;
		}
		const auto &column = columns_[index];
		const auto &type = types_[index];
		// A float32 vector(n) only: a float16 one is refused against a float32 q (42243) and is off by its rounding
		// against a float16 one (X1d). A derived table's column is a value of its node, not a stored vector.
		if (already_read_[index] || !StringUtil::CIEquals(column.sql_type_name, "vector") || column.scale != 0 ||
			type.id() != LogicalTypeId::ARRAY || ArrayType::GetChildType(type).id() != LogicalTypeId::FLOAT) {
			return Veto("a vector distance over " + column.name + ": a float32 vector(n) column of the table only");
		}
		dimensions = ArrayType::GetSize(type);
		out.sql = ColumnSql(index);
		out.column = index;
		return true;
	}
	Value value;
	if (!VectorConstantOf(arg, dimensions, value)) {
		// A DOUBLE[n] (the column cast to it: not float32's value, D2), a parameter of a prepared statement, an
		// expression: the scan path keeps it, which sees the value bound.
		return Veto("a vector distance's argument " + arg.ToString() +
					": a float32 vector(n) column or a FLOAT[n] "
					"constant only");
	}
	VectorConstantFacts facts;
	if (!VectorConstantFactsOf(value, facts)) {
		return Veto("a vector distance's constant holds a NULL or a non-finite element");
	}
	out.max_abs = facts.max_abs;
	out.norm2 = facts.norm2;
	const auto declaration = "vector(" + std::to_string(dimensions) + ")";
	const auto literal = codec::sql_vector::FormatLiteral(value, "");
	if (options_.parameterize && params_->params.size() < SqlParamSet::MAX_PARAMS) {
		out.sql = "@" + params_->Add(declaration, literal, value);
		param_values_->push_back(value);
	} else {
		out.sql = "CAST(" + literal + " AS " + declaration + ")";
	}
	return true;
}

bool NodeWriter::WriteVectorDistance(const FunctionExpression &fn, Operand &out) {
	VectorMetric metric;
	bool negated;
	if (!VectorDistanceByName(StringUtil::Lower(fn.FunctionName().GetIdentifierName()), metric, negated) ||
		!IsBuiltinCall(fn)) {
		return Veto("function " + fn.ToString());
	}
	if (!options_.vector_distances) {
		return Veto("a vector distance: mssql_vector_pushdown is off, or the catalog reads a vector as text");
	}
	// The statement's own node only: anything around it -- a node that selects from it, a subquery that compares it,
	// an INSERT that stores it -- would compute with the server's last bits, and only there can DuckDB restore the
	// rows outside the guard (MSSQLCatalog::VehicleFor).
	if (cte_parent_ || outer_ || qualifying_ || raw_columns_ || in_aggregate_ || predicate_depth_ > 0) {
		return Veto("a vector distance here: only a result column or an ORDER BY key of the statement goes");
	}
	if (fn.Distinct() || fn.Filter() || (fn.OrderBy() && !fn.OrderBy()->orders.empty()) || fn.ExportState() ||
		fn.GetArguments().size() != 2 || fn.GetArguments()[0].HasName() || fn.GetArguments()[1].HasName()) {
		return Veto("function " + fn.ToString());
	}
	const auto mark = params_->params.size();
	const auto rollback = [&]() {
		params_->params.resize(mark);
		param_values_->resize(mark);
		return false;
	};
	idx_t left_dimensions = 0;
	idx_t right_dimensions = 0;
	DistanceArgument left;
	DistanceArgument right;
	if (!WriteDistanceArgument(fn.GetArguments()[0].GetExpression(), left_dimensions, left) ||
		!WriteDistanceArgument(fn.GetArguments()[1].GetExpression(), right_dimensions, right)) {
		return rollback();
	}
	if (left_dimensions != right_dimensions) {
		Veto("a vector distance of two dimensions");
		return rollback();
	}
	const bool left_column = left.column != DConstants::INVALID_INDEX;
	const bool right_column = right.column != DConstants::INVALID_INDEX;
	if (!left_column && !right_column) {
		Veto("a vector distance of two constants");
		return rollback();
	}
	VectorConstantFacts q;
	const auto &constant = left_column ? right : left;
	q.max_abs = constant.max_abs;
	q.norm2 = constant.norm2;
	VectorGuard guard;
	if (!VectorGuardFor(metric, left_dimensions, left_column && right_column ? nullptr : &q, guard)) {
		Veto("a vector distance whose constant lies outside the range the server computes as DuckDB");
		return rollback();
	}
	const auto bound = [&](double value) {
		const auto literal =
			codec::FormatSqlLiteral(Value::DOUBLE(value), LogicalType::DOUBLE, codec::LiteralContext::Filter);
		if (options_.parameterize && params_->params.size() < SqlParamSet::MAX_PARAMS) {
			param_values_->push_back(Value::DOUBLE(value));
			return "@" + params_->Add("float", literal, Value::DOUBLE(value));
		}
		return literal;
	};
	const auto lo = guard.lo > 0 ? bound(guard.lo) : std::string();
	const auto hi = bound(guard.hi);
	auto sql = std::make_shared<VectorDistanceSql>(
		BuildVectorDistanceSql(metric, negated, left.sql, left_column, right.sql, right_column, lo, hi));
	out = Operand();
	// The server's float, a float32 widened (X1b): `real` keeps it, and the column describes as DuckDB's FLOAT.
	out.sql = "CASE WHEN " + sql->inside + " THEN CAST(" + sql->distance + " AS real) END";
	out.type = LogicalType::FLOAT;
	out.result_type = LogicalType::FLOAT;
	out.kind = ComparableKind::Float;
	out.approximate = true;
	out.distance = std::move(sql);
	return true;
}

bool NodeWriter::WriteDistanceItem(const FunctionExpression &fn, std::string &list) {
	Operand value;
	if (!WriteVectorDistance(fn, value)) {
		return false;
	}
	const std::string output = fn.GetName().GetIdentifierName();
	if (output.size() > 128) {
		return Veto("a result column name longer than 128 characters");
	}
	if (StringUtil::StartsWith(StringUtil::Lower(output), HIDDEN_VECTOR_PREFIX)) {
		return Veto("a result column named " + output);
	}
	if (!CheckNewResultName(output)) {
		return false;
	}
	list += (list.empty() ? "" : ", ") + value.sql + " AS " + QuoteIdentifier(output);
	out_.column_types.push_back(LogicalType::FLOAT);
	out_.cast_types.push_back(LogicalType::INVALID);
	out_.column_names.push_back(output);
	// The rows outside the guard: a copy of each vector argument, NULL inside it -- the server reads no vector for a
	// row it computed -- from which the vehicle's projection computes DuckDB's value by the query's own call.
	WrittenQuery::RestoredColumn restored;
	restored.position = outputs_.size();
	auto call = fn.Copy();
	call->SetAlias(Identifier());
	for (idx_t i = 0; i < 2; i++) {
		auto &argument = fn.GetArguments()[i].GetExpression();
		if (argument.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
			continue;
		}
		idx_t index;
		if (!ResolveColumn(argument.Cast<ColumnRefExpression>(), index)) {
			return false;
		}
		// A vector is read as itself (no cast in BuildReadExpression), which under a qualifier adds its own alias --
		// `[r1].[v] AS [v]`, no expression: the column's SQL is the read.
		const auto read = ColumnSql(index);
		HiddenVector hidden;
		hidden.name = HIDDEN_VECTOR_PREFIX + std::to_string(hidden_vectors_.size() + 1);
		hidden.sql =
			"CASE WHEN NOT (" + value.distance->inside + ") THEN " + read + " END AS " + QuoteIdentifier(hidden.name);
		hidden.read_sql = read + " AS " + QuoteIdentifier(hidden.name);
		hidden.distance_output = output;
		hidden.type = types_[index];
		call->Cast<FunctionExpression>().GetArgumentsMutable()[i].GetExpressionMutable() =
			make_uniq<ColumnRefExpression>(Identifier(hidden.name));
		restored.hidden.push_back(hidden.name);
		hidden_vectors_.push_back(std::move(hidden));
	}
	restored.value = std::shared_ptr<ParsedExpression>(std::move(call));
	out_.restored.push_back(std::move(restored));
	OutputColumn entry;
	entry.name = output;
	entry.column_index = DConstants::INVALID_INDEX;
	entry.value = std::move(value);
	outputs_.push_back(std::move(entry));
	return true;
}

bool NodeWriter::WriteKnnOverTop(const SelectModifiers &modifiers) {
	if (hidden_vectors_.empty() || ordered_by_distance_.empty() || !modifiers.order ||
		modifiers.order->orders.size() != 1 || !modifiers.Limited() || modifiers.offset_value > 0) {
		return false;
	}
	// A derived table's column names must be unique under the database's collation, which may fold more than
	// CheckNewResultName does (a trailing space, an accent under _AI: 8156). Names of ASCII with no trailing space
	// cannot be folded together that way; any other keeps the plain form.
	for (auto &output : outputs_) {
		for (const unsigned char c : output.name) {
			if (c >= 0x80) {
				return false;
			}
		}
		if (output.name.empty() || output.name.back() == ' ') {
			return false;
		}
	}
	// The statement as written, its hidden columns the vectors' reads: the server passes them through its TOP (k)
	// sort, computing nothing for them.
	std::string inner = out_.statement;
	for (auto &hidden : hidden_vectors_) {
		const auto at = inner.find(hidden.sql);
		if (at == std::string::npos || inner.find(hidden.sql, at + 1) != std::string::npos) {
			return false;
		}
		inner.replace(at, hidden.sql.size(), hidden.read_sql);
	}
	// Over the k rows: a hidden vector where its distance is NULL -- outside the guard, or an operand NULL (then this
	// vector is NULL too, or, of two columns, the other one is, and DuckDB's restore needs both: the value stays NULL)
	// -- and the server's order again, by the classes the values give.
	const std::string knn = "[__mssql_knn]";
	std::string list;
	for (auto &output : outputs_) {
		list += (list.empty() ? "" : ", ") + knn + "." + QuoteIdentifier(output.name);
	}
	VectorDistanceSql over_rows;
	const auto distance = knn + "." + QuoteIdentifier(ordered_by_distance_);
	for (auto &hidden : hidden_vectors_) {
		const auto vector = knn + "." + QuoteIdentifier(hidden.name);
		list += ", CASE WHEN " + knn + "." + QuoteIdentifier(hidden.distance_output) + " IS NULL THEN " + vector +
				" END AS " + QuoteIdentifier(hidden.name);
		if (hidden.distance_output == ordered_by_distance_) {
			over_rows.null_tests += (over_rows.null_tests.empty() ? "" : " OR ") + vector + " IS NULL";
		}
	}
	if (over_rows.null_tests.empty()) {
		return false;
	}
	over_rows.inside = distance + " IS NOT NULL";
	OrderType type;
	OrderByNullType null_order;
	OrderDirection(modifiers.order->orders[0], type, null_order);
	out_.statement = "SELECT " + list + " FROM (" + inner + ") AS " + knn + " ORDER BY " +
					 VectorDistanceOrderTerms(over_rows, type == OrderType::DESCENDING,
											  null_order == OrderByNullType::NULLS_FIRST, distance);
	return true;
}

}  // namespace node_writer
}  // namespace mssql
}  // namespace duckdb
