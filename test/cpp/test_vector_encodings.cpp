// test/cpp/test_vector_encodings.cpp
//
// Dictionary and constant vectors through the BCP encoder, asserted directly
// (PR #245 review). The SQL twin — test/sql/copy/vector_encodings_bcp.test —
// covers the end-to-end round trip but depends on the parquet reader and the
// storage layer CHOOSING dictionary encoding for its columns; if a future
// DuckDB stopped, that file would pass while covering nothing. This test
// cannot go vacuous: it constructs the vector classes explicitly.
//
// Why it matters: v0.2.2's row encoder indexed vectors as if flat, and the
// first dictionary vector at scale made EncodeBinaryPLP dereference string
// CONTENT bytes as a string_t pointer — a segfault on any parquet-sourced
// COPY past ~1M rows (report finding F0, bench_results_v023_report.md). The
// spec-057 encoder normalizes through ToUnifiedFormat; this pins that.
//
// The assertion is byte equality: a chunk whose columns are DICTIONARY (or
// CONSTANT) vectors must encode to exactly the bytes of a flat chunk with the
// same logical content, through both EncodeChunk (columnar path) and
// EncodeRow (row/compat path).
//
// Needs libduckdb (Vector/DataChunk), so it runs in `make test-cpp` and the
// build job's unit-test step — not in the lightweight cpp-unit-tests PR job.

#include <cassert>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>

#include "copy/target_resolver.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/selection_vector.hpp"
#include "duckdb/common/types/vector.hpp"
#include "tds/encoding/bcp_row_encoder.hpp"
#include "tds/tds_types.hpp"

using namespace duckdb;
using duckdb::tds::encoding::BCPRowEncoder;

static int g_failures = 0;

#define CHECK(cond, msg)                                                                         \
	do {                                                                                         \
		if (!(cond)) {                                                                           \
			std::cerr << "FAIL at " << __FILE__ << ":" << __LINE__ << " — " << msg << std::endl; \
			g_failures++;                                                                        \
		}                                                                                        \
	} while (0)

static mssql::BCPColumnMetadata MakeCol(const std::string &name, LogicalType type, uint8_t token, uint16_t max_length,
										uint8_t precision = 0, uint8_t scale = 0) {
	mssql::BCPColumnMetadata col;
	col.name = name;
	col.duckdb_type = type;
	col.tds_type_token = token;
	col.max_length = max_length;
	col.precision = precision;
	col.scale = scale;
	col.nullable = true;
	return col;
}

// The shared column set: fixed-width, inline-length nvarchar, and the two PLP
// (MAX) families — nvarchar(max) and varbinary(max), the F0 crash family.
static duckdb::vector<mssql::BCPColumnMetadata> TestColumns() {
	duckdb::vector<mssql::BCPColumnMetadata> cols;
	cols.push_back(MakeCol("c_int", LogicalType::INTEGER, 0x26, 4));
	cols.push_back(MakeCol("c_big", LogicalType::BIGINT, 0x26, 8));
	cols.push_back(MakeCol("c_str", LogicalType::VARCHAR, 0xE7, 80));		  // nvarchar(40), USHORT length
	cols.push_back(MakeCol("c_strmax", LogicalType::VARCHAR, 0xE7, 0xFFFF));  // nvarchar(max), PLP
	cols.push_back(MakeCol("c_bin", LogicalType::BLOB, 0xA5, 0xFFFF));		  // varbinary(max), PLP
	cols.push_back(MakeCol("c_null", LogicalType::BIGINT, 0x26, 8));
	return cols;
}

static duckdb::vector<LogicalType> TestTypes() {
	return {LogicalType::INTEGER, LogicalType::BIGINT, LogicalType::VARCHAR,
			LogicalType::VARCHAR, LogicalType::BLOB,   LogicalType::BIGINT};
}

