//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_layout.cpp
//
// Spec 089, the lake's own settings: a lake table's partitions and sort as the lake has them. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_apply_layout.hpp"

#include "backup/backup_apply_sql.hpp"

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/parser.hpp"

#include <map>
#include <utility>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

//! The schema that holds the lake's `ducklake_*` tables; empty when it is not found.
std::string MetadataSchema(ApplySession &session, const LakeTarget &lake) {
	const auto candidates = session.LakeMetadataSchemas(lake);
	if (candidates.size() == 1) {
		return candidates[0];
	}
	// Several lakes in one database (METADATA_SCHEMA): the one that has this lake's tables.
	for (const auto &schema : candidates) {
		const auto held =
			session.QueryApart("SELECT count(*) FROM ducklake_table_info(" + lake.Literal() + ") i JOIN " + schema +
							   ".ducklake_table t ON t.table_uuid::VARCHAR = i.table_uuid::VARCHAR");
		if (held[0][0].GetValue<int64_t>() > 0) {
			return schema;
		}
	}
	return std::string();
}

using TableLayouts = std::map<std::pair<std::string, std::string>, std::string>;

TableLayouts Layouts(const ApplyRows &rows) {
	TableLayouts layouts;
	for (const auto &row : rows) {
		layouts[{row[0].ToString(), row[1].ToString()}] = row[2].ToString();
	}
	return layouts;
}

}  // namespace

bool SameLayout(const std::string &registered, const std::string &lake, bool sorting) {
	auto parser = Parser::GetBuiltinParser();
	auto blank = [](const std::string &text) { return text.find_first_not_of(" \t\r\n") == std::string::npos; };
	if (blank(registered) || blank(lake)) {
		return blank(registered) && blank(lake);
	}
	if (!sorting) {
		const auto a = parser.ParseExpressionList(registered);
		const auto b = parser.ParseExpressionList(lake);
		bool same = a.size() == b.size();
		for (idx_t i = 0; same && i < a.size(); i++) {
			same = StringUtil::CIEquals(a[i]->ToString(), b[i]->ToString());
		}
		return same;
	}
	const auto a = parser.ParseOrderList(registered);
	const auto b = parser.ParseOrderList(lake);
	bool same = a.size() == b.size();
	for (idx_t i = 0; same && i < a.size(); i++) {
		same = StringUtil::CIEquals(a[i].expression->ToString(), b[i].expression->ToString()) &&
			   (a[i].type == OrderType::DESCENDING) == (b[i].type == OrderType::DESCENDING) &&
			   (a[i].null_order == OrderByNullType::ORDER_DEFAULT || a[i].null_order == b[i].null_order);
	}
	return same;
}

