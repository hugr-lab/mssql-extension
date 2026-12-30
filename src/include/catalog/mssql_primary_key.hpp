#pragma once

#include <string>
#include <vector>
#include "catalog/mssql_column_info.hpp"
#include "catalog/mssql_rowid_key_choice.hpp"
#include "duckdb/common/types.hpp"

namespace duckdb {
namespace mssql {

//===----------------------------------------------------------------------===//
// PKColumnInfo - Single PK column metadata
//===----------------------------------------------------------------------===//

struct PKColumnInfo {
	string name;			  // Column name
	int32_t column_id;		  // SQL Server column_id (1-based)
	int32_t key_ordinal;	  // Position in PK (1-based, from sys.index_columns)
	LogicalType duckdb_type;  // Mapped DuckDB type
	string collation_name;	  // For string columns (may affect DML predicates)
	// Non-empty for a char/varchar key column under a SQL_ collation: the
	// type the VALUES side of the key join is converted back to. See
	// KeyComparand.
	string key_compare_type;

	// Default constructor
	PKColumnInfo() : column_id(0), key_ordinal(0), duckdb_type(LogicalType::INTEGER) {}

	// Construct from discovery query result
	static PKColumnInfo FromMetadata(const string &name, int32_t column_id, int32_t key_ordinal,
									 const string &type_name, int16_t max_length, uint8_t precision, uint8_t scale,
									 const string &collation_name, const string &database_collation,
									 MSSQLDatetime2Read datetime2_read);

	// The right-hand side of `t.[k] = <this>` in the UPDATE/DELETE key join,
	// given the VALUES column it compares against. Every rowid value is sent
	// as an N'...' literal, so the VALUES column is nvarchar, and a varchar key
	// column is then compared under its collation's UNICODE rules. Under a
	// SQL_ collation those differ from the non-Unicode sort order the unique
	// index enforced: 'Strasse' and 'Straße' are two keys to the index and one
	// value to the comparison, so a DELETE of one row deleted both (measured).
	// Converting the sent value back to the column's own type and collation
	// makes the comparison the one the index made. The value came from this
	// column, so it survives the conversion.
	string KeyComparand(const string &values_column) const;
};

//===----------------------------------------------------------------------===//
// RowIdKeyInfo - the key a table's rowid is built on
//
// Spec 077 W1: no longer only the primary key. The discovery statement returns
// every unique index on the table with its key columns and flags, and
// ChooseRowIdKey (catalog/mssql_rowid_key_choice.hpp) picks one: the primary
// key if it is usable, else a usable unique index by the documented order.
// `exists` therefore means "there is a key rowid can be built on", `source`
// says which kind, and `rejections` names every candidate that was not usable
// and why — the W5b refusal quotes them.
//===----------------------------------------------------------------------===//

struct RowIdKeyInfo {
	// Key existence (only meaningful once the owning MSSQLTableEntry has
	// published this struct via its pk_loaded_ atomic — see header).
	bool exists = false;  // Is there a usable key?

	// Which kind of key was chosen, and its name (empty when none).
	RowIdKeySource source = RowIdKeySource::NONE;
	string index_name;

	// Every candidate the choice turned down, with the reason.
	vector<RowIdKeyRejection> rejections;

	// Key structure (only valid if exists == true)
	vector<PKColumnInfo> columns;  // Ordered by key_ordinal

	// Computed rowid type
	LogicalType rowid_type;	 // Scalar (single col) or STRUCT (composite)

	// Default constructor
	RowIdKeyInfo() : exists(false), rowid_type(LogicalType::SQLNULL) {}

	// Predicates
	bool IsScalar() const {
		return exists && columns.size() == 1;
	}
	bool IsComposite() const {
		return exists && columns.size() > 1;
	}

	// Get column names for SELECT clause
	vector<string> GetColumnNames() const;

	// Build rowid type from columns
	void ComputeRowIdType();

	//! Spec 102 D6: what the key keeps on the heap.
	idx_t MemoryBytes() const;

	//! Spec 076 W2: the discovery statement, parameterised on @s / @t, so the
	//! catalog can send it in the same batch as the table's metadata and read
	//! its rows off the third result set (after the object row and the columns,
	//! spec 084 D1) instead of paying a round trip.
	static const char *DiscoverySqlTemplate();
	//! One row of that statement (17 columns: the index, then one of its key
	//! columns) accumulated as a candidate; false when the row does not have
	//! that shape. Rows arrive ordered by index_id, key_ordinal, so consecutive
	//! rows of one index form one candidate.
	//! `base`: where those 17 columns start in the row (1 for the bulk loads'
	//! rows, which lead with object_id). `table`: the table's name, for an error about the row.
	static bool AppendCandidateRow(RowIdKeyInfo &info, const vector<string> &values, idx_t base = 0,
								   const string &table = string());
	//! Spec 084 D5: the same statement for every object a bulk load covers,
	//! leading with i.object_id and ordered by object_id, index_id, key_ordinal.
	//! `from` is the FROM clause up to and including the join to sys.indexes i;
	//! `where` the caller's predicates (the conditions on i / ic are appended).
	static string BulkDiscoverySql(const string &from, const string &where);
	//! After the last row: run the choice over the accumulated candidates and
	//! publish the result into exists / source / index_name / columns /
	//! rejections / rowid_type. Idempotent on an empty candidate list.
	//! `datetime2_read`: the catalog's (spec 093 D8) -- a key column's read type, and whether a
	//! datetime2(7) one is read one-to-one. `table_columns`: the table's columns as loaded; a candidate with a key
	//! column not among them -- a graph table's internal graph_id, which no query may name (13908), under the unique
	//! index every node and edge has -- is rejected (null: no such check).
	void FinalizeChoice(const string &database_collation, MSSQLDatetime2Read datetime2_read,
						const vector<MSSQLColumnInfo> *table_columns = nullptr);

	//! The W5b refusal for a statement that needs rowid on this table: what
	//! was looked for, what was found, why each candidate was rejected, and
	//! what fixes it. `verb` is the statement kind, e.g. "UPDATE/DELETE".
	//! `catalog_name` goes into the hint naming
	//! mssql_invalidate_cache(catalog, schema, table): the key is cached with
	//! the table's metadata, so an index added behind the catalog's back is
	//! seen after that call.
	string RowIdRefusal(const string &schema_name, const string &table_name, const string &verb,
						const string &catalog_name = "") const;

private:
	vector<RowIdKeyCandidate> candidates_;
};

}  // namespace mssql
}  // namespace duckdb
