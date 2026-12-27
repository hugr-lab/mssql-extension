//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_evolve.cpp
//
// Spec 089 PR 2c: D5's DDL of a lake table and D7's comparison of its rows, as SQL. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_apply_evolve.hpp"

#include "backup/backup_apply_history.hpp"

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
		set += (set.empty() ? "" : ", ") + Id(c.lake_name) + " = " + Column(from, c.lake_name);
	}
	return set;
}

//! `value`, of lake type `from`, in lake type `to`, as an archived row gets it, and back: a type change rewrites the
//! column only when every value comes back (DQ-49). An instant and a clock are told by UTC, as SQL Server
//! gives a date made a datetimeoffset the offset +00:00 (D5). False: no conversion is tried (a nested or binary type, a
//! boolean's text, an instant's).
bool Convert(const std::string &from, const std::string &to, const std::string &value, std::string &there,
			 std::string &back) {
	auto type_of = [](const std::string &text) {
		const auto coarse = TransformStringToLogicalTypeId(text);
		return coarse == LogicalTypeId::TIMESTAMP_SEC || coarse == LogicalTypeId::TIMESTAMP_MS ? LogicalType(coarse)
																							   : ScalarType(text);
	};
	auto dated = [](const LogicalType &t) {
		return t.id() == LogicalTypeId::DATE || t.id() == LogicalTypeId::TIMESTAMP ||
			   t.id() == LogicalTypeId::TIMESTAMP_NS || t.id() == LogicalTypeId::TIMESTAMP_SEC ||
			   t.id() == LogicalTypeId::TIMESTAMP_MS;
	};
	const auto source = type_of(from);
	const auto target = type_of(to);
	auto known = [](const LogicalType &t, const std::string &text) {
		return t.id() != LogicalTypeId::INVALID || text == "VARCHAR";
	};
	if (!known(source, from) || !known(target, to) ||
		((from == "VARCHAR" || to == "VARCHAR") &&
		 (source.id() == LogicalTypeId::BOOLEAN || target.id() == LogicalTypeId::BOOLEAN))) {
		return false;
	}
	auto instant = [](const std::string &v) {
		return "TRY_CAST(CAST(CAST(" + v + " AS TIMESTAMP) AS VARCHAR) || '+00' AS TIMESTAMPTZ)";
	};
	auto clock = [](const std::string &v) { return "make_timestamp(epoch_us(" + v + "))"; };
	const bool from_instant = source.id() == LogicalTypeId::TIMESTAMP_TZ;
	const bool to_instant = target.id() == LogicalTypeId::TIMESTAMP_TZ;
	if ((from_instant && !dated(target)) || (to_instant && !dated(source))) {
		return false;
	}
	there = to_instant	   ? instant(value)
			: from_instant ? "TRY_CAST(" + clock(value) + " AS " + to + ")"
						   : "TRY_CAST(" + value + " AS " + to + ")";
	back = to_instant	  ? "TRY_CAST(" + clock(there) + " AS " + from + ")"
		   : from_instant ? instant(there)
						  : "TRY_CAST(" + there + " AS " + from + ")";
	return true;
}

//! Whether P's `was`, of lake type `from`, and Q's `now`, of type `to`, are two values: in either type. In the new one
//! alone a value it does not take reads as a NULL of Q's, and one it rounds as the rounded (review of #881).
std::string RetypedDiffers(const std::string &from, const std::string &was, const std::string &to,
						   const std::string &now) {
	std::string was_there, now_back, unused;
	if (Convert(from, to, was, was_there, unused) && Convert(to, from, now, now_back, unused)) {
		return was_there + " IS DISTINCT FROM " + now + " OR " + now_back + " IS DISTINCT FROM " + was;
	}
	// By their text; a bit's is SQL Server's, 1 or 0.
	auto text = [](const std::string &type, const std::string &value) {
		return "CAST(" + (type == "BOOLEAN" ? "CAST(" + value + " AS INTEGER)" : value) + " AS VARCHAR)";
	};
	return text(from, was) + " IS DISTINCT FROM " + text(to, now);
}

