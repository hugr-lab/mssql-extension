// Spec 093 T5 (D6): geometry / geography's MS-SSCLRT bytes as ISO WKB.
//
// The kernel (codec/clr/ssclrt_wkb.cpp) against the server's own answers (experiment G1,
// specs/093-type-kernels/measured/G1.md: 64 values stored by SQL Server 2019, 2022 and 2025 alike, and an
// invalid instance): every OGC type, EMPTY of each, holes, collections, Z / M / ZM, a missing Z, the
// curves and FullGlobe, geography in SRIDs 4326, 4269 and 104001. Each value's expected WKB is its
// AsBinaryZM() byte for byte, except where a POINT EMPTY is stored (the value, a MULTIPOINT member, a
// collection member): DuckDB's POINT EMPTY there, a point of NaN coordinates (owner, 2026-11-20). Then
// DuckDB's own WKB reader takes every non-curve output, every prefix of every value is refused, malformed
// values each with their own status, and the read path: a stream's column through the RowStager and the
// per-value TypeConverter, under geometry_as 'geometry' / 'wkb' / 'native'. No SQL Server; the server's
// check is test/sql/types/spatial_read.test.

#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "codec/clr/ssclrt_wkb.hpp"
#include "codec/staging/row_stager.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/geometry.hpp"
#include "duckdb/common/types/string_heap.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/types/vector.hpp"
#include "ssclrt_g1_vectors.hpp"
#include "tds/encoding/type_converter.hpp"
#include "tds/tds_column_metadata.hpp"

using duckdb::idx_t;
using duckdb::LogicalType;
using duckdb::mssql::codec::ssclrt::SpatialStatus;
using duckdb::mssql::codec::ssclrt::ToWkb;
using duckdb::tds::ColumnMetadata;
using duckdb::tds::GeometryAs;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

std::vector<uint8_t> FromHex(const std::string &h) {
	std::vector<uint8_t> b;
	for (size_t i = 0; i + 1 < h.size(); i += 2) {
		b.push_back(static_cast<uint8_t>(std::stoi(h.substr(i, 2), nullptr, 16)));
	}
	return b;
}

std::string ToHex(const std::string &b) {
	static const char *digits = "0123456789ABCDEF";
	std::string h;
	for (unsigned char c : b) {
		h += digits[c >> 4];
		h += digits[c & 15];
	}
	return h;
}

const char *StatusName(SpatialStatus s) {
	return duckdb::mssql::codec::ssclrt::DescribeStatus(s);
}

SpatialStatus Decode(const std::vector<uint8_t> &b, bool geography, bool curves, std::string &out) {
	out.clear();
	return ToWkb(b.data(), b.size(), geography, curves, out);
}

using ssclrt_g1::G1;
using ssclrt_g1::Vector1;

void TestServerValues() {
	std::cout << "G1: the server's stored values against its AsBinaryZM()" << std::endl;
	int geometry_ok = 0, wkb_ok = 0, duckdb_ok = 0, curves = 0;
	duckdb::StringHeap heap;
	for (const auto &v : G1) {
		const auto stored = FromHex(v.stored);
		std::string out;
		// geometry_as 'wkb': every value, the curves and FullGlobe in their ISO forms.
		const auto wkb_status = Decode(stored, v.geography, true, out);
		if (wkb_status == SpatialStatus::Ok && ToHex(out) == v.wkb) {
			wkb_ok++;
		} else {
			std::cout << "    wkb " << v.name << ": " << StatusName(wkb_status) << " " << ToHex(out) << "\n      want "
					  << v.wkb << std::endl;
		}
		// geometry_as 'geometry': the same bytes, or NotGeometry for a curve with nothing written.
		const auto geometry_status = Decode(stored, v.geography, false, out);
		if (v.curve) {
			curves++;
			if (geometry_status == SpatialStatus::NotGeometry && out.empty()) {
				geometry_ok++;
			} else {
				std::cout << "    geometry " << v.name << ": " << StatusName(geometry_status) << std::endl;
			}
			continue;
		}
		if (geometry_status == SpatialStatus::Ok && ToHex(out) == v.wkb) {
			geometry_ok++;
		} else {
			std::cout << "    geometry " << v.name << ": " << StatusName(geometry_status) << std::endl;
		}
		// What the kernel writes into a GEOMETRY vector is a GEOMETRY DuckDB's own reader takes as it is.
		duckdb::string_t result;
		bool taken = false;
		try {
			taken = duckdb::Geometry::FromBinary(duckdb::string_t(out.data(), static_cast<uint32_t>(out.size())),
												 result, heap, true);
		} catch (std::exception &e) {
			std::cout << "    duckdb " << v.name << ": " << e.what() << std::endl;
		}
		if (taken && std::string(result.GetData(), result.GetSize()) == out) {
			duckdb_ok++;
		} else if (taken) {
			std::cout << "    duckdb " << v.name << ": rewritten" << std::endl;
		}
	}
	const int count = static_cast<int>(sizeof(G1) / sizeof(G1[0]));
	Check(wkb_ok == count, "geometry_as 'wkb': " + std::to_string(wkb_ok) + " of " + std::to_string(count) +
							   " values give the server's WKB (POINT EMPTY as DuckDB's)");
	Check(geometry_ok == count, "geometry_as 'geometry': " + std::to_string(geometry_ok) + " of " +
									std::to_string(count) + ", " + std::to_string(curves) +
									" curves / FullGlobe NotGeometry");
	Check(duckdb_ok == count - curves, "DuckDB's GEOMETRY takes " + std::to_string(duckdb_ok) + " of " +
										   std::to_string(count - curves) +
										   " outputs unchanged (little-endian ISO WKB is its storage)");
	Check(curves == 11, "11 curve / FullGlobe values among them");
}

