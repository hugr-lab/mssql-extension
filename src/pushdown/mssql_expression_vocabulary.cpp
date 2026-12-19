// pushdown/mssql_expression_vocabulary.cpp -- see the header. The rules here
// were the scan path's FilterEncoder's; each keeps the reason it was written
// with, since both the scan and the remote-pushdown writer now depend on it.

#include "pushdown/mssql_expression_vocabulary.hpp"
#include "pushdown/mssql_decimal_arithmetic.hpp"

#include "catalog/mssql_code_page.hpp"
#include "catalog/mssql_column_info.hpp"
#include "codec/literal_format.hpp"
#include "codec/string_codec.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "query/mssql_sql_params.hpp"
#include "table_scan/function_mapping.hpp"

#include <algorithm>
#include <cctype>

namespace duckdb {
namespace mssql {

namespace {

// A naive (timezone-less) date+time logical type. SQL Server stores all of
// these as DATETIME2; DuckDB models DATETIME2 as TIMESTAMP_NS and reaches a
// coarser-precision overload (e.g. year() takes TIMESTAMP) through an implicit
// cast that only changes sub-second precision. DATE, TIME and TIMESTAMP_TZ are
// deliberately NOT here: a cast to/from one of them CHANGES THE VALUE (drops the
// time, drops the date, shifts by an offset), so it is never a free view.
bool IsNaiveTimestampType(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_NS:
		return true;
	default:
		return false;
	}
}

// The unit of a naive timestamp, in steps per second.
int64_t NaiveTimestampSteps(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::TIMESTAMP_SEC:
		return 1;
	case LogicalTypeId::TIMESTAMP_MS:
		return 1000;
	case LogicalTypeId::TIMESTAMP:
		return 1000000;
	default:
		return 1000000000;
	}
}

// A date-part extraction function: its result is invariant to the sub-second
// precision an IsNaiveTimestampType->IsNaiveTimestampType cast to a finer unit
// changes, so stripping that cast over the column argument and letting SQL
// Server apply the extraction to the column's own DATETIME2 type is exact. Not a
// cast to a coarser unit: DuckDB 2.0 rounds it (half away from the epoch), so a
// datetime2(7) read as TIMESTAMP_NS is in the next minute, day or year for
// DuckDB in a unit's last half microsecond, where the server's part is the
// stored value's (#515). This is the ONLY place
// a temporal cast is stripped (spec 070 W1): in a comparison the same cast would
// change which rows match (dt::DATE truncates the time; dt::TIME drops the date),
// so a comparison operand keeps its cast and, being unencodable, falls to the
// client filter net — correct rather than fast.
bool IsDatePartName(const std::string &name) {
	// Exactly the date-part extractors that ARE in FunctionMapping — the cast
	// strip only runs after GetFunctionMapping succeeds, so listing a function
	// that does not map would read as if it pushes when it never reaches here.
	// Add a name here only when its mapping is added too (PR #269 review).
	return name == "year" || name == "month" || name == "day" || name == "hour" || name == "minute" || name == "second";
}

// T-SQL's modulo operator accepts only exact INTEGER operands. `[d] % 2` on a
// FLOAT column fails with "Operand data type float is invalid for modulo
// operator" (8117), and because an encoded predicate is ERASED from the DuckDB
// plan the whole query fails instead of falling to the client filter net.
//
// So the gate is a whitelist, not a float blacklist (job 1113). The first
// version excluded FLOAT/DOUBLE and let everything else through on the reasoning
// that "integer and decimal behave identically on both sides" — but the encoder
// sees only the DUCKDB type, and `money` / `smallmoney` reach it as
// DECIMAL(19,4) / DECIMAL(10,4) (mssql_column_info.cpp). T-SQL rejects `money`
// for `%` with the same 8117, so a DECIMAL allowance re-opens the bug for any
// money column, invisibly — the source type is not recoverable here.
//
// Cost of the whitelist: `decimal_col % 2` no longer pushes and runs in the
// client net. That is the project's usual trade — correct by construction over
// fast — and it is the only form available without threading the SQL Server type
// name into the encode context.
bool IsExactIntegerForModulo(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::UHUGEINT:
		return true;
	default:
		return false;
	}
}

// UTF-16 code units of a UTF-8 string: one per lead byte, two for a 4-byte
// sequence (a surrogate pair). This is nvarchar's unit.
size_t Utf16Units(const std::string &text) {
	size_t units = 0;
	for (unsigned char c : text) {
		if ((c & 0xC0) != 0x80) {
			units += (c >= 0xF0) ? 2 : 1;
		}
	}
	return units;
}