void ReadLakeLayouts(ApplySession &session, const LakeTarget &lake, std::vector<RegisteredTable> &tables) {
	if (tables.empty()) {
		return;
	}
	const auto meta = MetadataSchema(session, lake);
	if (meta.empty()) {
		return;
	}
	// The import's schemas: under its parent, or the root's.
	const auto table =
		" JOIN " + meta + ".ducklake_table t ON t.table_id = i.table_id AND t.end_snapshot IS NULL JOIN " + meta +
		".ducklake_schema s ON s.schema_id = t.schema_id AND s.end_snapshot IS NULL" +
		(lake.parent.empty()
			 ? std::string(" AND s.parent_schema_id IS NULL")
			 : " AND s.parent_schema_id = (SELECT schema_id FROM " + meta + ".ducklake_schema WHERE " +
				   LakeTarget::Folded("schema_name") + " = " + LakeTarget::Folded(SQLString::ToString(lake.parent)) +
				   " AND parent_schema_id IS NULL AND end_snapshot IS NULL)");
	const auto partitions = Layouts(session.QueryApart(
		"SELECT s.schema_name, t.table_name, string_agg(CASE WHEN p.transform = 'identity' THEN c.name WHEN "
		"contains(p.transform, '(') THEN replace(p.transform, ')', ', ' || c.name || ')') ELSE p.transform || '(' || "
		"c.name || ')' END, ', ' ORDER BY p.partition_key_index) FROM " +
		meta + ".ducklake_partition_info i" + table + " JOIN " + meta +
		".ducklake_partition_column p ON p.partition_id = i.partition_id AND p.table_id = i.table_id JOIN (SELECT "
		"table_id, column_id, '\"' || replace(column_name, '\"', '\"\"') || '\"' AS name FROM " +
		meta +
		".ducklake_column WHERE end_snapshot IS NULL) c ON c.table_id = i.table_id AND c.column_id = p.column_id "
		"WHERE i.end_snapshot IS NULL GROUP BY ALL"));
	std::map<std::pair<std::string, std::string>, std::vector<std::pair<std::string, std::string>>> options;
	// skip_stats_columns holds column ids, another table's when it is made again.
	for (const auto &row : session.QueryApart(
			 "SELECT s.schema_name, t.table_name, i.key, i.value FROM (SELECT scope_id AS table_id, key, "
			 "value FROM " +
			 meta + ".ducklake_metadata WHERE lower(scope) = 'table' AND key <> 'skip_stats_columns') i" + table +
			 " ORDER BY i.key")) {
		const auto key = row[2].ToString();
		auto value = row[3].ToString();
		// Kept otherwise than taken: a number of bytes, taken with a unit only; V1 / V2, taken as a number.
		if (key == "target_file_size" || key == "parquet_row_group_size_bytes") {
			value += "B";
		} else if (key == "parquet_version" && StringUtil::StartsWith(value, "V")) {
			value = value.substr(1);
		}
		options[{row[0].ToString(), row[1].ToString()}].emplace_back(key, std::move(value));
	}
	const auto sorts = Layouts(session.QueryApart(
		"SELECT s.schema_name, t.table_name, string_agg(e.expression || ' ' || e.sort_direction || ' ' || "
		"replace(e.null_order, '_', ' '), ', ' ORDER BY e.sort_key_index) FROM " +
		meta + ".ducklake_sort_info i" + table + " JOIN " + meta +
		".ducklake_sort_expression e ON e.sort_id = i.sort_id AND e.table_id = i.table_id WHERE i.end_snapshot IS NULL "
		"GROUP BY ALL"));
	const auto present = session.LakeNames(lake, false);
	for (auto &t : tables) {
		// One another writer dropped has the layout the registry kept: it is made again with it (repair).
		if (!t.InLake() || !present.count({t.lake_schema, t.lake_table})) {
			continue;
		}
		auto of = [&](const TableLayouts &layouts) {
			auto found = layouts.find({t.lake_schema, t.lake_table});
			return found == layouts.end() ? std::string() : found->second;
		};
		auto held = options.find({t.lake_schema, t.lake_table});
		if (held != options.end()) {
			t.lake_options = held->second;
		}
		const auto sorting = of(sorts);
		std::string partitioning;
		const auto quoted = of(partitions);
		if (!quoted.empty()) {
			// Each name quoted only where it needs it, as the parser writes it.
			for (const auto &expr : Parser::GetBuiltinParser().ParseExpressionList(quoted)) {
				partitioning += (partitioning.empty() ? "" : ", ") + expr->ToString();
			}
		}
		const bool other_sorting = !SameLayout(t.sorting, sorting, true);
		const bool other_partitioning = !SameLayout(t.partitioning, partitioning, false);
		if (!other_sorting && !other_partitioning) {
			continue;
		}
		// The reason's two parts, each kept where the registry's layout is the lake's.
		std::string sorted;
		std::string partitioned;
		for (const auto &part : StringUtil::Split(t.layout_reason, "; ")) {
			auto &of_part = StringUtil::StartsWith(part, "partition") ||
									StringUtil::StartsWith(part, "not partitioned") ||
									StringUtil::StartsWith(part, "the partitions")
								? partitioned
								: sorted;
			of_part += (of_part.empty() ? "" : "; ") + part;
		}
		if (other_sorting) {
			t.sorting = sorting;
			sorted = "sorting given";
		}
		if (other_partitioning) {
			t.partitioning = partitioning;
			partitioned = "partitioning given";
		}
		t.layout_reason = sorted + (sorted.empty() || partitioned.empty() ? "" : "; ") + partitioned;
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