//! Whether every row's value of lake column `was` converts to `type` and back (DQ-49): the live rows' too, any of which
//! the step may archive. `planned`: the lake table is not as the plan has it, and is not read.
bool ValuesConvert(ApplySession &session, const std::string &name, const RegisteredColumn &was, const std::string &type,
				   bool planned) {
	const auto value = Column("t", was.lake_name);
	std::string there, back;
	const bool known = Convert(was.lake_type, type, value, there, back);
	if (planned) {
		return known;
	}
	const auto rows = session.Query("SELECT count(*) FROM " + name + " AS t WHERE " + value + " IS NOT NULL" +
									(known ? " AND " + back + " IS DISTINCT FROM " + value : std::string()));
	return rows[0][0].GetValue<int64_t>() == 0;
}

}  // namespace

void AssignLakeNames(ApplySession &session, const std::string &name, const RegisteredTable &registered,
					 SourceTable &table) {
	table.kept.clear();
	for (auto &c : table.columns) {
		c.lake_name = c.duckdb_name;
	}
	if (!table.mode.Archives()) {
		SettleNames(table);
		return;
	}
	table.kept = registered.kept;
	std::set<std::string> taken = {DELETED_AT, RID};
	std::set<int32_t> stays, renamed;
	for (const auto &was : registered.columns) {
		SourceColumn *now = nullptr;
		for (auto &c : table.columns) {
			now = c.column_id == was.column_id ? &c : now;
		}
		if (!now || (now->lake_type != was.lake_type &&
					 (!PromotesInPlace(was.lake_type, now->lake_type) || MayRound(was.lake_type, now->lake_type)) &&
					 !ValuesConvert(session, name, was, now->lake_type, registered.planned))) {
			table.kept.push_back(was);
		} else if (now->duckdb_name == was.duckdb_name) {
			now->lake_name = was.lake_name;
			stays.insert(now->column_id);
		} else {
			renamed.insert(now->column_id);
		}
	}
	for (auto &k : table.kept) {
		if (!StringUtil::CIEquals(k.lake_name, DELETED_AT)) {
			taken.insert(StringUtil::Lower(k.lake_name));
		}
	}
	for (auto &k : table.kept) {
		if (StringUtil::CIEquals(k.lake_name, DELETED_AT)) {
			// The source's own, of a table that mirrored: the archive's has the name now.
			auto used = taken;
			for (const auto &was : registered.columns) {
				used.insert(StringUtil::Lower(was.lake_name));
			}
			k.renamed_from = k.lake_name;
			for (int i = 2; used.count(StringUtil::Lower(k.lake_name)); i++) {
				k.lake_name = k.renamed_from + "__v" + std::to_string(i);
			}
			taken.insert(StringUtil::Lower(k.lake_name));
		}
	}
	for (const auto &c : table.columns) {
		if (stays.count(c.column_id)) {
			taken.insert(StringUtil::Lower(c.lake_name));
		}
	}
	// A rename before a column added: the name the older one had is the newer's second.
	for (const bool renames : {true, false}) {
		for (auto &c : table.columns) {
			if (stays.count(c.column_id) || (renamed.count(c.column_id) > 0) != renames) {
				continue;
			}
			for (int i = 2; !taken.insert(StringUtil::Lower(c.lake_name)).second; i++) {
				c.lake_name = c.duckdb_name + "__v" + std::to_string(i);
			}
		}
	}
	SettleNames(table);
}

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

