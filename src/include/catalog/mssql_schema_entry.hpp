#pragma once

#include "catalog/mssql_table_set.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/shared_ptr.hpp"	 // duckdb::enable_shared_from_this (spec 052)
#include "duckdb/parser/parsed_data/create_schema_info.hpp"

namespace duckdb {

//===----------------------------------------------------------------------===//
// Forward declarations
//===----------------------------------------------------------------------===//

class MSSQLCatalog;

//===----------------------------------------------------------------------===//
// MSSQLSchemaEntry - DuckDB schema entry for SQL Server schema
//
// Inherits enable_shared_from_this (spec 052) so the parent MSSQLCatalog can
// route detached/invalidated schema entries into a graveyard that keeps them
// alive while binders still hold raw pointers from a previous LookupSchema.
//===----------------------------------------------------------------------===//

class MSSQLSchemaEntry : public SchemaCatalogEntry, public enable_shared_from_this<MSSQLSchemaEntry> {
public:
	// Constructor
	MSSQLSchemaEntry(Catalog &catalog, const string &name);

	~MSSQLSchemaEntry() override;

	//===----------------------------------------------------------------------===//
	// Required Overrides
	//===----------------------------------------------------------------------===//

	optional_ptr<CatalogEntry> CreateTable(CatalogTransaction transaction, BoundCreateTableInfo &info) override;

	optional_ptr<CatalogEntry> CreateFunction(CatalogTransaction transaction, CreateFunctionInfo &info) override;

	optional_ptr<CatalogEntry> CreateIndex(CatalogTransaction transaction, CreateIndexInfo &info,
										   TableCatalogEntry &table) override;

	optional_ptr<CatalogEntry> CreateView(CatalogTransaction transaction, CreateViewInfo &info) override;

	optional_ptr<CatalogEntry> CreateSequence(CatalogTransaction transaction, CreateSequenceInfo &info) override;

	optional_ptr<CatalogEntry> CreateTableFunction(CatalogTransaction transaction,
												   CreateTableFunctionInfo &info) override;

	optional_ptr<CatalogEntry> CreateCopyFunction(CatalogTransaction transaction,
												  CreateCopyFunctionInfo &info) override;

	optional_ptr<CatalogEntry> CreatePragmaFunction(CatalogTransaction transaction,
													CreatePragmaFunctionInfo &info) override;

	optional_ptr<CatalogEntry> CreateCollation(CatalogTransaction transaction, CreateCollationInfo &info) override;

	optional_ptr<CatalogEntry> CreateType(CatalogTransaction transaction, CreateTypeInfo &info) override;

	void Alter(CatalogTransaction transaction, AlterInfo &info) override;

	void Scan(ClientContext &context, CatalogType type, const std::function<void(CatalogEntry &)> &callback) override;
	//! DuckDB #27930: duckdb_tables() / duckdb_columns() hand their table_name and table_oid
	//! filters down. Names a filter pins (= / IN) are looked up one by one, as a bind would; an
	//! oid can only belong to an entry already built, so it is answered from those. Anything else
	//! lists the schema, as before. DuckDB re-checks every entry this hands back.
	void Scan(ClientContext &context, SchemaScanInfo &info) override;
	//! Scan(context, info)'s body, under MSSQLCatalog::ListGuarded (issue #752).
	void ScanUnguarded(ClientContext &context, SchemaScanInfo &info);
	//! Issue #412: DuckDB's "did you mean" hint for a missing table reads entry
	//! names only, and the default walks Scan, which loads every column of the
	//! catalog. This one compares table names, from the cache or one
	//! names-only query.
	SimilarCatalogEntry GetSimilarEntry(CatalogTransaction transaction, const EntryLookupInfo &lookup_info) override;

	void Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) override;

	void DropEntry(ClientContext &context, DropInfo &info) override;

	// LookupEntry is the new virtual method (replaces GetEntry)
	optional_ptr<CatalogEntry> LookupEntry(CatalogTransaction transaction, const EntryLookupInfo &lookup_info) override;

	//===----------------------------------------------------------------------===//
	// MSSQL-specific
	//===----------------------------------------------------------------------===//

	// Get parent MSSQL catalog
	MSSQLCatalog &GetMSSQLCatalog();

	// Get table set for lazy loading
	MSSQLTableSet &GetTableSet();

private:
	MSSQLTableSet tables_;	// Lazy-loaded tables and views
};

}  // namespace duckdb
