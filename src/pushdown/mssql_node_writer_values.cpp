#include "codec/literal_format.hpp"
#include "pushdown/mssql_node_writer.hpp"
#include "pushdown/mssql_sql_writer.hpp"

#include "catalog/mssql_column_info.hpp"
#include "codec/target_string_type.hpp"
#include "pushdown/mssql_decimal_arithmetic.hpp"
#include "pushdown/mssql_expression_vocabulary.hpp"
#include "pushdown/mssql_order_term.hpp"
#include "query/mssql_identifier.hpp"
#include "query/mssql_sql_params.hpp"

#include <cmath>
#include <deque>

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/decimal.hpp"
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
namespace node_writer {

// A typed literal: DuckDB compares in the cast's type, which must be the
// column's own for the server's comparison to be the same one.
bool NodeWriter::TypedLiteralFor(const LogicalType &target, const std::string &peer_name, const ParsedExpression &expr,
								 Value &out) {
	auto &cast = expr.Cast<CastExpression>();
	LogicalTypeId id;
	if (cast.IsTryCast() || !BuiltinTypeOf(cast.TargetType(), id) || id != target.id() ||
		target.id() == LogicalTypeId::DECIMAL || cast.Child().GetExpressionClass() != ExpressionClass::CONSTANT) {
		return Veto("constant " + expr.ToString() + " against " + peer_name);
	}
	auto &literal = cast.Child().Cast<ConstantExpression>().GetLiteral();
	if (literal.kind != LiteralKind::STRING) {
		return Veto("constant " + expr.ToString() + " against " + peer_name);
	}
	auto cast_value = Value(literal.text).DefaultTryCastAs(target, nullptr, true);
	if (!cast_value) {
		return Veto("constant " + expr.ToString() + " does not cast to " + target.ToString());
	}
	if (!codec::ServerHoldsValue(*cast_value)) {
		// Issue #447: 'infinity' / a year past 9999 -- no server value
		// compares with it as DuckDB's do; the statement stays with DuckDB.
		// So does a float's NaN / infinity, which no literal says (review of #766).
		return Veto("constant " + expr.ToString() + " is no value SQL Server holds");
	}
	out = std::move(*cast_value);
	return true;
}

bool NodeWriter::StringLiteralFor(ComparableKind kind, const LogicalType &target, const ParsedExpression &expr,
								  Value &out) {
	auto &literal = expr.Cast<ConstantExpression>().GetLiteral();
	if (kind == ComparableKind::String) {
		out = Value(literal.text);
		return true;
	}
	// DuckDB casts a string literal to the column's type; a failed cast is
	// DuckDB's error to raise, so the statement stays local.
	auto cast_value = Value(literal.text).DefaultTryCastAs(target, nullptr, true);
	if (!cast_value) {
		return Veto("constant '" + literal.text + "' does not cast to " + target.ToString());
	}
	if (!codec::ServerHoldsValue(*cast_value)) {
		return Veto("constant '" + literal.text + "' is no value SQL Server holds");
	}
	out = std::move(*cast_value);
	return true;
}

bool NodeWriter::NumericLiteralFor(ComparableKind kind, const LogicalType &target, const std::string &peer_name,
								   const ParsedExpression &expr, Value &out) {
	auto &literal = expr.Cast<ConstantExpression>().GetLiteral();
	if (kind != ComparableKind::ExactNumeric && kind != ComparableKind::Float) {
		return Veto("numeric constant against " + peer_name);
	}
	// DuckDB compares in the wider of the two types; the server compares in
	// the column's. They agree exactly when the constant survives the trip
	// into the column's type and back: 2.0 against an int is 2 both ways,
	// 2.5 or 300 against a tinyint is not, and stays local.
	const Value original = literal.ToValue();
	auto cast_value = original.DefaultTryCastAs(target, nullptr, true);
	if (!cast_value) {
		return Veto("constant " + literal.text + " does not fit " + peer_name);
	}
	auto back = cast_value->DefaultTryCastAs(original.type(), nullptr, true);
	if (!back || !Value::NotDistinctFrom(*back, original)) {
		return Veto("constant " + literal.text + " is not exact in " + peer_name);
	}
	if (!codec::ServerHoldsValue(*cast_value)) {
		return Veto("constant " + literal.text + " is no value SQL Server holds");	// 1e400 is DOUBLE's infinity
	}
	out = std::move(*cast_value);
	return true;
}

bool NodeWriter::ConstantFor(ComparableKind kind, const LogicalType &target, const std::string &peer_name,
							 const ParsedExpression &expr, Value &out) {
	if (kind == ComparableKind::None || target.id() == LogicalTypeId::INVALID) {
		return Veto(peer_name + " is not compared with a constant on the server");
	}
	if (expr.GetExpressionClass() == ExpressionClass::CAST) {
		return TypedLiteralFor(target, peer_name, expr, out);
	}
	if (expr.GetExpressionClass() != ExpressionClass::CONSTANT) {
		return Veto("comparison operand " + expr.ToString());
	}
	auto &literal = expr.Cast<ConstantExpression>().GetLiteral();
	switch (literal.kind) {
	case LiteralKind::STRING:
		return StringLiteralFor(kind, target, expr, out);
	case LiteralKind::INTEGER:
	case LiteralKind::NUMERIC:
		return NumericLiteralFor(kind, target, peer_name, expr, out);
	case LiteralKind::BOOLEAN:
		if (kind != ComparableKind::Boolean) {
			return Veto("boolean constant against " + peer_name);
		}
		out = literal.ToValue();
		return true;
	default:
		return Veto("constant " + expr.ToString() + " against " + peer_name);
	}
}

std::string NodeWriter::Parameter(const MSSQLColumnInfo *column, const Value &value) {
	// The vocabulary's constant: @pN declared from the column it is compared
	// with (076 / #361) -- or, against an expression, from its own value,
	// already cast to the expression's type -- or a literal. The vehicle
	// carries each parameter's VALUE (mssql_scan_params renders its own
	// literal), kept beside the set.
	const size_t before = params_->params.size();
	std::string sql =
		ExpressionVocabulary::Constant(value, value.type(), options_.parameterize ? params_ : nullptr, column);
	if (params_->params.size() > before) {
		param_values_->push_back(value);
	}
	return sql;
}

bool NodeWriter::BindConstant(const Operand &peer, Operand &constant, bool arithmetic) {
	const std::string peer_name = peer.column ? peer.column->name : peer.sql;
	if (arithmetic && constant.constant->GetExpressionClass() == ExpressionClass::CONSTANT &&
		constant.constant->Cast<ConstantExpression>().GetLiteral().kind == LiteralKind::NUMERIC &&
		IntegerRank(peer.type.id()) > 0) {
		// In a VALUE, a decimal literal widens DuckDB's result (`tiny + 2.0` is
		// DECIMAL, 257.0 for 255) where the exact-trip typing would keep the
		// server's tinyint and overflow. A comparison only needs the trip.
		return Veto("a decimal constant beside " + peer_name);
	}
	Value value;
	if (!ConstantFor(peer.kind, peer.type, peer_name, *constant.constant, value)) {
		return false;
	}
	if (value.IsNull()) {
		return Veto("a NULL constant");
	}
	const size_t before = params_->params.size();
	constant.sql = Parameter(peer.column, value);
	if (arithmetic && peer.kind == ComparableKind::String) {
		// A string constant in a VALUE (a CASE / COALESCE branch) types the
		// result on the server: a longer one widens it (varchar(30) for a
		// varchar(20) column), a literal is nvarchar(4000). DuckDB keeps the
		// column's type. So it must fit the column's own declaration, and a
		// literal says it (measured, both).
		//
		// A computed string -- another COALESCE / CASE -- has no declaration to
		// fit, and none to read: `'12' - COALESCE(name, 'x')` reaches here from
		// WriteArithmetic, before DuckDB's binder has refused the statement, and
		// took the process down on the null column (issue #662).
		if (!peer.column) {
			return Veto("a string constant beside the computed string " + peer_name);
		}
		const std::string own =
			ExpressionVocabulary::DeclarationForColumn(*peer.column, Value(""), LogicalType::VARCHAR);
		if (own.empty() || ExpressionVocabulary::DeclarationForColumn(*peer.column, value, value.type()) != own) {
			return Veto("a string constant that does not fit " + peer_name);
		}
		if (params_->params.size() == before) {
			constant.sql = ExpressionVocabulary::Cast(constant.sql, own);
		}
	} else if (arithmetic && params_->params.size() == before) {
		// A literal's type is the server's own reading of it -- `1` an int,
		// `3000000000` a numeric(10,0) -- so `tiny + 1` would widen there where
		// DuckDB keeps UTINYINT and overflows at 255, and `big + 3000000000`
		// turn numeric. A parameter is declared from the column; a literal must
		// say its type itself.
		std::string declaration;
		try {
			declaration = DeclarationForValue("p", value.type(), value);
		} catch (const std::exception &) {
			return Veto("constant " + value.ToString() + " has no T-SQL type");
		}
		constant.sql = "CAST(" + constant.sql + " AS " + declaration + ")";
	}
	constant.type = value.type();
	constant.kind = peer.kind;
	constant.constant = nullptr;
	if (value.type().id() == LogicalTypeId::DOUBLE) {
		constant.max_abs = std::fabs(DoubleValue::Get(value));
	}
	return true;
}

// QUALIFY naming a select-list alias (no FROM column has the name).
const OutputColumn *NodeWriter::QualifyAliasOf(const ColumnRefExpression &ref) const {
	idx_t index;
	if (!qualify_aliases_ || ref.ColumnNames().size() != 1 || FindColumn(ref, index) != 0) {
		return nullptr;
	}
	for (auto &output : outputs_) {
		if (StringUtil::CIEquals(output.name, ref.GetColumnName().GetIdentifierName())) {
			return &output;
		}
	}
	return nullptr;
}

bool NodeWriter::WriteQualifyAlias(const OutputColumn &alias, Operand &out) {
	if ((alias.value.division || alias.value.approximate) && predicate_depth_ > 0) {
		// As a condition on the expression itself would be (review of E2).
		return Veto("a division / floating-point value in QUALIFY");
	}
	out = alias.value;
	qualify_named_alias_ = true;
	return true;
}

bool NodeWriter::ResolveOwnOrOuter(const ColumnRefExpression &ref, idx_t &index, Operand &out, bool &found) {
	if (outer_ && MayBeOuter(ref, FindColumn(ref, index))) {
		// Not a column here: a correlated one of a node around it.
		if (!WriteOuterColumn(ref, out, found)) {
			return false;
		}
		if (found) {
			return true;
		}
	}
	return ResolveColumn(ref, index);
}

bool NodeWriter::WriteTableColumn(idx_t index, Operand &out) {
	if (!CheckGrouped(index)) {
		return false;
	}
	if (divergent_of_[index] && predicate_depth_ > 0) {
		// NULL there where DuckDB says inf (or the last bits differ): a
		// condition on it would pick other rows (review of PR E1).
		return Veto("a derived division / floating-point aggregate in a condition");
	}
	const auto &column = columns_[index];
	out.sql = ColumnSql(index);
	ReadAsTimestampNs(column, out);
	out.type = column.duckdb_type;
	out.kind = KindOf(column);
	out.column = &column;
	// A derived table's integer SUM: decimal(38,0) on the wire, HUGEINT here.
	out.result_type = cast_of_[index].id() != LogicalTypeId::INVALID ? cast_of_[index] : LogicalType::INVALID;
	out.cast_result = cast_of_[index].id() != LogicalTypeId::INVALID;
	// It stays a division / floating-point aggregate outside its node, as a scalar subquery's result does: an
	// aggregate over it would count the server's NULL where DuckDB has inf (review of #760).
	out.division = divergent_of_[index];
	out.approximate = divergent_of_[index];
	return true;
}

void ReadAsTimestampNs(const MSSQLColumnInfo &column, Operand &out) {
	if (!column.ReadsTimestampNsRange()) {
		return;
	}
	// NULL past 1677-2262 here, so on the server too wherever it is computed with, tested or counted.
	out.stored_sql = out.sql;
	out.sql = MSSQLColumnInfo::TimestampNsReadValue(out.sql);
}

bool NodeWriter::WriteColumnRef(const ColumnRefExpression &ref, Operand &out) {
	idx_t index;
	const OutputColumn *alias = QualifyAliasOf(ref);
	if (alias && alias->column_index == DConstants::INVALID_INDEX) {
		return WriteQualifyAlias(*alias, out);
	}
	if (alias) {
		index = alias->column_index;
	} else {
		bool found = false;
		if (!ResolveOwnOrOuter(ref, index, out, found)) {
			return false;
		}
		if (found) {
			return true;
		}
	}
	return WriteTableColumn(index, out);
}

bool NodeWriter::WriteOperands(const vector<unique_ptr<ParsedExpression>> &children, std::vector<Operand> &operands) {
	for (idx_t i = 0; i < operands.size(); i++) {
		if (!WriteValue(*children[i], operands[i])) {
			return false;
		}
	}
	return true;
}

//! Each operand's T-SQL.
static std::vector<std::string> SqlOf(const std::vector<Operand> &operands) {
	std::vector<std::string> args;
	for (auto &operand : operands) {
		args.push_back(operand.sql);
	}
	return args;
}

bool NodeWriter::WriteCoalesceOrNullIf(const OperatorExpression &op, Operand &out) {
	const bool null_if = op.GetExpressionType() == ExpressionType::OPERATOR_NULLIF;
	if (op.GetExpressionType() != ExpressionType::OPERATOR_COALESCE && !null_if) {
		return Veto("value " + op.ToString());
	}
	std::vector<Operand> operands(op.GetChildren().size());
	if (!WriteOperands(op.GetChildren(), operands)) {
		return false;
	}
	if (null_if && (operands.size() != 2 || operands[0].constant)) {
		// NULLIF's first operand types its result; a constant there has none
		// to give (and NULLIF(NULL, x) is T-SQL error 4151).
		return Veto("value " + op.ToString());
	}
	if (operands.empty()) {
		return Veto("value " + op.ToString());
	}
	if (!Unify(operands, out, null_if ? UnifyForm::NullIf : UnifyForm::Coalesce)) {
		return false;
	}
	const auto args = SqlOf(operands);
	// T-SQL's COALESCE takes two operands at least; DuckDB's of one is that operand (review).
	out.sql = null_if			 ? ExpressionVocabulary::NullIf(args[0], args[1])
			  : args.size() == 1 ? args[0]
								 : ExpressionVocabulary::Coalesce(args);
	return true;
}

bool NodeWriter::WriteAggregateCall(const FunctionExpression &fn, AggregateKind aggregate, Operand &out) {
	const AggregateCall call{
		fn.GetArguments(),
		fn.Distinct(),
		fn.Filter().get(),
		fn.OrderBy() ? &fn.OrderBy()->orders : nullptr,
		fn.ExportState() || !fn.GetQualifiedName().Schema().empty() || !fn.GetQualifiedName().Catalog().empty(),
		fn.FunctionName().GetIdentifierName(),
		fn.ToString(),
		""};
	return WriteAggregate(call, aggregate, out);
}

// Unreachable on the 2.0 pin: DuckDB's nullif is a system macro its
// rewriter keeps local. Kept for a DuckDB that hands it over.
bool NodeWriter::WriteNullIfFunction(const FunctionExpression &fn, Operand &out) {
	std::vector<Operand> operands(2);
	for (idx_t i = 0; i < 2; i++) {
		if (!WriteValue(fn.GetArguments()[i].GetExpression(), operands[i])) {
			return false;
		}
	}
	if (operands[0].constant) {
		return Veto("nullif of a constant");
	}
	if (!Unify(operands, out, UnifyForm::NullIf)) {
		return false;
	}
	out.sql = ExpressionVocabulary::NullIf(operands[0].sql, operands[1].sql);
	return true;
}

// A function as a value: an aggregate, a division, nullif, else arithmetic.
bool NodeWriter::WriteFunctionValue(const FunctionExpression &fn, Operand &out) {
	const auto &name = fn.FunctionName().GetIdentifierName();
	if (IsVectorDistance(fn)) {
		// Spec 094 P1b: an operand computes with the server's last bits (a condition would choose rows by them with no
		// re-check), and the rows outside the guard could not be restored inside an expression.
		return Veto("a vector distance in an expression or a condition: only a result column or an ORDER BY key goes");
	}
	if (IsSpatialFunctionName(StringUtil::Lower(name))) {
		return WriteSpatialFunction(fn, out);
	}
	DatePartSpecifier part;
	const ParsedExpression *part_arg = nullptr;
	if (DatePartCallOf(fn, part, part_arg)) {
		return WriteDatePart(fn, out);
	}
	AggregateKind aggregate;
	if (AggregateFor(name, aggregate)) {
		return WriteAggregateCall(fn, aggregate, out);
	}
	if (name == "/" && fn.GetArguments().size() == 2) {
		return WriteDivide(fn, out);
	}
	if (StringUtil::CIEquals(name, "nullif") && fn.GetArguments().size() == 2) {
		return WriteNullIfFunction(fn, out);
	}
	if ((StringUtil::CIEquals(name, "substring") || StringUtil::CIEquals(name, "substr")) && IsBuiltinCall(fn)) {
		return WriteSubstring(fn, out);
	}
	return WriteArithmetic(fn, out);
}

//! A collation under which the server's string functions count code points, as DuckDB's do: a supplementary-character
//! one (an `SC` token: `_SC`, `_SC_UTF8`) or one of version 140, which are -- a whole token, not a prefix
//! (SQL_Scandinavian_CP850_CI_AS counts UTF-16 code units; review).
static bool CountsCodePoints(const std::string &collation) {
	for (auto &token : StringUtil::Split(StringUtil::Lower(collation), '_')) {
		if (token == "sc" || token == "140") {
			return true;
		}
	}
	return false;
}

bool NodeWriter::WriteSubstring(const FunctionExpression &fn, Operand &out) {
	const auto &args = fn.GetArguments();
	if (args.size() != 2 && args.size() != 3) {
		return Veto("function " + fn.ToString());
	}
	for (auto &arg : args) {
		if (arg.HasName()) {
			return Veto("function " + fn.ToString());
		}
	}
	int64_t start;
	int64_t length = NumericLimits<int32_t>::Maximum();
	if (!IntegerLiteralOf(args[1].GetExpression(), start) ||
		(args.size() == 3 && !IntegerLiteralOf(args[2].GetExpression(), length))) {
		return Veto("substring with a start or a length that is not an integer constant " + fn.ToString());
	}
	if (start < 1 || start > NumericLimits<int32_t>::Maximum() || length < 0 ||
		length > NumericLimits<int32_t>::Maximum()) {
		// A negative start counts from the end in DuckDB; T-SQL's takes none of it.
		return Veto("substring from " + std::to_string(start) + " for " + std::to_string(length));
	}
	Operand source;
	if (!WriteValue(args[0].GetExpression(), source)) {
		return false;
	}
	if (!source.column || source.kind != ComparableKind::String) {
		return Veto("substring of a value that is not a string column " + fn.ToString());
	}
	const auto &column = *source.column;
	if (column.is_unicode
			? !CountsCodePoints(column.collation_name)
			: !column.is_utf8 && !MSSQLColumnInfo::ClientTranscodedPage(column.sql_type_name, column.collation_name,
																		options_.client_transcode)) {
		return Veto("substring of " + column.sql_type_name + " column " + column.name + " under " +
					column.collation_name + ", whose characters the server counts otherwise");
	}
	const auto value_sql = column.IsBlankPadded() ? "RTRIM(" + source.sql + ")" : source.sql;
	out = Operand();
	out.sql = "SUBSTRING(" + value_sql + ", " + std::to_string(start) + ", " + std::to_string(length) + ")";
	out.type = LogicalType::VARCHAR;
	out.kind = ComparableKind::String;
	// The server's value: a varchar / nvarchar of the column's collation and length (a char(n)'s SUBSTRING is a
	// varchar, measured), owned here as a subquery's result column is.
	MSSQLColumnInfo part(column.name, column.column_id, column.is_unicode ? "nvarchar" : "varchar", column.max_length,
						 0, 0, true, column.collation_name, "", MSSQLDatetime2Read::Nanoseconds,
						 tds::GeometryAs::Geometry);
	part.code_page = column.code_page;
	part.database_code_page = column.database_code_page;
	subquery_columns_.push_back(std::move(part));
	out.column = &subquery_columns_.back();
	out.string_part = true;
	return true;
}

bool NodeWriter::WriteValue(const ParsedExpression &expr, Operand &out) {
	out = Operand();
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF:
		return WriteColumnRef(expr.Cast<ColumnRefExpression>(), out);
	case ExpressionClass::CONSTANT:
		// A constant: typed by its peer.
		out.constant = &expr;
		return true;
	case ExpressionClass::CAST: {
		auto &cast = expr.Cast<CastExpression>();
		if (cast.Child().GetExpressionClass() == ExpressionClass::CONSTANT) {
			// The rewriter's folded typed literal (`DATE '2024-01-01'`).
			out.constant = &expr;
			return true;
		}
		return WriteCast(cast, out);
	}
	case ExpressionClass::CASE:
		return WriteCase(expr.Cast<CaseExpression>(), out);
	case ExpressionClass::SUBQUERY:
		return WriteScalarSubquery(expr.Cast<SubqueryExpression>(), out);
	case ExpressionClass::OPERATOR:
		return WriteCoalesceOrNullIf(expr.Cast<OperatorExpression>(), out);
	case ExpressionClass::WINDOW:
		return WriteWindow(expr.Cast<WindowExpression>(), out);
	case ExpressionClass::FUNCTION:
		return WriteFunctionValue(expr.Cast<FunctionExpression>(), out);
	default:
		return Veto("value " + expr.ToString());
	}
}

