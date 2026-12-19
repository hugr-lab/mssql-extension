#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "tds_types.hpp"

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

namespace tds {

//! What a geometry / geography column is read as (spec 093 T5, D6; the `geometry_as` ATTACH option, fixed
//! per catalog): a GEOMETRY of the ISO WKB the client decodes, the curves and FullGlobe NULL with a
//! WARNING (`'geometry'`); a BLOB of that WKB, the curves included (`'wkb'`); a BLOB of the MS-SSCLRT bytes
//! as stored (`'native'`).
enum class GeometryAs : uint8_t { Geometry, Wkb, Native };

//===----------------------------------------------------------------------===//
// ColumnMetadata - Describes a single result column from COLMETADATA token
//===----------------------------------------------------------------------===//

// Every scalar starts at 0 (spec 093 T4): one default-constructed in a loop took the previous
// iteration's type_id from the stack, and the describe read a stale 0xF0 as a user CLR type.
struct ColumnMetadata {
	std::string name;		  // Column name (UTF-8)
	uint8_t type_id = 0;	  // TDS type identifier
	uint16_t max_length = 0;  // Maximum length for variable types
	uint8_t precision = 0;	  // Precision for DECIMAL/NUMERIC
	uint8_t scale = 0;		  // Scale for DECIMAL/NUMERIC or TIME
	uint32_t collation = 0;	  // Collation LCID + flags: the first 4 of the 5 wire bytes
	// The 5th collation byte, previously parsed and thrown away. It is the
	// SortId, and for the SQL_* collations it is what names the CODE PAGE --
	// the first four carry LCID and flags only, so without it a message about
	// a collation cannot say which one it met (issue #224, from @oluies' #305).
	uint8_t collation_sort_id = 0;
	uint16_t flags = 0;	 // Column flags (nullable, identity, etc.)
	// The code page this column's bytes are transcoded from (spec 092 D2), or
	// nullptr: read them verbatim. Set once per column by the stream, after
	// COLMETADATA and only when its catalog transcodes, so no decoder looks a page
	// up. The parser leaves it null: the TDS layer does not link the codec module.
	const mssql::codec::code_page::tables::CodePageTable *code_page = nullptr;
	// A UDT column's (0xF0) UDT_INFO (spec 093 G2): the schema and name of its type -- `sys` and
	// geometry / geography / hierarchyid for the system CLR types -- with MAX_BYTE_SIZE in max_length
	// (0xFFFF for the spatial types, 892 for hierarchyid). Empty for every other type.
	std::string udt_schema;
	std::string udt_type_name;
	// How a geometry / geography column is read (spec 093 T5): the catalog's geometry_as, set once per
	// column by whoever reads its COLMETADATA for a catalog (the stream, the describe, the RETURNING
	// parser), before its type is asked. The parser leaves the default.
	GeometryAs geometry_as = GeometryAs::Geometry;
	// A sql_variant column's values as a record stores them (a backup's, spec 093 T8b: SplitDiskVariant),
	// not a TDS row's envelope. Set by the backup reader only.
	bool variant_disk_form = false;
	// A json column's values in their stored binary form (spec 086 PR 6, codec/json): a backup's record. The
	// server sends a json column as varchar(max) text, JSONSUPPORT granted or not (J1). Set by the backup
	// reader only, on a BIGVARBINARY PLP column whose target is JSON or VARIANT.
	bool json_disk_form = false;
	//! Spec 086 PR 4: an xml column's stored MS-BINXML form (a backup's record), decoded by the Xml kernel into the
	//! server's text.
	bool xml_disk_form = false;

	//! COLMETADATA's UserType (4 bytes), kept since spec 093 T3: VECTOR_USER_TYPE marks a vector column
	//! in every form it streams, the JSON text included (measured V1).
	uint32_t user_type = 0;
	//! A VECTORTYPE (0xF5) column's element type, VECTOR_ELEMENT_FLOAT32 / _FLOAT16; its dimensions are
	//! (max_length - 8) / element size.
	uint8_t vector_element_type = 0;

	//! A vector column streamed as VECTORTYPE (spec 093 D4).
	bool IsVectorWire() const {
		return type_id == TDS_TYPE_VECTOR;
	}
	//! A vector column streamed as its JSON text: varchar(max) / nvarchar(max) carrying UserType 255 --
	//! a float16 column under VECTORSUPPORT version 1, any vector on a session without the feature.
	bool IsVectorText() const {
		return user_type == VECTOR_USER_TYPE && (type_id == TDS_TYPE_BIGVARCHAR || type_id == TDS_TYPE_NVARCHAR);
	}
	//! The dimensions of a VECTORTYPE column (the COLMETADATA parse checked them: CheckVector).
	uint16_t VectorDimensions() const {
		return static_cast<uint16_t>((max_length - VECTOR_HEADER_BYTES) / VectorElementBytes(vector_element_type));
	}

	//! A UDT column of the system CLR type hierarchyid (spec 093 T4: decoded on the client).
	bool IsHierarchyIdUdt() const {
		return type_id == TDS_TYPE_UDT && udt_schema == "sys" && udt_type_name == "hierarchyid";
	}
	//! A UDT column of geometry / geography (spec 093 T5: decoded on the client).
	bool IsSpatialUdt() const {
		return type_id == TDS_TYPE_UDT && udt_schema == "sys" &&
			   (udt_type_name == "geometry" || udt_type_name == "geography");
	}
	//! A UDT column of geography: its points are stored latitude first (G3), its type GEOMETRY('OGC:CRS84').
	bool IsGeographyUdt() const {
		return type_id == TDS_TYPE_UDT && udt_schema == "sys" && udt_type_name == "geography";
	}
	//! A user CLR type (not one of the three system ones): its bytes are opaque, a BLOB (spec 093 T4).
	bool IsUserClrUdt() const {
		return type_id == TDS_TYPE_UDT && !IsHierarchyIdUdt() && !IsSpatialUdt();
	}

