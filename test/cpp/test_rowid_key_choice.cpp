// test/cpp/test_rowid_key_choice.cpp
//
// Unit tests for ChooseRowIdKey (spec 077 W1): which index becomes a table's
// rowid, and why each one that does not was rejected.
//
// No SQL Server, no linking, no DuckDB submodule: the header is self-contained,
// so -I src/include is the whole build recipe. The rule is pure over the
// candidate list, which is the point — the tie-break is asserted here so it
// cannot drift, and every rejection reason is pinned by text, because the W5b
// refusal quotes them to the user.
//
// Run:
//   make test-rowid-key-choice

#include <cassert>
#include <iostream>
#include <string>
#include <vector>

#include "catalog/mssql_rowid_key_choice.hpp"

using namespace duckdb::mssql;

static int g_failures = 0;

#define CHECK(cond, what)                                                                              \
	do {                                                                                               \
		if (!(cond)) {                                                                                 \
			std::cerr << "  FAIL: " << what << " (" << #cond << ") at line " << __LINE__ << std::endl; \
			g_failures++;                                                                              \
		}                                                                                              \
	} while (0)

static RowIdKeyColumn Col(const std::string &name, const std::string &type, int16_t max_length, bool nullable = false,
						  bool identity = false, bool comparison_differs = false, uint8_t scale = 0) {
	RowIdKeyColumn c;
	c.name = name;
	c.type_name = type;
	c.max_length = max_length;
	c.is_nullable = nullable;
	c.is_identity = identity;
	c.comparison_differs = comparison_differs;
	c.scale = scale;
	return c;
}

static RowIdKeyCandidate Idx(int32_t id, const std::string &name, std::vector<RowIdKeyColumn> cols, bool pk = false) {
	RowIdKeyCandidate c;
	c.index_id = id;
	c.index_name = name;
	c.is_primary_key = pk;
	c.is_unique = true;
	c.columns = std::move(cols);
	return c;
}

static bool Contains(const std::string &hay, const std::string &needle) {
	return hay.find(needle) != std::string::npos;
}

