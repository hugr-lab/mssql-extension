//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_tables.cpp
//
// Spec 089 PR 2b: the source's tables in a lake, the mirror slice. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_apply_tables.hpp"
#include "backup/backup_apply_history.hpp"
#include "backup/backup_apply_layout.hpp"
#include "backup/backup_apply_partitions.hpp"

#include "backup/backup_apply_registry.hpp"
#include "backup/backup_apply_sql.hpp"
#include "backup/backup_apply_steps.hpp"
#include "backup/backup_system_tables.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"

#include <algorithm>
#include <set>

namespace duckdb {
namespace mssql {
namespace backup {

const char *const CHANGES_TABLE = "__mssql_apply_changes";

bool TableHistory::operator==(const TableHistory &o) const {
	auto same = [](const std::vector<RegisteredColumn> &a, const std::vector<RegisteredColumn> &b) {
		return a.size() == b.size() &&
			   std::equal(a.begin(), a.end(), b.begin(), [](const RegisteredColumn &x, const RegisteredColumn &y) {
				   return x.column_id == y.column_id && x.duckdb_name == y.duckdb_name && x.lake_type == y.lake_type &&
						  x.lake_name == y.lake_name;
			   });
	};
	return keep == o.keep && lake_table == o.lake_table && since == o.since && same(columns, o.columns) &&
		   same(kept, o.kept);
}

std::string Id(const std::string &name) {
	return SQLIdentifier::ToString(name);
}

std::string Column(const std::string &qualifier, const std::string &name) {
	return qualifier.empty() ? Id(name) : qualifier + "." + Id(name);
}

std::vector<std::string> LakeColumnNames(const SourceTable &table) {
	std::vector<std::string> names;
	for (const auto &c : table.columns) {
		names.push_back(c.lake_name);
	}
	if (table.key.empty()) {
		names.push_back("_mssql_rid");
	}
	return names;
}

std::string JoinIds(const std::vector<std::string> &names, const std::string &qualifier) {
	std::string out;
	for (size_t i = 0; i < names.size(); i++) {
		out += (i ? ", " : "") + Column(qualifier, names[i]);
	}
	return out;
}

std::string LakeSelectList(const SourceTable &table, const std::string &qualifier) {
	std::string out;
	for (size_t i = 0; i < table.columns.size(); i++) {
		out += (i ? ", " : "") + LakeValueExpression(table.columns[i], qualifier) + " AS " +
			   Id(table.columns[i].lake_name);
	}
	return out;
}

std::string SourceRowsAt(const std::string &source, const SourceTable &table, int64_t version) {
	const auto at = "version := " + std::to_string(version);
	if (!table.as_read) {
		return Id(source) + "." + Id(table.schema_name) + "." + Id(table.table_name) + " AS s AT (VERSION => " +
			   std::to_string(version) + ")";
	}
	// The policy says what is read: the ATTACH's fuzzy 'error' does not refuse it.
	const auto &schema = table.as_copied ? table.copy_schema : table.schema_name;
	const auto &name = table.as_copied ? table.copy_name : table.table_name;
	std::string sql = "(SELECT *, r._mssql_rid FROM mssql_backup_scan(" + SQLString::ToString(source) + ", " +
					  SQLString::ToString(schema) + ", " + SQLString::ToString(name) + ", " + at +
					  ", recovery := " + (table.as_copied ? "false" : "true") + ", fuzzy := 'ignore') AS r";
	if (table.as_copied && !table.key.empty()) {
		std::string key;
		for (const auto &k : table.key) {
			key += (key.empty() ? "" : ", ") + Column("r", k.duckdb_name);
		}
		sql += " QUALIFY row_number() OVER (PARTITION BY " + key + " ORDER BY r._mssql_rid) = 1";
	}
	return sql + ") AS s";
}

std::string KeyMatch(const std::vector<KeyColumn> &key, const std::string &a, const std::string &b, NamesOf a_names,
					 NamesOf b_names) {
	std::string out;
	for (size_t i = 0; i < key.size(); i++) {
		out += (i ? " AND " : "") + Column(a, a_names == NamesOf::LAKE ? key[i].lake_name : key[i].duckdb_name) +
			   " = " + Column(b, b_names == NamesOf::LAKE ? key[i].lake_name : key[i].duckdb_name);
	}
	return out;
}

std::string ValuesDiffer(const SourceTable &table, const std::string &a, const std::string &b, NamesOf names) {
	std::string out;
	for (const auto &c : table.columns) {
		const auto &name = names == NamesOf::LAKE ? c.lake_name : c.duckdb_name;
		out += (out.empty() ? "" : " OR ") + Column(a, name) + " IS DISTINCT FROM " + Column(b, name);
	}
	return out.empty() ? "false" : "(" + out + ")";
}

std::string AndLive(const SourceTable &table, const std::string &qualifier) {
	return table.mode.Archives() ? " AND " + Column(qualifier, DELETED_AT) + " IS NULL" : std::string();
}

std::vector<std::string> RemoveRowsSql(const std::string &name, const SourceTable &table, const std::string &condition,
									   bool judged) {
	const auto where = " WHERE " + condition + AndLive(table, "l");
	const auto remove = "DELETE FROM " + name + " AS l" + where;
	if (!table.mode.Archives()) {
		return {remove};
	}
	auto archive = "UPDATE " + name + " AS l SET " + DELETED_AT + " = " + table.archived_at + where;
	if (!judged || table.mode.mode != "retain" || table.keeps_all) {
		return {archive};
	}
	// The row's age on its own value; a NULL has none, and goes. An instant by its UTC clock, whatever the TimeZone.
	auto type = table.judged_type;
	auto name_judged = table.judged_column;
	if (name_judged.empty()) {
		name_judged = table.mode.retain_column;
		for (const auto &c : table.columns) {
			type = c.lake_name == name_judged ? c.lake_type : type;
		}
		for (const auto &c : table.kept) {
			type = c.lake_name == name_judged ? c.lake_type : type;
		}
	}
	const auto column = Column("l", name_judged);
	// A string the step makes a date of is judged as one where it reads as one.
	const auto clock = type == "TIMESTAMP WITH TIME ZONE" ? "make_timestamp(epoch_us(" + column + "))"
														  : "TRY_CAST(" + column + " AS TIMESTAMP)";
	return {archive + " AND " + clock + " < " + table.archived_at + " - CAST(" +
				SQLString::ToString(table.mode.older_than) + " AS INTERVAL)",
			remove};
}

void SettleNames(SourceTable &table) {
	auto name_of = [&](int32_t id) {
		for (const auto &c : table.columns) {
			if (c.column_id == id) {
				return c.lake_name;
			}
		}
		return std::string();
	};
	for (auto &k : table.key) {
		k.lake_name = name_of(k.column_id);
	}
	if (table.layout_reason == PROPOSED_SORT) {
		table.sorting.clear();
		for (const auto &k : table.sort_key) {
			table.sorting += (table.sorting.empty() ? "" : ", ") + Id(name_of(k.first)) + (k.second ? " DESC" : " ASC");
		}
	}
}

namespace {

std::string Text(const Value &v) {
	return v.IsNull() ? std::string() : v.ToString();
}

int32_t Int(const Value &v) {
	return v.IsNull() ? 0 : v.GetValue<int32_t>();
}

bool Bool(const Value &v) {
	return !v.IsNull() && v.GetValue<bool>();
}

std::string Str(const std::string &text) {
	return SQLString::ToString(text);
}

//! The scope's filter over mssql_backup_tables' schema_name / table_name: GLOBs, case-insensitive.
std::string ScopeFilter(const TableScope &scope) {
	if (scope.tables.empty() && scope.schemas.empty()) {
		return "true";
	}
	std::string filter;
	for (const auto &p : scope.tables) {
		filter += (filter.empty() ? "" : " OR ") + std::string("lower(schema_name || '.' || table_name) GLOB lower(") +
				  Str(p) + ")";
	}
	for (const auto &p : scope.schemas) {
		filter += (filter.empty() ? "" : " OR ") + std::string("lower(schema_name) GLOB lower(") + Str(p) + ")";
	}
	return "(" + filter + ")";
}

//! A key column list from mssql_backup_indexes' or the registry's `key_columns` (column_id, name, duckdb_name, ...).
std::vector<KeyColumn> KeyColumns(const Value &list) {
	std::vector<KeyColumn> key;
	if (list.IsNull()) {
		return key;
	}
	for (const auto &child : ListValue::GetChildren(list)) {
		const auto &fields = StructValue::GetChildren(child);
		KeyColumn k;
		k.column_id = Int(fields[0]);
		k.name = Text(fields[1]);
		k.duckdb_name = Text(fields[2]);
		k.lake_name = k.duckdb_name;
		key.push_back(std::move(k));
	}
	return key;
}

//! DQ-25 (a): a sql_type whose values DuckDB orders as SQL Server orders them on disk (no string, binary or
//! uniqueidentifier: collations and byte groups order otherwise).
bool OrdersLikeDuckDB(const std::string &sql_type) {
	auto base = StringUtil::Lower(sql_type);
	const auto paren = base.find('(');
	if (paren != std::string::npos) {
		base = base.substr(0, paren);
	}
	static const std::set<std::string> ordered = {
		"tinyint",	  "smallint", "int",   "bigint", "bit",		 "decimal",		  "numeric",   "money",
		"smallmoney", "real",	  "float", "date",	 "datetime", "smalldatetime", "datetime2", "time"};
	return ordered.count(base) > 0;
}

std::string ChangesCall(const std::string &source, int64_t from, int64_t to, const SourceTable &table, bool rid_moves) {
	return "mssql_backup_table_changes(" + Str(source) + ", " + Str(table.schema_name) + ", " + Str(table.table_name) +
		   ", start_version := " + std::to_string(from) + ", end_version := " + std::to_string(to) +
		   ", recovery := true" + (rid_moves ? ", rid_moves := true" : "") + ")";
}

constexpr const char *REMOVED = REMOVED_ROWS;
constexpr const char *ADDED = ADDED_ROWS;

}  // namespace

std::string TableScope::ConfigText(const std::vector<std::string> &patterns) {
	vector<Value> values;
	for (const auto &p : patterns) {
		values.emplace_back(p);
	}
	return Value::LIST(LogicalType::VARCHAR, std::move(values)).ToString();
}

std::string TableScope::Describe() const {
	auto list = [](const std::vector<std::string> &patterns) {
		std::string out = "[";
		for (size_t i = 0; i < patterns.size(); i++) {
			out += (i ? ", " : "") + SQLString::ToString(patterns[i]);
		}
		return out + "]";
	};
	if (tables.empty() && schemas.empty()) {
		return "every user table";
	}
	return "tables := " + list(tables) + ", schemas := " + list(schemas);
}

std::string LakeTypeOf(const std::string &duckdb_type, std::string &crs) {
	crs.clear();
	if (duckdb_type == "JSON") {
		// Never JSON (DuckDB's JSON is a type over VARCHAR): a value DuckDB's parser refuses (a lone surrogate's
		// escape, which SQL Server keeps) is written into Parquet as JSON and makes the whole table unreadable there. A
		// json column's lake type is the lake's json_type (ReadSourceTables).
		return "VARCHAR";
	}
	if (StringUtil::StartsWith(duckdb_type, "GEOMETRY(")) {
		// GEOMETRY('OGC:CRS84'): DuckLake stores the type as `geometry`, with no CRS.
		auto inner = duckdb_type.substr(9, duckdb_type.size() - 10);
		if (inner.size() >= 2 && inner.front() == '\'' && inner.back() == '\'') {
			inner = inner.substr(1, inner.size() - 2);
		}
		crs = inner;
		return "GEOMETRY";
	}
	// A fixed-size array (`FLOAT[16]`, a vector column): DuckLake has no ARRAY, a LIST holds it.
	std::string out;
	for (size_t i = 0; i < duckdb_type.size(); i++) {
		if (duckdb_type[i] == '[') {
			size_t j = i + 1;
			while (j < duckdb_type.size() && isdigit(static_cast<unsigned char>(duckdb_type[j]))) {
				j++;
			}
			if (j > i + 1 && j < duckdb_type.size() && duckdb_type[j] == ']') {
				out += "[]";
				i = j;
				continue;
			}
		}
		out += duckdb_type[i];
	}
	return out;
}

namespace {

//! A json column's document text: as read, or a VARIANT's (the source attached with json_as 'variant') as JSON.
std::string JsonText(const SourceColumn &column, const std::string &value) {
	return column.duckdb_type == "VARIANT" ? "CAST(CAST(" + value + " AS JSON) AS VARCHAR)"
										   : "CAST(" + value + " AS VARCHAR)";
}

//! The keys of a JSON text's objects, wherever nested: each `"key"` followed by a colon (an escaped quote or backslash
//! inside one kept in it).
std::string JsonKeys(const std::string &text) {
	return "regexp_extract_all(" + text + ", '\"((?:[^\"\\\\]|\\\\.)*)\"\\s*:', 1)";
}

//! A pattern of the integers above `max`, written as JSON writes them (no leading zero): more digits, or as many and
//! one above max's where the digits before it are max's.
std::string DigitsAbove(const std::string &max) {
	std::string out = "[1-9][0-9]{" + std::to_string(max.size()) + ",}";
	for (size_t i = 0; i < max.size(); i++) {
		if (max[i] == '9') {
			continue;
		}
		const size_t rest = max.size() - i - 1;
		out += "|" + max.substr(0, i) + "[" + std::string(1, static_cast<char>(max[i] + 1)) + "-9]" +
			   (rest ? "[0-9]{" + std::to_string(rest) + "}" : std::string());
	}
	return out;
}

//! Whether a JSON text holds an integer no 64 bits do (past 2^64 - 1, or below -2^63), which DuckDB's JSON -> VARIANT
//! cast reads as a DOUBLE, rounded. Told by the text: a match inside a string only keeps a document as text needlessly.
std::string HoldsIntegerPast64Bits(const std::string &text) {
	return "regexp_matches(" + text + ", '(^|[\\[:,\\s])(" + DigitsAbove("18446744073709551615") + "|-(" +
		   DigitsAbove("9223372036854775808") + "))([\\],}\\s]|$)')";
}

}  // namespace

std::string DistinctJsonKeysSql(const std::string &source, int64_t version, const SourceTable &table,
								const SourceColumn &column) {
	const auto text = JsonText(column, Column("s", column.duckdb_name));
	return "SELECT count(*) FROM (SELECT DISTINCT k FROM (SELECT unnest(" + JsonKeys(text) + ") AS k FROM " +
		   SourceRowsAt(source, table, version) + ") LIMIT " + std::to_string(MAX_VARIANT_KEYS + 1) + ")";
}

std::string LakeValueExpression(const SourceColumn &column, const std::string &qualifier) {
	const auto value = Column(qualifier, column.duckdb_name);
	if (column.sql_type == "json" && column.lake_type == "VARCHAR") {
		return JsonText(column, value);	 // the document's text
	}
	if (column.sql_type == "json" && column.lake_type == "VARIANT") {
		// The text as DuckDB's JSON -> VARIANT cast reads it, as the reader's json_as 'variant' does: a document DuckDB
		// cannot read (a lone surrogate's escape) is NULL. Its integers of 2^63 or more, at any depth, are
		// DECIMAL(20,0): DuckLake refuses the write of a UINT64 there (review of #851). A document of more than
		// MAX_VARIANT_KEYS distinct keys, wherever nested, is kept as its text, a VARCHAR in the VARIANT (a column of
		// many such is a VARCHAR, decided at its table's creation: DistinctJsonKeysSql); a shorter text cannot hold
		// that many. So is one holding an integer past 64 bits, exact as text and a rounded DOUBLE by the cast (a
		// source attached with json_as 'variant' has rounded it already: the reader's VARIANT is that cast's).
		const auto text = JsonText(column, value);
		const auto parsed =
			std::string(LAKE_VARIANT) + "(" +
			(column.duckdb_type == "VARIANT" ? value : "TRY_CAST(TRY_CAST(" + text + " AS JSON) AS VARIANT)") + ")";
		return "CASE WHEN length(" + text + ") > " + std::to_string(4 * MAX_VARIANT_KEYS) + " AND len(list_distinct(" +
			   JsonKeys(text) + ")) > " + std::to_string(MAX_VARIANT_KEYS) + " OR " + HoldsIntegerPast64Bits(text) +
			   " THEN CAST(" + text + " AS VARIANT) ELSE " + parsed + " END";
	}
	if (column.duckdb_type == "VARIANT") {
		// D6: DuckLake refuses a write holding one of these tags. A sql_variant's datetime2(0-3) is a TIMESTAMP,
		// exactly; its time(7) and datetimeoffset(7) lose the 100 ns digit, truncated as the columns of those types
		// are read (a cast would round it: through the value's text).
		auto truncated = [&](const char *ns_type, const char *type) {
			return std::string("CAST(CAST(regexp_replace(CAST(CAST(") + value + " AS " + ns_type +
				   ") AS VARCHAR), '(\\.[0-9]{6})[0-9]+', '\\1') AS " + type + ") AS VARIANT)";
		};
		return "CASE variant_typeof(" + value + ") WHEN 'TIMESTAMP_SEC' THEN CAST(CAST(" + value +
			   " AS TIMESTAMP) AS VARIANT) WHEN 'TIMESTAMP_MILIS' THEN CAST(CAST(" + value +
			   " AS TIMESTAMP) AS VARIANT) WHEN 'TIME_NANOS' THEN " + truncated("TIME_NS", "TIME") +
			   " WHEN 'TIMESTAMP_NANOS_TZ' THEN " + truncated("TIMESTAMPTZ_NS", "TIMESTAMPTZ") + " ELSE " + value +
			   " END";
	}
	if (column.lake_type != column.duckdb_type) {
		return "CAST(" + value + " AS " + column.lake_type + ")";
	}
	return value;
}

//! Recovery's 'unknown' (accelerated database recovery, spec 090): which rows an aborted transaction left is not known,
//! of every table of the version alike. Applied, they would be the lake's: the tables lag, as unrecoverable ones do.
static const char *const UNKNOWN_STATE =
	"the version's aborted transactions are not known, so no table recovered in it is "
	"applied; the next full or differential backup whose log reads ends it";

//! The transforms the partition function of a listing's row proposes (its parameter type, side and boundaries in
//! BoundaryUnitOf's units); none when a boundary cannot be read.
static std::vector<std::string> TransformsOf(const Value &type, const Value &range_right, const Value &ticks) {
	if (type.IsNull() || range_right.IsNull() || ticks.IsNull()) {
		return {};
	}
	PartitionBoundaries boundaries;
	BoundaryUnitOf(Text(type), boundaries);
	boundaries.range_right = Bool(range_right);
	const auto &values = ListValue::GetChildren(ticks);
	for (size_t i = 0; i < values.size(); i++) {
		if (!values[i].IsNull()) {
			boundaries.values.push_back(values[i].GetValue<int64_t>());
		} else if (i > 0) {
			return {};	// no NULL boundary, which is the lowest: a value the listing's types do not hold
		}
	}
	return PartitionTransforms(boundaries);
}

//! The source's user tables that meet `where`, as recovery gives them or, without it, as the backup's copy has them.
static std::vector<SourceTable> ReadTables(ApplySession &session, const std::string &source, int64_t version,
										   const std::string &where, bool json_variant, bool recovery) {
	const auto at = ", version := " + std::to_string(version) + ", recovery := " + (recovery ? "true)" : "false)");
	const auto rows = session.Query(
		"SELECT object_id, schema_name, table_name, fuzzy_status, decodable, reason, list_transform(columns, lambda c: "
		"{'column_id': c.column_id, 'name': c.name, 'duckdb_name': c.duckdb_name, 'sql_type': c.sql_type, "
		"'max_length': c.max_length, 'precision': c.precision, 'scale': c.scale, 'collation': c.collation, "
		"'code_page': c.code_page, 'is_nullable': c.is_nullable, 'is_identity': c.is_identity, 'is_computed': "
		"c.is_computed, 'duckdb_type': c.duckdb_type, 'decodable': c.decodable, "
		"'not_stored': c.is_computed AND NOT c.decodable AND contains(c.reason, 'not persisted')}), row_count, "
		"partitioning.column_id, partitioning.parameter_type, partitioning.range_right, partitioning.reason, "
		// The boundaries counted in BoundaryUnitOf's units; one TRY_CAST cannot read is NULL.
		"list_transform(partitioning.boundaries, lambda b: CASE WHEN partitioning.parameter_type = 'date' THEN "
		"epoch_us(CAST(TRY_CAST(b AS DATE) AS TIMESTAMP)) // 86400000000 WHEN partitioning.parameter_type LIKE "
		"'datetimeoffset%' THEN epoch_us(TRY_CAST(b AS TIMESTAMPTZ)) WHEN partitioning.parameter_type = "
		"'datetime2(7)' THEN epoch_ns(TRY_CAST(b AS TIMESTAMP_NS)) // 100 "
		"WHEN partitioning.parameter_type LIKE '%datetime%' THEN epoch_us(TRY_CAST(b AS TIMESTAMP)) WHEN "
		"partitioning.parameter_type LIKE '%int' THEN TRY_CAST(b AS BIGINT) END), shape, rows_left_out FROM "
		"mssql_backup_tables(" +
		Str(source) + at + " WHERE type = 'U' AND NOT is_ms_shipped AND " + where + " ORDER BY object_id");
	std::vector<SourceTable> tables;
	std::map<int32_t, size_t> by_id;
	for (const auto &row : rows) {
		SourceTable t;
		t.object_id = Int(row[0]);
		t.schema_name = Text(row[1]);
		t.table_name = Text(row[2]);
		auto reading = recovery ? ReadingOf(Text(row[3])) : TableReading::RECOVERED;
		if (recovery && !Bool(row[4]) && StringUtil::Contains(Text(row[5]), CATALOG_NOT_RECOVERED)) {
			// Its own pages may be exact: recovery failed on a catalog table that describes it (a clustered
			// columnstore's syscsrowgroups), which the copy may still read.
			reading = TableReading::AS_COPIED;
		}
		if (Bool(row[14])) {
			// Spec 101 E11: the lake's table is not made what a backup that leaves out some of its rows holds -- they
			// would read as deleted, its values stored elsewhere as NULL. Asked before the unrecoverable policy: such a
			// table is unrecoverable at a log backup's version for its left-out file alone.
			t.unreadable = "not whole in this backup" + (row[5].IsNull() ? std::string() : ": " + Text(row[5]));
		} else if (reading == TableReading::AS_COPIED) {
			t.unrecoverable = true;
			t.as_copied = true;
			t.reason = row[5].IsNull() ? Text(row[3]) : Text(row[5]);
		} else if (!Bool(row[4])) {
			// A table the scan does not read at all: skipped, named, whatever the unrecoverable policy.
			t.unreadable = row[5].IsNull() ? std::string("the scan does not read it") : Text(row[5]);
		} else if (reading == TableReading::IN_DOUBT) {
			t.unrecoverable = true;
			t.reason = UNKNOWN_STATE;
		}
		for (const auto &child : ListValue::GetChildren(row[6])) {
			const auto &f = StructValue::GetChildren(child);
			SourceColumn c;
			c.column_id = Int(f[0]);
			c.name = Text(f[1]);
			c.duckdb_name = Text(f[2]);
			c.lake_name = c.duckdb_name;
			c.sql_type = Text(f[3]);
			c.max_length = Int(f[4]);
			c.precision = Int(f[5]);
			c.scale = Int(f[6]);
			c.collation = Text(f[7]);
			c.code_page = Int(f[8]);
			c.is_nullable = Bool(f[9]);
			c.is_identity = Bool(f[10]);
			c.is_computed = Bool(f[11]);
			c.duckdb_type = Text(f[12]);
			if (!Bool(f[13])) {
				// A column the scan does not read (a column set, computed from the sparse columns): not in the
				// table's catalog entry, nor in the lake; the registry records it with no lake type.
				if (Bool(f[14])) {
					t.not_stored.emplace_back(c.column_id, c.name);
				}
				t.omitted.push_back(std::move(c));
				continue;
			}
			c.lake_type = LakeTypeOf(c.duckdb_type, c.crs);
			if (c.sql_type == "json") {
				c.lake_type = json_variant ? "VARIANT" : "VARCHAR";	 // the lake's json_type, whatever json_as read
			}
			t.columns.push_back(std::move(c));
		}
		t.row_count = row[7].IsNull() || Text(row[13]) == "columnstore" ? -1 : row[7].GetValue<int64_t>();
		if (!row[8].IsNull()) {
			t.partitioned = true;
			t.partition_column_id = Int(row[8]);
			t.partitions_unread = Text(row[11]);
			t.partition_transforms = TransformsOf(row[9], row[10], row[12]);
		}
		// mssql_backup_table_changes adds these to a table's own columns, and a keyless table's lake form adds
		// _mssql_rid: a column of the source so named would be listed twice.
		for (const auto &c : t.columns) {
			const auto lower = StringUtil::Lower(c.duckdb_name);
			if (lower == "change_type" || lower == "_mssql_rid" || lower == "_mssql_old_rid" ||
				lower == "_mssql_cause") {
				t.unreadable = "its column " + c.duckdb_name +
							   " is named as a column the change feed adds (change_type, _mssql_rid, _mssql_old_rid, "
							   "_mssql_cause): not applied";
			}
		}
		by_id[t.object_id] = tables.size();
		tables.push_back(std::move(t));
	}
	if (tables.empty()) {
		return tables;
	}
	// D4's key (is_row_key) and the clustered rowstore index, for D12's sort.
	const auto indexes = session.Query(
		"SELECT object_id, is_row_key, type = 'clustered', list_transform(key_columns, lambda k: {'column_id': "
		"k.column_id, 'name': k.name, 'duckdb_name': k.duckdb_name, 'is_descending': k.is_descending}) FROM "
		"mssql_backup_indexes(" +
		Str(source) + at + " WHERE is_row_key OR type = 'clustered'");
	for (const auto &row : indexes) {
		auto found = by_id.find(Int(row[0]));
		if (found == by_id.end()) {
			continue;
		}
		auto &t = tables[found->second];
		if (Bool(row[1])) {
			t.key = KeyColumns(row[3]);
		}
		if (Bool(row[2]) && t.sorting.empty()) {
			std::vector<std::pair<int32_t, bool>> sort;
			bool orders = true;
			for (const auto &k : ListValue::GetChildren(row[3])) {
				const auto &f = StructValue::GetChildren(k);
				const auto id = Int(f[0]);
				const SourceColumn *column = nullptr;
				for (const auto &c : t.columns) {
					if (c.column_id == id) {
						column = &c;
					}
				}
				if (!column || column->duckdb_type == "BLOB" || !OrdersLikeDuckDB(column->sql_type)) {
					// A BLOB: a column under Always Encrypted, ordered by its ciphertext whatever its sql_type.
					orders = false;
					break;
				}
				sort.emplace_back(id, Bool(f[3]));
			}
			if (orders && !sort.empty()) {
				t.sort_key = std::move(sort);
				t.layout_reason = PROPOSED_SORT;
				SettleNames(t);
			}
		}
	}
	return tables;
}

std::vector<SourceTable> ReadSourceTables(ApplySession &session, const std::string &source, int64_t version,
										  const TableScope &scope, bool json_variant, bool as_read, bool log_version) {
	auto tables = ReadTables(session, source, version, ScopeFilter(scope), json_variant, true);
	if (!as_read) {
		return tables;
	}
	std::string ids;
	for (auto &t : tables) {
		if (t.unrecoverable && !t.as_copied) {
			t.unrecoverable = false;
			t.as_read = true;
		} else if (t.unrecoverable && log_version) {
			t.reason +=
				"; a log backup's version is not read as it is: the pages copied are its full's or differential's";
		} else if (t.unrecoverable) {
			ids += (ids.empty() ? "" : ", ") + std::to_string(t.object_id);
		}
	}
	if (ids.empty()) {
		return tables;
	}
	std::map<int32_t, SourceTable> copies;
	for (auto &t : ReadTables(session, source, version, "object_id IN (" + ids + ")", json_variant, false)) {
		copies.emplace(t.object_id, std::move(t));
	}
	for (auto &t : tables) {
		if (!t.unrecoverable) {
			continue;
		}
		auto found = copies.find(t.object_id);
		if (found == copies.end()) {
			t.reason += "; made after the backup copied its catalog: there is no copy to read as it is";
			continue;
		}
		// Its columns and key as the copied pages have them; its name is the version's, as every other table's.
		auto copy = std::move(found->second);
		copy.copy_schema = std::move(copy.schema_name);
		copy.copy_name = std::move(copy.table_name);
		copy.schema_name = t.schema_name;
		copy.table_name = t.table_name;
		copy.reason = std::move(t.reason);
		copy.as_copied = true;
		copy.as_read = true;
		t = std::move(copy);
	}
	return tables;
}

std::vector<RegisteredTable> ReadRegisteredTables(ApplySession &session, const LakeTarget &lake, bool layouts) {
	std::vector<RegisteredTable> tables;
	const auto rows = session.Query(
		"SELECT object_id, schema_name, table_name, lake_schema, lake_table, mode, key_columns, "
		"applied_backup_set::VARCHAR, status, sorting, partitioning, layout_reason, retain_column, "
		"retain_older_than, keep_history, history_table, history_since::VARCHAR, as_read FROM " +
		RegistryTable(lake, "tables") + " ORDER BY object_id");
	const auto present = session.LakeNames(lake, false);
	std::map<int32_t, size_t> by_id;
	for (const auto &row : rows) {
		RegisteredTable t;
		t.object_id = Int(row[0]);
		t.schema_name = Text(row[1]);
		t.table_name = Text(row[2]);
		t.lake_schema = Text(row[3]);
		t.lake_table = Text(row[4]);
		t.mode.mode = Text(row[5]);
		t.mode.retain_column = Text(row[12]);
		t.mode.older_than = Text(row[13]);
		t.key = KeyColumns(row[6]);
		t.applied_backup_set = Text(row[7]);
		t.status = Text(row[8]);
		t.as_read = Bool(row[17]);
		t.sorting = Text(row[9]);
		t.partitioning = Text(row[10]);
		t.layout_reason = Text(row[11]);
		t.history.keep = Bool(row[14]);
		// One no step writes any more may be dropped by hand.
		if ((t.history.keep && t.InLake()) || present.count({t.lake_schema, Text(row[15])})) {
			t.history.lake_table = Text(row[15]);
			t.history.since = Text(row[16]);
		} else {
			t.history.lost = !Text(row[15]).empty();
		}
		by_id[t.object_id] = tables.size();
		tables.push_back(std::move(t));
	}
	const auto columns = session.Query(
		"SELECT object_id, column_id, duckdb_name, duckdb_type, lake_type, sql_type, max_length, "
		"\"precision\", scale, \"collation\", code_page, is_nullable, is_identity, is_computed, crs, note, "
		"lake_name, kept FROM " +
		RegistryTable(lake, "columns") + " ORDER BY object_id, column_id");
	for (const auto &row : columns) {
		auto found = by_id.find(Int(row[0]));
		if (found == by_id.end()) {
			continue;
		}
		auto &t = tables[found->second];
		SourceColumn c;
		c.column_id = Int(row[1]);
		c.duckdb_name = Text(row[2]);
		c.duckdb_type = Text(row[3]);
		c.sql_type = Text(row[5]);
		c.max_length = Int(row[6]);
		c.precision = Int(row[7]);
		c.scale = Int(row[8]);
		c.collation = Text(row[9]);
		c.code_page = Int(row[10]);
		c.is_nullable = Bool(row[11]);
		c.is_identity = Bool(row[12]);
		c.is_computed = Bool(row[13]);
		c.crs = Text(row[14]);
		if (row[4].IsNull()) {
			t.omitted.insert(c.column_id);
		} else {
			auto &columns_of = Bool(row[17]) ? t.kept : t.columns;
			columns_of.push_back(
				{c.column_id, c.duckdb_name, c.duckdb_type, Text(row[4]), Text(row[15]), c.sql_type, Text(row[16])});
		}
		if (Bool(row[17])) {
			continue;
		}
		t.described.push_back(ColumnDescription(c));
	}
	for (const auto &row :
		 session.Query("SELECT object_id, column_id, duckdb_name, lake_type, history_name, kept FROM " +
					   RegistryTable(lake, "history_columns") +
					   " ORDER BY object_id, column_id, "
					   "history_name")) {
		auto found = by_id.find(Int(row[0]));
		if (found == by_id.end() || !tables[found->second].history.Exists()) {
			continue;
		}
		RegisteredColumn c;
		c.column_id = Int(row[1]);
		c.duckdb_name = Text(row[2]);
		c.lake_type = Text(row[3]);
		c.lake_name = Text(row[4]);
		auto &history = tables[found->second].history;
		(Bool(row[5]) ? history.kept : history.columns).push_back(std::move(c));
	}
	if (layouts) {
		ReadLakeLayouts(session, lake, tables);
	}
	return tables;
}

bool HoldsDates(const std::string &type) {
	return type == "DATE" || StringUtil::StartsWith(type, "TIMESTAMP");
}

std::vector<ColumnTypes> SourceColumnTypes(ApplySession &session, const std::string &source, int64_t version,
										   const TableScope &scope) {
	std::vector<ColumnTypes> tables;
	for (const auto &row : session.Query(
			 "SELECT object_id, schema_name || '.' || table_name, list_transform(list_filter(columns, lambda c: "
			 "c.decodable), lambda c: [c.duckdb_name, c.duckdb_type, c.sql_type]) FROM mssql_backup_tables(" +
			 Str(source) + ", version := " + std::to_string(version) +
			 ", recovery := true) WHERE type = 'U' AND NOT is_ms_shipped AND " + ScopeFilter(scope))) {
		ColumnTypes table;
		table.object_id = Int(row[0]);
		table.name = StringUtil::Lower(Text(row[1]));
		if (!row[2].IsNull()) {
			for (const auto &c : ListValue::GetChildren(row[2])) {
				const auto &column = ListValue::GetChildren(c);
				table.types[StringUtil::Lower(Text(column[0]))] =
					HoldsDates(Text(column[1])) ? std::string() : Text(column[2]);
			}
		}
		tables.push_back(std::move(table));
	}
	return tables;
}

std::map<int32_t, ChangedTable> ReadChangedTables(ApplySession &session, const std::string &source, int64_t from,
												  int64_t to, const std::vector<RegisteredTable> &registered) {
	// D4's kept key: the registry's, given to the feed, which names a key change against it.
	std::string keys;
	for (const auto &t : registered) {
		if (t.status != "live" || t.key.empty()) {
			continue;
		}
		std::string ids;
		for (const auto &k : t.key) {
			ids += (ids.empty() ? "" : ", ") + std::to_string(k.column_id);
		}
		keys += (keys.empty() ? "" : ", ") + std::to_string(t.object_id) + ": [" + ids + "]";
	}
	const auto rows = session.Query(
		"SELECT object_id, row_changes, schema_events, status, reason FROM mssql_backup_changed_tables(" + Str(source) +
		", start_version := " + std::to_string(from) + ", end_version := " + std::to_string(to) + ", recovery := true" +
		(keys.empty() ? std::string() : ", keys := MAP {" + keys + "}::MAP(INTEGER, INTEGER[])") +
		") WHERE NOT is_ms_shipped");
	std::map<int32_t, ChangedTable> changed;
	for (const auto &row : rows) {
		ChangedTable c;
		c.object_id = Int(row[0]);
		c.row_changes = Bool(row[1]);
		if (!row[2].IsNull()) {
			for (const auto &e : ListValue::GetChildren(row[2])) {
				c.events.push_back(Text(e));
			}
		}
		const auto status = Text(row[3]);
		const auto reading = ReadingOf(status);
		c.unrecoverable = reading != TableReading::RECOVERED;
		c.reason = Text(row[4]);
		if (reading == TableReading::IN_DOUBT) {
			// The listing says why: aborted transactions, or a file the backup leaves out (spec 101 E11).
			c.reason = c.reason.empty() ? std::string(UNKNOWN_STATE) : c.reason;
		}
		changed[c.object_id] = std::move(c);
	}
	return changed;
}

std::vector<SourceView> Views(const ApplyRows &rows) {
	std::vector<SourceView> views;
	for (const auto &row : rows) {
		SourceView v;
		v.object_id = Int(row[0]);
		v.schema_name = Text(row[1]);
		v.view_name = Text(row[2]);
		v.definition = Text(row[3]);
		v.is_encrypted = Bool(row[4]);
		v.reason = Text(row[5]);
		views.push_back(std::move(v));
	}
	return views;
}

std::vector<SourceView> ReadSourceViews(ApplySession &session, const std::string &source, int64_t version,
										const TableScope &scope) {
	return Views(session.Query(
		"SELECT object_id, schema_name, table_name, definition, is_encrypted, reason FROM (SELECT *, view_name AS "
		"table_name FROM mssql_backup_views(" +
		Str(source) + ", version := " + std::to_string(version) +
		", recovery := true)) WHERE object_id > 0 AND schema_name <> 'sys' AND " + ScopeFilter(scope) +
		" ORDER BY object_id"));
}

std::vector<SourceView> ReadRegisteredViews(ApplySession &session, const LakeTarget &lake) {
	return Views(session.Query("SELECT object_id, schema_name, view_name, definition, is_encrypted, reason FROM " +
							   RegistryTable(lake, "views") + " ORDER BY object_id"));
}

std::vector<std::string> ViewsSql(const LakeTarget &lake, const std::vector<SourceView> &was,
								  const std::vector<SourceView> &now) {
	std::string gone;
	for (const auto &w : was) {
		if (std::find(now.begin(), now.end(), w) == now.end()) {
			gone += (gone.empty() ? "" : ", ") + std::to_string(w.object_id);
		}
	}
	std::string rows;
	auto nullable = [](const std::string &text) { return text.empty() ? std::string("NULL") : Str(text); };
	for (const auto &n : now) {
		if (std::find(was.begin(), was.end(), n) == was.end()) {
			rows += (rows.empty() ? "(" : ", (") + std::to_string(n.object_id) + ", " + Str(n.schema_name) + ", " +
					Str(n.view_name) + ", " + nullable(n.definition) + ", " + (n.is_encrypted ? "true" : "false") +
					", " + nullable(n.reason) + ")";
		}
	}
	std::vector<std::string> sql;
	if (!gone.empty()) {
		sql.push_back("DELETE FROM " + RegistryTable(lake, "views") + " WHERE object_id IN (" + gone + ")");
	}
	if (!rows.empty()) {
		sql.push_back("INSERT INTO " + RegistryTable(lake, "views") +
					  " (object_id, schema_name, view_name, definition, is_encrypted, reason) VALUES " + rows);
	}
	return sql;
}

std::string LakeTableName(const LakeTarget &lake, const std::string &schema, const std::string &table) {
	return lake.Schema(schema) + "." + Id(table);
}

std::vector<std::string> CreateSql(const LakeTarget &lake, const SourceTable &table) {
	std::vector<std::string> sql;
	const auto name =
		LakeTableName(lake, table.schema_name, table.lake_table.empty() ? table.table_name : table.lake_table);
	sql.push_back("CREATE SCHEMA IF NOT EXISTS " + lake.Schema(table.schema_name));
	std::string create = "CREATE TABLE " + name + " (";
	for (size_t i = 0; i < table.columns.size(); i++) {
		create += (i ? ", " : "") + Id(table.columns[i].lake_name) + " " + table.columns[i].lake_type;
	}
	if (table.key.empty()) {
		create += std::string(table.columns.empty() ? "" : ", ") + "_mssql_rid BLOB";
	}
	if (table.mode.Archives()) {
		create += std::string(", ") + DELETED_AT + " TIMESTAMP";
	}
	create += ")";
	for (size_t i = 0; i < table.lake_options.size(); i++) {
		create += (i ? ", " : " WITH (") + Str(table.lake_options[i].first) + " = " + Str(table.lake_options[i].second);
	}
	sql.push_back(create + (table.lake_options.empty() ? "" : ")"));
	if (!table.sorting.empty()) {
		sql.push_back("ALTER TABLE " + name + " SET SORTED BY (" + table.sorting + ")");
	}
	if (!table.partitioning.empty()) {
		sql.push_back("ALTER TABLE " + name + " SET PARTITIONED BY (" + table.partitioning + ")");
	}
	return sql;
}

std::string LoadSql(const std::string &name, const std::string &source, int64_t version, const SourceTable &table) {
	std::string select = LakeSelectList(table, "s");
	if (table.key.empty()) {
		select += std::string(table.columns.empty() ? "" : ", ") + "s._mssql_rid";
	}
	return "INSERT INTO " + name + " (" + JoinIds(LakeColumnNames(table)) + ") SELECT " + select + " FROM " +
		   SourceRowsAt(source, table, version);
}

std::vector<std::string> CreateAndLoadSql(const LakeTarget &lake, const std::string &source, int64_t version,
										  const SourceTable &table) {
	auto sql = CreateSql(lake, table);
	sql.push_back(
		LoadSql(LakeTableName(lake, table.schema_name, table.lake_table.empty() ? table.table_name : table.lake_table),
				source, version, table));
	return sql;
}

std::vector<std::string> ReloadSql(const LakeTarget &lake, const std::string &source, int64_t version,
								   const SourceTable &table, const RegisteredTable &registered, const HistoryLog *log) {
	const auto name = LakeTableName(lake, registered.lake_schema, registered.lake_table);
	std::string select = LakeSelectList(table, "s");
	if (table.key.empty()) {
		select += std::string(table.columns.empty() ? "" : ", ") + "s._mssql_rid";
	}
	std::vector<std::string> sql;
	if (log) {
		sql.push_back(log->Removed("delete", log->compared, name + " AS l WHERE true" + AndLive(table, "l")));
		sql.push_back(log->Added("insert", log->compared, table, LakeSelectList(table, "s"),
								 SourceRowsAt(source, table, version)));
	}
	if (table.mode.Archives()) {
		for (auto &s : RemoveRowsSql(name, table, "true", false)) {
			sql.push_back(std::move(s));
		}
	} else {
		sql.push_back("DELETE FROM " + name);
	}
	sql.push_back("INSERT INTO " + name + " (" + JoinIds(LakeColumnNames(table)) + ") SELECT " + select + " FROM " +
				  SourceRowsAt(source, table, version));
	return sql;
}

std::vector<std::string> RowChangesSql(const LakeTarget &lake, const std::string &source, int64_t from, int64_t to,
									   const SourceTable &table, const RegisteredTable &registered,
									   const HistoryLog *log) {
	std::vector<std::string> sql;
	const auto name = LakeTableName(lake, registered.lake_schema, registered.lake_table);
	const auto changes = Id(CHANGES_TABLE);
	const bool keyless = table.key.empty();
	sql.push_back("CREATE OR REPLACE TEMP TABLE " + changes + " AS SELECT * FROM " +
				  ChangesCall(source, from, to, table, keyless));
	if (log) {
		for (auto &s : LogRowChangesSql(name, table, *log)) {
			sql.push_back(std::move(s));
		}
	}
	std::string set;
	std::string insert_values;
	for (const auto &c : table.columns) {
		set += (set.empty() ? "" : ", ") + Id(c.lake_name) + " = " + Column("s", c.lake_name);
		insert_values += (insert_values.empty() ? "" : ", ") + Column("s", c.lake_name);
	}
	auto remove = [&](const std::string &condition, bool judged) {
		for (auto &s : RemoveRowsSql(name, table, condition, judged)) {
			sql.push_back(std::move(s));
		}
	};
	if (keyless) {
		// D4 (c): by rid. The deletes (a TRUNCATE's or a SWITCH OUT's rows among them), then the updates at their rid
		// and the moves at their old rid (rid_moves), which take the new rid, and the inserts.
		const auto deleted = "l._mssql_rid IN (SELECT _mssql_rid FROM " + changes + " WHERE change_type = 'delete'";
		if (table.mode.mode == "retain") {
			remove(deleted + " AND _mssql_cause IS NOT NULL)", false);
			remove(deleted + " AND _mssql_cause IS NULL)", true);
		} else {
			remove(deleted + ")", true);
		}
		set += std::string(set.empty() ? "" : ", ") + "_mssql_rid = s._mssql_rid";
		insert_values += std::string(insert_values.empty() ? "" : ", ") + "s._mssql_rid";
		const auto select = LakeSelectList(table, "c");
		const auto sep = std::string(select.empty() ? "" : ", ");
		sql.push_back("MERGE INTO " + name + " AS l USING (SELECT " + select + sep +
					  "c._mssql_rid, coalesce(c._mssql_old_rid, c._mssql_rid) AS __mssql_match FROM " + changes +
					  " AS c WHERE c.change_type = 'update_postimage' UNION ALL SELECT " + select + sep +
					  "c._mssql_rid, NULL::BLOB FROM " + changes +
					  " AS c WHERE c.change_type = 'insert') AS s ON l._mssql_rid = s.__mssql_match" +
					  AndLive(table, "l") + " WHEN MATCHED AND (" + ValuesDiffer(table, "l", "s") +
					  " OR l._mssql_rid IS DISTINCT FROM s._mssql_rid) THEN UPDATE SET " + set +
					  " WHEN NOT MATCHED THEN INSERT (" + JoinIds(LakeColumnNames(table)) + ") VALUES (" +
					  insert_values + ")");
	} else {
		// D3 by D4's key: the rows a TRUNCATE or a SWITCH OUT removed deleted first (a key of Q's there is then an
		// insert); the keys removed and not added again; one MERGE of the added rows, an update only where values
		// differ (a REBUILD's rows touch nothing).
		remove("EXISTS (SELECT 1 FROM " + changes + " AS c WHERE c." + REMOVED +
				   " AND c._mssql_cause IS NOT NULL AND " +
				   KeyMatch(table.key, "l", "c", NamesOf::LAKE, NamesOf::SOURCE) + ")",
			   false);
		remove("EXISTS (SELECT 1 FROM " + changes + " AS c WHERE c." + REMOVED + " AND c._mssql_cause IS NULL AND " +
				   KeyMatch(table.key, "l", "c", NamesOf::LAKE, NamesOf::SOURCE) + ") AND NOT EXISTS (SELECT 1 FROM " +
				   changes + " AS a WHERE a." + ADDED + " AND " +
				   KeyMatch(table.key, "l", "a", NamesOf::LAKE, NamesOf::SOURCE) + ")",
			   true);
		sql.push_back("MERGE INTO " + name + " AS l USING (SELECT " + LakeSelectList(table, "c") + " FROM " + changes +
					  " AS c WHERE c." + ADDED + ") AS s ON " + KeyMatch(table.key, "l", "s") + AndLive(table, "l") +
					  " WHEN MATCHED AND " + ValuesDiffer(table, "l", "s") + " THEN UPDATE SET " + set +
					  " WHEN NOT MATCHED THEN INSERT (" + JoinIds(LakeColumnNames(table)) + ") VALUES (" +
					  insert_values + ")");
	}
	sql.push_back("DROP TABLE " + changes);
	return sql;
}

std::string RowCountsSql(const SourceTable &table, const RegisteredTable &) {
	const auto changes = Id(CHANGES_TABLE);
	if (table.key.empty()) {
		return "SELECT count(*) FILTER (WHERE a.change_type = 'insert'), count(*) FILTER (WHERE a.change_type = "
			   "'update_postimage' AND " +
			   ValuesDiffer(table, "a", "r", NamesOf::SOURCE) + "), (SELECT count(*) FROM " + changes +
			   " WHERE change_type = 'delete') FROM " + changes + " AS a LEFT JOIN " + changes +
			   " AS r ON r.change_type = 'update_preimage' AND a.change_type = 'update_postimage' AND r._mssql_rid = "
			   "coalesce(a._mssql_old_rid, a._mssql_rid) WHERE a.change_type IN ('insert', 'update_postimage')";
	}
	const auto removed = "(SELECT * FROM " + changes + " WHERE " + REMOVED + " AND _mssql_cause IS NULL)";
	const auto added = "(SELECT * FROM " + changes + " WHERE " + ADDED + ")";
	return "SELECT (SELECT count(*) FROM " + added + " AS a WHERE NOT EXISTS (SELECT 1 FROM " + removed +
		   " AS r WHERE " + KeyMatch(table.key, "a", "r", NamesOf::SOURCE, NamesOf::SOURCE) +
		   ")), (SELECT count(*) FROM " + added + " AS a JOIN " + removed + " AS r ON " +
		   KeyMatch(table.key, "a", "r", NamesOf::SOURCE, NamesOf::SOURCE) + " WHERE " +
		   ValuesDiffer(table, "a", "r", NamesOf::SOURCE) + "), (SELECT count(*) FROM " + removed +
		   " AS r WHERE NOT EXISTS (SELECT 1 FROM " + added + " AS a WHERE " +
		   KeyMatch(table.key, "a", "r", NamesOf::SOURCE, NamesOf::SOURCE) + ")) + (SELECT count(*) FROM " + changes +
		   " WHERE " + REMOVED + " AND _mssql_cause IS NOT NULL)";
}

std::string ColumnDescription(const SourceColumn &c) {
	return std::to_string(c.column_id) + "|" + c.duckdb_name + "|" + c.duckdb_type + "|" + c.sql_type + "|" +
		   std::to_string(c.max_length) + "|" + std::to_string(c.precision) + "|" + std::to_string(c.scale) + "|" +
		   c.collation + "|" + std::to_string(c.code_page) + "|" + (c.is_nullable ? "1" : "0") +
		   (c.is_identity ? "1" : "0") + (c.is_computed ? "1" : "0") + "|" + c.crs;
}

std::vector<std::string> RegisterTableSql(const LakeTarget &lake, const SourceTable &table,
										  const std::string &backup_set, const std::string &lake_schema,
										  const std::string &lake_table) {
	std::vector<std::string> sql;
	const auto id = std::to_string(table.object_id);
	sql.push_back("DELETE FROM " + RegistryTable(lake, "tables") + " WHERE object_id = " + id);
	sql.push_back("DELETE FROM " + RegistryTable(lake, "columns") + " WHERE object_id = " + id);
	std::string key = "[";
	for (size_t i = 0; i < table.key.size(); i++) {
		key += std::string(i ? ", " : "") + "{'column_id': " + std::to_string(table.key[i].column_id) +
			   ", 'name': " + Str(table.key[i].name) + ", 'duckdb_name': " + Str(table.key[i].duckdb_name) + "}";
	}
	key += "]::STRUCT(column_id INTEGER, \"name\" VARCHAR, duckdb_name VARCHAR)[]";
	auto nullable = [](const std::string &text) { return text.empty() ? std::string("NULL") : Str(text); };
	sql.push_back("INSERT INTO " + RegistryTable(lake, "tables") +
				  " (object_id, schema_name, table_name, lake_schema, lake_table, mode, keep_history, key_columns, "
				  "applied_backup_set, status, as_read, sorting, partitioning, layout_reason, reason, retain_column, "
				  "retain_older_than, history_table, history_since) VALUES (" +
				  id + ", " + Str(table.schema_name) + ", " + Str(table.table_name) + ", " + Str(lake_schema) + ", " +
				  Str(lake_table) + ", " + Str(table.mode.mode) + (table.history.keep ? ", true, " : ", false, ") +
				  key + ", " + (backup_set.empty() ? std::string("NULL") : Str(backup_set) + "::UUID") + ", 'live', " +
				  (table.as_read ? "true" : "false") + ", " + nullable(table.sorting) + ", " +
				  nullable(table.partitioning) + ", " + nullable(table.layout_reason) + ", " +
				  (table.as_read ? nullable(table.reason) : "NULL") + ", " + nullable(table.mode.retain_column) + ", " +
				  nullable(table.mode.older_than) + ", " + nullable(table.history.lake_table) + ", " +
				  (table.history.since.empty() ? std::string("NULL") : Str(table.history.since) + "::TIMESTAMP") + ")");
	for (auto &s : RegisterHistorySql(lake, table.object_id, table.history)) {
		sql.push_back(std::move(s));
	}
	std::vector<const SourceColumn *> all;
	for (const auto &c : table.columns) {
		all.push_back(&c);
	}
	for (const auto &c : table.omitted) {
		all.push_back(&c);
	}
	if (!table.kept.empty()) {
		std::string insert = "INSERT INTO " + RegistryTable(lake, "columns") +
							 " (object_id, column_id, name, duckdb_name, sql_type, duckdb_type, lake_type, note, "
							 "lake_name, kept) VALUES ";
		for (size_t i = 0; i < table.kept.size(); i++) {
			const auto &c = table.kept[i];
			insert += std::string(i ? ", " : "") + "(" + id + ", " + std::to_string(c.column_id) + ", " +
					  Str(c.duckdb_name) + ", " + Str(c.duckdb_name) + ", " + Str(c.sql_type) + ", " +
					  Str(c.duckdb_type) + ", " + Str(c.lake_type) + ", " + nullable(c.note) + ", " + Str(c.lake_name) +
					  ", true)";
		}
		sql.push_back(insert);
	}
	if (!all.empty()) {
		std::string insert = "INSERT INTO " + RegistryTable(lake, "columns") +
							 " (object_id, column_id, name, duckdb_name, sql_type, max_length, \"precision\", scale, "
							 "\"collation\", code_page, is_nullable, is_identity, is_computed, duckdb_type, lake_type, "
							 "crs, note, lake_name, kept) VALUES ";
		for (size_t i = 0; i < all.size(); i++) {
			const auto &c = *all[i];
			insert += std::string(i ? ", " : "") + "(" + id + ", " + std::to_string(c.column_id) + ", " + Str(c.name) +
					  ", " + Str(c.duckdb_name) + ", " + Str(c.sql_type) + ", " + std::to_string(c.max_length) + ", " +
					  std::to_string(c.precision) + ", " + std::to_string(c.scale) + ", " + nullable(c.collation) +
					  ", " + (c.code_page ? std::to_string(c.code_page) : std::string("NULL")) + ", " +
					  (c.is_nullable ? "true" : "false") + ", " + (c.is_identity ? "true" : "false") + ", " +
					  (c.is_computed ? "true" : "false") + ", " + Str(c.duckdb_type) + ", " + nullable(c.lake_type) +
					  ", " + nullable(c.crs) + ", " + nullable(c.note) + ", " +
					  (c.lake_type.empty() ? std::string("NULL") : Str(c.lake_name)) + ", false)";
		}
		sql.push_back(insert);
	}
	return sql;
}

std::string SetTableStateSql(const LakeTarget &lake, int32_t object_id, const std::string &backup_set,
							 const std::string &status) {
	return "UPDATE " + RegistryTable(lake, "tables") +
		   " SET applied_backup_set = " + (backup_set.empty() ? std::string("NULL") : Str(backup_set) + "::UUID") +
		   ", status = " + Str(status) + (status == "live" ? "" : ", as_read = false, reason = NULL") +
		   " WHERE object_id = " + std::to_string(object_id);
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