// Width rank of the integer family, so a parameter is never narrower than
// the column OR the constant: bit < tinyint < smallint < int < bigint <
// decimal(20,0) < decimal(38,0). -1 = not an integer type.
int IntegerRankOfColumn(const std::string &sql_type) {
	if (sql_type == "bit") {
		return 0;
	}
	if (sql_type == "tinyint") {
		return 1;
	}
	if (sql_type == "smallint") {
		return 2;
	}
	if (sql_type == "int") {
		return 3;
	}
	if (sql_type == "bigint") {
		return 4;
	}
	return -1;
}

int IntegerRankOfValue(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
		return 0;
	case LogicalTypeId::UTINYINT:
		return 1;
	case LogicalTypeId::TINYINT:  // signed: SQL Server's tinyint is not
	case LogicalTypeId::SMALLINT:
		return 2;
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::INTEGER:
		return 3;
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::BIGINT:
		return 4;
	case LogicalTypeId::UBIGINT:
		return 5;
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UHUGEINT:
		return 6;
	default:
		return -1;
	}
}

const char *IntegerNameOfRank(int rank) {
	static const char *names[] = {"bit", "tinyint", "smallint", "int", "bigint", "decimal(20,0)", "decimal(38,0)"};
	return names[rank];
}

// Fractional-second digits a DuckDB temporal constant carries.
int TemporalScaleOfValue(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::TIMESTAMP_SEC:
		return 0;
	case LogicalTypeId::TIMESTAMP_MS:
		return 3;
	case LogicalTypeId::TIMESTAMP_NS:
		return 7;
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_TZ:
		return 6;
	default:
		return -1;
	}
}

// The constant's own declaration (spec 075 W5's table), or empty for a type
// it refuses; the constant then stays a literal.
std::string DeclarationOfValueOrEmpty(const Value &value, const LogicalType &type) {
	try {
		return mssql::DeclarationForValue("p", type, value);
	} catch (const std::exception &) {
		return "";
	}
}

// --- DeclarationForColumn, by the column's type family -------------------------------------------
//
// A constant compared with a column is declared from the COLUMN's type, never narrower than the
// constant. Each family below takes the column's lowercased type name: false when the type is not
// the family's (the next is asked; the names are disjoint, so the order decides nothing), else true
// with `out` the declaration -- empty for a constant the family leaves a literal.

//! A column, its lowercased type name, and the constant compared with it.
struct ColumnConstant {
	const MSSQLColumnInfo &column;
	const std::string &t;
	const Value &value;
	const LogicalType &type;

	bool TypeIs(std::initializer_list<const char *> names) const {
		for (const char *name : names) {
			if (t == name) {
				return true;
			}
		}
		return false;
	}
	//! The constant's own declaration, for a constant of another kind than the column: DuckDB compared
	//! in the constant's type, so it is declared that way.
	std::string OfValue() const {
		return DeclarationOfValueOrEmpty(value, type);
	}
};

//! `name(k)`, at least 1, or `name(max)` for a MAX column or a length past the type's bound.
std::string SizedOrMax(const char *name, size_t k, bool is_max, size_t bound) {
	if (is_max || k > bound) {
		return std::string(name) + "(max)";
	}
	return std::string(name) + "(" + std::to_string(k == 0 ? 1 : k) + ")";
}

//! bit / tinyint / smallint / int / bigint: the wider of the column and the constant.
bool DeclareInteger(const ColumnConstant &c, std::string &out) {
	const int col_rank = IntegerRankOfColumn(c.t);
	if (col_rank < 0) {
		return false;
	}
	const int value_rank = IntegerRankOfValue(c.type);
	if (value_rank < 0) {
		// A DECIMAL or DOUBLE constant against an integer column: DuckDB
		// compared in the constant's type, so declare it that way.
		out = c.OfValue();
	} else if (value_rank == 6) {
		// HUGEINT / UHUGEINT: decimal(38,0) holds +/-(10^38 - 1) and the
		// constant may not fit. DeclarationForValue applies the shared range
		// check and names the parameter; the server's bare "Arithmetic
		// overflow" is what this replaces (review of #345).
		out = mssql::DeclarationForValue("p", c.type, c.value);
	} else {
		out = IntegerNameOfRank(col_rank > value_rank ? col_rank : value_rank);
	}
	return true;
}

