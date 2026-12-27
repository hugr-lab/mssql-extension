//===----------------------------------------------------------------------===//
// codec/clr/spatial_codec.hpp
//
// Spec 093 T5 (D6): a geometry / geography column (UDT 0xF0, PLP) read bare and decoded on the client
// (ssclrt_wkb.hpp) into ISO WKB -- no `.STAsBinary()` on the server, Z and M kept:
//   - into a GEOMETRY vector (geometry_as 'geometry'): a curve or FullGlobe, which a GEOMETRY cannot hold,
//     is NULL, and its reader logs one WARNING for the column (mssql::LogSpatialNotes: the result stream,
//     INSERT ... RETURNING);
//   - into a BLOB vector (geometry_as 'wkb'): the WKB, the curves in their ISO forms;
//   - geometry_as 'native' never comes here: the stored bytes are the binary kernel's.
// A value that is not MS-SSCLRT is NULL too, never a read past it and never an error: one value that
// cannot be read does not fail the scan of its table (owner, 2026-11-20). Both are counted in
// SpatialColumnNotes, from which the reader logs one WARNING a column for each.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <vector>

#include "codec/clr/ssclrt_wkb.hpp"
#include "codec/clr/ssclrt_write.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/vector.hpp"
#include "mssql_memory_hook.hpp"

namespace duckdb {
namespace tds {
struct ColumnMetadata;
}
namespace mssql {
struct BCPColumnMetadata;
}
namespace mssql {
namespace codec {
namespace staging {
struct ColumnStaging;
}
namespace spatial {

class SpatialValidator;

//! The values of a column the kernel read as NULL, for the stream's WARNINGs.
struct SpatialColumnNotes {
	//! A curve, a FullGlobe or collections nested past 15, into a GEOMETRY.
	idx_t not_geometry = 0;
	//! Bytes that are not an MS-SSCLRT value (truncated, a bad figure, shape or segment, ...).
	idx_t malformed = 0;
	//! The first malformed value's status, for the WARNING.
	ssclrt::SpatialStatus first_malformed = ssclrt::SpatialStatus::Ok;
};

//! A chunk's staged values (the assembled PLP bytes) into `out`, GEOMETRY or BLOB: each value sized, then
//! its WKB written straight into the vector's string heap, one decoder (and its arrays' capacity) for the
//! column-chunk, no copy. A value it cannot read -- malformed, a WKB past 4 GiB, or under GEOMETRY one a
//! GEOMETRY cannot hold -- is set NULL in `out` and counted in `notes`. NULL rows are left to
//! PublishStagedValidity.
void DecodeChunkFromStaging(const staging::ColumnStaging &st, idx_t count, const tds::ColumnMetadata &meta, Vector &out,
							SpatialColumnNotes *notes);
//! One value, for the per-value path (TypeConverter::ConvertValue) and the constant one; NULL and counted
//! as above.
void DecodeFromTds(const std::vector<uint8_t> &bytes, const tds::ColumnMetadata &meta, Vector &out, idx_t row,
				   SpatialColumnNotes *notes);

//! Spec 093 T6 (D6 § Write): the SRID SQL Server stores for a value of a GEOMETRY type's CRS -- `EPSG:n` n,
//! `OGC:CRS84` 4326, `OGC:CRS83` 4269, `OGC:CRS27` 4267, an SRID-typed one its number. NoCrs for a type without
//! one (the caller's default: 0 for geometry, 4326 for geography); Unknown, with the definition in `why`, for one
//! that names no EPSG code (a PROJJSON / WKT2 definition): the writer refuses it by name.
enum class SridAnswer : uint8_t { NoCrs, Known, Unknown };
SridAnswer SridOfType(const LogicalType &type, uint32_t &srid, std::string &why);
//! A column's SRID from its type's CRS, `fallback` for a type with none; a CRS that names no SRID refused by name
//! (the one wording for every path).
uint32_t ColumnSridOf(const LogicalType &type, uint32_t fallback, const std::string &column);
//! The same for a CRS's definition text (`EPSG:3857`, `OGC:CRS84`, `4326`).
SridAnswer SridOfCrs(const std::string &definition, uint32_t &srid);

//! Spec 093 T6: a spatial column of the bulk wire planned -- each value parsed once by the write kernel, its record
//! kept -- and then written by the cursor straight into the wire buffer (as string::PlanColumn / ScatterVarBlock).
struct SpatialColumnPlan {
	ssclrt::SsclrtEncoder encoder;
	std::vector<ssclrt::SsclrtEncoder::Record> records;
	//! spatial_validate's verdict by row (empty when off).
	std::vector<bool> verdicts;
	Vector verdict_vector{LogicalType::BOOLEAN};
	bool geography = false;
	bool native = false;
	uint32_t srid = 0;
};
//! Parse rows [0, count) of `fmt` (a GEOMETRY, or a BLOB of WKB; with `native`, a BLOB of stored bytes, taken as
//! they are) into `plan`, and each row's wire bytes, PLP framing included, into `wire`. A value the encoder refuses
//! throws, naming `column`.
void PlanColumn(const UnifiedVectorFormat &fmt, idx_t count, const LogicalType &source, uint32_t srid, bool geography,
				bool native, const std::string &column, SpatialColumnPlan &plan, duckdb::vector<uint32_t> &wire);
//! spatial_validate: `validator`'s verdict for each of the column's `count` values (a GEOMETRY source; a BLOB of
//! WKB or of stored bytes is not checked), kept in `plan` for the scatter.
void ValidateColumn(const SpatialValidator &validator, Vector &source, idx_t count, SpatialColumnPlan &plan);
//! Rows [r0, rend) at their cursors: the PLP frame and the bytes, written in place.
void ScatterBlock(uint8_t *dst, size_t *cursor, idx_t r0, idx_t rend, const UnifiedVectorFormat &fmt,
				  const SpatialColumnPlan &plan, const duckdb::vector<uint32_t> &wire, const std::string &column);
//! One row, for the row path (the chunk went row-major for another column's sake).
void EncodeToBcp(Vector &in, const UnifiedVectorFormat &fmt, idx_t row, const mssql::BCPColumnMetadata &col,
				 HookedBuffer &buf);

}  // namespace spatial
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
