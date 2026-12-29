#pragma once

#include <string>
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"
#include "tds/tds_column_metadata.hpp"

namespace duckdb {

namespace mssql {
namespace codec {
namespace code_page {
namespace tables {
struct CodePageTable;
}  // namespace tables
}  // namespace code_page
}  // namespace codec
}  // namespace mssql

//! How a `datetime2(7)` column is read (spec 093 D8, DQ-44): `mssql_datetime2_7_as` or the
//! connection's `datetime2_7_as` (ATTACH option, secret, connection string, URI), fixed per catalog at ATTACH.
//! Nanoseconds: TIMESTAMP_NS, every 100 ns tick, a value outside 1677-2262 NULL. Microseconds: TIMESTAMP over the whole
//! 0001-9999 range, the 100 ns digit truncated -- read, compared and keyed as `time(7)` / `datetimeoffset(7)` are.
enum class MSSQLDatetime2Read : uint8_t { Nanoseconds, Microseconds };

//! `'timestamp_ns'` / `'timestamp'` (any case, trimmed); an InvalidInputException naming `source` for
//! anything else.
MSSQLDatetime2Read ParseDatetime2Read(const string &value, const string &source);

//! The `geometry_as` ATTACH option (spec 093 T5, D6): `'geometry'` / `'wkb'` / `'native'` (any case,
//! trimmed); an InvalidInputException naming `source` for anything else.
tds::GeometryAs ParseGeometryAs(const string &value, const string &source);

//! How the scan reads a column (spec 093 D2): as itself, or through a server-side cast, for a type the
//! extension does not decode yet (a user CLR type as NVARCHAR(MAX): BuildReadExpression). A type's PR
//! moves it to Bare when its kernel lands (sql_variant T1, hierarchyid T4, geometry / geography T5,
//! read as their UDT bytes and decoded on the client); what the server's comparison does with it is a
//! separate answer (MSSQLColumnInfo::comparison_differs).
enum class MSSQLReadForm : uint8_t { Bare, ServerCast };

//===----------------------------------------------------------------------===//
// MSSQLColumnInfo - Column metadata including SQL Server-specific information
//===----------------------------------------------------------------------===//

struct MSSQLColumnInfo {
	// Basic column info
	string name;  // Column name, the server's: every name the extension sends is this one
	//! The name DuckDB reads it under (issue #572, mssql::DuckDBColumnNames): `name`, but for a column of
	//! a case-sensitive database whose name repeats another's but for case. Set by the table entry; empty
	//! where nothing set it (DuckDBName() is then `name`).
	string duckdb_name;
	const string &DuckDBName() const {
		return duckdb_name.empty() ? name : duckdb_name;
	}
	int32_t column_id;		  // Ordinal position (1-based)
	string sql_type_name;	  // SQL Server type name (e.g., "varchar", "int")
	LogicalType duckdb_type;  // Mapped DuckDB type

	// Size/precision info
	int16_t max_length;	 // Max length in bytes (-1 for MAX types)
	uint8_t precision;	 // Numeric precision
	uint8_t scale;		 // Numeric scale

	// Nullability
	bool is_nullable;  // Allows NULL values

	// Collation info (for text types)
	string collation_name;	// Column collation (may be empty for non-text)