//! decimal / numeric.
bool DeclareDecimal(const ColumnConstant &c, std::string &out) {
	if (!c.TypeIs({"decimal", "numeric"})) {
		return false;
	}
	if (c.type.id() != LogicalTypeId::DECIMAL) {
		out = c.OfValue();
		return true;
	}
	// Never narrower than either side in BOTH dimensions: the wider scale,
	// and enough precision for the wider INTEGER part on top of it. Taking
	// the two maxima independently lost integer digits -- decimal(10,8)
	// against a DECIMAL(11,1) constant gave decimal(11,8), three digits for
	// a constant that needs ten (review of #345).
	const int col_int = c.column.precision - c.column.scale;
	const int val_int = DecimalType::GetWidth(c.type) - DecimalType::GetScale(c.type);
	const int scale = c.column.scale > DecimalType::GetScale(c.type) ? c.column.scale : DecimalType::GetScale(c.type);
	int precision = (col_int > val_int ? col_int : val_int) + scale;
	if (precision > 38) {
		precision = 38;
	}
	out = "decimal(" + std::to_string(precision) + "," + std::to_string(scale) + ")";
	return true;
}

//! Whether a DECIMAL constant is a value of money (`small`: smallmoney): at most 4 decimals, and within its range --
//! the type is a count of 1/10000 in an int64 (an int32). DuckDB reads money as DECIMAL(19,4) and smallmoney as
//! DECIMAL(10,4), which hold more: `sm > 250000` compares in DECIMAL(10,4), and a smallmoney parameter could not hold
//! the constant (8114; review of #714).
bool IsMoneyValue(const Value &value, bool small) {
	const auto &type = value.type();
	if (type.id() != LogicalTypeId::DECIMAL) {
		return false;  // its own type decides (review of #714: the caller's guard reads the type passed beside it)
	}
	const uint8_t scale = DecimalType::GetScale(type);
	if (scale > 4) {
		return false;
	}
	hugeint_t units;
	switch (type.InternalType()) {
	case PhysicalType::INT16:
		units = hugeint_t(value.GetValueUnsafe<int16_t>());
		break;
	case PhysicalType::INT32:
		units = hugeint_t(value.GetValueUnsafe<int32_t>());
		break;
	case PhysicalType::INT64:
		units = hugeint_t(value.GetValueUnsafe<int64_t>());
		break;
	default:
		units = value.GetValueUnsafe<hugeint_t>();
		break;
	}
	for (uint8_t s = scale; s < 4; s++) {
		if (!Hugeint::TryMultiply(units, hugeint_t(10), units)) {
			return false;
		}
	}
	const hugeint_t low =
		small ? hugeint_t(NumericLimits<int32_t>::Minimum()) : hugeint_t(NumericLimits<int64_t>::Minimum());
	const hugeint_t high =
		small ? hugeint_t(NumericLimits<int32_t>::Maximum()) : hugeint_t(NumericLimits<int64_t>::Maximum());
	return units >= low && units <= high;
}

//! money / smallmoney, and the types declared from the constant alone: float / real (declaring a
//! DOUBLE constant as real would round it and turn a DuckDB "not equal" into an "equal") and
//! datetime / smalldatetime (as the literal form, a CAST to datetime2, always was).
bool DeclareMoneyOrByValue(const ColumnConstant &c, std::string &out) {
	if (c.TypeIs({"money", "smallmoney"})) {
		// The column's type, which keeps the comparison sargable, when it holds the constant; else the constant's own
		// decimal, the column then compared as a decimal on the server -- as DuckDB compares it.
		out = IsMoneyValue(c.value, c.t == "smallmoney") ? c.t : c.OfValue();
		return true;
	}
	if (c.TypeIs({"float", "real", "datetime", "smalldatetime"})) {
		out = c.OfValue();
		return true;
	}
	return false;
}

//! Can the constant go as a varchar parameter? A varchar VARIABLE takes the DATABASE's code page and
//! the comparison converts it to the COLUMN's, so only when both pages can hold every character of it.
bool BothPagesHold(const MSSQLColumnInfo &column, const std::string &text) {
	return mssql::CodePageCanEncode(column.code_page, text) &&
		   mssql::CodePageCanEncode(column.database_code_page, text);
}