bool MayRound(const std::string &from, const std::string &to) {
	const auto source = ScalarType(from).id();
	const auto target = ScalarType(to).id();
	return (target == LogicalTypeId::FLOAT || target == LogicalTypeId::DOUBLE) && source != LogicalTypeId::FLOAT &&
		   source != LogicalTypeId::DOUBLE;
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
	std::vector<std::string> away, to_temporary, renames, types, adds, casts, casts_after, drops;
	std::set<std::string> held;
	for (const auto &was : registered.columns) {
		held.insert(StringUtil::Lower(was.lake_name));
	}
	for (const auto &was : registered.kept) {
		held.insert(StringUtil::Lower(was.lake_name));
	}
	std::set<std::string> wanted;
	for (const auto &c : table.columns) {
		wanted.insert(StringUtil::Lower(c.lake_name));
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
			if (c.column_id == was.column_id && !StringUtil::CIEquals(c.lake_name, was.lake_name) &&
				held.count(StringUtil::Lower(c.lake_name))) {
				crossed = true;
			}
		}
	}
	auto kept_as = [&](const RegisteredColumn &was) -> const RegisteredColumn * {
		for (const auto &k : table.kept) {
			if ((k.renamed_from.empty() ? k.lake_name : k.renamed_from) == was.lake_name) {
				return &k;
			}
		}
		return nullptr;
	};
	const bool archives = table.mode.Archives();
	const bool logs = table.history.keep;
	auto drop = [&](const RegisteredColumn &was) {
		// Dropped last, under another name when its own is taken.
		auto holds = was.lake_name;
		if (wanted.count(StringUtil::Lower(holds))) {
			holds = "__mssql_apply_drop_" + std::to_string(drops.size());
			away.push_back(alter + "RENAME " + Id(was.lake_name) + " TO " + Id(holds));
		}
		drops.push_back(alter + "DROP COLUMN " + Id(holds));
		e.dropped.push_back(was.lake_name);
		return holds;
	};
	for (const auto &was : registered.columns) {
		const SourceColumn *now = nullptr;
		for (const auto &c : table.columns) {
			now = c.column_id == was.column_id ? &c : now;
		}
		const bool same_type = now && now->lake_type == was.lake_type;
		const auto *kept = kept_as(was);
		const bool promoted = now && !same_type && !kept && PromotesInPlace(was.lake_type, now->lake_type) &&
							  // A history logs the value the row had: not one rounded in place.
							  (archives || !logs || !MayRound(was.lake_type, now->lake_type));
		const bool judged = archives && was.column_id == table.judged_id;
		if (!now || (!same_type && !promoted)) {
			// Gone, or of a type DuckLake does not change into: dropped, or kept beside the new one (an archive mode).
			if (kept && !kept->renamed_from.empty()) {
				away.push_back(alter + "RENAME " + Id(was.lake_name) + " TO " + Id(kept->lake_name));
			}
			const auto holds = kept ? kept->lake_name : drop(was);
			e.during[was.column_id] = {holds, was.lake_type};
			if (judged) {
				e.judged_column = holds;
				e.judged_type = was.lake_type;
			}
			if (now) {
				e.filled.insert(now->column_id);
				e.made.insert(now->column_id);
				adds.push_back(alter + "ADD COLUMN " + Id(now->lake_name) + " " + now->lake_type);
				if (in_key(now->column_id)) {
					// Through its text: a cast every pair of types has. A proposal for D7's pairing, not the value.
					casts.push_back("UPDATE " + name + " AS l SET " + Id(now->lake_name) + " = TRY_CAST(CAST(" +
									Id(holds) + " AS VARCHAR) AS " + now->lake_type + ") WHERE " + Id(holds) +
									" IS NOT NULL" + AndLive(table, "l"));
					e.converted.insert(now->column_id);
					if (kept) {
						// The proposal is no value of a row the step archived: that is in the column kept.
						casts_after.push_back("UPDATE " + name + " AS l SET " + Id(now->lake_name) +
											  " = NULL WHERE l." + DELETED_AT + " = " + table.archived_at);
					}
				}
				std::string there, back;
				if (!kept && archives && Convert(was.lake_type, now->lake_type, Column("l", holds), there, back)) {
					// The archived rows' own values, those of this step among them, which AssignLakeNames found to
					// convert.
					casts_after.push_back("UPDATE " + name + " AS l SET " + Id(now->lake_name) + " = " + there +
										  " WHERE l." + DELETED_AT + " IS NOT NULL AND " + Column("l", holds) +
										  " IS NOT NULL");
				}
			}
			continue;
		}
		e.during[was.column_id] = {now->lake_name, now->lake_type};
		if (judged) {
			e.judged_column = now->lake_name;
			e.judged_type = now->lake_type;
		}
		if (now->lake_name != was.lake_name) {
			if (crossed) {
				const auto temporary = "__mssql_apply_col_" + std::to_string(was.column_id);
				to_temporary.push_back(alter + "RENAME " + Id(was.lake_name) + " TO " + Id(temporary));
				renames.push_back(alter + "RENAME " + Id(temporary) + " TO " + Id(now->lake_name));
			} else {
				renames.push_back(alter + "RENAME " + Id(was.lake_name) + " TO " + Id(now->lake_name));
			}
		}
		if (promoted) {
			types.push_back(alter + "ALTER COLUMN " + Id(now->lake_name) + " TYPE " + now->lake_type);
		}
		// Of another type at the source, though the lake's be the same (a datetime made a datetime2, a vector of other
		// dimensions): the server converted the values.
		if (promoted || was.duckdb_type != now->duckdb_type || was.sql_type != now->sql_type) {
			e.filled.insert(now->column_id);
			e.converted.insert(now->column_id);
		}
	}
	for (const auto &was : registered.kept) {
		if (!kept_as(was)) {
			drop(was);	// the table mirrors again
		}
	}
	for (const auto &c : table.columns) {
		bool there = false;
		for (const auto &was : registered.columns) {
			there = there || was.column_id == c.column_id;
		}
		if (!there) {
			adds.push_back(alter + "ADD COLUMN " + Id(c.lake_name) + " " + c.lake_type);
			e.filled.insert(c.column_id);
			e.made.insert(c.column_id);
		}
	}
	e.kept_rid = table.key.empty() && registered.key.empty();
	if (table.key.empty() && !registered.key.empty()) {
		adds.push_back(alter + "ADD COLUMN " + RID + " BLOB");
	} else if (!table.key.empty() && registered.key.empty()) {
		drops.push_back(alter + "DROP COLUMN " + RID);
		e.dropped.push_back(RID);
	}
	if (table.mode.Archives() && !registered.mode.Archives()) {
		adds.push_back(alter + "ADD COLUMN " + DELETED_AT + " TIMESTAMP");
	} else if (!table.mode.Archives() && registered.mode.Archives()) {
		// First: the source may have a column of the name.
		e.ddl.push_back("DELETE FROM " + name + " WHERE " + DELETED_AT + " IS NOT NULL");
		e.ddl.push_back(alter + "DROP COLUMN " + DELETED_AT);
		e.dropped.push_back(DELETED_AT);
	}
	for (auto *phase : {&away, &to_temporary, &renames, &types, &adds}) {
		for (auto &s : *phase) {
			e.ddl.push_back(std::move(s));
		}
	}
	for (auto &s : casts) {
		e.last.push_back(std::move(s));
	}
	for (auto &s : casts_after) {
		e.after.push_back(std::move(s));
	}
	for (auto &s : drops) {
		(archives || logs ? e.after : e.last).push_back(std::move(s));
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

std::vector<std::string> FillSql(const LakeTarget &lake, const std::string &source, int64_t version,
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
			SourceRowsAt(source, table, version) + where + ") AS s ON " + match + AndLive(table, "l") +
			" WHEN MATCHED AND " + ValuesDiffer(filled, "l", "s") + " THEN UPDATE SET " + SetList(filled, "s")};
}

