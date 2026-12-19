// Fuzz harness: a DuckDB GEOMETRY's ISO WKB as the MS-SSCLRT bytes SQL Server stores (spec 093 T6, DQ-51: the
// write kernel), DuckDB-free. The input's first byte's low bit says geography; the rest is the WKB. Checked beyond
// "no crash": a refusal on read writes nothing; a value read is written into exactly Size() bytes (ASan sees a
// byte past it), Size() stays within a bound of the input (spec 093 § Security), and a value written whole is
// MS-SSCLRT the read kernel takes as a GEOMETRY (or, nested deeper than a GEOMETRY reads, as WKB) and that, read
// back and written again, gives the same bytes (its V and orientation decided again, alike). An encoder kept across
// inputs, as the column plan keeps one across a chunk, answers as a fresh one, and a column's records -- the input
// among other values, each written from its offsets into the arrays the encoder keeps -- are the values' own bytes.
// Seeds: G1's values' WKB and the fuzzer's regressions (fuzz/corpus/ssclrt_write).

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "codec/clr/ssclrt_wkb.hpp"
#include "codec/clr/ssclrt_write.hpp"

using namespace duckdb::mssql::codec::ssclrt;

static void Require(bool ok) {
	if (!ok) {
		__builtin_trap();
	}
}

//! POLYGON((0 0, 10 0, 10 10, 0 10, 0 0), (2 2, 2 4, 4 4, 4 2, 2 2)), little-endian: two figures in the arrays.
static std::vector<uint8_t> Holed() {
	std::vector<uint8_t> w;
	auto u32 = [&](uint32_t v) {
		for (int i = 0; i < 4; i++) {
			w.push_back(static_cast<uint8_t>(v >> (8 * i)));
		}
	};
	auto f64 = [&](double v) {
		uint64_t bits;
		std::memcpy(&bits, &v, 8);
		for (int i = 0; i < 8; i++) {
			w.push_back(static_cast<uint8_t>(bits >> (8 * i)));
		}
	};
	w.push_back(1);
	u32(3);
	u32(2);
	const double shell[] = {0, 0, 10, 0, 10, 10, 0, 10, 0, 0};
	const double hole[] = {2, 2, 2, 4, 4, 4, 4, 2, 2, 2};
	u32(5);
	for (double v : shell) {
		f64(v);
	}
	u32(5);
	for (double v : hole) {
		f64(v);
	}
	return w;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (size < 1) {
		return 0;
	}
	const bool geography = (data[0] & 1) != 0;
	const uint8_t *wkb = data + 1;
	const size_t wkb_size = size - 1;

	static SsclrtEncoder kept;
	SsclrtEncoder fresh;
	const auto status = fresh.Read(wkb, wkb_size, geography);
	Require(kept.Read(wkb, wkb_size, geography) == status);
	if (status != EncodeStatus::Ok) {
		return 0;
	}
	Require(kept.Size() == fresh.Size());
	// A value's bytes: at most a header, 8 bytes per WKB ordinate (which took 8), and per WKB geometry header (5 or
	// 9 bytes) a shape (9) and a figure (5) -- within twice the input and a little.
	Require(fresh.Size() <= 2 * wkb_size + 64);

	std::vector<uint8_t> bytes(fresh.Size());
	std::vector<uint8_t> again(kept.Size());
	const auto written = fresh.Write(bytes.data(), 4326, true);
	Require(kept.Write(again.data(), 4326, true) == written);
	if (written != EncodeStatus::Ok) {
		return 0;
	}
	Require(bytes == again);

	// The column form, as PlanColumn uses it: values added one after another into the arrays an encoder keeps
	// across chunks, then each record written from its offsets into them -- the input between two copies of a
	// polygon with a hole, twice -- each record's bytes those of the value written alone.
	static SsclrtEncoder column;
	static const std::vector<uint8_t> holed = Holed();
	std::vector<uint8_t> holed_bytes;
	{
		SsclrtEncoder alone;
		Require(alone.Read(holed.data(), holed.size(), geography) == EncodeStatus::Ok);
		holed_bytes.resize(alone.Size());
		Require(alone.Write(holed_bytes.data(), 4326, true) == EncodeStatus::Ok);
	}
	column.Clear(geography);
	SsclrtEncoder::Record records[5];
	const bool is_input[5] = {false, true, false, true, false};
	for (int k = 0; k < 5; k++) {
		const auto added =
			is_input[k] ? column.Add(wkb, wkb_size, records[k]) : column.Add(holed.data(), holed.size(), records[k]);
		Require(added == EncodeStatus::Ok);
	}
	for (int k = 0; k < 5; k++) {
		std::vector<uint8_t> out(records[k].size);
		Require(column.Write(records[k], out.data(), 4326, true) == EncodeStatus::Ok);
		Require(out == (is_input[k] ? bytes : holed_bytes));
	}

	// The read kernel takes it as a GEOMETRY (no curve, no FullGlobe: a DuckDB GEOMETRY holds none) -- or, nested
	// deeper than DuckDB's GEOMETRY reads (a WKB BLOB under geometry_as 'wkb' can be), as the WKB form ...
	WkbDecoder decoder;
	auto read = decoder.Read(bytes.data(), bytes.size(), geography, false);
	if (read == SpatialStatus::NotGeometry) {
		read = decoder.Read(bytes.data(), bytes.size(), geography, true);
	}
	Require(read == SpatialStatus::Ok);
	std::vector<char> back(decoder.Size());
	decoder.Write(back.data());
	// ... and that WKB, written again, is the same bytes.
	SsclrtEncoder second;
	Require(second.Read(reinterpret_cast<const uint8_t *>(back.data()), back.size(), geography) == EncodeStatus::Ok);
	Require(second.Size() == bytes.size());
	std::vector<uint8_t> rewritten(second.Size());
	Require(second.Write(rewritten.data(), 4326, true) == EncodeStatus::Ok);
	Require(rewritten == bytes);
	return 0;
}