//! text / ntext.
bool DeclareLegacyText(const ColumnConstant &c, std::string &out) {
	if (c.t == "ntext") {
		out = c.type.id() == LogicalTypeId::VARCHAR ? "nvarchar(max)" : c.OfValue();
		return true;
	}
	if (c.t != "text") {
		return false;
	}
	if (c.type.id() != LogicalTypeId::VARCHAR) {
		out = c.OfValue();
		return true;
	}
	// The same two-page rule as varchar below: a text column cannot carry a
	// UTF-8 collation, so a constant the database's page cannot hold went
	// as '?' in a varchar(max) parameter and `LIKE 'ы%'` matched '?…' rows.
	out = BothPagesHold(c.column, StringValue::Get(c.value)) ? "varchar(max)" : "nvarchar(max)";
	return true;
}

//! char / varchar / nchar / nvarchar / sysname.
bool DeclareString(const ColumnConstant &c, std::string &out) {
	if (!c.TypeIs({"char", "varchar", "nchar", "nvarchar", "sysname"})) {
		return false;
	}
	if (c.type.id() != LogicalTypeId::VARCHAR) {
		out = c.OfValue();
		return true;
	}
	const MSSQLColumnInfo &column = c.column;
	const std::string &text = StringValue::Get(c.value);
	const bool is_max = column.max_length < 0;
	// varchar keeps the column's kind -- that is what keeps an index on it
	// seekable: on a SQL_ collation an nvarchar parameter puts a
	// CONVERT_IMPLICIT on the column and the seek becomes a scan (#361).
	// A varchar VARIABLE takes the DATABASE's code page and the comparison
	// converts it to the COLUMN's, so a non-ASCII constant may go as
	// varchar only when both pages can hold every character of it;
	// otherwise nvarchar, as the N'...' literal always did -- which is how
	// `@p varchar(max) = N'ы...'` against a UTF-8 column on a 1252 database
	// stopped arriving as '?' (annotated_max_string.test, #321).
	if (column.is_unicode || !BothPagesHold(column, text)) {
		// max_length is bytes; nvarchar counts UTF-16 units.
		size_t k = is_max ? 0 : static_cast<size_t>(column.max_length) / (column.is_unicode ? 2 : 1);
		const size_t units = Utf16Units(text);
		out = SizedOrMax("nvarchar", units > k ? units : k, is_max, 4000);
		return true;
	}
	const size_t k = is_max ? 0 : static_cast<size_t>(column.max_length);
	out = SizedOrMax("varchar", text.size() > k ? text.size() : k, is_max, 8000);
	return true;
}

//! date, time / datetime2 / datetimeoffset (the wider scale of the column and the constant) and
//! uniqueidentifier.
bool DeclareTemporalOrGuid(const ColumnConstant &c, std::string &out) {
	if (c.t == "date") {
		out = c.type.id() == LogicalTypeId::DATE ? "date" : c.OfValue();
		return true;
	}
	if (c.t == "uniqueidentifier") {
		out = c.type.id() == LogicalTypeId::UUID ? "uniqueidentifier" : c.OfValue();
		return true;
	}
	if (!c.TypeIs({"time", "datetime2", "datetimeoffset"})) {
		return false;
	}
	const int value_scale = TemporalScaleOfValue(c.type);
	if (value_scale < 0) {
		out = c.OfValue();
		return true;
	}
	const int scale = c.column.scale > value_scale ? c.column.scale : value_scale;
	out = c.t + "(" + std::to_string(scale) + ")";
	return true;
}

//! binary / varbinary / image / timestamp / rowversion.
bool DeclareBinary(const ColumnConstant &c, std::string &out) {
	if (!c.TypeIs({"binary", "varbinary", "image", "timestamp", "rowversion"})) {
		return false;
	}
	if (c.type.id() != LogicalTypeId::BLOB) {
		out = c.OfValue();
		return true;
	}
	const bool is_max = c.t == "image" || c.column.max_length < 0;
	const size_t k = is_max ? 0 : static_cast<size_t>(c.column.max_length);
	const size_t bytes = StringValue::Get(c.value).size();
	out = SizedOrMax("varbinary", bytes > k ? bytes : k, is_max, 8000);
	return true;
}

bool DeclareNumeric(const ColumnConstant &c, std::string &out) {
	return DeclareInteger(c, out) || DeclareDecimal(c, out) || DeclareMoneyOrByValue(c, out);
}

bool DeclareTextOrBytes(const ColumnConstant &c, std::string &out) {
	return DeclareLegacyText(c, out) || DeclareString(c, out) || DeclareBinary(c, out);
}

}  // namespace

