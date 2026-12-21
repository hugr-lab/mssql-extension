#pragma once

//===----------------------------------------------------------------------===//
// Spec 077 W1: which index becomes a table's rowid.
//
// rowid used to mean "the primary key". It now means "a key this server
// guarantees to address one row AND that we can send back": the primary key
// if it is usable, else a usable unique index. Usable is decided here, in one
// pure function over the candidates the discovery query returns, so that:
//
//   - the rule is unit-testable without a server (this header is
//     self-contained: no DuckDB, no TDS, plain std::);
//   - a rejected candidate can be reported WITH its reason. A candidate
//     filtered out inside the SQL never comes back, and the W5b refusal has
//     to say "index X was rejected because its key column Y is nullable" —
//     so the query filters on nothing but is_unique (a non-unique index is
//     not a candidate under any reading, and a table can carry many) and
//     everything else — filtered, disabled, hypothetical, the key columns —
//     is decided here, where it can be named.
//
// The two client-side criteria the SQL cannot see are carried on the key
// column by the caller: `comparison_differs` (the server compares the type
// unlike DuckDB's read of it — sql_variant, hierarchyid, a CLR UDT — the
// column's own MSSQLColumnInfo answer, spec 093 D2) and the type name, from
// which the datetime exclusion is decided below.
//===----------------------------------------------------------------------===//

#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {

struct RowIdKeyColumn {
	std::string name;
	int32_t column_id = 0;
	int32_t key_ordinal = 0;
	std::string type_name;	 // as sys.types / TYPE_NAME reports it
	int16_t max_length = 0;	 // bytes; -1 for the MAX forms
	uint8_t precision = 0;
	uint8_t scale = 0;
	std::string collation_name;
	bool is_nullable = false;
	bool is_identity = false;
	bool comparison_differs = false;  // MSSQLColumnInfo::comparison_differs for this column
	//! A datetime2(7) the catalog reads in microseconds (spec 093 D8, MSSQLColumnInfo::ReadsDatetime2Truncated):
	//! set by RowIdKeyInfo::FinalizeChoice from the catalog's answer before the choice runs.
	bool datetime2_truncated = false;
	//! Not among the table's columns as read (a graph table's internal graph_id, which no query may name: 13908): set
	//! by RowIdKeyInfo::FinalizeChoice from the table's columns before the choice runs.
	bool not_listed = false;
};

struct RowIdKeyCandidate {
	int32_t index_id = 0;
	std::string index_name;
	bool is_primary_key = false;
	bool is_unique = false;
	bool has_filter = false;
	bool is_disabled = false;
	bool is_hypothetical = false;
	std::vector<RowIdKeyColumn> columns;  // ordered by key_ordinal
};

enum class RowIdKeySource : uint8_t { NONE, PRIMARY_KEY, UNIQUE_INDEX };

//! Which rule a candidate fails (Unusable), for a caller that words its own reason: spec 089's import key (the
//! backup reader's PickRowKey) asks the same question in other words.
enum class RowIdKeyFault : uint8_t {
	None,
	NotUnique,
	Filtered,
	Disabled,
	Hypothetical,
	NoColumns,
	Nullable,	  //!< key column `column` is nullable
	NotRead,	  //!< key column `column`'s value as read is not what the server compares
	NotRoundTrip  //!< key column `column` is read rounded
};

struct RowIdKeyRejection {
	std::string index_name;
	bool is_primary_key = false;
	std::string reason;
	RowIdKeyFault fault = RowIdKeyFault::None;
	//! The key column the fault is in (Nullable, NotRead, NotRoundTrip): its position in the candidate's columns.
	int32_t column = -1;
	//! The key EXISTS and is unique, but a rowid literal cannot match one of its
	//! columns (#354, #358). The refusal words this differently from "no usable
	//! key": telling the user to add an index they already have is wrong.
	bool unmatchable = false;
};

struct RowIdKeyChoice {
	RowIdKeySource source = RowIdKeySource::NONE;
	std::string index_name;
	std::vector<RowIdKeyColumn> columns;
	std::vector<RowIdKeyRejection> rejections;	// every candidate that was not usable, and why

	bool Found() const {
		return source != RowIdKeySource::NONE;
	}
};

