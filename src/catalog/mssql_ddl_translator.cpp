#include "catalog/mssql_ddl_translator.hpp"
#include "codec/binary_codec.hpp"
#include "codec/boolean_codec.hpp"
#include "codec/datetime_codec.hpp"
#include "codec/decimal_codec.hpp"
#include "codec/float_codec.hpp"
#include "codec/integer_codec.hpp"
#include "codec/sql_vector/vector_codec.hpp"
#include "codec/string_codec.hpp"
#include "codec/type_family.hpp"
#include "codec/uuid_codec.hpp"
#include "dml/ctas/mssql_ctas_config.hpp"
#include "dml/ctas/mssql_ctas_types.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "query/mssql_identifier.hpp"
#include "query/mssql_sql_params.hpp"

namespace duckdb {

namespace {

// Single canonical DDL type-name dispatcher (spec 045 Phase 7 — FR-028).
// Both MapTypeToSQLServer (CreateTable) and MapLogicalTypeToCTAS (CtasCreateTable)
// share this body: family modules emit byte-identical strings for either ctx.
// FamilyFromLogicalType throws NotImplementedException for unsupported types
// (LIST/STRUCT/MAP/UNION/ENUM/BIT/ARRAY — caller may pre-filter for friendlier
// CTAS-specific error messages).
string DispatchDdlTypeName(const LogicalType &type, const mssql::CTASConfig &cfg, mssql::codec::DdlContext ctx) {
	if (type.id() == LogicalTypeId::ARRAY) {
		return mssql::codec::sql_vector::FormatDdlTypeName(type);  // spec 093 T3: FLOAT[n] -> vector(n)
	}
	switch (mssql::codec::FamilyFromLogicalType(type)) {
	case mssql::codec::TypeFamily::Boolean:
		return mssql::codec::boolean::FormatDdlTypeName(type, cfg, ctx);
	case mssql::codec::TypeFamily::Integer:
		return mssql::codec::integer::FormatDdlTypeName(type, cfg, ctx);
	case mssql::codec::TypeFamily::Float:
		return mssql::codec::float_family::FormatDdlTypeName(type, cfg, ctx);
	case mssql::codec::TypeFamily::Decimal:
		return mssql::codec::decimal::FormatDdlTypeName(type, cfg, ctx);
	case mssql::codec::TypeFamily::Money:
		// DuckDB has no MONEY LogicalType; FamilyFromLogicalType never returns
		// Money. Money is decode-only (from SQL Server MONEY/SMALLMONEY tokens,
		// surfaced as DuckDB DECIMAL). If we ever reach this arm, the type-family
		// mapping has a bug.
		throw InternalException(
			"DDL dispatcher reached Money arm for DuckDB type '%s' — "
			"Money family is decode-only and has no LogicalType mapping",
			type.ToString());
	case mssql::codec::TypeFamily::String:
		return mssql::codec::string::FormatDdlTypeName(type, cfg, ctx);
	case mssql::codec::TypeFamily::Binary:
		return mssql::codec::binary::FormatDdlTypeName(type, cfg, ctx);
	case mssql::codec::TypeFamily::DateTime:
		return mssql::codec::datetime::FormatDdlTypeName(type, cfg, ctx);
	case mssql::codec::TypeFamily::Uuid:
		return mssql::codec::uuid::FormatDdlTypeName(type, cfg, ctx);
	}
	throw InternalException("Unreachable: unhandled TypeFamily in DDL dispatcher for '%s'", type.ToString());
}

}  // anonymous namespace

//===----------------------------------------------------------------------===//
// DDLOperation to String
//===----------------------------------------------------------------------===//

const char *DDLOperationToString(DDLOperation op) {
	switch (op) {
	case DDLOperation::CREATE_SCHEMA:
		return "CREATE_SCHEMA";
	case DDLOperation::DROP_SCHEMA:
		return "DROP_SCHEMA";
	case DDLOperation::CREATE_TABLE:
		return "CREATE_TABLE";
	case DDLOperation::DROP_TABLE:
		return "DROP_TABLE";
	case DDLOperation::RENAME_TABLE:
		return "RENAME_TABLE";
	case DDLOperation::ADD_COLUMN:
		return "ADD_COLUMN";
	case DDLOperation::DROP_COLUMN:
		return "DROP_COLUMN";
	case DDLOperation::RENAME_COLUMN:
		return "RENAME_COLUMN";
	case DDLOperation::ALTER_COLUMN_TYPE:
		return "ALTER_COLUMN_TYPE";
	case DDLOperation::ALTER_COLUMN_NULL:
		return "ALTER_COLUMN_NULL";
	default:
		return "UNKNOWN";
	}
}

//===----------------------------------------------------------------------===//
// Identifier Quoting
//===----------------------------------------------------------------------===//

string MSSQLDDLTranslator::EscapeStringLiteral(const string &value) {
	// Escape single quotes by doubling them: ' -> ''
	string result;
	result.reserve(value.size() + 10);
	for (char c : value) {
		result += c;
		if (c == '\'') {
			result += '\'';
		}
	}
	return result;
}

//===----------------------------------------------------------------------===//
// Type Mapping: DuckDB -> SQL Server
//===----------------------------------------------------------------------===//

string MSSQLDDLTranslator::MapTypeToSQLServer(const LogicalType &type, const string &varchar_collation) {
	try {
		// Spec 060: the only field DDL generation reads out of a CTASConfig here is
		// the collation, and an MSSQL_VARCHAR(n) column needs it for the same
		// reason mssql_ctas_text_type='VARCHAR' does — without it SQL Server
		// converts to the database code page on insert and replaces everything
		// outside it with '?', silently (issue #225).
		mssql::CTASConfig cfg;
		cfg.varchar_collation = varchar_collation;
		return DispatchDdlTypeName(type, cfg, mssql::codec::DdlContext::CreateTable);
	} catch (const NotImplementedException &) {
		// Preserve legacy non-CTAS error message for unsupported types.
		throw NotImplementedException("Cannot map DuckDB type '%s' to SQL Server type", type.ToString());
	}
}

//===----------------------------------------------------------------------===//
// Column Definition Building
//===----------------------------------------------------------------------===//

string MSSQLDDLTranslator::BuildColumnDefinition(const ColumnDefinition &column, const string &varchar_collation) {
	string result;

	// Column name
	result += mssql::QuoteIdentifier(column.GetName().GetIdentifierName());
	result += " ";

	// Column type
	result += MapTypeToSQLServer(column.GetType(), varchar_collation);

	// Don't explicitly specify NULL/NOT NULL here - let SQL Server use its defaults
	// or let constraints (PRIMARY KEY, NOT NULL) override this.
	// Explicitly specifying NULL prevents columns from being part of a PRIMARY KEY.

	return result;
}

//===----------------------------------------------------------------------===//
// Schema Operations
//===----------------------------------------------------------------------===//

string MSSQLDDLTranslator::TranslateCreateSchema(const string &schema_name) {
	return "CREATE SCHEMA " + mssql::QuoteIdentifier(schema_name) + ";";
}

string MSSQLDDLTranslator::TranslateDropSchema(const string &schema_name) {
	return "DROP SCHEMA " + mssql::QuoteIdentifier(schema_name) + ";";
}

//===----------------------------------------------------------------------===//
// Table Operations
//===----------------------------------------------------------------------===//

string MSSQLDDLTranslator::TranslateCreateTable(const string &schema_name, const string &table_name,
												const ColumnList &columns, const string &varchar_collation) {
	// Delegate to the overload with empty constraints
	vector<unique_ptr<Constraint>> empty_constraints;
	return TranslateCreateTable(schema_name, table_name, columns, empty_constraints, varchar_collation);
}

string MSSQLDDLTranslator::TranslateCreateTable(const string &schema_name, const string &table_name,
												const ColumnList &columns,
												const vector<unique_ptr<Constraint>> &constraints,
												const string &varchar_collation) {
	if (columns.empty()) {
		throw InvalidInputException("CREATE TABLE requires at least one column");
	}

	string result = "CREATE TABLE ";
	result += mssql::QuoteIdentifier(schema_name);
	result += ".";
	result += mssql::QuoteIdentifier(table_name);
	result += " (";

	bool first = true;
	for (auto &column : columns.Logical()) {
		if (!first) {
			result += ", ";
		}
		first = false;
		result += BuildColumnDefinition(column, varchar_collation);
	}

	// Process constraints - look for PRIMARY KEY
	for (auto &constraint : constraints) {
		if (constraint->type == ConstraintType::UNIQUE) {
			auto &unique_constraint = constraint->Cast<UniqueConstraint>();
			if (unique_constraint.IsPrimaryKey()) {
				result += ", PRIMARY KEY (";

				// Get the column names for the PK
				const auto &pk_columns = unique_constraint.GetColumnNames();
				if (!pk_columns.empty()) {
					// Multi-column or named constraint
					for (idx_t i = 0; i < pk_columns.size(); i++) {
						if (i > 0) {
							result += ", ";
						}
						result += mssql::QuoteIdentifier(pk_columns[i].GetIdentifierName());
					}
				} else if (unique_constraint.HasIndex()) {
					// Single column constraint by index
					auto idx = unique_constraint.GetIndex();
					// Find the column name at this index
					idx_t col_idx = 0;
					for (auto &column : columns.Logical()) {
						if (col_idx == idx.index) {
							result += mssql::QuoteIdentifier(column.GetName().GetIdentifierName());
							break;
						}
						col_idx++;
					}
				}

				result += ")";
			}
		}
	}

	result += ");";
	return result;
}

string MSSQLDDLTranslator::TranslateDropTable(const string &schema_name, const string &table_name) {
	return "DROP TABLE " + mssql::QuoteIdentifier(schema_name) + "." + mssql::QuoteIdentifier(table_name) + ";";
}

string MSSQLDDLTranslator::TranslateRenameTable(const string &schema_name, const string &old_name,
												const string &new_name) {
	// SQL Server uses sp_rename for renaming tables
	// Syntax: EXEC sp_rename N'[schema].[old_name]', N'new_name'
	// The old name is parsed as a multi-part name, so each part is bracketed (a
	// dot or a bracket inside one would split it); the new name is taken
	// literally -- brackets there would become part of the name -- and carries
	// no schema.
	string old_full_name = mssql::QuoteIdentifier(schema_name) + "." + mssql::QuoteIdentifier(old_name);
	return "EXEC sp_rename N'" + EscapeStringLiteral(old_full_name) + "', N'" + EscapeStringLiteral(new_name) + "';";
}

//===----------------------------------------------------------------------===//
// Column Operations
//===----------------------------------------------------------------------===//

string MSSQLDDLTranslator::TranslateAddColumn(const string &schema_name, const string &table_name,
											  const ColumnDefinition &column) {
	string result = "ALTER TABLE ";
	result += mssql::QuoteIdentifier(schema_name);
	result += ".";
	result += mssql::QuoteIdentifier(table_name);
	result += " ADD ";
	result += BuildColumnDefinition(column);
	result += ";";
	return result;
}

string MSSQLDDLTranslator::TranslateDropColumn(const string &schema_name, const string &table_name,
											   const string &column_name) {
	return "ALTER TABLE " + mssql::QuoteIdentifier(schema_name) + "." + mssql::QuoteIdentifier(table_name) +
		   " DROP COLUMN " + mssql::QuoteIdentifier(column_name) + ";";
}

string MSSQLDDLTranslator::TranslateRenameColumn(const string &schema_name, const string &table_name,
												 const string &old_name, const string &new_name) {
	// SQL Server uses sp_rename for renaming columns
	// Syntax: EXEC sp_rename N'[schema].[table].[old_column]', N'new_column', N'COLUMN'
	// Parts bracketed, new name literal -- see TranslateRenameTable.
	string old_full_name = mssql::QuoteIdentifier(schema_name) + "." + mssql::QuoteIdentifier(table_name) + "." +
						   mssql::QuoteIdentifier(old_name);
	return "EXEC sp_rename N'" + EscapeStringLiteral(old_full_name) + "', N'" + EscapeStringLiteral(new_name) +
		   "', N'COLUMN';";
}

string MSSQLDDLTranslator::TranslateAlterColumnType(const string &schema_name, const string &table_name,
													const string &column_name, const LogicalType &new_type,
													bool is_nullable, const string &collation, bool sparse) {
	string result = "ALTER TABLE ";
	result += mssql::QuoteIdentifier(schema_name);
	result += ".";
	result += mssql::QuoteIdentifier(table_name);
	result += " ALTER COLUMN ";
	result += mssql::QuoteIdentifier(column_name);
	result += " ";
	const string declaration = MapTypeToSQLServer(new_type);
	result += declaration;
	const string lower = StringUtil::Lower(declaration);
	const string type = lower.substr(0, lower.find('('));
	if (!collation.empty() && IsCharacterType(type) && lower.find(" collate ") == string::npos) {
		result += " COLLATE " + collation;
	}
	if (sparse) {
		result += " SPARSE";
	}
	result += is_nullable ? " NULL" : " NOT NULL";
	result += ";";
	return result;
}

string MSSQLDDLTranslator::TranslateAlterColumnNullability(const string &schema_name, const string &table_name,
														   const string &column_name, const string &declaration,
														   bool set_not_null) {
	// SQL Server requires specifying the full type when altering nullability: the column's own.
	string result = "ALTER TABLE ";
	result += mssql::QuoteIdentifier(schema_name);
	result += ".";
	result += mssql::QuoteIdentifier(table_name);
	result += " ALTER COLUMN ";
	result += mssql::QuoteIdentifier(column_name);
	result += " ";
	result += declaration;
	result += set_not_null ? " NOT NULL" : " NULL";
	result += ";";
	return result;
}

bool MSSQLDDLTranslator::IsCharacterType(const string &system_type) {
	const string type = StringUtil::Lower(system_type);
	return type == "char" || type == "varchar" || type == "nchar" || type == "nvarchar" || type == "text" ||
		   type == "ntext";
}

string MSSQLDDLTranslator::ColumnDeclaration(const MSSQLServerColumnType &column) {
	string result;
	if (column.user_defined) {
		// An alias type carries its own length; a user CLR type has none.
		result = mssql::QuoteIdentifier(column.type_schema) + "." + mssql::QuoteIdentifier(column.type_name);
	} else {
		const string type = StringUtil::Lower(column.type_name);
		result = type;
		if (type == "char" || type == "varchar" || type == "binary" || type == "varbinary") {
			result += column.max_length == -1 ? "(max)" : "(" + std::to_string(column.max_length) + ")";
		} else if (type == "nchar" || type == "nvarchar") {
			// sys.columns.max_length counts bytes, two a character.
			result += column.max_length == -1 ? "(max)" : "(" + std::to_string(column.max_length / 2) + ")";
		} else if (type == "decimal" || type == "numeric") {
			result += "(" + std::to_string(column.precision) + ", " + std::to_string(column.scale) + ")";
		} else if (type == "time" || type == "datetime2" || type == "datetimeoffset") {
			result += "(" + std::to_string(column.scale) + ")";
		} else if (type == "vector") {
			// Spec 093 T3: sys.columns' scale is the element type, max_length 8 + n x element size (V5).
			const bool float16 = column.scale == 1;
			result +=
				"(" + std::to_string((column.max_length - 8) / (float16 ? 2 : 4)) + (float16 ? ", float16)" : ")");
		} else if (type == "xml" && !column.xml_collection.empty()) {
			result += string(column.xml_document ? "(DOCUMENT " : "(CONTENT ") +
					  mssql::QuoteIdentifier(column.xml_collection_schema) + "." +
					  mssql::QuoteIdentifier(column.xml_collection) + ")";
		}
	}
	// No COLLATE on an alias type (the server refuses it, error 452: the alias's column takes the
	// database's).
	if (!column.user_defined && !column.collation.empty() && IsCharacterType(column.system_type)) {
		result += " COLLATE " + column.collation;
	}
	if (column.sparse) {
		result += " SPARSE";
	}
	return result;
}

string MSSQLDDLTranslator::ServerColumnTypeQuery(const string &schema_name, const string &table_name,
												 const string &column_name) {
	const string object = mssql::QuoteIdentifier(schema_name) + "." + mssql::QuoteIdentifier(table_name);
	return "SELECT TYPE_NAME(c.user_type_id), SCHEMA_NAME(t.schema_id), CAST(t.is_user_defined AS int), "
		   "CAST(t.is_assembly_type AS int), TYPE_NAME(c.system_type_id), CAST(c.max_length AS int), "
		   "CAST(c.precision AS int), CAST(c.scale AS int), c.collation_name, CAST(c.is_nullable AS int), "
		   "CAST(c.is_sparse AS int), CAST(c.is_xml_document AS int), CAST(c.xml_collection_id AS int) "
		   "FROM sys.columns c JOIN sys.types t ON t.user_type_id = c.user_type_id "
		   "WHERE c.object_id = OBJECT_ID(" +
		   mssql::NVarcharLiteral(object) + ") AND c.name = " + mssql::NVarcharLiteral(column_name);
}

MSSQLServerColumnType MSSQLDDLTranslator::ParseServerColumnType(const std::vector<string> &row) {
	if (row.size() < 13) {
		throw InternalException("ALTER COLUMN: the column's declaration came back with %llu values",
								(unsigned long long)row.size());
	}
	auto number = [&](size_t i) { return row[i].empty() ? 0 : std::stoi(row[i]); };
	MSSQLServerColumnType c;
	c.type_name = row[0];
	c.type_schema = row[1];
	c.user_defined = number(2) != 0;
	c.assembly = number(3) != 0;
	c.system_type = row[4];
	c.max_length = static_cast<int16_t>(number(5));
	c.precision = static_cast<uint8_t>(number(6));
	c.scale = static_cast<uint8_t>(number(7));
	c.collation = row[8];
	c.nullable = number(9) != 0;
	c.sparse = number(10) != 0;
	c.xml_document = number(11) != 0;
	c.xml_collection_id = number(12);
	return c;
}

//===----------------------------------------------------------------------===//
// CTAS-Specific Type Mapping
//===----------------------------------------------------------------------===//

string MSSQLDDLTranslator::MapLogicalTypeToCTAS(const LogicalType &type, const mssql::CTASConfig &config) {
	// Pre-filter known-unsupported nested types with CTAS-specific friendly errors.
	// All supported types route through the shared dispatcher (FR-028 byte-identity
	// with MapTypeToSQLServer for the same LogicalType).
	switch (type.id()) {
	case LogicalTypeId::LIST:
		throw NotImplementedException(
			"CTAS does not support DuckDB type LIST. "
			"SQL Server has no array type. Consider flattening or serializing to JSON.");
	case LogicalTypeId::STRUCT:
		throw NotImplementedException(
			"CTAS does not support DuckDB type STRUCT. "
			"SQL Server has no struct type. Consider flattening or serializing to JSON.");
	case LogicalTypeId::MAP:
		throw NotImplementedException(
			"CTAS does not support DuckDB type MAP. "
			"SQL Server has no map type. Consider serializing to JSON.");
	case LogicalTypeId::UNION:
		throw NotImplementedException(
			"CTAS does not support DuckDB type UNION. "
			"SQL Server has no union type. Consider normalizing the data.");
	case LogicalTypeId::ENUM:
		throw NotImplementedException(
			"CTAS does not support DuckDB type ENUM. "
			"Consider casting to VARCHAR or INTEGER.");
	case LogicalTypeId::BIT:
		throw NotImplementedException(
			"CTAS does not support DuckDB type BIT. "
			"Consider using BOOLEAN or BLOB.");
	case LogicalTypeId::ARRAY:
		// Spec 093 T3: a FLOAT[n] creates vector(n); any other array is refused by name.
		return mssql::codec::sql_vector::FormatDdlTypeName(type);
	case LogicalTypeId::VARIANT:
		// Spec 093 T2 (D3): each value's base type is its own, in the envelope.
		return "sql_variant";
	case LogicalTypeId::GEOMETRY:
		// Spec 093 T6 (DQ-45): geometry, any CRS -- the SRID in each value; a geography table is the user's to
		// create.
		return "geometry";
	default:
		break;
	}

	try {
		return DispatchDdlTypeName(type, config, mssql::codec::DdlContext::CtasCreateTable);
	} catch (const NotImplementedException &) {
		throw NotImplementedException(
			"CTAS does not support DuckDB type '%s'. "
			"No SQL Server equivalent exists.",
			type.ToString());
	}
}

//===----------------------------------------------------------------------===//
// CTAS CREATE TABLE Generation
//===----------------------------------------------------------------------===//

string MSSQLDDLTranslator::TranslateCreateTableFromSchema(const string &schema_name, const string &table_name,
														  const vector<mssql::CTASColumnDef> &columns) {
	if (columns.empty()) {
		throw InvalidInputException("CREATE TABLE requires at least one column");
	}

	string result = "CREATE TABLE ";
	result += mssql::QuoteIdentifier(schema_name);
	result += ".";
	result += mssql::QuoteIdentifier(table_name);
	result += " (";

	bool first = true;
	for (const auto &column : columns) {
		if (!first) {
			result += ", ";
		}
		first = false;

		// Column name (bracket-escaped per FR-010)
		result += mssql::QuoteIdentifier(column.name);
		result += " ";

		// Column type (already resolved to SQL Server type)
		result += column.mssql_type;

		// Nullability (FR-011)
		result += column.nullable ? " NULL" : " NOT NULL";
	}

	result += ");";
	return result;
}

}  // namespace duckdb
