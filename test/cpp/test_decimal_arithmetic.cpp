//===----------------------------------------------------------------------===//
// #515: `+ - *` and comparisons over exact numerics of different types (pushdown/mssql_decimal_arithmetic). The
// types ExactArithmeticOf gives are checked against DuckDB itself -- typeof() of the same operation in an in-memory
// database -- over a grid of integer and decimal types; the server's rules against its measured result types; the
// server's side (one digit wider for `*`, a CAST; DuckDB's casts past 38 digits, a constant's own digits) and the
// refusals by name.
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <cassert>
#include <iostream>
#include <string>
#include <vector>

#include "duckdb.hpp"
#include "pushdown/mssql_decimal_arithmetic.hpp"

using namespace duckdb;
using namespace duckdb::mssql;

#define ASSERT_TRUE(cond)                                                                    \
	do {                                                                                     \
		if (!(cond)) {                                                                       \
			std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << std::endl; \
			std::cerr << "  Condition was false: " #cond << std::endl;                       \
			assert(false);                                                                   \
		}                                                                                    \
	} while (0)

#define ASSERT_EQ(a, b)                                                                          \
	do {                                                                                         \
		if (!((a) == (b))) {                                                                     \
			std::cerr << "ASSERTION FAILED at " << __FILE__ << ":" << __LINE__ << std::endl;     \
			std::cerr << "  " #a " = " << (a) << std::endl << "  " #b " = " << (b) << std::endl; \
			assert(false);                                                                       \
		}                                                                                        \
	} while (0)

