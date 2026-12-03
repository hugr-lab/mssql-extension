//===----------------------------------------------------------------------===//
// codec/clr/ssclrt_write.cpp
//
// Spec 093 T6: ISO WKB -> MS-SSCLRT version 1 (see the header). DuckDB-free.
//===----------------------------------------------------------------------===//

#include "codec/clr/ssclrt_write.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace duckdb {
namespace mssql {
namespace codec {
namespace ssclrt {

namespace {

constexpr uint8_t T_POINT = 1;
constexpr uint8_t T_LINESTRING = 2;
constexpr uint8_t T_POLYGON = 3;
constexpr uint8_t T_MULTIPOINT = 4;
constexpr uint8_t T_MULTILINESTRING = 5;
constexpr uint8_t T_MULTIPOLYGON = 6;
constexpr uint8_t T_COLLECTION = 7;
//! A missing Z / M as the server stores it (G1).
constexpr uint64_t SERVER_NAN = 0xFFF8000000000000ULL;
//! The most bytes a value may take: varbinary(max)'s 2^31 - 1.
constexpr uint64_t MAX_VALUE_BYTES = 0x7FFFFFFFULL;

bool ReadU32(const uint8_t *&p, const uint8_t *end, bool little, uint32_t &v) {
	if (end - p < 4) {
		return false;
	}
	v = little ? (uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24)
			   : (uint32_t(p[3]) | uint32_t(p[2]) << 8 | uint32_t(p[1]) << 16 | uint32_t(p[0]) << 24);
	p += 4;
	return true;
}

double ReadF64(const uint8_t *p, bool little) {
	uint64_t bits = 0;
	for (int i = 0; i < 8; i++) {
		bits |= uint64_t(p[little ? i : 7 - i]) << (8 * i);
	}
	double v;
	std::memcpy(&v, &bits, 8);
	return v;
}

void PutU32(uint8_t *&d, uint32_t v) {
	for (int i = 0; i < 4; i++) {
		*d++ = static_cast<uint8_t>(v >> (8 * i));
	}
}

void PutF64(uint8_t *&d, double v) {
	uint64_t bits;
	if (std::isnan(v)) {
		bits = SERVER_NAN;
	} else {
		std::memcpy(&bits, &v, 8);
	}
	for (int i = 0; i < 8; i++) {
		*d++ = static_cast<uint8_t>(bits >> (8 * i));
	}
}

//! -0 as 0, as the server stores it (G1 neg_zero).
double Positive(double v) {
	return v + 0.0;
}

// Shewchuk's adaptive orient2d ("Adaptive Precision Floating-Point Arithmetic and Fast Robust Geometric
// Predicates", 1997; the public-domain predicates.c), the product's error term from fma (exact) rather than
// Split. Only the sign matters here: whether three points are collinear.
const double EPSILON = std::ldexp(1.0, -53);
const double RESULT_ERRBOUND = (3.0 + 8.0 * EPSILON) * EPSILON;
const double CCW_ERRBOUND_A = (3.0 + 16.0 * EPSILON) * EPSILON;
const double CCW_ERRBOUND_B = (2.0 + 12.0 * EPSILON) * EPSILON;
const double CCW_ERRBOUND_C = (9.0 + 64.0 * EPSILON) * EPSILON * EPSILON;

inline void TwoSum(double a, double b, double &x, double &y) {
	x = a + b;
	const double bvirt = x - a;
	const double avirt = x - bvirt;
	y = (a - avirt) + (b - bvirt);
}

inline void FastTwoSum(double a, double b, double &x, double &y) {
	x = a + b;
	y = b - (x - a);
}

inline void TwoDiffTail(double a, double b, double x, double &y) {
	const double bvirt = a - x;
	const double avirt = x + bvirt;
	y = (a - avirt) + (bvirt - b);
}

inline void TwoDiff(double a, double b, double &x, double &y) {
	x = a - b;
	TwoDiffTail(a, b, x, y);
}

inline void TwoProduct(double a, double b, double &x, double &y) {
	x = a * b;
	y = std::fma(a, b, -x);
}

//! (a1 + a0) - (b1 + b0) as a four-term expansion x[0..3], smallest first.
inline void TwoTwoDiff(double a1, double a0, double b1, double b0, double x[4]) {
	double i, j, k;
	TwoDiff(a0, b0, i, x[0]);
	TwoSum(a1, i, j, k);
	TwoDiff(k, b1, i, x[1]);
	TwoSum(j, i, x[3], x[2]);
}

//! h = e + f, zero components eliminated; returns h's length.
int FastExpansionSumZeroElim(int elen, const double *e, int flen, const double *f, double *h) {
	int eindex = 0;
	int findex = 0;
	double enow = e[0];
	double fnow = f[0];
	double q, qnew, hh;
	if ((fnow > enow) == (fnow > -enow)) {
		q = enow;
		eindex++;
		enow = eindex < elen ? e[eindex] : 0;
	} else {
		q = fnow;
		findex++;
		fnow = findex < flen ? f[findex] : 0;
	}
	int hindex = 0;
	if (eindex < elen && findex < flen) {
		if ((fnow > enow) == (fnow > -enow)) {
			FastTwoSum(enow, q, qnew, hh);
			eindex++;
			enow = eindex < elen ? e[eindex] : 0;
		} else {
			FastTwoSum(fnow, q, qnew, hh);
			findex++;
			fnow = findex < flen ? f[findex] : 0;
		}
		q = qnew;
		if (hh != 0.0) {
			h[hindex++] = hh;
		}
		while (eindex < elen && findex < flen) {
			if ((fnow > enow) == (fnow > -enow)) {
				TwoSum(q, enow, qnew, hh);
				eindex++;
				enow = eindex < elen ? e[eindex] : 0;
			} else {
				TwoSum(q, fnow, qnew, hh);
				findex++;
				fnow = findex < flen ? f[findex] : 0;
			}
			q = qnew;
			if (hh != 0.0) {
				h[hindex++] = hh;
			}
		}
	}
	while (eindex < elen) {
		TwoSum(q, enow, qnew, hh);
		eindex++;
		enow = eindex < elen ? e[eindex] : 0;
		q = qnew;
		if (hh != 0.0) {
			h[hindex++] = hh;
		}
	}
	while (findex < flen) {
		TwoSum(q, fnow, qnew, hh);
		findex++;
		fnow = findex < flen ? f[findex] : 0;
		q = qnew;
		if (hh != 0.0) {
			h[hindex++] = hh;
		}
	}
	if (q != 0.0 || hindex == 0) {
		h[hindex++] = q;
	}
	return hindex;
}

double Orient2DAdapt(double ax, double ay, double bx, double by, double cx, double cy, double detsum) {
	const double acx = ax - cx;
	const double bcx = bx - cx;
	const double acy = ay - cy;
	const double bcy = by - cy;
	double detleft, detlefttail, detright, detrighttail;
	TwoProduct(acx, bcy, detleft, detlefttail);
	TwoProduct(acy, bcx, detright, detrighttail);
	double b[4];
	TwoTwoDiff(detleft, detlefttail, detright, detrighttail, b);
	double det = b[0] + b[1] + b[2] + b[3];
	double errbound = CCW_ERRBOUND_B * detsum;
	if (det >= errbound || -det >= errbound) {
		return det;
	}
	double acxtail, bcxtail, acytail, bcytail;
	TwoDiffTail(ax, cx, acx, acxtail);
	TwoDiffTail(bx, cx, bcx, bcxtail);
	TwoDiffTail(ay, cy, acy, acytail);
	TwoDiffTail(by, cy, bcy, bcytail);
	if (acxtail == 0.0 && acytail == 0.0 && bcxtail == 0.0 && bcytail == 0.0) {
		return det;
	}
	errbound = CCW_ERRBOUND_C * detsum + RESULT_ERRBOUND * std::fabs(det);
	det += (acx * bcytail + bcy * acxtail) - (acy * bcxtail + bcx * acytail);
	if (det >= errbound || -det >= errbound) {
		return det;
	}
	double s1, s0, t1, t0, u[4], c1[8], c2[12], d[16];
	TwoProduct(acxtail, bcy, s1, s0);
	TwoProduct(acytail, bcx, t1, t0);
	TwoTwoDiff(s1, s0, t1, t0, u);
	const int c1length = FastExpansionSumZeroElim(4, b, 4, u, c1);
	TwoProduct(acx, bcytail, s1, s0);
	TwoProduct(acy, bcxtail, t1, t0);
	TwoTwoDiff(s1, s0, t1, t0, u);
	const int c2length = FastExpansionSumZeroElim(c1length, c1, 4, u, c2);
	TwoProduct(acxtail, bcytail, s1, s0);
	TwoProduct(acytail, bcxtail, t1, t0);
	TwoTwoDiff(s1, s0, t1, t0, u);
	const int dlength = FastExpansionSumZeroElim(c2length, c2, 4, u, d);
	return d[dlength - 1];
}

}  // namespace

double Orient2D(double ax, double ay, double bx, double by, double cx, double cy) {
	const double detleft = (ax - cx) * (by - cy);
	const double detright = (ay - cy) * (bx - cx);
	const double det = detleft - detright;
	double detsum;
	if (detleft > 0) {
		if (detright <= 0) {
			return det;
		}
		detsum = detleft + detright;
	} else if (detleft < 0) {
		if (detright >= 0) {
			return det;
		}
		detsum = -detleft - detright;
	} else {
		return det;
	}
	const double errbound = CCW_ERRBOUND_A * detsum;
	if (det >= errbound || -det >= errbound) {
		return det;
	}
	return Orient2DAdapt(ax, ay, bx, by, cx, cy, detsum);
}

const char *DescribeEncodeStatus(EncodeStatus status) {
	switch (status) {
	case EncodeStatus::Ok:
		return "ok";
	case EncodeStatus::Malformed:
		return "WKB that ends before its parts do, or has bytes after them";
	case EncodeStatus::UnknownType:
		return "a WKB type other than ISO 1 - 7 (with Z / M / ZM)";
	case EncodeStatus::BadMember:
		return "a member of another dimension than its collection, of a type its collection cannot hold, or an "
			   "empty ring";
	case EncodeStatus::TooDeep:
		return "collections nested deeper than 64";
	case EncodeStatus::NotFinite:
		return "an infinite or NaN coordinate (other than a POINT EMPTY's)";
	case EncodeStatus::LatitudeOutOfRange:
		return "a latitude outside -90 .. 90";
	case EncodeStatus::Antipodal:
		return "an edge between antipodal points, which geography cannot hold";
	case EncodeStatus::OpenRing:
		return "a polygon ring whose last point is not its first";
	case EncodeStatus::ShortRing:
		return "a polygon ring of fewer than four points";
	case EncodeStatus::TooLarge:
		return "a value larger than varbinary(max) holds";
	}
	return "unknown";
}

void SsclrtEncoder::Clear(bool geography) {
	geography_ = geography;
	figures_.clear();
	shapes_.clear();
}

EncodeStatus SsclrtEncoder::Add(const uint8_t *wkb, size_t size, Record &r) {
	r = Record();
	if (ReadSingle(r, wkb, size)) {
		r.size = static_cast<uint32_t>(6 + static_cast<size_t>(r.point_count) * 8 * r.dims);
		return EncodeStatus::Ok;
	}
	r.figure_begin = static_cast<uint32_t>(figures_.size());
	r.shape_begin = static_cast<uint32_t>(shapes_.size());
	const uint8_t *p = wkb;
	const uint8_t *end = wkb + size;
	auto status = ReadGeometry(r, p, end, -1, 0, 0);
	if (status == EncodeStatus::Ok && p != end) {
		status = EncodeStatus::Malformed;
	}
	r.figure_count = static_cast<uint32_t>(figures_.size()) - r.figure_begin;
	r.shape_count = static_cast<uint32_t>(shapes_.size()) - r.shape_begin;
	if (status != EncodeStatus::Ok) {
		figures_.resize(r.figure_begin);  // a refused value leaves nothing behind
		shapes_.resize(r.shape_begin);
		return status;
	}
	const uint64_t bytes = 6 + 4 + static_cast<uint64_t>(r.point_count) * 8 * r.dims + 4 + 5ull * r.figure_count + 4 +
						   9ull * r.shape_count;
	if (bytes > MAX_VALUE_BYTES) {
		return EncodeStatus::TooLarge;
	}
	r.size = static_cast<uint32_t>(bytes);
	return EncodeStatus::Ok;
}

bool SsclrtEncoder::ReadSingle(Record &r, const uint8_t *wkb, size_t size) const {
	if (size < 5 || wkb[0] > 1) {
		return false;
	}
	const bool little = wkb[0] == 1;
	const uint8_t *p = wkb + 1;
	uint32_t type;
	ReadU32(p, wkb + size, little, type);
	const uint32_t base = type % 1000;
	const uint32_t dimension = type / 1000;
	if (type >= 4000 || (base != T_POINT && base != T_LINESTRING)) {
		return false;
	}
	const uint32_t dims = 2 + (dimension == 1 || dimension == 3 ? 1 : 0) + (dimension == 2 || dimension == 3 ? 1 : 0);
	uint32_t count = 1;
	if (base == T_LINESTRING && (!ReadU32(p, wkb + size, little, count) || count != 2)) {
		return false;
	}
	if (static_cast<size_t>(wkb + size - p) != 8u * dims * count) {
		return false;  // short or long: the general path says which
	}
	if (base == T_POINT && std::isnan(ReadF64(p, little)) && std::isnan(ReadF64(p + 8, little))) {
		return false;  // POINT EMPTY: a shape with no figure
	}
	r.z = dimension == 1 || dimension == 3;
	r.m = dimension == 2 || dimension == 3;
	r.dims = static_cast<uint8_t>(dims);
	r.single = Figure{1, 0, p, count, little, static_cast<uint8_t>(base == T_POINT ? 0 : 1)};
	r.point_count = count;
	r.single_point = base == T_POINT;
	r.single_line = base == T_LINESTRING;
	r.linework = r.single_line;
	return true;
}

double SsclrtEncoder::Coordinate(const Figure &figure, uint32_t dims, uint32_t point, uint32_t ordinate) {
	return ReadF64(figure.source + (static_cast<size_t>(point) * dims + ordinate) * 8, figure.little);
}

EncodeStatus SsclrtEncoder::TakeFigure(Record &r, const uint8_t *&p, const uint8_t *end, bool little, uint32_t count,
									   uint8_t attribute, uint8_t kind) {
	const size_t stride = 8u * r.dims;
	if (static_cast<size_t>(end - p) / stride < count) {
		return EncodeStatus::Malformed;
	}
	if (static_cast<uint64_t>(r.point_count) + count > std::numeric_limits<uint32_t>::max()) {
		return EncodeStatus::TooLarge;
	}
	figures_.push_back(Figure{attribute, r.point_count, p, count, little, kind});
	r.point_count += count;
	p += stride * count;
	return EncodeStatus::Ok;
}

EncodeStatus SsclrtEncoder::ReadGeometry(Record &r, const uint8_t *&p, const uint8_t *end, int32_t parent,
										 uint32_t depth, uint8_t expected_type) {
	if (depth > MAX_WRITE_DEPTH) {
		return EncodeStatus::TooDeep;
	}
	if (end - p < 5 || p[0] > 1) {
		return EncodeStatus::Malformed;
	}
	const bool little = p[0] == 1;
	p++;
	uint32_t type;
	ReadU32(p, end, little, type);
	const uint32_t base = type % 1000;
	const uint32_t dimension = type / 1000;
	if (type >= 4000 || base < T_POINT || base > T_COLLECTION) {
		return EncodeStatus::UnknownType;
	}
	const bool z = dimension == 1 || dimension == 3;
	const bool m = dimension == 2 || dimension == 3;
	if (parent < 0) {
		r.z = z;
		r.m = m;
		r.dims = static_cast<uint8_t>(2 + (z ? 1 : 0) + (m ? 1 : 0));
	} else if (z != r.z || m != r.m || (expected_type != 0 && base != expected_type)) {
		return EncodeStatus::BadMember;
	}
	if (shapes_.size() - r.shape_begin >= static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
		return EncodeStatus::TooLarge;
	}
	const auto shape = shapes_.size();
	const auto local_shape = static_cast<int32_t>(shape - r.shape_begin);
	shapes_.push_back(Shape{parent, -1, static_cast<uint8_t>(base)});
	const auto local_figures = [&]() { return static_cast<int32_t>(figures_.size() - r.figure_begin); };
	switch (base) {
	case T_POINT: {
		if (static_cast<size_t>(end - p) < 8u * r.dims) {
			return EncodeStatus::Malformed;
		}
		if (std::isnan(ReadF64(p, little)) && std::isnan(ReadF64(p + 8, little))) {
			p += 8u * r.dims;  // DuckDB's POINT EMPTY (K1): a shape with no figure, as the server stores one
			return EncodeStatus::Ok;
		}
		shapes_[shape].first_figure = local_figures();
		return TakeFigure(r, p, end, little, 1, 1, 0);
	}
	case T_LINESTRING: {
		uint32_t count;
		if (!ReadU32(p, end, little, count)) {
			return EncodeStatus::Malformed;
		}
		if (count == 0) {
			return EncodeStatus::Ok;
		}
		shapes_[shape].first_figure = local_figures();
		r.linework = true;
		return TakeFigure(r, p, end, little, count, 1, 1);
	}
	case T_POLYGON: {
		uint32_t rings;
		if (!ReadU32(p, end, little, rings)) {
			return EncodeStatus::Malformed;
		}
		if (rings == 0) {
			return EncodeStatus::Ok;
		}
		shapes_[shape].first_figure = local_figures();
		for (uint32_t ring = 0; ring < rings; ring++) {
			uint32_t count;
			if (!ReadU32(p, end, little, count)) {
				return EncodeStatus::Malformed;
			}
			if (count == 0) {
				return EncodeStatus::BadMember;
			}
			if (count < 4) {
				return EncodeStatus::ShortRing;	 // STGeomFromWKB refuses it (24118)
			}
			r.linework = true;
			const auto taken = TakeFigure(r, p, end, little, count, static_cast<uint8_t>(ring == 0 ? 2 : 0), 2);
			if (taken != EncodeStatus::Ok) {
				return taken;
			}
		}
		return EncodeStatus::Ok;
	}
	default: {
		uint32_t count;
		if (!ReadU32(p, end, little, count)) {
			return EncodeStatus::Malformed;
		}
		const uint8_t member = base == T_MULTIPOINT		   ? T_POINT
							   : base == T_MULTILINESTRING ? T_LINESTRING
							   : base == T_MULTIPOLYGON	   ? T_POLYGON
														   : 0;
		const auto first_figure = local_figures();
		for (uint32_t i = 0; i < count; i++) {
			const auto read = ReadGeometry(r, p, end, local_shape, depth + 1, member);
			if (read != EncodeStatus::Ok) {
				return read;
			}
		}
		if (local_figures() > first_figure) {
			shapes_[shape].first_figure = first_figure;
		}
		return EncodeStatus::Ok;
	}
	}
}

bool SsclrtEncoder::LineHolds(const Figure &figure, uint32_t dims) {
	// G8: V 0 when fewer than two points differ in X / Y (Z does not count) -- the one line rule the server agrees
	// with on every line of the oracle; its own (a snapped grid, a tolerance) is not reproduced.
	const double x0 = Coordinate(figure, dims, 0, 0);
	const double y0 = Coordinate(figure, dims, 0, 1);
	for (uint32_t i = 1; i < figure.count; i++) {
		if (Coordinate(figure, dims, i, 0) != x0 || Coordinate(figure, dims, i, 1) != y0) {
			return true;
		}
	}
	return false;
}

EncodeStatus SsclrtEncoder::RingHolds(const Figure &figure, uint32_t dims, const RingExtremes *extremes, bool &holds) {
	const uint32_t last = figure.count - 1;
	const double x0 = Coordinate(figure, dims, 0, 0);
	const double y0 = Coordinate(figure, dims, 0, 1);
	const double xl = Coordinate(figure, dims, last, 0);
	const double yl = Coordinate(figure, dims, last, 1);
	if (!std::isfinite(x0) || !std::isfinite(y0) || !std::isfinite(xl) || !std::isfinite(yl)) {
		return EncodeStatus::NotFinite;
	}
	if (x0 != xl || y0 != yl) {
		return EncodeStatus::OpenRing;	// the bulk load would fail on it (6522)
	}
	// G8: fewer than three distinct points, or all of them collinear: V 0, the server's answer. A point off the
	// line through two distinct ones, decided exactly (Shewchuk's orient2d) but for an underflow: a product below
	// the smallest double loses its tail, so a ring of near-subnormal coordinates can read as collinear.
	holds = false;
	if (extremes) {
		const double lx = Coordinate(figure, dims, extremes->low, 0);
		const double ly = Coordinate(figure, dims, extremes->low, 1);
		const double hx = Coordinate(figure, dims, extremes->high, 0);
		const double hy = Coordinate(figure, dims, extremes->high, 1);
		if (lx == hx && ly == hy) {
			return EncodeStatus::Ok;  // one point
		}
		for (uint32_t i = 0; i < last && !holds; i++) {
			holds = Orient2D(lx, ly, hx, hy, Coordinate(figure, dims, i, 0), Coordinate(figure, dims, i, 1)) != 0;
		}
		return EncodeStatus::Ok;
	}
	uint32_t second = 0;
	for (uint32_t i = 1; i <= last && second == 0; i++) {
		if (Coordinate(figure, dims, i, 0) != x0 || Coordinate(figure, dims, i, 1) != y0) {
			second = i;
		}
	}
	if (second != 0) {
		const double x1 = Coordinate(figure, dims, second, 0);
		const double y1 = Coordinate(figure, dims, second, 1);
		for (uint32_t i = second + 1; i <= last && !holds; i++) {
			holds = Orient2D(x0, y0, x1, y1, Coordinate(figure, dims, i, 0), Coordinate(figure, dims, i, 1)) != 0;
		}
	}
	return EncodeStatus::Ok;
}

namespace {

//! a before b: by X, then by Y (an order of the points by value, for a predicate's arguments).
inline bool Before(double ax, double ay, double bx, double by) {
	return ax < bx || (ax == bx && ay < by);
}

//! The sign of orient2d(a, b, c) for a and c in either order: computed with them by value, so the two orders
//! answer exactly opposite signs.
int OrientSign(double ax, double ay, double bx, double by, double cx, double cy) {
	if (Before(cx, cy, ax, ay)) {
		return -OrientSign(cx, cy, bx, by, ax, ay);
	}
	const double det = Orient2D(ax, ay, bx, by, cx, cy);
	return det > 0 ? 1 : (det < 0 ? -1 : 0);
}

}  // namespace

SsclrtEncoder::RingExtremes SsclrtEncoder::Extremes(const Figure &figure, uint32_t dims) {
	// Over the ring's points but its closing one: the lowest-rightmost (GDAL's pivot) and the highest-leftmost.
	RingExtremes e;
	double lx = Coordinate(figure, dims, 0, 0), ly = Coordinate(figure, dims, 0, 1);
	double hx = lx, hy = ly;
	// The longest edge in longitude, kept branch-free beside the extremes (one more max a point): 180 degrees or
	// longer, the ring crosses the antimeridian (or, at 180, runs over a pole).
	double px = lx;
	double longest = 0;
	for (uint32_t i = 1; i + 1 < figure.count; i++) {
		const double x = Coordinate(figure, dims, i, 0);
		const double y = Coordinate(figure, dims, i, 1);
		longest = std::max(longest, std::fabs(x - px));
		px = x;
		if (y < ly || (y == ly && x > lx)) {
			lx = x;
			ly = y;
			e.low = i;
			e.low_repeated = false;
		} else if (y == ly && x == lx) {
			e.low_repeated = true;
		}
		if (y > hy || (y == hy && x < hx)) {
			hx = x;
			hy = y;
			e.high = i;
		}
	}
	longest = std::max(longest, std::fabs(Coordinate(figure, dims, 0, 0) - px));  // the closing edge
	e.crosses = longest >= 180;
	e.pole = ly <= -90 || hy >= 90;	 // the extremes' latitudes, free
	return e;
}

// The rings across the antimeridian or on a pole are out of line (SSCLRT_COLD): inlined into Write, their code cost the
// common ring about 5 % (measured, 20,000 rings of 33 points: 2.82 ms against 2.96).
#if defined(_MSC_VER)
#define SSCLRT_COLD __declspec(noinline)
#else
#define SSCLRT_COLD __attribute__((noinline, cold))
#endif

SSCLRT_COLD SsclrtEncoder::Unwrap SsclrtEncoder::UnwrappedSign(const Figure &figure, uint32_t dims, int &sign) const {
	// Each edge the short way round (the server's: an edge is the shorter great-circle arc), its longitudes shifted by
	// whole turns from the first point's, in one pass that also finds GDAL's pivot (the lowest, then rightmost, point).
	// The same shifts for the ring walked backwards (it closes: the turns sum to zero), so the reversed ring's answer
	// is the exact opposite, as the planar one's is. Only for a ring that crosses (Extremes).
	const uint32_t n = figure.count - 1;
	unwrapped_.resize(n);
	double *xs = unwrapped_.data();
	double offset = 0;
	// Longitudes reduced to [-180, 180] first (remainder is exact): the steps and whole turns stay small, so they are
	// exact whatever the stored longitude (one of 2^53 degrees or more made the turns round differently each way).
	double previous = std::remainder(Coordinate(figure, dims, 0, 0), 360.0);
	xs[0] = previous;
	uint32_t low = 0;
	double lx = previous, ly = Coordinate(figure, dims, 0, 1);
	bool repeated = false;
	for (uint32_t i = 1; i <= n; i++) {
		const double stored =
			Coordinate(figure, dims, i, 0);	 // the closing point last: it says whether the ring closes
		if (!std::isfinite(stored) || !std::isfinite(Coordinate(figure, dims, i, 1))) {
			return Unwrap::Plane;  // refused by the write
		}
		const double x = std::remainder(stored, 360.0);
		const double raw = x - previous;  // in [-360, 360], exactly the opposite for the edge walked back
		// The short way: the remainder by 360, exact and odd, so a longitude past a turn is taken as the server takes
		// it (0 to 600 is the edge 0 to -120; the review of #720).
		const double step = std::remainder(raw, 360.0);
		if (std::fabs(step) == 180) {
			return Unwrap::Sphere;	// over a pole
		}
		offset += step - raw;  // -360, 0 or 360, exactly
		previous = x;
		if (i == n) {
			break;
		}
		const double ux = x + offset;
		const double y = Coordinate(figure, dims, i, 1);
		xs[i] = ux;
		if (y < ly || (y == ly && ux > lx)) {
			low = i;
			lx = ux;
			ly = y;
			repeated = false;
		} else if (y == ly && ux == lx) {
			repeated = true;
		}
	}
	if (offset != 0) {
		// Round a pole: once, the sphere decides; more often, the ring crosses itself (STIsValid 0).
		return std::fabs(offset) == 360 ? Unwrap::Sphere : Unwrap::Twice;
	}
	const auto y_at = [&](uint32_t i) { return Coordinate(figure, dims, i, 1); };
	sign = 0;
	if (!repeated) {
		const uint32_t prev = low == 0 ? n - 1 : low - 1;
		const uint32_t next = low + 1 == n ? 0 : low + 1;
		sign = OrientSign(xs[prev], y_at(prev), xs[low], ly, xs[next], y_at(next));
	}
	if (sign == 0) {
		// The signed area, as AreaSign computes it, over the unwrapped longitudes (a degenerate turn only).
		std::vector<double> sum(1, 0.0), next_sum;
		double term[4];
		for (uint32_t i = 0; i < n; i++) {
			const uint32_t j = i + 1 == n ? 0 : i + 1;
			double p1, p0, q1, q0;
			TwoProduct(xs[i], y_at(j), p1, p0);
			TwoProduct(xs[j], y_at(i), q1, q0);
			TwoTwoDiff(p1, p0, q1, q0, term);
			next_sum.resize(sum.size() + 4);
			const int length =
				FastExpansionSumZeroElim(static_cast<int>(sum.size()), sum.data(), 4, term, next_sum.data());
			next_sum.resize(static_cast<size_t>(length));
			sum.swap(next_sum);
		}
		const double top = sum.back();
		sign = top > 0 ? 1 : (top < 0 ? -1 : 0);
	}
	return Unwrap::Decided;
}

namespace {

//! The sign of the expansion `sum` plus `shift`, exactly.
int ShiftedSign(const std::vector<double> &sum, double shift, std::vector<double> &scratch) {
	scratch.resize(sum.size() + 1);
	const int length = FastExpansionSumZeroElim(static_cast<int>(sum.size()), sum.data(), 1, &shift, scratch.data());
	const double top = scratch[static_cast<size_t>(length) - 1];
	return top > 0 ? 1 : (top < 0 ? -1 : 0);
}

}  // namespace

SSCLRT_COLD int SsclrtEncoder::SphereSign(const Figure &figure, uint32_t dims, bool &bounds_area) const {
	// Which side of the ring is the smaller, from the solid angles of the triangles its edges make with a point c
	// (Van Oosterom and Strackee: E = 2 atan2(c . (a x b), 1 + a . b + c . (a + b)), exact for an edge as the server
	// draws it, the shorter great-circle arc). Their sum is the area on the ring's left when -c is on its right, else
	// minus the area on its right; so the smaller side is on the left when the sum is in (0, 2 pi) or below -2 pi, on
	// the right when it is in (-2 pi, 0) or above 2 pi. The reversed ring gets exactly the opposite answer, whatever
	// point it starts at and however the compiler contracts the products into fused multiply-adds: each E is computed
	// with its edge's ends in one order by value and negated for the other (as OrientSign), the E are summed exactly,
	// and c is chosen from the ring's points by value. E is singular at -c, so c is the one of four fixed points whose
	// antipode is farthest from the ring's vertices. A vertex on a pole is the pole, whatever its longitude.
	const uint32_t n = figure.count - 1;  // the closing point is the first
	bounds_area = false;
	unwrapped_.resize(3 * static_cast<size_t>(n));
	double *v = unwrapped_.data();
	const double radians = 3.14159265358979323846 / 180;
	for (uint32_t i = 0; i < n; i++) {
		const double x = Coordinate(figure, dims, i, 0);
		const double y = Coordinate(figure, dims, i, 1);
		if (!std::isfinite(x) || !std::isfinite(y)) {
			return 0;  // refused by the write
		}
		double *p = v + 3 * static_cast<size_t>(i);
		if (y >= 90 || y <= -90) {
			p[0] = 0;
			p[1] = 0;
			p[2] = y > 0 ? 1 : -1;
		} else {
			const double lambda = std::remainder(x, 360.0) * radians;
			const double c = std::cos(y * radians);
			p[0] = c * std::cos(lambda);
			p[1] = c * std::sin(lambda);
			p[2] = std::sin(y * radians);
		}
	}
	// (1, 2, 3), (-3, 1, 2), (2, -3, 1), (-1, -2, -3) over sqrt(14): no pole, no round latitude or longitude.
	static const double CANDIDATES[4][3] = {{0.2672612419124244, 0.5345224838248488, 0.8017837257372732},
											{-0.8017837257372732, 0.2672612419124244, 0.5345224838248488},
											{0.5345224838248488, -0.8017837257372732, 0.2672612419124244},
											{-0.2672612419124244, -0.5345224838248488, -0.8017837257372732}};
	size_t pick = 0;
	double nearest_pick = 2;
	for (size_t k = 0; k < 4; k++) {
		const double *c = CANDIDATES[k];
		double nearest = -2;  // the largest -c . v: how near -c the ring comes
		for (uint32_t i = 0; i < n; i++) {
			const double *p = v + 3 * static_cast<size_t>(i);
			nearest = std::max(nearest, -(c[0] * p[0] + c[1] * p[1] + c[2] * p[2]));
		}
		if (nearest < nearest_pick) {
			nearest_pick = nearest;
			pick = k;
		}
	}
	const double cx = CANDIDATES[pick][0], cy = CANDIDATES[pick][1], cz = CANDIDATES[pick][2];
	std::vector<double> sum(1, 0.0), next;
	for (uint32_t i = 0; i < n; i++) {
		const double *a = v + 3 * static_cast<size_t>(i);
		const double *b = v + 3 * static_cast<size_t>(i + 1 == n ? 0 : i + 1);
		bool flip = false;
		if (b[0] < a[0] || (b[0] == a[0] && (b[1] < a[1] || (b[1] == a[1] && b[2] < a[2])))) {
			std::swap(a, b);
			flip = true;
		} else if (a[0] == b[0] && a[1] == b[1] && a[2] == b[2]) {
			continue;  // no length, no area
		}
		double numerator =
			cx * (a[1] * b[2] - a[2] * b[1]) + cy * (a[2] * b[0] - a[0] * b[2]) + cz * (a[0] * b[1] - a[1] * b[0]);
		numerator = numerator == 0 ? 0.0 : numerator;  // one sign of zero
		const double denominator = 1 + (a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) +
								   (cx * (a[0] + b[0]) + cy * (a[1] + b[1]) + cz * (a[2] + b[2]));
		double e = 2 * std::atan2(numerator, denominator);
		e = flip ? -e : e;
		next.resize(sum.size() + 1);
		const int length = FastExpansionSumZeroElim(static_cast<int>(sum.size()), sum.data(), 1, &e, next.data());
		next.resize(static_cast<size_t>(length));
		sum.swap(next);
	}
	const double two_pi = 2 * 3.14159265358979323846;
	const double top = sum.back();
	const int at = top > 0 ? 1 : (top < 0 ? -1 : 0);
	const int above = ShiftedSign(sum, -two_pi, next);	// the sum less 2 pi
	const int below = ShiftedSign(sum, two_pi, next);	// the sum plus 2 pi
	const bool left = (at > 0 && above < 0) || below < 0;
	const bool right = (at < 0 && below > 0) || above > 0;	// the reversed ring's left, exactly
	// An area when its smaller side is more than the sum's error (a few units in the last place an edge): a spike
	// through a pole has none, and its sign is rounding (STIsValid 0; V stays the plane's).
	double approximate = 0;
	for (const double component : sum) {
		approximate += component;
	}
	approximate = std::fabs(approximate);
	const double smaller = std::min(approximate, 2 * two_pi - approximate);
	bounds_area = smaller > 64 * std::numeric_limits<double>::epsilon() * (n + 1);
	return left ? 1 : (right ? -1 : 0);
}

SSCLRT_COLD void SsclrtEncoder::TrimScratch() const {
	if (unwrapped_.capacity() > (size_t(1) << 17)) {
		std::vector<double>().swap(unwrapped_);
	}
}

bool SsclrtEncoder::Reversed(const Figure &figure, uint32_t dims, const RingExtremes &e, int &on_sphere) const {
	// GDAL's orientation: the polygon is the smaller part of the sphere (H 0) -- an exterior ring (attribute 2)
	// counterclockwise, a hole clockwise -- decided in longitude / latitude as OGRLinearRing::isClockwise decides
	// it: the turn at the lowest-rightmost vertex, a vertex of the hull, else (the vertex repeated, a neighbour on
	// it, or the turn straight) the signed area. Each computed from the points by value, so the reversed ring gets
	// exactly the opposite answer (exact, but for a product past the smallest double, rounded alike both ways).
	const uint32_t n = figure.count - 1;  // the closing point is the first; a ring has four points at least
	int sign = 0;
	on_sphere = 0;
	if (e.crosses || e.pole) {
		const auto how = e.pole ? Unwrap::Sphere : UnwrappedSign(figure, dims, sign);
		if (how == Unwrap::Sphere) {
			bool bounds_area;
			sign = SphereSign(figure, dims, bounds_area);
			// An area whatever the sign: one of exactly a hemisphere's (a ring on the equator, the sum 2 pi) keeps its
			// direction and holds (the review of #720: its V fell back to the plane's 0).
			on_sphere = bounds_area ? 1 : 0;
		} else if (how == Unwrap::Twice) {
			on_sphere = -1;	 // round a pole more than once: it crosses itself (STIsValid 0)
		}
		TrimScratch();
		if (how == Unwrap::Decided || how == Unwrap::Sphere) {
			return figure.attribute == 2 ? sign < 0 : sign > 0;
		}
	}
	if (!e.low_repeated) {
		const uint32_t prev = e.low == 0 ? n - 1 : e.low - 1;
		const uint32_t next = e.low + 1 == n ? 0 : e.low + 1;
		sign = OrientSign(Coordinate(figure, dims, prev, 0), Coordinate(figure, dims, prev, 1),
						  Coordinate(figure, dims, e.low, 0), Coordinate(figure, dims, e.low, 1),
						  Coordinate(figure, dims, next, 0), Coordinate(figure, dims, next, 1));
	}
	if (sign == 0) {
		sign = AreaSign(figure, dims);
	}
	return figure.attribute == 2 ? sign < 0 : sign > 0;
}

int SsclrtEncoder::AreaSign(const Figure &figure, uint32_t dims) {
	// Twice the signed area, sum of x_i * y_(i+1) - x_(i+1) * y_i, as an exact expansion: each product split by
	// TwoProduct, so an edge walked backwards gives exactly the opposite components and the sum, in any order,
	// the opposite sign. Only for a degenerate turn: a ring's every edge costs an expansion sum, and one with a
	// coordinate not finite (refused by the write) answers 0 at once, where its NaN would never leave the expansion.
	for (uint32_t i = 0; i < figure.count; i++) {
		if (!std::isfinite(Coordinate(figure, dims, i, 0)) || !std::isfinite(Coordinate(figure, dims, i, 1))) {
			return 0;
		}
	}
	std::vector<double> sum(1, 0.0), next;
	double term[4];
	for (uint32_t i = 0; i + 1 < figure.count; i++) {
		double p1, p0, q1, q0;
		TwoProduct(Coordinate(figure, dims, i, 0), Coordinate(figure, dims, i + 1, 1), p1, p0);
		TwoProduct(Coordinate(figure, dims, i + 1, 0), Coordinate(figure, dims, i, 1), q1, q0);
		TwoTwoDiff(p1, p0, q1, q0, term);
		next.resize(sum.size() + 4);
		const int length = FastExpansionSumZeroElim(static_cast<int>(sum.size()), sum.data(), 4, term, next.data());
		next.resize(static_cast<size_t>(length));
		sum.swap(next);
	}
	const double top = sum.back();	// the largest component carries the sign
	return top > 0 ? 1 : (top < 0 ? -1 : 0);
}

namespace {

inline void PutDouble(uint8_t *d, double v) {
	std::memcpy(d, &v, 8);
}

bool HostIsLittle() {
	const uint16_t one = 1;
	uint8_t b;
	std::memcpy(&b, &one, 1);
	return b == 1;
}

//! A geometry figure's X / Y as stored: the WKB's own pairs, -0 made 0, in one pass the compiler vectorizes.
//! False when a coordinate is not finite.
bool CopyPlanar(const uint8_t *source, uint32_t count, uint8_t *d) {
	// A non-finite double has every exponent bit set: ORed over the figure as integers (a reduction the compiler
	// vectorizes, where a floating-point sum is one it may not reorder), tested once at the end.
	uint64_t nonfinite = 0;
	const size_t n = static_cast<size_t>(count) * 2;
	for (size_t i = 0; i < n; i++) {
		uint64_t bits;
		std::memcpy(&bits, source + 8 * i, 8);
		nonfinite |= (((bits >> 52) & 0x7FF) + 1) >> 11;
		double v;
		std::memcpy(&v, &bits, 8);
		v += 0.0;  // -0 as 0 (G1 neg_zero)
		std::memcpy(d + 8 * i, &v, 8);
	}
	return nonfinite == 0;
}

}  // namespace

EncodeStatus SsclrtEncoder::Write(const Record &r, uint8_t *dst, uint32_t srid, bool verdict) const {
	uint8_t *d = dst;
	PutU32(d, srid);
	*d++ = 1;
	uint8_t *properties = d;  // V set at the end, once the coordinates have decided it
	// A value with no point carries no Z / M flag: the server's own (STGeomFromWKB of a MULTILINESTRING ZM EMPTY stores
	// 04, measured on 2022), so HasZ / HasM answer 0 and the value reads back untagged, as the server's does (#707).
	const bool has_points = r.point_count > 0 || r.single_point || r.single_line;
	*d++ = static_cast<uint8_t>((r.z && has_points ? 0x01 : 0) | (r.m && has_points ? 0x02 : 0) |
								(r.single_point ? 0x08 : 0) | (r.single_line ? 0x10 : 0));
	bool valid = verdict;
	const bool single = r.single_point || r.single_line;
	if (!single) {
		PutU32(d, r.point_count);
	}
	const uint32_t dims = r.dims;
	const Figure *figures = single ? &r.single : figures_.data() + r.figure_begin;
	const size_t figure_count = single ? 1 : r.figure_count;
	// The Z block, then the M block, after the points: a figure's own run of each written with its points, so its
	// orientation is decided once.
	const size_t block = static_cast<size_t>(r.point_count) * 8;
	uint8_t *const extra = d + 2 * block;
	size_t at_point = 0;
	for (size_t fi = 0; fi < figure_count; fi++) {
		const auto &f = figures[fi];
		// V's checks, stopping at the point that decides them; the figure is in cache for the copy that follows.
		bool reverse = false;
		if (f.kind == 1) {
			valid = valid && LineHolds(f, dims);
		} else if (f.kind == 2) {
			bool holds;
			if (geography_) {
				// A ring the kernel may reverse: both decisions the points', not their order's (one scan for both).
				const auto extremes = Extremes(f, dims);
				const auto ring = RingHolds(f, dims, &extremes, holds);
				if (ring != EncodeStatus::Ok) {
					return ring;
				}
				int on_sphere;
				reverse = Reversed(f, dims, extremes, on_sphere);
				// A ring with an area on the sphere -- round a pole once, on a pole -- holds though its points line up
				// in the plane (0 80, 120 80, -120 80): STIsValid answers 1 for it, and a V 0 made the server refuse
				// STArea (measured on 2022, the review of #720). One round a pole more than once crosses itself, at
				// any latitudes: it does not.
				holds = on_sphere > 0 ? true : (on_sphere < 0 ? false : holds);
			} else {
				const auto ring = RingHolds(f, dims, nullptr, holds);
				if (ring != EncodeStatus::Ok) {
					return ring;
				}
			}
			valid = valid && holds;
		}
		for (uint32_t ordinate = 2; ordinate < dims; ordinate++) {	// Z, then M
			uint8_t *o = extra + (ordinate - 2) * block + at_point * 8;
			for (uint32_t i = 0; i < f.count; i++) {
				const double v = Coordinate(f, dims, reverse ? f.count - 1 - i : i, ordinate);
				if (std::isinf(v)) {
					return EncodeStatus::NotFinite;
				}
				PutF64(o, Positive(v));	 // a NaN as the server's (a missing Z / M)
			}
		}
		at_point += f.count;
		if (!geography_ && dims == 2 && f.little && HostIsLittle()) {
			if (!CopyPlanar(f.source, f.count, d)) {
				return EncodeStatus::NotFinite;
			}
			d += static_cast<size_t>(f.count) * 16;
			continue;
		}
		double px = 0, py = 0;
		for (uint32_t i = 0; i < f.count; i++) {
			const uint32_t at = reverse ? f.count - 1 - i : i;
			const double x = Coordinate(f, dims, at, 0);
			const double y = Coordinate(f, dims, at, 1);
			if (!std::isfinite(x) || !std::isfinite(y)) {
				return EncodeStatus::NotFinite;
			}
			if (geography_) {
				if (y < -90 || y > 90) {
					return EncodeStatus::LatitudeOutOfRange;
				}
				// G8: the server refuses an edge between antipodal points.
				if (i > 0 && y == -py && (std::fabs(y) == 90 || std::fmod(std::fabs(x - px), 360.0) == 180)) {
					return EncodeStatus::Antipodal;
				}
				px = x;
				py = y;
				PutDouble(d, y + 0.0);	// G3: latitude first
				PutDouble(d + 8, x + 0.0);
			} else {
				PutDouble(d, x + 0.0);
				PutDouble(d + 8, y + 0.0);
			}
			d += 16;
		}
	}
	d = extra + static_cast<size_t>(dims - 2) * block;
	if (valid) {
		*properties |= 0x04;
	}
	last_valid_ = valid;
	if (single) {
		return EncodeStatus::Ok;
	}
	PutU32(d, r.figure_count);
	for (size_t fi = 0; fi < figure_count; fi++) {
		*d++ = figures[fi].attribute;
		PutU32(d, figures[fi].first_point);
	}
	PutU32(d, r.shape_count);
	const Shape *shapes = shapes_.data() + r.shape_begin;
	for (uint32_t si = 0; si < r.shape_count; si++) {
		PutU32(d, static_cast<uint32_t>(shapes[si].parent));
		PutU32(d, static_cast<uint32_t>(shapes[si].first_figure));
		*d++ = shapes[si].type;
	}
	return EncodeStatus::Ok;
}

}  // namespace ssclrt
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