const Vector1 &Find(const std::string &name, bool geography) {
	for (const auto &v : G1) {
		if (name == v.name && geography == v.geography) {
			return v;
		}
	}
	std::cout << "no vector " << name << std::endl;
	std::abort();
}

void TestDetails() {
	std::cout << "What the mapping says, value by value" << std::endl;
	std::string out;
	uint32_t srid = 0;
	// G3: geography stored latitude first, WKB longitude first.
	const auto point = FromHex(Find("g_point_api", true).stored);
	Check(ToWkb(point.data(), point.size(), true, false, out, &srid) == SpatialStatus::Ok &&
			  ToHex(out) == "010100000000000000000024400000000000004940" && srid == 4326,
		  "geography::Point(50, 10, 4326): POINT(10 50), SRID 4326 read");
	out.clear();
	Check(ToWkb(point.data(), point.size(), false, false, out) == SpatialStatus::Ok &&
			  ToHex(out) == "010100000000000000000049400000000000002440",
		  "the same bytes read as geometry: no swap");
	const auto unit = FromHex(Find("g_unit_sphere", true).stored);
	out.clear();
	Check(ToWkb(unit.data(), unit.size(), true, false, out, &srid) == SpatialStatus::Ok && srid == 104001,
		  "SRID 104001 read, not checked (DQ-45)");
	// A missing Z stored as 0xFFF8... comes out as the canonical NaN.
	const auto partial = FromHex(Find("line_zpartial", false).stored);
	Check(Decode(partial, false, false, out) == SpatialStatus::Ok &&
			  ToHex(out).find("000000000000F87F") != std::string::npos &&
			  ToHex(out).find("000000000000F8FF") == std::string::npos,
		  "LINESTRING(0 0 1, 1 1): the missing Z as 0x7FF8000000000000");
	// POINT EMPTY: DuckDB's, two NaN.
	Check(Decode(FromHex(Find("point_empty", false).stored), false, false, out) == SpatialStatus::Ok &&
			  ToHex(out) == "0101000000000000000000F87F000000000000F87F",
		  "POINT EMPTY: a point of two NaN, not the server's MULTIPOINT EMPTY");
	// A collection whose only member is EMPTY: members, no figure, the member's figure offset -1 (measured on
	// SQL Server 17.0, review of #594), read, not refused as malformed. The member is DuckDB's POINT EMPTY.
	Check(Decode(FromHex("000000000104000000000000000002000000FFFFFFFFFFFFFFFF0700000000FFFFFFFF01"), false, false,
				 out) == SpatialStatus::Ok &&
			  ToHex(out) ==
				  "010700000001000000"
				  "0101000000000000000000F87F000000000000F87F",
		  "GEOMETRYCOLLECTION(POINT EMPTY): one member, a point of two NaN");
	Check(Decode(FromHex("000000000104000000000000000002000000FFFFFFFFFFFFFFFF0400000000FFFFFFFF01"), false, false,
				 out) == SpatialStatus::Ok &&
			  ToHex(out) ==
				  "010400000001000000"
				  "0101000000000000000000F87F000000000000F87F",
		  "MULTIPOINT(EMPTY): one member, a point of two NaN");
	// FullGlobe under 'wkb' is the server's type 126.
	Check(Decode(FromHex(Find("g_fullglobe", true).stored), true, true, out) == SpatialStatus::Ok &&
			  ToHex(out) == "017E000000",
		  "FullGlobe under 'wkb': 017E000000");
}

