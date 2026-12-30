// test/cpp/test_identifier_utf8.cpp
//
// Spec 103 D8: mssql::QuoteIdentifier refuses a name that is not valid UTF-8, and quotes every other one as before.
// The header is self-contained: nothing is linked for it. (IsWellFormedUtf8 is held against simdutf, over every short
// string of the bytes that matter, by test_utf16_ill_formed.cpp.)
//
// Does NOT require a running SQL Server; run with `make test-cpp`.

#include <iostream>
#include <stdexcept>
#include <string>

#include "query/mssql_identifier.hpp"

using duckdb::mssql::QuoteIdentifier;

static int g_failures = 0;

static void Check(const std::string &what, const std::string &got, const std::string &expected) {
	if (got != expected) {
		++g_failures;
		std::cerr << "FAIL: " << what << ": got " << got << ", expected " << expected << "\n";
	}
}

static std::string Refusal(const std::string &name) {
	try {
		return "quoted: " + QuoteIdentifier(name);
	} catch (const std::invalid_argument &ex) {
		return ex.what();
	}
}

int main() {
	Check("a plain name", QuoteIdentifier("orders"), "[orders]");
	Check("a bracket", QuoteIdentifier("a]b"), "[a]]b]");
	Check("an empty name", QuoteIdentifier(""), "[]");
	Check("two, three and four bytes a character", QuoteIdentifier("\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80]"),
		  "[\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80]]]");
	Check("the edges of the ranges",
		  QuoteIdentifier("\xC2\x80\xDF\xBF\xE0\xA0\x80\xED\x9F\xBF\xEE\x80\x80\xF0\x90\x80\x80\xF4\x8F\xBF\xBF"),
		  "[\xC2\x80\xDF\xBF\xE0\xA0\x80\xED\x9F\xBF\xEE\x80\x80\xF0\x90\x80\x80\xF4\x8F\xBF\xBF]");

	const std::string says = "MSSQL: identifier is not valid UTF-8: ";
	Check("a sequence cut short by a bracket", Refusal("a\xE0]"), says + "\"a\\xE0]\"");
	Check("a sequence cut short by the end", Refusal("caf\xC3"), says + "\"caf\\xC3\"");
	Check("a lone continuation byte", Refusal("\x80"), says + "\"\\x80\"");
	Check("Latin-1", Refusal("caf\xE9 1"), says + "\"caf\\xE9 1\"");
	Check("an overlong bracket", Refusal("\xC1\x9D"), says + "\"\\xC1\\x9D\"");
	Check("an overlong form of three bytes", Refusal("\xE0\x81\x9D"), says + "\"\\xE0\\x81\\x9D\"");
	Check("a surrogate", Refusal("\xED\xA0\x80"), says + "\"\\xED\\xA0\\x80\"");
	Check("past U+10FFFF", Refusal("\xF4\x90\x80\x80"), says + "\"\\xF4\\x90\\x80\\x80\"");

	std::cout << (g_failures ? "FAILED\n" : "All tests passed\n");
	return g_failures ? 1 : 0;
}
