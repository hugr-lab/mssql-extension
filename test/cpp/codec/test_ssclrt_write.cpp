// Spec 093 T6 (D6 § Write, DQ-51): a DuckDB GEOMETRY's ISO WKB as the MS-SSCLRT bytes the server stores.
//
// The encoder (codec/clr/ssclrt_write.cpp) against the server's own bytes (G1: every value DuckDB's GEOMETRY
// holds, geometry and geography, Z / M / ZM, a missing Z, EMPTY of each and as a member), byte for byte, V
// included; G1's exceptions named: the bowtie (the server's V is 0; simple checks cannot see a self-crossing ring,
// DQ-51), and the geography polygons stored larger than a hemisphere (written as the smaller one). Then G8's V
// rules (a line 0 only when degenerate; a ring's refusals, its V 0 when it has no area), the exact orientation
// predicate, geography's refusals and ring orientation, and every prefix of every value refused. No SQL Server;
// the server's check is G8's oracle (spec 093 acceptance).

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "codec/clr/ssclrt_wkb.hpp"
#include "codec/clr/ssclrt_write.hpp"
#include "ssclrt_g1_vectors.hpp"

using duckdb::mssql::codec::ssclrt::DescribeEncodeStatus;
using duckdb::mssql::codec::ssclrt::EncodeStatus;
using duckdb::mssql::codec::ssclrt::Orient2D;
using duckdb::mssql::codec::ssclrt::SpatialStatus;
using duckdb::mssql::codec::ssclrt::SsclrtEncoder;
using duckdb::mssql::codec::ssclrt::WkbDecoder;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

std::vector<uint8_t> FromHex(const std::string &h) {
	std::vector<uint8_t> out;
	for (size_t i = 0; i + 1 < h.size(); i += 2) {
		out.push_back(static_cast<uint8_t>(std::stoul(h.substr(i, 2), nullptr, 16)));
	}
	return out;
}

std::string Hex(const std::vector<uint8_t> &b) {
	static const char *digits = "0123456789ABCDEF";
	std::string s;
	for (auto c : b) {
		s += digits[c >> 4];
		s += digits[c & 15];
	}
	return s;
}

std::vector<uint8_t> Encode(SsclrtEncoder &e, const std::vector<uint8_t> &wkb, bool geography, uint32_t srid,
							EncodeStatus &status) {
	status = e.Read(wkb.data(), wkb.size(), geography);
	std::vector<uint8_t> out;
	if (status == EncodeStatus::Ok) {
		out.resize(e.Size());
		status = e.Write(out.data(), srid);
	}
	return out;
}

//! Read, then Write: what only the coordinates show is found on the write.
EncodeStatus StatusOf(SsclrtEncoder &e, const std::vector<uint8_t> &wkb, bool geography) {
	EncodeStatus status;
	Encode(e, wkb, geography, geography ? 4326 : 0, status);
	return status;
}

// WKB builders: little-endian ISO.
struct Wkb {
	std::vector<uint8_t> b;
	Wkb &U8(uint8_t v) {
		b.push_back(v);
		return *this;
	}
	Wkb &U32(uint32_t v) {
		for (int i = 0; i < 4; i++) {
			b.push_back(static_cast<uint8_t>(v >> (8 * i)));
		}
		return *this;
	}
	Wkb &F64(double v) {
		uint64_t bits;
		std::memcpy(&bits, &v, 8);
		for (int i = 0; i < 8; i++) {
			b.push_back(static_cast<uint8_t>(bits >> (8 * i)));
		}
		return *this;
	}
	Wkb &Head(uint32_t type) {
		return U8(1).U32(type);
	}
	Wkb &Line(const std::vector<double> &xy) {
		Head(2).U32(static_cast<uint32_t>(xy.size() / 2));
		for (auto v : xy) {
			F64(v);
		}
		return *this;
	}
	Wkb &Ring(const std::vector<double> &xy) {
		U32(static_cast<uint32_t>(xy.size() / 2));
		for (auto v : xy) {
			F64(v);
		}
		return *this;
	}
};