//===--------------------------------------------------------------------===//
// Malformed values: each refused with its own status, never read past
//===--------------------------------------------------------------------===//

//! A little-endian builder for hand-made values.
struct Bytes {
	std::vector<uint8_t> b;
	Bytes &U8(uint8_t v) {
		b.push_back(v);
		return *this;
	}
	Bytes &U32(uint32_t v) {
		for (int i = 0; i < 4; i++) {
			b.push_back(static_cast<uint8_t>(v >> (8 * i)));
		}
		return *this;
	}
	Bytes &I32(int32_t v) {
		return U32(static_cast<uint32_t>(v));
	}
	Bytes &F64(double d) {
		uint64_t bits;
		std::memcpy(&bits, &d, 8);
		for (int i = 0; i < 8; i++) {
			b.push_back(static_cast<uint8_t>(bits >> (8 * i)));
		}
		return *this;
	}
	//! SRID 0, the version, the properties.
	Bytes &Header(uint8_t version, uint8_t properties) {
		return U32(0).U8(version).U8(properties);
	}
	Bytes &Figure(uint8_t attribute, uint32_t first_point) {
		return U8(attribute).U32(first_point);
	}
	Bytes &Shape(int32_t parent, int32_t figure, uint8_t type) {
		return I32(parent).I32(figure).U8(type);
	}
};

//! `depth` collections nested in each other around one point.
std::vector<uint8_t> Nested(uint32_t depth) {
	Bytes v;
	v.Header(1, 0x04).U32(1).F64(1).F64(2).U32(1).Figure(1, 0).U32(depth + 1);
	for (uint32_t d = 0; d < depth; d++) {
		v.Shape(static_cast<int32_t>(d) - 1, 0, 7);
	}
	v.Shape(static_cast<int32_t>(depth) - 1, 0, 1);
	return v.b;
}

void Refused(const std::vector<uint8_t> &b, SpatialStatus want, const std::string &what) {
	std::string out = "keep";
	const auto got = ToWkb(b.data(), b.size(), false, true, out);
	Check(got == want && out == "keep", what + ": " + StatusName(got));
}

