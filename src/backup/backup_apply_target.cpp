//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_target.cpp
//
// Spec 089 PR 5: where an import writes in a lake. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_apply_target.hpp"

#include "backup/backup_apply_session.hpp"

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"

#include <cstdio>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

constexpr const char *PARENT_KEY = "{\"parent_schema\":";

}  // namespace

std::string JsonString(const std::string &text) {
	std::string out = "\"";
	for (const unsigned char c : text) {
		switch (c) {
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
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
			if (c < 0x20) {
				char buffer[8];
				snprintf(buffer, sizeof(buffer), "\\u%04x", c);
				out += buffer;
			} else {
				out += static_cast<char>(c);
			}
		}
	}
	return out + "\"";
}

std::string LakeTarget::Literal() const {
	return SQLString::ToString(catalog);
}

std::string LakeTarget::Schema(const std::string &schema) const {
	return SQLIdentifier::ToString(catalog) + "." + SchemaPath(schema);
}

std::string LakeTarget::SchemaPath(const std::string &schema) const {
	return (parent.empty() ? std::string() : SQLIdentifier::ToString(parent) + ".") + SQLIdentifier::ToString(schema);
}

std::string LakeTarget::SchemaLabel(const std::string &schema) const {
	return (parent.empty() ? std::string() : parent + ".") + schema;
}

std::string LakeTarget::ExtraInfoStart() const {
	// A schema's name is found whatever its case, so the commits are too.
	return parent.empty() ? std::string("{") : PARENT_KEY + JsonString(StringUtil::Lower(parent)) + ",";
}

std::string LakeTarget::IsOwnCommit(const std::string &alias) const {
	const auto info = alias + "commit_extra_info";
	const auto author = alias + "author = " + SQLString::ToString(APPLY_AUTHOR);
	if (parent.empty()) {
		return "(" + author + " AND NOT coalesce(starts_with(" + info + ", " + SQLString::ToString(PARENT_KEY) +
			   "), false))";
	}
	return "(" + author + " AND starts_with(" + info + ", " + SQLString::ToString(ExtraInfoStart()) + "))";
}

std::string LakeTarget::Folded(const std::string &name) {
	return "translate(" + name + ", 'ABCDEFGHIJKLMNOPQRSTUVWXYZ', 'abcdefghijklmnopqrstuvwxyz')";
}

std::string LakeTarget::ParentOfCommit(const std::string &info) {
	return "regexp_extract(" + info + R"re(, '^\{"parent_schema":"((?:[^"\\]|\\.)*)"', 1))re";
}

std::string LakeTarget::IsOwnCommitWith(const std::string &rest, const std::string &alias) const {
	return "(" + alias + "author = " + SQLString::ToString(APPLY_AUTHOR) + " AND starts_with(" + alias +
		   "commit_extra_info, " + SQLString::ToString(ExtraInfoStart()) + " || " + rest + "))";
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
