#pragma once

#include <regex>
#include <string>
#include "duckdb/common/string.hpp"

namespace duckdb {

//===----------------------------------------------------------------------===//
// MSSQLCatalogFilter - Regex-based visibility filter for schemas and tables
//
// Filters are compiled at ATTACH time and applied during catalog discovery.
// Uses std::regex_search (partial match) with case-insensitive matching.
// For exact match, use anchors: ^dbo$
//===----------------------------------------------------------------------===//

class MSSQLCatalogFilter {
public:
	MSSQLCatalogFilter() = default;

	// Set filters from string patterns. Throws on invalid regex.
	void SetSchemaFilter(const string &pattern);
	void SetTableFilter(const string &pattern);

	// Validate a regex pattern string (returns empty string if valid, error message if invalid)
	static string ValidatePattern(const string &pattern);

	// Check if a name matches the filter (returns true if no filter set)
	bool MatchesSchema(const string &name) const;
	bool MatchesTable(const string &name) const;

	// Check if any filter is active
	bool HasSchemaFilter() const;
	bool HasTableFilter() const;
	bool HasFilters() const;

	// Get pattern strings (for display/debugging)
	const string &GetSchemaPattern() const;
	const string &GetTablePattern() const;

	// Try to convert regex pattern to SQL WHERE clause.
	// Returns SQL expression or empty string if not convertible.
	// Supported patterns:
	//   Simple: ^dbo$ → "col LIKE 'dbo'"
	//   Wildcard: ^tbl_.* → "col LIKE 'tbl_%'"
	//   Alternation (IN): ^(a|b|c)$ → "col IN ('a', 'b', 'c')"
	//   Alternation (OR): ^(tbl_.*|fact_.*) → "(col LIKE 'tbl_%' OR col LIKE 'fact_%')"
	static string TryRegexToSQLLike(const string &pattern, const string &column_expr);

	// Issue #696: whether a LIKE / IN on a name compares the ASCII letters of a pattern case-insensitively under
	// `collation`, the database's (the catalog views' names are in it), so TryRegexToSQLLike's predicate is never
	// narrower than the case-insensitive regex the client applies after it. A collation whose name says CI and
	// whose base name (family and version) is in the measured list (ASCII_CASE_FOLDING_BASES: every CI collation of
	// SQL Server 2022 / 2025 checked by tools/collations/ascii_case_probe.sql). A case-sensitive or binary collation
	// compares case (the pre-filter hid names whose case differs from the pattern's); Turkish pairs no i with I; a
	// digraph collation changes LIKE for plain ASCII ('aa' in Danish_Norwegian, 'ch' in Czech, 'cs' in Hungarian);
	// a collation the list does not name is not taken on trust. False for an empty (unknown) collation.
	static bool CollationFoldsAsciiCase(const string &collation);

private:
	string schema_pattern_;
	string table_pattern_;
	std::regex schema_regex_;
	std::regex table_regex_;
	bool has_schema_filter_ = false;
	bool has_table_filter_ = false;
};

}  // namespace duckdb