void TestMalformed() {
	std::cout << "Malformed values" << std::endl;
	// Every prefix of every server value is refused (and read inside its bytes: under ASan in the fuzzer).
	int prefixes = 0, refused = 0;
	for (const auto &v : G1) {
		const auto stored = FromHex(v.stored);
		for (size_t n = 0; n < stored.size(); n++) {
			std::string out;
			prefixes++;
			if (ToWkb(stored.data(), n, v.geography, true, out) != SpatialStatus::Ok && out.empty()) {
				refused++;
			} else {
				std::cout << "    " << v.name << " cut at " << n << " was read" << std::endl;
			}
		}
	}
	Check(refused == prefixes, "every one of " + std::to_string(prefixes) + " prefixes of the G1 values refused");

	Refused(Bytes().Header(1, 0x0C).b, SpatialStatus::Truncated, "a header and no point");
	Refused(FromHex("0000000001"), SpatialStatus::Truncated, "five bytes");
	Refused(Bytes().Header(3, 0x0C).F64(1).F64(2).b, SpatialStatus::BadVersion, "version 3");
	Refused(Bytes().Header(1, 0x4C).F64(1).F64(2).b, SpatialStatus::BadProperties, "property bit 0x40");
	Refused(Bytes().Header(1, 0x1C).F64(1).F64(2).b, SpatialStatus::BadProperties, "P and L together");
	Refused(Bytes().Header(1, 0x0C).F64(1).F64(2).U8(0).b, SpatialStatus::TrailingBytes, "a byte after a point");
	Refused(Bytes().Header(1, 0x04).U32(0xFFFFFFFF).b, SpatialStatus::Truncated, "2^32 - 1 points claimed");
	Refused(Bytes().Header(1, 0x04).U32(0).U32(0).U32(0).b, SpatialStatus::BadShape, "no shape at all");
	Refused(Bytes().Header(1, 0x04).U32(1).F64(1).F64(2).U32(1).Figure(1, 2).U32(1).Shape(-1, 0, 1).b,
			SpatialStatus::BadFigure, "a figure starting past the points");
	Refused(Bytes()
				.Header(1, 0x04)
				.U32(2)
				.F64(1)
				.F64(2)
				.F64(3)
				.F64(4)
				.U32(2)
				.Figure(1, 1)
				.Figure(1, 0)
				.U32(1)
				.Shape(-1, 0, 2)
				.b,
			SpatialStatus::BadFigure, "figures out of order");
	Refused(Bytes().Header(1, 0x04).U32(1).F64(1).F64(2).U32(1).Figure(4, 0).U32(1).Shape(-1, 0, 1).b,
			SpatialStatus::BadFigure, "figure attribute 4");
	Refused(Bytes().Header(1, 0x04).U32(1).F64(1).F64(2).U32(1).Figure(1, 0).U32(1).Shape(0, 0, 1).b,
			SpatialStatus::BadShape, "the first shape with a parent");
	Refused(Bytes().Header(1, 0x04).U32(1).F64(1).F64(2).U32(1).Figure(1, 0).U32(1).Shape(-1, 1, 1).b,
			SpatialStatus::BadShape, "a shape's figure past the figures");
	Refused(Bytes().Header(1, 0x04).U32(1).F64(1).F64(2).U32(1).Figure(1, 0).U32(1).Shape(-1, -2, 1).b,
			SpatialStatus::BadShape, "a figure of -2");
	Refused(Bytes().Header(1, 0x04).U32(2).F64(1).F64(2).F64(3).F64(4).U32(1).Figure(1, 0).U32(1).Shape(-1, 0, 1).b,
			SpatialStatus::BadShape, "a POINT of two points");
	Refused(Bytes()
				.Header(1, 0x04)
				.U32(2)
				.F64(1)
				.F64(2)
				.F64(3)
				.F64(4)
				.U32(1)
				.Figure(1, 0)
				.U32(2)
				.Shape(-1, 0, 4)
				.Shape(0, 0, 2)
				.b,
			SpatialStatus::BadShape, "a MULTIPOINT holding a LINESTRING");
	Refused(Bytes().Header(1, 0x04).U32(1).F64(1).F64(2).U32(1).Figure(1, 0).U32(2).Shape(-1, 0, 1).Shape(0, 0, 1).b,
			SpatialStatus::BadShape, "a POINT holding a member");
	Refused(Bytes().Header(1, 0x04).U32(1).F64(1).F64(2).U32(1).Figure(1, 0).U32(2).Shape(-1, 0, 7).Shape(1, 0, 1).b,
			SpatialStatus::BadShape, "a member naming itself its parent");
	// The shapes in depth-first order: GC(GC(POINT), POINT) stored with the second POINT's parent the
	// inner collection's parent is read; one whose parent is a collection already closed is not.
	Bytes nested;
	nested.Header(1, 0x04).U32(2).F64(1).F64(2).F64(3).F64(4).U32(2).Figure(1, 0).Figure(1, 1).U32(4);
	Bytes in_order = nested;
	in_order.Shape(-1, 0, 7).Shape(0, 0, 7).Shape(1, 0, 1).Shape(0, 1, 1);
	std::string nested_out;
	Check(ToWkb(in_order.b.data(), in_order.b.size(), false, false, nested_out) == SpatialStatus::Ok,
		  "GEOMETRYCOLLECTION(GEOMETRYCOLLECTION(POINT(1 2)), POINT(3 4)) read");
	Bytes out_of_order;
	out_of_order.Header(1, 0x04).U32(2).F64(1).F64(2).F64(3).F64(4).U32(2).Figure(1, 0).Figure(1, 1).U32(5);
	out_of_order.Shape(-1, 0, 7).Shape(0, 0, 7).Shape(0, 0, 7).Shape(1, 0, 1).Shape(2, 1, 1);
	Refused(out_of_order.b, SpatialStatus::BadShape, "a member of a collection already closed");
	Refused(Bytes()
				.Header(1, 0x04)
				.U32(3)
				.F64(0)
				.F64(0)
				.F64(1)
				.F64(1)
				.F64(2)
				.F64(0)
				.U32(1)
				.Figure(1, 0)
				.U32(1)
				.Shape(-1, 0, 8)
				.b,
			SpatialStatus::BadShape, "a CircularString in version 1");
	Refused(Bytes().Header(2, 0x24).U32(0).U32(0).U32(2).Shape(-1, -1, 7).Shape(0, -1, 11).b, SpatialStatus::BadShape,
			"a FullGlobe in a collection");
	// A CompoundCurve whose segments do not cut its points.
	Bytes compound;
	compound.Header(2, 0x04).U32(3).F64(0).F64(0).F64(1).F64(1).F64(2).F64(2).U32(1).Figure(3, 0).U32(1).Shape(-1, 0,
																											   9);
	Bytes overrun = compound;
	overrun.U32(2).U8(2).U8(3);	 // a line to point 1, then an arc of two more points: past the figure
	Refused(overrun.b, SpatialStatus::BadSegment, "a compound arc past its figure's points");
	Bytes short_segments = compound;
	short_segments.U32(1).U8(2);  // one line segment: the third point is never reached
	Refused(short_segments.b, SpatialStatus::BadSegment, "a compound curve's points outrun its segments");
	Bytes leftover = compound;
	leftover.U32(3).U8(2).U8(0).U8(0);	// two lines take the points, a third is left over
	Refused(leftover.b, SpatialStatus::BadSegment, "segments left over");
	Bytes bad_kind = compound;
	bad_kind.U32(2).U8(2).U8(4);
	Refused(bad_kind.b, SpatialStatus::BadSegment, "segment kind 4");
	std::string kept;
	Bytes opens_continued = compound;
	opens_continued.U32(2).U8(0).U8(0);	 // a Line with no FirstLine before it
	Refused(opens_continued.b, SpatialStatus::BadSegment, "a compound curve opening with a continuation (0)");
	Bytes compound4;
	compound4.Header(2, 0x04)
		.U32(4)
		.F64(0)
		.F64(0)
		.F64(1)
		.F64(1)
		.F64(2)
		.F64(0)
		.F64(3)
		.F64(1)
		.U32(1)
		.Figure(3, 0)
		.U32(1)
		.Shape(-1, 0, 9);
	Bytes kind_change = compound4;
	kind_change.U32(2).U8(2).U8(1);	 // a line, then an Arc continuing it: a new kind needs a First marker
	Refused(kind_change.b, SpatialStatus::BadSegment, "a line continued by an arc with no FirstArc");
	Bytes line_then_arc = compound4;
	line_then_arc.U32(2).U8(2).U8(3);
	Check(ToWkb(line_then_arc.b.data(), line_then_arc.b.size(), false, true, kept) == SpatialStatus::Ok,
		  "a line, then a FirstArc: two parts");
	// Under 'geometry' too: the segments are checked before a curve is answered NotGeometry.
	Check(ToWkb(opens_continued.b.data(), opens_continued.b.size(), false, false, kept) == SpatialStatus::BadSegment,
		  "malformed segments are BadSegment under 'geometry', not NotGeometry");
	Bytes good = compound;
	good.U32(2).U8(2).U8(0);
	std::string out;
	Check(ToWkb(good.b.data(), good.b.size(), false, true, out) == SpatialStatus::Ok &&
			  ToHex(out).substr(0, 18) == "010900000001000000",
		  "a compound of two line segments: one LineString part");
	// Depth: DuckDB's GEOMETRY reads collections nested 15 deep; past that NotGeometry, past 64 refused.
	auto at15 = Nested(15);
	auto at16 = Nested(16);
	auto at65 = Nested(65);
	out.clear();
	Check(ToWkb(at15.data(), at15.size(), false, false, out) == SpatialStatus::Ok, "15 nested collections: a GEOMETRY");
	out.clear();
	Check(ToWkb(at16.data(), at16.size(), false, false, out) == SpatialStatus::NotGeometry,
		  "16 nested collections: NotGeometry under 'geometry'");
	out.clear();
	Check(ToWkb(at16.data(), at16.size(), false, true, out) == SpatialStatus::Ok,
		  "16 nested collections: WKB under 'wkb'");
	Refused(at65, SpatialStatus::TooDeep, "65 nested collections");
	duckdb::StringHeap heap;
	duckdb::string_t result;
	bool duckdb15 = false, duckdb16 = true;
	out.clear();
	ToWkb(at15.data(), at15.size(), false, false, out);
	try {
		duckdb15 = duckdb::Geometry::FromBinary(duckdb::string_t(out.data(), static_cast<uint32_t>(out.size())), result,
												heap, true);
	} catch (std::exception &) {
	}
	out.clear();
	ToWkb(at16.data(), at16.size(), false, true, out);
	try {
		duckdb16 = duckdb::Geometry::FromBinary(duckdb::string_t(out.data(), static_cast<uint32_t>(out.size())), result,
												heap, true);
	} catch (std::exception &) {
		duckdb16 = false;
	}
	Check(duckdb15 && !duckdb16, "DuckDB's GEOMETRY takes 15 nested collections and refuses 16, as the kernel says");
}

