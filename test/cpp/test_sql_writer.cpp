// test/cpp/test_sql_writer.cpp
// Unit tests for the spec 079 T-SQL writer (pushdown/mssql_sql_writer.hpp).
//
// The writer is the ONE list of what the remote-pushdown rewriter may push
// (D1): SupportsPushdown is its dry run, RemoteExecute its kept run. A result
// cannot tell a pushed statement from one DuckDB evaluated itself, so these
// tests pin the statement TEXT and the vetoes, without a server.

#include <cassert>
#include <iostream>
#include <string>
#include <vector>

#include "catalog/mssql_column_info.hpp"
#include "duckdb.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "pushdown/mssql_sql_writer.hpp"

using namespace duckdb;
using namespace duckdb::mssql;

static int failures = 0;

static std::vector<MSSQLColumnInfo> Columns() {
	std::vector<MSSQLColumnInfo> columns;
	columns.emplace_back("id", 1, "int", 4, 10, 0, false, "", "SQL_Latin1_General_CP1_CI_AS",
						 MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("name", 2, "nvarchar", 200, 0, 0, true, "SQL_Latin1_General_CP1_CI_AS",
						 "SQL_Latin1_General_CP1_CI_AS", MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("code", 3, "varchar", 20, 0, 0, true, "Latin1_General_100_BIN2_UTF8",
						 "SQL_Latin1_General_CP1_CI_AS", MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("amount", 4, "decimal", 9, 10, 2, true, "", "SQL_Latin1_General_CP1_CI_AS",
						 MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("day", 5, "date", 3, 10, 0, true, "", "SQL_Latin1_General_CP1_CI_AS",
						 MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("flag", 6, "bit", 1, 1, 0, false, "", "SQL_Latin1_General_CP1_CI_AS",
						 MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("ts", 7, "datetime2", 8, 27, 7, true, "", "SQL_Latin1_General_CP1_CI_AS",
						 MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("legacy", 8, "varchar", 30, 0, 0, true, "SQL_Latin1_General_CP1_CI_AS",
						 "SQL_Latin1_General_CP1_CI_AS", MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("wide", 9, "decimal", 17, 38, 10, true, "", "SQL_Latin1_General_CP1_CI_AS",
						 MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("mid", 10, "decimal", 9, 19, 4, true, "", "SQL_Latin1_General_CP1_CI_AS",
						 MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	// tinyint is 0-255 on the server, which is DuckDB's UTINYINT -- the only
	// integer type whose rank is 1, so the only one a widening cast can target
	// without widening (roborev 1819 finding 1).
	columns.emplace_back("tiny", 11, "tinyint", 1, 3, 0, true, "", "SQL_Latin1_General_CP1_CI_AS",
						 MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("ratio", 12, "float", 8, 53, 0, true, "", "SQL_Latin1_General_CP1_CI_AS",
						 MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("doc", 13, "xml", -1, 0, 0, true, "", "SQL_Latin1_General_CP1_CI_AS",
						 MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("small", 14, "decimal", 5, 5, 2, true, "", "SQL_Latin1_General_CP1_CI_AS",
						 MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	return columns;
}

//! A second table for joins: u(id int NOT NULL, t_id int NULL, label nvarchar(50) NULL, big bigint NULL).
static std::vector<MSSQLColumnInfo> OtherColumns() {
	std::vector<MSSQLColumnInfo> columns;
	columns.emplace_back("id", 1, "int", 4, 10, 0, false, "", "SQL_Latin1_General_CP1_CI_AS",
						 MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("t_id", 2, "int", 4, 10, 0, true, "", "SQL_Latin1_General_CP1_CI_AS",
						 MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("label", 3, "nvarchar", 100, 0, 0, true, "SQL_Latin1_General_CP1_CI_AS",
						 "SQL_Latin1_General_CP1_CI_AS", MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	columns.emplace_back("big", 4, "bigint", 8, 19, 0, true, "", "SQL_Latin1_General_CP1_CI_AS",
						 MSSQLDatetime2Read::Nanoseconds, tds::GeometryAs::Geometry);
	return columns;
}

//! `alias`, if any: the first result column's, set after the parse.
static bool WriteWith(const SQLWriterOptions &options, const std::string &sql, WrittenQuery &out, std::string &why,
					  const std::string &alias = "") {
	static const auto columns = Columns();
	static const auto other = OtherColumns();
	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(sql);
	auto &node = *parser.statements[0]->Cast<SelectStatement>().node;
	if (!alias.empty()) {
		node.Cast<SelectNode>().select_list[0]->SetAlias(Identifier(alias));
	}
	SQLWriter writer(options, [](const BaseTableRef &ref, WriterTable &table) {
		const auto &name = ref.Table().GetIdentifierName();
		if (name != "t" && name != "u") {
			return false;
		}
		table.schema = "dbo";
		table.name = name;
		table.columns = name == "t" ? &columns : &other;
		table.approx_rows = name == "t" ? 5000000 : 10;
		table.unique_key = {"id"};	// both tables' primary key
		return true;
	});
	return writer.Write(node, out, why);
}

static bool Write(const std::string &sql, WrittenQuery &out, std::string &why, bool parameterize = true) {
	SQLWriterOptions options;
	options.parameterize = parameterize;
	return WriteWith(options, sql, out, why);
}

static void ExpectSql(const std::string &sql, const std::string &expected, bool parameterize = true) {
	WrittenQuery out;
	std::string why;
	if (!Write(sql, out, why, parameterize)) {
		std::cerr << "FAIL: " << sql << "\n  refused: " << why << "\n";
		failures++;
		return;
	}
	if (out.statement != expected) {
		std::cerr << "FAIL: " << sql << "\n  expected: " << expected << "\n  actual:   " << out.statement << "\n";
		failures++;
	}
}

static void ExpectParams(const std::string &sql, const std::string &declarations) {
	WrittenQuery out;
	std::string why;
	if (!Write(sql, out, why) || out.Declarations() != declarations) {
		std::cerr << "FAIL: " << sql << "\n  expected declarations: " << declarations
				  << "\n  actual: " << out.Declarations() << " (" << why << ")\n";
		failures++;
	}
}

//! The same under client_transcode false (spec 092 D4): what a catalog with the
//! escape hatch on sends, the server's cast and the vetoes that come with it.
static void ExpectServerCast(const std::string &sql, const std::string &expected) {
	SQLWriterOptions options;
	options.client_transcode = false;
	WrittenQuery out;
	std::string why;
	const bool wrote = WriteWith(options, sql, out, why);
	if (expected.empty() ? wrote : !wrote || out.statement != expected) {
		std::cerr << "FAIL under client_transcode false: " << sql << "\n  expected: " << expected
				  << "\n  actual:   " << (wrote ? out.statement : "refused: " + why) << "\n";
		failures++;
	}
}

static void ExpectVeto(const std::string &sql) {
	WrittenQuery out;
	std::string why;
	if (Write(sql, out, why)) {
		std::cerr << "FAIL: expected a veto for " << sql << "\n  wrote: " << out.statement << "\n";
		failures++;
	}
}

//! The ORDER BY rule under SQLWriterOptions::sort_in_duckdb (a vehicle's own node): `expected` the statement
//! sent and `keys` what DuckDB sorts by above it ("2 DESC, 1 ASC"; empty: the server's order); an empty
//! `expected` a veto.
static void ExpectSortedInDuckDB(const std::string &sql, const std::string &expected, const std::string &keys) {
	SQLWriterOptions options;
	options.sort_in_duckdb = true;
	WrittenQuery out;
	std::string why;
	const bool wrote = WriteWith(options, sql, out, why);
	std::string sorted;
	for (auto &key : out.sorted_in_duckdb) {
		sorted += (sorted.empty() ? "" : ", ") + std::to_string(key.position) +
				  (key.type == OrderType::DESCENDING ? " DESC" : " ASC");
	}
	if (expected.empty() ? wrote : !wrote || out.statement != expected || sorted != keys) {
		std::cerr << "FAIL under sort_in_duckdb: " << sql << "\n  expected: " << expected << " / " << keys
				  << "\n  actual:   " << (wrote ? out.statement + " / " + sorted : "refused: " + why) << "\n";
		failures++;
	}
}

//! #515: ExpectSortedInDuckDB on a server with UTF-8 collations (SQLWriterOptions::utf8_collations), where a string
//! key the server orders otherwise goes by its UTF-8 bytes under a LIMIT or nested.
static void ExpectUtf8Order(const std::string &sql, const std::string &expected, const std::string &keys) {
	SQLWriterOptions options;
	options.sort_in_duckdb = true;
	options.utf8_collations = true;
	WrittenQuery out;
	std::string why;
	const bool wrote = WriteWith(options, sql, out, why);
	std::string sorted;
	for (auto &key : out.sorted_in_duckdb) {
		sorted += (sorted.empty() ? "" : ", ") + std::to_string(key.position) +
				  (key.type == OrderType::DESCENDING ? " DESC" : " ASC");
	}
	if (expected.empty() ? wrote : !wrote || out.statement != expected || sorted != keys) {
		std::cerr << "FAIL under utf8_collations: " << sql << "\n  expected: " << expected << " / " << keys
				  << "\n  actual:   " << (wrote ? out.statement + " / " + sorted : "refused: " + why) << "\n";
		failures++;
	}
}

static void ExpectGain(const std::string &sql, bool expected) {
	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(sql);
	auto &node = *parser.statements[0]->Cast<SelectStatement>().node;
	if (SQLWriter::PushesMoreThanScan(node) != expected) {
		std::cerr << "FAIL: PushesMoreThanScan(" << sql << ") != " << expected << "\n";
		failures++;
	}
}

//! Spec 080 D1: an UPDATE / DELETE through SQLWriter::WriteDml. `v` is a view
//! (a target never pushed); `from_join` false is Fabric's single-table form.
static bool WriteDml(const std::string &sql, WrittenQuery &out, std::string &why, bool from_join = true,
					 bool merge = true) {
	static const auto columns = Columns();
	static const auto other = OtherColumns();
	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(sql);
	auto &statement = *parser.statements[0];
	const bool insert = statement.type == StatementType::INSERT_STATEMENT;
	BaseTableRef target;
	if (insert) {
		target.SetQualifiedName(statement.Cast<InsertStatement>().node->qualified_name);
	}
	const QueryNode &node = insert ? static_cast<const QueryNode &>(*statement.Cast<InsertStatement>().node)
							: statement.type == StatementType::UPDATE_STATEMENT
								? static_cast<const QueryNode &>(*statement.Cast<UpdateStatement>().node)
							: statement.type == StatementType::MERGE_INTO_STATEMENT
								? static_cast<const QueryNode &>(*statement.Cast<MergeIntoStatement>().node)
								: static_cast<const QueryNode &>(*statement.Cast<DeleteStatement>().node);
	SQLWriterOptions options;
	options.dml_from_join = from_join;
	options.merge = merge;
	SQLWriter writer(options, [](const BaseTableRef &ref, WriterTable &table) {
		const auto &name = ref.Table().GetIdentifierName();
		if (name != "t" && name != "u" && name != "v") {
			return false;
		}
		table.schema = "dbo";
		table.name = name;
		table.columns = name == "u" ? &other : &columns;
		table.unique_key = {"id"};
		table.is_view = name == "v";
		return true;
	});
	return insert ? writer.WriteInsert(node, target, out, why) : writer.WriteDml(node, out, why);
}

static void ExpectDml(const std::string &sql, const std::string &expected, bool from_join = true) {
	WrittenQuery out;
	std::string why;
	if (!WriteDml(sql, out, why, from_join)) {
		std::cerr << "FAIL: " << sql << "\n  refused: " << why << "\n";
		failures++;
		return;
	}
	if (out.statement != expected) {
		std::cerr << "FAIL: " << sql << "\n  expected: " << expected << "\n  actual:   " << out.statement << "\n";
		failures++;
	}
}

static void ExpectDmlVeto(const std::string &sql, bool from_join = true, const std::string &reason = "",
						  bool merge = true) {
	WrittenQuery out;
	std::string why;
	if (WriteDml(sql, out, why, from_join, merge)) {
		std::cerr << "FAIL: expected a veto for " << sql << "\n  wrote: " << out.statement << "\n";
		failures++;
	} else if (!reason.empty() && why.find(reason) == std::string::npos) {
		std::cerr << "FAIL: " << sql << "\n  vetoed for: " << why << "\n  expected: " << reason << "\n";
		failures++;
	}
}

// Issue #405: a char(n) is read so the codec trims its padding -- as NCHAR(n)
// unless it is a UTF-8 char on a connection granted UTF8SUPPORT (a BIGCHAR on
// the wire), and trimmed by the server past NCHAR's 4000.
static void ExpectRead(const std::string &type, int16_t length, const std::string &collation, bool utf8_on_wire,
					   const std::string &expected, bool client_transcode = false) {
	const auto got = MSSQLColumnInfo::BuildReadExpression("c", type, length, collation, true, client_transcode, "", "",
														  utf8_on_wire);
	if (got != expected) {
		std::cerr << "FAIL read " << type << "(" << length << ") " << collation << ": " << got
				  << "\n  expected: " << expected << std::endl;
		failures++;
	}
}

static void TestCharReadExpressions() {
	const std::string cp = "SQL_Latin1_General_CP1_CI_AS";
	const std::string u8 = "Latin1_General_100_BIN2_UTF8";
	ExpectRead("char", 4, cp, true, "CAST([c] AS NCHAR(4)) AS [c]");
	ExpectRead("char", 4, u8, false, "CAST([c] AS NCHAR(4)) AS [c]");
	ExpectRead("char", 4, u8, true, "[c]");
	ExpectRead("char", 5000, cp, true, "RTRIM(CAST([c] AS NVARCHAR(MAX))) AS [c]");
	ExpectRead("CHAR", 10, cp, true, "CAST([c] AS NCHAR(10)) AS [c]");
	// unchanged: varchar keeps its NVARCHAR cast, nchar needs none
	ExpectRead("varchar", 30, cp, true, "CAST([c] AS NVARCHAR(30)) AS [c]");
	ExpectRead("varchar", 30, u8, false, "[c]");
	ExpectRead("nchar", 8, "", true, "[c]");
	// Spec 092: under client_transcode a single-byte page is read as itself, any
	// length, and the rest keeps what it had.
	const std::string jp = "Japanese_CI_AS";
	const auto transcoded = [](const std::string &type, int16_t length, const std::string &collation,
							   const std::string &expected) {
		ExpectRead(type, length, collation, true, expected, true);
	};
	transcoded("char", 4, cp, "[c]");
	transcoded("CHAR", 5000, cp, "[c]");
	transcoded("varchar", 30, cp, "[c]");
	transcoded("varchar", 5000, cp, "[c]");
	transcoded("varchar", -1, cp, "[c]");
	transcoded("text", 16, cp, "CAST([c] AS NVARCHAR(MAX)) AS [c]");
	transcoded("varchar", 30, jp, "CAST([c] AS NVARCHAR(30)) AS [c]");
	transcoded("char", 4, jp, "CAST([c] AS NCHAR(4)) AS [c]");
	transcoded("varchar", 30, u8, "[c]");
	transcoded("varchar", 30, "No_Such_Collation_CI_AS", "CAST([c] AS NVARCHAR(30)) AS [c]");
	// RETURNING: a bare char keeps the source's width; the NVARCHAR detour is only
	// for the NCHAR(n) read.
	const auto returning = [](const std::string &collation, bool client_transcode, const std::string &expected) {
		const auto got =
			MSSQLColumnInfo::BuildReturningExpression("c", "char", 2100, collation, true, client_transcode, "t.", "c1");
		if (got != expected) {
			std::cerr << "FAIL returning " << collation << ": " << got << "\n  expected: " << expected << std::endl;
			failures++;
		}
	};
	returning(cp, true, "t.[c] AS [c1]");
	returning(cp, false, "RTRIM(CAST(t.[c] AS NVARCHAR(2100))) AS [c1]");
	returning(jp, true, "RTRIM(CAST(t.[c] AS NVARCHAR(2100))) AS [c1]");
}

int main() {
	TestCharReadExpressions();
	// Spec 080 D1: UPDATE / DELETE, whole. The SQL Server form names the target
	// by its alias; Fabric's has no FROM.
	ExpectDml("UPDATE t SET id = id + 1, name = 'x' WHERE id <= 3",
			  "UPDATE [r1] SET [id] = ([r1].[id] + @p0), [name] = @p1 FROM [dbo].[t] AS [r1] WHERE ([r1].[id] <= @p2)");
	ExpectDml("UPDATE t SET name = NULL", "UPDATE [r1] SET [name] = NULL FROM [dbo].[t] AS [r1]");
	ExpectDml("UPDATE t SET id = u.t_id FROM u WHERE t.id = u.id",
			  "UPDATE [r1] SET [id] = [r2].[t_id] FROM [dbo].[t] AS [r1] CROSS JOIN [dbo].[u] AS [r2] WHERE ([r1].[id] "
			  "= [r2].[id])");
	ExpectDml("DELETE FROM t WHERE flag = true", "DELETE [r1] FROM [dbo].[t] AS [r1] WHERE ([r1].[flag] = @p0)");
	ExpectDml("DELETE FROM t USING u WHERE t.id = u.t_id",
			  "DELETE [r1] FROM [dbo].[t] AS [r1] CROSS JOIN [dbo].[u] AS [r2] WHERE ([r1].[id] = [r2].[t_id])");
	ExpectDml("DELETE FROM t", "DELETE [r1] FROM [dbo].[t] AS [r1]");
	ExpectDml("UPDATE t SET id = id + 1 WHERE id = 3", "UPDATE [dbo].[t] SET [id] = ([id] + @p0) WHERE ([id] = @p1)",
			  false);
	ExpectDml("DELETE FROM t WHERE id = 3", "DELETE FROM [dbo].[t] WHERE ([id] = @p0)", false);
	// The SET value has the column's type, or it is not pushed.
	ExpectDmlVeto("UPDATE t SET id = 1.5");								// DuckDB rounds, T-SQL truncates
	ExpectDmlVeto("UPDATE t SET id = u.big FROM u WHERE t.id = u.id");	// BIGINT into INTEGER
	ExpectDmlVeto("UPDATE t SET tiny = id");							// INTEGER into UTINYINT
	ExpectDmlVeto(
		"UPDATE t SET name = "
		"'abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz'");
	ExpectDmlVeto("UPDATE t SET name = u.label FROM u WHERE t.id = u.id");	// strings declared apart
	ExpectDmlVeto("UPDATE t SET ratio = ratio / 2");						// a division
	ExpectDmlVeto("UPDATE t SET id = 1 WHERE id = 1 RETURNING id");
	ExpectDmlVeto("UPDATE t SET id = DEFAULT");
	ExpectDmlVeto("UPDATE t SET id = 1, id = 2");
	ExpectDmlVeto("UPDATE v SET id = 1");										// a view
	ExpectDmlVeto("UPDATE t SET id = u.id FROM u WHERE t.id = u.t_id");			// u.t_id is no key of u
	ExpectDmlVeto("UPDATE t SET id = u.t_id FROM u WHERE t.id = u.id", false);	// Fabric: no FROM
	ExpectDmlVeto("DELETE FROM t USING u WHERE t.id = u.id", false);
	ExpectDmlVeto("DELETE FROM t WHERE id IN (SELECT t_id FROM u)", false);	 // the single-table form names columns bare
	ExpectDmlVeto("WITH c AS (SELECT id FROM u) DELETE FROM t WHERE id IN (SELECT id FROM c)");
	ExpectDmlVeto("DELETE FROM t WHERE lower(name) = 'x'");	 // a function the writer has no T-SQL for
	// Spec 080 PR 4a: a MERGE with its source in the catalog, as one T-SQL MERGE.
	ExpectDml("MERGE INTO t USING u ON t.id = u.t_id WHEN MATCHED THEN DELETE",
			  "MERGE [dbo].[t] AS [r1] USING [dbo].[u] AS [r2] ON ([r1].[id] = [r2].[t_id]) WHEN MATCHED THEN DELETE;");
	ExpectDml("MERGE INTO t USING u ON t.id = u.t_id WHEN MATCHED THEN DELETE",
			  "MERGE [dbo].[t] AS [r1] USING [dbo].[u] AS [r2] ON ([r1].[id] = [r2].[t_id]) WHEN MATCHED THEN DELETE;",
			  false);  // Fabric has MERGE
	ExpectDml("MERGE INTO t USING u USING (id) WHEN MATCHED THEN DELETE",
			  "MERGE [dbo].[t] AS [r1] USING [dbo].[u] AS [r2] ON ([r1].[id] = [r2].[id]) WHEN MATCHED THEN DELETE;");
	ExpectDml(
		"MERGE INTO t USING u ON t.id = u.t_id WHEN MATCHED AND u.big > 5 THEN DELETE WHEN MATCHED THEN UPDATE "
		"SET flag = true WHEN NOT MATCHED THEN INSERT (id, flag) VALUES (u.id, false) WHEN NOT MATCHED BY SOURCE "
		"AND t.flag = true THEN DELETE WHEN NOT MATCHED BY SOURCE THEN UPDATE SET flag = false",
		"MERGE [dbo].[t] AS [r1] USING [dbo].[u] AS [r2] ON ([r1].[id] = [r2].[t_id]) WHEN MATCHED AND "
		"([r2].[big] > @p0) THEN DELETE WHEN MATCHED THEN UPDATE SET [flag] = @p1 WHEN NOT MATCHED BY TARGET THEN "
		"INSERT ([id], [flag]) VALUES ([r2].[id], @p2) WHEN NOT MATCHED BY SOURCE AND ([r1].[flag] = @p3) THEN "
		"DELETE WHEN NOT MATCHED BY SOURCE THEN UPDATE SET [flag] = @p4;");
	// A trailing DO NOTHING is dropped, with the WHEN kind it leaves empty.
	ExpectDml("MERGE INTO t USING u ON t.id = u.t_id WHEN MATCHED THEN DELETE WHEN NOT MATCHED THEN DO NOTHING",
			  "MERGE [dbo].[t] AS [r1] USING [dbo].[u] AS [r2] ON ([r1].[id] = [r2].[t_id]) WHEN MATCHED THEN DELETE;");
	// A row the clause has no side for: the target in WHEN NOT MATCHED BY
	// TARGET, the source in WHEN NOT MATCHED BY SOURCE.
	ExpectDmlVeto("MERGE INTO t USING u ON t.id = u.t_id WHEN NOT MATCHED THEN INSERT (id) VALUES (t.id)", true,
				  "target in WHEN NOT MATCHED BY TARGET");
	ExpectDmlVeto("MERGE INTO t USING u ON t.id = u.t_id WHEN NOT MATCHED BY SOURCE THEN UPDATE SET id = u.t_id", true,
				  "source in WHEN NOT MATCHED BY SOURCE");
	// ... where an unqualified name is looked up on the side the rows have, as
	// DuckDB binds it: `id` is u's in NOT MATCHED BY TARGET, t's BY SOURCE.
	ExpectDml(
		"MERGE INTO t USING u ON t.id = u.t_id WHEN NOT MATCHED THEN INSERT (id) VALUES (id) WHEN NOT MATCHED BY "
		"SOURCE THEN UPDATE SET id = id + 1",
		"MERGE [dbo].[t] AS [r1] USING [dbo].[u] AS [r2] ON ([r1].[id] = [r2].[t_id]) WHEN NOT MATCHED BY TARGET "
		"THEN INSERT ([id]) VALUES ([r2].[id]) WHEN NOT MATCHED BY SOURCE THEN UPDATE SET [id] = ([r1].[id] + "
		"@p0);");
	// USING (id): `id` is the merged column DuckDB's join makes -- source on
	// the left, target on the right: the source for an INNER / LEFT join (no BY
	// SOURCE clause), the target for a RIGHT one (BY SOURCE alone), neither for
	// a FULL one (both), where an unqualified id is refused.
	ExpectDml(
		"MERGE INTO t USING u USING (id) WHEN MATCHED AND id > 1 THEN DELETE WHEN NOT MATCHED THEN INSERT (id) "
		"VALUES (id)",
		"MERGE [dbo].[t] AS [r1] USING [dbo].[u] AS [r2] ON ([r1].[id] = [r2].[id]) WHEN MATCHED AND ([r2].[id] > "
		"@p0) THEN DELETE WHEN NOT MATCHED BY TARGET THEN INSERT ([id]) VALUES ([r2].[id]);");
	ExpectDml(
		"MERGE INTO t USING u USING (id) WHEN MATCHED AND id > 1 THEN DELETE WHEN NOT MATCHED BY SOURCE THEN "
		"DELETE",
		"MERGE [dbo].[t] AS [r1] USING [dbo].[u] AS [r2] ON ([r1].[id] = [r2].[id]) WHEN MATCHED AND ([r1].[id] > "
		"@p0) THEN DELETE WHEN NOT MATCHED BY SOURCE THEN DELETE;");
	ExpectDmlVeto(
		"MERGE INTO t USING u USING (id) WHEN MATCHED AND id > 1 THEN DELETE WHEN NOT MATCHED THEN INSERT "
		"(id) VALUES (id) WHEN NOT MATCHED BY SOURCE THEN DELETE");
	// A platform without MERGE keeps the native path.
	ExpectDmlVeto("MERGE INTO t USING u ON t.id = u.t_id WHEN MATCHED THEN DELETE", true, "without it", false);
	// An unqualified name both sides have is ambiguous where both are bound.
	ExpectDmlVeto("MERGE INTO t USING u ON t.id = u.t_id WHEN MATCHED AND id > 1 THEN DELETE");
	// Shapes T-SQL has no form for.
	ExpectDmlVeto("MERGE INTO t USING u ON t.id = u.t_id WHEN MATCHED THEN ERROR", true, "an ERROR action in a MERGE");
	ExpectDmlVeto("MERGE INTO t USING u ON t.id = u.t_id WHEN MATCHED THEN UPDATE");	  // SET *
	ExpectDmlVeto("MERGE INTO t USING u ON t.id = u.t_id WHEN NOT MATCHED THEN INSERT");  // INSERT *
	ExpectDmlVeto(
		"MERGE INTO t USING u ON t.id = u.t_id WHEN MATCHED AND u.id > 1 THEN UPDATE SET flag = true "
		"WHEN MATCHED THEN UPDATE SET flag = false",
		true, "two WHEN MATCHED clauses of one action");
	ExpectDmlVeto(
		"MERGE INTO t USING u ON t.id = u.t_id WHEN NOT MATCHED AND u.id > 1 THEN INSERT (id) VALUES "
		"(u.id) WHEN NOT MATCHED THEN INSERT (id) VALUES (u.id)",
		true, "more than one WHEN NOT MATCHED BY TARGET clause");
	ExpectDmlVeto(
		"MERGE INTO t USING u ON t.id = u.t_id WHEN MATCHED AND u.id = 2 THEN DO NOTHING WHEN MATCHED "
		"THEN DELETE",
		true, "DO NOTHING before another WHEN MATCHED clause");
	ExpectDmlVeto("MERGE INTO t USING u ON t.id IN (SELECT t_id FROM u) WHEN MATCHED THEN DELETE");	 // a subquery
	ExpectDmlVeto("MERGE INTO v USING u ON v.id = u.t_id WHEN MATCHED THEN DELETE");				 // a view target
	ExpectDmlVeto(
		"MERGE INTO t USING u ON t.id = u.t_id WHEN MATCHED THEN UPDATE SET name = u.label");  // declared apart
	ExpectDmlVeto("MERGE INTO t USING u ON t.id = u.t_id WHEN MATCHED THEN DELETE RETURNING *");
	// Spec 080 PR 3d: INSERT ... SELECT. The SELECT's columns are written as
	// themselves (no read cast: the value stays on the server).
	ExpectDml("INSERT INTO u (id) SELECT id FROM t WHERE flag = true",
			  "INSERT INTO [dbo].[u] ([id]) SELECT [id] FROM [dbo].[t] WHERE ([flag] = @p0)");
	ExpectDml("INSERT INTO t (legacy) SELECT legacy FROM t",
			  "INSERT INTO [dbo].[t] ([legacy]) SELECT [legacy] FROM [dbo].[t]");
	ExpectDml("INSERT INTO u (big) SELECT id FROM t",
			  "INSERT INTO [dbo].[u] ([big]) SELECT [id] FROM [dbo].[t]");	// widened
	ExpectDmlVeto("INSERT INTO t (tiny) SELECT id FROM t");					// narrowed: DuckDB casts, may fail
	ExpectDmlVeto("INSERT INTO u (label) SELECT name FROM t");				// strings declared apart
	ExpectDmlVeto("INSERT INTO u (id, t_id) SELECT id FROM t");				// one value for two columns
	ExpectDmlVeto("INSERT INTO u (id, label) SELECT id, 'x' FROM t");		// the server types the constant
	ExpectDmlVeto("INSERT INTO u (id) VALUES (1)");
	ExpectDmlVeto("INSERT INTO u (id) SELECT id FROM t RETURNING id");
	ExpectDmlVeto("INSERT OR REPLACE INTO u (id) SELECT id FROM t");
	ExpectDmlVeto("INSERT INTO u BY NAME SELECT id FROM t");
	ExpectDmlVeto("INSERT INTO u (id) SELECT id FROM t UNION ALL SELECT id FROM t");

	// A DATE SQL Server's date cannot hold: the RPC encoder would wrap it
	// ('infinity' lands on 1969-12-31).
	ExpectDml("UPDATE t SET day = '2024-01-31' WHERE id = 1",
			  "UPDATE [r1] SET [day] = @p0 FROM [dbo].[t] AS [r1] WHERE ([r1].[id] = @p1)");
	ExpectDmlVeto("UPDATE t SET day = 'infinity' WHERE id = 1");
	ExpectDmlVeto("DELETE FROM t WHERE day = '-infinity'");
	ExpectDmlVeto("DELETE FROM t WHERE day < '50000-06-15'");
	ExpectVeto("SELECT id FROM t WHERE day = 'infinity' LIMIT 1");
	// Beyond numerics, bit and date, a column is copied only from one declared
	// alike: the server converts between declarations its own way.
	// (#806: ts is a datetime2(7) read as TIMESTAMP_NS, so its value is the read's, NULL past 1677-2262, as the
	// shipped path's UPDATE stores it)
	ExpectDml("UPDATE t SET ts = ts",
			  "UPDATE [r1] SET [ts] = CASE WHEN ([r1].[ts] IS NOT NULL AND [r1].[ts] >= "
			  "CAST('1677-09-21T00:12:43.1452242' AS "
			  "datetime2(7)) AND [r1].[ts] <= CAST('2262-04-11T23:47:16.8547758' AS datetime2(7))) THEN [r1].[ts] END "
			  "FROM [dbo].[t] AS [r1]");
	// IS [NOT] NULL tests the read's range on the column, sargable
	ExpectDml(
		"DELETE FROM t WHERE ts IS NULL",
		"DELETE [r1] FROM [dbo].[t] AS [r1] WHERE ([r1].[ts] IS NULL OR [r1].[ts] < CAST('1677-09-21T00:12:43.1452242' "
		"AS datetime2(7)) OR [r1].[ts] > CAST('2262-04-11T23:47:16.8547758' AS datetime2(7)))");
	ExpectDmlVeto("UPDATE t SET ts = CASE WHEN id = 1 THEN ts ELSE ts END");
	ExpectDmlVeto("UPDATE t SET legacy = code");
	// DuckDB's binder refuses these; the server's error must not replace it.
	ExpectDmlVeto("UPDATE t SET id = max(id)");
	ExpectDmlVeto("UPDATE t SET id = row_number() OVER ()");
	ExpectDmlVeto("DELETE FROM t WHERE id = max(id)");

	// Projections go through BuildReadExpression, as the catalog scan reads them: a
	// single-byte code page bare, or its NVARCHAR cast under client_transcode false.
	ExpectSql("SELECT id, name FROM t LIMIT 5", "SELECT TOP (5) [id], [name] FROM [dbo].[t]");
	ExpectSql("SELECT legacy FROM t LIMIT 1", "SELECT TOP (1) [legacy] FROM [dbo].[t]");
	ExpectServerCast("SELECT legacy FROM t LIMIT 1",
					 "SELECT TOP (1) CAST([legacy] AS NVARCHAR(30)) AS [legacy] FROM [dbo].[t]");
	ExpectSql("SELECT id AS x, t.name FROM t LIMIT 1", "SELECT TOP (1) [id] AS [x], [name] FROM [dbo].[t]");
	ExpectSql("SELECT id AS id FROM t LIMIT 1", "SELECT TOP (1) [id] FROM [dbo].[t]");
	ExpectSql("SELECT * FROM t LIMIT 1",
			  "SELECT TOP (1) [id], [name], [code], [amount], [day], [flag], [ts], [legacy], [wide], [mid], [tiny], "
			  "[ratio], [doc], [small] FROM [dbo].[t]");
	ExpectSql("SELECT q.id FROM t AS q LIMIT 1", "SELECT TOP (1) [id] FROM [dbo].[t]");

	// WHERE: constants are parameters declared from the column.
	ExpectSql("SELECT id FROM t WHERE id = 5 AND (name = 'a' OR NOT flag = true) LIMIT 2",
			  "SELECT TOP (2) [id] FROM [dbo].[t] WHERE (([id] = @p0) AND (([name] = @p1) OR (NOT ([flag] = @p2))))");
	ExpectParams("SELECT id FROM t WHERE id = 5 AND amount >= 1.5 AND day < '2024-01-01' LIMIT 2",
				 "@p0 int, @p1 decimal(10,2), @p2 date");
	// A typed constant, as the rewriter's folding leaves `DATE '2024-01-01'`.
	ExpectParams("SELECT id FROM t WHERE day = CAST('2024-01-01' AS DATE) LIMIT 1", "@p0 date");
	ExpectVeto("SELECT id FROM t WHERE day = CAST('2024-01-01' AS TIMESTAMP) LIMIT 1");
	ExpectVeto("SELECT id FROM t WHERE id = TRY_CAST('5' AS INTEGER) LIMIT 1");
	ExpectSql("SELECT id FROM t WHERE 5 < id LIMIT 1", "SELECT TOP (1) [id] FROM [dbo].[t] WHERE (@p0 < [id])");
	ExpectSql("SELECT id FROM t WHERE name IS NULL AND code IS NOT NULL LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE (([name] IS NULL) AND ([code] IS NOT NULL))");
	ExpectSql("SELECT id FROM t WHERE id = 5 LIMIT 1", "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([id] = 5)", false);
	ExpectSql("SELECT id FROM t WHERE amount = 2 LIMIT 1", "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([amount] = 2.00)",
			  false);

	// A constant DuckDB and the server would compare differently stays local.
	ExpectVeto("SELECT id FROM t WHERE id = 2.5 LIMIT 1");			 // not exact in int
	ExpectVeto("SELECT id FROM t WHERE amount = 1.005 LIMIT 1");	 // rounds in decimal(10,2)
	ExpectVeto("SELECT id FROM t WHERE id = 99999999999 LIMIT 1");	 // does not fit int
	ExpectVeto("SELECT id FROM t WHERE name = 5 LIMIT 1");			 // number against a string
	ExpectVeto("SELECT id FROM t WHERE ts = '2024-01-01' LIMIT 1");	 // datetime2: PR C
	ExpectVeto("SELECT id FROM t WHERE id = NULL LIMIT 1");
	ExpectVeto("SELECT id FROM t WHERE id = code LIMIT 1");			 // column against column: PR C
	ExpectVeto("SELECT id FROM t WHERE lower(name) = 'a' LIMIT 1");	 // functions: PR C

	// ORDER BY: DuckDB's order only (D4), NULL placement emulated (with no LIMIT too, the ORDER BY rule).
	ExpectSql("SELECT id FROM t ORDER BY id DESC LIMIT 3", "SELECT TOP (3) [id] FROM [dbo].[t] ORDER BY [t].[id] DESC");
	ExpectSql("SELECT id FROM t ORDER BY amount LIMIT 3",
			  "SELECT TOP (3) [id] FROM [dbo].[t] ORDER BY CASE WHEN [t].[amount] IS NULL THEN 1 ELSE 0 END, "
			  "[t].[amount] ASC");
	ExpectSql("SELECT id FROM t ORDER BY amount DESC", "SELECT [id] FROM [dbo].[t] ORDER BY [t].[amount] DESC");
	// The placement differs: the CASE key places it, with no LIMIT too (the ORDER BY rule).
	ExpectSql("SELECT id FROM t ORDER BY amount",
			  "SELECT [id] FROM [dbo].[t] ORDER BY CASE WHEN [t].[amount] IS NULL THEN 1 ELSE 0 END, [t].[amount] ASC");
	ExpectSql("SELECT id FROM t ORDER BY code LIMIT 3",
			  "SELECT TOP (3) [id] FROM [dbo].[t] ORDER BY CASE WHEN [t].[code] IS NULL THEN 1 ELSE 0 END, "
			  "CAST([t].[code] AS "
			  "varbinary(20)) ASC, DATALENGTH([t].[code]) ASC");
	ExpectVeto("SELECT id FROM t ORDER BY name LIMIT 3");  // nvarchar never orders like DuckDB
	ExpectVeto("SELECT id FROM t ORDER BY ts LIMIT 3");	   // datetime2(7) is off the allow-list
	ExpectSql("SELECT id AS x, name FROM t ORDER BY x DESC LIMIT 3",
			  "SELECT TOP (3) [id] AS [x], [name] FROM [dbo].[t] ORDER BY [t].[id] DESC");
	ExpectSql("SELECT name, id FROM t ORDER BY 2 LIMIT 3",
			  "SELECT TOP (3) [name], [id] FROM [dbo].[t] ORDER BY [t].[id] ASC");
	// A bare ORDER BY name is a select-list alias first in T-SQL: the key is
	// qualified, so an alias named like another column cannot capture it.
	ExpectSql("SELECT id AS amount FROM t ORDER BY t.amount DESC LIMIT 3",
			  "SELECT TOP (3) [id] AS [amount] FROM [dbo].[t] ORDER BY [t].[amount] DESC");
	ExpectSql(
		"SELECT day AS id, id AS day FROM t ORDER BY 1 LIMIT 2",
		"SELECT TOP (2) [day] AS [id], [id] AS [day] FROM [dbo].[t] ORDER BY CASE WHEN [t].[day] IS NULL THEN 1 ELSE "
		"0 END, [t].[day] ASC");
	ExpectVeto("SELECT id FROM t ORDER BY 3 LIMIT 3");
	ExpectVeto("SELECT id FROM t ORDER BY id + 1 LIMIT 3");

	// The ORDER BY rule in a vehicle's own node (sort_in_duckdb): a key the server orders otherwise leaves the
	// ORDER BY and the LIMIT / OFFSET to DuckDB, by result-column position, when every key is a result column.
	ExpectSortedInDuckDB("SELECT id, name FROM t ORDER BY name LIMIT 3", "SELECT [id], [name] FROM [dbo].[t]", "2 ASC");
	ExpectSortedInDuckDB("SELECT id, name FROM t ORDER BY name DESC, 1 LIMIT 3 OFFSET 2",
						 "SELECT [id], [name] FROM [dbo].[t]", "2 DESC, 1 ASC");
	// A table column read as a result column, by its alias or qualified.
	ExpectSortedInDuckDB("SELECT id, name AS n FROM t ORDER BY n", "SELECT [id], [name] AS [n] FROM [dbo].[t]",
						 "2 ASC");
	ExpectSortedInDuckDB("SELECT name AS n, id FROM t ORDER BY t.name DESC LIMIT 1",
						 "SELECT [name] AS [n], [id] FROM [dbo].[t]", "1 DESC");
	// The server's order: sent, nothing left to DuckDB.
	ExpectSortedInDuckDB("SELECT id FROM t ORDER BY id DESC LIMIT 3",
						 "SELECT TOP (3) [id] FROM [dbo].[t] ORDER BY [t].[id] DESC", "");
	// No key that is not a result column: an expression, a column not read.
	ExpectSortedInDuckDB("SELECT id, name FROM t ORDER BY name || 'x' LIMIT 3", "", "");
	ExpectSortedInDuckDB("SELECT id FROM t ORDER BY name LIMIT 3", "", "");
	// #515, with UTF-8 collations: under a LIMIT a string key goes by its UTF-8 bytes, DuckDB's order, the server
	// cutting; with none the statement's own ORDER BY stays DuckDB's (no conversion for rows that come here anyway).
	ExpectUtf8Order("SELECT id, name FROM t ORDER BY name LIMIT 3",
					"SELECT TOP (3) [id], [name] FROM [dbo].[t] ORDER BY CASE WHEN [t].[name] IS NULL THEN 1 ELSE 0 "
					"END, CAST(CAST(CAST([t].[name] AS nvarchar(100)) COLLATE Latin1_General_100_BIN2_UTF8 AS "
					"varchar(300)) AS varbinary(300)) ASC, DATALENGTH([t].[name]) ASC",
					"");
	ExpectUtf8Order("SELECT id, name FROM t ORDER BY name", "SELECT [id], [name] FROM [dbo].[t]", "2 ASC");
	// Under DISTINCT the key must be a result column as written (145): not the bytes, DuckDB sorts.
	ExpectUtf8Order("SELECT DISTINCT name FROM t ORDER BY name LIMIT 3", "SELECT DISTINCT [name] FROM [dbo].[t]",
					"1 ASC");
	// No LIMIT, but a key that is no result column: DuckDB cannot sort above the vehicle, the server can, by the bytes.
	ExpectUtf8Order("SELECT id FROM t ORDER BY name",
					"SELECT [id] FROM [dbo].[t] ORDER BY CASE WHEN [t].[name] IS NULL THEN 1 ELSE 0 END, "
					"CAST(CAST(CAST([t].[name] AS "
					"nvarchar(100)) COLLATE Latin1_General_100_BIN2_UTF8 AS varchar(300)) AS varbinary(300)) ASC, "
					"DATALENGTH([t].[name]) ASC",
					"");
	// A key that is no result column, which DuckDB could not sort above the vehicle: the server's, by the bytes.
	ExpectUtf8Order("SELECT id FROM t ORDER BY name LIMIT 3",
					"SELECT TOP (3) [id] FROM [dbo].[t] ORDER BY CASE WHEN [t].[name] IS NULL THEN 1 ELSE 0 END, "
					"CAST(CAST(CAST([t].[name] AS nvarchar(100)) COLLATE Latin1_General_100_BIN2_UTF8 AS varchar(300)) "
					"AS varbinary(300)) ASC, DATALENGTH([t].[name]) ASC",
					"");
	// A code-page varchar through nvarchar; DESC puts NULLs last on both sides, the tie broken DESC.
	ExpectUtf8Order(
		"SELECT legacy FROM t ORDER BY legacy DESC LIMIT 2",
		"SELECT TOP (2) [legacy] FROM [dbo].[t] ORDER BY CAST(CAST(CAST([t].[legacy] AS nvarchar(30)) COLLATE "
		"Latin1_General_100_BIN2_UTF8 AS varchar(90)) AS varbinary(90)) DESC, DATALENGTH([t].[legacy]) DESC",
		"");
	// Nested, with no LIMIT: nothing sorts between it and the statement, so the server orders it.
	ExpectUtf8Order(
		"SELECT count(*) FROM (SELECT name FROM t ORDER BY name) s",
		"SELECT COUNT_BIG(*) AS [count_star()] FROM (SELECT [name] FROM [dbo].[t] ORDER BY CASE WHEN [t].[name] IS "
		"NULL THEN 1 ELSE 0 END, CAST(CAST(CAST([t].[name] AS nvarchar(100)) COLLATE Latin1_General_100_BIN2_UTF8 AS "
		"varchar(300)) AS varbinary(300)) ASC, DATALENGTH([t].[name]) ASC OFFSET 0 ROWS) AS [r1]",
		"");
	// A nested node's is not: nothing sorts between it and the statement around it.
	ExpectSortedInDuckDB("SELECT d.id FROM (SELECT id, name FROM t ORDER BY name LIMIT 3) d", "", "");
	// Review of #760: a key whose value the server computes otherwise (a division's NULL where DuckDB has inf, a
	// float aggregate's last bits), here or carried out of a derived table, is not DuckDB's to sort and cut by.
	ExpectSortedInDuckDB("SELECT id, id / tiny AS q FROM t ORDER BY q DESC LIMIT 1", "", "");
	ExpectSortedInDuckDB("SELECT id, id / tiny AS q FROM t ORDER BY 2 DESC LIMIT 1", "", "");
	ExpectSortedInDuckDB("SELECT flag, avg(ratio) AS a FROM t GROUP BY flag ORDER BY a LIMIT 2", "", "");
	ExpectSortedInDuckDB("SELECT s.q FROM (SELECT id / tiny AS q FROM t) s ORDER BY s.q LIMIT 1", "", "");
	// Two levels down, and under QUALIFY's wrapper (a second level over s).
	ExpectSortedInDuckDB("SELECT s.q FROM (SELECT d.q FROM (SELECT id / tiny AS q FROM t) d) s ORDER BY s.q LIMIT 1",
						 "", "");
	ExpectSortedInDuckDB(
		"SELECT id, q FROM (SELECT id, id / tiny AS q FROM t) s QUALIFY row_number() OVER (ORDER BY id) "
		"<= 7 ORDER BY q DESC LIMIT 1",
		"", "");
	// ... and in a condition: a value only, never an operand outside its node.
	ExpectVeto("SELECT s.q FROM (SELECT d.q FROM (SELECT id / tiny AS q FROM t) d) s WHERE s.q > 1");
	// Beside a key the server's value is a value only.
	ExpectSortedInDuckDB(
		"SELECT name, id / tiny AS q FROM t ORDER BY name LIMIT 2",
		"SELECT [name], (CAST([id] AS float) / NULLIF(CAST([tiny] AS float), 0)) AS [q] FROM [dbo].[t]", "1 ASC");

	// LIMIT / OFFSET.
	ExpectSql("SELECT id FROM t ORDER BY id LIMIT 3 OFFSET 2",
			  "SELECT [id] FROM [dbo].[t] ORDER BY [t].[id] ASC OFFSET 2 ROWS FETCH NEXT 3 ROWS ONLY");
	ExpectSql("SELECT id FROM t OFFSET 2", "SELECT [id] FROM [dbo].[t] ORDER BY (SELECT NULL) OFFSET 2 ROWS");
	ExpectVeto("SELECT id FROM t LIMIT 10%");

	// Arithmetic: same-type operands keep their type on both sides; a constant
	// is typed from its peer, as the binder types it.
	ExpectSql("SELECT id + 1 FROM t LIMIT 1", "SELECT TOP (1) ([id] + @p0) AS [(id + 1)] FROM [dbo].[t]");
	ExpectParams("SELECT id + 1 FROM t LIMIT 1", "@p0 int");
	ExpectSql("SELECT id * 2 AS x FROM t LIMIT 1", "SELECT TOP (1) ([id] * @p0) AS [x] FROM [dbo].[t]");
	ExpectSql("SELECT -id AS n FROM t LIMIT 1", "SELECT TOP (1) (-[id]) AS [n] FROM [dbo].[t]");
	ExpectVeto("SELECT id FROM t WHERE id + 1 > 5 LIMIT 1");  // DuckDB moves the constant (full review)
	ExpectSql("SELECT id FROM t WHERE id % 2 = 0 LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE (([id] % @p0) = @p1)");
	ExpectSql("SELECT amount + amount AS d FROM t LIMIT 1",
			  "SELECT TOP (1) ([amount] + [amount]) AS [d] FROM [dbo].[t]");
	ExpectSql(
		"SELECT id FROM t WHERE amount + 1 > 2 LIMIT 1",
		"SELECT TOP (1) [id] FROM [dbo].[t] WHERE (([amount] + @p0) > @p1)");  // a decimal: DuckDB computes it too
	ExpectSql("SELECT id + 1 FROM t LIMIT 1", "SELECT TOP (1) ([id] + CAST(1 AS int)) AS [(id + 1)] FROM [dbo].[t]",
			  false);
	// #515, past 38 digits: DECIMAL(38,10) on both sides while scale and integral part fit 38 digits...
	ExpectSql("SELECT wide + wide FROM t LIMIT 1",
			  "SELECT TOP (1) ([wide] + [wide]) AS [(wide + wide)] FROM [dbo].[t]");
	// ... past that both operands cast to DuckDB's DECIMAL(38, s), as DuckDB casts them.
	ExpectSql("SELECT wide + 123456789012345678901234567890.0 AS x FROM t LIMIT 1",
			  "SELECT TOP (1) (CAST([wide] AS decimal(38,10)) + CAST(@p0 AS decimal(38,10))) AS [x] FROM [dbo].[t]");
	ExpectVeto("SELECT mid * mid FROM t LIMIT 1");	// 8 digits of scale past 38: the server reduces it
	// A product past 38 digits of at most 6 digits of scale: DECIMAL(38, s) on both sides, nothing cast...
	ExpectSql("SELECT sum(amount) * 100.00 AS x FROM t LIMIT 1",
			  "SELECT TOP (1) (SUM([amount]) * @p0) AS [x] FROM [dbo].[t]");
	// ... and over a constant's own digits (0.0001000000 is DECIMAL(11,10)), the product cast to DuckDB's type.
	ExpectSql(
		"SELECT sum(amount) * 0.0001000000 AS x FROM t LIMIT 1",
		"SELECT TOP (1) CAST((SUM([amount]) * CAST(@p0 AS decimal(4,4))) AS decimal(38,12)) AS [x] FROM [dbo].[t]");
	// A comparison past 38 digits in DuckDB's DECIMAL(38, max(s)), the value not already of it cast to it (q11).
	ExpectSql("SELECT id FROM t GROUP BY id HAVING sum(amount) > sum(amount) * 0.0001000000 LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] GROUP BY [id] HAVING (CAST(SUM([amount]) AS decimal(38,12)) > "
			  "CAST((SUM([amount]) * CAST(@p0 AS decimal(4,4))) AS decimal(38,12)))");
	ExpectVeto("SELECT wide * id FROM t LIMIT 1");	// 10 digits of scale past 38, no constant to narrow
	// A constant's own digits of a smaller width: 12345678901234567890.000 (DECIMAL(23,3)) as decimal(20,0).
	ExpectSql("SELECT mid * 12345678901234567890.000 AS x FROM t LIMIT 1",
			  "SELECT TOP (1) CAST(([mid] * CAST(@p0 AS decimal(20,0))) AS decimal(38,7)) AS [x] FROM [dbo].[t]");
	// IN / BETWEEN past 38 digits: one common type over every value, each value not already of it cast; a NULL item
	// stays NULL.
	ExpectSql("SELECT id FROM t GROUP BY id HAVING sum(amount) BETWEEN min(wide) AND max(wide) LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] GROUP BY [id] HAVING (CAST(SUM([amount]) AS decimal(38,10)) BETWEEN "
			  "MIN([wide]) AND MAX([wide]))");
	ExpectSql("SELECT id FROM t GROUP BY id HAVING sum(amount) IN (min(wide), max(wide), NULL) LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] GROUP BY [id] HAVING (CAST(SUM([amount]) AS decimal(38,10)) IN "
			  "(MIN([wide]), MAX([wide]), NULL))");
	// Past 38 digits where the writer cannot cast: an IN subquery (its column is the subquery's).
	ExpectVeto("SELECT id FROM t WHERE wide IN (SELECT sum(amount) FROM t) LIMIT 1");
	// An integer SUM is HUGEINT to DuckDB, decimal(38,0) on the server: no arithmetic over it (review of #515).
	ExpectVeto("SELECT sum(id) + sum(id) AS x FROM t LIMIT 1");
	ExpectVeto("SELECT sum(id) - 1 AS x FROM t LIMIT 1");
	ExpectVeto("SELECT sum(id) * sum(id) AS x FROM t LIMIT 1");
	// Past 38 digits over a COALESCE: DuckDB's type of it, DECIMAL(11,3) (the literal's own DECIMAL(4,3) beside a
	// DECIMAL(10,2)), whose sum with a DECIMAL(38,10) the server computes at DuckDB's scale.
	ExpectSql("SELECT coalesce(amount, 1.000) + wide AS x FROM t LIMIT 1",
			  "SELECT TOP (1) (COALESCE(CAST([amount] AS decimal(11,3)), @p0) + [wide]) AS [x] FROM [dbo].[t]");
	// A string literal beside an exact numeric: DuckDB computes in DOUBLE or refuses (review of #817).
	ExpectVeto("SELECT amount + '0.1' AS x FROM t LIMIT 1");
	ExpectVeto("SELECT id FROM t WHERE amount * '2' > 1 LIMIT 1");
	ExpectVeto("SELECT id FROM t WHERE id + '5' > 1 LIMIT 1");
	// ... or where an overload over a temporal type makes the call ambiguous, a binder error (reviews of #817).
	ExpectVeto("SELECT '5' - id AS x FROM t LIMIT 1");	   // -(DATE, INTEGER)
	ExpectVeto("SELECT big * '5' AS x FROM u LIMIT 1");	   // *(BIGINT, INTERVAL)
	ExpectVeto("SELECT '5' * big AS x FROM u LIMIT 1");	   // *(INTERVAL, BIGINT)
	ExpectVeto("SELECT '5' / id AS x FROM t LIMIT 1");	   // /(INTERVAL, DOUBLE)
	ExpectVeto("SELECT '5' / ratio AS x FROM t LIMIT 1");  // beside a double too
	// Bound as the peer's type there (`x / '5'` as DOUBLE): sent.
	ExpectSql("SELECT id - '5' AS x FROM t LIMIT 1", "SELECT TOP (1) ([id] - @p0) AS [x] FROM [dbo].[t]");
	ExpectSql("SELECT '5' * id AS x FROM t LIMIT 1", "SELECT TOP (1) (@p0 * [id]) AS [x] FROM [dbo].[t]");
	ExpectSql("SELECT big + '5' AS x FROM u LIMIT 1", "SELECT TOP (1) ([big] + @p0) AS [x] FROM [dbo].[u]");
	ExpectSql("SELECT '5' - big AS x FROM u LIMIT 1", "SELECT TOP (1) (@p0 - [big]) AS [x] FROM [dbo].[u]");
	ExpectSql("SELECT id / '5' AS x FROM t LIMIT 1",
			  "SELECT TOP (1) (CAST([id] AS float) / NULLIF(CAST(@p0 AS float), 0)) AS [x] FROM [dbo].[t]");
	// #515: in DuckDB's type -- a product DuckDB caps at DECIMAL(18) cast to it, an int beside a decimal
	// DECIMAL(10,0), 2.5 its own DECIMAL(2,1).
	for (const auto &pushed : std::vector<std::pair<std::string, std::string>>{
			 {"SELECT amount * amount AS p FROM t LIMIT 1", "DECIMAL(18,4)"},
			 {"SELECT id + amount AS p FROM t LIMIT 1", "DECIMAL(13,2)"},
			 {"SELECT id + 2.5 AS p FROM t LIMIT 1", "DECIMAL(12,1)"}}) {
		WrittenQuery out;
		std::string why;
		if (!Write(pushed.first, out, why) || out.column_types[0].ToString() != pushed.second) {
			std::cerr << "FAIL: " << pushed.first << " (" << why << ") " << out.statement << "\n";
			failures++;
		}
	}
	ExpectSql("SELECT id FROM t WHERE amount * amount > 1 LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE (CAST(([amount] * [amount]) AS decimal(18,4)) > @p0)");
	// A product over a COALESCE with a constant: in DuckDB's type of it, DECIMAL(12,2) for a DECIMAL(5,2) beside an
	// integer literal (review of #515: it used to be guessed, and vetoed).
	ExpectSql(
		"SELECT id FROM t WHERE coalesce(small, 1) * amount > 1 LIMIT 1",
		"SELECT TOP (1) [id] FROM [dbo].[t] WHERE (CAST((COALESCE(CAST([small] AS decimal(12,2)), @p0) * [amount]) "
		"AS decimal(18,4)) > @p1)");
	ExpectSql(
		"SELECT id FROM t WHERE (coalesce(small, 1) + small) * amount > 1 LIMIT 1",
		"SELECT TOP (1) [id] FROM [dbo].[t] WHERE (CAST(((COALESCE(CAST([small] AS decimal(12,2)), @p0) + [small]) "
		"* [amount]) AS decimal(18,4)) > @p1)");
	ExpectVeto("SELECT name + 1 FROM t LIMIT 1");	 // not a number
	ExpectVeto("SELECT amount % 2 FROM t LIMIT 1");	 // T-SQL % takes integers only (8117)
	ExpectVeto("SELECT -code FROM t LIMIT 1");
	ExpectVeto("SELECT id + 1 AS x FROM t ORDER BY x LIMIT 1");	 // ORDER BY a computed column
	ExpectVeto("SELECT id + 1 FROM t ORDER BY 1 LIMIT 1");
	ExpectVeto("SELECT abs(id) FROM t LIMIT 1");  // functions: a later step

	// Division: DuckDB's `/` is floating (5 / 2 = 2.5); a zero divisor gives
	// NULL on the server where DuckDB says inf -- the recorded divergence.
	ExpectSql("SELECT id / 2 AS h FROM t LIMIT 1",
			  "SELECT TOP (1) (CAST([id] AS float) / NULLIF(CAST(@p0 AS float), 0)) AS [h] FROM [dbo].[t]");
	ExpectSql(
		"SELECT id / 2 AS h FROM t LIMIT 1",
		"SELECT TOP (1) (CAST([id] AS float) / NULLIF(CAST(CAST(2.0 AS float) AS float), 0)) AS [h] FROM [dbo].[t]",
		false);
	ExpectParams("SELECT id / 2.5 AS h FROM t LIMIT 1", "@p0 float");
	ExpectVeto("SELECT id FROM t WHERE amount / id > 0.5 LIMIT 1");	 // a zero divisor would change the rows
	ExpectVeto("SELECT CASE WHEN id / 2 > 1 THEN id END FROM t LIMIT 1");
	ExpectVeto("SELECT name / 2 FROM t LIMIT 1");
	// Spec 103 D8: an alias that is not valid UTF-8 cannot be sent; the statement is DuckDB's. DuckDB's parser takes no
	// such text, so the alias is set on the parsed statement.
	{
		WrittenQuery out;
		std::string why;
		if (WriteWith(SQLWriterOptions(), "SELECT id FROM t LIMIT 1", out, why, "caf\xE9") ||
			why != "MSSQL: identifier is not valid UTF-8: \"caf\\xE9\"") {
			std::cerr << "FAIL: an alias that is not valid UTF-8: " << out.statement << " " << why << "\n";
			failures++;
		}
	}

	// Widening casts only.
	ExpectSql("SELECT CAST(id AS BIGINT) AS b FROM t LIMIT 1",
			  "SELECT TOP (1) CAST([id] AS bigint) AS [b] FROM [dbo].[t]");
	ExpectSql("SELECT CAST(amount AS DOUBLE) AS d FROM t LIMIT 1",
			  "SELECT TOP (1) CAST([amount] AS float) AS [d] FROM [dbo].[t]");
	ExpectVeto("SELECT CAST(id AS SMALLINT) FROM t LIMIT 1");  // narrowing can fail differently
	ExpectVeto("SELECT CAST(id AS VARCHAR) FROM t LIMIT 1");   // formatting is DuckDB's
	ExpectVeto("SELECT TRY_CAST(id AS BIGINT) FROM t LIMIT 1");
	// A UTINYINT target is rank 1, so it passes the widening gate over a
	// tinyint column and must render as `tinyint`. It used to fall through the
	// arm list to `bigint`, and then the server computed in bigint what DuckDB
	// overflows in UINT8 (roborev 1819 finding 1).
	ExpectSql("SELECT CAST(tiny AS UTINYINT) AS u FROM t LIMIT 1",
			  "SELECT TOP (1) CAST([tiny] AS tinyint) AS [u] FROM [dbo].[t]");
	ExpectSql("SELECT CAST(tiny AS INTEGER) AS w FROM t LIMIT 1",
			  "SELECT TOP (1) CAST([tiny] AS int) AS [w] FROM [dbo].[t]");
	ExpectVeto("SELECT CAST(id AS UTINYINT) FROM t LIMIT 1");  // narrowing

	// The overflow agreement for a narrow integer peer rests on the constant
	// carrying the COLUMN's type: `tinyint + <tinyint>` is tinyint on the server
	// and overflows at 255 + 1, exactly as DuckDB overflows UINT8. A parameter
	// takes it from DeclarationForColumn; an UNPARAMETERISED literal takes it
	// from the CAST that BindConstant wraps it in -- without which T-SQL would
	// read `1` as an int, widen the sum to 256 and return a row where DuckDB
	// raises. Only the parameterised form was pinned; roborev 1821 finding 5
	// read the literal as bare, which it is not, so both forms are pinned now.
	ExpectSql("SELECT tiny + 1 AS s FROM t LIMIT 1", "SELECT TOP (1) ([tiny] + @p0) AS [s] FROM [dbo].[t]");
	ExpectSql("SELECT tiny + 1 AS s FROM t LIMIT 1",
			  "SELECT TOP (1) ([tiny] + CAST(1 AS tinyint)) AS [s] FROM [dbo].[t]", /*parameterize=*/false);
	ExpectSql("SELECT id + 1 AS s FROM t LIMIT 1", "SELECT TOP (1) ([id] + CAST(1 AS int)) AS [s] FROM [dbo].[t]",
			  /*parameterize=*/false);

	// CASE, COALESCE, NULLIF: one type for every branch. Over exact numerics a CASE / COALESCE is DuckDB's type of it
	// (TryGetMaxLogicalType over its branches, folded as DuckDB's binder folds them), every branch sent in it.
	ExpectSql("SELECT CASE WHEN id > 1 THEN id ELSE 0 END AS c FROM t LIMIT 1",
			  "SELECT TOP (1) CASE WHEN ([id] > @p0) THEN [id] ELSE @p1 END AS [c] FROM [dbo].[t]");
	ExpectSql("SELECT coalesce(amount, 0) AS c FROM t LIMIT 1",
			  "SELECT TOP (1) COALESCE(CAST([amount] AS decimal(12,2)), @p0) AS [c] FROM [dbo].[t]");
	ExpectParams("SELECT coalesce(amount, 0) AS c FROM t LIMIT 1", "@p0 decimal(12,2)");
	{
		// The result column is DuckDB's DECIMAL(12,2).
		WrittenQuery out;
		std::string why;
		if (!Write("SELECT coalesce(amount, 0) AS c FROM t LIMIT 1", out, why) ||
			out.column_types[0] != LogicalType::DECIMAL(12, 2)) {
			std::cerr << "FAIL: coalesce(amount, 0) (" << why << ") " << out.statement << "\n";
			failures++;
		}
	}
	// A literal of the column's type or narrower keeps it: no cast; a string literal is cast to it as DuckDB casts it.
	ExpectSql("SELECT coalesce(amount, 1.5) AS c FROM t LIMIT 1",
			  "SELECT TOP (1) COALESCE([amount], @p0) AS [c] FROM [dbo].[t]");
	ExpectParams("SELECT coalesce(amount, '1.5') AS c FROM t LIMIT 1", "@p0 decimal(10,2)");
	// An integer literal takes an integer column's type where it fits, else its own: BIGINT here.
	ExpectSql("SELECT coalesce(id, 3000000000) AS c FROM t LIMIT 1",
			  "SELECT TOP (1) COALESCE(CAST([id] AS bigint), @p0) AS [c] FROM [dbo].[t]");
	ExpectParams("SELECT coalesce(id, 3000000000) AS c FROM t LIMIT 1", "@p0 bigint");
	ExpectSql("SELECT CASE WHEN id > 1 THEN 1 ELSE small END AS c FROM t LIMIT 1",
			  "SELECT TOP (1) CASE WHEN ([id] > @p0) THEN @p1 ELSE CAST([small] AS decimal(12,2)) END AS [c] FROM "
			  "[dbo].[t]");
	// The fold's order is DuckDB's (measured on 2.0.1): a CASE from its ELSE, a COALESCE from its first operand. A
	// NULL met first and an integer literal combine to INTEGER, which a tinyint met after them then takes; an integer
	// literal met with the tinyint alone takes its UTINYINT (`coalesce(1, tiny)` is UTINYINT too).
	ExpectSql(
		"SELECT CASE WHEN flag THEN 1 WHEN id > 1 THEN tiny END AS c FROM t LIMIT 1",
		"SELECT TOP (1) CASE WHEN ([flag] = 1) THEN @p1 WHEN ([id] > @p0) THEN CAST([tiny] AS int) ELSE NULL END AS "
		"[c] FROM [dbo].[t]");
	ExpectParams("SELECT CASE WHEN flag THEN 1 WHEN id > 1 THEN tiny END AS c FROM t LIMIT 1", "@p0 int, @p1 int");
	ExpectSql("SELECT CASE WHEN flag THEN tiny ELSE 1 END AS c FROM t LIMIT 1",
			  "SELECT TOP (1) CASE WHEN ([flag] = 1) THEN [tiny] ELSE @p0 END AS [c] FROM [dbo].[t]");
	ExpectParams("SELECT CASE WHEN flag THEN tiny ELSE 1 END AS c FROM t LIMIT 1", "@p0 tinyint");
	ExpectSql("SELECT coalesce(NULL, 1, tiny) AS c FROM t LIMIT 1",
			  "SELECT TOP (1) COALESCE(NULL, @p0, CAST([tiny] AS int)) AS [c] FROM [dbo].[t]");
	ExpectSql("SELECT coalesce(tiny, NULL, 1) AS c FROM t LIMIT 1",
			  "SELECT TOP (1) COALESCE([tiny], NULL, @p0) AS [c] FROM [dbo].[t]");
	ExpectParams("SELECT coalesce(tiny, NULL, 1) AS c FROM t LIMIT 1", "@p0 tinyint");
	// Unparameterized, a constant says its type itself.
	ExpectSql(
		"SELECT coalesce(amount, 0) AS c FROM t LIMIT 1",
		"SELECT TOP (1) COALESCE(CAST([amount] AS decimal(12,2)), CAST(0.00 AS decimal(12,2))) AS [c] FROM [dbo].[t]",
		false);
	// Not an exact numeric of DuckDB's: a literal with an exponent (DOUBLE), one past BIGINT (HUGEINT).
	ExpectVeto("SELECT coalesce(id, 1e3) AS c FROM t LIMIT 1");
	// substring (TPC-H q22): SUBSTRING where the server counts characters as DuckDB does -- a UTF-8 varchar, a
	// single-byte page the client transcodes, an nvarchar under an _SC / 140 collation --, a constant start >= 1 and
	// length >= 0; two arguments take the rest of the string.
	ExpectSql("SELECT substring(code, 2, 3) AS s FROM t LIMIT 1",
			  "SELECT TOP (1) SUBSTRING([code], 2, 3) AS [s] FROM [dbo].[t]");
	ExpectSql("SELECT substr(code, 2) AS s FROM t LIMIT 1",
			  "SELECT TOP (1) SUBSTRING([code], 2, 2147483647) AS [s] FROM [dbo].[t]");
	ExpectSql("SELECT id FROM t WHERE substring(legacy, 1, 2) IN ('ab', 'cd') LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE (SUBSTRING([legacy], 1, 2) IN (@p0, @p1))");
	// Out of a derived table as a column of its collation: grouped as one.
	ExpectSql(
		"SELECT d.s, count(*) AS n FROM (SELECT substring(legacy, 1, 2) AS s FROM t) d GROUP BY d.s",
		"SELECT [r1].[s] AS [s], COUNT_BIG(*) AS [n] FROM (SELECT SUBSTRING([legacy], 1, 2) AS [s] FROM [dbo].[t]) "
		"AS [r1] GROUP BY [r1].[s]");
	ExpectVeto("SELECT substring(name, 1, 2) FROM t LIMIT 1");	 // an nvarchar counted in UTF-16 code units
	ExpectVeto("SELECT substring(code, 0, 2) FROM t LIMIT 1");	 // a start below 1
	ExpectVeto("SELECT substring(code, -2, 2) FROM t LIMIT 1");	 // from the end in DuckDB
	ExpectVeto("SELECT substring(code, 1, -1) FROM t LIMIT 1");	 // a negative length
	ExpectVeto("SELECT substring(code, id, 2) FROM t LIMIT 1");	 // not a constant
	ExpectVeto("SELECT substring(id, 1, 2) FROM t LIMIT 1");	 // not a string
	// A COALESCE of one operand is that operand: T-SQL's takes two at least.
	ExpectSql("SELECT coalesce(id) AS c FROM t LIMIT 1", "SELECT TOP (1) [id] AS [c] FROM [dbo].[t]");
	ExpectVeto("SELECT coalesce(id, 9223372036854775808) AS c FROM t LIMIT 1");
	// Past 38 digits DuckDB keeps the integral digits and cuts the scale, DECIMAL(38,9) here: the DECIMAL(38,10) column
	// cast to it, rounded half away from zero on both sides.
	ExpectSql("SELECT coalesce(wide, 12345678901234567890123456789.5) AS c FROM t LIMIT 1",
			  "SELECT TOP (1) COALESCE(CAST([wide] AS decimal(38,9)), @p0) AS [c] FROM [dbo].[t]");
	// A literal past T's scale is cast to T as DuckDB casts it, rounded half away from zero, and sent so (review of
	// #825).
	ExpectSql("SELECT coalesce(wide, 0.12345678905) AS c FROM t LIMIT 1",
			  "SELECT TOP (1) COALESCE([wide], CAST(0.1234567891 AS decimal(38,10))) AS [c] FROM [dbo].[t]", false);
	ExpectSql("SELECT nullif(id, 0) AS c FROM t LIMIT 1", "SELECT TOP (1) NULLIF([id], @p0) AS [c] FROM [dbo].[t]");
	// NULLIF is its first operand's type on both sides: a result column even beside a decimal. (On the 2.0 pin DuckDB's
	// nullif is a macro its rewriter keeps local; this is the writer for a DuckDB that hands it over.)
	ExpectSql("SELECT nullif(amount, 0) AS c FROM t LIMIT 1",
			  "SELECT TOP (1) NULLIF([amount], @p0) AS [c] FROM [dbo].[t]");
	ExpectSql("SELECT CASE WHEN flag THEN id END AS c FROM t LIMIT 1",
			  "SELECT TOP (1) CASE WHEN ([flag] = 1) THEN [id] ELSE NULL END AS [c] FROM [dbo].[t]");
	ExpectSql("SELECT id FROM t WHERE flag LIMIT 1", "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([flag] = 1)");
	// Integer literals only: typed as DuckDB types the expression (its literals' own: INTEGER, BIGINT past INTEGER's
	// range, -2147483648 included), int / bigint parameters; anything else among them, or nothing but NULL, vetoes.
	ExpectSql("SELECT CASE WHEN flag THEN 1 END AS c FROM t LIMIT 1",
			  "SELECT TOP (1) CASE WHEN ([flag] = 1) THEN @p0 ELSE NULL END AS [c] FROM [dbo].[t]");
	ExpectParams("SELECT CASE WHEN flag THEN 1 ELSE 0 END AS c FROM t LIMIT 1", "@p0 int, @p1 int");
	ExpectParams("SELECT CASE WHEN flag THEN 3000000000 ELSE 0 END AS c FROM t LIMIT 1", "@p0 bigint, @p1 bigint");
	ExpectParams("SELECT CASE WHEN flag THEN -2147483648 ELSE 0 END AS c FROM t LIMIT 1", "@p0 bigint, @p1 bigint");
	ExpectSql("SELECT CASE WHEN flag THEN 1 ELSE 0 END AS c FROM t LIMIT 1",
			  "SELECT TOP (1) CASE WHEN ([flag] = 1) THEN CAST(1 AS int) ELSE CAST(0 AS int) END AS [c] FROM [dbo].[t]",
			  false);
	ExpectVeto("SELECT CASE WHEN flag THEN 9223372036854775808 ELSE 0 END AS c FROM t LIMIT 1");  // HUGEINT
	ExpectVeto("SELECT CASE WHEN flag THEN 1.5 ELSE 0 END AS c FROM t LIMIT 1");				  // a decimal
	ExpectVeto("SELECT CASE WHEN flag THEN NULL END AS c FROM t LIMIT 1");						  // no type at all
	// COALESCE the same, through its NULL-consuming path (review of #761): DuckDB's rewriter folds a constants-only
	// COALESCE before the writer, the parser here does not.
	ExpectSql("SELECT coalesce(NULL, 1) AS c FROM t LIMIT 1",
			  "SELECT TOP (1) COALESCE(NULL, @p0) AS [c] FROM [dbo].[t]");
	ExpectParams("SELECT coalesce(NULL, 1) AS c FROM t LIMIT 1", "@p0 int");
	ExpectParams("SELECT coalesce(1, 3000000000) AS c FROM t LIMIT 1", "@p0 bigint, @p1 bigint");
	ExpectVeto("SELECT coalesce(NULL, NULL) AS c FROM t LIMIT 1");
	ExpectVeto("SELECT coalesce(1, 1.5) AS c FROM t LIMIT 1");
	ExpectVeto("SELECT id FROM t WHERE id LIMIT 1");  // an int is not a condition
	// An int and a decimal: DECIMAL(12,2), both cast to it.
	ExpectSql("SELECT CASE WHEN id > 1 THEN id ELSE amount END AS c FROM t LIMIT 1",
			  "SELECT TOP (1) CASE WHEN ([id] > @p0) THEN CAST([id] AS decimal(12,2)) ELSE CAST([amount] AS "
			  "decimal(12,2)) END AS [c] FROM [dbo].[t]");
	ExpectVeto("SELECT CASE WHEN id > 1 THEN id ELSE ratio END FROM t LIMIT 1");  // an int and a float
	ExpectVeto("SELECT coalesce(name, code) FROM t LIMIT 1");					  // two collations
	// A code-page varchar in a computed value: transcoded by its wire collation (spec
	// 092 D8); without that it would arrive as bytes.
	ExpectSql("SELECT coalesce(legacy, 'x') FROM t LIMIT 1",
			  "SELECT TOP (1) COALESCE([legacy], @p0) AS [COALESCE(legacy, 'x')] FROM [dbo].[t]");
	ExpectServerCast("SELECT coalesce(legacy, 'x') FROM t LIMIT 1", "");
	// 2.0 widens DuckDB's type: DECIMAL(11,1).
	ExpectSql(
		"SELECT CASE WHEN id > 1 THEN id ELSE 2.0 END AS c FROM t LIMIT 1",
		"SELECT TOP (1) CASE WHEN ([id] > @p0) THEN CAST([id] AS decimal(11,1)) ELSE @p1 END AS [c] FROM [dbo].[t]");
	{
		// #515: 2.0 is DuckDB's DECIMAL(2,1), declared so: id + 2.0 is DECIMAL(12,1) on both sides.
		WrittenQuery out;
		std::string why;
		if (!Write("SELECT id + 2.0 AS x FROM t LIMIT 1", out, why) ||
			out.column_types[0] != LogicalType::DECIMAL(12, 1)) {
			std::cerr << "FAIL: id + 2.0 (" << why << ") " << out.statement << "\n";
			failures++;
		}
	}
	ExpectSql("SELECT id FROM t WHERE id = 2.0 LIMIT 1", "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([id] = @p0)");
	ExpectSql("SELECT coalesce(name, 'none') AS c FROM t LIMIT 1",
			  "SELECT TOP (1) COALESCE([name], @p0) AS [c] FROM [dbo].[t]");
	ExpectSql("SELECT coalesce(name, 'none') AS c FROM t LIMIT 1",
			  "SELECT TOP (1) COALESCE([name], CAST(N'none' AS nvarchar(100))) AS [c] FROM [dbo].[t]", false);
	ExpectVeto("SELECT coalesce(code, 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa') FROM t LIMIT 1");  // wider than varchar(20)
	ExpectVeto("SELECT coalesce(id / 2, 0) FROM t LIMIT 1");  // COALESCE would hide the zero-divisor NULL
	ExpectSql("SELECT CASE WHEN id > 1 THEN id / 2 END AS h FROM t LIMIT 1",
			  "SELECT TOP (1) CASE WHEN ([id] > @p0) THEN (CAST([id] AS float) / NULLIF(CAST(@p1 AS float), 0)) ELSE "
			  "NULL END AS "
			  "[h] FROM [dbo].[t]");

	// IN / NOT IN, BETWEEN, LIKE / NOT LIKE, value against value.
	ExpectSql("SELECT id FROM t WHERE id IN (1, 2) LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([id] IN (@p0, @p1))");
	ExpectParams("SELECT id FROM t WHERE id IN (1, 2) LIMIT 1", "@p0 int, @p1 int");
	ExpectSql("SELECT id FROM t WHERE id NOT IN (1, NULL) LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE (NOT ([id] IN (@p0, NULL)))");
	ExpectSql("SELECT id FROM t WHERE amount BETWEEN 1 AND 2 LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([amount] BETWEEN @p0 AND @p1)");
	ExpectSql("SELECT id FROM t WHERE name LIKE 'a[b%' LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([name] LIKE N'a[[]b%')", false);
	ExpectSql("SELECT id FROM t WHERE name NOT LIKE 'x%' LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE (NOT ([name] LIKE @p0))");
	ExpectSql("SELECT id FROM t WHERE amount > amount LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([amount] > [amount])");
	ExpectSql("SELECT id FROM t WHERE name = legacy LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([name] = [legacy])");
	ExpectSql("SELECT id FROM t WHERE id + 1 IS NULL LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE (([id] + @p0) IS NULL)");
	ExpectVeto("SELECT id FROM t WHERE name = code LIMIT 1");  // two collations: 468
	// Two exact numeric types: compared exactly on both sides (#515).
	ExpectSql("SELECT id FROM t WHERE id = amount LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([id] = [amount])");
	// A double and a decimal of up to 15 digits: in DOUBLE, the decimal cast as DuckDB casts it (correctly rounded
	// on both sides, measured).
	ExpectSql("SELECT id FROM t WHERE ratio = amount LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([ratio] = CAST([amount] AS float))");
	ExpectVeto("SELECT id FROM t WHERE ratio = wide LIMIT 1");	// a decimal past 15 digits
	// IN / BETWEEN with a DOUBLE among them: DuckDB compares all in DOUBLE, so every exact one is cast, not only the
	// one beside the DOUBLE (review: `i BETWEEN d AND r` compared i and d exactly on the server).
	ExpectSql("SELECT id FROM t WHERE amount BETWEEN id AND ratio LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE (CAST([amount] AS float) BETWEEN CAST([id] AS float) AND "
			  "[ratio])");
	ExpectSql("SELECT id FROM t WHERE id IN (amount, ratio) LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE (CAST([id] AS float) IN (CAST([amount] AS float), [ratio]))");
	ExpectVeto("SELECT id FROM t WHERE id BETWEEN mid AND ratio LIMIT 1");	// a decimal(19,4): past 53 bits
	ExpectVeto("SELECT id FROM t WHERE id IN (wide, ratio) LIMIT 1");
	// A string constant there would be bound against the exact operand, rounded to its scale, where DuckDB casts it to
	// DOUBLE (review): not sent.
	ExpectVeto("SELECT id FROM t WHERE amount IN (ratio, '2.554') LIMIT 1");
	ExpectVeto("SELECT id FROM t WHERE amount BETWEEN '2.554' AND ratio LIMIT 1");
	// Bound against the DOUBLE -- IN's value, BETWEEN's input -- it is cast to DOUBLE as DuckDB casts it (review of
	// #828).
	ExpectSql("SELECT id FROM t WHERE ratio IN ('1.5', '2') LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([ratio] IN (@p0, @p1))");
	ExpectSql("SELECT id FROM t WHERE ratio BETWEEN '1' AND '2' LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([ratio] BETWEEN @p0 AND @p1)");
	ExpectSql("SELECT id FROM t WHERE ratio IN (amount, '1.5') LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([ratio] IN (CAST([amount] AS float), @p0))");
	ExpectSql("SELECT id FROM t GROUP BY id HAVING avg(id) IN ('1.5', '2')",
			  "SELECT [id] FROM [dbo].[t] GROUP BY [id] HAVING ((CAST(SUM(CAST([id] AS decimal(38,0))) AS float) / "
			  "CAST(COUNT_BIG([id]) AS float)) IN (@p0, @p1))");
	// A numeric one is bound only where exact: sent, cast with the rest.
	ExpectSql("SELECT id FROM t WHERE amount IN (ratio, 2.5) LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE (CAST([amount] AS float) IN ([ratio], CAST(@p0 AS float)))");
	ExpectVeto("SELECT id FROM t WHERE name ILIKE 'x%' LIMIT 1");
	ExpectVeto("SELECT id FROM t WHERE name GLOB 'x*' LIMIT 1");
	ExpectVeto("SELECT id FROM t WHERE name LIKE 'x!%' ESCAPE '!' LIMIT 1");
	ExpectVeto("SELECT id FROM t WHERE id LIKE '1%' LIMIT 1");		// LIKE over an int
	ExpectVeto("SELECT id FROM t WHERE name LIKE legacy LIMIT 1");	// pattern not a constant

	// Everything outside the writer's vocabulary is a veto, never a guess.
	ExpectVeto("SELECT rowid FROM t LIMIT 1");
	ExpectVeto("SELECT * EXCLUDE (id) FROM t LIMIT 1");
	ExpectVeto("SELECT id, id FROM t LIMIT 1");
	ExpectVeto("SELECT id FROM w LIMIT 1");
	ExpectSql("SELECT t.id FROM t, t AS u LIMIT 1",
			  "SELECT TOP (1) [r1].[id] AS [id] FROM [dbo].[t] AS [r1] CROSS JOIN [dbo].[t] AS [r2]");
	// An unused CTE is left out: DuckDB does not bind one either.
	ExpectSql("WITH c AS (SELECT 1) SELECT id FROM t LIMIT 1", "SELECT TOP (1) [id] FROM [dbo].[t]");
	ExpectVeto("SELECT other.id FROM t LIMIT 1");

	// Aggregates (PR D): COUNT as COUNT_BIG, an integer SUM as decimal(38,0)
	// (cast back to HUGEINT after the read), AVG as an exact sum divided.
	ExpectSql("SELECT count(*) FROM t", "SELECT COUNT_BIG(*) AS [count_star()] FROM [dbo].[t]");
	ExpectSql("SELECT count(1) AS n FROM t", "SELECT COUNT_BIG(*) AS [n] FROM [dbo].[t]");
	ExpectSql("SELECT count(DISTINCT name) AS n FROM t", "SELECT COUNT_BIG(DISTINCT [name]) AS [n] FROM [dbo].[t]");
	ExpectSql("SELECT sum(id) AS s, sum(amount) AS a FROM t",
			  "SELECT SUM(CAST([id] AS decimal(38,0))) AS [s], SUM([amount]) AS [a] FROM [dbo].[t]");
	// An average by DuckDB's formula: the exact sum as a double over the count (times 10^scale) as a double.
	ExpectSql("SELECT avg(id) AS a FROM t",
			  "SELECT (CAST(SUM(CAST([id] AS decimal(38,0))) AS float) / CAST(COUNT_BIG([id]) AS float)) AS [a] FROM "
			  "[dbo].[t]");
	ExpectSql("SELECT avg(amount) AS a FROM t",
			  "SELECT (CAST(SUM([amount]) * 100 AS float) / (CAST(COUNT_BIG([amount]) AS float) * 1E2)) AS [a] FROM "
			  "[dbo].[t]");
	// Past 18 digits DuckDB sums in HUGEINT: the old form, approximate.
	ExpectSql("SELECT avg(wide) AS a FROM t",
			  "SELECT CAST(SUM([wide]) AS float) / COUNT_BIG([wide]) AS [a] FROM [dbo].[t]");
	ExpectVeto("SELECT id FROM t GROUP BY id HAVING avg(wide) > 1");
	// Exact, so a condition takes it, and a product with a constant, whose bounds rule an overflow out.
	ExpectSql("SELECT id FROM t GROUP BY id HAVING avg(amount) > 1",
			  "SELECT [id] FROM [dbo].[t] GROUP BY [id] HAVING ((CAST(SUM([amount]) * 100 AS float) / "
			  "(CAST(COUNT_BIG([amount]) AS float) * 1E2)) > @p0)");
	ExpectSql("SELECT id, 0.2 * avg(amount) AS a FROM t GROUP BY id",
			  "SELECT [id], (@p0 * (CAST(SUM([amount]) * 100 AS float) / (CAST(COUNT_BIG([amount]) AS float) * 1E2))) "
			  "AS [a] FROM [dbo].[t] GROUP BY [id]");
	ExpectParams("SELECT id, 0.2 * avg(amount) AS a FROM t GROUP BY id", "@p0 float");
	// A string beside a DOUBLE: DuckDB matches `*(DOUBLE, INTERVAL)` as well, a binder error (review).
	ExpectVeto("SELECT id, avg(amount) * '2' AS a FROM t GROUP BY id");
	ExpectVeto("SELECT id, '2' * avg(amount) AS a FROM t GROUP BY id");
	// A correlated subquery's average in a condition stays with DuckDB, EXISTS included (SQL Server does not
	// decorrelate its SUM and COUNT_BIG).
	ExpectVeto("SELECT id FROM t WHERE amount < (SELECT 0.5 * avg(big) FROM u WHERE u.t_id = t.id)");
	ExpectVeto(
		"SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id GROUP BY u.t_id HAVING avg(u.big) > 1)");
	// Uncorrelated, it goes.
	ExpectSql(
		"SELECT id FROM t WHERE amount < (SELECT 0.5 * avg(big) FROM u)",
		"SELECT [r1].[id] AS [id] FROM [dbo].[t] AS [r1] WHERE (CAST([r1].[amount] AS float) < (SELECT (@p0 * "
		"(CAST(SUM(CAST([r2].[big] AS decimal(38,0))) AS float) / CAST(COUNT_BIG([r2].[big]) AS float))) AS [(0.5 * "
		"avg(big))] FROM [dbo].[u] AS [r2]))");
	// A float column has no bound: its arithmetic overflows to inf in DuckDB, 8115 on the server.
	ExpectVeto("SELECT ratio * 2.0 AS r FROM t");
	ExpectVeto("SELECT id, avg(ratio) * 2.0 AS a FROM t GROUP BY id");
	ExpectSql("SELECT avg(ratio) AS a, stddev(ratio) AS s, var_pop(id) AS v FROM t",
			  "SELECT AVG([ratio]) AS [a], STDEV([ratio]) AS [s], VARP([id]) AS [v] FROM [dbo].[t]");
	ExpectSql("SELECT min(flag) AS f, max(day) AS d FROM t",
			  "SELECT CAST(MIN(CAST([flag] AS tinyint)) AS bit) AS [f], MAX([day]) AS [d] FROM [dbo].[t]");
	{
		WrittenQuery out;
		std::string why;
		if (!Write("SELECT sum(id) AS s, count(*) AS c, max(day) AS d FROM t", out, why) ||
			out.cast_types[0] != LogicalType::HUGEINT || out.column_types[0].id() != LogicalTypeId::INVALID ||
			out.column_types[1] != LogicalType::BIGINT || out.cast_types[1].id() != LogicalTypeId::INVALID ||
			out.column_types[2] != LogicalType::DATE || out.column_names[0] != "s") {
			std::cerr << "FAIL: aggregate result types (" << why << ")\n";
			failures++;
		}
	}
	{
		// COALESCE / CASE over an integer SUM stays HUGEINT: cast back as is.
		WrittenQuery out;
		std::string why;
		if (!Write("SELECT coalesce(sum(id), 0) AS s FROM t", out, why) || out.cast_types[0] != LogicalType::HUGEINT) {
			std::cerr << "FAIL: coalesce(sum(id), 0) is not cast back to HUGEINT (" << why << ")\n";
			failures++;
		}
	}
	ExpectVeto("SELECT coalesce(sum(id), sum(amount)) FROM t");
	ExpectVeto("SELECT -sum(id) FROM t");
	ExpectVeto("SELECT min(name) FROM t");	// strings order by collation (#362)
	ExpectVeto("SELECT max(ts) FROM t");	// datetime2(7) is off the order list
	ExpectVeto("SELECT sum(flag) FROM t");	// bit
	ExpectVeto("SELECT sum(name) FROM t");
	// FILTER as CASE (PR E2): a row the condition does not take is a NULL the
	// aggregate skips; COUNT(*) counts the CASE's 1s.
	ExpectSql("SELECT count(*) FILTER (WHERE id > 1) AS c, sum(id) FILTER (WHERE flag) AS s FROM t",

			  "SELECT COUNT_BIG(CASE WHEN ([id] > 1) THEN 1 END) AS [c], SUM(CAST(CASE WHEN ([flag] = 1) THEN [id] END "
			  "AS decimal(38,0))) AS [s] FROM [dbo].[t]",
			  false);
	ExpectSql(
		"SELECT count(DISTINCT day) FILTER (WHERE amount IS NOT NULL) AS c, max(amount) FILTER (WHERE id < 3) AS m "
		"FROM t",

		"SELECT COUNT_BIG(DISTINCT CASE WHEN ([amount] IS NOT NULL) THEN [day] END) AS [c], MAX(CASE WHEN ([id] < 3) "
		"THEN [amount] END) AS [m] FROM [dbo].[t]",
		false);
	ExpectVeto("SELECT count(*) FILTER (WHERE count(*) > 1) FROM t");  // an aggregate in the filter
	ExpectSql(
		"SELECT avg(id) FILTER (WHERE flag) AS a, max(flag) FILTER (WHERE id > 1) AS m, count(1) FILTER (WHERE id > 2) "
		"AS c FROM t",

		"SELECT (CAST(SUM(CAST(CASE WHEN ([flag] = 1) THEN [id] END AS decimal(38,0))) AS float) / "
		"CAST(COUNT_BIG(CASE WHEN ([flag] = 1) THEN [id] END) AS float)) AS [a], CAST(MAX(CAST(CASE WHEN ([id] > 1) "
		"THEN [flag] END AS tinyint)) AS bit) AS [m], COUNT_BIG(CASE WHEN ([id] > 2) THEN 1 END) AS [c] FROM [dbo].[t]",
		false);
	ExpectVeto("SELECT count(*) FILTER (WHERE EXISTS (SELECT 1 FROM u)) FROM t");					   // 130 there
	ExpectVeto("SELECT count(*) FILTER (WHERE id IN (SELECT t_id FROM u)) FROM t");					   // 130 there
	ExpectVeto("SELECT id FROM t WHERE id IN (SELECT count(*) FILTER (WHERE u.t_id = t.id) FROM u)");  // 8124
	ExpectSql(
		"SELECT string_agg(name ORDER BY id, id DESC) AS a, string_agg(legacy ORDER BY id) AS b FROM t",
		"SELECT STRING_AGG(CAST([name] AS nvarchar(max)), N',') WITHIN GROUP (ORDER BY [id] ASC) AS [a], "
		"STRING_AGG(CAST([legacy] AS nvarchar(max)), N',') WITHIN GROUP (ORDER BY [id] ASC) AS [b] FROM [dbo].[t]",
		false);	 // a repeated key once; one order shared by both
	ExpectVeto("SELECT string_agg(name ORDER BY count(*)) FROM t");
	// Windows (PR E2).
	ExpectSql(
		"SELECT id, row_number() OVER (PARTITION BY flag ORDER BY day DESC) AS r, ntile(4) OVER (ORDER BY id) AS q "
		"FROM t",

		"SELECT [id], ROW_NUMBER() OVER (PARTITION BY [flag] ORDER BY [day] DESC) AS [r], NTILE(4) OVER (ORDER BY [id] "
		"ASC) AS [q] FROM [dbo].[t]",
		false);
	ExpectSql("SELECT id, sum(id) OVER (ORDER BY id ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) AS s FROM t",
			  "SELECT [id], SUM(CAST([id] AS decimal(38,0))) OVER (ORDER BY [id] ASC ROWS BETWEEN 2 PRECEDING AND "
			  "CURRENT ROW) AS [s] FROM [dbo].[t]",
			  false);
	ExpectSql(
		"SELECT id, lag(amount, 2) OVER (ORDER BY id) AS l, last_value(name) OVER (ORDER BY id ROWS BETWEEN UNBOUNDED "
		"PRECEDING AND UNBOUNDED FOLLOWING) AS v FROM t",

		"SELECT [id], LAG([amount], 2) OVER (ORDER BY [id] ASC) AS [l], LAST_VALUE([name]) OVER (ORDER BY [id] ASC "
		"RANGE BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING) AS [v] FROM [dbo].[t]",
		false);
	ExpectSql(
		"SELECT id, count(*) FILTER (WHERE flag) OVER (PARTITION BY day) AS c FROM t",
		"SELECT [id], COUNT_BIG(CASE WHEN ([flag] = 1) THEN 1 END) OVER (PARTITION BY [day]) AS [c] FROM [dbo].[t]",
		false);
	ExpectSql("SELECT id, rank() OVER (ORDER BY code) AS r FROM t",
			  "SELECT [id], RANK() OVER (ORDER BY CASE WHEN [code] IS NULL THEN 1 ELSE 0 END, CAST([code] AS "
			  "varbinary(20)) ASC, DATALENGTH([code]) ASC) AS [r] FROM [dbo].[t]",
			  false);  // bytes, NULL placement
	ExpectSql("SELECT day, max(amount) AS m, rank() OVER (ORDER BY max(amount) DESC) AS r FROM t GROUP BY day",
			  "SELECT [day], MAX([amount]) AS [m], RANK() OVER (ORDER BY MAX([amount]) DESC) AS [r] FROM [dbo].[t] "
			  "GROUP BY [day]",
			  false);  // an aggregate key: nullable, emulated
	ExpectVeto("SELECT row_number() OVER () FROM t");
	ExpectVeto("SELECT rank() OVER (ORDER BY id ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM t");	 // 10752
	ExpectVeto("SELECT sum(id) OVER (ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM t");			 // no ORDER BY
	ExpectSql("SELECT sum(id) OVER (ORDER BY id ROWS BETWEEN 2 FOLLOWING AND 1 FOLLOWING) AS s FROM t",
			  "SELECT SUM(CAST([id] AS decimal(38,0))) OVER (ORDER BY [id] ASC ROWS BETWEEN 2 FOLLOWING AND 1 "
			  "FOLLOWING) AS [s] FROM [dbo].[t]",
			  false);  // empty on both sides
	ExpectVeto("SELECT sum(id) OVER (ORDER BY id RANGE BETWEEN 1 PRECEDING AND CURRENT ROW) FROM t");
	ExpectVeto("SELECT count(DISTINCT id) OVER () FROM t");
	ExpectVeto("SELECT lag(id IGNORE NULLS) OVER (ORDER BY id) FROM t");
	// A LAG / LEAD default is typed from the value, whose type the result is on both sides: beside a decimal too.
	ExpectSql("SELECT lag(amount, 1, 0) OVER (ORDER BY id) AS l FROM t",
			  "SELECT LAG([amount], 1, @p0) OVER (ORDER BY [id] ASC) AS [l] FROM [dbo].[t]");
	ExpectParams("SELECT lag(amount, 1, 0) OVER (ORDER BY id) AS l FROM t", "@p0 decimal(10,2)");
	ExpectServerCast("SELECT lag(legacy) OVER (ORDER BY id) FROM t", "");  // a code-page varchar value
	ExpectVeto("SELECT row_number() OVER (ORDER BY legacy) FROM t");	   // its order is the collation's
	ExpectSql("SELECT row_number() OVER (PARTITION BY ratio ORDER BY id) AS r FROM t",
			  "SELECT ROW_NUMBER() OVER (PARTITION BY [ratio] ORDER BY [id] ASC) AS [r] FROM [dbo].[t]",
			  false);															   // groupable as GROUP BY's keys are
	ExpectVeto("SELECT row_number() OVER (PARTITION BY doc ORDER BY id) FROM t");  // xml
	ExpectVeto("SELECT row_number() OVER (PARTITION BY id % 2 ORDER BY id) FROM t");  // an expression
	ExpectVeto("SELECT nth_value(id, 2) OVER (ORDER BY id) FROM t");
	ExpectVeto("SELECT id FROM t WHERE row_number() OVER (ORDER BY id) = 1");
	// QUALIFY (PR E2): a wrapper over the node, its condition a hidden bit.
	ExpectSql("SELECT id, row_number() OVER (PARTITION BY day ORDER BY id) AS rn FROM t QUALIFY rn = 1",
			  "SELECT [r1].[id] AS [id], [r1].[rn] AS [rn] FROM (SELECT [id], ROW_NUMBER() OVER (PARTITION BY [day] "
			  "ORDER BY [id] ASC) AS [rn] FROM [dbo].[t]) AS [r1] WHERE ([r1].[rn] = 1)",
			  false);
	ExpectSql("SELECT id FROM t QUALIFY lag(id) OVER (ORDER BY id) IS NULL ORDER BY id LIMIT 3",
			  "SELECT TOP (3) [r1].[id] AS [id] FROM (SELECT [id], CAST(CASE WHEN (LAG([id]) OVER (ORDER BY [id] ASC) "
			  "IS NULL) THEN 1 ELSE 0 END AS bit) AS [mssql_qualify] FROM [dbo].[t]) AS [r1] WHERE "
			  "([r1].[mssql_qualify] = 1) ORDER BY [r1].[id] ASC",
			  false);
	ExpectVeto("SELECT id AS mssql_qualify FROM t QUALIFY row_number() OVER (ORDER BY id) = 1");	   // the name
	ExpectVeto("SELECT id FROM t QUALIFY row_number() OVER (ORDER BY id) = 1 ORDER BY day LIMIT 3");   // not a result
	ExpectVeto("SELECT id FROM t QUALIFY row_number() OVER (ORDER BY id) = 1 ORDER BY t.id LIMIT 3");  // qualified
	ExpectVeto(
		"SELECT id FROM t QUALIFY row_number() OVER (ORDER BY id) = 1 ORDER BY id + 1 LIMIT 3");  // an expression
	// Names spelled in another case resolve to the derived table's column, and
	// are sent as it spells them (a case-sensitive database, review of #406).
	ExpectSql("SELECT id, row_number() OVER (ORDER BY id) AS rn FROM t QUALIFY RN = 1 ORDER BY ID LIMIT 3",
			  "SELECT TOP (3) [r1].[id] AS [id], [r1].[rn] AS [rn] FROM (SELECT [id], ROW_NUMBER() OVER (ORDER BY [id] "
			  "ASC) AS [rn] FROM [dbo].[t]) AS [r1] WHERE ([r1].[rn] = 1) ORDER BY [r1].[id] ASC",
			  false);
	ExpectVeto("SELECT id, row_number() OVER (ORDER BY day) AS rn FROM t QUALIFY rn = 1 AND id > 0");  // twice
	ExpectVeto("SELECT id AS day, row_number() OVER (ORDER BY id) AS rn FROM t QUALIFY day IS NULL");  // a column too
	ExpectSql(
		"SELECT id FROM t QUALIFY row_number() OVER (ORDER BY id) = 1 AND EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id)",

		"SELECT [r1].[id] AS [id] FROM (SELECT [r2].[id] AS [id], CAST(CASE WHEN ((ROW_NUMBER() OVER (ORDER BY "
		"[r2].[id] ASC) = 1) AND EXISTS (SELECT 1 AS [1] FROM [dbo].[u] AS [r3] WHERE ([r3].[t_id] = [r2].[id]))) THEN "
		"1 ELSE 0 END AS bit) AS [mssql_qualify] FROM [dbo].[t] AS [r2]) AS [r1] WHERE ([r1].[mssql_qualify] = 1)",
		false);	 // a correlated QUALIFY: every name qualified
	// A window over a division keeps its NULL-at-zero (review of E2).
	ExpectVeto("SELECT coalesce(lag(id / 2) OVER (ORDER BY id), 0) FROM t");
	ExpectVeto("SELECT * FROM (SELECT id, lag(id / 2) OVER (ORDER BY id) AS l FROM t) d WHERE l IS NULL");
	ExpectVeto("SELECT sum(id) OVER (ORDER BY id ROWS BETWEEN 3000000000 PRECEDING AND CURRENT ROW) FROM t");  // 102
	// A tie-dependent window picks rows: a CTE holding one is not inlined twice.
	ExpectVeto(
		"WITH r AS (SELECT id, row_number() OVER (ORDER BY day) AS rn FROM t) SELECT a.id FROM r a JOIN r b ON a.id = "
		"b.id");
	ExpectSql(
		"WITH r AS (SELECT id, rank() OVER (ORDER BY day) AS rk FROM t) SELECT a.id FROM r a JOIN r b ON a.id = b.id",

		"SELECT [r1].[id] AS [id] FROM (SELECT [id], RANK() OVER (ORDER BY CASE WHEN [day] IS NULL THEN 1 ELSE 0 END, "
		"[day] ASC) AS [rk] FROM [dbo].[t]) AS [r1] INNER JOIN (SELECT [id], RANK() OVER (ORDER BY CASE WHEN [day] IS "
		"NULL THEN 1 ELSE 0 END, [day] ASC) AS [rk] FROM [dbo].[t]) AS [r2] ON ([r1].[id] = [r2].[id])",
		false);	 // a peer's answer is the same whatever the order of ties
	ExpectVeto("SELECT count(*) FILTER (WHERE id / 2 > 1) FROM t");	 // a division in a condition
	// string_agg (PR E2): over nvarchar(max), one WITHIN GROUP order per node.
	ExpectSql("SELECT string_agg(name, ';') AS a FROM t",
			  "SELECT STRING_AGG(CAST([name] AS nvarchar(max)), N';') AS [a] FROM [dbo].[t]", false);
	ExpectSql("SELECT string_agg(legacy ORDER BY id DESC) AS a, string_agg(name) AS b FROM t",
			  "SELECT STRING_AGG(CAST([legacy] AS nvarchar(max)), N',') WITHIN GROUP (ORDER BY [id] DESC) AS [a], "
			  "STRING_AGG(CAST([name] AS nvarchar(max)), N',') AS [b] FROM [dbo].[t]",
			  false);
	ExpectSql(
		"SELECT string_agg(name, ',' ORDER BY code) FILTER (WHERE id > 1) AS a FROM t",
		"SELECT STRING_AGG(CASE WHEN ([id] > 1) THEN CAST([name] AS nvarchar(max)) END, N',') WITHIN GROUP (ORDER BY "
		"CASE WHEN [code] IS NULL THEN 1 ELSE 0 END, CAST([code] AS varbinary(20)) ASC, DATALENGTH([code]) ASC) AS [a] "
		"FROM [dbo].[t]",
		false);
	ExpectSql("SELECT string_agg(name ORDER BY day) AS a FROM t",
			  "SELECT STRING_AGG(CAST([name] AS nvarchar(max)), N',') WITHIN GROUP (ORDER BY CASE WHEN [day] IS NULL "
			  "THEN 1 ELSE 0 END, [day] ASC) AS [a] FROM [dbo].[t]",
			  false);  // NULL placement emulated
	ExpectVeto("SELECT string_agg(DISTINCT name) FROM t");
	ExpectVeto("SELECT string_agg(name ORDER BY id), string_agg(legacy ORDER BY day) FROM t");	// 8711
	ExpectVeto("SELECT string_agg(name ORDER BY legacy) FROM t");  // a code-page varchar's order
	ExpectVeto("SELECT string_agg(name, code) FROM t");			   // a separator that is not a constant
	ExpectVeto("SELECT string_agg(doc) FROM t");
	ExpectVeto("SELECT string_agg(name) FROM t HAVING string_agg(name) = 'a'");	 // no comparison (D4)
	ExpectVeto("SELECT sum(id / 2) FROM t");									 // inf here, a skipped NULL there
	ExpectVeto("SELECT sum(sum(id)) FROM t");
	ExpectVeto("SELECT id FROM t WHERE count(*) > 1");	// an aggregate in WHERE
	ExpectVeto("SELECT id, count(*) FROM t");			// DuckDB's binder error, not the server's
	ExpectVeto("SELECT * FROM t GROUP BY id");

	// GROUP BY columns -- by name, position or select alias -- and HAVING.
	ExpectSql("SELECT id, count(*) AS c FROM t GROUP BY id",
			  "SELECT [id], COUNT_BIG(*) AS [c] FROM [dbo].[t] GROUP BY [id]");
	ExpectSql("SELECT legacy, count(*) AS c FROM t GROUP BY 1",
			  "SELECT [legacy], COUNT_BIG(*) AS [c] FROM [dbo].[t] GROUP BY [legacy]");
	ExpectSql("SELECT day AS d, sum(amount) AS s FROM t WHERE id > 0 GROUP BY d HAVING count(*) > 1",
			  "SELECT [day] AS [d], SUM([amount]) AS [s] FROM [dbo].[t] WHERE ([id] > @p0) GROUP BY [day] HAVING "
			  "(COUNT_BIG(*) > @p1)");
	ExpectParams("SELECT id FROM t GROUP BY id HAVING sum(amount) > 10 AND max(day) < '2024-01-01'",
				 "@p0 decimal(38,2), @p1 date");
	ExpectSql("SELECT count(*) AS c FROM t GROUP BY ()", "SELECT COUNT_BIG(*) AS [c] FROM [dbo].[t]");
	ExpectVeto("SELECT id, name, count(*) FROM t GROUP BY id");	 // name neither grouped nor aggregated
	ExpectVeto("SELECT id FROM t GROUP BY id HAVING name = 'a'");
	ExpectVeto("SELECT id, count(*) FROM t GROUP BY ROLLUP (id)");
	ExpectVeto("SELECT id, count(*) FROM t GROUP BY ALL");
	ExpectVeto("SELECT id + 1, count(*) FROM t GROUP BY id + 1");	   // expression keys: not yet
	ExpectVeto("SELECT ts, count(*) FROM t GROUP BY ts");			   // datetime2(7)
	ExpectVeto("SELECT doc, count(*) FROM t GROUP BY doc");			   // xml: 249 there
	ExpectVeto("SELECT id FROM t GROUP BY id HAVING avg(ratio) > 1");  // last bits choose rows

	// ORDER BY an aggregate: the top-N shape; NULL placement as for columns.
	ExpectSql("SELECT id, count(*) AS c FROM t GROUP BY id ORDER BY c DESC LIMIT 3",
			  "SELECT TOP (3) [id], COUNT_BIG(*) AS [c] FROM [dbo].[t] GROUP BY [id] ORDER BY COUNT_BIG(*) DESC");
	ExpectSql("SELECT id FROM t GROUP BY id ORDER BY count(*) DESC, id LIMIT 3",
			  "SELECT TOP (3) [id] FROM [dbo].[t] GROUP BY [id] ORDER BY COUNT_BIG(*) DESC, [t].[id] ASC");
	ExpectSql("SELECT id, sum(amount) AS s FROM t GROUP BY id ORDER BY s LIMIT 3",
			  "SELECT TOP (3) [id], SUM([amount]) AS [s] FROM [dbo].[t] GROUP BY [id] ORDER BY CASE WHEN "
			  "SUM([amount]) IS NULL THEN 1 ELSE 0 END, SUM([amount]) ASC");
	// An average by DuckDB's formula orders as DuckDB's (the NULL of an empty group placed); a float column's not.
	ExpectSql(
		"SELECT id, avg(amount) AS a FROM t GROUP BY id ORDER BY a LIMIT 3",
		"SELECT TOP (3) [id], (CAST(SUM([amount]) * 100 AS float) / (CAST(COUNT_BIG([amount]) AS float) * 1E2)) AS "
		"[a] FROM [dbo].[t] GROUP BY [id] ORDER BY CASE WHEN (CAST(SUM([amount]) * 100 AS float) / "
		"(CAST(COUNT_BIG([amount]) AS float) * 1E2)) IS NULL THEN 1 ELSE 0 END, (CAST(SUM([amount]) * 100 AS float) / "
		"(CAST(COUNT_BIG([amount]) AS float) * 1E2)) ASC");
	ExpectVeto("SELECT id, avg(ratio) AS a FROM t GROUP BY id ORDER BY a LIMIT 3");	 // approximate
	// The placement with no LIMIT too (the ORDER BY rule).
	ExpectSql("SELECT id, sum(amount) AS s FROM t GROUP BY id ORDER BY s",
			  "SELECT [id], SUM([amount]) AS [s] FROM [dbo].[t] GROUP BY [id] ORDER BY CASE WHEN SUM([amount]) IS NULL "
			  "THEN 1 ELSE 0 END, SUM([amount]) ASC");
	ExpectVeto("SELECT id FROM t GROUP BY id ORDER BY name LIMIT 1");

	// DISTINCT: comparable result columns; an ORDER BY key must be one of them.
	ExpectSql("SELECT DISTINCT id, name FROM t LIMIT 5", "SELECT DISTINCT TOP (5) [id], [name] FROM [dbo].[t]");
	ExpectSql("SELECT DISTINCT id FROM t ORDER BY id LIMIT 5",
			  "SELECT DISTINCT TOP (5) [id] FROM [dbo].[t] ORDER BY [t].[id] ASC");
	ExpectVeto("SELECT DISTINCT legacy FROM t ORDER BY legacy LIMIT 5");  // its order is the collation's
	ExpectVeto("SELECT DISTINCT day FROM t ORDER BY day LIMIT 5");		  // the NULL-placing CASE: 145
	ExpectVeto("SELECT DISTINCT code FROM t ORDER BY code LIMIT 5");	  // the varbinary key: 145
	ExpectVeto("SELECT DISTINCT doc FROM t");							  // xml: 421 there
	ExpectVeto("SELECT DISTINCT id FROM t OFFSET 2");
	ExpectVeto("SELECT DISTINCT ON (id) id, name FROM t");
	ExpectVeto("SELECT DISTINCT avg(ratio) FROM t");

	// Joins (PR D): every relation under its own alias, every column qualified.
	ExpectSql("SELECT t.id, u.label FROM t JOIN u ON u.t_id = t.id",
			  "SELECT [r1].[id] AS [id], [r2].[label] AS [label] FROM [dbo].[t] AS [r1] INNER JOIN [dbo].[u] AS [r2] "
			  "ON ([r2].[t_id] = "
			  "[r1].[id])");
	ExpectSql("SELECT a.name, b.big FROM t AS a LEFT JOIN u AS b ON a.id = b.t_id WHERE a.id > 1",
			  "SELECT [r1].[name] AS [name], [r2].[big] AS [big] FROM [dbo].[t] AS [r1] LEFT JOIN [dbo].[u] AS [r2] ON "
			  "([r1].[id] = "
			  "[r2].[t_id]) WHERE ([r1].[id] > @p0)");
	ExpectSql(
		"SELECT label, count(*) AS c FROM t JOIN u ON t.id = u.t_id GROUP BY label",
		"SELECT [r2].[label] AS [label], COUNT_BIG(*) AS [c] FROM [dbo].[t] AS [r1] INNER JOIN [dbo].[u] AS [r2] ON "
		"([r1].[id] = [r2].[t_id]) GROUP BY [r2].[label]");
	// A self-join, told apart by aliases.
	ExpectSql("SELECT a.id AS x, b.id AS y FROM t a JOIN t b ON a.id = b.id",
			  "SELECT [r1].[id] AS [x], [r2].[id] AS [y] FROM [dbo].[t] AS [r1] INNER JOIN [dbo].[t] AS [r2] ON "
			  "([r1].[id] = [r2].[id])");
	// USING: one condition per column; the unqualified name is the left one,
	// and `*` lists it once.
	ExpectSql("SELECT id, label FROM t JOIN u USING (id)",
			  "SELECT [r1].[id] AS [id], [r2].[label] AS [label] FROM [dbo].[t] AS [r1] INNER JOIN [dbo].[u] AS [r2] "
			  "ON ([r1].[id] = "
			  "[r2].[id])");
	ExpectSql("SELECT u.* FROM t JOIN u USING (id)",
			  "SELECT [r2].[id] AS [id], [r2].[t_id] AS [t_id], [r2].[label] AS [label], [r2].[big] AS [big] FROM "
			  "[dbo].[t] AS [r1] INNER JOIN [dbo].[u] AS "
			  "[r2] ON ([r1].[id] = [r2].[id])");
	ExpectSql(
		"SELECT t.id, name FROM t CROSS JOIN u LIMIT 1",
		"SELECT TOP (1) [r1].[id] AS [id], [r1].[name] AS [name] FROM [dbo].[t] AS [r1] CROSS JOIN [dbo].[u] AS [r2]");
	// An outer join's NULL-supplying side is nullable: its NOT NULL id needs
	// the NULL placement a LIMIT allows.
	ExpectSql("SELECT u.id FROM t LEFT JOIN u ON t.id = u.t_id ORDER BY u.id LIMIT 3",
			  "SELECT TOP (3) [r2].[id] AS [id] FROM [dbo].[t] AS [r1] LEFT JOIN [dbo].[u] AS [r2] ON ([r1].[id] = "
			  "[r2].[t_id]) ORDER BY CASE WHEN [r2].[id] IS NULL THEN 1 ELSE 0 END, [r2].[id] ASC");
	// With no LIMIT too (the ORDER BY rule): the CASE key places the NULLs.
	ExpectSql("SELECT u.id FROM t LEFT JOIN u ON t.id = u.t_id ORDER BY u.id",
			  "SELECT [r2].[id] AS [id] FROM [dbo].[t] AS [r1] LEFT JOIN [dbo].[u] AS [r2] ON ([r1].[id] = "
			  "[r2].[t_id]) ORDER BY CASE WHEN [r2].[id] IS NULL THEN 1 ELSE 0 END, [r2].[id] ASC");
	ExpectSql(
		"SELECT t.id FROM t JOIN u ON t.id = u.t_id ORDER BY t.id",
		"SELECT [r1].[id] AS [id] FROM [dbo].[t] AS [r1] INNER JOIN [dbo].[u] AS [r2] ON ([r1].[id] = [r2].[t_id]) "
		"ORDER BY [r1].[id] ASC");
	ExpectVeto("SELECT id FROM t JOIN u ON t.id = u.t_id");	 // id is in both
	ExpectVeto("SELECT * FROM t JOIN u ON t.id = u.t_id");	 // two result columns named id
	// int = bigint: exact on both sides (#515).
	ExpectSql(
		"SELECT t.id FROM t JOIN u ON t.id = u.big",
		"SELECT [r1].[id] AS [id] FROM [dbo].[t] AS [r1] INNER JOIN [dbo].[u] AS [r2] ON ([r1].[id] = [r2].[big])");
	ExpectVeto("SELECT t.id FROM t JOIN t ON t.id = t.id");	 // two tables named t
	ExpectVeto("SELECT t.id FROM t NATURAL JOIN u");
	// SEMI / ANTI: EXISTS / NOT EXISTS ANDed to WHERE (not IN / NOT IN, which
	// a NULL on the right would empty).
	ExpectSql("SELECT id, name FROM t SEMI JOIN u ON t.id = u.t_id WHERE t.id > 1",
			  "SELECT [r1].[id] AS [id], [r1].[name] AS [name] FROM [dbo].[t] AS [r1] WHERE (([r1].[id] > @p0) AND "
			  "EXISTS (SELECT 1 FROM [dbo].[u] AS [r2] WHERE ([r1].[id] = [r2].[t_id])))");
	ExpectSql("SELECT id FROM t ANTI JOIN u ON t.id = u.t_id",
			  "SELECT [r1].[id] AS [id] FROM [dbo].[t] AS [r1] WHERE (NOT EXISTS (SELECT 1 FROM [dbo].[u] AS [r2] "
			  "WHERE ([r1].[id] = [r2].[t_id])))");
	ExpectSql(
		"SELECT * FROM t SEMI JOIN u USING (id) LIMIT 1",
		"SELECT TOP (1) [r1].[id] AS [id], [r1].[name] AS [name], [r1].[code] AS [code], [r1].[amount] AS [amount], "
		"[r1].[day] AS [day], [r1].[flag] AS [flag], [r1].[ts] AS [ts], [r1].[legacy] AS "
		"[legacy], [r1].[wide] AS [wide], [r1].[mid] AS [mid], [r1].[tiny] AS [tiny], [r1].[ratio] AS [ratio], "
		"[r1].[doc] AS [doc], "
		"[r1].[small] AS [small] FROM "
		"[dbo].[t] AS [r1] WHERE EXISTS (SELECT 1 FROM [dbo].[u] AS [r2] WHERE ([r1].[id] = [r2].[id]))");
	ExpectVeto("SELECT u.label FROM t SEMI JOIN u ON t.id = u.t_id");  // the right side is gone
	ExpectVeto("SELECT id FROM t SEMI JOIN u ON t.id = u.t_id WHERE u.big > 1");
	ExpectVeto("SELECT u.* FROM t SEMI JOIN u ON t.id = u.t_id");
	// A later USING finds its left column among the tables that left columns.
	ExpectVeto("SELECT t.id FROM t SEMI JOIN u ON t.id = u.t_id JOIN u AS v USING (label)");
	ExpectSql("SELECT t.id FROM t SEMI JOIN u USING (id) JOIN u AS v USING (id)",
			  "SELECT [r1].[id] AS [id] FROM [dbo].[t] AS [r1] INNER JOIN [dbo].[u] AS [r3] ON ([r1].[id] = [r3].[id]) "
			  "WHERE EXISTS (SELECT 1 FROM [dbo].[u] AS [r2] WHERE ([r1].[id] = [r2].[id]))");
	// A LEFT join before it keeps the EXISTS exact; a RIGHT / FULL join over it
	// would bring rows the moved EXISTS drops.
	ExpectSql("SELECT t.id FROM t LEFT JOIN u ON t.id = u.t_id SEMI JOIN t AS x ON x.id = t.id",
			  "SELECT [r1].[id] AS [id] FROM [dbo].[t] AS [r1] LEFT JOIN [dbo].[u] AS [r2] ON ([r1].[id] = "
			  "[r2].[t_id]) WHERE EXISTS (SELECT 1 FROM [dbo].[t] AS [r3] WHERE ([r3].[id] = [r1].[id]))");
	ExpectVeto("SELECT u.id FROM t SEMI JOIN t AS x ON x.id = t.id RIGHT JOIN u ON u.t_id = t.id");
	ExpectVeto("SELECT u.id FROM t ANTI JOIN t AS x ON x.id = t.id FULL JOIN u ON u.t_id = t.id");
	ExpectVeto("SELECT t.id FROM t ASOF JOIN u ON t.id >= u.t_id");
	ExpectVeto("SELECT t.id FROM t POSITIONAL JOIN u");
	ExpectVeto("SELECT id FROM t RIGHT JOIN u USING (id)");
	ExpectVeto("SELECT id FROM t FULL JOIN u USING (id)");
	ExpectVeto("SELECT t.id FROM t JOIN (u JOIN t AS x ON u.t_id = x.id) ON t.id = u.t_id");
	ExpectSql("SELECT t.id FROM t JOIN (SELECT * FROM u) s ON t.id = s.t_id",
			  "SELECT [r1].[id] AS [id] FROM [dbo].[t] AS [r1] INNER JOIN (SELECT [id], [t_id], [label], [big] FROM "
			  "[dbo].[u]) AS [r2] ON ([r1].[id] = [r2].[t_id])");
	ExpectVeto("SELECT t.id FROM t JOIN v ON t.id = v.id");								  // not this catalog's
	ExpectVeto("SELECT t.id FROM t JOIN u ON t.id = x.id JOIN t AS x ON x.id = u.t_id");  // ON names a later table

	// Full review of PR D (fuzz): a repeated ORDER BY key is dropped (169).
	ExpectSql("SELECT id FROM t ORDER BY id, id DESC LIMIT 2",
			  "SELECT TOP (2) [id] FROM [dbo].[t] ORDER BY [t].[id] ASC");
	// DuckDB moves a constant across a comparison with a constant and never
	// computes `id - 5`; the server would, and could overflow.
	ExpectVeto("SELECT id FROM t WHERE id - 5 > 3 LIMIT 1");
	ExpectVeto("SELECT id FROM t WHERE id * 2 = 10 LIMIT 1");
	ExpectVeto("SELECT id FROM t WHERE -id > 3 LIMIT 1");
	ExpectSql("SELECT id FROM t WHERE -amount > 3 LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ((-[amount]) > @p0)");	// moved, but no overflow
	ExpectVeto("SELECT id FROM t WHERE ratio + 1 > 5 LIMIT 1");	 // not moved, but a float sum is not pushed
	{
		// #515: the constant is typed as DuckDB types it, so the negation has DuckDB's type too.
		WrittenQuery out;
		std::string why;
		if (!Write("SELECT -(amount + 700) AS x FROM t LIMIT 1", out, why) ||
			out.column_types[0] != LogicalType::DECIMAL(13, 2)) {
			std::cerr << "FAIL: -(amount + 700) (" << why << ") " << out.statement << "\n";
			failures++;
		}
	}
	{
		WrittenQuery out;
		std::string why;
		if (!Write("SELECT id, coalesce(sum(amount), 0) AS s FROM t GROUP BY id", out, why) ||
			out.column_types[1] != LogicalType::DECIMAL(38, 2)) {
			std::cerr << "FAIL: coalesce(sum(amount), 0) is not DECIMAL(38,2) (" << why << ")\n";
			failures++;
		}
	}
	ExpectVeto("SELECT id FROM t WHERE id + 1 BETWEEN 2 AND 5 LIMIT 1");
	ExpectSql("SELECT id FROM t WHERE id + id > 3 LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE (([id] + [id]) > @p0)");
	// A computed decimal carries DuckDB's type, or is not pushed. #515: a literal is typed as DuckDB types it -- 700
	// an INTEGER, DECIMAL(10,0) beside a decimal, declared `int` -- so `amount + 700` is DECIMAL(13,2) on both sides.
	{
		WrittenQuery out;
		std::string why;
		if (!Write("SELECT amount + 700 AS a FROM t LIMIT 1", out, why) ||
			out.column_types[0] != LogicalType::DECIMAL(13, 2) || out.cast_types[0].id() != LogicalTypeId::INVALID ||
			out.statement.find("([amount] + @p0) AS [a]") == std::string::npos) {
			std::cerr << "FAIL: amount + 700 types (" << why << ") " << out.statement << "\n";
			failures++;
		}
	}
	ExpectSql("SELECT id FROM t WHERE id + 1 > id LIMIT 1",
			  "SELECT TOP (1) [id] FROM [dbo].[t] WHERE (([id] + @p0) > [id])");  // beside a column: not moved
	{
		WrittenQuery out;
		std::string why;
		if (!Write("SELECT amount + amount AS a FROM t LIMIT 1", out, why) ||
			out.column_types[0] != LogicalType::DECIMAL(11, 2) || out.cast_types[0].id() != LogicalTypeId::INVALID) {
			std::cerr << "FAIL: amount + amount types (" << why << ")\n";
			failures++;
		}
	}
	{
		// #515: a decimal product is cast to DuckDB's type in the statement -- the server's decimal(11,4) is one
		// digit wider -- and read as it, with no cast after the read.
		WrittenQuery out;
		std::string why;
		if (!Write("SELECT small * small AS p FROM t LIMIT 1", out, why) ||
			out.column_types[0] != LogicalType::DECIMAL(10, 4) || out.cast_types[0].id() != LogicalTypeId::INVALID ||
			out.statement.find("CAST(([small] * [small]) AS decimal(10,4)) AS [p]") == std::string::npos) {
			std::cerr << "FAIL: small * small is not cast to DECIMAL(10,4) (" << why << ") " << out.statement << "\n";
			failures++;
		}
	}
	{
		// Its negation too, now its type is DuckDB's on the server.
		WrittenQuery out;
		std::string why;
		if (!Write("SELECT -(small * small) AS n FROM t LIMIT 1", out, why) ||
			out.column_types[0] != LogicalType::DECIMAL(10, 4)) {
			std::cerr << "FAIL: -(small * small) (" << why << ") " << out.statement << "\n";
			failures++;
		}
	}
	{
		// #515: the writer's type of a value against DuckDB's own binder over the same columns -- literals beside
		// exact numerics above all (an integer literal beside a decimal, a decimal literal's width, a negative one).
		DuckDB db(nullptr);
		Connection con(db);
		con.Query(
			"CREATE TABLE t (id INTEGER, amount DECIMAL(10,2), wide DECIMAL(38,10), mid DECIMAL(19,4), tiny "
			"UTINYINT, small DECIMAL(5,2))");
		const std::vector<std::string> exprs{
			"amount + 1", "amount + 3000000000", "amount + 2.50", "amount * 2", "small * 0.05", "tiny + 2.5",
			"id + 2.0", "1 - amount", "amount - -1", "tiny * small", "mid + 1", "small * 1000000", "id * amount",
			"amount + id + 1", "tiny + 1", "id - 3000000000", "small * small * 2", "0.0001000000 * amount",
			// Past 38 digits (#515): DuckDB's DECIMAL(38, s).
			"wide + wide", "wide - id", "wide + 123456789012345678901234567890.0", "mid * 1234567890123456789.0",
			"mid * 12345678901234567890.000", "mid * -12345678901234567890.000"};
		int compared = 0;
		for (const auto &expr : exprs) {
			auto duck = con.Query("SELECT " + expr + " AS x FROM t");
			WrittenQuery out;
			std::string why;
			if (duck->HasError() || !Write("SELECT " + expr + " AS x FROM t LIMIT 1", out, why)) {
				continue;  // a veto, or nothing DuckDB binds: no type to compare
			}
			if (out.column_types[0].id() == LogicalTypeId::INVALID) {
				continue;  // no type claimed: the server's describe types the column
			}
			compared++;
			if (out.column_types[0] != duck->GetTypes()[0]) {
				std::cerr << "FAIL: " << expr << ": ours " << out.column_types[0].ToString() << ", DuckDB "
						  << duck->GetTypes()[0].ToString() << "\n";
				failures++;
			}
		}
		if (compared < 20) {
			std::cerr << "FAIL: only " << compared << " literal shapes written\n";
			failures++;
		}
	}
	// Integers of two widths, an integer beside a decimal, a decimal literal: DuckDB's type (#515).
	{
		WrittenQuery out;
		std::string why;
		if (!Write("SELECT id + amount AS a, amount * 2 AS b, amount + 0.5 AS c FROM t LIMIT 1", out, why) ||
			out.column_types[0] != LogicalType::DECIMAL(13, 2) || out.column_types[1] != LogicalType::DECIMAL(18, 2) ||
			out.column_types[2] != LogicalType::DECIMAL(11, 2)) {
			std::cerr << "FAIL: mixed exact types (" << why << ") " << out.statement << "\n";
			failures++;
		}
	}
	// Doubles: compared, not computed -- + - * overflow on the server where
	// DuckDB says inf (review of #396, one rule for both paths).
	ExpectSql("SELECT id FROM t WHERE ratio > 1.5 LIMIT 1", "SELECT TOP (1) [id] FROM [dbo].[t] WHERE ([ratio] > @p0)");
	ExpectVeto("SELECT ratio - ratio AS r FROM t LIMIT 1");
	ExpectVeto("SELECT ratio + 1 AS r FROM t LIMIT 1");
	ExpectVeto("SELECT ratio * ratio AS r FROM t LIMIT 1");
	ExpectVeto("SELECT ratio % 2 FROM t LIMIT 1");
	ExpectVeto("SELECT ratio + amount FROM t LIMIT 1");
	// Issue #662: a string constant in arithmetic beside a COMPUTED string. The
	// rewriter asks about the parsed statement before the binder refuses it
	// (`-(STRING_LITERAL, VARCHAR)` is no function), and the constant was bound
	// against a column the COALESCE / CASE result does not have: a null
	// dereference, the process gone. Each is a veto, so DuckDB reports its error.
	ExpectVeto("SELECT '12' - coalesce(name, 'x') FROM t LIMIT 1");
	ExpectVeto("SELECT '12' + coalesce(name, 'x') FROM t LIMIT 1");
	ExpectVeto("SELECT coalesce(name, 'x') * '2' FROM t LIMIT 1");
	ExpectVeto("SELECT id FROM t WHERE coalesce(name, 'x') - '1' = 1 LIMIT 1");
	ExpectVeto("SELECT '12' - CASE WHEN id > 0 THEN name ELSE 'q' END FROM t LIMIT 1");
	ExpectVeto("SELECT max('12' % coalesce(name, 'x')) FROM t");
	// A plain column beside it was always a veto, and stays one.
	ExpectVeto("SELECT '12' - name FROM t LIMIT 1");

	// Derived tables (PR E1): the inner node rendered in place, its columns
	// already read (a cast of the read expression is not repeated),
	// one parameter set for the statement.
	ExpectSql(
		"SELECT s.g, s.c FROM (SELECT id AS g, count(*) AS c FROM t WHERE id > 3 GROUP BY id) s WHERE s.c > 1 "
		"ORDER BY s.g LIMIT 5",
		"SELECT TOP (5) [r1].[g] AS [g], [r1].[c] AS [c] FROM (SELECT [id] AS [g], COUNT_BIG(*) AS [c] FROM "
		"[dbo].[t] WHERE ([id] > @p0) GROUP BY [id]) AS [r1] WHERE ([r1].[c] > @p1) ORDER BY [r1].[g] ASC");
	ExpectSql("SELECT s.legacy FROM (SELECT legacy FROM t ORDER BY id LIMIT 3) s",
			  "SELECT [r1].[legacy] AS [legacy] FROM (SELECT TOP (3) [legacy] FROM "
			  "[dbo].[t] ORDER BY [t].[id] ASC) AS [r1]");
	{
		WrittenQuery out;
		std::string why;
		if (!Write("SELECT s.total FROM (SELECT id, sum(id) AS total FROM t GROUP BY id) s WHERE s.total > 10", out,
				   why) ||
			out.cast_types[0] != LogicalType::HUGEINT) {
			std::cerr << "FAIL: a derived integer SUM is not cast back (" << why << ")\n";
			failures++;
		}
	}
	ExpectVeto("SELECT sum(s.total) FROM (SELECT id, sum(id) AS total FROM t GROUP BY id) s");	// HUGEINT here
	// ORDER BY without TOP in a derived table: `… OFFSET 0 ROWS` (1033 without it; the ORDER BY rule).
	ExpectSql("SELECT s.id FROM (SELECT id FROM t ORDER BY id) s",
			  "SELECT [r1].[id] AS [id] FROM (SELECT [id] FROM [dbo].[t] ORDER BY [t].[id] ASC OFFSET 0 ROWS) AS [r1]");
	ExpectSql("SELECT s.a FROM (SELECT id FROM t) s(a)",
			  "SELECT [r1].[a] AS [a] FROM (SELECT [id] FROM [dbo].[t]) AS [r1] ([a])");  // column aliases
	// A column read through a CAST cannot be keyed from outside; read bare it can.
	ExpectSql(
		"SELECT s.legacy FROM (SELECT legacy FROM t) s WHERE s.legacy = 'x'",
		"SELECT [r1].[legacy] AS [legacy] FROM (SELECT [legacy] FROM [dbo].[t]) AS [r1] WHERE ([r1].[legacy] = @p0)");
	ExpectServerCast("SELECT s.legacy FROM (SELECT legacy FROM t) s WHERE s.legacy = 'x'", "");
	// A division or a floating-point aggregate stays a value outside its node.
	ExpectVeto("SELECT s.id FROM (SELECT id, id / amount AS r FROM t) s WHERE s.r > 1");
	ExpectVeto("SELECT s.id FROM (SELECT id, id / amount AS r FROM t) s ORDER BY s.r LIMIT 2");
	ExpectVeto("SELECT coalesce(s.r, -1) FROM (SELECT id, id / amount AS r FROM t) s");
	ExpectVeto("SELECT coalesce(s.r, s.id) FROM (SELECT id, id / tiny AS r FROM t) s");
	// Nor COUNT's operand: the server's COUNT skips the NULL DuckDB counts as inf (review of #760). Grouped, over a
	// window, two levels down; a floating-point aggregate too, the two sharing one flag.
	ExpectVeto("SELECT count(s.r) FROM (SELECT id, id / tiny AS r FROM t) s");
	ExpectVeto("SELECT s.id, count(s.r) AS c FROM (SELECT id, id / tiny AS r FROM t) s GROUP BY s.id");
	ExpectVeto("SELECT count(s.r) OVER () AS c FROM (SELECT id, id / tiny AS r FROM t) s");
	ExpectVeto("SELECT count(s.r) FROM (SELECT d.r FROM (SELECT id / tiny AS r FROM t) d) s");
	ExpectVeto("SELECT count(s.a) FROM (SELECT id, avg(ratio) AS a FROM t GROUP BY id) s");
	// Refused before it too: the column's type is unknown outside its node (arithmetic, SUM, MAX).
	ExpectVeto("SELECT count(s.r + 1) FROM (SELECT id, id / tiny AS r FROM t) s");
	ExpectVeto("SELECT sum(s.r) FROM (SELECT id, id / tiny AS r FROM t) s");
	ExpectVeto("SELECT max(s.r) FROM (SELECT id, id / tiny AS r FROM t) s");
	ExpectVeto("SELECT s.id FROM (SELECT id, avg(ratio) AS a FROM t GROUP BY id) s WHERE s.a > 1");
	ExpectSql(
		"SELECT s.r FROM (SELECT id, id / amount AS r FROM t) s LIMIT 1",
		"SELECT TOP (1) [r1].[r] AS [r] FROM (SELECT [id], (CAST([id] AS float) / NULLIF(CAST([amount] AS float), 0)) "
		"AS [r] FROM [dbo].[t]) AS [r1]");
	ExpectGain("SELECT * FROM (SELECT id, count(*) AS c FROM t GROUP BY id) s", true);
	ExpectGain("SELECT * FROM (SELECT id FROM t WHERE id > 1) s", false);
	ExpectGain("SELECT id FROM t ORDER BY id LIMIT 0", false);	// an empty result, DuckDB's
	ExpectGain("SELECT count(*) FROM t LIMIT 0", false);
	ExpectGain("SELECT id FROM t LIMIT 1", true);

	// The PR E1 gain check: a join link that equates a unique key cannot send
	// more rows than the other side; one that equates none (many-to-many,
	// CROSS) is uncertain unless an aggregate / DISTINCT / LIMIT bounds it.
	{
		auto uncertain = [&](const std::string &sql, bool expected) {
			WrittenQuery out;
			std::string why;
			if (!Write(sql, out, why) || out.gain_uncertain != expected || out.largest_input_rows != 5000000) {
				std::cerr << "FAIL: gain_uncertain(" << sql << ") != " << expected << " (" << why << ")\n";
				failures++;
			}
		};
		uncertain("SELECT t.name FROM t JOIN u ON u.t_id = t.id", false);	// t's key
		uncertain("SELECT u.label FROM u JOIN t ON t.id = u.t_id", false);	// the right side's key
		uncertain("SELECT a.label FROM u a JOIN u b ON a.t_id = b.t_id JOIN t ON t.id = a.t_id", true);
		uncertain(
			"SELECT a.t_id, count(*) AS c FROM u a JOIN u b ON a.t_id = b.t_id JOIN t ON t.id = a.t_id GROUP BY a.t_id",
			false);
		uncertain("SELECT a.label FROM u a JOIN u b ON a.t_id = b.t_id JOIN t ON t.id = a.t_id LIMIT 5", false);
		uncertain("SELECT t.name FROM t JOIN u ON u.t_id = t.id AND u.label = t.name", false);
		uncertain("SELECT t.id, u.label FROM t CROSS JOIN u ORDER BY t.id", true);
		uncertain("SELECT t.name FROM t SEMI JOIN u ON u.t_id = t.id ORDER BY t.id", false);
		// A GROUP BY / DISTINCT keeping a key of every table reduces nothing.
		uncertain(
			"SELECT a.id, b.id AS bid, count(*) AS c FROM u a JOIN u b ON a.t_id = b.t_id JOIN t ON t.id = a.t_id "
			"GROUP BY a.id, b.id, t.id",
			true);
		uncertain(
			"SELECT DISTINCT a.id, b.id AS bid, t.id AS tid FROM u a JOIN u b ON a.t_id = b.t_id JOIN t ON t.id = "
			"a.t_id",
			true);
		// A comma join is bounded by WHERE's equalities as by an ON.
		uncertain("SELECT t.name FROM t, u WHERE u.t_id = t.id ORDER BY t.id", false);
		uncertain("SELECT t.name FROM t, u WHERE u.t_id > t.id ORDER BY t.id", true);
		// In any FROM order (TPC-H q08 / q09's `part, supplier, lineitem`): t and b are linked by no equality, but from
		// a each is reached by its key, so the joins return no more rows than a has (JoinTreeBounded).
		uncertain("SELECT t.name FROM t, u b, u a WHERE a.t_id = t.id AND b.id = a.id ORDER BY t.id", false);
		uncertain("SELECT t.name FROM u b, t, u a WHERE b.id = a.id AND t.id = a.t_id ORDER BY t.id", false);
		// A many-to-many link stays uncertain whatever the order: no table reaches b by its key.
		uncertain("SELECT t.name FROM u a, u b, t WHERE a.t_id = b.t_id AND t.id = a.t_id ORDER BY t.id", true);
		// Beside an outer join (whose unmatched rows are no table's) only the links one by one judge.
		uncertain(
			"SELECT t.name FROM u b LEFT JOIN u c ON c.id = b.id, t, u a WHERE a.t_id = t.id AND b.id = a.id "
			"ORDER BY t.id",
			true);
		// An OR equality bounds nothing.
		uncertain("SELECT t.name FROM t JOIN u ON u.t_id = t.id OR u.big = 1 ORDER BY t.id", true);
		// Wrapped in a derived table or a CTE, the join's gain is still
		// uncertain (review of E1), unless the node around it reduces.
		uncertain("SELECT * FROM (SELECT a.id FROM t a JOIN t b ON a.name = b.name) s", true);
		uncertain("WITH s AS (SELECT a.id FROM t a JOIN t b ON a.name = b.name) SELECT * FROM s", true);
		uncertain("SELECT count(*) AS c FROM (SELECT a.id FROM t a JOIN t b ON a.name = b.name) s", false);
		// A GROUP BY over the wrapper's columns does not reduce its join: they
		// are not keys of the tables inside.
		uncertain("SELECT s.id, count(*) AS c FROM (SELECT a.id FROM t a JOIN t b ON a.name = b.name) s GROUP BY s.id",
				  true);
		// A derived table's GROUP BY columns are its key.
		uncertain("SELECT t.name, s.c FROM t JOIN (SELECT id, count(*) AS c FROM t GROUP BY id) s ON s.id = t.id",
				  false);
		// ... named by its column aliases too.
		uncertain("SELECT t.name, s.c FROM t JOIN (SELECT id, count(*) FROM t GROUP BY id) s(k, c) ON s.k = t.id",
				  false);
	}
	// A subquery's column aliases (TPC-H q13): DuckDB renames its first columns, keeps the others' names; T-SQL's
	// derived column list names them all.
	ExpectSql("SELECT s.c, count(*) AS n FROM (SELECT id, count(*) FROM t GROUP BY id) AS s(k, c) GROUP BY s.c",
			  "SELECT [r1].[c] AS [c], COUNT_BIG(*) AS [n] FROM (SELECT [id], COUNT_BIG(*) AS [count_star()] FROM "
			  "[dbo].[t] GROUP BY [id]) AS [r1] ([k], [c]) GROUP BY [r1].[c]");
	ExpectSql("SELECT s.k, s.name FROM (SELECT id, name FROM t) AS s(k) LIMIT 1",
			  "SELECT TOP (1) [r1].[k] AS [k], [r1].[name] AS [name] FROM (SELECT [id], [name] FROM [dbo].[t]) AS [r1] "
			  "([k], [name])");
	ExpectVeto("SELECT * FROM (SELECT id, name FROM t) AS s(a, b, c)");	   // more aliases than columns
	ExpectVeto("SELECT * FROM (SELECT id, name FROM t) AS s(name)");	   // two columns named name
	ExpectVeto("SELECT * FROM (SELECT id, name FROM t) AS s(a, \"A \")");  // one name to the server (8156)
	ExpectVeto("SELECT * FROM (SELECT id FROM t) AS s(" + std::string(129, 'a') + ")");	 // past 128 characters
	ExpectVeto("SELECT * FROM (SELECT id, name FROM t) AS s(ss, \"\xC3\x9F\")");		 // ss and ß: one name there

	// Subqueries in expressions (PR E1): IN / EXISTS / a scalar subquery,
	// correlated through the outer node's aliases, the inner's aliased past them.
	ExpectSql("SELECT id FROM t WHERE id IN (SELECT t_id FROM u)",
			  "SELECT [r1].[id] AS [id] FROM [dbo].[t] AS [r1] WHERE ([r1].[id] IN (SELECT [r2].[t_id] AS [t_id] FROM "
			  "[dbo].[u] AS [r2]))");
	ExpectSql("SELECT id FROM t WHERE NOT EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id)",
			  "SELECT [r1].[id] AS [id] FROM [dbo].[t] AS [r1] WHERE (NOT EXISTS (SELECT 1 AS [1] FROM [dbo].[u] AS "
			  "[r2] WHERE ([r2].[t_id] = [r1].[id])))");
	ExpectSql("SELECT id, (SELECT max(t_id) FROM u WHERE u.id = t.id) AS m FROM t",
			  "SELECT [r1].[id] AS [id], (SELECT MAX([r2].[t_id]) AS [max(t_id)] FROM [dbo].[u] AS [r2] WHERE "
			  "([r2].[id] = [r1].[id])) AS [m] FROM [dbo].[t] AS [r1]");
	ExpectVeto("SELECT id FROM t WHERE id IN (SELECT t_id, id FROM u)");
	// An integer constant outside int: BIGINT here, numeric(10,0) there
	// (review of #399: only the upper bound was checked).
	ExpectVeto("SELECT -3000000000 FROM t LIMIT 1");
	ExpectVeto("SELECT 3000000000 FROM t LIMIT 1");	 // two columns
	// An ORDER BY with no LIMIT in a subquery: `… OFFSET 0 ROWS` (1033 without it; the ORDER BY rule).
	ExpectSql("SELECT id FROM t WHERE id IN (SELECT t_id FROM u ORDER BY t_id)",
			  "SELECT [r1].[id] AS [id] FROM [dbo].[t] AS [r1] WHERE ([r1].[id] IN (SELECT [r2].[t_id] AS [t_id] FROM "
			  "[dbo].[u] AS [r2] ORDER BY CASE WHEN [r2].[t_id] IS NULL THEN 1 ELSE 0 END, [r2].[t_id] ASC OFFSET 0 "
			  "ROWS))");
	ExpectVeto("SELECT id FROM t WHERE id > ANY (SELECT t_id FROM u)");			  // not = ANY
	ExpectVeto("SELECT id FROM t WHERE 0 < (SELECT max(u.t_id + t.id) FROM u)");  // an outer aggregate
	ExpectVeto("SELECT sum((SELECT max(t_id) FROM u)) FROM t");					  // 130 there
	ExpectSql(
		"SELECT id FROM u WHERE label IN (SELECT legacy FROM t)",
		"SELECT [r1].[id] AS [id] FROM [dbo].[u] AS [r1] WHERE ([r1].[label] IN (SELECT [r2].[legacy] AS [legacy] "
		"FROM [dbo].[t] AS [r2]))");
	ExpectServerCast("SELECT id FROM u WHERE label IN (SELECT legacy FROM t)", "");	 // read through a CAST
	ExpectVeto("SELECT id FROM t WHERE (SELECT id / 0 FROM u LIMIT 1) > 1");		 // a division compared
	ExpectGain("SELECT id FROM t WHERE id IN (SELECT t_id FROM u)", true);
	{
		// A correlated subquery asked about on its own refers outside.
		WrittenQuery out;
		std::string why;
		if (Write("SELECT 1 FROM u WHERE u.t_id = t.id", out, why) || !out.refers_outside) {
			std::cerr << "FAIL: a correlated subquery alone does not refer outside (" << why << ")\n";
			failures++;
		}
		if (Write("SELECT 1 FROM u WHERE u.nope = 1", out, why) || out.refers_outside) {
			std::cerr << "FAIL: an unknown qualified column refers outside\n";
			failures++;
		}
	}
	{
		SQLWriterOptions lenient;
		lenient.scalar_subquery_errors = false;
		WrittenQuery out;
		std::string why;
		if (WriteWith(lenient, "SELECT id FROM t WHERE id = (SELECT t_id FROM u LIMIT 1)", out, why)) {
			std::cerr << "FAIL: a scalar subquery pushed under scalar_subquery_error_on_multiple_rows = false\n";
			failures++;
		}
	}

	// Set operations (PR E1): rendered where nested -- the catalog keeps one
	// at a statement's top with DuckDB; the writer renders it either way.
	ExpectSql("SELECT count(*) FROM (SELECT id FROM t UNION ALL SELECT t_id FROM u) s",
			  "SELECT COUNT_BIG(*) AS [count_star()] FROM (SELECT [r1].[id] AS [id] FROM [dbo].[t] AS [r1] UNION ALL "
			  "SELECT [r1].[t_id] AS [t_id] FROM [dbo].[u] AS [r1]) AS [r1]");
	ExpectSql("SELECT id FROM t WHERE id IN (SELECT id FROM t EXCEPT SELECT t_id FROM u)",
			  "SELECT [r1].[id] AS [id] FROM [dbo].[t] AS [r1] WHERE ([r1].[id] IN (SELECT [r2].[id] AS [id] FROM "
			  "[dbo].[t] AS [r2] EXCEPT SELECT [r2].[t_id] AS [t_id] FROM [dbo].[u] AS [r2]))");
	ExpectVeto("SELECT count(*) FROM (SELECT id FROM t EXCEPT ALL SELECT t_id FROM u) s");	   // no EXCEPT ALL
	ExpectVeto("SELECT count(*) FROM (SELECT id FROM t UNION SELECT big FROM u) s");		   // int with bigint
	ExpectVeto("SELECT count(*) FROM (SELECT id FROM t UNION BY NAME SELECT t_id FROM u) s");  // BY NAME
	// Floating-point aggregates compared.
	ExpectVeto("SELECT count(*) FROM (SELECT avg(ratio) AS a FROM t UNION SELECT avg(ratio) AS a FROM t) s");
	ExpectVeto("SELECT count(*) FROM (SELECT legacy FROM t UNION ALL SELECT label FROM u) s");	// two string types
	// ORDER BY / LIMIT of the set operation: a SELECT * wrapper; of a member:
	// the member in a derived table of its own.
	ExpectSql("SELECT s.id FROM (SELECT id FROM t UNION SELECT t_id FROM u ORDER BY id LIMIT 2) s LIMIT 5",
			  "SELECT TOP (5) [r1].[id] AS [id] FROM (SELECT TOP (2) [r1].[id] AS [id] FROM (SELECT [r2].[id] AS [id] "
			  "FROM [dbo].[t] AS [r2] UNION SELECT [r2].[t_id] AS [t_id] FROM [dbo].[u] AS [r2]) AS [r1] ORDER BY "
			  "CASE WHEN [r1].[id] IS NULL THEN 1 ELSE 0 END, [r1].[id] ASC) AS [r1]");
	ExpectSql("SELECT count(*) FROM ((SELECT id FROM t ORDER BY id LIMIT 1) UNION ALL SELECT t_id FROM u) s",
			  "SELECT COUNT_BIG(*) AS [count_star()] FROM (SELECT * FROM (SELECT TOP (1) [r1].[id] AS [id] FROM "
			  "[dbo].[t] AS [r1] ORDER BY [r1].[id] ASC) AS [q1] UNION ALL SELECT [r1].[t_id] AS [t_id] FROM [dbo].[u] "
			  "AS [r1]) AS [r1]");
	// A member ordered with no LIMIT: in a derived table of its own, `… OFFSET 0 ROWS` (the ORDER BY rule).
	ExpectSql("SELECT count(*) FROM (SELECT id FROM t UNION ALL (SELECT t_id FROM u ORDER BY t_id)) s",
			  "SELECT COUNT_BIG(*) AS [count_star()] FROM (SELECT [r1].[id] AS [id] FROM [dbo].[t] AS [r1] UNION ALL "
			  "SELECT * FROM (SELECT [r1].[t_id] AS [t_id] FROM [dbo].[u] AS [r1] ORDER BY CASE WHEN [r1].[t_id] IS "
			  "NULL THEN 1 ELSE 0 END, [r1].[t_id] ASC OFFSET 0 ROWS) AS [q2]) AS [r1]");
	ExpectVeto("SELECT s.id FROM (SELECT id FROM t UNION SELECT t_id FROM u ORDER BY id + 1 LIMIT 2) s");
	ExpectGain("SELECT * FROM (SELECT id FROM t UNION ALL SELECT t_id FROM u) s", false);
	ExpectGain("SELECT * FROM (SELECT id FROM t UNION SELECT t_id FROM u) s", true);

	// CTEs (PR E1): inlined where referenced, a body seeing the earlier ones.
	ExpectSql("WITH q AS (SELECT id, count(*) AS c FROM t GROUP BY id) SELECT q.id FROM q WHERE q.c > 1",
			  "SELECT [r1].[id] AS [id] FROM (SELECT [id], COUNT_BIG(*) AS [c] FROM [dbo].[t] GROUP BY [id]) AS [r1] "
			  "WHERE ([r1].[c] > @p0)");
	ExpectSql("WITH a AS (SELECT id FROM t GROUP BY id), b AS (SELECT a.id FROM a) SELECT count(*) FROM b",
			  "SELECT COUNT_BIG(*) AS [count_star()] FROM (SELECT [r1].[id] AS [id] FROM (SELECT [id] FROM [dbo].[t] "
			  "GROUP BY [id]) AS [r1]) AS [r1]");
	// A qualified name is the table, not the CTE of that name.
	ExpectSql("WITH t AS (SELECT t_id FROM u GROUP BY t_id) SELECT count(*) FROM dbo.t",
			  "SELECT COUNT_BIG(*) AS [count_star()] FROM [dbo].[t]");
	ExpectVeto("WITH a AS (SELECT id FROM t ORDER BY id LIMIT 2) SELECT count(*) FROM a x, a y");  // LIMIT twice
	ExpectVeto("WITH a AS (SELECT id FROM t ORDER BY id LIMIT 2) SELECT id FROM t WHERE id IN (SELECT id FROM a)");
	ExpectVeto("WITH a(x) AS (SELECT id FROM t GROUP BY id) SELECT count(*) FROM a");  // column aliases
	ExpectVeto("WITH a AS (SELECT b.id FROM b), b AS (SELECT id FROM t GROUP BY id) SELECT count(*) FROM a");
	ExpectGain("WITH q AS (SELECT id, count(*) AS c FROM t GROUP BY id) SELECT * FROM q", true);
	{
		// A CTE read twice by a CTE read twice ... doubles per level: past the
		// cap it is vetoed, and quickly (review of E1).
		std::string sql = "WITH c0 AS (SELECT id FROM t WHERE id > 1)";
		for (int level = 1; level <= 30; level++) {
			sql += ", c" + std::to_string(level) + " AS (SELECT x.id FROM c" + std::to_string(level - 1) + " x JOIN c" +
				   std::to_string(level - 1) + " y ON x.id = y.id)";
		}
		sql += " SELECT count(*) FROM c30";
		ExpectVeto(sql);
	}
	// A scalar subquery pushed only when it returns one row: a key lookup, an
	// aggregate, a LIMIT 1 (review of E1: lazily evaluated on the server).
	ExpectSql("SELECT id, (SELECT label FROM u WHERE u.id = t.id) AS l FROM t",
			  "SELECT [r1].[id] AS [id], (SELECT [r2].[label] AS [label] FROM [dbo].[u] AS [r2] WHERE ([r2].[id] = "
			  "[r1].[id])) AS [l] FROM [dbo].[t] AS [r1]");
	ExpectVeto("SELECT id, (SELECT label FROM u WHERE u.t_id = t.id) AS l FROM t");
	// A string key against an outer column: other rules may meet two keys.
	ExpectVeto("SELECT id, (SELECT t_id FROM u WHERE u.label = t.name) AS l FROM t");
	ExpectVeto("SELECT id, (SELECT label FROM u WHERE u.id = t.id OR u.id = 1) AS l FROM t");
	ExpectVeto("SELECT id, (SELECT max(t_id) FROM u WHERE u.id = t.id) FROM t");  // no alias
	// A LIMIT anywhere in the body, or reached through another CTE under a
	// subquery expression (review of E1).
	ExpectVeto("WITH a AS (SELECT * FROM (SELECT id FROM t ORDER BY id LIMIT 1) s) SELECT count(*) FROM a x, a y");
	ExpectVeto(
		"WITH a AS (SELECT id FROM t ORDER BY id LIMIT 1), b AS (SELECT id FROM a) SELECT id FROM t WHERE EXISTS "
		"(SELECT 1 FROM b WHERE b.id = t.id)");
	{
		// A body inlined twice renders its constant twice, each its own @pN.
		WrittenQuery out;
		std::string why;
		if (!Write("WITH a AS (SELECT id FROM t WHERE id > 5) SELECT x.id FROM a x JOIN a y ON x.id = y.id", out,
				   why) ||
			out.params.size() != 2 || out.statement.find("@p0") == std::string::npos ||
			out.statement.find("@p1") == std::string::npos) {
			std::cerr << "FAIL: a CTE inlined twice (" << why << "): " << out.statement << "\n";
			failures++;
		}
	}

	// The gain rule: a node the catalog scan serves as well stays with it.
	ExpectGain("SELECT * FROM t", false);
	ExpectGain("SELECT id FROM t WHERE id = 1", false);
	ExpectGain("SELECT id FROM t ORDER BY id", true);
	ExpectGain("SELECT id FROM t LIMIT 1", true);
	ExpectGain("SELECT DISTINCT id FROM t", true);
	ExpectGain("SELECT count(*) FROM t", true);
	ExpectGain("SELECT id FROM t GROUP BY id", true);
	ExpectGain("SELECT id + 1 FROM t WHERE id > 1", false);
	ExpectGain("SELECT t.id FROM t JOIN u ON t.id = u.t_id", true);
	ExpectGain("SELECT t.id FROM t CROSS JOIN u", false);
	ExpectGain("SELECT t.id FROM t JOIN u ON t.id = u.t_id CROSS JOIN t AS z", false);
	ExpectGain("SELECT t.id FROM t, u WHERE t.id = u.t_id", false);

	// column_types spells the collation that ToString leaves out.
	auto columns = Columns();
	auto legacy = ColumnTypeName(columns[7].NativeDuckDBType());
	if (legacy != "MSSQL_VARCHAR(30, 'SQL_Latin1_General_CP1_CI_AS')") {
		std::cerr << "FAIL: ColumnTypeName(legacy) = " << legacy << "\n";
		failures++;
	}
	if (!ColumnTypeName(LogicalType::INVALID).empty()) {
		std::cerr << "FAIL: ColumnTypeName(INVALID) is not empty\n";
		failures++;
	}
	if (ColumnTypeName(columns[6].duckdb_type) != "TIMESTAMP_NS") {
		std::cerr << "FAIL: ColumnTypeName(ts) = " << ColumnTypeName(columns[6].duckdb_type) << "\n";
		failures++;
	}

	if (failures) {
		std::cerr << failures << " failure(s)\n";
		return 1;
	}
	std::cout << "test_sql_writer: all passed\n";
	return 0;
}