// 5 distinct logical values per column; index 4 is NULL. Long strings on
// purpose: >12 bytes puts string_t in pointer (non-inlined) form — the exact
// representation the v0.2.2 encoder mis-dereferenced.
static Value BaseValue(idx_t col, idx_t k) {
	if (k == 4) {
		return Value(TestTypes()[col]);
	}
	switch (col) {
	case 0:
		return Value::INTEGER(static_cast<int32_t>(100 + k));
	case 1:
		return Value::BIGINT(static_cast<int64_t>(-5000000000LL + static_cast<int64_t>(k) * 1234567));
	case 2:
		return Value("short_" + std::to_string(k));
	case 3:
		return Value("plp_payload_long_enough_to_not_inline_" + std::to_string(k) + std::string(20, 'x'));
	case 4:
		return Value::BLOB_RAW("binary_blob_payload_number_" + std::to_string(k) + std::string(15, 'b'));
	default:
		return k % 2 ? Value::BIGINT(static_cast<int64_t>(k)) : Value(LogicalType::BIGINT);
	}
}

// The dictionary selection: 12 logical rows over the 5 base slots, with
// repeats and the NULL slot referenced twice.
static const idx_t SEL[] = {0, 3, 1, 4, 3, 2, 0, 4, 1, 3, 2, 0};
static constexpr idx_t ROWS = 12;

static void FillFlat(DataChunk &chunk) {
	chunk.Initialize(Allocator::DefaultAllocator(), TestTypes());
	for (idx_t c = 0; c < TestTypes().size(); c++) {
		for (idx_t r = 0; r < ROWS; r++) {
			chunk.data[c].SetValue(r, BaseValue(c, SEL[r]));
		}
	}
	chunk.SetChildCardinality(ROWS);
}

static void FillDictionary(DataChunk &base, DataChunk &dict) {
	// Base holds the 5 distinct values (incl. the NULL slot) per column…
	base.Initialize(Allocator::DefaultAllocator(), TestTypes());
	for (idx_t c = 0; c < TestTypes().size(); c++) {
		for (idx_t k = 0; k < 5; k++) {
			base.data[c].SetValue(k, BaseValue(c, k));
		}
	}
	base.SetChildCardinality(5);
	// …and every column of `dict` is a DICTIONARY vector over it.
	SelectionVector sel(ROWS);
	for (idx_t r = 0; r < ROWS; r++) {
		sel.set_index(r, SEL[r]);
	}
	dict.Initialize(Allocator::DefaultAllocator(), TestTypes());
	for (idx_t c = 0; c < TestTypes().size(); c++) {
		dict.data[c].Reference(base.data[c]);
		dict.data[c].Slice(sel, ROWS);
		CHECK(dict.data[c].GetVectorType() == VectorType::DICTIONARY_VECTOR,
			  "column "
				  << "must be a dictionary vector after Slice");
	}
	dict.SetChildCardinality(ROWS);
}

static void test_dictionary_encodes_like_flat() {
	std::cout << "\n=== dictionary chunk encodes byte-identically to flat ===" << std::endl;
	auto cols = TestColumns();

	DataChunk flat;
	FillFlat(flat);
	DataChunk base, dict;
	FillDictionary(base, dict);

	duckdb::mssql::HookedBuffer flat_bytes, dict_bytes;
	BCPRowEncoder::EncodeChunk(flat_bytes, flat, cols, nullptr);
	BCPRowEncoder::EncodeChunk(dict_bytes, dict, cols, nullptr);
	CHECK(!flat_bytes.empty(), "flat encode produced no bytes");
	CHECK(flat_bytes == dict_bytes, "EncodeChunk: dictionary bytes differ from flat");

	// The row/compat path too — one row at a time.
	duckdb::mssql::HookedBuffer flat_rows, dict_rows;
	for (idx_t r = 0; r < ROWS; r++) {
		BCPRowEncoder::EncodeRow(flat_rows, flat, r, cols, nullptr);
		BCPRowEncoder::EncodeRow(dict_rows, dict, r, cols, nullptr);
	}
	CHECK(flat_rows == dict_rows, "EncodeRow: dictionary bytes differ from flat");
	if (g_failures == 0) {
		std::cout << "PASSED (" << flat_bytes.size() << " bytes compared)" << std::endl;
	}
}