//===--------------------------------------------------------------------===//
// The read path: a stream's column through the stager and the per-value converter
//===--------------------------------------------------------------------===//

ColumnMetadata SpatialColumn(const std::string &name, const std::string &type, GeometryAs as) {
	ColumnMetadata c{};
	c.name = name;
	c.type_id = duckdb::tds::TDS_TYPE_UDT;
	c.max_length = 0xFFFF;
	c.flags = 0x01;	 // nullable
	c.udt_schema = "sys";
	c.udt_type_name = type;
	c.geometry_as = as;
	return c;
}

//! A UDT value as the row carries it: PLP (G2), a u64 total, one chunk, the terminator; NULL as PLP_NULL.
void AppendPlp(std::vector<uint8_t> &row, const std::vector<uint8_t> *value) {
	auto put = [&row](uint64_t v, int bytes) {
		for (int i = 0; i < bytes; i++) {
			row.push_back(static_cast<uint8_t>(v >> (8 * i)));
		}
	};
	if (!value) {
		put(~uint64_t(0), 8);
		return;
	}
	put(value->size(), 8);
	if (!value->empty()) {
		put(value->size(), 4);
		row.insert(row.end(), value->begin(), value->end());
	}
	put(0, 4);
}

//! The last Stage's spatial counts.
duckdb::mssql::codec::spatial::SpatialColumnNotes last_notes;

