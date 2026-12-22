//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_evolve.cpp
//
// Spec 089 PR 2c: D5's DDL of a lake table and D7's comparison of its rows, as SQL. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_apply_evolve.hpp"

#include <functional>

#include "backup/backup_apply_sql.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

constexpr const char *PAIRS_TABLE = "__mssql_apply_pairs";
constexpr const char *RID = "_mssql_rid";

std::string At(int64_t version) {
	return " AT (VERSION => " + std::to_string(version) + ")";
}

//! `table` cut to the columns of `ids`.
SourceTable Only(const SourceTable &table, const std::function<bool(const SourceColumn &)> &keep) {
	auto cut = table;
	cut.columns.clear();
	for (const auto &c : table.columns) {
		if (keep(c)) {
			cut.columns.push_back(c);
		}
	}
	return cut;
}

//! A lake type DuckLake may change in place, from its text: a number, a boolean, a date or a timestamp; else INVALID
//! (T7: no change to or from a string or BLOB, and none of a nested type is asked for).
LogicalType ScalarType(const std::string &text) {
	const auto paren = text.find('(');
	if (paren != std::string::npos) {
		const auto comma = text.find(',', paren);
		if (!StringUtil::StartsWith(text, "DECIMAL(") || comma == std::string::npos || text.back() != ')') {
			return LogicalType(LogicalTypeId::INVALID);
		}
		return LogicalType::DECIMAL(static_cast<uint8_t>(std::stoi(text.substr(paren + 1, comma - paren - 1))),
									static_cast<uint8_t>(std::stoi(text.substr(comma + 1))));
	}
	if (text.find('[') != std::string::npos) {
		return LogicalType(LogicalTypeId::INVALID);
	}
	const LogicalType type(TransformStringToLogicalTypeId(text));
	const bool date = type.id() == LogicalTypeId::DATE || type.id() == LogicalTypeId::TIMESTAMP ||
					  type.id() == LogicalTypeId::TIMESTAMP_NS || type.id() == LogicalTypeId::TIMESTAMP_TZ;
	return type.IsNumeric() || type.id() == LogicalTypeId::BOOLEAN || date ? type : LogicalType(LogicalTypeId::INVALID);
}

std::string SetList(const SourceTable &table, const std::string &from) {
	std::string set;
	for (const auto &c : table.columns) {
		set += (set.empty() ? "" : ", ") + Id(c.duckdb_name) + " = " + Column(from, c.duckdb_name);
	}
	return set;
}

}  // namespace

bool PromotesInPlace(const std::string &from, const std::string &to) {
	const auto source = ScalarType(from);
	const auto target = ScalarType(to);
	if (source.id() == LogicalTypeId::INVALID || target.id() == LogicalTypeId::INVALID || source == target ||
		target.id() == LogicalTypeId::TIMESTAMP_TZ || target.id() == LogicalTypeId::TIMESTAMP_NS) {
		return false;
	}
	LogicalType widest;
	return LogicalType::DefaultTryGetMaxLogicalTypeUnchecked(source, target, widest) && widest == target;
}

bool LayoutHolds(const std::string &from, const std::string &to) {
	const auto source = ScalarType(from).id();
	const auto target = ScalarType(to).id();
	const bool dated = source == LogicalTypeId::DATE || source == LogicalTypeId::TIMESTAMP ||
					   source == LogicalTypeId::TIMESTAMP_NS || source == LogicalTypeId::TIMESTAMP_TZ;
	const bool timed = target == LogicalTypeId::TIMESTAMP || target == LogicalTypeId::TIMESTAMP_NS ||
					   target == LogicalTypeId::TIMESTAMP_TZ;
	return from == to || (dated && timed) || PromotesInPlace(from, to);
}

