#include "copy/target_resolver.hpp"
#include "catalog/mssql_column_info.hpp"
#include "catalog/mssql_column_names.hpp"
#include "catalog/mssql_ddl_translator.hpp"
#include "codec/clr/spatial_codec.hpp"
#include "codec/code_page/code_page.hpp"
#include "codec/sql_vector/vector_codec.hpp"
#include "codec/variant/variant_write.hpp"
#include "query/mssql_sql_params.hpp"

#include "tds/encoding/bcp_row_encoder.hpp"

#include "catalog/mssql_catalog.hpp"
#include "codec/target_string_type.hpp"
#include "copy/bcp_config.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "query/mssql_simple_query.hpp"
#include "tds/tds_connection.hpp"
#include "tds/tds_types.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>

namespace duckdb {
namespace mssql {

//===----------------------------------------------------------------------===//
// Debug Logging
//===----------------------------------------------------------------------===//

static int GetDebugLevel() {
	const char *env = std::getenv("MSSQL_DEBUG");
	if (!env) {
		return 0;
	}
	return std::atoi(env);
}

static void DebugLog(int level, const char *format, ...) {
	if (GetDebugLevel() < level) {
		return;
	}
	va_list args;
	va_start(args, format);
	fprintf(stderr, "[MSSQL COPY] ");
	vfprintf(stderr, format, args);
	fprintf(stderr, "\n");
	va_end(args);
}

//===----------------------------------------------------------------------===//
// BCPCopyTarget Implementation
//===----------------------------------------------------------------------===//

void BCPCopyTarget::DetectTempTable() {
	if (!table_name.empty()) {
		if (table_name.size() >= 2 && table_name[0] == '#' && table_name[1] == '#') {
			is_global_temp = true;
			is_temp_table = false;
		} else if (table_name[0] == '#') {
			is_temp_table = true;
			is_global_temp = false;
		}
	}
}

string BCPCopyTarget::GetFullyQualifiedName() const {
	// For temp tables with empty schema, return just the table name
	if (schema_name.empty() && IsTempTable()) {
		return GetBracketedTable();
	}
	return GetBracketedSchema() + "." + GetBracketedTable();
}

string BCPCopyTarget::GetBracketedSchema() const {
	return MSSQLDDLTranslator::QuoteName(schema_name);
}

string BCPCopyTarget::GetBracketedTable() const {
	return MSSQLDDLTranslator::QuoteName(table_name);
}

//===----------------------------------------------------------------------===//
// UTF-8 on the write wire (spec 060 / issue #225)
//===----------------------------------------------------------------------===//

//! Latin1_General_100_CI_AS_SC_UTF8, as the server itself sends it in
//! COLMETADATA: LCID 0x0409, flags 0x4D (fIgnoreCase | fIgnoreWidth |
//! fIgnoreKana | fUTF8), version 2, SortId 0. Read off the wire rather than
//! derived from a table — COLLATIONPROPERTY's CollationID is a different
//! namespace and Fabric closes the connection on it.
//!
//! A CONSTANT is correct here, and the existing code is the proof: every string
//! column has always been declared SQL_Latin1_General_CP1_CI_AS whatever the
//! target's own collation was, and loads into differently-collated columns work.
//! The declared collation tells the server how to READ the bytes; it then
//! converts into the column's own. Code page 65001 reads any UTF-8, so one
//! constant covers every UTF-8 target.
static const std::array<uint8_t, 5> UTF8_WIRE_COLLATION = {0x09, 0x04, 0xD0, 0x24, 0x00};

//! Past this many bytes a varchar column has to be MAX, and travels as PLP.
static constexpr int32_t MAX_INLINE_VARCHAR_BYTES = 8000;

//! Does this target column hold UTF-8 bytes? Only a char type can, and only
//! under a collation whose name ends in _UTF8 — the same test #225 uses on the
//! read side, and the reason it is a name test is that Fabric refuses
//! COLLATIONPROPERTY.
static bool IsUtf8CharColumn(const string &type_name, const string &collation_name) {
	const string lower = StringUtil::Lower(type_name);
	if (lower != "varchar" && lower != "char") {
		return false;
	}
	return StringUtil::EndsWith(StringUtil::Upper(collation_name), "_UTF8");
}

//===----------------------------------------------------------------------===//
// BCPColumnMetadata Implementation
//===----------------------------------------------------------------------===//

bool BCPColumnMetadata::IsVariableLengthUSHORT() const {
	// NVARCHARTYPE (0xE7), BIGVARCHRTYPE (0xA7) and BIGVARBINARYTYPE (0xA5) use USHORTLEN
	return tds_type_token == 0xE7 || tds_type_token == 0xA7 || tds_type_token == 0xA5;
}

bool BCPColumnMetadata::IsFixedLength() const {
	// INTNTYPE, BITNTYPE, FLTNTYPE, DECIMALNTYPE, GUIDTYPE, date/time types
	switch (tds_type_token) {
	case 0x26:	// INTNTYPE
	case 0x68:	// BITNTYPE
	case 0x6D:	// FLTNTYPE
	case 0x6A:	// DECIMALNTYPE
	case 0x6C:	// NUMERICNTYPE
	case 0x24:	// GUIDTYPE
	case 0x28:	// DATENTYPE
	case 0x29:	// TIMENTYPE
	case 0x2A:	// DATETIME2NTYPE
	case 0x2B:	// DATETIMEOFFSETNTYPE
		return true;
	default:
		return false;
	}
}

string BCPColumnMetadata::GetSQLServerTypeDeclaration() const {
	if (IsVector()) {
		return "vector(" + std::to_string(vector_dims) + (vector_element_type == 1 ? ", float16)" : ")");
	}
	if (IsSpatial()) {
		return spatial == SpatialKind::Geography ? "geography" : "geometry";  // spec 093 T6
	}
	switch (tds_type_token) {
	case tds::TDS_TYPE_BITN:
		return "bit";

	case tds::TDS_TYPE_INTN:
		if (max_length == 1) {
			return "tinyint";
		} else if (max_length == 2) {
			return "smallint";
		} else if (max_length == 4) {
			return "int";
		} else {
			return "bigint";
		}

	case tds::TDS_TYPE_FLOATN:
		if (max_length == 4) {
			return "real";
		} else {
			return "float";
		}

	case tds::TDS_TYPE_DECIMAL:
	case tds::TDS_TYPE_NUMERIC:
		return "decimal(" + std::to_string(precision) + ", " + std::to_string(scale) + ")";

	case tds::TDS_TYPE_NVARCHAR:
		if (max_length == 0xFFFF) {
			return "nvarchar(max)";
		} else {
			// max_length is in bytes, nvarchar is 2 bytes per character
			return "nvarchar(" + std::to_string(max_length / 2) + ")";
		}

	case tds::TDS_TYPE_BIGVARCHAR: {
		// A UTF-8 target: max_length is BYTES and the payload is UTF-8, so the
		// number goes through unchanged rather than halved. The COLLATE clause
		// is what makes the server read the payload as UTF-8 — see the note on
		// BCPColumnMetadata::collation_name.
		string decl = max_length == 0xFFFF ? "varchar(max)" : "varchar(" + std::to_string(max_length) + ")";
		if (!collation_name.empty()) {
			decl += " COLLATE " + collation_name;
		}
		return decl;
	}

	case tds::TDS_TYPE_BIGVARBINARY:
		if (max_length == 0xFFFF) {
			return "varbinary(max)";
		} else {
			return "varbinary(" + std::to_string(max_length) + ")";
		}

	case tds::TDS_TYPE_UNIQUEIDENTIFIER:
		return "uniqueidentifier";

	case tds::TDS_TYPE_DATE:
		return "date";

	case tds::TDS_TYPE_TIME:
		return "time(" + std::to_string(scale) + ")";

	case tds::TDS_TYPE_DATETIME2:
		return "datetime2(" + std::to_string(scale) + ")";

	case tds::TDS_TYPE_DATETIMEOFFSET:
		return "datetimeoffset(" + std::to_string(scale) + ")";

	case tds::TDS_TYPE_XML:
		// SQL Server rejects XML type in INSERT BULK.
		// Send as nvarchar(max) — auto-converts to XML on the target column.
		// No length limitation: nvarchar(max) supports up to 2 GB, same as XML.
		return "nvarchar(max)";

	case tds::TDS_TYPE_SQL_VARIANT:
		return "sql_variant";

	default:
		// Fallback to DuckDB type-based declaration
		return TargetResolver::GetSQLServerTypeDeclaration(duckdb_type);
	}
}

uint8_t BCPColumnMetadata::GetLengthPrefixSize() const {
	if (IsSqlVariant()) {
		return 4;  // LONGLEN
	}
	if (IsVariableLengthUSHORT()) {
		return 2;  // USHORTLEN
	} else if (IsFixedLength()) {
		return 1;  // BYTELEN for nullable fixed types
	}
	return 0;
}

// The schema an unqualified COPY target lands in: the attached catalog's
// default (its `default_schema` option, issue #322), `dbo` when it has none or
// the catalog cannot be found -- the lookup that follows reports a missing
// catalog by name.
static string CatalogDefaultSchema(ClientContext &context, const string &catalog_name) {
	try {
		auto default_schema = Catalog::GetCatalog(context, Identifier(catalog_name)).GetDefaultSchema();
		if (default_schema && !default_schema->GetIdentifierName().empty()) {
			return default_schema->GetIdentifierName();
		}
	} catch (CatalogException &) {
	}
	return "dbo";
}

//===----------------------------------------------------------------------===//
// TargetResolver::ResolveURL
//===----------------------------------------------------------------------===//

BCPCopyTarget TargetResolver::ResolveURL(ClientContext &context, const string &url) {
	// URL formats supported:
	// - mssql://<catalog>/<table>           (schema defaults to 'dbo')
	// - mssql://<catalog>/<schema>/<table>  (explicit schema)
	// - mssql://<catalog>/#temp_table       (temp table, no schema)
	// - mssql://<catalog>//#temp_table      (temp table, empty schema - NEW)
	// - mssql://<catalog>//##global_temp    (global temp, empty schema - NEW)

	DebugLog(2, "ResolveURL: parsing '%s'", url.c_str());

	// Check prefix
	if (!StringUtil::StartsWith(url, "mssql://")) {
		throw InvalidInputException("MSSQL COPY: URL must start with 'mssql://', got: %s", url);
	}

	// Remove prefix
	string path = url.substr(8);  // Skip "mssql://"

	// Check for triple slash (invalid)
	if (path.find("///") != string::npos) {
		throw InvalidInputException(
			"MSSQL COPY: Invalid URL format - triple slash not allowed. Expected:\n"
			"  mssql://<catalog>/<table>\n"
			"  mssql://<catalog>/<schema>/<table>\n"
			"  mssql://<catalog>/#temp_table\n"
			"  mssql://<catalog>//#temp_table");
	}

	// Check for empty schema syntax: mssql://catalog//#table
	// This creates ["catalog", "", "#table"] when split
	bool has_empty_schema = path.find("//") != string::npos;

	// Split by '/'
	vector<string> parts = StringUtil::Split(path, '/');

	BCPCopyTarget target;

	if (parts.empty()) {
		throw InvalidInputException(
			"MSSQL COPY: URL must specify at least catalog and table: mssql://<catalog>/<table>");
	}

	// First part is always the catalog name
	target.catalog_name = parts[0];
	if (target.catalog_name.empty()) {
		throw InvalidInputException("MSSQL COPY: Catalog name cannot be empty in URL");
	}

	// Verify catalog exists and is an MSSQL catalog
	try {
		auto &catalog = Catalog::GetCatalog(context, Identifier(target.catalog_name));
		if (catalog.GetCatalogType() != "mssql") {
			throw InvalidInputException("MSSQL COPY: Catalog '%s' is not an MSSQL catalog (type: %s)",
										target.catalog_name, catalog.GetCatalogType());
		}
	} catch (CatalogException &e) {
		throw InvalidInputException("MSSQL COPY: Catalog '%s' not found. Use ATTACH to connect first.",
									target.catalog_name);
	}

	if (parts.size() == 2) {
		// mssql://<catalog>/<table> - the catalog's default schema
		target.schema_name = CatalogDefaultSchema(context, target.catalog_name);
		target.table_name = parts[1];
	} else if (parts.size() == 3) {
		// mssql://<catalog>/<schema>/<table> or mssql://<catalog>//<table> (empty schema)
		target.schema_name = parts[1];	// May be empty for temp tables
		target.table_name = parts[2];
	} else {
		throw InvalidInputException(
			"MSSQL COPY: Invalid URL format. Expected mssql://<catalog>/<table> or mssql://<catalog>/<schema>/<table>");
	}

	if (target.table_name.empty()) {
		throw InvalidInputException("MSSQL COPY: Table name cannot be empty in URL");
	}

	// Detect temp table from name
	target.DetectTempTable();

	// Validate empty schema: only allowed for temp tables
	if (target.schema_name.empty()) {
		if (!target.IsTempTable()) {
			throw InvalidInputException(
				"MSSQL COPY: Empty schema only valid for temp tables (table name must start with '#'). "
				"Got table name: '%s'",
				target.table_name);
		}
		DebugLog(2, "ResolveURL: empty schema accepted for temp table '%s'", target.table_name.c_str());
	}

	DebugLog(1, "ResolveURL: catalog='%s', schema='%s', table='%s', is_temp=%d, is_global_temp=%d",
			 target.catalog_name.c_str(), target.schema_name.c_str(), target.table_name.c_str(), target.is_temp_table,
			 target.is_global_temp);

	return target;
}

//===----------------------------------------------------------------------===//
// TargetResolver::ResolveCatalog
//===----------------------------------------------------------------------===//

BCPCopyTarget TargetResolver::ResolveCatalog(ClientContext &context, const string &catalog, const string &schema,
											 const string &table, bool allow_empty_schema) {
	BCPCopyTarget target;
	target.catalog_name = catalog;
	target.table_name = table;

	// Detect temp table first (needed for empty schema validation)
	target.DetectTempTable();

	// Handle schema: empty schema allowed only for temp tables
	if (schema.empty() && allow_empty_schema && target.IsTempTable()) {
		// Empty schema explicitly requested for temp table - keep it empty
		target.schema_name = "";
		DebugLog(2, "ResolveCatalog: empty schema accepted for temp table '%s'", table.c_str());
	} else if (schema.empty() && allow_empty_schema && !target.IsTempTable()) {
		// Empty schema for non-temp table is an error
		throw InvalidInputException(
			"MSSQL COPY: Empty schema only valid for temp tables (table name must start with '#'). "
			"Got table name: '%s'",
			table);
	} else if (schema.empty()) {
		// No schema given: the catalog's default schema (`dbo` unless ATTACH set one)
		target.schema_name = CatalogDefaultSchema(context, catalog);
	} else {
		target.schema_name = schema;
	}

	// Verify catalog exists and is an MSSQL catalog
	try {
		auto &cat = Catalog::GetCatalog(context, Identifier(target.catalog_name));
		if (cat.GetCatalogType() != "mssql") {
			throw InvalidInputException("MSSQL COPY: Catalog '%s' is not an MSSQL catalog (type: %s)",
										target.catalog_name, cat.GetCatalogType());
		}
	} catch (CatalogException &e) {
		throw InvalidInputException("MSSQL COPY: Catalog '%s' not found. Use ATTACH to connect first.",
									target.catalog_name);
	}

	DebugLog(1, "ResolveCatalog: catalog='%s', schema='%s', table='%s', is_temp=%d", target.catalog_name.c_str(),
			 target.schema_name.c_str(), target.table_name.c_str(), target.IsTempTable() ? 1 : 0);

	return target;
}

//===----------------------------------------------------------------------===//
// ResolveVarcharCollation
//===----------------------------------------------------------------------===//

//! Issue #225 / spec 060: a varchar column round-trips non-ASCII only if its
//! collation is a UTF-8 one. The rule lives on MSSQLCatalog so this path cannot
//! drift from CREATE TABLE and CTAS; all this does is answer whether any column
//! asked for a single-byte column without naming a collation itself. Resolved
//! once per COPY, not per column.
static string ResolveVarcharCollation(ClientContext &context, const BCPCopyTarget &target, const BCPCopyConfig &config,
									  const vector<LogicalType> &source_types) {
	// Two ways a single-byte column gets created here, and BOTH need a collation:
	// a column that asked for MSSQL_VARCHAR(n) without naming one, and the
	// session setting that turns EVERY unannotated VARCHAR into one. Missing the
	// second is how 'Привет' reached a CP1252 database as '??????' through COPY
	// while CTAS handled it correctly — issue #225's trap, one path at a time.
	bool wants_varchar = config.text_type_varchar;
	if (!wants_varchar) {
		for (const auto &type : source_types) {
			if (codec::NeedsVarcharCollation(type)) {
				wants_varchar = true;
				break;
			}
		}
	}
	if (!wants_varchar) {
		return string();
	}
	auto &catalog = Catalog::GetCatalog(context, Identifier(target.catalog_name)).Cast<MSSQLCatalog>();
	return catalog.ResolveVarcharCollation(context, true, target.IsTempTable());
}

//===----------------------------------------------------------------------===//
// TargetResolver::ValidateTarget
//===----------------------------------------------------------------------===//

// The shape a table we are about to CREATE will have. Spec 060 lets CTAS/COPY
// build a clustered columnstore or a clustered rowstore index instead of a heap,
// and TABLOCK's answer differs across all three — so the created shape has to be
// carried, not assumed to be a heap the way the issue-#45 policy did.
static MSSQLIndexKind ShapeOfCreatedTable(const MSSQLTableOptions &options) {
	switch (options.kind) {
	case MSSQLTableKind::COLUMNSTORE:
		return MSSQLIndexKind::CLUSTERED_COLUMNSTORE;
	case MSSQLTableKind::CLUSTERED:
		return MSSQLIndexKind::CLUSTERED;
	default:
		return MSSQLIndexKind::HEAP;
	}
}

// A catalog probe about the target, its name as an sp_executesql parameter
// rather than a literal in the text: one server plan serves every target, as
// the catalog's metadata queries do (#334). A #temp target is named through
// tempdb, where its catalog rows live; sp_executesql runs in the caller's
// session, so it sees the session's temp tables.
static tds::Request ObjectProbe(const string &statement, const BCPCopyTarget &target) {
	const string object_name =
		target.IsTempTable() ? "tempdb.." + target.GetBracketedTable() : target.GetFullyQualifiedName();
	return mssql::BuildExecuteSqlRequest(statement, "@o nvarchar(776)", {{"o", object_name}});
}

TableLoadShape TargetResolver::QueryTableShape(tds::TdsConnection &conn, const BCPCopyTarget &target) {
	// The same sys.indexes row ValidateTarget reads for COPY: index_id 0 is
	// the heap, index_id 1 the clustered index, rowstore (type 1) or
	// columnstore (type 5).
	//
	// The second column is what index_id <= 1 cannot answer: whether anything
	// sits ON TOP of the base structure. TABLOCK buys concurrent loaders only
	// on a heap with no indexes at all -- add a nonclustered index and the
	// bulk load takes an exclusive table lock, so two transactional writers
	// serialise and (their COMMIT deferred to Finalize) hang client-side.
	// Same round trip, one more scalar subquery.
	const string sys = target.IsTempTable() ? "tempdb.sys" : "sys";
	const tds::Request sql =
		ObjectProbe("SELECT ISNULL((SELECT TOP 1 i.type FROM " + sys +
						".indexes i "
						"WHERE i.object_id = OBJECT_ID(@o) AND i.index_id <= 1), 0) AS index_type, "
						"CASE WHEN EXISTS (SELECT 1 FROM " +
						sys +
						".indexes i "
						"WHERE i.object_id = OBJECT_ID(@o) AND i.index_id > 1) THEN 1 ELSE 0 END AS has_nonclustered",
					target);
	auto result = MSSQLSimpleQuery::Execute(conn, sql);
	if (!result.success) {
		throw IOException("could not read the shape of %s: %s", target.GetFullyQualifiedName(), result.error_message);
	}
	TableLoadShape shape;
	if (result.rows.empty() || result.rows[0].empty()) {
		return shape;
	}
	shape.kind = MSSQLIndexKindFromSysIndexesType(result.rows[0][0]);
	// A row that is short here means the query shape and the parser disagree;
	// the conservative answer is "there may be one", which costs a writer and
	// never a hang.
	shape.has_nonclustered = result.rows[0].size() < 2 || result.rows[0][1] != "0";
	return shape;
}

void TargetResolver::ValidateTarget(ClientContext &context, tds::TdsConnection &conn, BCPCopyTarget &target,
									BCPCopyConfig &config, const vector<LogicalType> &source_types,
									const vector<string> &source_names, vector<BCPColumnMetadata> *existing_columns) {
	if (existing_columns) {
		existing_columns->clear();	// filled only when an existing table is validated
	}
	DebugLog(2, "ValidateTarget: checking %s", target.GetFullyQualifiedName().c_str());

	// Build object check SQL.
	//
	// The third column is the target's physical shape, and it rides on the check
	// that already had to run — sys.indexes row index_id 0 (heap) or 1 (the
	// clustered index, rowstore or columnstore), which is what decides TABLOCK
	// under 'auto' (spec 057 step 1). No extra round trip, the same trick spec 049
	// used for the catalog's index_kind.
	// Temp tables are in tempdb, and so are their indexes.
	const tds::Request object_sql = ObjectProbe(
		"SELECT OBJECT_ID(@o) AS obj_id, "
		"OBJECTPROPERTY(OBJECT_ID(@o), 'IsView') AS is_view, "
		"(SELECT TOP 1 i.type FROM " +
			string(target.IsTempTable() ? "tempdb.sys" : "sys") +
			".indexes i "
			" WHERE i.object_id = OBJECT_ID(@o) AND i.index_id <= 1) AS index_type",
		target);

	DebugLog(3, "ValidateTarget SQL: %s", object_sql.sql.c_str());

	// Execute check
	auto result = MSSQLSimpleQuery::Execute(conn, object_sql);
	if (!result.success) {
		throw InvalidInputException("MSSQL COPY: Failed to check target object: %s", result.error_message);
	}

	bool table_exists = false;
	bool is_view = false;
	MSSQLIndexKind existing_shape = MSSQLIndexKind::HEAP;

	if (!result.rows.empty() && !result.rows[0].empty()) {
		// Check if OBJECT_ID returned non-NULL
		if (!result.rows[0][0].empty() && result.rows[0][0] != "NULL") {
			table_exists = true;
			// Check if it's a view
			if (result.rows[0].size() > 1 && result.rows[0][1] == "1") {
				is_view = true;
			}
			if (result.rows[0].size() > 2) {
				// A NULL / unparseable type maps to HEAP, which is the conservative
				// answer for the write path — see MSSQLIndexKindFromSysIndexesType.
				existing_shape = MSSQLIndexKindFromSysIndexesType(result.rows[0][2]);
			}
		}
	}

	DebugLog(2, "ValidateTarget: exists=%d, is_view=%d", table_exists, is_view);

	// Handle different scenarios
	DebugLog(1, "ValidateTarget: exists=%d, is_view=%d, config.overwrite=%d, config.create_table=%d", table_exists,
			 is_view, config.overwrite ? 1 : 0, config.create_table ? 1 : 0);

	// Track whether we're creating a new table for auto-TABLOCK (Issue #45)
	config.is_new_table = false;

	// Spec 060: refuse a string type this server cannot store before any DDL is
	// generated, then resolve the collation once per statement, not per column.
	{
		auto &target_catalog = Catalog::GetCatalog(context, Identifier(target.catalog_name)).Cast<MSSQLCatalog>();
		target_catalog.ValidateStringTargets(source_types);
		target_catalog.ValidateTableOptions(config.table_options);
	}
	config.varchar_collation = ResolveVarcharCollation(context, target, config, source_types);
	if (config.text_type_varchar || !config.varchar_collation.empty()) {
		config.wire_varchar_collation = Catalog::GetCatalog(context, Identifier(target.catalog_name))
											.Cast<MSSQLCatalog>()
											.WireVarcharCollation(config.varchar_collation);
	}

	if (table_exists) {
		if (is_view) {
			throw InvalidInputException("MSSQL COPY: Cannot COPY to a view. Target '%s' is a view.",
										target.GetFullyQualifiedName());
		}

		if (config.overwrite) {
			// Drop and recreate
			DebugLog(1, "ValidateTarget: REPLACE=true, dropping and recreating table");
			// The statement first: a column it refuses must not cost the table that is there.
			const string create_sql = CreateTableSql(target, source_types, source_names, config.varchar_collation,
													 config.table_options, config.text_type_varchar);
			DropTable(conn, target);
			CreateTable(conn, target, create_sql, config.table_options);
			// After drop+create, this is effectively a new table
			config.is_new_table = true;
			config.target_shape = ShapeOfCreatedTable(config.table_options);
		} else {
			// Table exists and we'll append - validate schema compatibility
			DebugLog(1, "ValidateTarget: table exists and OVERWRITE=false, validating schema compatibility");
			auto columns = ValidateExistingTableSchema(conn, target, config, source_types, source_names);
			if (existing_columns) {
				*existing_columns = std::move(columns);
			}

			// Spec 060 D7: empty it first if asked, keeping its definition. On THIS
			// connection, which is the one the load runs on: routing it elsewhere
			// would let an aborted COPY leave the table both empty and unloaded,
			// and inside a DuckDB transaction the load's own rows would not see
			// the truncate.
			if (config.truncate) {
				const string truncate_sql = "TRUNCATE TABLE " + target.GetFullyQualifiedName();
				DebugLog(1, "ValidateTarget: TRUNCATE=true, emptying %s", target.GetFullyQualifiedName().c_str());
				auto truncate_result = MSSQLSimpleQuery::ExecuteForCount(conn, truncate_sql);
				if (!truncate_result.success) {
					throw InvalidInputException(
						"MSSQL COPY: Failed to truncate '%s': %s. TRUNCATE needs ALTER on the table and is refused "
						"when a foreign key references it — use replace to recreate the table instead.",
						target.GetFullyQualifiedName(), truncate_result.error_message);
				}
			}

			// Appending to existing table, not a new table
			config.is_new_table = false;
			config.target_shape = existing_shape;
		}
	} else {
		// Table doesn't exist
		if (config.create_table) {
			DebugLog(1, "ValidateTarget: CREATE_TABLE=true, creating table");
			CreateTable(conn, target,
						CreateTableSql(target, source_types, source_names, config.varchar_collation,
									   config.table_options, config.text_type_varchar),
						config.table_options);
			// Newly created table
			config.is_new_table = true;
			config.target_shape = ShapeOfCreatedTable(config.table_options);
		} else {
			throw InvalidInputException(
				"MSSQL COPY: Target table '%s' does not exist. "
				"Use CREATE_TABLE=true option to create it automatically.",
				target.GetFullyQualifiedName());
		}
	}
}

//===----------------------------------------------------------------------===//
// TargetResolver::CreateTable
//===----------------------------------------------------------------------===//

string TargetResolver::CreateTableSql(const BCPCopyTarget &target, const vector<LogicalType> &source_types,
									  const vector<string> &source_names, const string &varchar_collation,
									  const MSSQLTableOptions &table_options, bool single_byte_text) {
	if (source_types.size() != source_names.size()) {
		throw InvalidInputException("MSSQL COPY: Column types and names count mismatch");
	}

	// Build CREATE TABLE statement
	string sql = "CREATE TABLE " + target.GetFullyQualifiedName() + " (\n";

	for (idx_t i = 0; i < source_types.size(); i++) {
		if (i > 0) {
			sql += ",\n";
		}
		sql += "  " + MSSQLDDLTranslator::QuoteName(source_names[i]) + " " +
			   GetSQLServerTypeDeclaration(source_types[i], varchar_collation, single_byte_text) + " NULL";
	}

	sql += "\n)";
	sql += table_options.CreateTableSuffix();
	return sql;
}

void TargetResolver::CreateTable(tds::TdsConnection &conn, const BCPCopyTarget &target, const string &create_sql,
								 const MSSQLTableOptions &table_options) {
	DebugLog(2, "CreateTable SQL: %s", create_sql.c_str());

	auto result = MSSQLSimpleQuery::ExecuteForCount(conn, create_sql);
	if (!result.success) {
		throw InvalidInputException("MSSQL COPY: Failed to create table '%s': %s", target.GetFullyQualifiedName(),
									result.error_message);
	}

	// Spec 060 D5: a clustered index of either kind is its own DDL statement. It
	// goes in BEFORE the load on purpose — a clustered columnstore built after
	// the rows are in place costs a full rebuild, and building it first is what
	// lets the load write compressed rowgroups directly.
	const string post_create = table_options.PostCreateStatement(target.schema_name, target.table_name);
	if (!post_create.empty()) {
		DebugLog(2, "CreateTable post-create SQL: %s", post_create.c_str());
		auto index_result = MSSQLSimpleQuery::ExecuteForCount(conn, post_create);
		if (!index_result.success) {
			throw InvalidInputException("MSSQL COPY: Failed to create index on '%s': %s",
										target.GetFullyQualifiedName(), index_result.error_message);
		}
	}

	DebugLog(1, "CreateTable: created %s", target.GetFullyQualifiedName().c_str());
}

//===----------------------------------------------------------------------===//
// TargetResolver::DropTable
//===----------------------------------------------------------------------===//

void TargetResolver::DropTable(tds::TdsConnection &conn, const BCPCopyTarget &target) {
	string sql = "DROP TABLE " + target.GetFullyQualifiedName();

	DebugLog(2, "DropTable SQL: %s", sql.c_str());

	auto result = MSSQLSimpleQuery::ExecuteForCount(conn, sql);
	if (!result.success) {
		throw InvalidInputException("MSSQL COPY: Failed to drop table '%s': %s", target.GetFullyQualifiedName(),
									result.error_message);
	}

	DebugLog(1, "DropTable: dropped %s", target.GetFullyQualifiedName().c_str());
}

//===----------------------------------------------------------------------===//
// IsTypeCompatible - Helper to check type compatibility
//===----------------------------------------------------------------------===//

//! A source type and the SQL Server types (lowercase, as sys.types names them) a COPY may write it into.
struct CompatibleTargets {
	LogicalTypeId source;
	vector<string> targets;
};

//! Every source type a COPY into an existing table takes, with its targets. A source type with no row
//! is REFUSED, not waved through: admitting the unknown was how INTERVAL reached an encoder that throws
//! an INTERNAL Error (issue #238), and how nested types were "allowed" with no evidence anyone had
//! tried. The refusal is at bind time with the pair named; the fix on the user's side is an explicit
//! cast. UHUGEINT is deliberately NOT here: advertising it would pass bind and then die in the decimal
//! encoder, whose widening has no UINT128 arm -- the user-side fix is a cast to HUGEINT or DECIMAL. A
//! VARIANT has no row either: it goes only into a sql_variant column (IsTypeCompatible).
static const vector<CompatibleTargets> &CompatibleTargetTable() {
	static const vector<string> integers = {"tinyint", "smallint", "int", "bigint"};
	static const vector<string> decimals = {"decimal", "numeric", "money", "smallmoney"};
	static const vector<string> floats = {"real", "float"};
	static const vector<string> binaries = {"varbinary", "binary", "image"};
	// Spec 093 T6: a GEOMETRY (or a BLOB of WKB, or of stored bytes under geometry_as 'native') into a spatial
	// column, as MS-SSCLRT built on the client.
	static const vector<string> spatial_or_binaries = {"varbinary", "binary", "image", "geometry", "geography"};
	static const vector<string> timestamps = {"datetime2", "datetime", "smalldatetime"};
	static const vector<CompatibleTargets> table = {
		{LogicalTypeId::BOOLEAN, {"bit"}},
		{LogicalTypeId::TINYINT, integers},
		{LogicalTypeId::UTINYINT, integers},
		{LogicalTypeId::SMALLINT, integers},
		{LogicalTypeId::INTEGER, integers},
		// Issue #153. Narrowing is allowed because the encoder performs it with a
		// range check and refuses the row that does not fit — the same answer SQL
		// Server gives, arrived at before the batch is sent rather than by
		// aborting it mid-stream. DuckDB defaults integer arithmetic to BIGINT, so
		// refusing this made appending to an `int` column need REPLACE=true and a
		// schema change the user did not want.
		{LogicalTypeId::BIGINT, integers},
		{LogicalTypeId::USMALLINT, {"smallint", "int", "bigint"}},
		{LogicalTypeId::UINTEGER, {"int", "bigint"}},
		// UBIGINT travels as DECIMAL(20,0) on the wire, so the decimal family
		// takes it natively — refusing `decimal` here made the column CTAS
		// itself creates from a UBIGINT source unappendable, and left D4's
		// UINT64 columnar arm dead code for existing targets (caught by the
		// spec 064 review's added test, not by the review itself). The integer
		// narrowing rows above still do not apply: the wire form is not an
		// integer. A value too big for the target's precision is refused per
		// value by the #177 mantissa guard, the same answer BIGINT narrowing
		// gives.
		{LogicalTypeId::UBIGINT, {"bigint", "decimal", "numeric", "money", "smallmoney"}},
		{LogicalTypeId::FLOAT, floats},
		{LogicalTypeId::DOUBLE, floats},
		{LogicalTypeId::DECIMAL, decimals},
		{LogicalTypeId::HUGEINT, decimals},
		// `json` belongs here for the same reason `xml` does: the server takes
		// a string for it and validates the content itself. Without it a COPY
		// into an existing table with a JSON column was refused at bind while
		// an INSERT into the same column worked, which is the kind of split
		// nobody can guess (issue #296 self-review).
		{LogicalTypeId::VARCHAR, {"varchar", "nvarchar", "char", "nchar", "text", "ntext", "xml", "json"}},
		{LogicalTypeId::BLOB, spatial_or_binaries},
		// A GEOMETRY vector's payload is standard WKB (verified byte-identical to
		// ST_AsWKB output), and it landed in varbinary through the VarString arm
		// long before this table refused the unknown. Refusing it here was a spec
		// 064 review-caught regression, not a cleanup.
		{LogicalTypeId::GEOMETRY, spatial_or_binaries},
		{LogicalTypeId::UUID, {"uniqueidentifier"}},
		// Spec 093 T3: a FLOAT[n] into a vector column; the dimensions are the encoder's to check (the
		// target's are not in its name). Only a FLOAT[n]: IsTypeCompatible asks the child type.
		{LogicalTypeId::ARRAY, {"vector"}},
		{LogicalTypeId::DATE, {"date", "datetime", "datetime2", "smalldatetime"}},
		{LogicalTypeId::TIME, {"time"}},
		{LogicalTypeId::TIMESTAMP, timestamps},
		{LogicalTypeId::TIMESTAMP_MS, timestamps},
		{LogicalTypeId::TIMESTAMP_NS, timestamps},
		{LogicalTypeId::TIMESTAMP_SEC, timestamps},
		{LogicalTypeId::TIMESTAMP_TZ, {"datetimeoffset"}},
	};
	return table;
}

//! The targets of a source type, or null for one a COPY does not take.
static const vector<string> *CompatibleTargetsOf(LogicalTypeId source) {
	for (auto &row : CompatibleTargetTable()) {
		if (row.source == source) {
			return &row.targets;
		}
	}
	return nullptr;
}

static bool IsTypeCompatible(const LogicalType &source_type, const string &target_type_name) {
	// Normalize target type name to lowercase for comparison
	const string target_lower = StringUtil::Lower(target_type_name);

	if (target_lower == "sql_variant") {
		// Spec 093 T2: the envelope's base type comes from a VARIANT value's tag (D3); another source
		// is a type mismatch here -- cast it to VARIANT in the COPY's query.
		return source_type.id() == LogicalTypeId::VARIANT;
	}
	// A DOUBLE[n] is a mismatch for a vector column: the cast to FLOAT[n] is the user's.
	if (source_type.id() == LogicalTypeId::ARRAY && ArrayType::GetChildType(source_type).id() != LogicalTypeId::FLOAT) {
		return false;
	}
	const auto *targets = CompatibleTargetsOf(source_type.id());
	return targets && std::find(targets->begin(), targets->end(), target_lower) != targets->end();
}

//! Spec 093 T6 (D6 § Write): the SRID a spatial column's values take from a source of `type` -- its CRS's, or
//! `fallback` for a type with none. A CRS that names no SRID is refused by name, before anything is sent.
static uint32_t SpatialSridOf(const LogicalType &type, uint32_t fallback, const string &column) {
	return mssql::codec::spatial::ColumnSridOf(type, fallback, column);
}

//===----------------------------------------------------------------------===//
// TargetResolver::ValidateExistingTableSchema
//===----------------------------------------------------------------------===//

vector<BCPColumnMetadata> TargetResolver::ValidateExistingTableSchema(tds::TdsConnection &conn,
																	  const BCPCopyTarget &target,
																	  BCPCopyConfig &config,
																	  const vector<LogicalType> &source_types,
																	  const vector<string> &source_names) {
	// The target's columns, read once: the load's COLMETADATA is built from this same read.
	auto columns = GetExistingTableColumnMetadata(conn, target);

	// Build a map of target column names to their type information (case-insensitive), by the names
	// DuckDB reads them under (issue #572: a case-sensitive table's `ID` beside `Id` is ID_1, which a
	// source column of that name loads).
	std::vector<std::string> server_names;
	for (const auto &column : columns) {
		server_names.push_back(column.name);
	}
	const auto duckdb_names = mssql::DuckDBColumnNames(server_names);
	std::unordered_map<string, std::pair<string, idx_t>> target_columns;  // name -> (type, index)
	for (idx_t i = 0; i < columns.size(); i++) {
		target_columns[StringUtil::Lower(duckdb_names[i])] = {columns[i].server_type_name, i};
	}

	// Validate each source column exists in target and has compatible type
	idx_t matched_columns = 0;
	for (idx_t i = 0; i < source_names.size(); i++) {
		string source_name_lower = StringUtil::Lower(source_names[i]);
		auto it = target_columns.find(source_name_lower);

		if (it == target_columns.end()) {
			// Source column not found in target - this is OK, we'll just ignore it
			DebugLog(2, "ValidateExistingTableSchema: source column '%s' not in target (will be ignored)",
					 source_names[i].c_str());
			continue;
		}

		matched_columns++;
		const string &target_type_name = it->second.first;

		// An incompatible pair is NOT a bind error: an entirely-NULL source is the
		// ordinary way to fill a column and bind cannot see the values. The pair
		// is admitted for the all-NULL case only; the encoder checks the mask per
		// chunk and raises the same type-mismatch error the moment a value shows
		// up.
		//
		// What this does NOT cover is a bare `NULL AS col`, which DuckDB types
		// SQLNULL and keeps that way to here — measured, against the earlier
		// claim that a constant NULL "cannot be told apart from real data here".
		// BCPCopyInitGlobal uses that to drop a column the bulk wire cannot carry
		// when, and only when, its source can hold no value at all.
		bool compatible = IsTypeCompatible(source_types[i], target_type_name);
		if (!compatible) {
			DebugLog(2, "ValidateExistingTableSchema: column '%s' pair (%s -> %s) admitted for all-NULL only",
					 source_names[i].c_str(), source_types[i].ToString().c_str(), target_type_name.c_str());
			config.null_only_columns.push_back(source_name_lower);
			continue;
		}

		DebugLog(3, "ValidateExistingTableSchema: column '%s' compatible (source: %s, target: %s)",
				 source_names[i].c_str(), source_types[i].ToString().c_str(), target_type_name.c_str());
	}

	// At least one source column must match a target column
	if (matched_columns == 0) {
		throw InvalidInputException(
			"MSSQL COPY: No matching columns between source and target table '%s'. "
			"Source columns: %s. Target table has %llu columns. "
			"Column matching is case-insensitive by name.",
			target.GetFullyQualifiedName(), StringUtil::Join(source_names, ", "), (unsigned long long)columns.size());
	}

	DebugLog(2,
			 "ValidateExistingTableSchema: validated %llu/%llu source columns match target (target has %llu columns)",
			 (unsigned long long)matched_columns, (unsigned long long)source_names.size(),
			 (unsigned long long)columns.size());
	return columns;
}

//===----------------------------------------------------------------------===//
// Helper: Map SQL Server type name to TDS type token
//===----------------------------------------------------------------------===//

static uint8_t SQLServerTypeToTDSToken(const string &type_name) {
	string type_lower = StringUtil::Lower(type_name);

	if (type_lower == "bit") {
		return tds::TDS_TYPE_BITN;
	} else if (type_lower == "tinyint") {
		return tds::TDS_TYPE_INTN;
	} else if (type_lower == "smallint") {
		return tds::TDS_TYPE_INTN;
	} else if (type_lower == "int") {
		return tds::TDS_TYPE_INTN;
	} else if (type_lower == "bigint") {
		return tds::TDS_TYPE_INTN;
	} else if (type_lower == "real") {
		return tds::TDS_TYPE_FLOATN;
	} else if (type_lower == "float") {
		return tds::TDS_TYPE_FLOATN;
	} else if (type_lower == "decimal" || type_lower == "numeric") {
		return tds::TDS_TYPE_DECIMAL;
	} else if (type_lower == "money" || type_lower == "smallmoney") {
		return tds::TDS_TYPE_DECIMAL;
	} else if (type_lower == "varchar" || type_lower == "char" || type_lower == "text") {
		return tds::TDS_TYPE_NVARCHAR;	// Use NVARCHAR for all char types in BCP
	} else if (type_lower == "nvarchar" || type_lower == "nchar" || type_lower == "ntext") {
		return tds::TDS_TYPE_NVARCHAR;
	} else if (type_lower == "varbinary" || type_lower == "binary" || type_lower == "image") {
		return tds::TDS_TYPE_BIGVARBINARY;
	} else if (type_lower == "uniqueidentifier") {
		return tds::TDS_TYPE_UNIQUEIDENTIFIER;
	} else if (type_lower == "date") {
		return tds::TDS_TYPE_DATE;
	} else if (type_lower == "time") {
		return tds::TDS_TYPE_TIME;
	} else if (type_lower == "datetime" || type_lower == "datetime2" || type_lower == "smalldatetime") {
		return tds::TDS_TYPE_DATETIME2;
	} else if (type_lower == "datetimeoffset") {
		return tds::TDS_TYPE_DATETIMEOFFSET;
	} else if (type_lower == "xml") {
		return tds::TDS_TYPE_XML;
	}

	// Default to NVARCHAR for unknown types
	return tds::TDS_TYPE_NVARCHAR;
}

//===----------------------------------------------------------------------===//
// Helper: Get max_length for SQL Server type
//===----------------------------------------------------------------------===//

static uint16_t SQLServerTypeMaxLength(const string &type_name, int16_t max_length, uint8_t precision, uint8_t scale) {
	string type_lower = StringUtil::Lower(type_name);

	if (type_lower == "bit") {
		return 1;
	} else if (type_lower == "tinyint") {
		return 1;
	} else if (type_lower == "smallint") {
		return 2;
	} else if (type_lower == "int") {
		return 4;
	} else if (type_lower == "bigint") {
		return 8;
	} else if (type_lower == "real") {
		return 4;
	} else if (type_lower == "float") {
		return 8;
	} else if (type_lower == "decimal" || type_lower == "numeric" || type_lower == "money" ||
			   type_lower == "smallmoney") {
		// MONEY and SMALLMONEY are here on purpose. They go on the wire as
		// DECIMALN — SQLServerTypeToTdsType declares TDS_TYPE_DECIMAL for them,
		// and the encoder writes a decimal, because DuckDB has no MONEY type and
		// the Money codec family is decode-only. So what is SENT is a decimal of
		// this precision (9 bytes for money's 19, 9 for smallmoney's 10).
		//
		// This used to answer 8 and 4 — the MONEY and SMALLMONEY wire sizes, for
		// a wire form nothing writes. The row path never noticed, because it
		// appends and whatever it writes IS the layout; the columnar scatter
		// reserves from this number first, so the width check refused the column
		// and ONE money column dropped the WHOLE chunk back to row-major.
		// Measured on a 44-column table: 394 ms against 190 ms for the same
		// table without the two money columns.
		if (precision <= 9) {
			return 5;
		} else if (precision <= 19) {
			return 9;
		} else if (precision <= 28) {
			return 13;
		} else {
			return 17;
		}
	} else if (type_lower == "varchar" || type_lower == "char") {
		// For (max), max_length is -1 in sys.columns
		if (max_length == -1) {
			return 0xFFFF;	// MAX indicator
		}
		// varchar/char data is transmitted as NVARCHAR over the BCP wire, so the
		// declared length must be UTF-16 bytes: sys.columns reports single-byte
		// characters, hence 2x. varchar(n) with n > 4000 exceeds the 8000-byte
		// inline NVARCHAR limit and must be sent as nvarchar(max) (PLP).
		if (max_length > 4000) {
			return 0xFFFF;	// MAX indicator (PLP)
		}
		return static_cast<uint16_t>(max_length * 2);
	} else if (type_lower == "nvarchar" || type_lower == "nchar") {
		// For (max), max_length is -1 in sys.columns
		if (max_length == -1) {
			return 0xFFFF;	// MAX indicator
		}
		// For nvarchar/nchar, sys.columns max_length is already in bytes (2 bytes per char)
		return static_cast<uint16_t>(max_length);
	} else if (type_lower == "text" || type_lower == "ntext") {
		return 0xFFFF;	// MAX indicator
	} else if (type_lower == "varbinary" || type_lower == "binary") {
		if (max_length == -1) {
			return 0xFFFF;	// MAX indicator
		}
		return static_cast<uint16_t>(max_length);
	} else if (type_lower == "image") {
		return 0xFFFF;
	} else if (type_lower == "uniqueidentifier") {
		return 16;
	} else if (type_lower == "date") {
		return 3;
	} else if (type_lower == "datetime2" || type_lower == "time" || type_lower == "datetimeoffset") {
		// sys.columns already reports exactly what we send for these — 6/7/8 for
		// datetime2(0/3/7), 3/4/5 for time, +2 for datetimeoffset — so take it
		// instead of overriding it with a constant.
		//
		// It used to return 8 / 5 / 10 unconditionally, and nothing on the wire
		// depended on that: COLMETADATA for DATETIME2N / TIMEN / DATETIMEOFFSETN
		// carries the SCALE and no length at all (bcp_writer.cpp), and the row
		// path appends, so whatever it writes is the layout either way.
		//
		// The columnar scatter is what made it matter: it reserves 1 + max_length
		// per value BEFORE writing, so a claim of 8 for a datetime2(0) that emits
		// 6 leaves every later column in the row two bytes past where the server
		// reads. The width check added with the temporal kernel caught that and
		// pushed those columns back to the row path — correct, but it meant only
		// datetime2(7) (5 + 3 = 8, the single scale where the old constant
		// happened to be right) ever reached the kernel.
		return static_cast<uint16_t>(max_length);
	} else if (type_lower == "datetime" || type_lower == "smalldatetime") {
		// These two genuinely differ from what is sent: sys.columns reports their
		// STORAGE size (8 and 4) while they go out in datetime2 form, i.e.
		// GetTimeByteSize(scale) plus the 3-byte date — 7 and 6. Report what is
		// sent, which is what the scatter reserves.
		return static_cast<uint16_t>(tds::encoding::BCPRowEncoder::GetTimeByteSize(scale) + 3);
	} else if (type_lower == "xml") {
		return 0xFFFF;	// PLP indicator
	}

	// Default
	return 0xFFFF;
}

//===----------------------------------------------------------------------===//
// BCPColumnMetadata::FromServerColumn

namespace {

//! Can the bulk-load wire carry a column of this SQL Server type?
//!
//! Two families cannot. The **spatial CLR UDTs** are readable — the scan
//! decodes their stored bytes into WKB on the client (spec 093 T5), which is why
//! `IsKnownSQLServerType` admits them — but a DuckDB GEOMETRY holds WKB, not
//! SQL Server's own Spatial Type Binary Format the column takes, so a bulk load
//! cannot send them (spec 093 T6). And the types the bulk wire cannot carry for
//! reasons of their own (`sql_variant`, `hierarchyid`, any other CLR UDT -- the
//! first two are read, by the VARIANT and hierarchyid kernels) are exactly the
//! ones `IsKnownSQLServerType` already rejects.
//!
//! Two of those the join DID return before #353, so it is worth saying what
//! they used to do rather than leaving a silent behaviour change. Both were
//! declared nvarchar by the VARCHAR fallback, and both FAILED — measured
//! against the server by exempting them here and running the load:
//!
//!   - `sql_variant`  -> `Operand type clash: nvarchar(max) is incompatible
//!                        with sql_variant`. It does NOT convert implicitly.
//!   - `rowversion` / `timestamp`
//!                     -> error 273, `Cannot insert an explicit value into a
//!                        timestamp column` — the column is unwritable by
//!                        definition.
//!
//! So refusing them here loses nothing that worked: it moves a server error
//! mid-stream to a named refusal at init. A source that omits such a column,
//! or feeds it an all-NULL one, still loads — the caller drops it from the
//! load and the server fills it (see BCPCopyInitGlobal).
//!
//! The spatial half is the shared predicate (#352); the rowversion half is
//! spelled out and NOT derived from IsKnownSQLServerType, because #296 taught
//! that predicate `timestamp` and `rowversion` so those columns became
//! READABLE — deriving from it would silently admit them to the bulk wire and
//! put error 273 back mid-stream. Readable and writable are different questions
//! for these types.
bool BulkWireCanCarry(const string &type_name) {
	if (MSSQLColumnInfo::IsSpatialType(type_name)) {
		return true;  // spec 093 T6: MS-SSCLRT built on the client, varbinary(max) under a declared geometry
	}
	const string lower = StringUtil::Lower(type_name);
	if (lower == "timestamp" || lower == "rowversion") {
		return false;
	}
	if (lower == "vector") {
		return true;  // spec 093 T3: varbinary under a declared vector(n), measured V6
	}
	if (lower == "sql_variant") {
		return true;  // spec 093 T2: SSVARIANT envelopes (S2), FromServerColumn's 0x62
	}
	return MSSQLColumnInfo::IsKnownSQLServerType(type_name);
}

}  // namespace

//===----------------------------------------------------------------------===//

BCPColumnMetadata BCPColumnMetadata::FromServerColumn(const string &name, const string &type_name, int16_t max_length,
													  uint8_t precision, uint8_t scale, bool nullable,
													  const string &collation_name) {
	BCPColumnMetadata col;
	col.name = name;
	col.precision = precision;
	col.scale = scale;
	col.nullable = nullable;

	// Map SQL Server type to TDS type token
	col.tds_type_token = SQLServerTypeToTDSToken(type_name);
	col.max_length = SQLServerTypeMaxLength(type_name, max_length, col.precision, col.scale);

	// Spec 060 / issue #225 (write side): a char column under a UTF-8
	// collation takes the bytes we already hold. Declaring BIGVARCHAR with a
	// UTF-8 collation sends them as they are, instead of transcoding to
	// UTF-16 here for the server to transcode back. max_length goes through
	// unhalved because both sides now count bytes.
	if (IsUtf8CharColumn(type_name, collation_name)) {
		col.tds_type_token = tds::TDS_TYPE_BIGVARCHAR;
		col.max_length = max_length < 0 ? 0xFFFF : static_cast<uint16_t>(max_length);
		col.collation = UTF8_WIRE_COLLATION;
		col.collation_name = collation_name;
	}

	// Set a reasonable DuckDB type for encoding purposes
	// This is used by BCPRowEncoder to know how to encode the data
	string type_lower = StringUtil::Lower(type_name);
	if (type_lower == "bit") {
		col.duckdb_type = LogicalType::BOOLEAN;
	} else if (type_lower == "tinyint") {
		// UTINYINT, not TINYINT: SQL Server's tinyint is UNSIGNED 0..255, and
		// this is the type the CATALOG reports for such a column too. The two
		// names mean different wire forms here — UTINYINT is the server's one
		// unsigned byte, TINYINT is a signed DuckDB source that travels as a
		// smallint — so a column that is genuinely the former must say so.
		col.duckdb_type = LogicalType::UTINYINT;
	} else if (type_lower == "smallint") {
		col.duckdb_type = LogicalType::SMALLINT;
	} else if (type_lower == "int") {
		col.duckdb_type = LogicalType::INTEGER;
	} else if (type_lower == "bigint") {
		col.duckdb_type = LogicalType::BIGINT;
	} else if (type_lower == "real") {
		col.duckdb_type = LogicalType::FLOAT;
	} else if (type_lower == "float") {
		col.duckdb_type = LogicalType::DOUBLE;
	} else if (type_lower == "decimal" || type_lower == "numeric") {
		MSSQLColumnInfo::RequireDecimalShape(type_name, col.precision, col.scale, name);
		col.duckdb_type = LogicalType::DECIMAL(col.precision, col.scale);
	} else if (type_lower == "money") {
		col.duckdb_type = LogicalType::DECIMAL(19, 4);
	} else if (type_lower == "smallmoney") {
		col.duckdb_type = LogicalType::DECIMAL(10, 4);
	} else if (type_lower == "uniqueidentifier") {
		col.duckdb_type = LogicalType::UUID;
	} else if (type_lower == "date") {
		col.duckdb_type = LogicalType::DATE;
	} else if (type_lower == "time") {
		col.duckdb_type = LogicalType::TIME;
	} else if (type_lower == "datetime" || type_lower == "datetime2" || type_lower == "smalldatetime") {
		col.duckdb_type = LogicalType::TIMESTAMP;
	} else if (type_lower == "datetimeoffset") {
		col.duckdb_type = LogicalType::TIMESTAMP_TZ;
	} else if (type_lower == "varbinary" || type_lower == "binary" || type_lower == "image") {
		col.duckdb_type = LogicalType::BLOB;
	} else if (type_lower == "vector") {
		// Spec 093 T3: sys.columns' scale is the element type and max_length 8 + n x element size (V5).
		col.vector_element_type = scale == 1 ? 1 : 0;
		col.vector_dims = static_cast<uint16_t>(max_length > 8 ? (max_length - 8) / (scale == 1 ? 2 : 4) : 1);
		col.tds_type_token = tds::TDS_TYPE_BIGVARBINARY;
		col.max_length = static_cast<uint16_t>(max_length);
		col.scale = 0;
		col.duckdb_type = mssql::codec::sql_vector::FloatArrayType(col.vector_dims);
	} else if (type_lower == "geometry" || type_lower == "geography") {
		// Spec 093 T6 (DQ-51): the value's MS-SSCLRT bytes, built on the client, as varbinary(max) under the
		// declared type (G4: INSERT BULK takes them, checking their structure). SRID: geometry 0, geography
		// 4326, until the caller sets the source's (D6 § Write).
		const bool geography = type_lower == "geography";
		col.spatial = geography ? BCPColumnMetadata::SpatialKind::Geography : BCPColumnMetadata::SpatialKind::Geometry;
		col.srid = geography ? 4326 : 0;
		// varbinary(max) in COLMETADATA, the one form the server takes for a UDT column: it refuses a client's
		// UDT (0xF0) there in each of UDT_INFO's forms tried (the server's own, without the assembly name, the
		// RPC form, the assembly name alone; with and without the database's name) and a varbinary(8000), all
		// with "Invalid column type from bcp client" (measured 2026-11-30, G4). SqlBulkCopy sends a UDT column
		// as varbinary too.
		col.tds_type_token = tds::TDS_TYPE_BIGVARBINARY;
		col.max_length = 0xFFFF;  // and max: varbinary(8000) is refused alike for a UDT column
		col.precision = 0;
		col.scale = 0;
		col.duckdb_type = geography ? LogicalType::GEOMETRY("OGC:CRS84") : LogicalType::GEOMETRY();
	} else if (type_lower == "sql_variant") {
		// Spec 093 T2 (D3): a VARIANT, written as SSVARIANT envelopes (S2: INSERT BULK takes them). A
		// string base value carries `collation_name`'s collation -- the callers give the database's
		// default, which is what the statement path's CAST gives one --, or Latin1_General_100_BIN2_UTF8
		// when the build's table lacks it (StringCollationBytes).
		col.tds_type_token = tds::TDS_TYPE_SQL_VARIANT;
		col.max_length = static_cast<uint16_t>(mssql::codec::variant::SQL_VARIANT_MAX_LENGTH);
		col.duckdb_type = LogicalType::VARIANT();
		col.collation = mssql::codec::variant::StringCollationBytes(collation_name);
	} else {
		// Default to VARCHAR for text types
		col.duckdb_type = LogicalType::VARCHAR;
	}

	// Types the bulk wire cannot carry. The branch above has just given them the
	// VARCHAR fallback, which would declare a geometry column as nvarchar and
	// send WKB as text; the flag is what stops that being used silently. They
	// only became reachable here with issue #353 — the metadata query used to
	// drop every CLR UDT before this function ever saw it.
	col.server_type_name = type_name;
	col.bulk_unsupported = !BulkWireCanCarry(type_name);

	DebugLog(3, "FromServerColumn: column '%s' type=%s tds=0x%02X max_len=%d prec=%d scale=%d bulk_unsupported=%d",
			 col.name.c_str(), type_name.c_str(), col.tds_type_token, col.max_length, col.precision, col.scale,
			 col.bulk_unsupported ? 1 : 0);
	return col;
}

//===----------------------------------------------------------------------===//
// TargetResolver::GetExistingTableColumnMetadata
//===----------------------------------------------------------------------===//

vector<BCPColumnMetadata> TargetResolver::GetExistingTableColumnMetadata(tds::TdsConnection &conn,
																		 const BCPCopyTarget &target) {
	// Query the target table's column information
	const tds::Request column_sql = ObjectProbe(
		// A vector column is named `vector` (user_type_id 255: TYPE_NAME of its system type says varbinary,
		// spec 093 V5), its element type in scale.
		"SELECT c.name AS column_name, CASE WHEN c.user_type_id = 255 THEN N'vector' ELSE "
		"ISNULL(TYPE_NAME(c.system_type_id), TYPE_NAME(c.user_type_id)) END AS "
		"type_name, c.max_length, c.precision, c.scale, c.is_nullable, "
		// A sql_variant has no collation of its own: its string values are written under the database's
		// default, as the statement path's CAST writes them (spec 093 T2).
		"ISNULL(c.collation_name, CASE WHEN c.system_type_id = 98 THEN CONVERT(sysname, "
		"DATABASEPROPERTYEX(DB_NAME(), 'Collation')) ELSE '' END) AS collation_name "
		"FROM " +
			string(target.IsTempTable() ? "tempdb.sys" : "sys") +
			".columns c "
			"WHERE c.object_id = OBJECT_ID(@o) "
			"ORDER BY c.column_id",
		target);

	DebugLog(3, "GetExistingTableColumnMetadata SQL: %s", column_sql.sql.c_str());

	auto result = MSSQLSimpleQuery::Execute(conn, column_sql);
	if (!result.success) {
		throw InvalidInputException("MSSQL COPY: Failed to query table schema: %s", result.error_message);
	}

	vector<BCPColumnMetadata> columns;
	columns.reserve(result.rows.size());

	for (idx_t i = 0; i < result.rows.size(); i++) {
		const auto &row = result.rows[i];
		if (row.size() < 6) {
			continue;
		}
		int16_t max_length = 0;
		int32_t precision = 0;
		int32_t scale = 0;
		try {
			max_length = static_cast<int16_t>(std::stoi(row[2]));
			precision = std::stoi(row[3]);
			scale = std::stoi(row[4]);
		} catch (...) {
			throw InvalidInputException("MSSQL COPY: malformed column metadata for '%s'", row[0]);
		}
		MSSQLColumnInfo::RequireDecimalShape(row[1], precision, scale, row[0], target.table_name);
		const bool nullable = (row[5] == "1" || row[5] == "true");
		const string &collation_name = row.size() > 6 ? row[6] : string();
		columns.push_back(BCPColumnMetadata::FromServerColumn(row[0], row[1], max_length,
															  static_cast<uint8_t>(precision),
															  static_cast<uint8_t>(scale), nullable, collation_name));
	}

	DebugLog(2, "GetExistingTableColumnMetadata: retrieved %llu columns from target table",
			 (unsigned long long)columns.size());

	return columns;
}

//===----------------------------------------------------------------------===//
// TargetResolver::BuildColumnMapping
//===----------------------------------------------------------------------===//

vector<int32_t> TargetResolver::BuildColumnMapping(const vector<string> &source_names,
												   const vector<BCPColumnMetadata> &target_columns) {
	vector<int32_t> mapping;
	mapping.reserve(target_columns.size());

	// Build a case-insensitive map of source column names to indices
	std::unordered_map<string, int32_t> source_name_to_idx;
	for (idx_t i = 0; i < source_names.size(); i++) {
		source_name_to_idx[StringUtil::Lower(source_names[i])] = static_cast<int32_t>(i);
	}

	// For each target column, find the matching source column by name -- the target's DuckDB name
	// (issue #572), the one a source names it by.
	std::vector<std::string> server_names;
	for (const auto &column : target_columns) {
		server_names.push_back(column.name);
	}
	const auto duckdb_names = mssql::DuckDBColumnNames(server_names);
	for (idx_t target_idx = 0; target_idx < target_columns.size(); target_idx++) {
		string target_name_lower = StringUtil::Lower(duckdb_names[target_idx]);
		auto it = source_name_to_idx.find(target_name_lower);
		if (it != source_name_to_idx.end()) {
			mapping.push_back(it->second);
			DebugLog(3, "BuildColumnMapping: target[%llu]='%s' -> source[%d]", (unsigned long long)target_idx,
					 target_columns[target_idx].name.c_str(), it->second);
		} else {
			mapping.push_back(-1);	// No source column for this target
			DebugLog(3, "BuildColumnMapping: target[%llu]='%s' -> NULL (no source)", (unsigned long long)target_idx,
					 target_columns[target_idx].name.c_str());
		}
	}

	DebugLog(2, "BuildColumnMapping: mapped %llu source columns to %llu target columns",
			 (unsigned long long)source_names.size(), (unsigned long long)target_columns.size());

	return mapping;
}

//===----------------------------------------------------------------------===//
// TargetResolver::GenerateColumnMetadata
//===----------------------------------------------------------------------===//

vector<BCPColumnMetadata> TargetResolver::GenerateColumnMetadata(const vector<LogicalType> &source_types,
																 const vector<string> &source_names,
																 const string &varchar_collation, bool single_byte_text,
																 const string &database_collation) {
	vector<BCPColumnMetadata> columns;
	columns.reserve(source_types.size());

	for (idx_t i = 0; i < source_types.size(); i++) {
		BCPColumnMetadata col;
		col.name = source_names[i];
		col.duckdb_type = source_types[i];
		if (source_types[i].id() == LogicalTypeId::VARIANT) {
			// A sql_variant's string values under the database's default (spec 093 T2), as the statement
			// path's CAST and an existing column's load write them.
			col.collation = mssql::codec::variant::StringCollationBytes(database_collation);
		}
		col.nullable = true;  // All columns nullable by default for COPY

		// Spec 093 T6: a GEOMETRY creates geometry (DQ-45, any CRS: a geography table is the user's to create),
		// its values the write kernel's MS-SSCLRT in the SRID of the CRS.
		if (source_types[i].id() == LogicalTypeId::GEOMETRY) {
			col.spatial = BCPColumnMetadata::SpatialKind::Geometry;
			col.srid = SpatialSridOf(source_types[i], 0, source_names[i]);
			col.tds_type_token = tds::TDS_TYPE_BIGVARBINARY;
			col.max_length = 0xFFFF;
			col.server_type_name = "geometry";
			columns.push_back(std::move(col));
			continue;
		}

		// Spec 093 T3: a FLOAT[n] creates vector(n) (FormatDdlTypeName), loaded as its bytes.
		if (mssql::codec::sql_vector::IsVectorType(source_types[i])) {
			mssql::codec::sql_vector::FormatDdlTypeName(source_types[i]);  // n within 1..1998
			col.vector_dims = static_cast<uint16_t>(ArrayType::GetSize(source_types[i]));
			col.tds_type_token = tds::TDS_TYPE_BIGVARBINARY;
			col.max_length = static_cast<uint16_t>(tds::VECTOR_HEADER_BYTES + 4 * col.vector_dims);
			columns.push_back(std::move(col));
			continue;
		}

		// Map DuckDB type to TDS type
		col.tds_type_token = GetTDSTypeToken(source_types[i]);
		col.max_length = GetTDSMaxLength(source_types[i]);

		// Spec 060 / issue #225 (write side): the same UTF-8 retarget the
		// existing-table path does, for the paths that build metadata from
		// DuckDB types instead — CTAS always, and COPY when it replaces the
		// table. Without this CTAS declared nvarchar(50) on the wire for a
		// column it had just created as varchar(50), so every value was
		// transcoded to UTF-16 for the server to transcode back — the whole of
		// the string path on Fabric, where nvarchar does not exist.
		{
			codec::TargetStringType spec;
			const bool annotated_varchar = codec::TryGetTargetStringType(source_types[i], spec) && !spec.unicode;
			const bool plain_varchar_target = single_byte_text && source_types[i].id() == LogicalTypeId::VARCHAR;
			if (annotated_varchar || plain_varchar_target) {
				// Empty means we cannot name a UTF-8 collation for this target, so
				// the column stays on the transcoding path — which is the right
				// answer for a code-page target, where sending UTF-8 bytes would
				// be read in that code page and mangled. So does a code-page
				// collation by name: MSSQL_VARCHAR(n, 'Cyrillic_General_CI_AS'), what a
				// CTAS from a code-page column inherits. Measured: the server stores
				// the bytes of a BIGVARCHAR declared UTF-8 as they are, and ж came back
				// as Р¶ under the column's own page.
				const string &collation = spec.collation.empty() ? varchar_collation : spec.collation;
				if (MSSQLColumnInfo::IsUTF8Collation(collation)) {
					col.tds_type_token = tds::TDS_TYPE_BIGVARCHAR;
					// Both sides count bytes now, so the length is not doubled the
					// way an nvarchar declaration doubles it. An unannotated column
					// stated no length and is varchar(max) — the PLP sentinel.
					// An ANNOTATED max column (issue #321) reaches here with
					// length 0, which is not > MAX_INLINE_VARCHAR_BYTES and
					// would otherwise be declared as varchar(0) on the wire.
					// Only the unannotated case was max before, so the
					// IsMaxLength arm is the new one.
					const bool is_max =
						!annotated_varchar || codec::IsMaxLength(spec.length) || spec.length > MAX_INLINE_VARCHAR_BYTES;
					col.max_length = is_max ? 0xFFFF : static_cast<uint16_t>(spec.length);
					col.collation = UTF8_WIRE_COLLATION;
					col.collation_name = collation;
				}
			}
		}

		// Handle precision/scale for decimal types
		if (source_types[i].id() == LogicalTypeId::DECIMAL) {
			uint8_t width, scale;
			source_types[i].GetDecimalProperties(width, scale);
			col.precision = width;
			col.scale = scale;
			// Calculate max_length based on precision
			if (width <= 9) {
				col.max_length = 5;
			} else if (width <= 19) {
				col.max_length = 9;
			} else if (width <= 28) {
				col.max_length = 13;
			} else {
				col.max_length = 17;
			}
		}

		// Handle UBIGINT as DECIMAL(20,0)
		if (source_types[i].id() == LogicalTypeId::UBIGINT) {
			col.precision = 20;
			col.scale = 0;
			// 13, not 9: GetDecimalByteSize(20) is 13 (sign + 12 magnitude
			// bytes), and EncodeDecimal has always WRITTEN 13 for precision 20 —
			// the 9 here disagreed with every byte on the wire, which is what
			// kept the resolver's width check from ever matching (spec 064 D4).
			col.max_length = 13;
		}

		// Handle HUGEINT as DECIMAL(38,0) — #177 (SUM() aggregates return HUGEINT).
		// COLMETADATA precision must match the codec's EncodeDecimal byte size.
		if (source_types[i].id() == LogicalTypeId::HUGEINT) {
			col.precision = 38;
			col.scale = 0;
			col.max_length = 17;  // DECIMAL(38,0) needs 17 bytes
		}

		// Handle scale for time types. Scale MUST match the source's native
		// precision so the BCP wire COLMETADATA agrees with how the codec
		// encodes the value (see codec::datetime::ComputeDatetime2Components +
		// EncodeDatetime2Raw). Mismatch silently truncates on the server (e.g.
		// declaring scale=0 for a TIMESTAMP_MS value drops every millisecond).
		switch (source_types[i].id()) {
		case LogicalTypeId::TIME:
			col.scale = 6;		 // µs (DuckDB native)
			col.max_length = 5;	 // time(6) alone — no date part, unlike DATETIME2
			break;
		case LogicalTypeId::TIMESTAMP:
			col.scale = 6;		 // µs (DuckDB native)
			col.max_length = 8;	 // 5 bytes time(6) + 3 bytes date
			break;
		case LogicalTypeId::TIMESTAMP_MS:
			col.scale = 3;		 // ms
			col.max_length = 7;	 // 4 bytes time(3) + 3 bytes date
			break;
		case LogicalTypeId::TIMESTAMP_NS:
			col.scale = 7;		 // 100 ns (DATETIME2 max precision)
			col.max_length = 8;	 // 5 bytes time(7) + 3 bytes date
			break;
		case LogicalTypeId::TIMESTAMP_SEC:
			col.scale = 0;		 // s
			col.max_length = 6;	 // 3 bytes time(0) + 3 bytes date
			break;
		case LogicalTypeId::TIMESTAMP_TZ:
			col.scale = 7;		  // 100 ns — matches DATETIMEOFFSET(7) DDL emitted by codec
			col.max_length = 10;  // 5 bytes time(7) + 3 bytes date + 2 bytes offset
			break;
		default:
			break;
		}

		columns.push_back(std::move(col));
	}

	DebugLog(2, "GenerateColumnMetadata: generated %llu columns", (unsigned long long)columns.size());

	return columns;
}

//===----------------------------------------------------------------------===//
// TargetResolver::GetSQLServerTypeDeclaration
//===----------------------------------------------------------------------===//

string TargetResolver::GetSQLServerTypeDeclaration(const LogicalType &duckdb_type, const string &varchar_collation,
												   bool single_byte_text) {
	// Spec 060: an MSSQL_VARCHAR / MSSQL_NVARCHAR annotation states the target
	// column's type, whether it came from an explicit cast or was carried here by
	// the catalog from an attached source. The bound type is a plain DuckDB type
	// with the size in extension info, so nothing downstream of here changes —
	// only the DDL text.
	codec::TargetStringType target_string;
	if (codec::TryGetTargetStringType(duckdb_type, target_string)) {
		return codec::FormatTargetStringDdl(target_string, varchar_collation);
	}

	switch (duckdb_type.id()) {
	case LogicalTypeId::GEOMETRY:
		return "geometry";	// spec 093 T6 (DQ-45): any CRS, the SRID in each value
	case LogicalTypeId::ARRAY:
		return codec::sql_vector::FormatDdlTypeName(duckdb_type);  // spec 093 T3: FLOAT[n] -> vector(n)
	case LogicalTypeId::VARIANT:
		return "sql_variant";  // spec 093 T2 (D3)

	case LogicalTypeId::BOOLEAN:
		return "bit";

	case LogicalTypeId::UTINYINT:
		return "tinyint";  // UTINYINT (0-255) fits tinyint exactly

	case LogicalTypeId::TINYINT:
		// Signed TINYINT (-128..127) does NOT fit: SQL Server's tinyint is
		// UNSIGNED 0..255. Creating one and copying the byte stored -1 as 255.
		// Same widening rule USMALLINT and UINTEGER already follow below.
		return "smallint";

	case LogicalTypeId::SMALLINT:
		return "smallint";

	case LogicalTypeId::USMALLINT:
		return "int";  // USMALLINT (0-65535) needs int (4 bytes)

	case LogicalTypeId::INTEGER:
		return "int";

	case LogicalTypeId::UINTEGER:
		return "bigint";  // UINTEGER (0-4B) needs bigint (8 bytes)

	case LogicalTypeId::BIGINT:
		return "bigint";

	case LogicalTypeId::UBIGINT:
		return "decimal(20,0)";	 // UBIGINT (0-18e18) needs DECIMAL(20,0) for full range

	case LogicalTypeId::FLOAT:
		return "real";

	case LogicalTypeId::DOUBLE:
		return "float";

	case LogicalTypeId::DECIMAL: {
		uint8_t width, scale;
		duckdb_type.GetDecimalProperties(width, scale);
		return StringUtil::Format("decimal(%d,%d)", width, scale);
	}

	case LogicalTypeId::VARCHAR: {
		if (!single_byte_text) {
			return "nvarchar(max)";
		}
		// A single-byte target with a UTF-8 collation, or a code-page one (the rows
		// then travel as nvarchar, GenerateColumnMetadata); an empty one means the
		// database default is UTF-8 already (Fabric), which is the
		// case that matters most here since Fabric has no nvarchar at all.
		return varchar_collation.empty() ? "varchar(max)" : "varchar(max) COLLATE " + varchar_collation;
	}

	case LogicalTypeId::BLOB:
		return "varbinary(max)";

	case LogicalTypeId::UUID:
		return "uniqueidentifier";

	case LogicalTypeId::DATE:
		return "date";

	case LogicalTypeId::TIME:
		return "time(6)";  // DuckDB uses microsecond precision

	case LogicalTypeId::TIMESTAMP:
		return "datetime2(6)";	// µs — DuckDB native, exact match
	case LogicalTypeId::TIMESTAMP_MS:
		return "datetime2(3)";	// ms — exact (matches codec FormatDdlTypeName)
	case LogicalTypeId::TIMESTAMP_NS:
		return "datetime2(7)";	// 100 ns — DATETIME2 max precision
	case LogicalTypeId::TIMESTAMP_SEC:
		return "datetime2(0)";	// s — exact

	case LogicalTypeId::TIMESTAMP_TZ:
		return "datetimeoffset(7)";	 // 100 ns — matches codec FormatDdlTypeName

	case LogicalTypeId::HUGEINT:
		return "decimal(38,0)";	 // HUGEINT maps to max precision decimal

	case LogicalTypeId::INTERVAL:
		// Spec 045 FR-026: INTERVAL stored as canonical Interval::ToString text in NVARCHAR(50).
		return "nvarchar(50)";

	default:
		throw NotImplementedException("MSSQL COPY: Unsupported DuckDB type for SQL Server: %s", duckdb_type.ToString());
	}
}

//===----------------------------------------------------------------------===//
// TargetResolver::GetTDSTypeToken
//===----------------------------------------------------------------------===//

uint8_t TargetResolver::GetTDSTypeToken(const LogicalType &duckdb_type) {
	switch (duckdb_type.id()) {
	case LogicalTypeId::VARIANT:
		return tds::TDS_TYPE_SQL_VARIANT;  // 0x62, spec 093 T2

	case LogicalTypeId::BOOLEAN:
		return tds::TDS_TYPE_BITN;	// 0x68

	case LogicalTypeId::TINYINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::BIGINT:
		return tds::TDS_TYPE_INTN;	// 0x26

	case LogicalTypeId::UBIGINT:
		return tds::TDS_TYPE_DECIMAL;  // 0x6A - UBIGINT needs DECIMAL(20,0) for full range

	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
		return tds::TDS_TYPE_FLOATN;  // 0x6D

	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::HUGEINT:
		return tds::TDS_TYPE_DECIMAL;  // 0x6A

	case LogicalTypeId::VARCHAR:
		return tds::TDS_TYPE_NVARCHAR;	// 0xE7

	case LogicalTypeId::BLOB:
		return tds::TDS_TYPE_BIGVARBINARY;	// 0xA5

	case LogicalTypeId::UUID:
		return tds::TDS_TYPE_UNIQUEIDENTIFIER;	// 0x24

	case LogicalTypeId::DATE:
		return tds::TDS_TYPE_DATE;	// 0x28

	case LogicalTypeId::TIME:
		return tds::TDS_TYPE_TIME;	// 0x29

	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_SEC:
		return tds::TDS_TYPE_DATETIME2;	 // 0x2A

	case LogicalTypeId::TIMESTAMP_TZ:
		return tds::TDS_TYPE_DATETIMEOFFSET;  // 0x2B

	case LogicalTypeId::INTERVAL:
		// Spec 045 FR-026: INTERVAL travels as NVARCHAR text on the BCP wire.
		return tds::TDS_TYPE_NVARCHAR;	// 0xE7

	default:
		throw NotImplementedException("MSSQL COPY: Unsupported DuckDB type for TDS: %s", duckdb_type.ToString());
	}
}

//===----------------------------------------------------------------------===//
// TargetResolver::GetTDSMaxLength
//===----------------------------------------------------------------------===//

uint16_t TargetResolver::GetTDSMaxLength(const LogicalType &duckdb_type) {
	// Spec 060: without this the INSERT BULK declaration says nvarchar(max) for a
	// column the same statement created as nvarchar(50), and the encoder's
	// overflow guard — which reads this number — never fires at all. CTAS reaches
	// this path for every column; COPY reaches it when replacing a table.
	//
	// Every char type travels as NVARCHAR, so the unit here is UTF-16 BYTES.
	// MSSQL_VARCHAR(n) counts n bytes in the target column, and n bytes of UTF-8 or
	// of a code page never hold more than n characters, so 2n is an upper bound on the wire
	// — permissive, never rejecting a value the column would have accepted.
	codec::TargetStringType target_string;
	if (codec::TryGetTargetStringType(duckdb_type, target_string)) {
		// MAX is not a length, so it is tested BEFORE the arithmetic rather
		// than falling through it (issue #321). 0 * 2 is 0, which is not > 8000
		// and is not the PLP sentinel either, so without this a column with no
		// bound would be declared zero-length on the wire and the encoder's
		// overflow guard -- which reads exactly 0xFFFF as "no bound" -- would
		// reject every non-empty value while the DDL still said max.
		if (codec::IsMaxLength(target_string.length)) {
			return 0xFFFF;
		}
		const int32_t wire_bytes = target_string.length * 2;
		// Past 8000 bytes the inline NVARCHAR form is out of room and the value
		// has to travel as PLP, exactly as an oversized existing column does.
		return wire_bytes > 8000 ? 0xFFFF : static_cast<uint16_t>(wire_bytes);
	}

	switch (duckdb_type.id()) {
	case LogicalTypeId::VARIANT:
		return static_cast<uint16_t>(mssql::codec::variant::SQL_VARIANT_MAX_LENGTH);

	case LogicalTypeId::BOOLEAN:
		return 1;

	case LogicalTypeId::UTINYINT:
		return 1;

	case LogicalTypeId::TINYINT:
		return 2;  // signed TINYINT maps to smallint (2 bytes)

	case LogicalTypeId::SMALLINT:
		return 2;

	case LogicalTypeId::USMALLINT:
		return 4;  // USMALLINT (0-65535) maps to int (4 bytes)

	case LogicalTypeId::INTEGER:
		return 4;

	case LogicalTypeId::UINTEGER:
		return 8;  // UINTEGER (0-4B) maps to bigint (8 bytes)

	case LogicalTypeId::BIGINT:
		return 8;

	case LogicalTypeId::UBIGINT:
		// DECIMAL(20,0): sign byte + 12 magnitude bytes (precision 20 is in the
		// 20-28 storage bucket). 9 was the same wrong answer GenerateColumnMetadata
		// carried until spec 064 D4 — kept in agreement with GetDecimalByteSize(20).
		return 13;

	case LogicalTypeId::FLOAT:
		return 4;

	case LogicalTypeId::DOUBLE:
		return 8;

	case LogicalTypeId::DECIMAL:
		// Will be recalculated based on precision in GenerateColumnMetadata
		return 17;	// Max decimal size

	case LogicalTypeId::VARCHAR:
		return 0xFFFF;	// MAX indicator for nvarchar(max)

	case LogicalTypeId::BLOB:
		return 0xFFFF;	// MAX indicator for varbinary(max)

	case LogicalTypeId::UUID:
		return 16;

	case LogicalTypeId::DATE:
		return 3;

	case LogicalTypeId::TIME:
		return 5;  // Scale 6 = 5 bytes

	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_SEC:
		return 8;  // 5 bytes time + 3 bytes date

	case LogicalTypeId::TIMESTAMP_TZ:
		return 10;	// 5 bytes time + 3 bytes date + 2 bytes offset

	case LogicalTypeId::HUGEINT:
		return 17;	// Max decimal size for HUGEINT

	case LogicalTypeId::INTERVAL:
		// Spec 045 FR-026: nvarchar(50) = 100 UTF-16LE bytes of capacity.
		return 100;

	default:
		throw NotImplementedException("MSSQL COPY: Unsupported DuckDB type for max_length: %s", duckdb_type.ToString());
	}
}

}  // namespace mssql
}  // namespace duckdb
