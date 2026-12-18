//===----------------------------------------------------------------------===//
// #515: `+ - *` and comparisons over exact numerics of different types -- an integer beside a decimal, decimals of
// different widths and scales, integers of different widths -- as DuckDB types them, and what the server needs to
// compute the same value in the same type.
//
// DuckDB (function/scalar/operator/arithmetic.cpp, LogicalType::GetDecimalProperties): an integer is DECIMAL(3 / 5 /
// 10 / 19, 0) beside a decimal (UTINYINT 3, SMALLINT 5, INTEGER 10, BIGINT 19); `+` / `-` give DECIMAL(max(s) +
// max(w - s) + 1, max(s)), `*` DECIMAL(w1 + w2, s1 + s2) -- capped at DECIMAL(18, s1 + s2), with an overflow check,
// when both factors fit 18 digits, w1 + w2 passes 18 and s1 + s2 does not; integers of two widths the wider.
// SQL Server: the same for `+` / `-` up to 38 digits; `*` is decimal(p1 + p2 + 1, s1 + s2), one digit wider -- so a
// product is sent as `CAST(a * b AS decimal(w, s))`, DuckDB's type: the same value, and the same overflow (8115 there,
// DuckDB's "Overflow in multiplication" here; the server may compute a row DuckDB never would -- accepted, owner
// 2026-12-18). Past 38 digits the server reduces the scale, rounding: not pushed. Shared by the remote-pushdown writer
// and the catalog scan's filters.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/types.hpp"

#include <string>
#include <vector>

namespace duckdb {
namespace mssql {

//! `left <op> right` (op `+`, `-`, `*`) over exact numerics (UTINYINT, SMALLINT, INTEGER, BIGINT, DECIMAL).
struct ExactArithmetic {
	//! DuckDB's type of the result.
	LogicalType type;
	//! The server computes it in another type: `CAST(… AS declaration)` makes it DuckDB's (a decimal product).
	bool cast = false;
	std::string declaration;
};

//! DuckDB's type of `left <op> right` and the server's need of a cast; false, with `why`, where the two cannot agree
//! (the server past 38 digits, DuckDB's scale past 38) or an operand is not an exact numeric.
bool ExactArithmeticOf(const std::string &op, const LogicalType &left, const LogicalType &right, ExactArithmetic &out,
					   std::string &why);

//! Two exact numerics of different types compared: exact on both sides where DuckDB's common type holds both (at most
//! 38 digits: max(s) + max(w - s)); past that DuckDB's cast of the wider one can overflow where the server compares
//! exactly. False, with `why`, otherwise.
bool ExactComparisonOf(const LogicalType &left, const LogicalType &right, std::string &why);

//! The same over every value of an IN list or a BETWEEN, which DuckDB casts to one common type: true where they are
//! of one type, or not all exact numerics (judged pair by pair elsewhere), or their common type holds 38 digits.
bool ExactComparisonOf(const std::vector<LogicalType> &types, std::string &why);

//! `decimal(w,s)`.
std::string DecimalDeclaration(const LogicalType &type);

}  // namespace mssql
}  // namespace duckdb
