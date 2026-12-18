//===----------------------------------------------------------------------===//
// #515: `+ - *` and comparisons over exact numerics of different types (pushdown/mssql_decimal_arithmetic). The
// types ExactArithmeticOf gives are checked against DuckDB itself -- typeof() of the same operation in an in-memory
// database -- over a grid of integer and decimal types; the server's side (one digit wider for `*`, a CAST) and the
// refusals past 38 digits by name.
//===----------------------------------------------------------------------===//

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
				agreed++;
			}
		}
	}
	ASSERT_TRUE(agreed > 800);
	ASSERT_TRUE(refused > 0);
	std::cout << "  PASS: TestAgainstDuckDB (" << agreed << " agreed, " << refused << " refused)" << std::endl;
}

void TestServerSide() {
	ExactArithmetic typed;
	std::string why;
	// TPC-H q01: l_extendedprice * (1 - l_discount) -- DuckDB caps the product at DECIMAL(18,4); the server's is
	// decimal(32,4): cast to DuckDB's.
	ASSERT_TRUE(ExactArithmeticOf("-", LogicalType::INTEGER, LogicalType::DECIMAL(15, 2), typed, why));
	ASSERT_EQ(typed.type.ToString(), std::string("DECIMAL(16,2)"));
	ASSERT_TRUE(!typed.cast);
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
	// Past the server's 38 digits (it rounds the scale): refused.
	ASSERT_TRUE(!ExactArithmeticOf("*", LogicalType::DECIMAL(19, 2), LogicalType::DECIMAL(19, 2), typed, why));
	ASSERT_TRUE(!ExactArithmeticOf("+", LogicalType::DECIMAL(38, 2), LogicalType::INTEGER, typed, why));
	ASSERT_TRUE(ExactArithmeticOf("+", LogicalType::DECIMAL(37, 2), LogicalType::DECIMAL(36, 2), typed, why));
	ASSERT_EQ(typed.type.ToString(), std::string("DECIMAL(38,2)"));
	// Not exact numerics.
	ASSERT_TRUE(!ExactArithmeticOf("+", LogicalType::DOUBLE, LogicalType::INTEGER, typed, why));
	ASSERT_TRUE(!ExactArithmeticOf("+", LogicalType::HUGEINT, LogicalType::INTEGER, typed, why));
	ASSERT_TRUE(!ExactArithmeticOf("/", LogicalType::INTEGER, LogicalType::INTEGER, typed, why));
	std::cout << "  PASS: TestServerSide" << std::endl;
}

void TestComparisons() {
	std::string why;
	ASSERT_TRUE(ExactComparisonOf(LogicalType::DECIMAL(15, 2), LogicalType::DECIMAL(16, 4), why));
	ASSERT_TRUE(ExactComparisonOf(LogicalType::DECIMAL(38, 10), LogicalType::BIGINT, why));
	// DuckDB's common type would need 48 digits: its cast of the wider one can overflow.
	ASSERT_TRUE(!ExactComparisonOf(LogicalType::DECIMAL(38, 10), LogicalType::DECIMAL(38, 0), why));
	ASSERT_TRUE(!ExactComparisonOf(LogicalType::DOUBLE, LogicalType::INTEGER, why));
	// An IN list / BETWEEN: DuckDB casts every value to one common type, so the pairs passing is not enough --
	// INTEGER with DECIMAL(28,28) and with DECIMAL(38,0) each fit, the three together need 28 + 38 digits.
	ASSERT_TRUE(ExactComparisonOf(LogicalType::INTEGER, LogicalType::DECIMAL(28, 28), why));
	ASSERT_TRUE(ExactComparisonOf(LogicalType::INTEGER, LogicalType::DECIMAL(38, 0), why));
	ASSERT_TRUE(
		!ExactComparisonOf({LogicalType::INTEGER, LogicalType::DECIMAL(28, 28), LogicalType::DECIMAL(38, 0)}, why));
	ASSERT_TRUE(ExactComparisonOf({LogicalType::INTEGER, LogicalType::DECIMAL(15, 2), LogicalType::BIGINT}, why));
	// One type, or not all exact numerics: nothing to judge here.
	ASSERT_TRUE(ExactComparisonOf({LogicalType::DECIMAL(38, 10), LogicalType::DECIMAL(38, 10)}, why));
	ASSERT_TRUE(ExactComparisonOf({LogicalType::DOUBLE, LogicalType::DECIMAL(38, 0)}, why));
	std::cout << "  PASS: TestComparisons" << std::endl;
}

}  // namespace

int main() {
	std::cout << "test_decimal_arithmetic" << std::endl;
	TestAgainstDuckDB();
	TestServerSide();
	TestComparisons();
	std::cout << "All decimal arithmetic tests passed" << std::endl;
	return 0;
}