//! Stage `values` (nullptr = NULL) as one column into a vector of `type`; the values a GEOMETRY cannot
//! hold beside (out_of_range), and every count in last_notes.
std::vector<std::string> Stage(const ColumnMetadata &column, const LogicalType &type,
							   const std::vector<const std::vector<uint8_t> *> &values, idx_t &out_of_range,
							   bool &constant) {
	std::vector<ColumnMetadata> columns = {column};
	duckdb::DataChunk chunk;
	chunk.Initialize(duckdb::Allocator::DefaultAllocator(), {type});
	std::vector<duckdb::Vector *> targets = {&chunk.data[0]};
	duckdb::mssql::codec::staging::RowStager stager;
	stager.Configure(columns, targets);
	stager.BeginChunk(targets);
	for (idx_t r = 0; r < values.size(); r++) {
		std::vector<uint8_t> row;
		AppendPlp(row, values[r]);
		stager.StageRow(row.data(), row.size(), r);
	}
	stager.FinalizeChunk(values.size());
	chunk.SetChildCardinality(values.size());
	last_notes = stager.SpatialNotes(0);
	out_of_range = last_notes.not_geometry;
	constant = chunk.data[0].GetVectorType() == duckdb::VectorType::CONSTANT_VECTOR;
	std::vector<std::string> got;
	for (idx_t r = 0; r < values.size(); r++) {
		const auto v = chunk.data[0].GetValue(r);
		if (v.IsNull()) {
			got.push_back("NULL");
		} else {
			const auto &s = duckdb::StringValue::Get(v);
			got.push_back(ToHex(s));
		}
	}
	return got;
}