namespace rowid_key_detail {

inline std::string Lower(std::string s) {
	for (auto &c : s) {
		if (c >= 'A' && c <= 'Z') {
			c = static_cast<char>(c - 'A' + 'a');
		}
	}
	return s;
}

//! The literal-cannot-match exclusion (issue #358), measured on every type of
//! the family. `time(7)` and `datetimeoffset(7)`: the read path decodes them
//! to DuckDB's microsecond TIME / TIMESTAMP_TZ, so a key whose 100 ns digit is
//! set comes back truncated and the literal never matches (3 rows keyed on
//! such values, 1 updated — the one with a zero seventh digit); no conversion
//! recovers the digit. `smalldatetime` has no fraction and matches its
//! datetime2 literal exactly; `datetime2(7)` reads as TIMESTAMP_NS and
//! round-trips -- unless its catalog reads it in microseconds
//! (`datetime2_truncated`, spec 093 D8), when it is time(7)'s case.
//!
//! `datetime` is no longer here (spec 080 W3, #358). It counts in 1/300 s
//! ticks, and compared with a datetime2 it is converted more precisely than
//! datetime2(7) can represent, so a bare literal matched only the values on a
//! whole 10 ms (200 of 603 measured). Converted to the column's own type first
//! it lands on the stored tick: `CAST(CAST(lit AS datetime2(7)) AS datetime)`
//! (PKColumnInfo::KeyComparand, the VALUES path) matched 603 of 603, and the
//! value written into a datetime stage column by INSERT BULK (the #stage path)
//! 603 of 603 -- every tick of two seconds and both ends of the range.
inline bool IsLiteralMismatch(const std::string &type_name, uint8_t scale, bool datetime2_truncated) {
	const std::string t = Lower(type_name);
	return ((t == "time" || t == "datetimeoffset") && scale == 7) || datetime2_truncated;
}

//! Spec 080 D3: whether a column's value, read into DuckDB and written back,
//! still equals the stored value -- the question a key column must answer yes
//! to, on rung 2 (a unique index) and on rung 3 (every column of a keyless
//! table) alike, so a column one rung refuses by name the other can never
//! silently mis-key into a 0-row UPDATE.
enum class KeyFidelity : uint8_t {
	Exact,		  //!< read losslessly, compares exactly
	NotRead,	  //!< no match by the value read (CAST, LOB, spatial, a type the server cannot compare)
	NotRoundTrip  //!< read, but rounded: no literal matches it (#358)
};

//! comparison_differs: MSSQLColumnInfo::comparison_differs (sql_variant,
//! hierarchyid, CLR UDTs, json -- which the server compares by IS NULL alone,
//! J1; spec 093 D2). xml, image, text, ntext and the spatial
//! types are named, because the catalog knows those types and still cannot
//! match by them: xml / image / text / ntext do not compare, and a spatial
//! value is read as WKB, not as the stored serialisation.
//! datetime2_truncated: the column's read drops a datetime2(7)'s 100 ns digit (no default: it is the
//! catalog's answer, spec 093 D8).
inline KeyFidelity IsRoundTripExactForKey(const std::string &type_name, uint8_t scale, bool comparison_differs,
										  bool datetime2_truncated) {
	if (comparison_differs) {
		return KeyFidelity::NotRead;
	}
	const std::string t = Lower(type_name);
	if (t == "xml" || t == "image" || t == "text" || t == "ntext" || t == "geometry" || t == "geography") {
		return KeyFidelity::NotRead;
	}
	if (IsLiteralMismatch(type_name, scale, datetime2_truncated)) {
		return KeyFidelity::NotRoundTrip;
	}
	return KeyFidelity::Exact;
}

//! The type as a refusal spells it: `time(7)`, not `time`.
inline std::string SpelledKeyType(const std::string &type_name, uint8_t scale, bool datetime2_truncated) {
	const std::string t = Lower(type_name);
	if (((t == "time" || t == "datetimeoffset") && scale == 7) || datetime2_truncated) {
		return type_name + "(7)";
	}
	return type_name;
}

//! Why this candidate cannot address a row. `reason` is empty when it can;
//! `unmatchable` marks the two reasons that are about the key's TYPE rather
//! than its shape.
inline RowIdKeyRejection Unusable(const RowIdKeyCandidate &c) {
	RowIdKeyRejection r;
	r.index_name = c.index_name;
	r.is_primary_key = c.is_primary_key;
	if (!c.is_unique) {
		r.reason = "it is not unique";
		r.fault = RowIdKeyFault::NotUnique;
	} else if (c.has_filter) {
		r.reason = "it is a filtered index, so rows outside its filter are unaddressable";
		r.fault = RowIdKeyFault::Filtered;
	} else if (c.is_disabled) {
		r.reason = "it is disabled";
		r.fault = RowIdKeyFault::Disabled;
	} else if (c.is_hypothetical) {
		r.reason = "it is hypothetical";
		r.fault = RowIdKeyFault::Hypothetical;
	} else if (c.columns.empty()) {
		r.reason = "it has no key columns";
		r.fault = RowIdKeyFault::NoColumns;
	}
	if (!r.reason.empty()) {
		return r;
	}
	for (size_t i = 0; i < c.columns.size(); i++) {
		const auto &col = c.columns[i];
		if (col.not_listed) {
			r.reason = "its key column '" + col.name +
					   "' is not among the table's columns as read (a graph table's internal column, which no query "
					   "may name), so no rowid of it can be read";
			// Not `unmatchable`: no linked issue lifts it, and a key of the table's own columns is the way out (the
			// general wording's advice, with its mssql_invalidate_cache hint; review of #848).
			r.fault = RowIdKeyFault::NotRead;
			r.column = static_cast<int32_t>(i);
			return r;
		}
	}
	for (size_t i = 0; i < c.columns.size(); i++) {
		const auto &col = c.columns[i];
		if (col.is_nullable) {
			r.reason = "its key column '" + col.name +
					   "' is nullable, and a row keyed by NULL cannot be addressed: = NULL matches nothing";
			r.fault = RowIdKeyFault::Nullable;
			r.column = static_cast<int32_t>(i);
			return r;
		}
	}
	for (size_t i = 0; i < c.columns.size(); i++) {
		const auto &col = c.columns[i];
		switch (IsRoundTripExactForKey(col.type_name, col.scale, col.comparison_differs, col.datetime2_truncated)) {
		case KeyFidelity::Exact:
			break;
		case KeyFidelity::NotRead:
			r.reason =
				"its key column '" + col.name + "' has type " + col.type_name +
				", which the server compares unlike DuckDB's read of it and cannot identify its row (see issue #354)";
			r.unmatchable = true;
			r.fault = RowIdKeyFault::NotRead;
			r.column = static_cast<int32_t>(i);
			return r;
		case KeyFidelity::NotRoundTrip:
			r.reason = "its key column '" + col.name + "' has type " +
					   SpelledKeyType(col.type_name, col.scale, col.datetime2_truncated) +
					   ", which no rowid literal can match (see issue #358)";
			r.unmatchable = true;
			r.fault = RowIdKeyFault::NotRoundTrip;
			r.column = static_cast<int32_t>(i);
			return r;
		}
	}
	return r;
}

//! Declared key width in bytes, for the tie-break. A MAX column is wider than
//! anything bounded.
inline int64_t KeyWidth(const RowIdKeyCandidate &c) {
	int64_t width = 0;
	for (const auto &col : c.columns) {
		width += col.max_length < 0 ? 1000000 : col.max_length;
	}
	return width;
}

inline bool SingleIdentityKey(const RowIdKeyCandidate &c) {
	return c.columns.size() == 1 && c.columns[0].is_identity;
}

//! Steps 2-5 of the spec's order, as a strict weak ordering over USABLE
//! candidates: identity single-column key first, then fewest key columns,
//! then narrowest, then lowest index_id — which always separates two rows.
inline bool Before(const RowIdKeyCandidate &a, const RowIdKeyCandidate &b) {
	const bool ai = SingleIdentityKey(a), bi = SingleIdentityKey(b);
	if (ai != bi) {
		return ai;
	}
	if (a.columns.size() != b.columns.size()) {
		return a.columns.size() < b.columns.size();
	}
	const int64_t aw = KeyWidth(a), bw = KeyWidth(b);
	if (aw != bw) {
		return aw < bw;
	}
	return a.index_id < b.index_id;
}

}  // namespace rowid_key_detail