std::string ExpressionVocabulary::DeclarationForColumn(const MSSQLColumnInfo &column, const Value &value,
													   const LogicalType &type) {
	if (column.comparison_differs || column.IsSpatial()) {
		return "";
	}
	const std::string t = StringUtil::Lower(column.sql_type_name);
	const ColumnConstant constant{column, t, value, type};
	// A type of no family (xml, sql_variant, a CLR or alias type) has no declaration: the constant
	// stays a literal.
	std::string declaration;
	(void)(DeclareNumeric(constant, declaration) || DeclareTemporalOrGuid(constant, declaration) ||
		   DeclareTextOrBytes(constant, declaration));
	return declaration;
}

std::string ExpressionVocabulary::Constant(const Value &value, const LogicalType &type, SqlParamSet *params,
										   const MSSQLColumnInfo *peer) {
	std::string literal = ValueToSQLLiteral(value, type);
	if (!params || value.IsNull() || params->params.size() >= SqlParamSet::MAX_PARAMS) {
		return literal;
	}
	std::string declaration = peer ? DeclarationForColumn(*peer, value, type) : DeclarationOfValueOrEmpty(value, type);
	if (declaration.empty()) {
		return literal;
	}
	return "@" + params->Add(declaration, literal, value);
}

std::string ExpressionVocabulary::ValueToSQLLiteral(const Value &value, const LogicalType &type) {
	// All supported families route through the canonical codec dispatcher
	// (handles NULL + 9-arm family switch internally). Unsupported types
	// throw NotImplementedException; fall back to a string-escaped form so
	// filter pushdown still produces *something* valid for the SQL Server side
	// (filter is then compared as text rather than rejected outright).
	try {
		return codec::FormatSqlLiteral(value, type, codec::LiteralContext::Filter);
	} catch (const NotImplementedException &) {
		if (value.IsNull()) {
			return "NULL";
		}
		return "N'" + codec::string::EscapeSqlSingleQuotes(value.ToString()) + "'";
	}
}

std::string ExpressionVocabulary::EscapeLikePattern(const std::string &pattern) {
	std::string result;
	result.reserve(pattern.size() + 10);
	for (char c : pattern) {
		switch (c) {
		case '%':
			result += "[%]";
			break;
		case '_':
			result += "[_]";
			break;
		case '[':
			result += "[[]";
			break;
		default:
			result += c;
			break;
		}
	}
	return result;
}

bool ExpressionVocabulary::ComparisonOperator(ExpressionType type, std::string &out_operator) {
	switch (type) {
	case ExpressionType::COMPARE_EQUAL:
		out_operator = " = ";
		return true;
	case ExpressionType::COMPARE_NOTEQUAL:
		out_operator = " <> ";
		return true;
	case ExpressionType::COMPARE_LESSTHAN:
		out_operator = " < ";
		return true;
	case ExpressionType::COMPARE_GREATERTHAN:
		out_operator = " > ";
		return true;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		out_operator = " <= ";
		return true;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		out_operator = " >= ";
		return true;
	default:
		return false;
	}
}

bool ExpressionVocabulary::IsValue(const SqlOperand &operand) {
	return !operand.is_condition;
}

std::string ExpressionVocabulary::AsCondition(const SqlOperand &operand) {
	if (!operand.is_condition && !operand.sql.empty() && operand.type.id() == LogicalTypeId::BOOLEAN) {
		return "(" + operand.sql + " = 1)";
	}
	return operand.sql;
}

std::string ExpressionVocabulary::AsValue(const SqlOperand &operand) {
	if (!operand.is_condition) {
		return operand.sql;
	}
	return "CASE WHEN " + operand.sql + " THEN CAST(1 AS bit) WHEN " + Not(operand.sql) + " THEN CAST(0 AS bit) END";
}

std::string ExpressionVocabulary::Comparison(const std::string &op, const std::string &left, const std::string &right) {
	return "(" + left + op + right + ")";
}

std::string ExpressionVocabulary::Not(const std::string &condition) {
	return "(NOT " + condition + ")";
}

std::string ExpressionVocabulary::IsNull(const std::string &value, bool negated) {
	return "(" + value + (negated ? " IS NOT NULL)" : " IS NULL)");
}

bool ExpressionVocabulary::InListFits(size_t items) {
	return items <= MAX_IN_ITEMS;
}