//! Whether an operand is (a cast of) a division.
static bool AnyDivision(const std::vector<Operand> &operands) {
	for (auto &operand : operands) {
		if (operand.division) {
			return true;
		}
	}
	return false;
}

//! The first operand that is not a constant, which types the others; none among constants only.
static const Operand *FirstTyped(const std::vector<Operand> &operands) {
	for (auto &operand : operands) {
		if (!operand.constant) {
			return &operand;
		}
	}
	return nullptr;
}

//! A char(n) / nchar(n) column, or a value of one.
static bool IsFixedLengthString(const Operand &operand) {
	const auto string_type = StringUtil::Lower(operand.column ? operand.column->sql_type_name : string());
	return string_type == "char" || string_type == "nchar";
}

// A string branch of the peer's kind and type: what it must be for its bytes
// to reach DuckDB as the scan's would.
bool NodeWriter::CheckStringBranch(const Operand &operand, const Operand &peer) {
	if (peer.kind != ComparableKind::String) {
		return true;
	}
	if (!operand.column || !peer.column || operand.column->collation_name != peer.column->collation_name) {
		return Veto("string branches that are not columns of one collation");
	}
	// A value, not a comparison: it reaches DuckDB as bytes. Unicode and UTF-8
	// columns arrive as DuckDB's UTF-8, and a single-byte page the client
	// transcodes by the value's own wire collation (spec 092 D8). Any other
	// code-page varchar is read through an NVARCHAR cast (BuildReadExpression),
	// which a branch does not have (#224).
	if (!operand.column->is_unicode && !operand.column->is_utf8 &&
		!MSSQLColumnInfo::ClientTranscodedPage(operand.column->sql_type_name, operand.column->collation_name,
											   options_.client_transcode)) {
		return Veto("a code-page varchar in a computed value");
	}
	// Issue #405: a char(n) / nchar(n) reaches DuckDB without its padding
	// (a fixed-length wire type the codec trims, or the scan's NCHAR read).
	// A value computed from it has the type the server's precedence gives --
	// varchar / nvarchar beside a constant, nvarchar when transcoded without
	// UTF8SUPPORT -- and keeps the blanks: COALESCE(code, 'x') was 'AB  '
	// where the scan reads 'AB'.
	if (IsFixedLengthString(operand)) {
		return Veto("a char(n) / nchar(n) in a computed value");
	}
	return true;
}