bool LineValid(const std::vector<double> &xy) {
	SsclrtEncoder e;
	EncodeStatus status;
	Encode(e, Wkb().Line(xy).b, false, 0, status);
	return status == EncodeStatus::Ok && e.Valid();
}

bool MultiLineValid(const std::vector<std::vector<double>> &lines) {
	Wkb w;
	w.Head(5).U32(static_cast<uint32_t>(lines.size()));
	for (const auto &l : lines) {
		w.Line(l);
	}
	SsclrtEncoder e;
	EncodeStatus status;
	Encode(e, w.b, false, 0, status);
	return status == EncodeStatus::Ok && e.Valid();
}

}  // namespace

int main() {
	std::cout << "G1: the encoder's bytes against the server's" << std::endl;
	SsclrtEncoder encoder;
	int compared = 0;
	for (const auto &v : ssclrt_g1::G1) {
		if (v.curve) {
			continue;  // a DuckDB GEOMETRY holds no curve: nothing to write
		}
		const std::string name = v.name;
		const auto stored = FromHex(v.stored);
		const uint32_t srid =
			uint32_t(stored[0]) | uint32_t(stored[1]) << 8 | uint32_t(stored[2]) << 16 | uint32_t(stored[3]) << 24;
		EncodeStatus status;
		auto bytes = Encode(encoder, FromHex(v.wkb), v.geography, srid, status);
		if (status != EncodeStatus::Ok) {
			Check(false, name + ": " + DescribeEncodeStatus(status));
			continue;
		}
		if (name == "bowtie_invalid") {
			// The server's V is 0; the simple checks cannot see a self-crossing ring (DQ-51: spatial_validate can).
			auto expected = stored;
			Check(encoder.HoldsLinework() && bytes.size() == expected.size() && (bytes[5] & 0x04) &&
					  !(expected[5] & 0x04),
				  name + ": V 1 by the simple checks, the server's 0");
			bytes[5] &= static_cast<uint8_t>(~0x04);
			Check(bytes == expected, name + ": the rest byte for byte");
			continue;
		}
		if (name == "g_poly_big" || name == "g_mpoly_big") {
			// Stored larger than a hemisphere (version 2, H); 'client' writes the smaller polygon (DQ-51).
			Check(bytes[4] == 1 && !(bytes[5] & 0x20), name + ": version 1, no H (the smaller polygon)");
			continue;
		}
		compared++;
		Check(bytes == stored, name + (bytes == stored ? "" : ": " + Hex(bytes) + " vs " + v.stored));
	}
	std::cout << "  " << compared << " values compared byte for byte" << std::endl;

	std::cout << "G8: V for lines -- 0 only when fewer than two points differ in X / Y" << std::endl;
	Check(LineValid({0, 0, 1, 1}), "LINESTRING (0 0, 1 1): valid");
	Check(!LineValid({0, 0, 0, 0}), "LINESTRING (0 0, 0 0): not valid");
	Check(!LineValid({0, 0, 0, 0, 0, 0}), "LINESTRING (0 0, 0 0, 0 0): not valid");
	Check(LineValid({0, 0, 0, 0, 1, 1}), "LINESTRING (0 0, 0 0, 1 1): valid");
	Check(LineValid({0, 0, 1e-20, 0}), "LINESTRING (0 0, 1e-20 0): valid (exact)");
	Check(LineValid({0, 0, 2, 0, 1, 0}),
		  "LINESTRING (0 0, 2 0, 1 0): V 1 (the server's 0 is its own rule, not claimed: G8's oracle)");
	Check(LineValid({0, 0, 2, 2, 2, 0, 0, 2}), "LINESTRING (0 0, 2 2, 2 0, 0 2): valid (crossing)");
	Check(MultiLineValid({{0, 0, 1, 1}, {0, 1, 1, 0}}), "MULTILINESTRING crossing: valid");
	Check(!MultiLineValid({{0, 0, 1, 1}, {0, 0, 0, 0}}), "MULTILINESTRING with a degenerate member: not valid");
	{
		SsclrtEncoder e;
		auto zline = Wkb().Head(1002).U32(2).F64(0).F64(0).F64(1).F64(0).F64(0).F64(2).b;
		Check(StatusOf(e, zline, false) == EncodeStatus::Ok && !e.Valid(),
			  "LINESTRING (0 0 1, 0 0 2): not valid (Z does not count)");
	}
	{
		SsclrtEncoder e;
		auto w = Wkb().Head(1).F64(1).F64(2).b;
		Check(StatusOf(e, w, false) == EncodeStatus::Ok && e.Valid() && !e.HoldsLinework(),
			  "a point: valid, no linework for spatial_validate");
		auto mp = Wkb().Head(4).U32(2).Head(1).F64(1).F64(2).Head(1).F64(1).F64(2).b;
		Check(StatusOf(e, mp, false) == EncodeStatus::Ok && e.Valid(), "MULTIPOINT with a repeat: valid");
		auto inf = Wkb().Head(1).F64(INFINITY).F64(2).b;
		Check(StatusOf(e, inf, false) == EncodeStatus::NotFinite, "an infinite X: refused");
		auto nan_line = Wkb().Line({0, 0, NAN, 1}).b;
		Check(StatusOf(e, nan_line, false) == EncodeStatus::NotFinite, "a NaN in a line: refused");
		auto inf_geog = Wkb().Line({0, 0, INFINITY, 1}).b;
		Check(StatusOf(e, inf_geog, true) == EncodeStatus::NotFinite, "an infinity in a geography line: refused");
	}

	std::cout << "Polygons: the simple checks" << std::endl;
	{
		auto poly = [](const std::vector<double> &ring) { return Wkb().Head(3).U32(1).Ring(ring).b; };
		SsclrtEncoder e;
		auto ok = poly({0, 0, 1, 0, 1, 1, 0, 0});
		Check(StatusOf(e, ok, false) == EncodeStatus::Ok && e.Valid() && e.HoldsLinework(),
			  "a closed ring of four points with area: V 1");
		auto open = poly({0, 0, 1, 0, 1, 1, 0, 1});
		Check(StatusOf(e, open, false) == EncodeStatus::OpenRing, "an open ring: refused");
		auto three = poly({0, 0, 1, 0, 0, 0});
		Check(e.Read(three.data(), three.size(), false) == EncodeStatus::ShortRing, "three points: refused");
		auto flat = poly({0, 0, 1, 0, 1, 0, 0, 0});
		Check(StatusOf(e, flat, false) == EncodeStatus::Ok && !e.Valid(), "two distinct points: V 0");
		auto line = poly({0, 0, 1, 0, 2, 0, 0, 0});
		Check(StatusOf(e, line, false) == EncodeStatus::Ok && !e.Valid(), "all collinear: V 0");
		auto bowtie = poly({0, 0, 10, 10, 10, 0, 0, 10, 0, 0});
		Check(StatusOf(e, bowtie, false) == EncodeStatus::Ok && e.Valid(),
			  "a bowtie: V 1 (not seen by the simple checks; ST_MakeValid or spatial_validate)");
	}

	std::cout << "Geography" << std::endl;
	{
		SsclrtEncoder e;
		auto anti = Wkb().Line({0, 0, 180, 0}).b;
		Check(StatusOf(e, anti, true) == EncodeStatus::Antipodal, "(0 0, 180 0): antipodal, refused");
		auto poles = Wkb().Line({0, -90, 0, 90}).b;
		Check(StatusOf(e, poles, true) == EncodeStatus::Antipodal, "pole to pole: refused");
		auto far = Wkb().Line({-170, 0, 170, 0}).b;
		Check(StatusOf(e, far, true) == EncodeStatus::Ok, "(-170 0, 170 0): taken");
		auto lat = Wkb().Head(1).F64(10).F64(91).b;
		Check(StatusOf(e, lat, true) == EncodeStatus::LatitudeOutOfRange, "latitude 91: refused");
		Check(StatusOf(e, lat, false) == EncodeStatus::Ok, "the same as geometry: taken");
		// A clockwise exterior ring is written counterclockwise: the server's g_poly bytes.
		auto cw = Wkb().Head(3).U32(1).Ring({0, 0, 0, 10, 10, 10, 10, 0, 0, 0}).b;
		EncodeStatus status;
		auto bytes = Encode(e, cw, true, 4326, status);
		std::string g_poly;
		for (const auto &v : ssclrt_g1::G1) {
			if (std::string(v.name) == "g_poly") {
				g_poly = v.stored;
			}
		}
		Check(status == EncodeStatus::Ok && Hex(bytes) == g_poly, "a clockwise geography ring: the server's g_poly");
		auto geometry_cw = Encode(e, cw, false, 0, status);
		Check(status == EncodeStatus::Ok && geometry_cw[10 + 16] == 0 && geometry_cw[10 + 16 + 8 + 7] == 0x40,
			  "the same ring as geometry: kept as given");
	}

	std::cout << "Geography: a ring across the antimeridian, its edges the short way round (#706)" << std::endl;
	{
		// POLYGON ((179 0, -179 0, -179 1, 179 1, 179 0)): counterclockwise on the sphere, 24,619 km2, clockwise in the
		// longitude / latitude plane, where its edge from 179 to -179 runs the long way round. The server's own bytes
		// (geography::STGeomFromText, 2022): kept as given, version 1, V 1. Written as given either way round.
		const std::string server =
			"E6100000010405000000000000000000000000000000006066400000000000000000000000000060"
			"66C0000000000000F03F00000000006066C0000000000000F03F000000000060664000000000000000"
			"0000000000006066400100000002000000000100000"
			"0FFFFFFFF0000000003";
		SsclrtEncoder e;
		EncodeStatus status;
		auto ccw =
			Encode(e, Wkb().Head(3).U32(1).Ring({179, 0, -179, 0, -179, 1, 179, 1, 179, 0}).b, true, 4326, status);
		Check(status == EncodeStatus::Ok && Hex(ccw) == server,
			  "counterclockwise on the sphere: kept as given, the server's bytes (" + Hex(ccw) + ")");
		auto cw =
			Encode(e, Wkb().Head(3).U32(1).Ring({179, 0, 179, 1, -179, 1, -179, 0, 179, 0}).b, true, 4326, status);
		Check(status == EncodeStatus::Ok && Hex(cw) == server, "clockwise on the sphere: turned, the same bytes");
		// A hole across it: clockwise, so the counterclockwise one is turned.
		auto holed = Encode(e,
							Wkb()
								.Head(3)
								.U32(2)
								.Ring({170, -10, -170, -10, -170, 10, 170, 10, 170, -10})
								.Ring({179, -1, -179, -1, -179, 1, 179, 1, 179, -1})
								.b,
							true, 4326, status);
		double hole_second_lon;
		std::memcpy(&hole_second_lon, holed.data() + 10 + 16 * 5 + 16 + 8, 8);	// latitude first
		Check(status == EncodeStatus::Ok && hole_second_lon == 179,
			  "a hole across it written clockwise on the sphere (its second point 179 1)");
		// As geometry the ring is planar and kept as given.
		auto planar =
			Encode(e, Wkb().Head(3).U32(1).Ring({179, 0, -179, 0, -179, 1, 179, 1, 179, 0}).b, false, 0, status);
		double second_x;
		std::memcpy(&second_x, planar.data() + 10 + 16, 8);
		Check(status == EncodeStatus::Ok && second_x == -179, "the same ring as geometry: kept as given");
	}

	std::cout
		<< "Geography: a ring round a pole or on one, decided on the sphere by its smaller side (the review of #720)"
		<< std::endl;
	{
		SsclrtEncoder e;
		EncodeStatus status;
		// The point k's latitude and longitude as stored (latitude first, after the 10-byte head); V is 0x04 at 5.
		const auto lat = [](const std::vector<uint8_t> &b, size_t k) {
			double v;
			std::memcpy(&v, b.data() + 10 + 16 * k, 8);
			return v;
		};
		const auto lon = [](const std::vector<uint8_t> &b, size_t k) {
			double v;
			std::memcpy(&v, b.data() + 10 + 16 * k + 8, 8);
			return v;
		};
		const auto valid = [](const std::vector<uint8_t> &b) { return (b[5] & 0x04) != 0; };
		const auto ring = [&](const std::vector<double> &points) {
			return Encode(e, Wkb().Head(3).U32(1).Ring(points).b, true, 4326, status);
		};
		const auto backwards = [](std::vector<double> xy) {
			std::vector<double> r;
			for (size_t k = xy.size(); k >= 2; k -= 2) {
				r.push_back(xy[k - 2]);
				r.push_back(xy[k - 1]);
			}
			return r;
		};
		// Written either way round, the same bytes; read back and written again, the same bytes (the fixed point).
		const auto settled = [&](const std::vector<double> &points, const std::string &what) {
			EncodeStatus a_status, b_status, c_status;
			auto a = Encode(e, Wkb().Head(3).U32(1).Ring(points).b, true, 4326, a_status);
			auto b = Encode(e, Wkb().Head(3).U32(1).Ring(backwards(points)).b, true, 4326, b_status);
			WkbDecoder decoder;
			const bool read =
				a_status == EncodeStatus::Ok && decoder.Read(a.data(), a.size(), true, false) == SpatialStatus::Ok;
			std::vector<char> wkb(read ? decoder.Size() : 0);
			if (read) {
				decoder.Write(wkb.data());
			}
			auto c = Encode(e, std::vector<uint8_t>(wkb.begin(), wkb.end()), true, 4326, c_status);
			Check(read && b_status == EncodeStatus::Ok && c_status == EncodeStatus::Ok && a == b && a == c,
				  what + ": both ways round alike, and written again alike");
			return a;
		};
		// A north cap of 0.25 % of the sphere: eastward round the pole, the cap on its left (STArea 1,251,381 km2 as
		// stored). Was written as the rest of the globe both ways round.
		auto north = settled({0, 80, 90, 85, 180, 80, -90, 85, 0, 80}, "a north cap");
		Check(lon(north, 1) == 90 && valid(north), "a north cap: eastward, valid");
		// A south cap: westward round its pole.
		auto south = settled({0, -80, 90, -85, 180, -80, -90, -85, 0, -80}, "a south cap");
		Check(lon(south, 1) == -90, "a south cap: westward");
		// One latitude, no area in the plane: valid on the sphere, as STIsValid answers.
		auto flat = settled({0, 80, 120, 80, -120, 80, 0, 80}, "a cap of one latitude");
		Check(lon(flat, 1) == 120 && valid(flat), "a cap of one latitude: eastward, valid");
		// Longitudes past a turn (0 -> 600 is the edge 0 -> -120 the short way): the same cap, valid.
		auto far = ring({0, 80, 120, 80, 600, 80, 0, 80});
		Check(status == EncodeStatus::Ok && lon(far, 1) == 120 && lon(far, 2) == 600 && valid(far),
			  "a longitude past 540: the short way, the cap eastward, valid");
		// Round the pole twice: the ring crosses itself, not valid (STIsValid 0).
		auto twice = ring({0, 80, 120, 80, -120, 80, 0, 80, 120, 80, -120, 80, 0, 80});
		Check(status == EncodeStatus::Ok && !valid(twice), "round the pole twice: not valid");
		// At two latitudes too (the plane's V said 1: not collinear), as the server's STIsValid says (the review of
		// #720).
		auto twice_apart = ring({0, 80, 120, 80, -120, 80, 0, 70, 120, 70, -120, 70, 0, 80});
		Check(status == EncodeStatus::Ok && !valid(twice_apart), "round the pole twice at two latitudes: not valid");
		// A ring on the equator whose angles sum to 2 pi exactly (at -O1 and up): a hemisphere, valid either way round
		// (its V fell back to the plane's 0), and written again alike.
		const std::vector<double> equator = {163.03300831413981, 0, -128.17033367941062, 0, -42.757973543238961, 0,
											 43.367227712963768, 0, 163.03300831413981,	 0};
		for (const auto &points : {equator, backwards(equator)}) {
			auto once = ring(points);
			WkbDecoder decoder;
			const bool read =
				status == EncodeStatus::Ok && decoder.Read(once.data(), once.size(), true, false) == SpatialStatus::Ok;
			std::vector<char> wkb(read ? decoder.Size() : 0);
			if (read) {
				decoder.Write(wkb.data());
			}
			auto again = Encode(e, std::vector<uint8_t>(wkb.begin(), wkb.end()), true, 4326, status);
			Check(read && status == EncodeStatus::Ok && valid(once) && again == once,
				  "a hemisphere on the equator: valid, written again alike");
		}
		// A 20-degree wedge across the antimeridian to the pole (212,858 km2): that vertex's longitude means nothing,
		// so 0 90 and 180 90 decide alike (0 90 stored the rest of the globe).
		auto wedge0 = settled({-170, 80, 170, 80, 0, 90, -170, 80}, "a wedge to the pole at 0 90");
		Check(lat(wedge0, 1) == 90 && lon(wedge0, 2) == 170, "the wedge at 0 90: counterclockwise");
		auto wedge180 = settled({-170, 80, 170, 80, 180, 90, -170, 80}, "the wedge at 180 90");
		Check(lat(wedge180, 1) == 90 && lon(wedge180, 2) == 170, "the wedge at 180 90: the same decision");
		// The pole first, and two vertices on it.
		auto first = settled({0, 90, -170, 80, 170, 80, 0, 90}, "the wedge starting at the pole");
		Check(lon(first, 1) == 170, "the wedge starting at the pole: counterclockwise");
		settled({-170, 80, 170, 80, 10, 90, 50, 90, -170, 80}, "the wedge with two vertices on the pole");
		// A ring through the pole round the other one: 0.6645 of the globe as given, so turned (0.3355).
		auto through = settled({0, 90, 0, -80, 120, -80, -120, -80, 0, 90}, "a ring from the pole round the other");
		Check(lon(through, 1) == -120, "a ring from the pole round the other: turned, the smaller side");
		// An edge of exactly 180 degrees runs over the pole its latitudes lean to (1,253,709 km2 as given).
		auto over = settled({0, 80, 90, 80, -90, 80, 0, 80}, "an edge over the pole");
		Check(lon(over, 1) == 90 && valid(over), "an edge over the pole: kept as given, valid");
		// Edges of 179 degrees bulge far from their end points' latitudes: 0.3327 of the globe as given (an
		// approximation by the end points' latitudes turned it).
		// 0 1, 179 1, then 180, -179, ..., -1 at -2, then back to 0 1.
		std::vector<double> bulge = {0, 1, 179, 1, 180, -2};
		for (int x = -179; x <= -1; x++) {
			bulge.push_back(x);
			bulge.push_back(-2);
		}
		bulge.push_back(0);
		bulge.push_back(1);
		auto bulged = settled(bulge, "a ring of 179-degree edges");
		Check(lon(bulged, 1) == 179, "a ring of 179-degree edges: kept as given, the smaller side");
		// The fuzzer's: the pole first, the ring otherwise across the antimeridian (its reverse picked another start).
		settled({0, 90, -90, 10, 6e-14, -20, 0, -30, 1.17e-13, -10, 90, 10, 170, 10, -170, 10, 0, 90},
				"the pole first, a start of the review's");
		// The second review's: a longitude of 2^53 degrees or more (its whole turns rounded differently each way), an
		// equator ring at irregular longitudes (a fused multiply-add rounded the edge walked back differently), an edge
		// whose numerator is zero with a negative denominator (atan2 answered pi both ways).
		settled({-6748624.0753688309, 57.939448261907899, 1.2970366926827028e+19, -32.31785408562537,
				 3.3204139332677193e+21, 70.856554165026665, -6748624.0753688309, 57.939448261907899},
				"huge longitudes");
		settled({-141, 0, 13, 0, 18, 0, 170, 0, -141, 0}, "an equator ring at irregular longitudes");
		settled({54.947654566057679, 90, -116.56505117707799, -77.219046334345791, -116.56505117707799,
				 -82.419852361102755, 54.947654566057679, 90},
				"an edge along the meridian of c's antipode");
		// A spike through a pole bounds no area: V stays the plane's (STIsValid 0); a ring from the pole whose points
		// line up in the plane does (STIsValid 1, 216,034 km2).
		auto spike = ring({-2.93, -90, -2.93, -74.27, -2.93, 50.18, -2.93, -90});
		Check(status == EncodeStatus::Ok && !valid(spike), "a spike through a pole: not valid");
		auto fan = ring({0, 90, 10, 80, 20, 70, 0, 90});
		Check(status == EncodeStatus::Ok && valid(fan),
			  "a ring from the pole, its points in a line of the plane: valid");
		// A coordinate not finite in a ring on a pole: refused, at once.
		auto nan = ring({0, 90, std::nan(""), 80, 20, 70, 0, 90});
		Check(status == EncodeStatus::NotFinite, "a NaN in a ring on a pole: refused");
		// A hole round a pole is the other way round: the hole's smaller side on its right.
		auto holed = Encode(e,
							Wkb()
								.Head(3)
								.U32(2)
								.Ring({0, 70, 90, 70, 180, 70, -90, 70, 0, 70})
								.Ring({0, 85, 90, 85, 180, 85, -90, 85, 0, 85})
								.b,
							true, 4326, status);
		Check(status == EncodeStatus::Ok && lon(holed, 1) == 90 && lon(holed, 6) == -90,
			  "a band round the pole: its outer ring eastward, its hole westward");
	}

	std::cout << "A value with no point: no Z / M flag, as the server stores it (#707)" << std::endl;
	{
		// STGeomFromWKB of MULTILINESTRING ZM EMPTY (3005) and POLYGON Z EMPTY (1003) on 2022: properties 04, as the
		// untagged values.
		SsclrtEncoder e;
		EncodeStatus status;
		auto mls = Encode(e, Wkb().Head(3005).U32(0).b, false, 0, status);
		Check(status == EncodeStatus::Ok && Hex(mls) == "000000000104000000000000000001000000FFFFFFFFFFFFFFFF05",
			  "MULTILINESTRING ZM EMPTY: the server's bytes (" + Hex(mls) + ")");
		auto poly = Encode(e, Wkb().Head(1003).U32(0).b, false, 0, status);
		Check(status == EncodeStatus::Ok && Hex(poly) == "000000000104000000000000000001000000FFFFFFFFFFFFFFFF03",
			  "POLYGON Z EMPTY: the server's bytes");
		// As geography too (measured on 2022: the same properties, HasZ 0).
		auto geography_poly = Encode(e, Wkb().Head(1003).U32(0).b, true, 4326, status);
		Check(status == EncodeStatus::Ok &&
				  Hex(geography_poly) == "E61000000104000000000000000001000000FFFFFFFFFFFFFFFF03",
			  "POLYGON Z EMPTY as geography: the server's bytes");
		// A value with points keeps its flags.
		auto z = Encode(e, Wkb().Head(1002).U32(2).F64(0).F64(0).F64(1).F64(1).F64(1).F64(2).b, false, 0, status);
		Check(status == EncodeStatus::Ok && (z[5] & 0x01) != 0, "a LINESTRING Z with points: Z kept");
	}

	std::cout << "Geography: a ring and its reverse are written alike (the fixed point of write, read, write)"
			  << std::endl;
	{
		// A ring written backwards and read back must be written again as it was: its V and its orientation are the
		// points', not their order's (fuzz_ssclrt_write: an exterior ring of near-subnormal coordinates read as
		// collinear in one order, its orient2d products underflowing, and not in the other).
		auto reversed = [](std::vector<double> xy) {
			std::vector<double> back;
			for (size_t i = xy.size(); i >= 2; i -= 2) {
				back.push_back(xy[i - 2]);
				back.push_back(xy[i - 1]);
			}
			return back;
		};
		struct Case {
			const char *what;
			std::vector<double> ring;
		};
		const double t = 2.7516420536595187e-135;
		const std::vector<Case> cases = {
			{"a square", {0, 0, 10, 0, 10, 10, 0, 10, 0, 0}},
			{"near-subnormal coordinates", {0, 0, 0, 1.79570413737339e-307, t, t, t, 3.16e-322, 0, 0}},
			{"touching itself at its lowest vertex (the exact area decides)",
			 {0, 0, 2, 1, 1, 2, 0, 0, -1, 2, -2, 1, 0, 0}},
			{"its lowest vertex's turn straight (the exact area decides)", {0, 0, 1, 0, 2, 0, 1, 5, 0, 0}},
			{"a bowtie", {0, 0, 10, 10, 10, 0, 0, 10, 0, 0}},
		};
		SsclrtEncoder e;
		for (const auto &c : cases) {
			EncodeStatus a_status, b_status;
			auto a = Encode(e, Wkb().Head(3).U32(1).Ring(c.ring).b, true, 4326, a_status);
			auto b = Encode(e, Wkb().Head(3).U32(1).Ring(reversed(c.ring)).b, true, 4326, b_status);
			Check(a_status == EncodeStatus::Ok && b_status == EncodeStatus::Ok && a == b,
				  std::string(c.what) + ": one set of bytes");
		}
		// No area, no orientation: each direction kept as given, and written back alike.
		const std::vector<double> flat = {0, 0, 1, 1, 2, 2, 0, 0};
		EncodeStatus status;
		auto once = Encode(e, Wkb().Head(3).U32(1).Ring(flat).b, true, 4326, status);
		WkbDecoder decoder;
		Check(status == EncodeStatus::Ok && decoder.Read(once.data(), once.size(), true, false) == SpatialStatus::Ok,
			  "all collinear: written and read");
		std::vector<char> wkb(decoder.Size());
		decoder.Write(wkb.data());
		auto twice = Encode(e, std::vector<uint8_t>(wkb.begin(), wkb.end()), true, 4326, status);
		Check(status == EncodeStatus::Ok && twice == once && !e.Valid(), "all collinear: kept as given, V 0");
	}

	std::cout << "Orient2D: exact" << std::endl;
	Check(Orient2D(0.5, 0.5, 12, 12, 24, 24) == 0, "(0.5 0.5) (12 12) (24 24): collinear");
	Check(Orient2D(0, 0, 1, 1, 1, 1 + 1e-15) > 0, "a point 1e-15 above: left");
	Check(Orient2D(0.1, 0.1, 0.2, 0.2, 0.3, 0.3) == 0, "three points on y = x: collinear whatever their doubles");
	Check(Orient2D(0, 0, 3, 1, 6, 2) == 0, "(0 0) (3 1) (6 2): collinear");
	Check(Orient2D(0, 0, 3, 1, 6, std::nextafter(2.0, 3.0)) > 0, "(6, 2 + 1 ulp): left, where the naive sum is 0");
	Check(Orient2D(0.5, 0.5, 12, 12, 24, 24 + std::ldexp(1.0, -48)) > 0,
		  "Shewchuk's case: (24, 24 + 2^-48) left of (0.5 0.5)-(12 12)");

	std::cout << "Every prefix refused" << std::endl;
	{
		int refused = 0, total = 0;
		for (const auto &v : ssclrt_g1::G1) {
			if (v.curve) {
				continue;
			}
			const auto wkb = FromHex(v.wkb);
			for (size_t n = 0; n < wkb.size(); n++) {
				total++;
				refused += encoder.Read(wkb.data(), n, v.geography) != EncodeStatus::Ok ? 1 : 0;
			}
			auto longer = wkb;
			longer.push_back(0);
			total++;
			refused += encoder.Read(longer.data(), longer.size(), v.geography) == EncodeStatus::Malformed ? 1 : 0;
		}
		Check(refused == total, std::to_string(refused) + " of " + std::to_string(total) + " prefixes / longer values");
		auto ewkb = FromHex("0101000020E6100000000000000000F03F0000000000000040");
		Check(encoder.Read(ewkb.data(), ewkb.size(), false) == EncodeStatus::UnknownType, "EWKB with an SRID: refused");
	}

	std::cout << (failures ? "FAILED: " + std::to_string(failures) : std::string("PASSED")) << std::endl;
	return failures ? 1 : 0;
}