std::string ExpressionVocabulary::In(const std::string &operand, const std::vector<std::string> &items, bool negated) {
	std::string sql = "(" + operand + (negated ? " NOT IN (" : " IN (");
	for (size_t i = 0; i < items.size(); i++) {
		if (i > 0) {
			sql += ", ";
		}
		sql += items[i];
	}
	return sql + "))";
}

std::string ExpressionVocabulary::Between(const std::string &input, const std::string &lower, const std::string &upper,
										  bool lower_inclusive, bool upper_inclusive) {
	// Both bounds inclusive is T-SQL's BETWEEN; otherwise explicit comparisons.
	if (lower_inclusive && upper_inclusive) {
		return "(" + input + " BETWEEN " + lower + " AND " + upper + ")";
	}
	const std::string lower_op = lower_inclusive ? " >= " : " > ";
	const std::string upper_op = upper_inclusive ? " <= " : " < ";
	return "((" + input + lower_op + lower + ") AND (" + input + upper_op + upper + "))";
}

std::string ExpressionVocabulary::Case(const std::vector<std::string> &whens, const std::vector<std::string> &thens,
									   const std::string &otherwise) {
	std::string sql = "CASE";
	for (size_t i = 0; i < whens.size(); i++) {
		sql += " WHEN " + whens[i] + " THEN " + thens[i];
	}
	return sql + " ELSE " + otherwise + " END";
}

std::string ExpressionVocabulary::Divide(const std::string &left, const std::string &right) {
	return "(CAST(" + left + " AS float) / NULLIF(CAST(" + right + " AS float), 0))";
}

std::string ExpressionVocabulary::Coalesce(const std::vector<std::string> &args) {
	std::string sql = "COALESCE(";
	for (size_t i = 0; i < args.size(); i++) {
		sql += (i ? ", " : "") + args[i];
	}
	return sql + ")";
}

std::string ExpressionVocabulary::NullIf(const std::string &left, const std::string &right) {
	return "NULLIF(" + left + ", " + right + ")";
}

std::string ExpressionVocabulary::Cast(const std::string &value, const std::string &type) {
	return "CAST(" + value + " AS " + type + ")";
}

std::string ExpressionVocabulary::Conjunction(const std::vector<std::string> &parts, bool is_and) {
	if (parts.size() == 1) {
		return parts[0];
	}
	std::string sql = "(";
	for (size_t i = 0; i < parts.size(); i++) {
		if (i > 0) {
			sql += is_and ? " AND " : " OR ";
		}
		sql += parts[i];
	}
	return sql + ")";
}

// VARCHAR to VARCHAR only. A real conversion (INTEGER to VARCHAR) has
// formatting semantics SQL Server need not reproduce, and stays unpushed. A
// temporal cast is never transparent: it is a free view only under a date-part
// extraction (IsNaiveTimestampCast), never in a comparison, where dt::DATE /
// dt::TIME / dt::TIMESTAMPTZ change which rows match.
bool ExpressionVocabulary::IsTransparentCast(const LogicalType &source, const LogicalType &target) {
	return target.id() == LogicalTypeId::VARCHAR && source.id() == LogicalTypeId::VARCHAR;
}

bool ExpressionVocabulary::IsDatePartFunction(const std::string &name) {
	return IsDatePartName(name);
}

bool ExpressionVocabulary::IsNaiveTimestampCast(const LogicalType &source, const LogicalType &target) {
	return IsNaiveTimestampType(target.id()) && IsNaiveTimestampType(source.id()) &&
		   NaiveTimestampSteps(source.id()) <= NaiveTimestampSteps(target.id());
}

