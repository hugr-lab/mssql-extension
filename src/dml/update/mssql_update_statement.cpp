#include "dml/update/mssql_update_statement.hpp"
#include "catalog/mssql_column_info.hpp"
#include "dml/insert/mssql_value_serializer.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "query/mssql_identifier.hpp"

namespace duckdb {

//===----------------------------------------------------------------------===//
// MSSQLUpdateStatement Implementation
//===----------------------------------------------------------------------===//

MSSQLUpdateStatement::MSSQLUpdateStatement(const MSSQLUpdateTarget &target) : target_(target) {}

MSSQLDMLBatch MSSQLUpdateStatement::Build(const vector<vector<Value>> &pk_values,
										  const vector<vector<Value>> &update_values, idx_t batch_number) {
	MSSQLDMLBatch batch;
	batch.batch_number = batch_number;
	batch.row_count = pk_values.size();

	if (batch.row_count == 0) {
		return batch;
	}

	// Build SQL statement using inline literals (not parameters)
	// UPDATE t
	// SET t.[col1] = mssql_v.[col1], t.[col2] = mssql_v.[col2]
	// FROM [schema].[table] AS t
	// JOIN (VALUES
	//   (1, 'value1', 100),
	//   (2, 'value2', 200)
	// ) AS mssql_v([pk1], [col1], [col2])
	// ON t.[pk1] = mssql_v.[pk1]

	string sql = "UPDATE t\n";
	sql += GenerateSetClause();
	sql += "\nFROM " + target_.GetFullyQualifiedName() + " AS t\n";
	sql += "JOIN (VALUES\n";

	for (idx_t row_idx = 0; row_idx < batch.row_count; row_idx++) {
		if (row_idx > 0) {
			sql += ",\n";
		}
		sql += "  (";

		// Add PK values first (serialized as literals)
		for (idx_t pk_idx = 0; pk_idx < pk_values[row_idx].size(); pk_idx++) {
			if (pk_idx > 0) {
				sql += ", ";
			}
			const auto &pk_column = target_.pk_info.columns[pk_idx];
			sql += MSSQLValueSerializer::Serialize(pk_values[row_idx][pk_idx], pk_column.duckdb_type, pk_column.name);
		}

		// Add update values (serialized as literals)
		for (idx_t col_idx = 0; col_idx < update_values[row_idx].size(); col_idx++) {
			sql += ", ";
			const auto &update_column = target_.update_columns[col_idx];
			auto literal = MSSQLValueSerializer::Serialize(update_values[row_idx][col_idx], update_column.duckdb_type,
														   update_column.name);

			// Spec 093 T6: as the INSERT path's, inside the VALUES-derived table; the SET clause stays a plain
			// column reference.
			if (MSSQLColumnInfo::IsSpatialType(update_column.mssql_type)) {
				literal = MSSQLValueSerializer::SpatialLiteral(
					update_values[row_idx][col_idx], update_column.mssql_type, update_column.srid,
					update_column.spatial_native, update_column.name, update_column.validator);
			}

			// XML columns: reject if serialized literal exceeds SQL Server's TDS buffer limit
			if (target_.update_columns[col_idx].mssql_type == "xml" && literal.size() > 4096) {
				throw InvalidInputException(
					"MSSQL Error: XML column '%s' value is too large for UPDATE via SQL literals "
					"(%zu bytes, limit 4096). Use COPY TO with BCP protocol instead (FORMAT bcp).",
					target_.update_columns[col_idx].name.c_str(), literal.size());
			}

			sql += literal;
		}

		sql += ")";
	}

	// Spec 093 T6: not `v` -- a CLR column named v (geometry, geography) reads `v.[v]` as its own member as well as
	// the derived table's column, and the server refuses it as ambiguous (measured).
	sql += "\n) AS mssql_v(" + GenerateValuesColumnList() + ")\n";
	sql += GenerateOnClause();

	batch.sql = std::move(sql);
	return batch;
}

string MSSQLUpdateStatement::GenerateSetClause() const {
	string result = "SET ";
	for (idx_t i = 0; i < target_.update_columns.size(); i++) {
		if (i > 0) {
			result += ", ";
		}
		string col_name = mssql::QuoteIdentifier(target_.update_columns[i].name);
		result += "t." + col_name + " = mssql_v." + col_name;
	}
	return result;
}

string MSSQLUpdateStatement::GenerateValuesColumnList() const {
	string result;

	// PK columns first
	for (idx_t i = 0; i < target_.pk_info.columns.size(); i++) {
		if (i > 0) {
			result += ", ";
		}
		result += mssql::QuoteIdentifier(target_.pk_info.columns[i].name);
	}

	// Then update columns
	for (idx_t i = 0; i < target_.update_columns.size(); i++) {
		result += ", " + mssql::QuoteIdentifier(target_.update_columns[i].name);
	}

	return result;
}

string MSSQLUpdateStatement::GenerateOnClause() const {
	string result = "ON ";
	for (idx_t i = 0; i < target_.pk_info.columns.size(); i++) {
		if (i > 0) {
			result += " AND ";
		}
		string col_name = mssql::QuoteIdentifier(target_.pk_info.columns[i].name);
		result += "t." + col_name + " = " + target_.pk_info.columns[i].KeyComparand("mssql_v." + col_name);
	}
	return result;
}

}  // namespace duckdb