int main() {
	std::cout << "=== ChooseRowIdKey (spec 077 W1) ===" << std::endl;

	// --- step 1: a usable primary key wins, whatever else is there
	{
		auto pk = Idx(1, "PK_t", {Col("id", "int", 4)}, true);
		auto ux = Idx(2, "UX_t_code", {Col("code", "bigint", 8, false, true)});
		auto r = ChooseRowIdKey({ux, pk});	// listed after the unique one on purpose
		CHECK(r.source == RowIdKeySource::PRIMARY_KEY, "usable PK chosen");
		CHECK(r.index_name == "PK_t", "PK by name");
		CHECK(r.rejections.empty(), "nothing rejected");
	}

	// --- an unusable primary key falls through to a usable unique index,
	// and is listed as rejected with its reason (the step-1 change)
	{
		auto pk = Idx(1, "PK_dt", {Col("k", "time", 5, false, false, false, 7)}, true);
		auto ux = Idx(2, "UX_id", {Col("id", "bigint", 8)});
		auto r = ChooseRowIdKey({pk, ux});
		CHECK(r.source == RowIdKeySource::UNIQUE_INDEX, "time(7) PK falls through");
		CHECK(r.index_name == "UX_id", "the unique index is chosen");
		CHECK(r.rejections.size() == 1, "the PK is reported");
		CHECK(r.rejections[0].is_primary_key, "…as the primary key");
		CHECK(Contains(r.rejections[0].reason, "#358"), "…pointing at #358");
		CHECK(Contains(DescribeRejections(r.rejections), "primary key 'PK_dt' was rejected because"),
			  "describe names it");
	}
	// --- a datetime key is usable since spec 080 W3 (#358): the VALUES side is
	// converted to datetime, the stage column is datetime
	{
		auto pk = Idx(1, "PK_dt", {Col("k", "datetime", 8)}, true);
		auto ux = Idx(2, "UX_id", {Col("id", "bigint", 8)});
		auto r = ChooseRowIdKey({pk, ux});
		CHECK(r.source == RowIdKeySource::PRIMARY_KEY && r.index_name == "PK_dt", "a datetime PK is chosen");
		CHECK(r.rejections.empty(), "…and rejected by nothing");
	}
	{
		auto pk = Idx(1, "PK_v", {Col("v", "sql_variant", 8016, false, false, true)}, true);
		auto r = ChooseRowIdKey({pk});
		CHECK(!r.Found(), "sql_variant PK alone: nothing usable");
		CHECK(r.rejections.size() == 1 && Contains(r.rejections[0].reason, "#354"), "lossy read names #354");
	}
	{
		// measured (#350 review): smalldatetime has no fraction and matches its
		// datetime2 literal, datetime2(7) reads as TIMESTAMP_NS — both usable;
		// time(7) / datetimeoffset(7) lose their 100 ns digit on read — refused,
		// while scale 6 of either round-trips
		CHECK(ChooseRowIdKey({Idx(1, "PK_sdt", {Col("k", "smalldatetime", 4)}, true)}).Found(),
			  "smalldatetime is usable");
		CHECK(ChooseRowIdKey({Idx(1, "PK_dt27", {Col("k", "datetime2", 8, false, false, false, 7)}, true)}).Found(),
			  "datetime2(7) is usable");
		{
			// spec 093 D8: a catalog reading datetime2(7) in microseconds truncates it like time(7)
			RowIdKeyColumn k = Col("k", "datetime2", 8, false, false, false, 7);
			k.datetime2_truncated = true;
			auto r = ChooseRowIdKey({Idx(1, "PK_dt27us", {k}, true)});
			CHECK(!r.Found() && r.rejections.size() == 1 && Contains(r.rejections[0].reason, "datetime2(7)") &&
					  Contains(r.rejections[0].reason, "#358"),
				  "datetime2(7) read in microseconds is refused, named with its scale");
		}
		CHECK(ChooseRowIdKey({Idx(1, "PK_t6", {Col("k", "time", 5, false, false, false, 6)}, true)}).Found(),
			  "time(6) is usable");
		CHECK(
			ChooseRowIdKey({Idx(1, "PK_dto6", {Col("k", "datetimeoffset", 10, false, false, false, 6)}, true)}).Found(),
			"datetimeoffset(6) is usable");
		auto t7 = ChooseRowIdKey({Idx(1, "PK_t7", {Col("k", "time", 5, false, false, false, 7)}, true)});
		CHECK(!t7.Found() && Contains(t7.rejections[0].reason, "time(7)") && Contains(t7.rejections[0].reason, "#358"),
			  "time(7) is refused by name");
		auto dto7 = ChooseRowIdKey({Idx(1, "PK_dto7", {Col("k", "datetimeoffset", 10, false, false, false, 7)}, true)});
		CHECK(!dto7.Found() && Contains(dto7.rejections[0].reason, "datetimeoffset(7)"),
			  "datetimeoffset(7) is refused");
		CHECK(dto7.rejections[0].unmatchable, "…as unmatchable");
	}

	// --- a key on a column the table's listing leaves out (a graph table's internal one, review of #848): refused,
	// not as a type the key cannot match (no linked issue lifts it), and another key taken over it
	{
		auto graph = Col("graph_id_ABC", "bigint", 8);
		graph.not_listed = true;
		auto r = ChooseRowIdKey({Idx(1, "GRAPH_UNIQUE_INDEX_ABC", {graph})});
		CHECK(!r.Found() && r.rejections.size() == 1 && Contains(r.rejections[0].reason, "graph_id_ABC") &&
				  Contains(r.rejections[0].reason, "not among the table's columns"),
			  "a key column not listed is refused by name");
		CHECK(!r.rejections[0].unmatchable && r.rejections[0].fault == RowIdKeyFault::NotRead,
			  "…as NotRead, not unmatchable");
		auto own =
			ChooseRowIdKey({Idx(1, "GRAPH_UNIQUE_INDEX_ABC", {graph}), Idx(2, "PK_node", {Col("id", "int", 4)}, true)});
		CHECK(own.Found() && own.index_name == "PK_node", "the table's own key is taken over it");
	}

	// --- each structural rejection, by text
	{
		auto c = Idx(2, "IX_notunique", {Col("a", "int", 4)});
		c.is_unique = false;
		CHECK(Contains(ChooseRowIdKey({c}).rejections[0].reason, "not unique"), "non-unique");
	}
	{
		auto c = Idx(2, "UX_filtered", {Col("a", "int", 4)});
		c.has_filter = true;
		CHECK(Contains(ChooseRowIdKey({c}).rejections[0].reason, "filtered"), "filtered");
	}
	{
		auto c = Idx(2, "UX_disabled", {Col("a", "int", 4)});
		c.is_disabled = true;
		CHECK(Contains(ChooseRowIdKey({c}).rejections[0].reason, "disabled"), "disabled");
	}
	{
		auto c = Idx(2, "UX_hypo", {Col("a", "int", 4)});
		c.is_hypothetical = true;
		CHECK(Contains(ChooseRowIdKey({c}).rejections[0].reason, "hypothetical"), "hypothetical");
	}
	{
		auto c = Idx(2, "UX_nullable", {Col("a", "int", 4), Col("b", "int", 4, true)});
		auto r = ChooseRowIdKey({c});
		CHECK(!r.Found(), "nullable key column: unusable");
		CHECK(Contains(r.rejections[0].reason, "'b' is nullable"), "names the nullable column");
	}

	// --- step 2: a single identity key outranks everything below it, even a
	// narrower key
	{
		auto narrow = Idx(2, "UX_int", {Col("n", "int", 4)});
		auto ident = Idx(3, "UX_bigint_identity", {Col("id", "bigint", 8, false, true)});
		auto r = ChooseRowIdKey({narrow, ident});
		CHECK(r.index_name == "UX_bigint_identity", "identity outranks byte width");
	}
	// …but only a SINGLE-column identity key: a composite key that happens to
	// contain the identity column is just a composite key
	{
		auto composite = Idx(2, "UX_id_plus", {Col("id", "bigint", 8, false, true), Col("x", "int", 4)});
		auto single = Idx(3, "UX_code", {Col("code", "int", 4)});
		auto r = ChooseRowIdKey({composite, single});
		CHECK(r.index_name == "UX_code", "fewest key columns beats a composite with identity in it");
	}

	// --- step 3: fewest key columns
	{
		auto two = Idx(2, "UX_two", {Col("a", "int", 4), Col("b", "int", 4)});
		auto one = Idx(3, "UX_one", {Col("c", "bigint", 8)});
		CHECK(ChooseRowIdKey({two, one}).index_name == "UX_one", "one column beats two, even wider");
	}

	// --- step 4: narrowest declared bytes; MAX is wider than anything
	{
		auto wide = Idx(2, "UX_nvarchar", {Col("s", "nvarchar", 200)});
		auto narrow = Idx(3, "UX_int", {Col("n", "int", 4)});
		CHECK(ChooseRowIdKey({wide, narrow}).index_name == "UX_int", "narrowest wins");
		auto max = Idx(4, "UX_max", {Col("m", "varchar", -1)});
		CHECK(ChooseRowIdKey({max, wide}).index_name == "UX_nvarchar", "MAX loses to bounded");
	}

	// --- step 5: lowest index_id, and it is deterministic across orderings
	{
		auto a = Idx(7, "UX_a", {Col("a", "int", 4)});
		auto b = Idx(3, "UX_b", {Col("b", "int", 4)});
		CHECK(ChooseRowIdKey({a, b}).index_name == "UX_b", "lowest index_id");
		CHECK(ChooseRowIdKey({b, a}).index_name == "UX_b", "…regardless of input order");
	}

	// --- steps 2-5 order, they do not filter to one: duplicate indexes on the
	// identity column both pass step 2 and step 5 separates them
	{
		auto d1 = Idx(5, "UX_id_1", {Col("id", "bigint", 8, false, true)});
		auto d2 = Idx(4, "UX_id_2", {Col("id", "bigint", 8, false, true)});
		CHECK(ChooseRowIdKey({d1, d2}).index_name == "UX_id_2", "duplicates: index_id decides");
	}

	// --- nothing at all
	{
		auto r = ChooseRowIdKey({});
		CHECK(!r.Found() && r.rejections.empty(), "no candidates: not found, nothing to report");
		CHECK(DescribeRejections(r.rejections).empty(), "…and nothing to describe");
	}

	// --- the rejection list is complete even when something was chosen
	{
		auto pk = Idx(1, "PK_dt", {Col("k", "datetimeoffset", 10, false, false, false, 7)}, true);
		auto bad = Idx(2, "UX_nullable", {Col("n", "int", 4, true)});
		auto good = Idx(3, "UX_id", {Col("id", "int", 4)});
		auto r = ChooseRowIdKey({pk, bad, good});
		CHECK(r.index_name == "UX_id", "the usable one is chosen");
		CHECK(r.rejections.size() == 2, "both unusable ones are listed");
	}

	// --- spec 080 D3: the predicate rungs 2 and 3 share
	{
		CHECK(IsRoundTripExactForKey("int", 0, false, false) == KeyFidelity::Exact, "int is exact");
		CHECK(IsRoundTripExactForKey("nvarchar", 0, false, false) == KeyFidelity::Exact,
			  "nvarchar (incl. MAX) is exact");
		CHECK(IsRoundTripExactForKey("datetime2", 7, false, false) == KeyFidelity::Exact,
			  "datetime2(7) reads as TIMESTAMP_NS");
		CHECK(IsRoundTripExactForKey("smalldatetime", 0, false, false) == KeyFidelity::Exact,
			  "smalldatetime has no fraction");
		CHECK(IsRoundTripExactForKey("time", 6, false, false) == KeyFidelity::Exact, "time(6) fits microseconds");
		CHECK(IsRoundTripExactForKey("datetime", 3, false, false) == KeyFidelity::Exact,
			  "datetime: matched in its own type (#358, spec 080 W3)");
		CHECK(IsRoundTripExactForKey("time", 7, false, false) == KeyFidelity::NotRoundTrip,
			  "time(7): 100 ns digit lost");
		CHECK(IsRoundTripExactForKey("DATETIMEOFFSET", 7, false, false) == KeyFidelity::NotRoundTrip,
			  "datetimeoffset(7), any case");
		CHECK(IsRoundTripExactForKey("sql_variant", 0, true, false) == KeyFidelity::NotRead,
			  "a CAST column is not read");
		const char *named[] = {"xml", "image", "text", "ntext", "geometry", "geography"};
		for (auto t : named) {
			CHECK(IsRoundTripExactForKey(t, 0, false, false) == KeyFidelity::NotRead, std::string(t) + " is named");
		}
		CHECK(SpelledKeyType("time", 7, false) == "time(7)", "time(7) spelled with its scale");
		CHECK(SpelledKeyType("datetime", 3, false) == "datetime", "datetime spelled bare");
		// spec 093 D8: a datetime2(7) its catalog reads in microseconds is time(7)'s case
		CHECK(IsRoundTripExactForKey("datetime2", 7, false, true) == KeyFidelity::NotRoundTrip,
			  "datetime2(7) read in microseconds: 100 ns digit lost");
		CHECK(SpelledKeyType("datetime2", 7, true) == "datetime2(7)", "... spelled with its scale");
	}

	if (g_failures) {
		std::cout << "FAIL: " << g_failures << " check(s)" << std::endl;
		return 1;
	}
	std::cout << "PASS: choice rule and every rejection reason pinned" << std::endl;
	return 0;
}
