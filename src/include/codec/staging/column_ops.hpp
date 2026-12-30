//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// codec/staging/column_ops.hpp
//
// Per-column dispatch resolution for the staged read path (spec 055 D4).
//
// Resolved ONCE per column after COLMETADATA, so the per-value path carries no
// type dispatch at all — today's `TypeConverter::ConvertValue` runs a switch
// over the TDS type for every cell (type_converter.cpp:263-345). Same shape as
// the shipped write-path W2 (`BCPRowEncoder::ResolveEncoder`).
//===----------------------------------------------------------------------===//

#pragma once

#include "codec/staging/column_staging.hpp"
#include "duckdb/common/types.hpp"
#include "tds/tds_column_metadata.hpp"

namespace duckdb {
namespace mssql {
namespace codec {
namespace staging {

//! The single per-value dispatch of the staged row walk.
//!
//! Wire framing and destination handling are FUSED into one selector rather than
//! kept as two nested switches. Both are column-invariant, so either way the
//! predictor is right every time — but two switches mean two indirect jumps per
//! value, and the whole per-value budget is a couple of nanoseconds.
//!
//! The prefix in the name is the framing:
//!   Raw — the value has no length prefix (TDS's non-nullable fixed types).
//!   P1  — one length byte, 0 meaning NULL (the *N nullable variants).
//! The suffix is the width in bytes.
//!
//! Values are positional on purpose and deliberately NOT written out: Convert
//! and Skip must stay last (see below), and every new staging arm otherwise
//! renumbers them for no reason.
enum class AppendArm : uint8_t {
	RawDirect1,
	RawDirect2,
	RawDirect4,
	RawDirect8,
	P1Direct1,
	P1Direct2,
	P1Direct4,
	P1Direct8,
	//! P2 — two length bytes, 0xFFFF meaning NULL: TDS's variable-length forms.
	//! Staged raw into the column buffer and decoded in one batch at finalize
	//! (spec 055 D5). Only UTF-16 string columns take this arm today.
	P2StageString,
	//! Same framing, but the wire bytes ARE the value: VARBINARY needs no
	//! conversion, only one allocation and one copy for the whole column.
	P2StageBinary,
	//! Fixed-width value staged for a batch kernel, with (P1) and without (Raw) a
	//! one-byte length prefix. The width lives in ColumnOps::stride and the
	//! kernel is chosen at finalize from the column's TDS type — both are
	//! column-invariant, so the row loop carries neither.
	P1StageFixed,
	RawStageFixed,
	//! MAX-typed columns (NVARCHAR(MAX), VARCHAR(MAX), VARBINARY(MAX), XML). The
	//! value arrives as a chunk list, possibly with its total length declared
	//! UNKNOWN, so it is assembled incrementally into the same Var slot the
	//! non-MAX forms use — and finalizes through the very same kernels.
	PlpStageString,
	PlpStageBinary,
	//! The pre-2005 LOBs (TEXT, NTEXT, IMAGE). Their row framing is unlike any
	//! other — a text pointer and a timestamp ahead of a 4-byte length — but the
	//! bytes behind it are ordinary, so they stage into the same Var slot and
	//! finalize through the same two kernels.
	LobStageString,
	LobStageBinary,
	//! DECIMAL/NUMERIC. Its own arm because it is the one fixed-width family
	//! whose wire value may legitimately be SHORTER than the declared width;
	//! the append zero-extends instead of rejecting it.
	P1StageDecimal,
	//! SQL_VARIANT (spec 093 T1): a four-byte length, 0 meaning NULL, then the
	//! value's envelope (base type, properties, value), staged as it is and
	//! written as a VARIANT at finalize.
	P4StageVariant,
	//! The wire type has no staged framing at all, so no value of it can be read.
	//! TEXT/NTEXT/IMAGE via raw mssql_scan and UDT land here; the
	//! shipped row reader cannot decode them either. It throws when a value
	//! ARRIVES rather than at column resolution, so a query that selects such a
	//! column but returns no rows keeps succeeding, as it does today.
	//!
	//! Ordered AFTER every staging arm: "does this column stage?" is one
	//! comparison.
	Unsupported,
	//! Parsed for its length only; the value is discarded. Columns the query does
	//! not project (COUNT(*), a narrower output chunk) still have to be walked to
	//! find where the next column starts.
	Skip
};

//! Which batch kernel publishes a staged column into its output vector.
//!
//! Resolved once per column, alongside the append arm, so finalize is a switch
//! on one column-invariant value rather than a chain of tests over the arm and
//! the TDS type re-run for every column of every chunk.
//!
//! Every entry but Text and None names a type family, and the kernel it names is
//! that family's `DecodeChunkFromStaging` in `src/codec/<family>_codec.cpp` —
//! the same module that owns the family's per-value decode, its BCP encode and
//! its literal rendering (spec 045). There is no second home for decode logic.
//! (CodePage's is `src/codec/code_page/code_page_codec.cpp`, spec 092 D2.)
enum class FinalizeKernel : uint8_t {
	//! Nothing to do: the values were written straight into the output vector
	//! (direct write), or the column is skipped, or no value of it can be read.
	//! Validity is still published, by the stager itself.
	None = 0,
	String,
	Binary,
	Uuid,
	Decimal,
	Money,
	Datetime,
	//! The catalog type and the wire type diverge (issue #89): each value is
	//! rendered as text. The one kernel that is not a family batch decode.
	Text,
	//! Spec 092: a CHAR / VARCHAR / TEXT column transcoded from its code page.
	CodePage,
	//! Spec 093 T1: a SQL_VARIANT column, each value written as a VARIANT
	//! (`src/codec/variant/variant_codec.cpp`).
	Variant,
	//! Spec 093 T5: a geometry / geography column (UDT, PLP) into GEOMETRY or
	//! BLOB, each value its ISO WKB (`src/codec/clr/spatial_codec.cpp`).
	Spatial,
	//! Spec 093 T4: a hierarchyid column (UDT, PLP) into VARCHAR, each value
	//! its ToString() text (`src/codec/clr/hierarchyid_codec.cpp`).
	HierarchyId,
	//! Spec 093 T3: a vector column into FLOAT[n], from VECTORTYPE bytes or the
	//! JSON text (`src/codec/sql_vector/vector_codec.cpp`).
	Vector,
	//! Spec 086 PR 6: a json column in its stored binary form (a backup's) into
	//! JSON or VARIANT (`src/codec/json/json_codec.cpp`).
	Json,
	//! Spec 086 PR 4: an xml column in its stored MS-BINXML form (a backup's) into
	//! a VARCHAR of the server's text (`src/codec/xml/xml_codec.cpp`).
	Xml
};

//! Number of FinalizeKernel values, for counter arrays.
static const uint8_t FINALIZE_KERNEL_COUNT = 15;
static_assert(FINALIZE_KERNEL_COUNT == static_cast<uint8_t>(FinalizeKernel::Xml) + 1,
			  "a new kernel must not index past the counter arrays");

//! Short lowercase name, for the debug counters.
const char *FinalizeKernelName(FinalizeKernel kernel);

//! Everything the staged path needs to know about one column, decided once.
struct ColumnOps {
	//! The per-value arm. Set by ResolveColumnOps; the caller downgrades it to
	//! Skip for columns it does not intend to fill.
	AppendArm arm = AppendArm::Unsupported;
	//! Which batch kernel publishes the column at the end of the chunk.
	FinalizeKernel kernel = FinalizeKernel::None;
	//! Which append arm the row reader uses for this column.
	StagingKind kind = StagingKind::Var;
	//! Bytes per value for Direct / Fixed; 0 for Var.
	uint32_t stride = 0;
	//! True when the wire bytes ARE the DuckDB representation, so the value can
	//! be stored into the output vector with no conversion whatsoever. This is
	//! the "direct-write bypass": no staging buffer, no finalize kernel.
	bool direct_write = false;
	//! The catalog-declared type and the type on the wire disagree — a view with
	//! an inline CAST does that (issue #89). The column still stages by its WIRE
	//! framing like any other; only the kernel changes, to one that renders each
	//! value as text. That rendering has no bulk primitive, but it is still one
	//! loop per column with the dispatch resolved once, and the row walk keeps a
	//! single shape.
	bool needs_value_fallback = false;
	//! Var only: the most bytes ONE value can occupy IN THE STAGING BUFFER, or 0
	//! when the type has no bound (PLP / MAX). Bounds the buffer's growth at a
	//! chunk's provable worst case, so a narrow column stops resizing there.
	//!
	//! Buffer cost, not wire size: a delimited string column stages a U+0000
	//! after every value, and those two bytes are as real as the value's own.
	uint32_t max_value_bytes = 0;
	//! Spec 093 T3: a vector column read into FLOAT[n]: the arm stages its bytes (VECTORTYPE) or its text
	//! (the JSON form), and the Vector kernel publishes them.
	bool vector_kernel = false;
};

//! Resolve a column.
//!
//! `target_type` is the type of the vector the values will land in, which is NOT
//! always what the wire metadata implies: the scan can CAST (spec 026 VARCHAR ->
//! NVARCHAR) and views can diverge (issue #89). When they disagree the column is
//! marked `needs_value_fallback` and never takes a direct or batch path, so a
//! divergence degrades to today's behaviour instead of writing wrong bytes into
//! a vector of a different physical type.
ColumnOps ResolveColumnOps(const tds::ColumnMetadata &column, const LogicalType &target_type);

//! Refuse, by name, a column whose wire type the target's type cannot hold: the catalog's entry is stale, or a view
//! casts the column (issue #554). `what` names the statement, empty for a scan.
[[noreturn]] void ThrowTypeDivergence(const tds::ColumnMetadata &column, const LogicalType &target_type,
									  const std::string &what = std::string());

//! Spec 103 D1: may the per-value path (TypeConverter::ConvertValue) write `column` into a vector of `target_type`?
//! Throws ThrowTypeDivergence's error if not. Asked once per result set, before its first row: the decoders write
//! at the wire's width and never look at the vector's type. The rule is ResolveAppend's.
void RequireWritableTarget(const tds::ColumnMetadata &column, const LogicalType &target_type,
						   const std::string &what = std::string());

}  // namespace staging
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
