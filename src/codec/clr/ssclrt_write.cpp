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
	return v == 0 ? 0.0 : v;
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

EncodeStatus SsclrtEncoder::Read(const uint8_t *wkb, size_t size, bool geography) {
	geography_ = geography;
	valid_ = true;
	linework_ = false;
	single_point_ = false;
	single_line_ = false;
	x_.clear();
	y_.clear();
	z_values_.clear();
	m_values_.clear();
	figures_.clear();
	shapes_.clear();
	const uint8_t *p = wkb;
	const uint8_t *end = wkb + size;
	const auto status = ReadGeometry(p, end, -1, 0, 0);
	if (status != EncodeStatus::Ok) {
		return status;
	}
	if (p != end) {
		return EncodeStatus::Malformed;
	}
	if (geography_) {
		const auto checked = CheckGeography();
		if (checked != EncodeStatus::Ok) {
			return checked;
		}
	}
	if (shapes_.size() == 1 && shapes_[0].type == T_POINT && shapes_[0].first_figure == 0) {
		single_point_ = true;
	} else if (shapes_.size() == 1 && shapes_[0].type == T_LINESTRING && x_.size() == 2) {
		single_line_ = true;
	}
	if (Size() > MAX_VALUE_BYTES) {
		return EncodeStatus::TooLarge;
	}
	return EncodeStatus::Ok;
}