//! The live rows of a key after its first, as `l`, to delete whatever the mode: the source holds one of each, so
//! another writer made them, or a load in doubt before a key was read once there (D2). The one with the lowest rowid
//! stays: DuckLake keeps a row's when it changes.
std::string SecondRowsOfKey(const std::string &name, const SourceTable &table) {
	std::string key, order;
	for (const auto &k : table.key) {
		key += (key.empty() ? "" : ", ") + Column("g", k.lake_name);
		order += (order.empty() ? "" : ", ") + Column("t", k.lake_name);
	}
	return name + " AS l WHERE l.rowid IN (SELECT t.rowid FROM " + name + " AS t JOIN (SELECT " + key + " FROM " +
		   name + " AS g WHERE true" + AndLive(table, "g") + " GROUP BY " + key + " HAVING count(*) > 1) AS g ON " +
		   KeyMatch(table.key, "t", "g") + " WHERE true" + AndLive(table, "t") +
		   " QUALIFY row_number() OVER (PARTITION BY " + order + " ORDER BY t.rowid) > 1)";
}

//! Whether a lake row `l` and the source's `s` it is paired with differ: a value, or a keyless table's rid.
static std::string PairDiffers(const SourceTable &table) {
	const auto differ = ValuesDiffer(table, "l", "s");
	return table.key.empty() ? "(" + differ + " OR l." + RID + " IS DISTINCT FROM s." + RID + ")" : differ;
}