	// Derived properties
	bool IsNullable() const {
		return (flags & COL_FLAG_NULLABLE) != 0;
	}
	bool IsIdentity() const {
		return (flags & COL_FLAG_IDENTITY) != 0;
	}
	bool IsComputed() const {
		return (flags & COL_FLAG_COMPUTED) != 0;
	}

	//! True when this column's collation names a UTF-8 code page, so its bytes
	//! are already what a DuckDB VARCHAR requires.
	//!
	//! MS-TDS 2.2.5.1.2 packs the collation as 20 bits of LCID, 8 bits of
	//! flags, 4 bits of version, then the SortId byte. `collation` holds the
	//! first four bytes, so the flags occupy bits 20-27 and fUTF8 -- 0x40
	//! within them -- lands at 0x04000000 in the word.
	//!
	//! Verified against a live SQL Server 2025 rather than read off the spec,
	//! by dumping the COLMETADATA bytes for known collations:
	//!
	//!     Latin1_General_100_CI_AS_SC_UTF8   0x24D00409   set
	//!     Latin1_General_100_BIN2_UTF8       0x26000409   set
	//!     Latin1_General_CI_AS      (cp1252) 0x00D00409   clear
	//!     Cyrillic_General_CI_AS    (cp1251) 0x00D00419   clear
	//!
	//! Each decodes without remainder (CI -> fIgnoreCase, AS -> fIgnoreAccent
	//! clear, BIN2 -> fBinary2), and it degrades correctly on older servers:
	//! UTF-8 collations are SQL Server 2019+, so the bit is never set before
	//! that. Note that the installation default SQL_Latin1_General_CP1_CI_AS is
	//! CP1252 -- a legacy code page is the majority case, not an edge case.
	bool IsUtf8Collation() const {
		return (collation & 0x04000000u) != 0;
	}

	//! True for the single-byte text types: CHAR, VARCHAR and the deprecated
	//! TEXT. Their bytes arrive in the column's code page and land in a DuckDB
	//! VARCHAR, which is UTF-8 by contract -- so these are the columns whose
	//! collation decides what has to happen to them. NCHAR / NVARCHAR / NTEXT
	//! are UTF-16 on the wire and always transcoded; BINARY / VARBINARY / IMAGE
	//! are copied verbatim too but land in a BLOB, where arbitrary bytes are
	//! the point.
	bool IsSingleByteTextColumn() const {
		return type_id == TDS_TYPE_BIGCHAR || type_id == TDS_TYPE_BIGVARCHAR || type_id == TDS_TYPE_TEXT;
	}

	// Get human-readable type name for error messages
	std::string GetTypeName() const;
	//! Issue #554: the type as T-SQL names it, for a message a user compares with sys.columns: a nullable form by
	//! its length (INTN 8 is bigint, DATETIMEN 8 datetime), a scaled type with its scale, a decimal with its
	//! precision and scale, a CLR type by its name; else GetTypeName() lower-cased. The wire's own names (INTN,
	//! DATETIMEN) say nothing to a user.
	std::string GetSqlTypeName() const;

	// Check if this is a variable-length type
	bool IsVariableLength() const;

	// Check if this is a nullable variant (INTN, FLOATN, etc.)
	bool IsNullableVariant() const;

	// Check if this is a PLP (Partially Length-Prefixed) type (MAX types)
	// MAX types have max_length == 0xFFFF and use chunked encoding
	bool IsPLPType() const;

	// Get the fixed size for fixed-length types (0 for variable)
	size_t GetFixedSize() const;
};

//===----------------------------------------------------------------------===//
// ColumnMetadataParser - Parse COLMETADATA token from TDS stream
//===----------------------------------------------------------------------===//

class ColumnMetadataParser {
public:
	// Parse COLMETADATA token and return column definitions
	// Returns true if parsing succeeded, false if more data needed
	// Throws on parse error
	static bool Parse(const uint8_t *data, size_t length, size_t &bytes_consumed, std::vector<ColumnMetadata> &columns);
};

// Spec 058 D1-alt. The skip walk's job per value is tiny — read a length
// prefix, bounds-check, advance — but SkipValue selects it by type_id PER
// VALUE (a ~30-case switch when this was measured, a table now). The wire has
// only four framing shapes, and which one a column uses is fixed at
// COLMETADATA, so the parser resolves each column to a form ONCE and the walk
// dispatches on a 2-bit form from a contiguous array instead. Measured before
// the change: the whole walk is 1.7–2.1 ns/value, ~13% of the entire
// client-side read of a cheap type (spec 058 §3a/T0e).
//
// SLOW keeps the legacy SkipValue/SkipValueNBC as the one implementation of
// the hard forms: PLP chunk lists, the TEXT/NTEXT/IMAGE text-pointer form and
// its MAX_LOB guard, and unknown types. Lives here (not in RowReader) so the
// parser can hold the resolved array without a header cycle — RowData lives in
// the parser's header, which RowReader needs.
enum class SkipForm : uint8_t { FIXED = 0, PREFIX1 = 1, PREFIX2 = 2, SLOW = 3 };

struct SkipDesc {
	SkipForm form;
	uint8_t width;	// FIXED: payload bytes; other forms: unused
};

//! Defined in tds_row_reader.cpp beside the legacy walk's framing table, which it mirrors.
SkipDesc ResolveSkipForm(const ColumnMetadata &col);

}  // namespace tds
}  // namespace duckdb
