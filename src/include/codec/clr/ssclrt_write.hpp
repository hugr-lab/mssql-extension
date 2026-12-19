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
// smaller one (an exterior ring counterclockwise, a hole clockwise, in longitude / latitude, decided as GDAL's
// isClockwise decides it: the turn at the lowest-rightmost vertex, else the signed area; a ring across the antimeridian
// with its longitudes unwrapped, each edge the short way round, #706; a ring round a pole once or on a pole by its
// smaller side on the sphere, the review of #720). A value with no point carries no Z / M flag, as
// the server stores it (#707). spatial_validate adds GEOS's
// verdict to V for the values that hold a line or a polygon (DQ-51).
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

//! A column's values, for the bulk wire's two passes (as a string column's plan and scatter): Add parses a value's
//! WKB -- its structure, and V's checks, which stop at the first point that decides them -- into a record and the
//! column's shared figure and shape arrays; Write copies a record's coordinates straight from the WKB into the output
//! (no array between: a 2D geometry figure is one pass over its doubles, -0 made 0 and the finiteness checked on the
//! way), and its figures and shapes after them. The WKB must outlive Write. Clear keeps the arrays' capacity, so a
//! column allocates nothing per value once it has met its widest chunk. Read / Size / Valid / Write are the one-value
//! form (the per-value path, the tests).
class SsclrtEncoder {
public:
	struct Figure {
		uint8_t attribute;
		uint32_t first_point;
		//! The figure's first point in the WKB, its point count, its byte order, and whether it is written
		//! backwards (a geography ring oriented).
		const uint8_t *source;
		uint32_t count;
		bool little;
		//! A point's (0), a line's (1) or a ring's (2): which of V's checks the write runs over it.
		uint8_t kind;
	};
	struct Shape {
		int32_t parent;
		int32_t first_figure;
		uint8_t type;
	};
	//! One value parsed: its figures and shapes in the column's arrays, what Write needs besides.
	struct Record {
		uint32_t figure_begin = 0;
		uint32_t figure_count = 0;
		uint32_t shape_begin = 0;
		uint32_t shape_count = 0;
		uint32_t point_count = 0;
		uint32_t size = 0;
		uint8_t dims = 2;
		bool z = false;
		bool m = false;
		bool linework = false;
		//! A lone non-empty POINT (P) or a lone LINESTRING of two points (L): its one figure here, not in the arrays.
		bool single_point = false;
		bool single_line = false;
		Figure single = {};
	};

	//! Start a column-chunk: `geography` for every value of it.
	void Clear(bool geography);
	//! Parse one more value; `record` is valid until the next Clear.
	EncodeStatus Add(const uint8_t *wkb, size_t size, Record &record);
	//! A record's bytes, record.size of them at `dst`, with `srid`; V is `verdict` (spatial_validate's, else true)
	//! and the encoder's own checks. Everything the coordinates decide is decided here, as they stream past once
	//! (Add reads the structure alone, so the plan touches a value's first bytes only): V's checks, a ring's closure
	//! (OpenRing), a non-finite coordinate (NotFinite), a geography latitude past 90 or an antipodal edge, a
	//! geography ring's orientation. On a status other than Ok `dst` is partly written, and the caller refuses the
	//! value.
	EncodeStatus Write(const Record &record, uint8_t *dst, uint32_t srid, bool verdict) const;

