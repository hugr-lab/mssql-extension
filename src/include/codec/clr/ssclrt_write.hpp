//===----------------------------------------------------------------------===//
// codec/clr/ssclrt_write.hpp
//
// Spec 093 T6 (D6 § Write, DQ-51): a DuckDB GEOMETRY value's ISO WKB as the MS-SSCLRT bytes SQL Server stores
// for a `geometry` / `geography` value -- the inverse of ssclrt_wkb's ToWkb, for spatial_write 'client', which
// sends them as the column's value on the bulk wire and inside CAST(0x… AS geometry) on the statement path.
// DuckDB-free (D1), so the fuzz harness links it alone.
//
// The bytes are version 1 (a DuckDB GEOMETRY holds no curve), laid out as the server lays them (G1): the header
// (u32 SRID, u8 version, u8 properties), then one point or a line of two (P, L), or the points, every Z, every
// M, the figures (exterior ring 2, interior ring 0, a line or a point 1) and the shapes in depth-first order (a
// collection's first figure the first of its subtree, -1 when the subtree has none; an EMPTY leaf -1). A
// geography point is latitude first (G3); a NaN Z / M is the server's NaN 0xFFF8…; -0 is 0.
//
// What the server cannot compute on the bulk wire, the encoder decides (G4: the server never recomputes it), by
// simple checks, as GDAL's driver does without GEOS (G8): V 0 for a line with fewer than two points differing in
// X / Y, or a polygon ring with fewer than three distinct points or all of them collinear (an exact orientation
// predicate) -- the server's own answer for those --, else 1; a ring not closed or of fewer than four points is
// refused (the bulk load would fail on it). H never: a geography's rings are oriented so the polygon is the
// smaller one (an exterior ring counterclockwise, a hole clockwise, by signed area in longitude / latitude, as
// GDAL does). spatial_validate adds GEOS's verdict to V for the values that hold a line or a polygon (DQ-51).
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace duckdb {
namespace mssql {
namespace codec {
namespace ssclrt {

enum class EncodeStatus : uint8_t {
	Ok,
	//! The WKB ends before its parts do, or has bytes after them.
	Malformed,
	//! A type other than ISO 1 - 7 with 1000 / 2000 / 3000 for Z / M / ZM (EWKB's flags included).
	UnknownType,
	//! A member of another dimension than its collection, or of a type its MULTI* cannot hold, or an empty ring.
	BadMember,
	//! Collections nested deeper than MAX_WRITE_DEPTH.
	TooDeep,
	//! An infinite or NaN X / Y, but for a POINT EMPTY's.
	NotFinite,
	//! A geography latitude outside -90 .. 90.
	LatitudeOutOfRange,
	//! A geography edge between antipodal points (G8: the server refuses an edge of 180°).
	Antipodal,
	//! A polygon ring whose last point is not its first in X / Y (the server refuses it, 6522 / 24119).
	OpenRing,
	//! A polygon ring of fewer than four points (STGeomFromWKB refuses it, 24118).
	ShortRing,
	//! More points, figures or shapes than the format's 32-bit counts, or bytes than a value may take.
	TooLarge,
};

//! A few words for an error message.
const char *DescribeEncodeStatus(EncodeStatus status);

//! Collections nest no deeper than this in a value the encoder takes (DuckDB's GEOMETRY reads 15).
constexpr uint32_t MAX_WRITE_DEPTH = 64;

//! One value at a time, for a column's kernel: Read parses a value's WKB and decides its V, Size says its
//! bytes, Write puts them where the caller says. The arrays are kept from one value to the next (cleared, their
//! capacity kept), so a column allocates nothing per value once it has met its widest.
class SsclrtEncoder {
public:
	//! Parse the WKB (borrowed only for the call). `geography`: latitude first, rings oriented, the geography
	//! checks.
	EncodeStatus Read(const uint8_t *wkb, size_t size, bool geography);
	//! The bytes of the value Read last answered Ok for.
	size_t Size() const;
	//! V by the encoder's checks.
	bool Valid() const {
		return valid_;
	}
	//! Holds a line or a polygon: what spatial_validate asks GEOS about (DQ-51).
	bool HoldsLinework() const {
		return linework_;
	}
	//! Its bytes, Size() of them at `dst`, with `srid` and V = `valid`.
	void Write(uint8_t *dst, uint32_t srid, bool valid) const;

private:
	struct Figure {
		uint8_t attribute;
		uint32_t first_point;
	};
	struct Shape {
		int32_t parent;
		int32_t first_figure;
		uint8_t type;
	};
	EncodeStatus ReadGeometry(const uint8_t *&p, const uint8_t *end, int32_t parent, uint32_t depth,
							  uint8_t expected_type);
	EncodeStatus ReadPoints(const uint8_t *&p, const uint8_t *end, bool little, uint32_t count);
	EncodeStatus Ring(uint32_t first, uint32_t count, bool exterior);
	void Line(uint32_t first, uint32_t count);
	EncodeStatus CheckGeography() const;
	void Reverse(uint32_t first, uint32_t count);

	bool geography_ = false;
	bool z_ = false;
	bool m_ = false;
	uint32_t dims_ = 2;
	bool valid_ = true;
	bool linework_ = false;
	//! A lone non-empty POINT (P) or a lone LINESTRING of two points (L).
	bool single_point_ = false;
	bool single_line_ = false;
	std::vector<double> x_, y_, z_values_, m_values_;
	std::vector<Figure> figures_;
	std::vector<Shape> shapes_;
};

//! The orientation of c against the line a -> b, exactly: > 0 counterclockwise, < 0 clockwise, 0 collinear
//! (Shewchuk's adaptive orient2d).
double Orient2D(double ax, double ay, double bx, double by, double cx, double cy);

}  // namespace ssclrt
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
