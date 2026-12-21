// A graph table's $ columns (backup_graph): a column's role by its table's kind, its place and its flag; the JSON of a
// graph id as SQL Server writes it (the expected texts are the server's, measured on 2025).

#include <iostream>
#include <string>

#include "backup/backup_graph.hpp"

using namespace duckdb::mssql::backup;

static int failures = 0;

static void Check(bool ok, const std::string &what) {
	if (!ok) {
		std::cerr << "FAIL: " << what << "\n";
		failures++;
	}
}

static void Roles() {
	const GraphRole none = GraphRole::None, in = GraphRole::Internal;
	const GraphRole edge[] = {in, GraphRole::OwnId, in, in, GraphRole::FromId, in, in, GraphRole::ToId, none};
	for (int32_t i = 0; i < 9; i++) {
		Check(GraphRoleOf(OBJECT_GRAPH_EDGE, i + 1, edge[i] == in) == edge[i], "edge column " + std::to_string(i + 1));
		Check(GraphRoleOf(OBJECT_GRAPH_EDGE, i + 1, edge[i] != in) == none, "an edge's column of the other flag");
		Check(GraphRoleOf(0, i + 1, edge[i] == in) == none, "no graph table's");
	}
	Check(GraphRoleOf(OBJECT_GRAPH_NODE, 1, true) == in, "graph_id");
	Check(GraphRoleOf(OBJECT_GRAPH_NODE, 2, false) == GraphRole::OwnId, "$node_id");
	Check(GraphRoleOf(OBJECT_GRAPH_NODE, 3, false) == none && GraphRoleOf(OBJECT_GRAPH_NODE, 5, false) == none,
		  "a node's own columns");
	const GraphSources own = GraphSourcesOf(GraphRole::OwnId), from = GraphSourcesOf(GraphRole::FromId),
					   to = GraphSourcesOf(GraphRole::ToId);
	Check(own.id_column == 1 && own.object_column == 0, "an own id's source");
	Check(from.id_column == 4 && from.object_column == 3 && to.id_column == 7 && to.object_column == 6,
		  "the ends' sources");
}

static void Texts() {
	GraphNames names;
	names.Add(7, false, "s\"q\\x/\xC3\xA9", "n\"o\\d/\xF0\x9F\x99\x82");
	names.Add(8, true, "dbo", "ze");
	names.Add(9, false, "a\tb", std::string("c\x01"));
	Check(names.Find(7) && GraphIdText(*names.Find(7), 0) ==
							   "{\"type\":\"node\",\"schema\":\"s\\\"q\\\\x\\/\xC3\xA9\",\"table\":\"n\\\"o\\\\d\\/"
							   "\xF0\x9F\x99\x82\",\"id\":0}",
		  "a node of names to escape");
	Check(names.Find(8) &&
			  GraphIdText(*names.Find(8), 2) == "{\"type\":\"edge\",\"schema\":\"dbo\",\"table\":\"ze\",\"id\":2}",
		  "an edge");
	Check(names.Find(9) && names.Find(9)->find("a\\tb") != std::string::npos &&
			  names.Find(9)->find("c\\u0001") != std::string::npos,
		  "control characters");
	Check(!names.Find(10), "a dropped table");
	Check(names.MaxBytes() >= GraphIdText(*names.Find(7), INT64_MIN).size(), "the longest id's bytes");
}

int main() {
	Roles();
	Texts();
	std::cout << (failures ? "FAILED" : "PASSED") << std::endl;
	return failures ? 1 : 0;
}