TableEvolution EvolveTable(const std::string &name, const RegisteredTable &registered, const SourceTable &table) {
	TableEvolution e;
	const auto alter = "ALTER TABLE " + name + " ";
	std::vector<std::string> away, to_temporary, renames, types, adds, casts, drops;
	std::set<std::string> held;
	for (const auto &was : registered.columns) {
		held.insert(StringUtil::Lower(was.duckdb_name));
	}
	std::set<std::string> wanted;
	for (const auto &c : table.columns) {
		wanted.insert(StringUtil::Lower(c.duckdb_name));
	}
	auto in_key = [&](int32_t id) {
		for (const auto &k : table.key) {
			if (k.column_id == id) {
				return true;
			}
		}
		return false;
	};
	// Whether a rename takes a name another column still holds: then every rename goes through a temporary name.
	bool crossed = false;
	for (const auto &was : registered.columns) {
		for (const auto &c : table.columns) {
			if (c.column_id == was.column_id && !StringUtil::CIEquals(c.duckdb_name, was.duckdb_name) &&
				held.count(StringUtil::Lower(c.duckdb_name))) {
				crossed = true;
			}
		}
	}
	for (const auto &was : registered.columns) {
		const SourceColumn *now = nullptr;
		for (const auto &c : table.columns) {
			now = c.column_id == was.column_id ? &c : now;
		}
		const bool same_type = now && now->lake_type == was.lake_type;
		const bool promoted = now && !same_type && PromotesInPlace(was.lake_type, now->lake_type);
		if (!now || (!same_type && !promoted)) {
			// Gone, or of a type DuckLake does not change into: dropped last, under another name when its own is taken.
			auto holds = was.duckdb_name;
			if (wanted.count(StringUtil::Lower(was.duckdb_name))) {
				holds = "__mssql_apply_drop_" + std::to_string(was.column_id < 0 ? -was.column_id : was.column_id) +
						(was.column_id < 0 ? "n" : "");
				away.push_back(alter + "RENAME " + Id(was.duckdb_name) + " TO " + Id(holds));
			}
			drops.push_back(alter + "DROP COLUMN " + Id(holds));
			e.dropped.push_back(was.duckdb_name);
			if (now) {
				e.filled.insert(now->column_id);
				adds.push_back(alter + "ADD COLUMN " + Id(now->duckdb_name) + " " + now->lake_type);
				if (in_key(now->column_id)) {
					// Through its text: a cast every pair of types has. A proposal for D7's pairing, not the value.
					casts.push_back("UPDATE " + name + " SET " + Id(now->duckdb_name) + " = TRY_CAST(CAST(" +
									Id(holds) + " AS VARCHAR) AS " + now->lake_type + ") WHERE " + Id(holds) +
									" IS NOT NULL");
					e.converted.insert(now->column_id);
				}
			}
			continue;
		}
		if (now->duckdb_name != was.duckdb_name) {
			if (crossed) {
				const auto temporary = "__mssql_apply_col_" + std::to_string(was.column_id);
				to_temporary.push_back(alter + "RENAME " + Id(was.duckdb_name) + " TO " + Id(temporary));
				renames.push_back(alter + "RENAME " + Id(temporary) + " TO " + Id(now->duckdb_name));
			} else {
				renames.push_back(alter + "RENAME " + Id(was.duckdb_name) + " TO " + Id(now->duckdb_name));
			}
		}
		if (promoted) {
			types.push_back(alter + "ALTER COLUMN " + Id(now->duckdb_name) + " TYPE " + now->lake_type);
		}
		// Of another type at the source, though the lake's be the same (a datetime made a datetime2, a vector of other
		// dimensions): the server converted the values.
		if (promoted || was.duckdb_type != now->duckdb_type || was.sql_type != now->sql_type) {
			e.filled.insert(now->column_id);
			e.converted.insert(now->column_id);
		}
	}
	for (const auto &c : table.columns) {
		bool there = false;
		for (const auto &was : registered.columns) {
			there = there || was.column_id == c.column_id;
		}
		if (!there) {
			adds.push_back(alter + "ADD COLUMN " + Id(c.duckdb_name) + " " + c.lake_type);
			e.filled.insert(c.column_id);
		}
	}
	e.kept_rid = table.key.empty() && registered.key.empty();
	if (table.key.empty() && !registered.key.empty()) {
		adds.push_back(alter + "ADD COLUMN " + RID + " BLOB");
	} else if (!table.key.empty() && registered.key.empty()) {
		drops.push_back(alter + "DROP COLUMN " + RID);
		e.dropped.push_back(RID);
	}
	for (auto *phase : {&away, &to_temporary, &renames, &types, &adds}) {
		for (auto &s : *phase) {
			e.ddl.push_back(std::move(s));
		}
	}
	for (auto *phase : {&casts, &drops}) {
		for (auto &s : *phase) {
			e.last.push_back(std::move(s));
		}
	}
	return e;
}