bool NodeWriter::CheckBranch(const Operand &operand, const Operand &peer) {
	// One type for every branch: the promotions differ otherwise. A string
	// branch must be a column under the peer's collation -- two collations
	// meeting in one expression are the server's error (468), not a result.
	if (operand.kind != peer.kind || operand.type != peer.type) {
		return Veto("branches of " + peer.type.ToString() + " and " + operand.type.ToString());
	}
	// An integer SUM is HUGEINT in DuckDB and decimal(38,0) on the wire: a
	// COALESCE / CASE over it is cast back as it is, so every branch that is
	// not a constant (typed from it) must be one too.
	if (operand.cast_result != peer.cast_result) {
		return Veto("an integer SUM beside another decimal(38,0)");
	}
	return CheckStringBranch(operand, peer);
}

// The constant branches typed from the peer, a NULL constant kept as NULL.
bool NodeWriter::BindBranchConstants(std::vector<Operand> &operands, const Operand &peer, bool &typed_constant) {
	for (auto &operand : operands) {
		if (!operand.constant) {
			continue;
		}
		if (operand.constant->GetExpressionClass() == ExpressionClass::CONSTANT &&
			operand.constant->Cast<ConstantExpression>().GetLiteral().IsNull()) {
			operand.sql = "NULL";
			operand.constant = nullptr;
			continue;
		}
		if (!BindConstant(peer, operand, true)) {
			return false;
		}
		typed_constant = true;
	}
	return true;
}

//! A constant branch of a CASE / COALESCE beside a decimal that UnifyExactNumerics does not take (one cast back after
//! the read): DuckDB's type follows its literal rules (`COALESCE(v, 700)` is DECIMAL(12,2) there, decimal(10,2)
//! here). An integer SUM is HUGEINT in DuckDB whatever the constant: known. A DECIMAL(38, s) stays DECIMAL(38, s): the
//! width is capped. NULLIF and a LAG / LEAD default are of their first operand's type on both sides.
static bool ConstantMovesDecimalType(const Operand &peer, UnifyForm form) {
	return (form == UnifyForm::Case || form == UnifyForm::Coalesce) && peer.type.id() == LogicalTypeId::DECIMAL &&
		   DecimalType::GetWidth(peer.type) < 38 &&
		   !(peer.cast_result && peer.result_type.id() != LogicalTypeId::DECIMAL);
}

//! The unified value: the peer's type, and what any branch makes of it.
static void UnifiedResult(const std::vector<Operand> &operands, const Operand &peer, bool typed_constant,
						  UnifyForm form, Operand &result) {
	result = Operand();
	result.type = peer.type;
	result.kind = peer.kind;
	result.result_type = peer.result_type;
	result.cast_result = peer.cast_result;
	result.type_uncertain = typed_constant && ConstantMovesDecimalType(peer, form);
	for (auto &operand : operands) {
		result.approximate = result.approximate || operand.approximate;
		result.type_uncertain = result.type_uncertain || operand.type_uncertain;
		// A branch's NULL where DuckDB says inf is the result's (a window's
		// value over a division, review of E2).
		result.division = result.division || operand.division;
	}
}

//! Constants only, each an integer literal or NULL, one at least not NULL: the type DuckDB gives the expression into
//! `type` -- its literals' own (Literal::ToValue: INTEGER, BIGINT past INTEGER's range, -2147483648 included), the
//! wider of them. False for anything else (a decimal or a string literal, a literal past BIGINT's range).
static bool IntegerLiteralsType(const std::vector<Operand> &operands, LogicalType &type) {
	bool any = false;
	bool wide = false;
	for (auto &operand : operands) {
		if (!operand.constant || operand.constant->GetExpressionClass() != ExpressionClass::CONSTANT) {
			return false;
		}
		auto &literal = operand.constant->Cast<ConstantExpression>().GetLiteral();
		if (literal.IsNull()) {
			continue;
		}
		if (literal.kind != LiteralKind::INTEGER) {
			return false;
		}
		const auto id = literal.ToValue().type().id();
		if (id != LogicalTypeId::INTEGER && id != LogicalTypeId::BIGINT) {
			return false;
		}
		any = true;
		wide = wide || id == LogicalTypeId::BIGINT;
	}
	type = wide ? LogicalType::BIGINT : LogicalType::INTEGER;
	return any;
}