	//! The collation a bulk load declares for this column: its own, but for a sql_variant (which has
	//! none) the database's default -- the one the statement path's CAST gives a string base value
	//! (spec 093 T2), so the two paths store a value under one collation.
	string BulkCollationName(const string &database_collation) const {
		return StringUtil::CIEquals(sql_type_name, "sql_variant") ? database_collation : collation_name;
	}
	bool is_case_sensitive;			 // Derived from collation (_CS_ or _BIN)
	bool is_unicode;				 // True for NVARCHAR/NCHAR/NTEXT
	bool is_utf8;					 // Derived from collation (_UTF8)
	int32_t code_page = 0;			 // COLLATIONPROPERTY(collation, 'CodePage'): the page the column stores
									 // varchar in; 0 = the server has none (non-text, Unicode-only). Set by
									 // the metadata loaders after construction, like is_identity (issue #361)
	int32_t database_code_page = 0;	 // The same for the database collation — a varchar PARAMETER takes
									 // this page, so a constant must fit both (mssql::CodePageCanEncode)
	MSSQLReadForm read_form;		 // How the scan reads it (ReadFormFor).
	//! The server compares, orders, groups or keys a value of this type unlike DuckDB's read of it
	//! (ComparisonDiffersFor), whatever its read form: a filter on it runs in DuckDB, it is never a
	//! rowid key or a MERGE key, an ORDER BY on it is not pushed (#514: a pushed filter on a
	//! sql_variant dropped rows; json, which the server compares by IS NULL alone, J1; an IS NULL
	//! test is still pushed). Spatial types are on it since spec 093 T5 (a geometry read as a BLOB,
	//! geometry_as 'wkb' / 'native', is no varbinary on the server), and are named by IsSpatial()
	//! too where they always were.
	bool comparison_differs;
	bool is_identity;  // sys.columns.is_identity (spec 062 W4, issue #327). Set by the
					   // metadata loaders after construction; the INSERT planner keeps a
					   // column list that names one on the statement path, where the server
					   // decides about the explicit value (error 544 without IDENTITY_INSERT).

	// Default constructor
	MSSQLColumnInfo();

	bool IsSpatial() const {
		return IsSpatialType(sql_type_name);
	}

	// Constructor from SQL Server metadata. `datetime2_read`, `geometry_as`: the catalog's answers (no
	// default: a datetime2(7) column's type follows the one, a geometry / geography column's the other).
	MSSQLColumnInfo(const string &name, int32_t column_id, const string &sql_type_name, int16_t max_length,
					uint8_t precision, uint8_t scale, bool is_nullable, const string &collation_name,
					const string &database_collation, MSSQLDatetime2Read datetime2_read, tds::GeometryAs geometry_as);

	//! A datetime2 column read with its 100 ns digit truncated (MSSQLDatetime2Read::Microseconds at scale 7):
	//! not one-to-one, so compared and keyed as time(7) is. Asked of the column's read type.
	bool ReadsDatetime2Truncated() const;

	//! A datetime2 column read as TIMESTAMP_NS (MSSQLDatetime2Read::Nanoseconds at scale 7): a stored value outside
	//! 1677-2262 is read as NULL, so the server must compare it as NULL too (#806).
	bool ReadsTimestampNsRange() const;
	//! The two ends of what that read takes (codec::DayTicksToFinite), as datetime2(7) values the server folds.
	static const char *const TIMESTAMP_NS_READ_LOW;
	static const char *const TIMESTAMP_NS_READ_HIGH;
	//! `column_sql` within those ends: the server's test of the values the read takes. TRUE or FALSE.
	static string TimestampNsReadTest(const string &column_sql);
	//! `column_sql` outside them or NULL: the server's test of the values the read gives as NULL.
	static string TimestampNsNullTest(const string &column_sql);
	//! The value the read gives, as the server's: `column_sql`, NULL outside the ends. Not sargable.
	static string TimestampNsReadValue(const string &column_sql);

	// Parse collation name to extract sensitivity flags
	static bool IsCaseSensitiveCollation(const string &collation_name);
	static bool IsAccentSensitiveCollation(const string &collation_name);
	static bool IsUTF8Collation(const string &collation_name);
	//! A `_BIN2` collation: pure code-unit comparison. Not `_BIN`, which compares
	//! the first character by code point and the rest byte by byte -- little-
	//! endian on nvarchar, so not code-unit order at all.
	static bool IsBinary2Collation(const string &collation_name);