// Rung 3 (a keyless table keyed by every column) asks the same question.
using rowid_key_detail::IsRoundTripExactForKey;
using rowid_key_detail::KeyFidelity;
using rowid_key_detail::SpelledKeyType;

//! The choice. Step 1: the primary key, if usable. Steps 2-5 order the usable
//! unique indexes; they order rather than filter, because duplicate indexes
//! are allowed and step 2 can yield more than one. Every candidate that is
//! not usable — the primary key included — is listed in `rejections` with its
//! reason, whether or not something else was chosen.
inline RowIdKeyChoice ChooseRowIdKey(const std::vector<RowIdKeyCandidate> &candidates) {
	RowIdKeyChoice choice;
	const RowIdKeyCandidate *usable_pk = nullptr;
	const RowIdKeyCandidate *best_unique = nullptr;
	for (const auto &c : candidates) {
		RowIdKeyRejection why = rowid_key_detail::Unusable(c);
		if (!why.reason.empty()) {
			choice.rejections.push_back(std::move(why));
			continue;
		}
		if (c.is_primary_key) {
			if (!usable_pk) {
				usable_pk = &c;
			}
		} else if (!best_unique || rowid_key_detail::Before(c, *best_unique)) {
			best_unique = &c;
		}
	}
	const RowIdKeyCandidate *best = usable_pk ? usable_pk : best_unique;
	if (best) {
		choice.source = best->is_primary_key ? RowIdKeySource::PRIMARY_KEY : RowIdKeySource::UNIQUE_INDEX;
		choice.index_name = best->index_name;
		choice.columns = best->columns;
	}
	return choice;
}

//! One sentence per rejected candidate, for the W5b refusal.
inline std::string DescribeRejections(const std::vector<RowIdKeyRejection> &rejections) {
	std::string out;
	for (const auto &r : rejections) {
		if (!out.empty()) {
			out += "; ";
		}
		out += (r.is_primary_key ? "primary key '" : "unique index '") + r.index_name + "' was rejected because " +
			   r.reason;
	}
	return out;
}

}  // namespace mssql
}  // namespace duckdb