// All-fixed-width chunk: this is the shape EncodeChunk routes to the columnar
// scatter kernels (spec 057), whose selection handling is a separate template
// arm (HAS_SEL) from the row loop — so it gets its own pin.
static void test_dictionary_on_scatter_path() {
	std::cout << "\n=== dictionary through the all-fixed-width scatter path ===" << std::endl;
	duckdb::vector<mssql::BCPColumnMetadata> cols;
	cols.push_back(MakeCol("a", LogicalType::INTEGER, 0x26, 4));
	cols.push_back(MakeCol("b", LogicalType::BIGINT, 0x26, 8));
	duckdb::vector<LogicalType> types = {LogicalType::INTEGER, LogicalType::BIGINT};

	DataChunk flat;
	flat.Initialize(Allocator::DefaultAllocator(), types);
	DataChunk base;
	base.Initialize(Allocator::DefaultAllocator(), types);
	for (idx_t k = 0; k < 5; k++) {
		base.data[0].SetValue(k, k == 4 ? Value(LogicalType::INTEGER) : Value::INTEGER(static_cast<int32_t>(7 * k)));
		base.data[1].SetValue(k,
							  k == 4 ? Value(LogicalType::BIGINT) : Value::BIGINT(static_cast<int64_t>(1) << (2 * k)));
	}
	base.SetChildCardinality(5);

	SelectionVector sel(ROWS);
	for (idx_t r = 0; r < ROWS; r++) {
		sel.set_index(r, SEL[r]);
		flat.data[0].SetValue(
			r, SEL[r] == 4 ? Value(LogicalType::INTEGER) : Value::INTEGER(static_cast<int32_t>(7 * SEL[r])));
		flat.data[1].SetValue(
			r, SEL[r] == 4 ? Value(LogicalType::BIGINT) : Value::BIGINT(static_cast<int64_t>(1) << (2 * SEL[r])));
	}
	flat.SetChildCardinality(ROWS);

	DataChunk dict;
	dict.Initialize(Allocator::DefaultAllocator(), types);
	for (idx_t c = 0; c < 2; c++) {
		dict.data[c].Reference(base.data[c]);
		dict.data[c].Slice(sel, ROWS);
	}
	dict.SetChildCardinality(ROWS);

	duckdb::mssql::HookedBuffer flat_bytes, dict_bytes;
	BCPRowEncoder::EncodeChunk(flat_bytes, flat, cols, nullptr);
	BCPRowEncoder::EncodeChunk(dict_bytes, dict, cols, nullptr);
	CHECK(!flat_bytes.empty(), "flat encode produced no bytes");
	CHECK(flat_bytes == dict_bytes, "scatter path: dictionary bytes differ from flat");
	if (g_failures == 0) {
		std::cout << "PASSED (" << flat_bytes.size() << " bytes compared)" << std::endl;
	}
}

static void test_constant_encodes_like_flat() {
	std::cout << "\n=== constant chunk encodes byte-identically to flat ===" << std::endl;
	auto cols = TestColumns();
	auto types = TestTypes();

	// Constant per column: value columns hold slot 1, c_null holds constant NULL.
	DataChunk cchunk;
	cchunk.Initialize(Allocator::DefaultAllocator(), types);
	for (idx_t c = 0; c < types.size(); c++) {
		Value v = (c == 5) ? Value(LogicalType::BIGINT) : BaseValue(c, 1);
		cchunk.data[c].Reference(v, duckdb::count_t(ROWS));
		CHECK(cchunk.data[c].GetVectorType() == VectorType::CONSTANT_VECTOR, "column must be a constant vector");
	}
	cchunk.SetChildCardinality(ROWS);

	DataChunk flat;
	flat.Initialize(Allocator::DefaultAllocator(), types);
	for (idx_t c = 0; c < types.size(); c++) {
		Value v = (c == 5) ? Value(LogicalType::BIGINT) : BaseValue(c, 1);
		for (idx_t r = 0; r < ROWS; r++) {
			flat.data[c].SetValue(r, v);
		}
	}
	flat.SetChildCardinality(ROWS);

	duckdb::mssql::HookedBuffer flat_bytes, const_bytes;
	BCPRowEncoder::EncodeChunk(flat_bytes, flat, cols, nullptr);
	BCPRowEncoder::EncodeChunk(const_bytes, cchunk, cols, nullptr);
	CHECK(!flat_bytes.empty(), "flat encode produced no bytes");
	CHECK(flat_bytes == const_bytes, "EncodeChunk: constant bytes differ from flat");
	if (g_failures == 0) {
		std::cout << "PASSED (" << flat_bytes.size() << " bytes compared)" << std::endl;
	}
}