	//! Whether the SERVER, ordering by this column, gives the order DuckDB gives
	//! the values it reads (issue #362, spec 079 D4 "orders are DuckDB's"). THE
	//! predicate MSSQLOptimizer's ORDER BY / TOP pushdown asks; spec 079's
	//! remote-pushdown writer is to ask the same one.
	//!
	//! An allow-list: a type is on it because both sides order its values the
	//! same way, and anything not named -- a type added to SQL Server later
	//! included -- is refused. On it: the integer types, bit, decimal/numeric,
	//! money/smallmoney, float/real, and the date/time types (datetimeoffset by
	//! its UTC instant on both sides) -- except datetime2(7), which DuckDB reads
	//! as TIMESTAMP_NS and whose values outside 1677-2262 it reads as NULL.
	//!
	//! No string is on it. Refused, among others: `nvarchar`/`nchar` under any
	//! collation (UTF-16 code units put a character above the BMP before
	//! U+E000-U+FFFF, DuckDB after), `varchar`/`char` ordered as text (even
	//! under `_BIN2` UTF-8 the server pads with spaces, so `ab` = `ab ` and `ab`
	//! + TAB sorts before `ab` -- see OrdersLikeDuckDBAsBytes for how such a
	//! column is pushed), `uniqueidentifier` (the server compares its last six
	//! bytes first), `binary`/`varbinary` as a column type, `json`,
	//! `sql_variant` and every cast-required type, and the types the server
	//! cannot sort (text, ntext, image, xml, geometry, geography).
	bool OrdersLikeDuckDB() const;
	//! A bounded `varchar` whose bytes are UTF-8 (a UTF-8 collation, any
	//! sensitivity): ordered by `CAST(col AS varbinary(n))` the server compares
	//! those bytes, which is code-point order, DuckDB's -- measured: `aa, ab,
	//! ab`+TAB`, ab ` on both sides. The one residual is a trailing NUL: the
	//! binary comparison pads with 0x00, so `ab` and `ab`+NUL tie. The key is not
	//! sargable, so the optimizer uses it only under a LIMIT (review of #387).
	//! Not `char(n)`: it is stored blank-padded and read trimmed, so its bytes
	//! are not the values DuckDB orders (`ab` + TAB is stored `ab\t ` and sorts
	//! before `ab  `). Not `varchar(max)`: a sort on an unbounded key.
	bool OrdersLikeDuckDBAsBytes() const;
	//! A char / varchar / nchar / nvarchar, not read through a cast, of a known collation unless it is UTF-8: the
	//! server can write its UTF-8 bytes (Utf8BytesSql). Past a UTF-8 one that takes UTF-8 collations (SQL Server
	//! 2019+, DmlCapabilities::utf8_collations) and a conversion per row.
	bool WritesUtf8Bytes() const;
	//! WritesUtf8Bytes for a bounded one: its UTF-8 bytes order as DuckDB orders strings, an ORDER BY key (#515).
	bool OrdersLikeDuckDBAsUtf8Bytes() const;
	//! The value DuckDB reads from the column, as its UTF-8 bytes (varbinary): a char(n) / nchar(n) trimmed, as it is
	//! read; a UTF-8 varchar / char as it is; any other through nvarchar and a UTF-8 collation -- a code page converts
	//! as the server reads it to DuckDB (spec 091's tables), a lone surrogate to U+FFFD as the reader decodes it.
	//! Sized from the column (n characters are at most 3n UTF-8 bytes), (max) only past 8000 bytes: through (max) the
	//! server spent 3 s of CPU on 2M rows of a varchar(20), sized 0.95 s (2025, spec 094 X6). Varbinary pads the
	//! shorter value with zero bytes, so values that differ only in trailing NULs compare equal.
	string Utf8BytesSql(const string &column_sql) const;
	//! The most bytes of Utf8BytesSql's value (of a UTF-8 varchar's own bytes too); past every bound for a MAX column.
	idx_t Utf8BytesLength() const;
	//! A fixed-length string, `char(n)` / `nchar(n)`: stored blank-padded to its length and read trimmed, so what the
	//! server matches against it (LIKE) is the padded value, not the one DuckDB reads (#653).
	bool IsBlankPadded() const;