namespace {

// --- FunctionFor's gates -----------------------------------------------------------------------
//
// Each answers whether the function is REFUSED for these arguments, with the reason in `why`. They
// are asked in FunctionFor's order, and the first to refuse words the answer.

//! Do the two arguments form a pair of DECIMALs?
bool BothDecimal(const std::vector<LogicalType> &arg_types) {
	return arg_types.size() == 2 && arg_types[0].id() == LogicalTypeId::DECIMAL &&
		   arg_types[1].id() == LogicalTypeId::DECIMAL;
}

//! Modulo: push only for exact integer operands. T-SQL's `%` rejects float,
//! real AND money (8117), and money is indistinguishable from decimal here.
bool ModuloRefused(const std::vector<LogicalType> &arg_types, bool division_by_zero_errors, std::string &why) {
	// `error_on_division_by_zero = false` makes DuckDB answer NULL for
	// `x % 0`; the server answers error 8134, and an encoded predicate is
	// erased from the DuckDB plan, so the statement fails where DuckDB
	// alone would simply not return the row. The gate lives here, not in
	// one walker, because a construct both paths take must answer the same
	// whichever takes it (roborev 1819 finding 3: the writer declined and
	// the scan path did not).
	if (!division_by_zero_errors) {
		why = "% with error_on_division_by_zero = false (DuckDB gives NULL, the server error 8134)";
		return true;
	}
	for (const auto &type : arg_types) {
		if (!IsExactIntegerForModulo(type.id())) {
			why = "% on " + type.ToString() + " not pushed (T-SQL modulo takes exact integers only)";
			return true;
		}
	}
	return false;
}

//! `+ - *` on an operand that is not a number, or on a float.
bool ArithmeticOperandRefused(const std::string &name, const std::vector<LogicalType> &arg_types, std::string &why) {
	for (const auto &type : arg_types) {
		// Numbers only: DuckDB's `date + 1` is a date, T-SQL's `+` refuses
		// a date and an int (206) -- the bound tree reaches the scan's
		// encoder with the DATE operand, the parsed one the writer with it.
		if (!type.IsNumeric()) {
			why = name + " on " + type.ToString() + " not pushed (T-SQL's operator is numeric)";
			return true;
		}
	}
	for (const auto &type : arg_types) {
		// SQL Server's float cannot represent Inf, so an overflow is an
		// error -- 8115 on the server, for every row WHERE passes, TOP's
		// discards included -- where DuckDB gives inf (spec 079 PR D full
		// review). A PRODUCT reaches it near 1e154; `+` and `-` need about
		// 1.8e308, a narrower window but the same divergence, and an
		// encoded predicate is erased from the DuckDB plan so the whole
		// query fails rather than falling back to the client-side net.
		// Hence all three, not the product alone (roborev 1819 finding 2).
		if (type.id() == LogicalTypeId::DOUBLE || type.id() == LogicalTypeId::FLOAT) {
			why = name + " on " + type.ToString() + " not pushed (overflows on the server where DuckDB says inf)";
			return true;
		}
		// An integer the server has no type of the same range for (DuckDB's widening casts reach the catalog scan's
		// filters with them, #515): HUGEINT as decimal(38,0) overflows at 10^38, not 1.7e38; USMALLINT as int never
		// below 0. tinyint is UTINYINT's range, smallint / int / bigint DuckDB's signed ones.
		switch (type.id()) {
		case LogicalTypeId::TINYINT:
		case LogicalTypeId::USMALLINT:
		case LogicalTypeId::UINTEGER:
		case LogicalTypeId::UBIGINT:
		case LogicalTypeId::HUGEINT:
		case LogicalTypeId::UHUGEINT:
			why = name + " on " + type.ToString() + " not pushed (the server computes it in another range)";
			return true;
		default:
			break;
		}
	}
	return false;
}

//! `+ - *` of two DECIMALs whose result DuckDB and the server do not hold alike.
bool DecimalArithmeticRefused(const std::string &name, const std::vector<LogicalType> &arg_types, std::string &why) {
	if (!BothDecimal(arg_types)) {
		return false;
	}
	// A product DuckDB caps at DECIMAL(18, s1 + s2) -- overflowing where the server's decimal(w1 + w2 + 1, …) holds
	// the value -- is sent cast to DuckDB's type by the caller (#515, mssql_decimal_arithmetic): the same overflow.
	// Past 38 digits the server reduces the result's SCALE, rounding the value, where DuckDB keeps it: decimal(19,4) *
	// decimal(19,4) is decimal(38,7) there, DECIMAL(38,8) here -- but not a product of at most 6 digits of scale, nor a
	// sum whose scale and integral part fit 38 digits (ServerKeepsScale, the rules measured over every pair). The
	// writer reaches here with the operands it casts (DuckDB's casts of `+ -`, a constant's own digits).
	if (!mssql::ServerKeepsScale(name, arg_types[0], arg_types[1])) {
		why = name + " of " + arg_types[0].ToString() + " and " + arg_types[1].ToString() +
			  " not pushed (past 38 digits the server rounds the scale)";
		return true;
	}
	return false;
}

//! A date part of a datetimeoffset is taken in the value's own offset by the
//! server and in the session TimeZone by DuckDB (measured: HOUR of 12:00
//! +05:00 is 12 there, 7 in UTC here), so a pushed `hour(dto) = 12` would
//! match other rows than DuckDB's (review of #387).
bool DatePartOfTimestampTzRefused(const std::string &name, const std::vector<LogicalType> &arg_types,
								  std::string &why) {
	if (!IsDatePartName(name)) {
		return false;
	}
	for (const auto &type : arg_types) {
		if (type.id() == LogicalTypeId::TIMESTAMP_TZ) {
			why = name + " of a TIMESTAMP WITH TIME ZONE not pushed";
			return true;
		}
	}
	return false;
}

}  // namespace