// Every row within its estimate, and the same bytes in a buffer that has room for the estimate alone, which does not
// grow.
static void CheckEstimate(DataChunk &chunk, const duckdb::vector<mssql::BCPColumnMetadata> &cols,
						  const duckdb::vector<int32_t> *mapping, const std::string &what) {
	duckdb::vector<idx_t> row_bytes;
	CHECK(BCPRowEncoder::EstimateRowBytes(chunk, cols, mapping, row_bytes), what + ": the rows differ in size");
	size_t estimated = 0;
	for (idx_t r = 0; r < chunk.size(); r++) {
		estimated += row_bytes[r];
		duckdb::mssql::HookedBuffer row;
		BCPRowEncoder::EncodeRow(row, chunk, r, cols, mapping);
		CHECK(row.size() + 1 <= row_bytes[r], what + ": row " + std::to_string(r) + " takes " +
												  std::to_string(row.size() + 1) + ", estimated " +
												  std::to_string(row_bytes[r]));
	}
	duckdb::mssql::HookedBuffer free_growth, capped, small;
	BCPRowEncoder::EncodeChunk(free_growth, chunk, cols, mapping);
	capped.reserve(estimated);
	const auto capacity = capped.capacity();
	BCPRowEncoder::EncodeChunk(capped, chunk, cols, mapping, capacity);
	CHECK(capped.capacity() == capacity, what + ": the estimate's room is enough");
	CHECK(!capped.empty() && capped == free_growth, what + ": the same bytes under a ceiling");
	BCPRowEncoder::EncodeChunk(small, chunk, cols, mapping, 16);
	CHECK(small == free_growth, what + ": the same bytes past the ceiling");
}