namespace {

std::vector<LogicalType> Grid() {
	return {LogicalType::UTINYINT,		  LogicalType::SMALLINT,		LogicalType::INTEGER,
			LogicalType::BIGINT,		  LogicalType::DECIMAL(1, 0),	LogicalType::DECIMAL(3, 2),
			LogicalType::DECIMAL(5, 2),	  LogicalType::DECIMAL(9, 4),	LogicalType::DECIMAL(10, 2),
			LogicalType::DECIMAL(15, 2),  LogicalType::DECIMAL(16, 2),	LogicalType::DECIMAL(18, 0),
			LogicalType::DECIMAL(18, 4),  LogicalType::DECIMAL(18, 17), LogicalType::DECIMAL(19, 2),
			LogicalType::DECIMAL(20, 10), LogicalType::DECIMAL(30, 5),	LogicalType::DECIMAL(37, 2),
			LogicalType::DECIMAL(38, 2),  LogicalType::DECIMAL(38, 10)};
}

//! DuckDB's own type of `l <op> r`, or "" where DuckDB refuses to bind it.
std::string DuckDBType(Connection &con, const LogicalType &l, const std::string &op, const LogicalType &r) {
	// The result column's type (typeof is core_functions', which this binary does not load).
	auto result = con.Query("SELECT NULL::" + l.ToString() + " " + op + " NULL::" + r.ToString());
	if (result->HasError()) {
		return "";
	}
	return result->GetTypes()[0].ToString();
}

void TestAgainstDuckDB() {
	DuckDB db(nullptr);
	Connection con(db);
	int agreed = 0;
	int refused = 0;
	for (auto &l : Grid()) {
		for (auto &r : Grid()) {
			for (const std::string op : {"+", "-", "*"}) {
				ExactArithmetic typed;
				std::string why;
				if (!ExactArithmeticOf(op, l, r, typed, why)) {
					ASSERT_TRUE(!why.empty());
					refused++;
					continue;
				}
				const auto duck = DuckDBType(con, l, op, r);
				if (duck != typed.type.ToString()) {
					std::cerr << l.ToString() << " " << op << " " << r.ToString() << ": DuckDB " << duck << ", ours "
							  << typed.type.ToString() << std::endl;
				}
				ASSERT_EQ(typed.type.ToString(), duck);
				// What is sent keeps DuckDB's scale on the server (the casted operands, as the writer sends them).
				const auto &server_left = typed.left_operand.id() == LogicalTypeId::INVALID ? l : typed.left_operand;
				const auto &server_right = typed.right_operand.id() == LogicalTypeId::INVALID ? r : typed.right_operand;
				ASSERT_TRUE(ServerKeepsScale(op, server_left, server_right) ||
							(l.id() != LogicalTypeId::DECIMAL && r.id() != LogicalTypeId::DECIMAL));
				agreed++;
			}
		}
	}
	ASSERT_TRUE(agreed > 1000);
	ASSERT_TRUE(refused > 0);
	std::cout << "  PASS: TestAgainstDuckDB (" << agreed << " agreed, " << refused << " refused)" << std::endl;
}

//! The server's result type of decimal(p1, s1) <op> decimal(p2, s2), measured on SQL Server 2025 (SQL_VARIANT_PROPERTY
//! of the expression; a sample of a grid of 26244 pairs per operator, every one of which the rules in the header
//! give).
struct Measured {
	int p1, s1, p2, s2;
	char op;
	int p, s;
};

void TestServerRulesAgainstMeasured() {
	const Measured measured[] = {
		{19, 1, 18, 4, '*', 38, 5},	   {28, 0, 28, 4, '*', 38, 4},	  {28, 1, 20, 4, '*', 38, 5},
		{18, 2, 24, 0, '*', 38, 2},	   {16, 0, 30, 0, '*', 38, 0},	  {2, 2, 37, 2, '*', 38, 4},
		{36, 0, 38, 6, '*', 38, 6},	   {28, 0, 30, 3, '*', 38, 3},	  {36, 7, 1, 0, '*', 38, 7},
		{5, 3, 32, 18, '*', 38, 21},   {10, 3, 37, 2, '*', 38, 5},	  {19, 1, 28, 0, '*', 38, 1},
		{30, 4, 34, 18, '*', 38, 6},   {19, 18, 32, 3, '*', 38, 7},	  {28, 7, 37, 28, '*', 38, 7},
		{24, 7, 30, 10, '*', 38, 6},   {30, 6, 38, 10, '*', 38, 6},	  {32, 18, 19, 3, '*', 38, 7},
		{34, 28, 30, 12, '*', 38, 13}, {15, 0, 34, 12, '*', 38, 6},	  {34, 7, 15, 6, '*', 38, 6},
		{30, 6, 20, 12, '*', 38, 6},   {10, 7, 36, 28, '*', 38, 26},  {28, 12, 30, 12, '*', 38, 6},
		{16, 3, 10, 6, '*', 27, 9},	   {11, 0, 16, 7, '*', 28, 7},	  {10, 0, 5, 4, '*', 16, 4},
		{10, 7, 18, 18, '*', 29, 25},  {38, 12, 24, 12, '+', 38, 12}, {20, 1, 38, 18, '+', 38, 18},
		{34, 3, 11, 7, '+', 38, 7},	   {37, 6, 18, 1, '+', 38, 6},	  {37, 4, 20, 4, '+', 38, 4},
		{16, 6, 38, 12, '+', 38, 12},  {16, 10, 28, 1, '+', 38, 10},  {32, 0, 37, 2, '+', 38, 2},
		{2, 2, 37, 18, '+', 38, 18},   {19, 0, 38, 12, '+', 38, 12},  {2, 2, 37, 7, '+', 38, 7},
		{24, 6, 32, 0, '+', 38, 6},	   {37, 1, 30, 18, '+', 38, 2},	  {19, 10, 36, 1, '+', 38, 3},
		{37, 18, 34, 2, '+', 38, 6},   {15, 1, 37, 28, '+', 38, 24},  {34, 3, 24, 10, '+', 38, 7},
		{34, 6, 32, 28, '+', 38, 10},  {38, 38, 38, 4, '+', 38, 4},	  {38, 28, 19, 6, '+', 38, 25},
		{32, 6, 34, 18, '+', 38, 12},  {38, 0, 30, 4, '+', 38, 0},	  {20, 18, 37, 12, '+', 38, 13},
		{38, 6, 36, 3, '+', 38, 5},	   {30, 4, 10, 1, '+', 31, 4},	  {24, 0, 2, 2, '+', 27, 2},
		{10, 1, 24, 3, '+', 25, 3},	   {30, 6, 34, 6, '+', 35, 6},
	};
	int kept = 0;
	int reduced = 0;
	for (const auto &m : measured) {
		const std::string op(1, m.op);
		const auto left = LogicalType::DECIMAL(static_cast<uint8_t>(m.p1), static_cast<uint8_t>(m.s1));
		const auto right = LogicalType::DECIMAL(static_cast<uint8_t>(m.p2), static_cast<uint8_t>(m.s2));
		const int unreduced = m.op == '*' ? m.s1 + m.s2 : std::max(m.s1, m.s2);
		const bool keeps = m.s == unreduced;
		if (ServerKeepsScale(op, left, right) != keeps) {
			std::cerr << left.ToString() << " " << op << " " << right.ToString() << ": measured scale " << m.s
					  << std::endl;
		}
		ASSERT_EQ(ServerKeepsScale(op, left, right), keeps);
		(keeps ? kept : reduced)++;
	}
	ASSERT_TRUE(kept > 20 && reduced > 20);
	std::cout << "  PASS: TestServerRulesAgainstMeasured (" << kept << " kept, " << reduced << " reduced)" << std::endl;
}

void TestServerSide() {
	ExactArithmetic typed;
	std::string why;
	// TPC-H q01: l_extendedprice * (1 - l_discount) -- DuckDB caps the product at DECIMAL(18,4); the server's is
	// decimal(32,4): cast to DuckDB's.
	ASSERT_TRUE(ExactArithmeticOf("-", LogicalType::INTEGER, LogicalType::DECIMAL(15, 2), typed, why));
	ASSERT_EQ(typed.type.ToString(), std::string("DECIMAL(16,2)"));
	ASSERT_TRUE(!typed.cast && !typed.past_38);
	ASSERT_TRUE(ExactArithmeticOf("*", LogicalType::DECIMAL(15, 2), LogicalType::DECIMAL(16, 2), typed, why));
	ASSERT_EQ(typed.type.ToString(), std::string("DECIMAL(18,4)"));
	ASSERT_TRUE(typed.cast);
	ASSERT_EQ(typed.declaration, std::string("decimal(18,4)"));
	// q11: DECIMAL(15,2) * BIGINT is not capped (BIGINT is 19 digits).
	ASSERT_TRUE(ExactArithmeticOf("*", LogicalType::DECIMAL(15, 2), LogicalType::BIGINT, typed, why));
	ASSERT_EQ(typed.declaration, std::string("decimal(34,2)"));
	// Integers of two widths: the wider, no cast.
	ASSERT_TRUE(ExactArithmeticOf("*", LogicalType::UTINYINT, LogicalType::SMALLINT, typed, why));
	ASSERT_TRUE(typed.type == LogicalType::SMALLINT && !typed.cast);
	// A product past 38 digits of at most 6 digits of scale: DECIMAL(38, s) on both sides (q14's 100.00 * sum(…), q20's
	// 0.5 * sum(…)), nothing cast.
	ASSERT_TRUE(ExactArithmeticOf("*", LogicalType::DECIMAL(5, 2), LogicalType::DECIMAL(38, 4), typed, why));
	ASSERT_EQ(typed.type.ToString(), std::string("DECIMAL(38,6)"));
	ASSERT_TRUE(!typed.cast && typed.left_operand.id() == LogicalTypeId::INVALID &&
				typed.right_operand.id() == LogicalTypeId::INVALID);
	ASSERT_TRUE(typed.past_38);
	ASSERT_TRUE(ExactArithmeticOf("*", LogicalType::DECIMAL(19, 2), LogicalType::DECIMAL(19, 2), typed, why));
	ASSERT_EQ(typed.type.ToString(), std::string("DECIMAL(38,4)"));
	// Past 38 with more scale the server rounds it (decimal(38,7) for DuckDB's DECIMAL(38,8)): refused...
	ASSERT_TRUE(!ExactArithmeticOf("*", LogicalType::DECIMAL(19, 4), LogicalType::DECIMAL(19, 4), typed, why));
	// ... unless a constant's own digits keep it: q11's sum(…) * 0.0001000000, DECIMAL(11,10) to DuckDB, computed over
	// decimal(4,4) and cast to DuckDB's DECIMAL(38,12).
	ASSERT_TRUE(ExactArithmeticOf("*", LogicalType::DECIMAL(38, 2), LogicalType::DECIMAL(11, 10), typed, why,
								  LogicalType(), LogicalType::DECIMAL(4, 4)));
	ASSERT_EQ(typed.type.ToString(), std::string("DECIMAL(38,12)"));
	ASSERT_TRUE(typed.cast && typed.declaration == "decimal(38,12)");
	ASSERT_TRUE(typed.left_operand.id() == LogicalTypeId::INVALID && typed.right_operand == LogicalType::DECIMAL(4, 4));
	ASSERT_TRUE(!ExactArithmeticOf("*", LogicalType::DECIMAL(38, 2), LogicalType::DECIMAL(11, 10), typed, why,
								   LogicalType(), LogicalType::DECIMAL(11, 10)));
	// `+ -` past 38 digits: DuckDB's DECIMAL(38, max(s)). Nothing to cast while scale and integral part fit 38 (the
	// server keeps the scale)...
	ASSERT_TRUE(ExactArithmeticOf("+", LogicalType::DECIMAL(38, 2), LogicalType::INTEGER, typed, why));
	ASSERT_EQ(typed.type.ToString(), std::string("DECIMAL(38,2)"));
	ASSERT_TRUE(typed.left_operand.id() == LogicalTypeId::INVALID);
	ASSERT_TRUE(ExactArithmeticOf("+", LogicalType::DECIMAL(37, 2), LogicalType::DECIMAL(36, 2), typed, why));
	ASSERT_EQ(typed.type.ToString(), std::string("DECIMAL(38,2)"));
	// ... past that both operands cast to it, as DuckDB casts them.
	ASSERT_TRUE(ExactArithmeticOf("-", LogicalType::DECIMAL(38, 0), LogicalType::DECIMAL(10, 6), typed, why));
	ASSERT_EQ(typed.type.ToString(), std::string("DECIMAL(38,6)"));
	ASSERT_TRUE(typed.left_operand == typed.type && typed.right_operand == typed.type);
	ASSERT_TRUE(ServerKeepsScale("-", typed.left_operand, typed.right_operand));
	ASSERT_TRUE(ExactArithmeticOf("+", LogicalType::BIGINT, LogicalType::DECIMAL(38, 30), typed, why));
	ASSERT_EQ(typed.type.ToString(), std::string("DECIMAL(38,30)"));
	ASSERT_TRUE(typed.left_operand == typed.type);
	// Not exact numerics.
	ASSERT_TRUE(!ExactArithmeticOf("+", LogicalType::DOUBLE, LogicalType::INTEGER, typed, why));
	ASSERT_TRUE(!ExactArithmeticOf("+", LogicalType::HUGEINT, LogicalType::INTEGER, typed, why));
	ASSERT_TRUE(!ExactArithmeticOf("/", LogicalType::INTEGER, LogicalType::INTEGER, typed, why));
	std::cout << "  PASS: TestServerSide" << std::endl;
}

void TestNarrowestDecimal() {
	LogicalType out;
	ASSERT_TRUE(NarrowestDecimalOf(Value::DECIMAL(1000000, 11, 10), out));
	ASSERT_EQ(out.ToString(), std::string("DECIMAL(4,4)"));
	ASSERT_TRUE(NarrowestDecimalOf(Value::DECIMAL(10000, 5, 2), out));
	ASSERT_EQ(out.ToString(), std::string("DECIMAL(3,0)"));
	ASSERT_TRUE(NarrowestDecimalOf(Value::DECIMAL(-1250, 6, 2), out));
	ASSERT_EQ(out.ToString(), std::string("DECIMAL(3,1)"));
	ASSERT_TRUE(NarrowestDecimalOf(Value::DECIMAL(0, 4, 3), out));
	ASSERT_EQ(out.ToString(), std::string("DECIMAL(1,0)"));
	ASSERT_TRUE(NarrowestDecimalOf(Value::DECIMAL(hugeint_t(5), 38, 30), out));
	ASSERT_EQ(out.ToString(), std::string("DECIMAL(30,30)"));
	ASSERT_TRUE(NarrowestDecimalOf(Value::INTEGER(-7), out));
	ASSERT_EQ(out.ToString(), std::string("DECIMAL(1,0)"));
	ASSERT_TRUE(NarrowestDecimalOf(Value::BIGINT(1000000), out));
	ASSERT_EQ(out.ToString(), std::string("DECIMAL(7,0)"));
	ASSERT_TRUE(!NarrowestDecimalOf(Value::DOUBLE(0.5), out));
	ASSERT_TRUE(!NarrowestDecimalOf(Value(LogicalType::DECIMAL(5, 2)), out));
	std::cout << "  PASS: TestNarrowestDecimal" << std::endl;
}

void TestComparisons() {
	// Within 38 digits both sides compare exactly: nothing to cast.
	ASSERT_EQ(ExactComparisonCast({LogicalType::DECIMAL(15, 2), LogicalType::DECIMAL(16, 4)}), std::string());
	ASSERT_EQ(ExactComparisonCast({LogicalType::DECIMAL(38, 10), LogicalType::BIGINT}), std::string());
	// Past them DuckDB compares in DECIMAL(38, max(s)), each value cast to it (q11's sum(…) against sum(…) * 0.0001).
	ASSERT_EQ(ExactComparisonCast({LogicalType::DECIMAL(38, 2), LogicalType::DECIMAL(38, 12)}),
			  std::string("decimal(38,12)"));
	ASSERT_EQ(ExactComparisonCast({LogicalType::DECIMAL(38, 10), LogicalType::DECIMAL(38, 0)}),
			  std::string("decimal(38,10)"));
	// An IN list / BETWEEN: one common type over every value, not pairwise -- INTEGER with DECIMAL(28,28) and with
	// DECIMAL(38,0) each fit, the three together need 28 + 38 digits.
	ASSERT_EQ(ExactComparisonCast({LogicalType::INTEGER, LogicalType::DECIMAL(28, 28)}), std::string());
	ASSERT_EQ(ExactComparisonCast({LogicalType::INTEGER, LogicalType::DECIMAL(38, 0)}), std::string());
	ASSERT_EQ(ExactComparisonCast({LogicalType::INTEGER, LogicalType::DECIMAL(28, 28), LogicalType::DECIMAL(38, 0)}),
			  std::string("decimal(38,28)"));
	// One type, or not all exact numerics: nothing to cast.
	ASSERT_EQ(ExactComparisonCast({LogicalType::DECIMAL(38, 10), LogicalType::DECIMAL(38, 10)}), std::string());
	ASSERT_EQ(ExactComparisonCast({LogicalType::DOUBLE, LogicalType::DECIMAL(38, 0)}), std::string());
	std::cout << "  PASS: TestComparisons" << std::endl;
}

}  // namespace

int main() {
	std::cout << "test_decimal_arithmetic" << std::endl;
	TestAgainstDuckDB();
	TestServerRulesAgainstMeasured();
	TestServerSide();
	TestNarrowestDecimal();
	TestComparisons();
	std::cout << "All decimal arithmetic tests passed" << std::endl;
	return 0;
}