void TestReadPath() {
	std::cout << "A stream's geometry / geography column, staged and per value" << std::endl;
	const auto geometry = SpatialColumn("shape", "geometry", GeometryAs::Geometry);
	const auto geography = SpatialColumn("where_at", "geography", GeometryAs::Geometry);
	using duckdb::tds::encoding::TypeConverter;
	Check(TypeConverter::GetDuckDBType(geometry) == LogicalType::GEOMETRY(), "geometry: GEOMETRY");
	Check(TypeConverter::GetDuckDBType(geography) == LogicalType::GEOMETRY("OGC:CRS84"),
		  "geography: " + TypeConverter::GetDuckDBType(geography).ToString());
	Check(TypeConverter::GetDuckDBType(SpatialColumn("g", "geometry", GeometryAs::Wkb)) == LogicalType::BLOB &&
			  TypeConverter::GetDuckDBType(SpatialColumn("g", "geography", GeometryAs::Native)) == LogicalType::BLOB,
		  "geometry_as 'wkb' / 'native': BLOB");

	const auto &point_v = Find("point_zm", false);
	const auto &circ_v = Find("circ", false);
	const auto point = FromHex(point_v.stored);
	const auto circ = FromHex(circ_v.stored);
	const auto big = FromHex(Find("line_long", false).stored);
	const std::vector<const std::vector<uint8_t> *> values = {&point, nullptr, &circ, &big, &point};
	idx_t out_of_range = 0;
	bool constant = false;
	auto got = Stage(geometry, LogicalType::GEOMETRY(), values, out_of_range, constant);
	Check(got[0] == point_v.wkb && got[1] == "NULL" && got[2] == "NULL" && got[3] == Find("line_long", false).wkb &&
			  got[4] == point_v.wkb && out_of_range == 1,
		  "GEOMETRY, staged: POINT ZM, NULL, a CircularString read as NULL (counted: 1), 500 points, POINT ZM");
	got = Stage(SpatialColumn("shape", "geometry", GeometryAs::Wkb), LogicalType::BLOB, values, out_of_range, constant);
	Check(got[0] == point_v.wkb && got[1] == "NULL" && got[2] == circ_v.wkb && out_of_range == 0,
		  "BLOB under 'wkb': the CircularString's ISO WKB, nothing counted");
	got = Stage(SpatialColumn("shape", "geometry", GeometryAs::Native), LogicalType::BLOB, values, out_of_range,
				constant);
	Check(got[0] == point_v.stored && got[2] == circ_v.stored && got[3] == Find("line_long", false).stored,
		  "BLOB under 'native': the stored bytes");
	got = Stage(SpatialColumn("shape", "geometry", GeometryAs::Native), LogicalType::GEOMETRY(), values, out_of_range,
				constant);
	Check(got[0] == point_v.wkb && got[2] == "NULL",
		  "a GEOMETRY target is decoded whatever geometry_as says (column_types := GEOMETRY under 'native')");
	const auto &g_point = Find("g_point", true);
	const auto gp = FromHex(g_point.stored);
	got = Stage(geography, LogicalType::GEOMETRY("OGC:CRS84"), {&gp, &gp, nullptr}, out_of_range, constant);
	Check(got[0] == g_point.wkb && got[0] == "010100000000000000000024400000000000004940",
		  "geography, staged: longitude first");
	// Every row one value: the constant path, decoded once.
	got = Stage(geometry, LogicalType::GEOMETRY(), {&circ, &circ, &circ, &circ}, out_of_range, constant);
	Check(constant && got[3] == "NULL" && out_of_range == 4, "four equal CircularStrings: a constant NULL, 4 counted");
	got = Stage(geometry, LogicalType::GEOMETRY(), {&point, &point, &point}, out_of_range, constant);
	Check(constant && got[2] == point_v.wkb && out_of_range == 0, "three equal points: a constant POINT ZM");

	// Per value (the RETURNING parser's path); the counting is checked below, with notes passed.
	duckdb::Vector out(LogicalType::GEOMETRY(), 4);
	TypeConverter::ConvertValue(point, false, geometry, out, 0, nullptr, nullptr);
	TypeConverter::ConvertValue(circ, false, geometry, out, 1, nullptr, nullptr);
	TypeConverter::ConvertValue(point, true, geometry, out, 2, nullptr, nullptr);
	Check(ToHex(duckdb::StringValue::Get(out.GetValue(0))) == point_v.wkb && out.GetValue(1).IsNull() &&
			  out.GetValue(2).IsNull(),
		  "per value: POINT ZM, the CircularString NULL, a NULL");
	duckdb::Vector blob(LogicalType::BLOB, 2);
	TypeConverter::ConvertValue(circ, false, SpatialColumn("g", "geometry", GeometryAs::Wkb), blob, 0, nullptr,
								nullptr);
	TypeConverter::ConvertValue(circ, false, SpatialColumn("g", "geometry", GeometryAs::Native), blob, 1, nullptr,
								nullptr);
	Check(ToHex(duckdb::StringValue::Get(blob.GetValue(0))) == circ_v.wkb &&
			  ToHex(duckdb::StringValue::Get(blob.GetValue(1))) == circ_v.stored,
		  "per value, BLOB: the WKB under 'wkb', the stored bytes under 'native'");

	// A malformed value is NULL and counted, never an error: one value does not fail the scan (owner,
	// 2026-11-20). Staged, per value, under 'geometry' and 'wkb' alike.
	const auto junk = FromHex("0000000003");
	got = Stage(geometry, LogicalType::GEOMETRY(), {&point, &junk, &junk}, out_of_range, constant);
	Check(got[0] == point_v.wkb && got[1] == "NULL" && got[2] == "NULL" && last_notes.malformed == 2 &&
			  last_notes.first_malformed == SpatialStatus::Truncated && out_of_range == 0,
		  "staged, malformed: NULL, 2 counted, the first Truncated");
	got = Stage(SpatialColumn("shape", "geometry", GeometryAs::Wkb), LogicalType::BLOB, {&junk, &circ}, out_of_range,
				constant);
	Check(got[0] == "NULL" && got[1] == circ_v.wkb && last_notes.malformed == 1 && last_notes.not_geometry == 0,
		  "staged under 'wkb', malformed: NULL and counted, the curve read");
	got = Stage(geometry, LogicalType::GEOMETRY(), {&junk, &junk, &junk}, out_of_range, constant);
	Check(constant && got[2] == "NULL" && last_notes.malformed == 3,
		  "three equal malformed values: a constant NULL, 3 counted");
	duckdb::mssql::codec::spatial::SpatialColumnNotes notes;
	duckdb::Vector one(LogicalType::GEOMETRY("OGC:CRS84"), 1);
	TypeConverter::ConvertValue(junk, false, geography, one, 0, nullptr, &notes);
	Check(one.GetValue(0).IsNull() && notes.malformed == 1, "per value, malformed: NULL and counted");
	TypeConverter::ConvertValue(circ, false, geometry, out, 3, nullptr, &notes);
	Check(out.GetValue(3).IsNull() && notes.not_geometry == 1, "per value, a curve into GEOMETRY: NULL and counted");
}