static void test_estimate_of_every_kind() {
	std::cout << "\n=== the estimate against the encoder, a kind of column at a time ===" << std::endl;
	const int before = g_failures;
	const auto vec = LogicalType::ARRAY(LogicalType::FLOAT, 3);
	const auto big = Value("-99999999999999999999999999999999999.999").DefaultCastAs(LogicalType::DECIMAL(38, 3));
	struct Kind {
		std::string what;
		mssql::BCPColumnMetadata col;
		LogicalType type;
		duckdb::vector<Value> values;
	};
	auto server = [](const std::string &type, int16_t length, uint8_t precision, uint8_t scale) {
		return mssql::BCPColumnMetadata::FromServerColumn("c", type, length, precision, scale, true, "");
	};
	// The longest text an INTERVAL has; into nvarchar(max), which takes it whole.
	const interval_t longest{std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::min(),
							 std::numeric_limits<int64_t>::min() + 1};
	duckdb::vector<Kind> kinds = {
		// The row loop: an INTERVAL has no scatter kernel.
		{"interval",
		 MakeCol("c", LogicalType::INTERVAL, tds::TDS_TYPE_NVARCHAR, 0xFFFF),
		 LogicalType::INTERVAL,
		 {Value::INTERVAL(longest), Value::INTERVAL(14, 3, 14706789000LL)}},
		{"nvarchar(max)",
		 server("nvarchar", -1, 0, 0),
		 LogicalType::VARCHAR,
		 {Value(std::string(5000, 'x')), Value(""), Value("\xF0\x9F\x98\x80")}},
		{"varbinary(max)",
		 server("varbinary", -1, 0, 0),
		 LogicalType::BLOB,
		 {Value::BLOB_RAW(std::string(9000, 'b')), Value::BLOB_RAW(std::string())}},
		{"vector(3)",
		 server("vector", 20, 0, 0),
		 vec,
		 {Value::ARRAY(LogicalType::FLOAT, {Value::FLOAT(1), Value::FLOAT(2), Value::FLOAT(3)})}},
		// The VARIANT loop.
		{"sql_variant",
		 server("sql_variant", 8016, 0, 0),
		 LogicalType::VARIANT(),
		 {Value(std::string(4000, 'v')).DefaultCastAs(LogicalType::VARIANT()),
		  Value::INTEGER(5).DefaultCastAs(LogicalType::VARIANT())}},
	};
	for (auto &kind : kinds) {
		// Beside a decimal(38, 3), the widest of the fixed ones, a missing column and one past the source's.
		duckdb::vector<mssql::BCPColumnMetadata> cols = {kind.col, server("decimal", 17, 38, 3),
														 server("nvarchar", -1, 0, 0), server("nvarchar", -1, 0, 0)};
		duckdb::vector<int32_t> mapping = {0, 1, -1, 9};
		DataChunk chunk;
		chunk.Initialize(Allocator::DefaultAllocator(), {kind.type, LogicalType::DECIMAL(38, 3)});
		const idx_t rows = 3 * (kind.values.size() + 1);
		for (idx_t r = 0; r < rows; r++) {
			const idx_t k = r % (kind.values.size() + 1);
			chunk.SetValue(0, r, k < kind.values.size() ? kind.values[k] : Value(kind.type));
			chunk.SetValue(1, r, big);
		}
		chunk.SetChildCardinality(rows);
		CheckEstimate(chunk, cols, &mapping, kind.what);
	}
	if (g_failures == before) {
		std::cout << "PASSED (" << kinds.size() << " kinds)" << std::endl;
	}
}

