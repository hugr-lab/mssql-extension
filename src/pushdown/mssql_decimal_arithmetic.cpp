#include "pushdown/mssql_decimal_arithmetic.hpp"

#include <algorithm>

namespace duckdb {
namespace mssql {

namespace {

constexpr int64_t MAX_DIGITS = 38;
//! DuckDB's int64 decimals: a product of two factors that fit them is capped here (DecimalMultiplyResultType).
constexpr int64_t INT64_DIGITS = 18;

//! The integers the server has (tinyint is DuckDB's UTINYINT), narrowest first; 0 for anything else.
int IntegerWidthRank(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::UTINYINT:
		return 1;
	case LogicalTypeId::SMALLINT:
		return 2;
	case LogicalTypeId::INTEGER:
		return 3;
	case LogicalTypeId::BIGINT:
		return 4;
	default:
		return 0;
	}
}

//! An exact numeric's DuckDB width and scale (LogicalType::GetDecimalProperties: an integer is DECIMAL(3 / 5 / 10 /
//! 19, 0)).
bool WidthAndScale(const LogicalType &type, int64_t &width, int64_t &scale) {
	if (type.id() != LogicalTypeId::DECIMAL && IntegerWidthRank(type.id()) == 0) {
		return false;
	}
	uint8_t w;
	uint8_t s;
	if (!type.GetDecimalProperties(w, s)) {
		return false;
	}
	width = w;
	scale = s;
	return true;
}

}  // namespace

std::string DecimalDeclaration(const LogicalType &type) {
	return "decimal(" + std::to_string(DecimalType::GetWidth(type)) + "," +
		   std::to_string(DecimalType::GetScale(type)) + ")";
}

bool ExactArithmeticOf(const std::string &op, const LogicalType &left, const LogicalType &right, ExactArithmetic &out,
					   std::string &why) {
	out = ExactArithmetic();
	int64_t w1, s1, w2, s2;
	if ((op != "+" && op != "-" && op != "*") || !WidthAndScale(left, w1, s1) || !WidthAndScale(right, w2, s2)) {
		why = op + " over " + left.ToString() + " and " + right.ToString();
		return false;
	}
	const int rank1 = IntegerWidthRank(left.id());
	const int rank2 = IntegerWidthRank(right.id());
	if (rank1 > 0 && rank2 > 0) {
		// Integers: the wider on both sides, and an overflow there on both.
		out.type = rank1 >= rank2 ? left : right;
		return true;
	}
	if (op == "*") {
		const int64_t scale = s1 + s2;
		if (scale > MAX_DIGITS) {
			why = "a product of " + left.ToString() + " and " + right.ToString() + " past 38 digits of scale";
			return false;
		}
		if (w1 + w2 + 1 > MAX_DIGITS) {
			why = "a product of " + left.ToString() + " and " + right.ToString() +
				  " past 38 digits (the server rounds its scale)";
			return false;
		}
		int64_t width = w1 + w2;
		if (width > INT64_DIGITS && std::max(w1, w2) <= INT64_DIGITS && scale < INT64_DIGITS) {
			width = INT64_DIGITS;
		}
		out.type = LogicalType::DECIMAL(static_cast<uint8_t>(width), static_cast<uint8_t>(scale));
		out.cast = true;
		out.declaration = DecimalDeclaration(out.type);
		return true;
	}
	const int64_t scale = std::max(s1, s2);
	const int64_t width = std::max(scale + std::max(w1 - s1, w2 - s2), std::max(w1, w2)) + 1;
	if (width > MAX_DIGITS) {
		why = op + " of " + left.ToString() + " and " + right.ToString() +
			  " past 38 digits (the server rounds its scale)";
		return false;
	}
	out.type = LogicalType::DECIMAL(static_cast<uint8_t>(width), static_cast<uint8_t>(scale));
	return true;
}

bool ExactComparisonOf(const LogicalType &left, const LogicalType &right, std::string &why) {
	int64_t w1, s1, w2, s2;
	if (!WidthAndScale(left, w1, s1) || !WidthAndScale(right, w2, s2)) {
		why = "a comparison of " + left.ToString() + " and " + right.ToString();
		return false;
	}
	if (std::max(s1, s2) + std::max(w1 - s1, w2 - s2) > MAX_DIGITS) {
		why = "a comparison of " + left.ToString() + " and " + right.ToString() +
			  " (DuckDB's common type passes 38 digits)";
		return false;
	}
	return true;
}

bool ExactComparisonOf(const std::vector<LogicalType> &types, std::string &why) {
	int64_t max_scale = 0;
	int64_t max_integral = 0;
	bool differ = false;
	for (const auto &type : types) {
		int64_t width, scale;
		if (!WidthAndScale(type, width, scale)) {
			return true;
		}
		differ = differ || type != types[0];
		max_scale = std::max(max_scale, scale);
		max_integral = std::max(max_integral, width - scale);
	}
	if (differ && max_scale + max_integral > MAX_DIGITS) {
		why = "values of " + std::to_string(types.size()) +
			  " exact types compared (DuckDB's common type passes 38 digits)";
		return false;
	}
	return true;
}

}  // namespace mssql
}  // namespace duckdb