std::vector<std::string> EvolutionSql(const std::string &name, const TableEvolution &evolution,
									  const SourceTable &table, bool reset_sorting, bool reset_partitioning) {
	std::vector<std::string> sql;
	if (reset_sorting) {
		sql.push_back("ALTER TABLE " + name + " RESET SORTED BY");
	}
	if (reset_partitioning) {
		sql.push_back("ALTER TABLE " + name + " RESET PARTITIONED BY");
	}
	for (const auto &s : evolution.ddl) {
		sql.push_back(s);
	}
	if (reset_sorting && !table.sorting.empty()) {
		sql.push_back("ALTER TABLE " + name + " SET SORTED BY (" + table.sorting + ")");
	}
	if (reset_partitioning && !table.partitioning.empty()) {
		sql.push_back("ALTER TABLE " + name + " SET PARTITIONED BY (" + table.partitioning + ")");
	}
	for (const auto &s : evolution.last) {
		sql.push_back(s);
	}
	return sql;
}

std::set<std::string> LayoutColumns(const std::string &text, bool sorting) {
	std::set<std::string> names;
	if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
		return names;
	}
	std::function<void(const ParsedExpression &)> collect = [&](const ParsedExpression &expr) {
		if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			names.insert(StringUtil::Lower(expr.Cast<ColumnRefExpression>().ColumnNames().back().GetIdentifierName()));
			return;
		}
		ParsedExpressionIterator::EnumerateChildren(expr, collect);
	};
	auto parser = Parser::GetBuiltinParser();
	if (sorting) {
		for (const auto &order : parser.ParseOrderList(text)) {
			collect(*order.expression);
		}
	} else {
		for (const auto &expr : parser.ParseExpressionList(text)) {
			collect(*expr);
		}
	}
	return names;
}

std::vector<std::string> FillSql(const std::string &lake, const std::string &source, int64_t version,
								 const SourceTable &table, const RegisteredTable &registered,
								 const TableEvolution &evolution) {
	if (evolution.filled.empty()) {
		return {};
	}
	const auto filled = Only(table, [&](const SourceColumn &c) { return evolution.filled.count(c.column_id) > 0; });
	std::string match;
	std::string select;
	if (table.key.empty()) {
		match = std::string("l.") + RID + " = s." + RID;
		select = std::string("s.") + RID;
	} else {
		const auto key = Only(table, [&](const SourceColumn &c) {
			for (const auto &k : table.key) {
				if (k.column_id == c.column_id) {
					return evolution.filled.count(c.column_id) == 0;
				}
			}
			return false;
		});
		match = KeyMatch(table.key, "l", "s");
		select = LakeSelectList(key, "s");
	}
	// Columns the lake holds nothing in yet need only the rows with a value.
	std::string where;
	if (evolution.converted.empty()) {
		for (const auto &c : filled.columns) {
			where += (where.empty() ? " WHERE " : " OR ") + Column("s", c.duckdb_name) + " IS NOT NULL";
		}
	}
	return {"MERGE INTO " + LakeTableName(lake, registered.lake_schema, registered.lake_table) +
			" AS l USING (SELECT " + select + (select.empty() ? "" : ", ") + LakeSelectList(filled, "s") + " FROM " +
			SourceTableName(source, table) + " AS s" + At(version) + where + ") AS s ON " + match +
			" WHEN MATCHED AND " + ValuesDiffer(filled, "l", "s") + " THEN UPDATE SET " + SetList(filled, "s")};
}