	//! The one-value form.
	EncodeStatus Read(const uint8_t *wkb, size_t size, bool geography) {
		Clear(geography);
		return Add(wkb, size, one_);
	}
	size_t Size() const {
		return one_.size;
	}
	//! V as the last Write set it.
	bool Valid() const {
		return last_valid_;
	}
	//! Holds a line or a polygon: what spatial_validate asks GEOS about (DQ-51).
	bool HoldsLinework() const {
		return one_.linework;
	}
	EncodeStatus Write(uint8_t *dst, uint32_t srid, bool verdict = true) const {
		return Write(one_, dst, srid, verdict);
	}

private:
	EncodeStatus ReadGeometry(Record &r, const uint8_t *&p, const uint8_t *end, int32_t parent, uint32_t depth,
							  uint8_t expected_type);
	//! A figure of `count` points at `p`, bounds-checked; `p` moves past them.
	EncodeStatus TakeFigure(Record &r, const uint8_t *&p, const uint8_t *end, bool little, uint32_t count,
							uint8_t attribute, uint8_t kind);
	//! V's checks of a line (two points differing in X / Y) and of a ring (closed, three distinct points not all
	//! collinear), stopping at the point that decides them; a ring's closure refuses (OpenRing).
	static bool LineHolds(const Figure &figure, uint32_t dims);
	struct RingExtremes {
		uint32_t low = 0;			// lowest Y, then highest X: GDAL's pivot, a vertex of the hull
		uint32_t high = 0;			// highest Y, then lowest X
		bool low_repeated = false;	// its point occurs twice (the closing point aside)
		//! An edge 180 degrees of longitude long or more: the ring crosses the antimeridian (#706), or runs over a
		//! pole.
		bool crosses = false;
		//! A vertex on a pole, where its longitude means nothing (the review of #720).
		bool pole = false;
	};
	//! A ring's extreme vertices, by value, over its points but the closing one.
	static RingExtremes Extremes(const Figure &figure, uint32_t dims);
	//! `extremes` given (a geography ring, which the kernel may reverse): collinearity decided against the ring's
	//! two extreme vertices, so the verdict is the points' and not their order's (an orientation predicate whose
	//! products underflow answers by its arguments). Else against the first two distinct points, stopping early.
	static EncodeStatus RingHolds(const Figure &figure, uint32_t dims, const RingExtremes *extremes, bool &holds);
	//! Whether a geography ring is written backwards: GDAL's orientation (isClockwise) -- the turn at its
	//! lowest-rightmost vertex, else its signed area, both decided from the points by value -- so the reversed
	//! ring's answer is the exact opposite and a ring written and read back is written again alike.
	//! A ring across the antimeridian (`extremes.crosses`) is decided with its longitudes unwrapped -- each edge the
	//! short way round, as the server draws it -- where the unwrapped ring closes (#706); a ring round a pole once, or
	//! on a pole, on the sphere (SphereSign; the review of #720). `on_sphere`: +1 when decided there and bounding an
	//! area (it holds, whatever the plane says), -1 when it winds round a pole more than once (it crosses itself), else
	//! 0 (the plane's V stands).
	bool Reversed(const Figure &figure, uint32_t dims, const RingExtremes &extremes, int &on_sphere) const;
	//! How UnwrappedSign decided: in the plane of unwrapped longitudes (`sign` set), or the ring is the sphere's to
	//! decide (round a pole once, an edge of exactly 180 degrees), or the plane of the stored longitudes' (a
	//! coordinate not finite: the write refuses it), or the ring winds round a pole more than once (Twice: it crosses
	//! itself, the plane's direction, V 0).
	enum class Unwrap : uint8_t { Decided, Sphere, Plane, Twice };
	//! The orientation sign of a ring across the antimeridian, its longitudes unwrapped from its first point.
	Unwrap UnwrappedSign(const Figure &figure, uint32_t dims, int &sign) const;
	//! +1 when the ring's smaller side on the sphere is on its left, -1 on its right, 0 at a hemisphere's area (or a
	//! coordinate not finite); exactly the opposite for the ring reversed. `bounds_area`: its smaller side is more than
	//! the computation's error (a spike through a pole is not).
	int SphereSign(const Figure &figure, uint32_t dims, bool &bounds_area) const;
	//! UnwrappedSign's / SphereSign's scratch given back past a bound (the largest ring would otherwise be held).
	void TrimScratch() const;
	//! The sign of a ring's signed area, as an exact expansion of the products (a product past the smallest double
	//! rounded, alike for the ring and its reverse).
	static int AreaSign(const Figure &figure, uint32_t dims);
	bool ReadSingle(Record &r, const uint8_t *wkb, size_t size) const;
	static double Coordinate(const Figure &figure, uint32_t dims, uint32_t point, uint32_t ordinate);

	bool geography_ = false;
	std::vector<Figure> figures_;
	std::vector<Shape> shapes_;
	Record one_;
	mutable bool last_valid_ = true;
	//! A ring's longitudes unwrapped across the antimeridian (UnwrappedSign), or its points as unit vectors
	//! (SphereSign), kept between values up to a bound.
	mutable std::vector<double> unwrapped_;
};

//! The orientation of c against the line a -> b, exactly: > 0 counterclockwise, < 0 clockwise, 0 collinear
//! (Shewchuk's adaptive orient2d).
double Orient2D(double ax, double ay, double bx, double by, double cx, double cy);

}  // namespace ssclrt
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