//! A constant branch's type as DuckDB's binder takes it into a CASE / COALESCE's type
//! (ExpressionBinder::GetExpressionReturnType): NULL; an integer literal INTEGER_LITERAL, which takes a peer integer's
//! type where it fits; a decimal literal its own DECIMAL (a DOUBLE with an exponent); a string literal STRING_LITERAL.
//! False for a typed or a boolean literal.
static bool BranchConstantType(const ParsedExpression &constant, LogicalType &type) {
	if (constant.GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	auto &literal = constant.Cast<ConstantExpression>().GetLiteral();
	if (literal.IsNull()) {
		type = LogicalType::SQLNULL;
		return true;
	}
	switch (literal.kind) {
	case LiteralKind::INTEGER: {
		const auto value = literal.ToValue();
		type = value.type().IsIntegral() ? LogicalType::INTEGER_LITERAL(value) : value.type();
		return true;
	}
	case LiteralKind::NUMERIC:
		type = literal.ToValue().type();
		return true;
	case LiteralKind::STRING:
		type = LogicalType(LogicalTypeId::STRING_LITERAL);
		return true;
	default:
		return false;
	}
}

//! A branch's place in DuckDB's fold of a CASE / COALESCE's type: a CASE from its ELSE (the last operand here), then
//! its THENs in order; a COALESCE in order.
static std::vector<idx_t> FoldOrder(idx_t count, UnifyForm form) {
	std::vector<idx_t> order;
	if (form == UnifyForm::Case) {
		order.push_back(count - 1);
	}
	for (idx_t i = 0; i < count; i++) {
		if (form != UnifyForm::Case || i + 1 < count) {
			order.push_back(i);
		}
	}
	return order;
}

bool NodeWriter::UnifyExactNumerics(std::vector<Operand> &operands, Operand &result, UnifyForm form, bool &applies) {
	applies = false;
	if ((form != UnifyForm::Case && form != UnifyForm::Coalesce) || !FirstTyped(operands)) {
		return true;
	}
	std::vector<LogicalType> types;
	for (auto &operand : operands) {
		types.emplace_back();
		if (operand.constant) {
			if (!BranchConstantType(*operand.constant, types.back())) {
				return true;
			}
		} else if (operand.kind != ComparableKind::ExactNumeric || !IsArithmeticType(operand.type) ||
				   operand.cast_result || operand.type_uncertain) {
			// A guessed type would make the fold's a guess too: the old path keeps the uncertainty.
			return true;
		} else {
			types.back() = operand.type;
		}
	}
	applies = true;
	const auto order = FoldOrder(operands.size(), form);
	LogicalType type = types[order[0]];
	for (idx_t i = 1; i < order.size(); i++) {
		const auto &next = types[order[i]];
		const bool combined = options_.context ? LogicalType::TryGetMaxLogicalType(*options_.context, type, next, type)
											   : LogicalType::DefaultTryGetMaxLogicalTypeUnchecked(type, next, type);
		if (!combined) {
			// DuckDB's binder error ("Cannot mix values of type …"), which it raises itself.
			return Veto("branches of " + type.ToString() + " and " + next.ToString());
		}
	}
	type = LogicalType::NormalizeType(type);
	if (!IsArithmeticType(type)) {
		// HUGEINT (a literal past BIGINT), DOUBLE (one with an exponent): no exact numeric the server computes alike.
		return Veto("a CASE / COALESCE of type " + type.ToString());
	}
	const auto declaration = DeclarationForValue("p", type, Value());
	result = Operand();
	result.type = type;
	result.kind = ComparableKind::ExactNumeric;
	for (auto &operand : operands) {
		result.approximate = result.approximate || operand.approximate;
		result.division = result.division || operand.division;
		if (!operand.constant) {
			if (operand.type != type) {
				operand.sql = ExpressionVocabulary::Cast(operand.sql, declaration);
				operand.type = type;
			}
			continue;
		}
		auto &literal = operand.constant->Cast<ConstantExpression>().GetLiteral();
		if (literal.IsNull()) {
			operand.sql = "NULL";
			operand.constant = nullptr;
			continue;
		}
		// The constant in DuckDB's type, as its binder casts it -- a decimal past T's scale rounded half away from zero
		// (`coalesce(d38_0, 0.5)` is 1 there; review of #825), a string as StringLiteralFor reads one --, sent so.
		Value value;
		if (literal.kind == LiteralKind::STRING) {
			if (!StringLiteralFor(ComparableKind::ExactNumeric, type, *operand.constant, value)) {
				return false;
			}
		} else {
			auto cast_value = literal.ToValue().DefaultTryCastAs(type);
			if (!cast_value) {
				// An overflow in DuckDB's cast: the query stays DuckDB's.
				return Veto("constant " + literal.text + " does not fit " + type.ToString());
			}
			value = std::move(*cast_value);
		}
		operand.sql = TypedParameter(declaration, value);
		operand.type = type;
		operand.kind = ComparableKind::ExactNumeric;
		operand.constant = nullptr;
	}
	return true;
}

bool NodeWriter::Unify(std::vector<Operand> &operands, Operand &result, UnifyForm form) {
	if ((form == UnifyForm::Coalesce || form == UnifyForm::NullIf) && AnyDivision(operands)) {
		// COALESCE(x / 0, -1) is -1 there, inf here: the recorded NULL would
		// become a wrong value.
		return Veto("a division under COALESCE / NULLIF");
	}
	bool exact_numerics;
	if (!UnifyExactNumerics(operands, result, form, exact_numerics)) {
		return false;
	}
	if (exact_numerics) {
		return true;
	}
	const Operand *peer = FirstTyped(operands);
	Operand literals;
	if (!peer) {
		// Integer literals only (q12's `sum(CASE … THEN 1 ELSE 0 END)`): each is typed as DuckDB types the
		// expression, an int / bigint parameter or CAST, and the server's CASE / COALESCE is that type too.
		if (!IntegerLiteralsType(operands, literals.type)) {
			return Veto("an expression of constants only");
		}
		literals.kind = ComparableKind::ExactNumeric;
		literals.result_type = literals.type;
		literals.sql = "integer literals";
		peer = &literals;
	}
	if (peer->kind == ComparableKind::None || peer->type.id() == LogicalTypeId::INVALID) {
		return Veto("an expression over " + peer->sql);
	}
	for (auto &operand : operands) {
		if (!operand.constant && !CheckBranch(operand, *peer)) {
			return false;
		}
	}
	const Operand typed_peer = *peer;
	bool typed_constant = false;
	if (!BindBranchConstants(operands, typed_peer, typed_constant)) {
		return false;
	}
	UnifiedResult(operands, typed_peer, typed_constant, form, result);
	return true;
}

bool NodeWriter::WriteCase(const CaseExpression &expr, Operand &out) {
	std::vector<std::string> whens;
	std::vector<Operand> branches;
	for (auto &check : expr.CaseChecks()) {
		std::string when;
		if (!WritePredicate(*check.when_expr, when)) {
			return false;
		}
		whens.push_back(when);
		branches.emplace_back();
		if (!WriteValue(*check.then_expr, branches.back())) {
			return false;
		}
	}
	branches.emplace_back();
	if (!WriteValue(expr.Else(), branches.back())) {
		return false;
	}
	if (!Unify(branches, out, UnifyForm::Case)) {
		return false;
	}
	for (auto &branch : branches) {
		out.division = out.division || branch.division;
		out.approximate = out.approximate || branch.approximate;
	}
	std::vector<std::string> thens;
	for (idx_t i = 0; i + 1 < branches.size(); i++) {
		thens.push_back(branches[i].sql);
	}
	out.sql = ExpressionVocabulary::Case(whens, thens, branches.back().sql);
	return true;
}

//! A string literal (`'5'`), not a typed one.
static bool IsStringLiteral(const ParsedExpression &expr) {
	return expr.GetExpressionClass() == ExpressionClass::CONSTANT &&
		   expr.Cast<ConstantExpression>().GetLiteral().kind == LiteralKind::STRING;
}

bool NodeWriter::WriteDivide(const FunctionExpression &fn, Operand &out) {
	std::vector<Operand> operands(2);
	for (idx_t i = 0; i < 2; i++) {
		if (!WriteValue(fn.GetArguments()[i].GetExpression(), operands[i])) {
			return false;
		}
	}
	if (operands[0].constant && operands[1].constant) {
		return Veto("division of two constants " + fn.ToString());
	}
	if (operands[0].constant && IsStringLiteral(*operands[0].constant)) {
		// DuckDB refuses `'5' / x` beside any number but a FLOAT: `/(INTERVAL, DOUBLE)` matches it as well as
		// `/(DOUBLE, DOUBLE)` (measured on 2.0.1). A FLOAT is not divided here. `x / '5'` is DOUBLE, as written below.
		return Veto("string constant " + operands[0].constant->ToString() + " divided");
	}
	if (predicate_depth_ > 0) {
		// A zero divisor gives inf / NaN here and NULL there: recorded for a
		// selected VALUE (spec 079 D2), but in a condition it changes WHICH rows
		// come back -- `x / 0 IS NULL`, `NOT (x / 0 < 1)` -- so not in one.
		return Veto("a division in a condition");
	}
	if (!options_.ieee_floating_point_ops) {
		// Without it DuckDB raises (or, error_on_division_by_zero off, gives
		// NULL) on a zero divisor: the one case the pushed NULL would hide.
		return Veto("/ with ieee_floating_point_ops = false");
	}
	// DuckDB's `/` divides as DOUBLE whatever the numeric operands, so a
	// constant is a DOUBLE here (`n / 2.5` included), and each side is cast to
	// float on the server.
	Operand as_double;
	as_double.kind = ComparableKind::Float;
	as_double.type = LogicalType::DOUBLE;
	as_double.sql = "a DOUBLE operand";
	for (auto &operand : operands) {
		if (operand.constant) {
			if (!BindConstant(as_double, operand, true)) {
				return false;
			}
			continue;
		}
		if ((operand.kind != ComparableKind::ExactNumeric && operand.kind != ComparableKind::Float) ||
			(!IsArithmeticType(operand.type) && operand.type.id() != LogicalTypeId::DOUBLE)) {
			return Veto("division over " + operand.type.ToString());
		}
	}
	out.sql = ExpressionVocabulary::Divide(operands[0].sql, operands[1].sql);
	out.type = LogicalType::DOUBLE;
	out.kind = ComparableKind::Float;
	out.division = true;
	out.approximate = operands[0].approximate || operands[1].approximate;
	return true;
}

bool NodeWriter::WriteCast(const CastExpression &cast, Operand &out) {
	LogicalTypeId target;
	if (cast.IsTryCast() || !BuiltinTypeOf(cast.TargetType(), target)) {
		return Veto("cast " + cast.ToString());
	}
	Operand child;
	if (!WriteValue(cast.Child(), child)) {
		return false;
	}
	if (child.constant || (child.kind != ComparableKind::ExactNumeric && child.kind != ComparableKind::Float)) {
		return Veto("cast " + cast.ToString());
	}
	// Widening only, where both sides convert exactly the same: a wider
	// integer, or a double (IEEE nearest on both). Anything that can fail,
	// round or format -- to a string, a date, a narrower type -- stays DuckDB's.
	const int from = IntegerRank(child.type.id());
	const int to = IntegerRank(target);
	std::string tsql;
	if (to > 0 && from > 0 && to >= from) {
		// UTINYINT is rank 1 -- SQL Server's tinyint is 0-255, which is what
		// DuckDB spells UTINYINT -- so it reaches here whenever the child is one
		// too. Without its own arm it fell through to "bigint", and then the
		// server computed in bigint what DuckDB overflows in UINT8
		// (`CAST(tiny AS UTINYINT) + 1` at tiny = 255: 256 there, "Overflow in
		// addition of UINT8" here), while out.type still said UTINYINT.
		tsql = target == LogicalTypeId::UTINYINT   ? "tinyint"
			   : target == LogicalTypeId::SMALLINT ? "smallint"
			   : target == LogicalTypeId::INTEGER  ? "int"
												   : "bigint";
	} else if (target == LogicalTypeId::DOUBLE &&
			   (from > 0 || child.type.id() == LogicalTypeId::DECIMAL || child.type.id() == LogicalTypeId::DOUBLE)) {
		tsql = "float";
	} else {
		return Veto("cast " + cast.ToString());
	}
	out = Operand();
	out.division = child.division;
	out.approximate = child.approximate;
	out.sql = ExpressionVocabulary::Cast(child.sql, tsql);
	out.type = target == LogicalTypeId::DOUBLE ? LogicalType::DOUBLE : LogicalType(target);
	out.kind = target == LogicalTypeId::DOUBLE ? ComparableKind::Float : ComparableKind::ExactNumeric;
	return true;
}

bool NodeWriter::WriteNegation(const FunctionExpression &fn, const Operand &operand, Operand &out) {
	// UTINYINT has no negative values in DuckDB; the server's tinyint
	// negation widens. Constants never get here: the rewriter folds them.
	const bool floating = operand.kind == ComparableKind::Float;
	if (operand.constant || (!floating && operand.kind != ComparableKind::ExactNumeric) ||
		operand.type.id() == LogicalTypeId::UTINYINT || (!floating && !IsArithmeticType(operand.type))) {
		return Veto("negation " + fn.ToString());
	}
	if (operand.cast_result) {
		// A value read as the server's type and cast back (an integer SUM, a
		// decimal product): its negation would come back as the server's.
		return Veto("negation of a value whose type is cast back after the read");
	}
	std::string why;
	auto mapping = ExpressionVocabulary::FunctionFor("negate", {operand.type}, why, options_.division_by_zero_errors);
	if (!mapping) {
		return Veto(why);
	}
	out.sql = ExpressionVocabulary::ApplyFunction(*mapping, {operand.sql});
	out.type = operand.type;
	out.kind = operand.kind;
	out.type_uncertain = operand.type_uncertain;
	out.division = operand.division;
	out.approximate = operand.approximate;
	// MoveUnaryMinusRule moves `-x > c` to `x < -c` for any numeric type,
	// but only an integer negation can overflow (at its minimum).
	out.moves_constant = IntegerRank(operand.type.id()) > 0;
	return true;
}

//! #515: a numeric literal DuckDB types on its own beside `peer` -- an integer literal beside a decimal (INTEGER /
//! BIGINT: `1 - d` is DECIMAL(16,2) for a DECIMAL(15,2) d), a decimal literal beside any exact numeric (its own
//! DECIMAL(digits, fraction digits): `tiny + 2.0` is DECIMAL(5,1)). An integer literal beside an integer takes that
//! integer's type where it fits (DuckDB's integer literal): BindConstant's exact trip.
static bool TakesItsOwnType(const Operand &peer, const Operand &constant) {
	if (peer.kind != ComparableKind::ExactNumeric || !IsArithmeticType(peer.type) ||
		constant.constant->GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	const auto kind = constant.constant->Cast<ConstantExpression>().GetLiteral().kind;
	return kind == LiteralKind::NUMERIC || (kind == LiteralKind::INTEGER && peer.type.id() == LogicalTypeId::DECIMAL);
}

bool NodeWriter::BindOwnTypedConstant(Operand &constant) {
	const auto &literal = constant.constant->Cast<ConstantExpression>().GetLiteral();
	const Value value = literal.ToValue();
	// A literal past BIGINT (HUGEINT), or one with an exponent (DOUBLE): no exact numeric the server types as DuckDB.
	if (value.IsNull() || !IsArithmeticType(value.type()) || !codec::ServerHoldsValue(value)) {
		return Veto("constant " + literal.text + " of type " + value.type().ToString() + " in arithmetic");
	}
	// Declared as DuckDB types it, so the server's result type follows the same rules (ExactArithmeticOf).
	const size_t before = params_->params.size();
	constant.sql = Parameter(nullptr, value);
	if (params_->params.size() == before) {
		std::string declaration;
		try {
			declaration = DeclarationForValue("p", value.type(), value);
		} catch (const std::exception &) {
			return Veto("constant " + value.ToString() + " has no T-SQL type");
		}
		constant.sql = ExpressionVocabulary::Cast(constant.sql, declaration);
	}
	constant.type = value.type();
	constant.kind = ComparableKind::ExactNumeric;
	constant.constant = nullptr;
	NarrowestDecimalOf(value, constant.own_digits);
	return true;
}

//! Whether DuckDB binds a string literal in `op` beside the exact numeric `peer` as the peer's type, as BindConstant
//! types it (measured on 2.0.1 over SMALLINT, INTEGER, BIGINT, UTINYINT and DECIMAL, the literal on either side of
//! `+ - * %`). Where an overload over a temporal type matches the peer as well, the call is ambiguous, a binder error:
//! `i + '5'` (`+(INTEGER, DATE)`) and `'5' + i` (`+(DATE, INTEGER)`), `'5' - i` (`-(DATE, INTEGER)`), `b * '5'`
//! (`*(BIGINT, INTERVAL)`) and `'5' * b` (`*(INTERVAL, BIGINT)`); beside a decimal DuckDB computes in DOUBLE
//! (`d + '0.1'` is 0.15000000000000002 for 0.05) or refuses (`d * '2'`). The server computes each exactly in the
//! peer's type (reviews of #817). Any other type is not taken.
static bool StringLiteralTakesPeerType(const std::string &op, const LogicalType &peer, bool literal_left) {
	switch (peer.id()) {
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::SMALLINT:
		return true;
	case LogicalTypeId::INTEGER:
		return op != "+" && !(op == "-" && literal_left);
	case LogicalTypeId::BIGINT:
		return op != "*";
	default:
		return false;
	}
}

// A constant operand of `+ - * %` typed as DuckDB types it: from the other one, or its own (TakesItsOwnType).
bool NodeWriter::BindArithmeticConstant(const FunctionExpression &fn, Operand &left, Operand &right) {
	if (left.constant && right.constant) {
		return Veto("arithmetic on two constants " + fn.ToString());
	}
	const auto &name = fn.FunctionName().GetIdentifierName();
	const bool modulo = name == "%";
	const auto bind = [&](const Operand &peer, Operand &constant, bool constant_left) {
		if (peer.kind == ComparableKind::Float && IsStringLiteral(*constant.constant)) {
			// `avg(x) * '2'`: DuckDB matches `*(DOUBLE, INTERVAL)` as well as `*(DOUBLE, DOUBLE)`, a binder error
			// (review).
			return Veto("string constant " + constant.constant->ToString() + " in " + name + " beside a DOUBLE");
		}
		if (peer.kind == ComparableKind::ExactNumeric && IsStringLiteral(*constant.constant) &&
			!StringLiteralTakesPeerType(name, peer.type, constant_left)) {
			return Veto("string constant " + constant.constant->ToString() + " in " + name + " beside " +
						peer.type.ToString());
		}
		if (!modulo && TakesItsOwnType(peer, constant)) {
			return BindOwnTypedConstant(constant);
		}
		return BindConstant(peer, constant, true);
	};
	if (left.constant && !bind(right, left, true)) {
		return false;
	}
	if (right.constant && !bind(left, right, false)) {
		return false;
	}
	return true;
}

bool NodeWriter::WriteBinaryArithmetic(const FunctionExpression &fn, Operand &left, Operand &right, Operand &out) {
	const auto &name = fn.FunctionName().GetIdentifierName();
	const bool with_constant = left.constant || right.constant;
	if (!BindArithmeticConstant(fn, left, right)) {
		return false;
	}
	if (name != "%" && left.kind == ComparableKind::Float && right.kind == ComparableKind::Float &&
		left.type.id() == LogicalTypeId::DOUBLE && right.type.id() == LogicalTypeId::DOUBLE) {
		// `+ - *` over DOUBLEs is IEEE on both sides; only an overflow differs (inf in DuckDB, 8115 on the server).
		// Where the operands' bounds rule it out -- TPC-H q17's `0.2 * avg(l_quantity)` --, it is sent.
		const double bound = name == "*" ? left.max_abs * right.max_abs : left.max_abs + right.max_abs;
		if (!(bound <= 1e300)) {
			return Veto("arithmetic over DOUBLE and DOUBLE with no bound on its magnitude");
		}
		out.sql = "(" + left.sql + " " + name + " " + right.sql + ")";
		out.type = LogicalType::DOUBLE;
		out.kind = ComparableKind::Float;
		out.max_abs = bound;
		out.approximate = left.approximate || right.approximate;
		out.division = left.division || right.division;
		return true;
	}
	// No arithmetic over doubles: an overflow is inf in DuckDB and error 8115
	// on the server, raised for every row WHERE passes (TOP's discards
	// included) -- near 1e154 for a product, 1.8e308 for a sum. FunctionFor
	// refuses + - * over a float for both paths (review of #396); a double
	// falls through to the exact-numeric check below and is vetoed.
	if (left.kind != ComparableKind::ExactNumeric || right.kind != ComparableKind::ExactNumeric ||
		!IsArithmeticType(left.type) || !IsArithmeticType(right.type)) {
		return Veto("arithmetic over " + left.type.ToString() + " and " + right.type.ToString());
	}
	// #515: two exact numerics of different types are typed as DuckDB types them (ExactArithmeticOf) -- but not a `%`
	// (the server's takes integers of one type here), nor a value cast back after the read, whose server type is not
	// its DuckDB one.
	if (left.type != right.type && (name == "%" || left.cast_result || right.cast_result)) {
		return Veto("arithmetic over " + left.type.ToString() + " and " + right.type.ToString());
	}
	std::string why;
	const bool modulo = name == "%";
	ExactArithmetic typed;
	if (!modulo && !ExactArithmeticOf(name, left.type, right.type, typed, why, left.own_digits, right.own_digits)) {
		return Veto(why);
	}
	// An integer SUM (HUGEINT to DuckDB, read as decimal(38,0) and cast back), or a column of one: DuckDB computes in
	// HUGEINT, whose range is not decimal(38,0)'s (review of #515).
	const auto read_as_other = [](const Operand &operand) {
		return operand.cast_result && operand.result_type.id() != LogicalTypeId::DECIMAL;
	};
	if (!modulo && (read_as_other(left) || read_as_other(right))) {
		return Veto("arithmetic over a value DuckDB holds as " +
					(read_as_other(left) ? left.result_type : right.result_type).ToString());
	}
	if ((typed.cast || typed.past_38) && (left.type_uncertain || right.type_uncertain)) {
		// What is sent is computed from DuckDB's types: one the writer only guesses (a CASE / COALESCE with a constant
		// over a value cast back after the read, which DuckDB may widen) would cap a product DuckDB does not cap, or
		// past 38 digits miss DuckDB's casts of a wider operand, and the server would overflow where DuckDB answers or
		// answer where DuckDB overflows (review of #515).
		return Veto("decimal arithmetic over a value whose DuckDB type is not known");
	}
	if (typed.past_38 && (left.cast_result || right.cast_result)) {
		return Veto("decimal arithmetic past 38 digits over a value read back in another type");
	}
	// What the server computes over: DuckDB's casts of the operands of `+ -` past 38 digits, a constant's own digits in
	// a product past them (ExactArithmeticOf).
	auto left_server = left.type;
	auto right_server = right.type;
	if (typed.left_operand.id() != LogicalTypeId::INVALID) {
		left.sql = ExpressionVocabulary::Cast(left.sql, DecimalDeclaration(typed.left_operand));
		left_server = typed.left_operand;
	}
	if (typed.right_operand.id() != LogicalTypeId::INVALID) {
		right.sql = ExpressionVocabulary::Cast(right.sql, DecimalDeclaration(typed.right_operand));
		right_server = typed.right_operand;
	}
	auto mapping =
		ExpressionVocabulary::FunctionFor(name, {left_server, right_server}, why, options_.division_by_zero_errors);
	if (!mapping) {
		return Veto(why);
	}
	out.sql = ExpressionVocabulary::ApplyFunction(*mapping, {left.sql, right.sql});
	out.kind = ComparableKind::ExactNumeric;
	// The constants are typed as DuckDB types them (BindArithmeticConstant): no uncertainty of their own.
	out.type_uncertain = left.type_uncertain || right.type_uncertain;
	if (modulo) {
		out.type = left.type;
		return true;
	}
	out.type = typed.type;
	if (typed.cast) {
		// A decimal product: the server's is one digit wider, DuckDB's capped at 18, or over a constant's own digits
		// of a smaller scale -- the same value in DuckDB's type, and the same overflow (8115 there; owner 2026-12-18:
		// the server may meet it on a row DuckDB never computes).
		out.sql = ExpressionVocabulary::Cast(out.sql, typed.declaration);
	}
	// MoveConstantsRule (integral types only; `%` not among its operators).
	out.moves_constant = with_constant && IntegerRank(out.type.id()) > 0;
	if (out.type.id() == LogicalTypeId::DECIMAL) {
		// Over operands cast back after the read (of one type here) the server's width grows from THEIR types: the
		// result is cast back too.
		out.result_type = out.type;
		out.cast_result = left.cast_result || right.cast_result;
	}
	return true;
}

//! The binary operators WriteArithmetic takes.
static bool IsBinaryArithmetic(const std::string &name) {
	return name == "+" || name == "-" || name == "*" || name == "%";
}

bool NodeWriter::WriteArithmetic(const FunctionExpression &fn, Operand &out) {
	const auto &name = fn.FunctionName().GetIdentifierName();
	const auto &args = fn.GetArguments();
	const bool binary = args.size() == 2 && IsBinaryArithmetic(name);
	const bool unary_minus = args.size() == 1 && name == "-";
	if (!binary && !unary_minus) {
		return Veto("function " + fn.ToString());
	}
	std::vector<Operand> operands(args.size());
	for (idx_t i = 0; i < args.size(); i++) {
		if (!WriteValue(args[i].GetExpression(), operands[i])) {
			return false;
		}
	}
	if (unary_minus) {
		return WriteNegation(fn, operands[0], out);
	}
	return WriteBinaryArithmetic(fn, operands[0], operands[1], out);
}

void NodeWriter::CastToComparisonType(const std::vector<Operand *> &operands) {
	std::vector<LogicalType> types;
	for (auto *operand : operands) {
		types.push_back(operand->type);
	}
	const auto declaration = ExactComparisonCast(types);
	if (declaration.empty()) {
		return;
	}
	for (auto *operand : operands) {
		// A value already of that type is cast by neither side (and a column stays sargable).
		if (operand->type.id() != LogicalTypeId::DECIMAL || DecimalDeclaration(operand->type) != declaration) {
			operand->sql = ExpressionVocabulary::Cast(operand->sql, declaration);
		}
	}
}

//! A DOUBLE value: a float column, an average, arithmetic over them.
static bool IsDouble(const Operand &operand) {
	return operand.kind == ComparableKind::Float && operand.type.id() == LogicalTypeId::DOUBLE;
}

bool NodeWriter::CheckStringConstantsBesideDouble(const std::vector<const Operand *> &operands,
												  const std::string &what) {
	bool any_double = false;
	bool any_string = false;
	for (auto *operand : operands) {
		any_double = any_double || IsDouble(*operand);
		any_string = any_string || (operand->constant && IsStringLiteral(*operand->constant));
	}
	if (any_double && any_string && !IsDouble(*operands[0])) {
		// DuckDB casts a string constant to the common type, DOUBLE once one is among them; the pairs bind it against
		// the first operand (IN's value, BETWEEN's input). Against an exact one it would be rounded to its scale
		// (`'2.554'` to 2.55 for a DECIMAL(10,2)); against the DOUBLE it is DuckDB's (`ratio IN ('1.5', '2')`, review
		// of #828).
		return Veto("a string constant beside a DOUBLE " + what);
	}
	return true;
}

bool NodeWriter::CastExactToDouble(const std::vector<Operand *> &operands, const std::string &what) {
	bool any_double = false;
	for (auto *operand : operands) {
		any_double = any_double || IsDouble(*operand);
	}
	if (!any_double) {
		return true;
	}
	for (auto *operand : operands) {
		if (operand->kind != ComparableKind::ExactNumeric) {
			continue;
		}
		const bool exact_in_double =
			!operand->cast_result &&
			((operand->type.id() == LogicalTypeId::DECIMAL && DecimalType::GetWidth(operand->type) <= 15) ||
			 (IntegerRank(operand->type.id()) > 0 && IntegerRank(operand->type.id()) <= 3));
		if (!exact_in_double) {
			return Veto("a comparison of " + operand->type.ToString() + " and DOUBLE " + what);
		}
		operand->sql = ExpressionVocabulary::Cast(operand->sql, "float");
		operand->type = LogicalType::DOUBLE;
		operand->kind = ComparableKind::Float;
		operand->column = nullptr;
	}
	return true;
}

bool NodeWriter::BindPair(Operand &left, Operand &right, const std::string &what, bool casts_by_caller) {
	if (left.constant && right.constant) {
		return Veto("a comparison of two constants " + what);
	}
	if (left.constant) {
		return BindConstant(right, left);
	}
	if (right.constant) {
		return BindConstant(left, right);
	}
	// #515: exact numerics of two types (an integer and a decimal, decimals of two scales) compare exactly on both
	// sides, where DuckDB's common type holds both; past 38 digits DuckDB casts both to DECIMAL(38, max(s)), and the
	// server compares so only if the caller casts them (CastToComparisonType).
	if (left.kind == ComparableKind::ExactNumeric && right.kind == ComparableKind::ExactNumeric &&
		left.type != right.type && IsArithmeticType(left.type) && IsArithmeticType(right.type) &&
		!left.type_uncertain && !right.type_uncertain) {
		if (!casts_by_caller && !ExactComparisonCast({left.type, right.type}).empty()) {
			return Veto("a comparison of " + left.type.ToString() + " and " + right.type.ToString() +
						" past 38 digits " + what);
		}
		return true;
	}
	// An exact numeric against a DOUBLE (TPC-H q17 / q22: a decimal column against an average): in DOUBLE, as DuckDB
	// compares (CastExactToDouble).
	if ((left.kind == ComparableKind::ExactNumeric && IsDouble(right)) ||
		(right.kind == ComparableKind::ExactNumeric && IsDouble(left))) {
		return CastExactToDouble({&left, &right}, what);
	}
	// Value against value: one type, or DuckDB and the server promote
	// differently; two strings only as columns of one collation -- two
	// collations meeting in a comparison are the server's error 468.
	if (left.kind == ComparableKind::None || left.kind != right.kind || left.type.id() == LogicalTypeId::INVALID ||
		left.type != right.type) {
		return Veto("a comparison of " + left.type.ToString() + " and " + right.type.ToString() + " " + what);
	}
	if (left.kind == ComparableKind::String &&
		(!left.column || !right.column || left.column->collation_name != right.column->collation_name)) {
		return Veto("a comparison of strings that are not columns of one collation " + what);
	}
	return true;
}

//! Spec 094 P4: `ST_GeometryType(…)`, which goes only as WriteGeometryTypeTest's equality with type names.
static bool IsGeometryTypeCall(const ParsedExpression &expr) {
	return expr.GetExpressionClass() == ExpressionClass::FUNCTION &&
		   StringUtil::CIEquals(expr.Cast<FunctionExpression>().FunctionName().GetIdentifierName(), "st_geometrytype");
}

bool NodeWriter::WriteComparison(const ComparisonExpression &cmp, std::string &sql) {
	std::string op;
	if (!ExpressionVocabulary::ComparisonOperator(cmp.GetExpressionType(), op)) {
		return Veto("comparison " + cmp.ToString());
	}
	const bool equality = cmp.GetExpressionType() == ExpressionType::COMPARE_EQUAL ||
						  cmp.GetExpressionType() == ExpressionType::COMPARE_NOTEQUAL;
	if (equality && (IsGeometryTypeCall(cmp.Left()) || IsGeometryTypeCall(cmp.Right()))) {
		const bool left = IsGeometryTypeCall(cmp.Left());
		return WriteGeometryTypeTest((left ? cmp.Left() : cmp.Right()).Cast<FunctionExpression>(),
									 {left ? &cmp.Right() : &cmp.Left()},
									 cmp.GetExpressionType() == ExpressionType::COMPARE_NOTEQUAL, sql);
	}
	// #515: a year against a constant, as a range on the column (an index on it is sought).
	for (int side = 0; side < 2; side++) {
		const auto &call = side == 0 ? cmp.Left() : cmp.Right();
		const auto &other = side == 0 ? cmp.Right() : cmp.Left();
		const auto comparison = side == 0 ? cmp.GetExpressionType() : FlipComparisonExpression(cmp.GetExpressionType());
		const ParsedExpression *arg = nullptr;
		int64_t constant;
		std::vector<YearSpan> spans;
		if (YearCallArgument(call, arg) && IntegerLiteralOf(other, constant) &&
			YearSpansOf(comparison, constant, spans)) {
			bool written;
			if (!WriteYearSpans(*arg, spans, sql, written)) {
				return false;
			}
			if (written) {
				return true;
			}
			break;
		}
	}
	Operand left;
	Operand right;
	if (!WriteValue(cmp.Left(), left) || !WriteValue(cmp.Right(), right)) {
		return false;
	}
	if ((left.moves_constant && right.constant) || (right.moves_constant && left.constant)) {
		// DuckDB moves the constant across (`t - 5 > 3` is `t > 8` there) and
		// never computes what the server would, and could overflow on.
		return Veto("arithmetic with a constant compared with a constant " + cmp.ToString());
	}
	if (!BindPair(left, right, cmp.ToString(), true)) {
		return false;
	}
	CastToComparisonType({&left, &right});
	sql = ExpressionVocabulary::Comparison(op, left.sql, right.sql);
	return true;
}

bool NodeWriter::WriteIn(const OperatorExpression &op, std::string &sql) {
	auto &children = op.GetChildren();
	if (children.size() >= 2 && IsGeometryTypeCall(*children[0])) {
		std::vector<const ParsedExpression *> names;
		for (idx_t i = 1; i < children.size(); i++) {
			names.push_back(children[i].get());
		}
		return WriteGeometryTypeTest(children[0]->Cast<FunctionExpression>(), names,
									 op.GetExpressionType() == ExpressionType::COMPARE_NOT_IN, sql);
	}
	if (children.size() < 2 || !ExpressionVocabulary::InListFits(children.size() - 1)) {
		return Veto("an IN list of " + std::to_string(children.size() - 1) + " items");
	}
	// #515: a year in a list of integers, as ranges on the column (NOT IN as the years around them).
	const ParsedExpression *year_arg = nullptr;
	if (YearCallArgument(*children[0], year_arg)) {
		std::vector<int64_t> years;
		for (idx_t i = 1; i < children.size(); i++) {
			int64_t year;
			if (!IntegerLiteralOf(*children[i], year)) {
				break;
			}
			years.push_back(year);
		}
		std::vector<YearSpan> spans;
		if (years.size() == children.size() - 1 &&
			YearSpansIn(years, op.GetExpressionType() == ExpressionType::COMPARE_NOT_IN, spans)) {
			bool written;
			if (!WriteYearSpans(*year_arg, spans, sql, written)) {
				return false;
			}
			if (written) {
				return true;
			}
		}
	}
	Operand operand;
	if (!WriteValue(*children[0], operand)) {
		return false;
	}
	if (operand.constant) {
		return Veto("IN over a constant");
	}
	std::vector<Operand> bound(children.size() - 1);
	std::vector<bool> is_null(children.size() - 1, false);
	for (idx_t i = 1; i < children.size(); i++) {
		if (!WriteValue(*children[i], bound[i - 1])) {
			return false;
		}
	}
	std::vector<const Operand *> written{&operand};
	for (auto &item : bound) {
		written.push_back(&item);
	}
	if (!CheckStringConstantsBesideDouble(written, op.ToString())) {
		return false;
	}
	for (idx_t i = 1; i < children.size(); i++) {
		auto &item = bound[i - 1];
		// A NULL in the list is three-valued on both sides alike.
		if (item.constant && item.constant->GetExpressionClass() == ExpressionClass::CONSTANT &&
			item.constant->Cast<ConstantExpression>().GetLiteral().IsNull()) {
			is_null[i - 1] = true;
			continue;
		}
		Operand peer = operand;
		if (!BindPair(peer, item, op.ToString(), true)) {
			return false;
		}
	}
	// DuckDB casts the operand and the items to one common type, not pairwise (review of #515); past 38 digits the
	// server is given those casts.
	std::vector<Operand *> compared{&operand};
	for (idx_t i = 0; i < bound.size(); i++) {
		if (!is_null[i]) {
			compared.push_back(&bound[i]);
		}
	}
	// A DOUBLE among them makes DuckDB's common type DOUBLE: every exact one cast to it (the pairs above met the
	// operand one at a time).
	if (!CastExactToDouble(compared, op.ToString())) {
		return false;
	}
	CastToComparisonType(compared);
	std::vector<std::string> items;
	for (idx_t i = 0; i < bound.size(); i++) {
		items.push_back(is_null[i] ? std::string("NULL") : bound[i].sql);
	}
	sql = ExpressionVocabulary::In(operand.sql, items, op.GetExpressionType() == ExpressionType::COMPARE_NOT_IN);
	return true;
}

bool NodeWriter::WriteBetween(const BetweenExpression &between, std::string &sql) {
	// #515: a year between two integers, as a range on the column.
	const ParsedExpression *year_arg = nullptr;
	int64_t low;
	int64_t high;
	std::vector<YearSpan> spans;
	if (YearCallArgument(between.Input(), year_arg) && IntegerLiteralOf(between.LowerBound(), low) &&
		IntegerLiteralOf(between.UpperBound(), high) && YearSpansBetween(low, true, high, true, spans)) {
		bool written;
		if (!WriteYearSpans(*year_arg, spans, sql, written)) {
			return false;
		}
		if (written) {
			return true;
		}
	}
	Operand input;
	if (!WriteValue(between.Input(), input)) {
		return false;
	}
	if (input.constant) {
		return Veto("BETWEEN over a constant");
	}
	Operand lower;
	Operand upper;
	if (!WriteValue(between.LowerBound(), lower) || !WriteValue(between.UpperBound(), upper)) {
		return false;
	}
	if (input.moves_constant && (lower.constant || upper.constant)) {
		// BETWEEN is two comparisons to DuckDB, each moved as above.
		return Veto("arithmetic with a constant in BETWEEN " + between.ToString());
	}
	if (!CheckStringConstantsBesideDouble({&input, &lower, &upper}, between.ToString())) {
		return false;
	}
	Operand peer = input;
	if (!BindPair(peer, lower, between.ToString(), true) || !BindPair(peer, upper, between.ToString(), true)) {
		return false;
	}
	// DuckDB casts the three to one common type, not pairwise (review of #515); past 38 digits the server is given
	// those casts.
	if (!CastExactToDouble({&input, &lower, &upper}, between.ToString())) {
		return false;
	}
	CastToComparisonType({&input, &lower, &upper});
	sql = ExpressionVocabulary::Between(input.sql, lower.sql, upper.sql, true, true);
	return true;
}

bool NodeWriter::WriteLike(const FunctionExpression &fn, std::string &sql) {
	const auto &name = fn.FunctionName().GetIdentifierName();
	const auto &args = fn.GetArguments();
	if (args.size() != 2) {
		return Veto("LIKE " + fn.ToString());
	}
	Operand value;
	if (!WriteValue(args[0].GetExpression(), value)) {
		return false;
	}
	if (value.constant || value.kind != ComparableKind::String) {
		return Veto("LIKE over " + value.type.ToString());
	}
	const auto &pattern = args[1].GetExpression();
	if (pattern.GetExpressionClass() != ExpressionClass::CONSTANT ||
		pattern.Cast<ConstantExpression>().GetLiteral().kind != LiteralKind::STRING) {
		return Veto("LIKE with a pattern that is not a string constant");
	}
	// The pattern is compared with the value, so it is declared from its
	// column (a varchar keeps a seekable prefix); `[` taken literally.
	const std::string text = ExpressionVocabulary::LikePattern(pattern.Cast<ConstantExpression>().GetLiteral().text);
	if (text.size() > 4000) {
		// A LIKE pattern is limited to 8000 bytes on the server.
		return Veto("a LIKE pattern past 4000 characters");
	}
	const std::string like = ExpressionVocabulary::Like(value.sql, Parameter(value.column, Value(text)),
														value.column && value.column->IsBlankPadded());
	sql = name == "!~~" ? ExpressionVocabulary::Not(like) : like;
	return true;
}

bool NodeWriter::WritePredicate(const ParsedExpression &expr, std::string &sql) {
	++predicate_depth_;
	const bool ok = WritePredicateImpl(expr, sql);
	--predicate_depth_;
	return ok;
}

bool NodeWriter::WriteConjunction(const ParsedExpression &expr, std::string &sql) {
	auto &conj = expr.Cast<ConjunctionExpression>();
	const bool is_and = expr.GetExpressionType() == ExpressionType::CONJUNCTION_AND;
	if (!is_and && expr.GetExpressionType() != ExpressionType::CONJUNCTION_OR) {
		return Veto("conjunction " + expr.ToString());
	}
	// All or nothing: RemoteExecute cannot leave a conjunct to DuckDB, so a
	// refused child vetoes the node (the scan path would push the AND's
	// supported part and keep the rest in its client-side net).
	std::vector<std::string> parts;
	for (auto &child : conj.GetChildren()) {
		std::string part;
		if (!WritePredicate(*child, part)) {
			return false;
		}
		parts.push_back(part);
	}
	if (parts.empty()) {
		return Veto("an empty conjunction");
	}
	sql = ExpressionVocabulary::Conjunction(parts, is_and);
	return true;
}

// LIKE / NOT LIKE (the parser's `~~` / `!~~`). ILIKE (`~~*`), GLOB
// (`~~~`) and LIKE … ESCAPE are not: the server has no case folding of
// DuckDB's (#392) nor GLOB's syntax.
bool NodeWriter::WriteFunctionPredicate(const FunctionExpression &fn, std::string &sql) {
	const auto &name = fn.FunctionName().GetIdentifierName();
	if (name == "~~" || name == "!~~") {
		return WriteLike(fn, sql);
	}
	if (IsSpatialPredicateName(StringUtil::Lower(name))) {
		return WriteSpatialPredicate(fn, sql);
	}
	if (StringUtil::Lower(name) == "st_isempty") {
		// Spec 094 P4: a bit, as a condition `(… = 1)`.
		Operand value;
		if (!WriteSpatialFunction(fn, value)) {
			return false;
		}
		SqlOperand operand;
		operand.sql = value.sql;
		operand.type = LogicalType::BOOLEAN;
		sql = ExpressionVocabulary::AsCondition(operand);
		return true;
	}
	return Veto("predicate " + fn.ToString());
}

bool NodeWriter::WriteNot(const OperatorExpression &op, std::string &sql) {
	std::string inner;
	if (!WritePredicate(*op.GetChildren()[0], inner)) {
		return false;
	}
	// Three-valued NOT is the same on both sides: NOT UNKNOWN is UNKNOWN.
	sql = ExpressionVocabulary::Not(inner);
	return true;
}

//! A datetime2(7)'s read value (Operand::stored_sql) itself, not a value computed over it.
static bool IsTimestampNsRead(const Operand &operand) {
	return !operand.stored_sql.empty() && operand.sql == MSSQLColumnInfo::TimestampNsReadValue(operand.stored_sql);
}

bool NodeWriter::WriteIsNull(const OperatorExpression &op, std::string &sql) {
	Operand value;
	if (!WriteValue(*op.GetChildren()[0], value)) {
		return false;
	}
	if (value.constant) {
		return Veto("IS NULL of a constant");
	}
	const bool not_null = op.GetExpressionType() == ExpressionType::OPERATOR_IS_NOT_NULL;
	if (IsTimestampNsRead(value)) {
		// #806: NULL here past 1677-2262 -- the column's tests, sargable, rather than its read value's; TRUE or
		// FALSE, as IS NULL is, so under a NOT too.
		sql = not_null ? MSSQLColumnInfo::TimestampNsReadTest(value.stored_sql)
					   : MSSQLColumnInfo::TimestampNsNullTest(value.stored_sql);
		return true;
	}
	// A geometry's IS NULL is the server's (owner, 2026-11-20): true NULLs only, a curve read as
	// GEOMETRY being NULL here (spec 093 T5).
	sql = ExpressionVocabulary::IsNull(value.sql, not_null);
	return true;
}

// An operator as a condition: IN / NOT IN, NOT, IS [NOT] NULL.
bool NodeWriter::WriteOperatorPredicate(const OperatorExpression &op, std::string &sql) {
	const auto type = op.GetExpressionType();
	const bool unary = op.GetChildren().size() == 1;
	if (type == ExpressionType::COMPARE_IN || type == ExpressionType::COMPARE_NOT_IN) {
		return WriteIn(op, sql);
	}
	if (type == ExpressionType::OPERATOR_NOT && unary) {
		return WriteNot(op, sql);
	}
	if ((type == ExpressionType::OPERATOR_IS_NULL || type == ExpressionType::OPERATOR_IS_NOT_NULL) && unary) {
		return WriteIsNull(op, sql);
	}
	return Veto("operator " + op.ToString());
}

// A bit column as a condition: `WHERE flag` is `([flag] = 1)` in T-SQL
// (a bare bit is error 4145).
bool NodeWriter::WriteBitCondition(const ParsedExpression &expr, std::string &sql) {
	Operand value;
	if (!WriteValue(expr, value)) {
		return false;
	}
	if (value.kind != ComparableKind::Boolean) {
		return Veto("predicate " + expr.ToString());
	}
	SqlOperand operand;
	operand.sql = value.sql;
	operand.type = LogicalType::BOOLEAN;
	sql = ExpressionVocabulary::AsCondition(operand);
	return true;
}

bool NodeWriter::WritePredicateImpl(const ParsedExpression &expr, std::string &sql) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::CONJUNCTION:
		return WriteConjunction(expr, sql);
	case ExpressionClass::COMPARISON:
		return WriteComparison(expr.Cast<ComparisonExpression>(), sql);
	case ExpressionClass::SUBQUERY:
		return WriteSubqueryCondition(expr.Cast<SubqueryExpression>(), sql);
	case ExpressionClass::BETWEEN:
		return WriteBetween(expr.Cast<BetweenExpression>(), sql);
	case ExpressionClass::FUNCTION:
		return WriteFunctionPredicate(expr.Cast<FunctionExpression>(), sql);
	case ExpressionClass::OPERATOR:
		return WriteOperatorPredicate(expr.Cast<OperatorExpression>(), sql);
	case ExpressionClass::COLUMN_REF:
		return WriteBitCondition(expr, sql);
	default:
		return Veto("predicate " + expr.ToString());
	}
}

}  // namespace node_writer
}  // namespace mssql
}  // namespace duckdb
