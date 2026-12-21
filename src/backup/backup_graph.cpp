#include "backup/backup_graph.hpp"

#include <algorithm>
#include <cstdio>

namespace duckdb {
namespace mssql {
namespace backup {

GraphRole GraphRoleOf(int32_t status2, int32_t column_id, bool hidden) {
	GraphRole role = GraphRole::None;
	if (status2 & OBJECT_GRAPH_NODE) {
		role = column_id == 1 ? GraphRole::Internal : column_id == 2 ? GraphRole::OwnId : GraphRole::None;
	} else if (status2 & OBJECT_GRAPH_EDGE) {
		switch (column_id) {
		case 1:
		case 3:
		case 4:
		case 6:
		case 7:
			role = GraphRole::Internal;
			break;
		case 2:
			role = GraphRole::OwnId;
			break;
		case 5:
			role = GraphRole::FromId;
			break;
		case 8:
			role = GraphRole::ToId;
			break;
		default:
			break;
		}
	}
	return (role == GraphRole::Internal) == hidden ? role : GraphRole::None;
}

GraphSources GraphSourcesOf(GraphRole role) {
	GraphSources s;
	s.id_column = role == GraphRole::FromId ? 4 : role == GraphRole::ToId ? 7 : 1;
	s.object_column = role == GraphRole::FromId ? 3 : role == GraphRole::ToId ? 6 : 0;
	return s;
}

//! `text` in a JSON string, escaped as the server escapes a graph id's names (measured on 2025: `"`, `\` and `/`; any
//! other character as it is), a control character as STRING_ESCAPE writes it.
static std::string Escaped(const std::string &text) {
	std::string out;
	for (char ch : text) {
		switch (ch) {
		case '"':
		case '\\':
		case '/':
			out += '\\';
			out += ch;
			break;
		case '\b':
			out += "\\b";
			break;
		case '\f':
			out += "\\f";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		default:
			if (static_cast<unsigned char>(ch) < 0x20) {
				char code[8];
				snprintf(code, sizeof(code), "\\u%04x", static_cast<unsigned>(ch));
				out += code;
			} else {
				out += ch;
			}
		}
	}
	return out;
}

void GraphNames::Add(int32_t object_id, bool edge, const std::string &schema, const std::string &table) {
	std::string prefix = std::string("{\"type\":\"") + (edge ? "edge" : "node") + "\",\"schema\":\"" + Escaped(schema) +
						 "\",\"table\":\"" + Escaped(table) + "\",\"id\":";
	longest_ = std::max(longest_, prefix.size());
	prefixes_[object_id] = std::move(prefix);
}

std::string GraphIdText(const std::string &prefix, int64_t id) {
	return prefix + std::to_string(id) + "}";
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