//! The statement that makes PAIRS_TABLE (lake_row, rid): the live rows of lake table `name`, each with the source's row
//! (`from`, SourceRowsAt) it is taken for, where there is one (CompareSql's comment). Empty when the lake holds no
//! column to tell a row by.
static std::string PairRowsSql(const std::string &name, const std::string &from, const SourceTable &table,
							   const TableEvolution &evolution, bool same_version) {
	const bool keyless = table.key.empty();
	// The columns a row is told by: those the lake holds values of. A VARIANT is left out: Parquet changes its tags
	// (T7), so equal values can hash apart. Of the version held it is told by its text: a table of nothing else would
	// be loaded again though nothing differs.
	auto holds = [&](int32_t id) { return !evolution.filled.count(id) || evolution.converted.count(id); };
	const auto told = Only(
		table, [&](const SourceColumn &c) { return holds(c.column_id) && (same_version || c.lake_type != "VARIANT"); });
	if (told.columns.empty()) {
		return std::string();
	}
	std::string lake_hash, source_hash, key_columns, lake_keys, source_keys;
	for (const auto &c : told.columns) {
		auto hashed = [&](const std::string &value) {
			return c.lake_type == "VARIANT" ? "CAST(" + value + " AS VARCHAR)" : value;
		};
		lake_hash += (lake_hash.empty() ? "" : ", ") + hashed(Column("t", c.lake_name));
		source_hash += (source_hash.empty() ? "" : ", ") + hashed(LakeValueExpression(c, "s"));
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
			lake_keys += ", " + Column("t", table.key[i].lake_name) + " AS " + k;
			key_columns += ", " + k;
			key_match += (i ? " AND l." : "l.") + k + " = s." + k;
		}
	}
	// Equal rows are paired in the order of their rids: a keyless table's keep theirs where they did not move.
	const bool by_rid = keyless && evolution.kept_rid;
	const auto lake_order = by_rid ? std::string(" ORDER BY rid") : std::string();
	const auto lake_rid = by_rid ? std::string(", t.") + RID + " AS rid" : std::string();
	std::string pairs =
		"CREATE OR REPLACE TEMP TABLE " + Id(PAIRS_TABLE) +
		" AS WITH l AS MATERIALIZED (SELECT lake_row, h, row_number() OVER (PARTITION BY h" + lake_order + ") AS n" +
		key_columns + (by_rid ? ", rid" : "") + " FROM (SELECT t.rowid AS lake_row, hash(" + lake_hash + ") AS h" +
		lake_rid + lake_keys + " FROM " + name + " AS t WHERE true" + AndLive(table, "t") +
		")), s AS MATERIALIZED (SELECT rid, h, row_number() OVER (PARTITION BY h ORDER BY rid) AS n" + key_columns +
		" FROM (SELECT s." + RID + " AS rid, hash(" + source_hash + ") AS h" + source_keys + " FROM " + from +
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
	return pairs;
}