EncodeStatus SsclrtEncoder::ReadGeometry(const uint8_t *&p, const uint8_t *end, int32_t parent, uint32_t depth,
										 uint8_t expected_type) {
	if (depth > MAX_WRITE_DEPTH) {
		return EncodeStatus::TooDeep;
	}
	if (end - p < 5) {
		return EncodeStatus::Malformed;
	}
	if (p[0] > 1) {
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
		z_ = z;
		m_ = m;
		dims_ = 2 + (z ? 1 : 0) + (m ? 1 : 0);
	} else if (z != z_ || m != m_ || (expected_type != 0 && base != expected_type)) {
		return EncodeStatus::BadMember;
	}
	if (shapes_.size() >= static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
		return EncodeStatus::TooLarge;
	}
	const auto shape = static_cast<int32_t>(shapes_.size());
	shapes_.push_back(Shape{parent, -1, static_cast<uint8_t>(base)});
	switch (base) {
	case T_POINT: {
		if (static_cast<size_t>(end - p) < 8u * dims_) {
			return EncodeStatus::Malformed;
		}
		const double x = ReadF64(p, little);
		const double y = ReadF64(p + 8, little);
		if (std::isnan(x) && std::isnan(y)) {
			p += 8u * dims_;  // DuckDB's POINT EMPTY (K1): a shape with no figure, as the server stores one
			return EncodeStatus::Ok;
		}
		shapes_[shape].first_figure = static_cast<int32_t>(figures_.size());
		figures_.push_back(Figure{1, static_cast<uint32_t>(x_.size())});
		return ReadPoints(p, end, little, 1);
	}
	case T_LINESTRING: {
		uint32_t count;
		if (!ReadU32(p, end, little, count)) {
			return EncodeStatus::Malformed;
		}
		if (count == 0) {
			return EncodeStatus::Ok;
		}
		shapes_[shape].first_figure = static_cast<int32_t>(figures_.size());
		const auto first = static_cast<uint32_t>(x_.size());
		figures_.push_back(Figure{1, first});
		const auto read = ReadPoints(p, end, little, count);
		if (read != EncodeStatus::Ok) {
			return read;
		}
		Line(first, count);
		return EncodeStatus::Ok;
	}
	case T_POLYGON: {
		uint32_t rings;
		if (!ReadU32(p, end, little, rings)) {
			return EncodeStatus::Malformed;
		}
		if (rings == 0) {
			return EncodeStatus::Ok;
		}
		shapes_[shape].first_figure = static_cast<int32_t>(figures_.size());
		for (uint32_t r = 0; r < rings; r++) {
			uint32_t count;
			if (!ReadU32(p, end, little, count)) {
				return EncodeStatus::Malformed;
			}
			if (count == 0) {
				return EncodeStatus::BadMember;
			}
			const auto first = static_cast<uint32_t>(x_.size());
			figures_.push_back(Figure{static_cast<uint8_t>(r == 0 ? 2 : 0), first});
			const auto read = ReadPoints(p, end, little, count);
			if (read != EncodeStatus::Ok) {
				return read;
			}
			const auto ring = Ring(first, count, r == 0);
			if (ring != EncodeStatus::Ok) {
				return ring;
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
		const auto first_figure = figures_.size();
		for (uint32_t i = 0; i < count; i++) {
			const auto read = ReadGeometry(p, end, shape, depth + 1, member);
			if (read != EncodeStatus::Ok) {
				return read;
			}
		}
		if (figures_.size() > first_figure) {
			shapes_[shape].first_figure = static_cast<int32_t>(first_figure);
		}
		return EncodeStatus::Ok;
	}
	}
}

EncodeStatus SsclrtEncoder::ReadPoints(const uint8_t *&p, const uint8_t *end, bool little, uint32_t count) {
	const size_t stride = 8u * dims_;
	if (static_cast<size_t>(end - p) / stride < count) {
		return EncodeStatus::Malformed;
	}
	if (x_.size() + count > std::numeric_limits<uint32_t>::max()) {
		return EncodeStatus::TooLarge;
	}
	for (uint32_t i = 0; i < count; i++, p += stride) {
		const double x = ReadF64(p, little);
		const double y = ReadF64(p + 8, little);
		if (!std::isfinite(x) || !std::isfinite(y)) {
			return EncodeStatus::NotFinite;
		}
		x_.push_back(Positive(x));
		y_.push_back(Positive(y));
		size_t at = 16;
		if (z_) {
			const double z = ReadF64(p + at, little);
			if (std::isinf(z)) {
				return EncodeStatus::NotFinite;
			}
			z_values_.push_back(Positive(z));
			at += 8;
		}
		if (m_) {
			const double m = ReadF64(p + at, little);
			if (std::isinf(m)) {
				return EncodeStatus::NotFinite;
			}
			m_values_.push_back(Positive(m));
		}
	}
	return EncodeStatus::Ok;
}

void SsclrtEncoder::Line(uint32_t first, uint32_t count) {
	// G8: V 0 when fewer than two points differ in X / Y (Z does not count) -- the one line rule the server agrees
	// with on every line of the oracle; its own (a snapped grid, a tolerance) is not reproduced.
	linework_ = true;
	for (uint32_t i = first + 1; i < first + count; i++) {
		if (x_[i] != x_[first] || y_[i] != y_[first]) {
			return;
		}
	}
	valid_ = false;
}

EncodeStatus SsclrtEncoder::Ring(uint32_t first, uint32_t count, bool exterior) {
	linework_ = true;
	const uint32_t last = first + count - 1;
	if (count < 4) {
		return EncodeStatus::ShortRing;
	}
	if (x_[first] != x_[last] || y_[first] != y_[last]) {
		return EncodeStatus::OpenRing;
	}
	// G8: fewer than three distinct points, or all of them collinear: V 0, the server's answer. A point off the
	// line through the first two distinct ones, decided exactly.
	uint32_t second = first;
	for (uint32_t i = first + 1; i <= last && second == first; i++) {
		if (x_[i] != x_[first] || y_[i] != y_[first]) {
			second = i;
		}
	}
	bool area = false;
	for (uint32_t i = second + 1; second != first && i <= last && !area; i++) {
		area = Orient2D(x_[first], y_[first], x_[second], y_[second], x_[i], y_[i]) != 0;
	}
	if (!area) {
		valid_ = false;
	}
	if (geography_) {
		// GDAL's orientation: the polygon is the smaller part of the sphere (H 0); by the ring's signed area in
		// longitude / latitude.
		double signed_area = 0;
		for (uint32_t i = first; i < last; i++) {
			signed_area += x_[i] * y_[i + 1] - x_[i + 1] * y_[i];
		}
		if (exterior ? signed_area < 0 : signed_area > 0) {
			Reverse(first, count);
		}
	}
	return EncodeStatus::Ok;
}

void SsclrtEncoder::Reverse(uint32_t first, uint32_t count) {
	std::reverse(x_.begin() + first, x_.begin() + first + count);
	std::reverse(y_.begin() + first, y_.begin() + first + count);
	if (z_) {
		std::reverse(z_values_.begin() + first, z_values_.begin() + first + count);
	}
	if (m_) {
		std::reverse(m_values_.begin() + first, m_values_.begin() + first + count);
	}
}

EncodeStatus SsclrtEncoder::CheckGeography() const {
	for (size_t i = 0; i < y_.size(); i++) {
		if (y_[i] < -90 || y_[i] > 90) {
			return EncodeStatus::LatitudeOutOfRange;
		}
	}
	// G8: an edge between antipodal points is refused by the server; each figure's consecutive points.
	for (size_t f = 0; f < figures_.size(); f++) {
		const uint32_t first = figures_[f].first_point;
		const uint32_t end = f + 1 < figures_.size() ? figures_[f + 1].first_point : static_cast<uint32_t>(x_.size());
		for (uint32_t i = first; i + 1 < end; i++) {
			if (y_[i] != -y_[i + 1]) {
				continue;
			}
			const bool poles = std::fabs(y_[i]) == 90;
			const double turn = std::fmod(std::fabs(x_[i] - x_[i + 1]), 360.0);
			if (poles || turn == 180) {
				return EncodeStatus::Antipodal;
			}
		}
	}
	return EncodeStatus::Ok;
}

size_t SsclrtEncoder::Size() const {
	const size_t points = x_.size();
	const size_t per_point = 16 + (z_ ? 8 : 0) + (m_ ? 8 : 0);
	if (single_point_ || single_line_) {
		return 6 + points * per_point;
	}
	return 6 + 4 + points * per_point + 4 + 5 * figures_.size() + 4 + 9 * shapes_.size();
}

void SsclrtEncoder::Write(uint8_t *dst, uint32_t srid, bool valid) const {
	uint8_t *d = dst;
	PutU32(d, srid);
	*d++ = 1;
	*d++ = static_cast<uint8_t>((z_ ? 0x01 : 0) | (m_ ? 0x02 : 0) | (valid ? 0x04 : 0) | (single_point_ ? 0x08 : 0) |
								(single_line_ ? 0x10 : 0));
	const bool single = single_point_ || single_line_;
	if (!single) {
		PutU32(d, static_cast<uint32_t>(x_.size()));
	}
	for (size_t i = 0; i < x_.size(); i++) {
		// G3: geography stores latitude first.
		PutF64(d, geography_ ? y_[i] : x_[i]);
		PutF64(d, geography_ ? x_[i] : y_[i]);
	}
	for (size_t i = 0; z_ && i < z_values_.size(); i++) {
		PutF64(d, z_values_[i]);
	}
	for (size_t i = 0; m_ && i < m_values_.size(); i++) {
		PutF64(d, m_values_[i]);
	}
	if (single) {
		return;
	}
	PutU32(d, static_cast<uint32_t>(figures_.size()));
	for (const auto &f : figures_) {
		*d++ = f.attribute;
		PutU32(d, f.first_point);
	}
	PutU32(d, static_cast<uint32_t>(shapes_.size()));
	for (const auto &s : shapes_) {
		PutU32(d, static_cast<uint32_t>(s.parent));
		PutU32(d, static_cast<uint32_t>(s.first_figure));
		*d++ = s.type;
	}
}

}  // namespace ssclrt
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