// Spec 102 D9: what the rows take is known before they are encoded, and the buffer is not grown past `max_capacity` on
// a guess.
static void test_row_bytes_and_capacity() {
	std::cout << "\n=== the rows' size before they are encoded; the buffer's growth ===" << std::endl;
	const int before = g_failures;
	constexpr idx_t COLUMNS = 40;
	constexpr idx_t COUNT = 2048;
	duckdb::vector<mssql::BCPColumnMetadata> cols;
	duckdb::vector<LogicalType> types;
	duckdb::vector<int32_t> mapping;
	for (idx_t c = 0; c < COLUMNS; c++) {
		cols.push_back(MakeCol("c" + std::to_string(c), LogicalType::VARCHAR, tds::TDS_TYPE_NVARCHAR, 0xFFFF));
		types.push_back(LogicalType::VARCHAR);
		mapping.push_back(c == 7 ? -1 : static_cast<int32_t>(c));  // a target column the source does not have
	}
	// NULLs, but for one column of long non-ASCII text and one of short.
	DataChunk chunk;
	chunk.Initialize(Allocator::DefaultAllocator(), types);
	for (idx_t c = 0; c < COLUMNS; c++) {
		for (idx_t r = 0; r < COUNT; r++) {
			chunk.data[c].SetValue(r, c == 3 && r % 5 == 0
										  ? Value(std::string(r, 'x') + "\xC3\xA9")
										  : (c == 5 ? Value(std::to_string(r)) : Value(LogicalType::VARCHAR)));
		}
	}
	chunk.SetChildCardinality(COUNT);

	duckdb::vector<idx_t> row_bytes;
	CHECK(BCPRowEncoder::EstimateRowBytes(chunk, cols, &mapping, row_bytes), "strings: the rows differ in size");
	CHECK(row_bytes.size() == COUNT, "one estimate a row");
	size_t estimated = 0;
	for (idx_t r = 0; r < COUNT; r++) {
		estimated += row_bytes[r];
		duckdb::mssql::HookedBuffer row;
		BCPRowEncoder::EncodeRow(row, chunk, r, cols, &mapping);
		if (row.size() + 1 > row_bytes[r]) {
			CHECK(false, "a row takes more than its estimate");
			break;
		}
	}

	// No ceiling: the capacity is CapacityFor's, a guess that these rows do not need.
	duckdb::mssql::HookedBuffer free_growth;
	BCPRowEncoder::EncodeChunk(free_growth, chunk, cols, &mapping);
	CHECK(free_growth.capacity() >= BCPRowEncoder::CapacityFor(0, 0, COUNT, cols),
		  "the encoder reserves what CapacityFor says");
	CHECK(free_growth.capacity() > 2 * estimated, "the case: the guess is far past the rows");
	// Room made by the estimate, and no more taken: the same bytes.
	duckdb::mssql::HookedBuffer capped;
	capped.reserve(estimated);
	const auto capacity = capped.capacity();
	BCPRowEncoder::EncodeChunk(capped, chunk, cols, &mapping, capacity);
	CHECK(capped.capacity() == capacity, "the buffer is not grown past its ceiling on a guess");
	CHECK(capped == free_growth, "the same bytes under a ceiling");
	// A ceiling below what the rows take: they are written whole.
	duckdb::mssql::HookedBuffer small;
	BCPRowEncoder::EncodeChunk(small, chunk, cols, &mapping, 16);
	CHECK(small == free_growth, "the same bytes past the ceiling");
	// Doubling, up to the ceiling; never below what there is.
	CHECK(BCPRowEncoder::CapacityFor(1000, 1000, 1, cols) == 1000 + 1 + 80 * COLUMNS, "more than twice: the need");
	CHECK(BCPRowEncoder::CapacityFor(100000, 100000, 1, cols) == 200000, "doubled");
	CHECK(BCPRowEncoder::CapacityFor(100000, 100000, 1, cols, 150000) == 150000, "doubled, up to the ceiling");
	CHECK(BCPRowEncoder::CapacityFor(100000, 100000, 1, cols, 10) == 100000, "never below the capacity");
	CHECK(BCPRowEncoder::CapacityFor(0, 100000, 1, cols) == 100000, "room enough");

	// Fixed-width columns alone: the rows are of one width.
	DataChunk fixed;
	fixed.Initialize(Allocator::DefaultAllocator(), {LogicalType::INTEGER});
	fixed.data[0].Reference(Value::INTEGER(1), duckdb::count_t(3));
	fixed.SetChildCardinality(3);
	duckdb::vector<mssql::BCPColumnMetadata> fixed_cols = {MakeCol("i", LogicalType::INTEGER, tds::TDS_TYPE_INTN, 4)};
	CHECK(!BCPRowEncoder::EstimateRowBytes(fixed, fixed_cols, nullptr, row_bytes), "fixed widths do not vary");
	CHECK(row_bytes.size() == 3 && row_bytes[2] >= 6, "a fixed row's token, length and value");
	if (g_failures == before) {
		std::cout << "PASSED (" << free_growth.size() << " bytes, " << estimated << " estimated, "
				  << free_growth.capacity() << " by the encoder's guess)" << std::endl;
	}
}

int main() {
	std::cout << "BCP encoder vector-class tests (dictionary / constant vs flat)" << std::endl;
	test_dictionary_encodes_like_flat();
	test_dictionary_on_scatter_path();
	test_constant_encodes_like_flat();
	test_row_bytes_and_capacity();
	test_estimate_of_every_kind();
	if (g_failures) {
		std::cerr << "\n" << g_failures << " FAILURE(S)" << std::endl;
		return 1;
	}
	std::cout << "\nAll vector-encoding tests passed." << std::endl;
	return 0;
}