//! Not a check: ns per value, kernel alone and through the stager (G6's 1M points measured 163 ns a value
//! end to end before the decoder kept its arrays; the review asked for a number beside the fix).
void TestThroughput() {
	std::cout << "Throughput (printed, not checked)" << std::endl;
	const auto point = FromHex(Find("g_point", true).stored);
	const auto poly = FromHex(Find("poly_hole", false).stored);
	duckdb::mssql::codec::ssclrt::WkbDecoder decoder;
	char out[512];
	for (const auto *value : {&point, &poly}) {
		const int n = 1000000;
		const auto start = std::chrono::steady_clock::now();
		size_t bytes = 0;
		for (int i = 0; i < n; i++) {
			decoder.Read(value->data(), value->size(), true, false);
			decoder.Write(out);
			bytes += decoder.Size() + static_cast<unsigned char>(out[5]);
		}
		const double ns =
			std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / n;
		std::cout << "    kernel, " << (value == &point ? "a point" : "a polygon of two rings") << ": " << ns
				  << " ns a value (" << bytes % 7 << ")" << std::endl;
	}
	const auto geography = SpatialColumn("where_at", "geography", GeometryAs::Geometry);
	std::vector<ColumnMetadata> columns = {geography};
	duckdb::DataChunk chunk;
	chunk.Initialize(duckdb::Allocator::DefaultAllocator(), {LogicalType::GEOMETRY("OGC:CRS84")});
	std::vector<duckdb::Vector *> targets = {&chunk.data[0]};
	duckdb::mssql::codec::staging::RowStager stager;
	stager.Configure(columns, targets);
	std::vector<std::vector<uint8_t>> rows(STANDARD_VECTOR_SIZE);
	for (idx_t r = 0; r < STANDARD_VECTOR_SIZE; r++) {
		auto value = point;
		value[14] = static_cast<uint8_t>(r);  // distinct values: no constant vector
		value[15] = static_cast<uint8_t>(r >> 8);
		AppendPlp(rows[r], &value);
	}
	const int chunks = 500;
	const auto start = std::chrono::steady_clock::now();
	for (int c = 0; c < chunks; c++) {
		chunk.Reset();
		stager.BeginChunk(targets);
		for (idx_t r = 0; r < STANDARD_VECTOR_SIZE; r++) {
			stager.StageRow(rows[r].data(), rows[r].size(), r);
		}
		stager.FinalizeChunk(STANDARD_VECTOR_SIZE);
	}
	const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() /
					  (static_cast<double>(chunks) * STANDARD_VECTOR_SIZE);
	std::cout << "    staged, geography points (stage + kernel): " << ns << " ns a value" << std::endl;
}

}  // namespace

int main() {
	std::cout << "geometry / geography on the client (spec 093 T5, D6)" << std::endl;
	TestServerValues();
	TestDetails();
	TestMalformed();
	TestReadPath();
	TestThroughput();
	if (failures) {
		std::cout << failures << " FAILED" << std::endl;
		return 1;
	}
	std::cout << "All spatial tests PASSED" << std::endl;
	return 0;
}