std::vector<std::string> CompareSql(const LakeTarget &lake, const std::string &source, int64_t version,
									const SourceTable &table, const RegisteredTable &registered,
									const TableEvolution &evolution, bool kept_key, const HistoryLog *log,
									bool same_version) {
	const auto name = LakeTableName(lake, registered.lake_schema, registered.lake_table);
	const auto from = SourceRowsAt(source, table, version);
	// The lake's live rows the source lacks.
	auto remove = [&](const std::string &gone) -> std::vector<std::string> {
		if (same_version) {
			return {"DELETE FROM " + name + " AS l WHERE " + gone + AndLive(table, "l")};
		}
		return RemoveRowsSql(name, table, gone, false);
	};
	const bool keyless = table.key.empty();
	const auto columns = JoinIds(LakeColumnNames(table));
	const auto values = JoinIds(LakeColumnNames(table), "s");
	// What the history has of the comparison: `lake_side` the lake's rows with none of Q's, `both` the pairs,
	// `new_side` Q's rows with none of the lake's.
	auto log_into = [&](std::vector<std::string> &sql, const std::string &lake_side, const std::string &both,
						const std::string &new_side) {
		if (!log) {
			return;
		}
		std::string differ;
		for (const auto &c : table.columns) {
			// A value a type change altered cannot be told from an update here: logged, never an update lost.
			if (evolution.made.count(c.column_id)) {
				// Of another type: P's value, held in the older column until the step's rows are done. One added in the
				// step: P had none.
				auto held = evolution.during.find(c.column_id);
				if (held != evolution.during.end()) {
					differ += (differ.empty() ? "" : " OR ") + RetypedDiffers(held->second.second,
																			  Column("l", held->second.first),
																			  c.lake_type, Column("s", c.lake_name));
				}
				continue;
			}
			// Parquet changes a VARIANT's tags (T7): by its text.
			const bool variant = c.lake_type == "VARIANT";
			auto side = [&](const char *of) {
				return (variant ? "CAST(" : "") + Column(of, c.lake_name) + (variant ? " AS VARCHAR)" : "");
			};
			differ += (differ.empty() ? "" : " OR ") + side("l") + " IS DISTINCT FROM " + side("s");
		}
		std::string values_at_q;
		for (const auto &c : table.columns) {
			values_at_q += (values_at_q.empty() ? "" : ", ") + Column("s", c.lake_name);
		}
		const auto live = AndLive(table, "l");
		sql.push_back(log->Removed("delete", log->compared, lake_side + live));
		if (!differ.empty()) {
			const auto changed = both + " WHERE (" + differ + ")" + live;
			sql.push_back(log->Removed("update_preimage", log->compared, changed));
			sql.push_back(log->Added("update_postimage", log->compared, table, values_at_q, changed));
		}
		sql.push_back(log->Added("insert", log->compared, table, LakeSelectList(table, "s"), new_side));
	};
	if (kept_key && !keyless) {
		const auto key = KeyMatch(table.key, "l", "s", NamesOf::LAKE, NamesOf::SOURCE);
		const auto gone = "NOT EXISTS (SELECT 1 FROM " + from + " WHERE " + key + ")";
		std::vector<std::string> sql;
		const auto second_rows = SecondRowsOfKey(name, table);
		if (log && log->second_rows) {
			sql.push_back(log->Removed("delete", log->compared, second_rows));
		}
		sql.push_back("DELETE FROM " + second_rows);
		log_into(sql, name + " AS l WHERE " + gone,
				 name + " AS l JOIN (SELECT " + LakeSelectList(table, "s") + " FROM " + from + ") AS s ON " +
					 KeyMatch(table.key, "l", "s"),
				 from + " WHERE NOT EXISTS (SELECT 1 FROM " + name + " AS l WHERE " + key + AndLive(table, "l") + ")");
		for (auto &s : remove(gone)) {
			sql.push_back(std::move(s));
		}
		sql.push_back("MERGE INTO " + name + " AS l USING (SELECT " + LakeSelectList(table, "s") + " FROM " + from +
					  ") AS s ON " + KeyMatch(table.key, "l", "s") + AndLive(table, "l") + " WHEN MATCHED AND " +
					  ValuesDiffer(table, "l", "s") + " THEN UPDATE SET " + SetList(table, "s") +
					  " WHEN NOT MATCHED THEN INSERT (" + columns + ") VALUES (" + values + ")");
		return sql;
	}
	const auto pairs = PairRowsSql(name, from, table, evolution, same_version);
	if (pairs.empty()) {
		return ReloadSql(lake, source, version, table, registered, log);
	}
	std::string set = SetList(table, "s");
	if (keyless) {
		set += std::string(", ") + RID + " = s." + RID;
	}
	const auto differ = PairDiffers(table);
	std::vector<std::string> sql = {pairs};
	const auto gone = "NOT EXISTS (SELECT 1 FROM " + Id(PAIRS_TABLE) + " AS p WHERE p.lake_row = l.rowid)";
	log_into(sql, name + " AS l WHERE " + gone,
			 name + " AS l JOIN " + Id(PAIRS_TABLE) + " AS p ON p.lake_row = l.rowid JOIN (SELECT " +
				 LakeSelectList(table, "s") + ", s." + RID + " AS __mssql_rid FROM " + from +
				 ") AS s ON s.__mssql_rid = p.rid",
			 from + " WHERE NOT EXISTS (SELECT 1 FROM " + Id(PAIRS_TABLE) + " AS p WHERE p.rid = s." + RID + ")");
	for (auto &s : remove(gone)) {
		sql.push_back(std::move(s));
	}
	sql.push_back("MERGE INTO " + name + " AS l USING (SELECT " + LakeSelectList(table, "s") + ", s." + RID +
				  ", p.lake_row AS __mssql_lake_row FROM " + from + " LEFT JOIN " + Id(PAIRS_TABLE) +
				  " AS p ON p.rid = s." + RID + ") AS s ON l.rowid = s.__mssql_lake_row WHEN MATCHED AND " + differ +
				  " THEN UPDATE SET " + set + " WHEN NOT MATCHED THEN INSERT (" + columns + ") VALUES (" + values +
				  ")");
	sql.push_back("DROP TABLE " + Id(PAIRS_TABLE));
	return sql;
}

