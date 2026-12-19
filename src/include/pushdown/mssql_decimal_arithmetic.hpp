//===----------------------------------------------------------------------===//
// #515: `+ - *` and comparisons over exact numerics of different types -- an integer beside a decimal, decimals of
// different widths and scales, integers of different widths -- as DuckDB types them, and what the server needs to
// compute the same value in the same type.
//
// DuckDB (function/scalar/operator/arithmetic.cpp, LogicalType::GetDecimalProperties): an integer is DECIMAL(3 / 5 /
// 10 / 19, 0) beside a decimal (UTINYINT 3, SMALLINT 5, INTEGER 10, BIGINT 19); `+` / `-` give DECIMAL(max(s) +
// max(w - s) + 1, max(s)), `*` DECIMAL(w1 + w2, s1 + s2) -- capped at DECIMAL(18, s1 + s2), with an overflow check,
// when both factors fit 18 digits, w1 + w2 passes 18 and s1 + s2 does not; integers of two widths the wider. Past 38
// digits DuckDB keeps the scale and caps the width at 38, with an overflow check: `+` / `-` cast both operands to
// that DECIMAL(38, max(s)) first (an operand it does not hold overflows), `*` checks the product.
//
// SQL Server (measured on 2025 over 26244 pairs of decimal(p, s) for each of `+` and `*`, every one as below): `*` is
// decimal(p1 + p2 + 1, s1 + s2); `+` / `-` decimal(max(s) + max(p - s) + 1, max(s)). Past 38 digits it REDUCES the
// scale, rounding: `*` to min(s, 38 - integral) while the integral part (p - s) is below 32, else to min(s, 6); `+` /
// `-` to min(s, 38 - max(p - s)). So:
// - a product within 38 digits is sent as `CAST(a * b AS decimal(w, s))`, DuckDB's type (the server's is one digit
//   wider): the same value and the same overflow (8115 there; the server may compute a row DuckDB never would --
//   accepted, owner 2026-12-18);
// - a product past 38 digits keeps its scale on the server when s1 + s2 is at most 6 -- the same DECIMAL(38, s); a
//   decimal constant with trailing zeros is cast to its own digits for that (`0.0001000000`, DECIMAL(11,10) to DuckDB,
//   as decimal(4,4)), the product then cast to DuckDB's type; otherwise not pushed;
// - `+` / `-` past 38 digits are sent with DuckDB's casts of both operands, on which the server keeps the scale;
// - a comparison whose common type passes 38 digits too: DuckDB compares in DECIMAL(38, max(s)), each value cast to
//   it, and so is the server given it.
// Shared by the remote-pushdown writer and the catalog scan's filters (ServerKeepsScale).
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"

#include <string>
#include <vector>

namespace duckdb {
namespace mssql {

//! `left <op> right` (op `+`, `-`, `*`) over exact numerics (UTINYINT, SMALLINT, INTEGER, BIGINT, DECIMAL).
struct ExactArithmetic {
	//! DuckDB's type of the result.
	LogicalType type;
	//! The server computes it in another type: `CAST(… AS declaration)` makes it DuckDB's.
	bool cast = false;
	std::string declaration;
	//! The type each operand is cast to before the server computes (INVALID: as it is) -- DuckDB's result type for
	//! `+ -` past 38 digits, as DuckDB casts them; a constant's own digits in a product past 38.
	LogicalType left_operand;
	LogicalType right_operand;
	//! The server's precision passes 38 digits: what is sent follows from the operands' exact DuckDB types (a type the
	//! writer only guesses, or reads back in another, is not enough).
	bool past_38 = false;
};

//! DuckDB's type of `left <op> right` and what the server needs to compute it; false, with `why`, where the two
//! cannot agree (a product past 38 digits of more than 6 digits of scale, DuckDB's scale past 38) or an operand is not
//! an exact numeric. `left_digits` / `right_digits`: a constant operand's own digits (NarrowestDecimalOf), tried in a
//! product past 38 digits; INVALID for any other operand.
bool ExactArithmeticOf(const std::string &op, const LogicalType &left, const LogicalType &right, ExactArithmetic &out,
					   std::string &why, const LogicalType &left_digits = LogicalType(),
					   const LogicalType &right_digits = LogicalType());

//! Whether the server computes `left <op> right` (`+ - *` over exact numerics, as they are) at the scale DuckDB does:
//! within 38 digits always, past them a product of at most 6 digits of scale and a sum whose scale and integral part
//! fit 38 digits.
bool ServerKeepsScale(const std::string &op, const LogicalType &left, const LogicalType &right);

//! The narrowest DECIMAL holding an exact numeric constant (`0.0001000000` decimal(4,4), `100.00` decimal(3,0), `-7`
//! decimal(1,0)); false for any other value, or NULL.
bool NarrowestDecimalOf(const Value &value, LogicalType &out);

//! Exact numerics of different types compared (two, or an IN list's / a BETWEEN's every value): DuckDB's common type
//! is DECIMAL(max(s) + max(w - s), max(s)) and both sides compare exactly while it holds 38 digits -- "". Past them
//! DuckDB compares in DECIMAL(38, max(s)), each value cast to it (one it does not hold overflows): its declaration,
//! `decimal(38,s)`, for the server's casts. "" too where the values are of one type or not all exact numerics.
std::string ExactComparisonCast(const std::vector<LogicalType> &types);

//! `decimal(w,s)`.
std::string DecimalDeclaration(const LogicalType &type);

}  // namespace mssql
}  // namespace duckdb