	// Map SQL Server type to DuckDB LogicalType
	//! Spec 060: the type to REPORT for this column — MSSQL_VARCHAR(n) /
	//! MSSQL_NVARCHAR(n) where the column is a bounded character one, and plain
	//! `duckdb_type` otherwise. Values are ordinary DuckDB strings either way;
	//! the annotation exists so a target created from this column inherits its
	//! declared type instead of becoming nvarchar(max). Gated by
	//! mssql_catalog_native_types at the point the table entry is built.
	LogicalType NativeDuckDBType() const;

	//! Spec 102 D6: what a list of columns keeps on the heap.
	static idx_t MemoryBytes(const vector<MSSQLColumnInfo> &columns);

	//! Spec 103 D9: a decimal / numeric column's precision and scale as the server's catalog gives them, checked before
	//! they are narrowed to a byte: DuckDB's DECIMAL of an impossible shape is an InternalException, which invalidates
	//! the instance. Any other type passes. `table` may be empty.
	static void RequireDecimalShape(const string &sql_type_name, int64_t precision, int64_t scale, const string &column,
									const string &table = string());

	static LogicalType MapSQLServerTypeToDuckDB(const string &sql_type_name, int16_t max_length, uint8_t precision,
												uint8_t scale, MSSQLDatetime2Read datetime2_read);

	// The two spatial CLR UDTs, by name. ONE predicate, because several things key
	// on the same pair and they have to agree: the type map answers GEOMETRY from
	// it, `IsKnownSQLServerType` admits them from it, IsSpatial() keeps them out of
	// keys and the 079 writer from it, and the DML literal renderer decides from it
	// whether to wrap a value in the server's WKB reader. If the routing and the
	// rendering ever disagreed the failure would be silent in one direction
	// (WKB sent as text on the bulk wire) and a server error in the other.
	static bool IsSpatialType(const string &sql_type_name);

	// Check if SQL Server type is natively supported (has explicit mapping or TDS-level support).
	// The type list behind ReadFormFor (and COPY's BulkWireCanCarry). ComparisonDiffersFor and
	// BulkWireTakesType name their own types, so a type that becomes decodable changes the read
	// form and nothing else (#296, #514; spec 093 D2, review of #557).
	static bool IsKnownSQLServerType(const string &sql_type_name);

	//! Spec 093 D2: the read form of a column of this type.
	static MSSQLReadForm ReadFormFor(const string &sql_type_name);
	//! Spec 093 D2: whether the server compares, orders or keys this type unlike DuckDB's read of it.
	static bool ComparisonDiffersFor(const string &sql_type_name);
	//! Spec 093 D2: whether an INSERT may send a column of this type on the bulk wire. A type joins
	//! it in its own write PR (spec 093 T2, T6), measured first.
	static bool BulkWireTakesType(const string &sql_type_name);

	// Check if type is a text type that has collation
	static bool IsTextType(const string &sql_type_name);

	// Check if type is Unicode (NVARCHAR, NCHAR, NTEXT)
	static bool IsUnicodeType(const string &sql_type_name);