const FunctionMapping *ExpressionVocabulary::FunctionFor(const std::string &name,
														 const std::vector<LogicalType> &arg_types, std::string &why,
														 bool division_by_zero_errors) {
	const FunctionMapping *mapping = GetFunctionMapping(name);
	if (!mapping) {
		why = "function " + name + " not supported";
		return nullptr;
	}
	if (name == "%" && ModuloRefused(arg_types, division_by_zero_errors, why)) {
		return nullptr;
	}
	const bool arithmetic = name == "+" || name == "-" || name == "*";
	if (arithmetic &&
		(ArithmeticOperandRefused(name, arg_types, why) || DecimalArithmeticRefused(name, arg_types, why))) {
		return nullptr;
	}
	if (mapping->expected_args != static_cast<int>(arg_types.size())) {
		why = name + " expects " + std::to_string(mapping->expected_args) + " args, got " +
			  std::to_string(arg_types.size());
		return nullptr;
	}
	if (DatePartOfTimestampTzRefused(name, arg_types, why)) {
		return nullptr;
	}
	return mapping;
}

std::string ExpressionVocabulary::ApplyFunction(const FunctionMapping &mapping, const std::vector<std::string> &args) {
	std::string sql = mapping.sql_template;
	for (size_t i = 0; i < args.size(); i++) {
		std::string placeholder = "{" + std::to_string(i) + "}";
		size_t pos = 0;
		while ((pos = sql.find(placeholder, pos)) != std::string::npos) {
			sql.replace(pos, placeholder.length(), args[i]);
			pos += args[i].length();
		}
	}
	return sql;
}

bool ExpressionVocabulary::LikePatternText(const std::string &function_name, const std::string &needle,
										   std::string &out_pattern) {
	std::string lower_func = function_name;
	std::transform(lower_func.begin(), lower_func.end(), lower_func.begin(),
				   [](unsigned char c) { return std::tolower(c); });
	const std::string escaped = EscapeLikePattern(needle);
	if (lower_func == "prefix") {
		out_pattern = escaped + "%";
	} else if (lower_func == "suffix") {
		out_pattern = "%" + escaped;
	} else if (lower_func == "contains") {
		out_pattern = "%" + escaped + "%";
	} else {
		return false;
	}
	return true;
}

std::string ExpressionVocabulary::LikePattern(const std::string &duckdb_pattern) {
	std::string pattern;
	pattern.reserve(duckdb_pattern.size());
	for (char c : duckdb_pattern) {
		if (c == '[') {
			pattern += "[[]";
		} else {
			pattern += c;
		}
	}
	return pattern;
}

std::string ExpressionVocabulary::ArithmeticOperand(const std::string &sql, const LogicalType &type,
													const std::string &sql_type_name) {
	if (type.id() != LogicalTypeId::DECIMAL ||
		!(StringUtil::CIEquals(sql_type_name, "money") || StringUtil::CIEquals(sql_type_name, "smallmoney"))) {
		return sql;
	}
	return "CAST(" + sql + " AS DECIMAL(" + std::to_string(DecimalType::GetWidth(type)) + ", " +
		   std::to_string(DecimalType::GetScale(type)) + "))";
}

std::string ExpressionVocabulary::Like(const std::string &value, const std::string &pattern, bool blank_padded) {
	// A fixed-length column is matched as DuckDB reads it, its padding trimmed: the server matches the stored value,
	// so 'ab   ' failed LIKE '%b' and passed LIKE 'ab_%' where DuckDB's 'ab' does the opposite (#653). RTRIM takes off
	// the spaces the read trims (0x20 only, as it does). The column is then no longer sargable for a prefix.
	return "(" + (blank_padded ? "RTRIM(" + value + ")" : value) + " LIKE " + pattern + ")";
}

}  // namespace mssql
}  // namespace duckdb
