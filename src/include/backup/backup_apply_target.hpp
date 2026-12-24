//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_target.hpp
//
// Spec 089 PR 5: where an import writes -- an attached lake, and in it the schema of `parent_schema` its schemas are
// in, the registry's among them. [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <utility>

namespace duckdb {
namespace mssql {
namespace backup {

//! A JSON string literal.
std::string JsonString(const std::string &text);

struct LakeTarget {
	//! The lake's name as attached.
	std::string catalog;
	//! `parent_schema`, a schema at the lake's root; empty: the root itself.
	std::string parent;

	LakeTarget() = default;
	explicit LakeTarget(std::string catalog_p, std::string parent_p = std::string())
		: catalog(std::move(catalog_p)), parent(std::move(parent_p)) {}

	//! The lake's name as a string literal, for DuckLake's functions.
	std::string Literal() const;
	//! The import's `schema` in a statement: `lake`.[`parent`.]`schema`, each quoted where it needs it.
	std::string Schema(const std::string &schema) const;
	//! The same schema as DuckLake's functions take it, and its snapshot log and options give it: [`parent`.]`schema`,
	//! each part quoted where it needs it.
	std::string SchemaPath(const std::string &schema) const;
	//! `schema` as a message names it: [parent.]schema.
	std::string SchemaLabel(const std::string &schema) const;

	//! What an `extra_info` of this import's commits starts with after its brace: its parent's key, or nothing.
	std::string ExtraInfoStart() const;
	//! The condition on a row of ducklake_snapshots (`alias`.) that it is a commit of this import: the applier's, under
	//! the same parent.
	std::string IsOwnCommit(const std::string &alias = std::string()) const;
	//! A name (SQL text) as DuckDB's catalog compares names: its ASCII letters in lower case, "Ä" and "ä" two names;
	//! SQL's lower() folds every letter.
	static std::string Folded(const std::string &name);
	//! The parent an extra_info (`info`, SQL) names, as SQL: NULL or empty for a commit of an import at the root.
	static std::string ParentOfCommit(const std::string &info);
	//! IsOwnCommit, and its extra_info goes on with `rest` (SQL of a text: what follows ExtraInfoStart).
	std::string IsOwnCommitWith(const std::string &rest, const std::string &alias = std::string()) const;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
