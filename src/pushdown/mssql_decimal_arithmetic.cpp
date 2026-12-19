#include "pushdown/mssql_decimal_arithmetic.hpp"

#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/types/hugeint.hpp"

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

namespace {

//! The server's rules (measured, see the header): whether `*` / `+ -` over (w1, s1) and (w2, s2) keeps its scale.
bool KeepsScale(bool product, int64_t w1, int64_t s1, int64_t w2, int64_t s2) {
	if (product) {
		// decimal(w1 + w2 + 1, s1 + s2); past 38 an integral part below 32 leaves 38 - integral < s1 + s2 digits of
		// scale, one of 32 or more min(s1 + s2, 6) -- and past 38 with s1 + s2 <= 6 the integral part is 33 or more.
		return w1 + w2 + 1 <= MAX_DIGITS || s1 + s2 <= 6;
	}
	// decimal(max(s) + max(w - s) + 1, max(s)); past 38 the scale is min(max(s), 38 - max(w - s)).
	return std::max(s1, s2) + std::max(w1 - s1, w2 - s2) <= MAX_DIGITS;
}

}  // namespace

bool ServerKeepsScale(const std::string &op, const LogicalType &left, const LogicalType &right) {
	int64_t w1, s1, w2, s2;
	if (!WidthAndScale(left, w1, s1) || !WidthAndScale(right, w2, s2)) {
		return false;
	}
	return KeepsScale(op == "*", w1, s1, w2, s2);
}

bool NarrowestDecimalOf(const Value &value, LogicalType &out) {
	if (value.IsNull()) {
		return false;
	}
	hugeint_t units;
	int64_t scale = 0;
	switch (value.type().id()) {
	case LogicalTypeId::DECIMAL:
		scale = DecimalType::GetScale(value.type());
		switch (value.type().InternalType()) {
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
		break;
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
		units = hugeint_t(value.GetValue<int64_t>());
		break;
	default:
		return false;
	}
	if (units < hugeint_t(0)) {
		units = -units;
	}
	while (scale > 0 && units % hugeint_t(10) == hugeint_t(0)) {
		units /= hugeint_t(10);
		scale--;
	}
	int64_t digits = 1;
	for (hugeint_t rest = units; rest >= hugeint_t(10); rest /= hugeint_t(10)) {
		digits++;
	}
	out = LogicalType::DECIMAL(static_cast<uint8_t>(std::max(digits, scale)), static_cast<uint8_t>(scale));
	return true;
}

bool ExactArithmeticOf(const std::string &op, const LogicalType &left, const LogicalType &right, ExactArithmetic &out,
					   std::string &why, const LogicalType &left_digits, const LogicalType &right_digits) {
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
		int64_t width = w1 + w2;
		if (width > INT64_DIGITS && std::max(w1, w2) <= INT64_DIGITS && scale < INT64_DIGITS) {
			width = INT64_DIGITS;
		}
		out.type = LogicalType::DECIMAL(static_cast<uint8_t>(std::min(width, MAX_DIGITS)), static_cast<uint8_t>(scale));
		out.declaration = DecimalDeclaration(out.type);
		out.past_38 = w1 + w2 + 1 > MAX_DIGITS;
		if (KeepsScale(true, w1, s1, w2, s2)) {
			// Within 38 digits the server's is one digit wider (and DuckDB's maybe capped at 18): cast. Past them both
			// are DECIMAL(38, s).
			out.cast = w1 + w2 + 1 <= MAX_DIGITS;
			return true;
		}
		// A constant's own digits, where that is what keeps the scale; the product then cast to DuckDB's type (its
		// scale raised, exact; the same overflow).
		const bool narrow1 = left_digits.id() == LogicalTypeId::DECIMAL;
		const bool narrow2 = right_digits.id() == LogicalTypeId::DECIMAL;
		int64_t nw1 = w1, ns1 = s1, nw2 = w2, ns2 = s2;
		if (narrow1) {
			WidthAndScale(left_digits, nw1, ns1);
		}
		if (narrow2) {
			WidthAndScale(right_digits, nw2, ns2);
		}
		if ((narrow1 || narrow2) && KeepsScale(true, nw1, ns1, nw2, ns2)) {
			out.left_operand = narrow1 ? left_digits : LogicalType();
			out.right_operand = narrow2 ? right_digits : LogicalType();
			out.cast = true;
			return true;
		}
		why = "a product of " + left.ToString() + " and " + right.ToString() +
			  " past 38 digits with more than 6 digits of scale (the server rounds it)";
		return false;
	}
	const int64_t scale = std::max(s1, s2);
	const int64_t integral = std::max(w1 - s1, w2 - s2);
	if (scale + integral + 1 <= MAX_DIGITS) {
		out.type = LogicalType::DECIMAL(static_cast<uint8_t>(scale + integral + 1), static_cast<uint8_t>(scale));
		return true;
	}
	out.type = LogicalType::DECIMAL(static_cast<uint8_t>(MAX_DIGITS), static_cast<uint8_t>(scale));
	out.past_38 = true;
	if (!KeepsScale(false, w1, s1, w2, s2)) {
		// DuckDB casts both operands to its DECIMAL(38, s); given them so, the server keeps the scale.
		out.left_operand = out.type;
		out.right_operand = out.type;
	}
	return true;
}

std::string ExactComparisonCast(const std::vector<LogicalType> &types) {
	int64_t max_scale = 0;
	int64_t max_integral = 0;
	bool differ = false;
	for (const auto &type : types) {
		int64_t width, scale;
		if (!WidthAndScale(type, width, scale)) {
			return std::string();
		}
		differ = differ || type != types[0];
		max_scale = std::max(max_scale, scale);
		max_integral = std::max(max_integral, width - scale);
	}
	if (!differ || max_scale + max_integral <= MAX_DIGITS) {
		return std::string();
	}
	return DecimalDeclaration(LogicalType::DECIMAL(static_cast<uint8_t>(MAX_DIGITS), static_cast<uint8_t>(max_scale)));
}

}  // namespace mssql
}  // namespace duckdb