	//! The T-SQL expression that reads this column so its bytes are decodable.
	//!
	//! Four rewrites, and the point of having ONE function for them is that two
	//! lists need them and used to carry different subsets. The table scan's
	//! SELECT list is one; the other is the `OUTPUT INSERTED` list of an
	//! `INSERT … RETURNING`, which carries every column of the table because
	//! DuckDB's RETURNING projection sits above the operator and expects the
	//! table's full width — so one undecodable column fails a statement that
	//! never mentioned it. When OUTPUT copied only two of the four, a `text`
	//! value still failed the whole INSERT with `Unsupported type in RowReader:
	//! TEXT` while the very same column read fine through a SELECT.
	//!
	//!   - spatial UDTs are read bare since spec 093 T5: the wire carries the
	//!     MS-SSCLRT bytes, decoded on the client (codec/clr/ssclrt_wkb.hpp);
	//!   - `ntext` -> `NVARCHAR(MAX)`, `image` -> `VARBINARY(MAX)`: the per-value
	//!     decoders have no arm for their wire tokens;
	//!   - a type with no decodable wire form at all (a user CLR UDT) ->
	//!     `NVARCHAR(MAX)`; sql_variant and hierarchyid are decoded on the
	//!     client (spec 093 T1, T4) and read bare;
	//!   - a non-UTF-8 CHAR/VARCHAR/TEXT -> `NVARCHAR(n)`, because a DuckDB
	//!     VARCHAR is UTF-8 by contract, unless the client transcodes it
	//!     (`client_transcode` below).
	//!
	//! Every flag it needs is a pure function of the type name and the
	//! collation, which is why it takes those rather than an MSSQLColumnInfo:
	//! the INSERT path holds an MSSQLInsertColumn and would otherwise have to
	//! grow a copy of this logic, which is exactly what went wrong.
	//!
	//! @param client_transcode the catalog's mssql_client_transcode (spec 092 D4):
	//!                  a char / varchar under a single-byte page is then read as
	//!                  itself and transcoded on the client (ClientTranscodedPage).
	//!                  No default: a caller must not keep the cast by forgetting it.
	//! @param qualifier prefix for the column REFERENCE, e.g. `"INSERTED."`.
	//!                  The alias is never qualified, so the result always comes
	//!                  back under the column's own name.
	//! @param alias    the name the column comes back under; empty = its own.
	//!                  Spec 079's writer passes a SELECT-list alias.
	//! @param utf8_on_wire the connection was granted UTF8SUPPORT, so a UTF-8
	//!                  char(n) arrives as itself (BIGCHAR) and is trimmed by
	//!                  the codec. False -- the default, right on any
	//!                  connection -- reads it as NCHAR(n) (issue #405).
	static string BuildReadExpression(const string &col_name, const string &sql_type_name, int16_t max_length,
									  const string &collation_name, bool convert_varchar_max, bool client_transcode,
									  const string &qualifier = "", const string &alias = "",
									  bool utf8_on_wire = false);

	//! The code page a column's bare read is transcoded from on the client, or
	//! nullptr when the read expression keeps the server's cast (spec 092 D1, D10):
	//! the catalog does not transcode, the type is not char / varchar (`text` keeps
	//! its cast, D1), the collation names no table, or the page is double-byte. A
	//! pure function of the type, the collation name and the flag, so a caller
	//! holding an MSSQLInsertColumn needs no page of its own (D5).
	static const mssql::codec::code_page::tables::CodePageTable *ClientTranscodedPage(const string &sql_type_name,
																					  const string &collation_name,
																					  bool client_transcode);

	//! A RETURNING column, as `OUTPUT … INTO <table>` writes it and as the
	//! `SELECT … INTO` that creates that table types it. It is the read
	//! expression, with two exceptions:
	//! - a `rowversion` is cast to `binary(8)`: an OUTPUT cannot write into a
	//!   `timestamp` column, and SELECT INTO would make one;
	//! - a `char(n)` read as NCHAR(n) is a trimmed NVARCHAR instead, because
	//!   NCHAR(n) doubles its fixed width past the 8060-byte row. One read bare
	//!   (spec 092) has the source's own width and comes through as it is.
	//! Shared by INSERT … RETURNING (#471) and the staged UPDATE / DELETE …
	//! RETURNING (spec 080 PR 2b).
	static string BuildReturningExpression(const string &col_name, const string &sql_type_name, int16_t max_length,
										   const string &collation_name, bool convert_varchar_max,
										   bool client_transcode, const string &qualifier, const string &alias = "");
};

}  // namespace duckdb