std::string CountSecondRowsSql(const std::string &name, const SourceTable &table) {
	return "SELECT count(*) FROM " + SecondRowsOfKey(name, table);
}

MatchedRows MatchedRowsSql(const LakeTarget &lake, const std::string &source, int64_t version, const SourceTable &table,
						   const RegisteredTable &registered, bool second_rows) {
	const auto name = LakeTableName(lake, registered.lake_schema, registered.lake_table);
	const auto from = SourceRowsAt(source, table, version);
	// From the source's side, each of its rows once: one reading counts them, the matched and the changed.
	const std::string row = "l._mssql_lake_row";
	const auto counts = "SELECT count(*), count(" + row + "), count(*) FILTER (WHERE " + row + " IS NOT NULL AND " +
						PairDiffers(table) + ") FROM (SELECT " + LakeSelectList(table, "s") +
						(table.key.empty() ? std::string(", s.") + RID : std::string()) + " FROM " + from + ") AS s";
	const auto lake_rows = "(SELECT l.*, l.rowid AS _mssql_lake_row FROM " + name + " AS l";
	MatchedRows sql;
	if (!table.key.empty()) {
		sql.count = counts + " LEFT JOIN " + lake_rows + " WHERE true" + AndLive(table, "l") +
					(second_rows ? " AND l.rowid NOT IN (SELECT l.rowid FROM " + SecondRowsOfKey(name, table) + ")"
								 : std::string()) +
					") AS l ON " + KeyMatch(table.key, "l", "s");
		return sql;
	}
	TableEvolution same;
	same.kept_rid = true;
	const auto pairs = PairRowsSql(name, from, table, same, true);
	if (pairs.empty()) {
		sql.count = "SELECT count(*), 0, 0 FROM " + from;
		return sql;
	}
	sql.before = pairs;
	sql.count = counts + " LEFT JOIN " + Id(PAIRS_TABLE) + " AS p ON p.rid = s." + RID + " LEFT JOIN " + lake_rows +
				") AS l ON l._mssql_lake_row = p.lake_row";
	sql.after = "DROP TABLE " + Id(PAIRS_TABLE);
	return sql;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