std::vector<std::string> CompareSql(const std::string &lake, const std::string &source, int64_t version,
									const SourceTable &table, const RegisteredTable &registered,
									const TableEvolution &evolution, bool kept_key) {
	const auto name = LakeTableName(lake, registered.lake_schema, registered.lake_table);
	const auto from = SourceTableName(source, table) + " AS s" + At(version);
	const bool keyless = table.key.empty();
	const auto columns = JoinIds(LakeColumnNames(table));
	const auto values = JoinIds(LakeColumnNames(table), "s");
	if (kept_key && !keyless) {
		return {"DELETE FROM " + name + " AS l WHERE NOT EXISTS (SELECT 1 FROM " + from + " WHERE " +
					KeyMatch(table.key, "l", "s") + ")",
				"MERGE INTO " + name + " AS l USING (SELECT " + LakeSelectList(table, "s") + " FROM " + from +
					") AS s ON " + KeyMatch(table.key, "l", "s") + " WHEN MATCHED AND " +
					ValuesDiffer(table, "l", "s") + " THEN UPDATE SET " + SetList(table, "s") +
					" WHEN NOT MATCHED THEN INSERT (" + columns + ") VALUES (" + values + ")"};
	}
	// The columns a row is told by: those the lake holds values of. A VARIANT is left out: Parquet changes its tags
	// (T7), so equal values can hash apart.
	auto holds = [&](int32_t id) { return !evolution.filled.count(id) || evolution.converted.count(id); };
	const auto told =
		Only(table, [&](const SourceColumn &c) { return holds(c.column_id) && c.lake_type != "VARIANT"; });
	if (told.columns.empty()) {
		return ReloadSql(lake, source, version, table, registered);
	}
	std::string lake_hash, source_hash, key_columns, lake_keys, source_keys;
	for (const auto &c : told.columns) {
		lake_hash += (lake_hash.empty() ? "" : ", ") + Column("t", c.duckdb_name);
		source_hash += (source_hash.empty() ? "" : ", ") + LakeValueExpression(c, "s");
	}
	// The leftovers by the new key, where the lake holds it.
	bool by_key = !keyless;
	for (const auto &k : table.key) {
		by_key = by_key && holds(k.column_id);
	}
	std::string key_match;
	if (by_key) {
		for (size_t i = 0; i < table.key.size(); i++) {
			const auto k = "k" + std::to_string(i);
			for (const auto &c : table.columns) {
				if (c.column_id == table.key[i].column_id) {
					source_keys += ", " + LakeValueExpression(c, "s") + " AS " + k;
				}
			}
			lake_keys += ", " + Column("t", table.key[i].duckdb_name) + " AS " + k;
			key_columns += ", " + k;
			key_match += (i ? " AND l." : "l.") + k + " = s." + k;
		}
	}
	// Equal rows are paired in the order of their rids: a keyless table's keep theirs where they did not move.
	const bool by_rid = keyless && evolution.kept_rid;
	const auto lake_order = by_rid ? std::string(" ORDER BY rid") : std::string();
	const auto lake_rid = by_rid ? std::string(", t.") + RID + " AS rid" : std::string();
	auto pairs = "CREATE OR REPLACE TEMP TABLE " + Id(PAIRS_TABLE) +
				 " AS WITH l AS MATERIALIZED (SELECT lake_row, h, row_number() OVER (PARTITION BY h" + lake_order +
				 ") AS n" + key_columns + (by_rid ? ", rid" : "") + " FROM (SELECT t.rowid AS lake_row, hash(" +
				 lake_hash + ") AS h" + lake_rid + lake_keys + " FROM " + name +
				 " AS t)), s AS MATERIALIZED (SELECT rid, h, row_number() OVER (PARTITION BY h ORDER BY rid) AS n" +
				 key_columns + " FROM (SELECT s." + RID + " AS rid, hash(" + source_hash + ") AS h" + source_keys +
				 " FROM " + from +
				 ")), v AS MATERIALIZED (SELECT l.lake_row, s.rid FROM l JOIN s ON l.h = s.h AND "
				 "l.n = s.n) SELECT lake_row, rid FROM v";
	const std::string left_s =
		" JOIN (SELECT * FROM s WHERE NOT EXISTS (SELECT 1 FROM v WHERE v.rid = s.rid)) AS s ON ";
	const std::string left_l =
		" UNION ALL SELECT l.lake_row, s.rid FROM (SELECT * FROM l WHERE NOT EXISTS (SELECT 1 FROM v WHERE v.lake_row "
		"= "
		"l.lake_row)";
	if (by_key) {
		pairs += left_l + " QUALIFY count(*) OVER (PARTITION BY " + key_columns.substr(2) + ") = 1) AS l" + left_s +
				 key_match;
	} else if (by_rid) {
		pairs += left_l + " QUALIFY count(*) OVER (PARTITION BY rid) = 1) AS l" + left_s + "l.rid = s.rid";
	}
	std::string set = SetList(table, "s");
	std::string differ = ValuesDiffer(table, "l", "s");
	if (keyless) {
		set += std::string(", ") + RID + " = s." + RID;
		differ = "(" + differ + " OR l." + RID + " IS DISTINCT FROM s." + RID + ")";
	}
	return {pairs,
			"DELETE FROM " + name + " AS l WHERE NOT EXISTS (SELECT 1 FROM " + Id(PAIRS_TABLE) +
				" AS p WHERE p.lake_row = l.rowid)",
			"MERGE INTO " + name + " AS l USING (SELECT " + LakeSelectList(table, "s") + ", s." + RID +
				", p.lake_row AS __mssql_lake_row FROM " + from + " LEFT JOIN " + Id(PAIRS_TABLE) +
				" AS p ON p.rid = s." + RID + ") AS s ON l.rowid = s.__mssql_lake_row WHEN MATCHED AND " + differ +
				" THEN UPDATE SET " + set + " WHEN NOT MATCHED THEN INSERT (" + columns + ") VALUES (" + values + ")",
			"DROP TABLE " + Id(PAIRS_TABLE)};
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
