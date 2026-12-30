// Fuzz harness: INSERT ... RETURNING (spec 103 D1) -- the last user of the read path that decodes a value at a time,
// into vectors the CATALOG typed, from bytes the SERVER described.
//
// The staged path (fuzz_row_stager) meets vectors of the wire's own types; here the two may disagree.
// MSSQLReturningParser::TakeResult refuses a pair it cannot decode before the first row, and decodes the others.
//
// Two oracles beyond the sanitizers:
//
//   A. BOUNDS. The database's allocator puts a guard behind every buffer and checks it as the buffer is freed; the
//      chunk is made for exactly the rows there are. ASan alone would not do: DuckDB may bring an allocator of its own,
//      and ASan does not start on macOS at all.
//   B. DIFFERENTIAL. The same rows through RowStager, the scan's path, into vectors of the same types: where both
//      answer, they answer with the same rows and values. It catches what stays inside the buffer: a value written over
//      its neighbour, or read by another rule than the scan's. A pair of types the scan refuses by name RETURNING must
//      refuse too. Other refusals are not compared: each path words what a malformed stream breaks first, and
//      RETURNING refuses a pair before the first row, the scan at the column's first value.
//
// Each failure names the oracle, the column, both types and the row.
//
// Links libduckdb, so it is not in the default TARGETS (fuzz/README.md):
//
//   export REPLAY=1 MSSQL_DUCKDB_INC=duckdb/src/include MSSQL_DUCKDB_LIB=build/release/src
//   TARGETS=returning_parser fuzz/build.sh
//   fuzz/out/fuzz_returning_parser fuzz/corpus/returning_parser
//
// INPUT LAYOUT
//
//   byte 0      n, the number of target bytes (0-15; the upper bits are ignored)
//   n bytes     the catalog's type of column i, an index into TargetType(); 0, and a column past n, is the wire's own
//   the rest    a token stream as fuzz_tds_tokens takes it: COLMETADATA, then ROW / NBCROW

#include "codec/code_page/code_page_codec.hpp"
#include "codec/staging/row_stager.hpp"
#include "dml/insert/mssql_returning_parser.hpp"
#include "duckdb.hpp"
#include "duckdb/common/allocator.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "tds/encoding/type_converter.hpp"
#include "tds/tds_token_parser.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

using namespace duckdb;

namespace {

constexpr idx_t GUARD_BYTES = 64;
constexpr uint8_t GUARD = 0xA5;

void CheckGuard(const_data_ptr_t pointer, idx_t size) {
	for (idx_t i = 0; i < GUARD_BYTES; i++) {
		if (pointer[size + i] != GUARD) {
			std::fprintf(stderr, "ORACLE A (bounds): byte %llu past a buffer of %llu bytes was written\n",
						 (unsigned long long)i, (unsigned long long)size);
			std::abort();
		}
	}
}

data_ptr_t GuardedAllocate(PrivateAllocatorData *, idx_t size) {
	auto pointer = static_cast<data_ptr_t>(std::malloc(size + GUARD_BYTES));
	if (pointer) {
		// The buffer too: a value nobody wrote then reads the same on every run, and as no string's pointer.
		std::memset(pointer, GUARD, size + GUARD_BYTES);
	}
	return pointer;
}

void GuardedFree(PrivateAllocatorData *, data_ptr_t pointer, idx_t size) {
	CheckGuard(pointer, size);
	std::free(pointer);
}

data_ptr_t GuardedReallocate(PrivateAllocatorData *data, data_ptr_t pointer, idx_t old_size, idx_t size) {
	auto moved = GuardedAllocate(data, size);
	if (moved) {
		std::memcpy(moved, pointer, old_size < size ? old_size : size);
		GuardedFree(data, pointer, old_size);
	}
	return moved;
}

//! One database for the process, on the guarded allocator.
ClientContext &Context() {
	static DuckDB db = []() {
		DBConfig config;
		config.allocator = make_uniq<Allocator>(GuardedAllocate, GuardedFree, GuardedReallocate, nullptr);
		return DuckDB(nullptr, &config);
	}();
	static Connection connection(db);
	return *connection.context;
}

LogicalType TargetType(uint8_t choice, const tds::ColumnMetadata &column) {
	switch (choice % 14) {
	case 1:
		return LogicalType::BOOLEAN;
	case 2:
		return LogicalType::UTINYINT;
	case 3:
		return LogicalType::SMALLINT;
	case 4:
		return LogicalType::INTEGER;
	case 5:
		return LogicalType::BIGINT;
	case 6:
		return LogicalType::DOUBLE;
	case 7:
		return LogicalType::DECIMAL(18, 2);
	case 8:
		return LogicalType::DECIMAL(38, 0);
	case 9:
		return LogicalType::VARCHAR;
	case 10:
		return LogicalType::BLOB;
	case 11:
		return LogicalType::UUID;
	case 12:
		return LogicalType::TIMESTAMP;
	case 13:
		return LogicalType::DECIMAL(10, 4);
	default:
		return tds::encoding::TypeConverter::GetDuckDBType(column);
	}
}

//! The last result set of a stream, which is the one RETURNING answers with.
struct ResultSet {
	idx_t ordinal = 0;
	std::vector<tds::ColumnMetadata> columns;
	std::vector<tds::RowData> rows;
};

//! `on_set` / `on_row` for each COLMETADATA and row of the stream.
template <class SET, class ROW>
void Walk(tds::TokenParser &parser, const uint8_t *data, size_t size, SET on_set, ROW on_row) {
	parser.Feed(data, size);
	for (int i = 0; i < 100000; i++) {
		const auto token = parser.TryParseNext();
		if (token == tds::ParsedTokenType::NeedMoreData || token == tds::ParsedTokenType::None) {
			return;
		}
		if (token == tds::ParsedTokenType::ColMetadata) {
			on_set();
		} else if (token == tds::ParsedTokenType::Row) {
			on_row();
		}
	}
}

//! The error's text, empty when `run` ended well.
template <class RUN>
std::string Refusal(RUN run) {
	try {
		run();
		return std::string();
	} catch (const std::exception &e) {
		return ErrorData(e).Message() + " ";
	}
}

void ReadStaged(const ResultSet &set, const uint8_t *data, size_t size, DataChunk &out) {
	std::vector<Vector *> vectors;
	for (auto &vector : out.data) {
		vectors.push_back(&vector);
	}
	auto columns = set.columns;
	mssql::codec::code_page::ResolveWireCodePages(columns);
	mssql::codec::staging::RowStager stager;
	stager.Configure(columns, vectors);
	stager.BeginChunk(vectors);
	tds::TokenParser parser;
	parser.SetRawRowMode(true);
	idx_t ordinal = 0, row = 0;
	Walk(
		parser, data, size, [&]() { ordinal++; },
		[&]() {
			if (ordinal != set.ordinal || row == set.rows.size()) {
				return;
			}
			if (parser.IsRawRowNBC()) {
				stager.StageNBCRow(parser.GetRawRow(), parser.GetRawRowLength(), row++);
			} else {
				stager.StageRow(parser.GetRawRow(), parser.GetRawRowLength(), row++);
			}
		});
	stager.FinalizeChunk(row);
	out.SetChildCardinality(row);
}

[[noreturn]] void Differs(const std::string &what) {
	std::fprintf(stderr, "ORACLE B (differential): %s\n", what.c_str());
	std::abort();
}

//! A value for the comparison and the report. A string by its bytes: Value's constructor refuses what is not UTF-8, and
//! a column under a UTF-8 collation is taken at the server's word on both paths.
std::string Text(DataChunk &chunk, idx_t column, idx_t row) {
	auto &vector = chunk.data[column];
	if (vector.GetType().id() == LogicalTypeId::TIME && FlatVector::Validity(vector).RowIsValid(row)) {
		// In microseconds: five bytes hold more than a day, and DuckDB's cast of such a TIME to text is an internal
		// error.
		return std::to_string(FlatVector::GetData<dtime_t>(vector)[row].value) + " us";
	}
	if (vector.GetType().InternalType() != PhysicalType::VARCHAR || !FlatVector::Validity(vector).RowIsValid(row)) {
		return chunk.GetValue(column, row).ToString();
	}
	return "'" + FlatVector::GetData<string_t>(vector)[row].GetString() + "'";
}

constexpr const char *DIVERGES = "in the catalog, and SQL Server sent";
constexpr const char *NO_DECODER = "which this extension cannot decode";

//! Whether a refusal is of the pair of types, not of a malformed value: told by its words. DIVERGES is checked once
//! against the function that writes it; test_row_stager holds NO_DECODER's to "cannot decode".
bool RefusesPair(const ResultSet &set, const std::string &refusal) {
	static const bool worded = []() {
		try {
			mssql::codec::staging::ThrowTypeDivergence(tds::ColumnMetadata(), LogicalType::INTEGER);
		} catch (const std::exception &e) {
			if (std::string(e.what()).find(DIVERGES) != std::string::npos) {
				return true;
			}
		}
		std::fprintf(stderr, "ThrowTypeDivergence is worded otherwise now: change DIVERGES\n");
		std::abort();
	}();
	if (!worded || refusal.find(DIVERGES) != std::string::npos) {
		return true;
	}
	// The staged path has no arm for a string or binary column of a declared length of 0 either. SQL Server sends none
	// (an empty literal is declared longer), and the per-value path reads it: not compared.
	for (const auto &column : set.columns) {
		if (column.max_length == 0) {
			return false;
		}
	}
	return refusal.find(NO_DECODER) != std::string::npos;
}

void Compare(const ResultSet &set, const MSSQLInsertTarget &target, DataChunk &returned, DataChunk &staged) {
	if (returned.size() != staged.size()) {
		Differs("RETURNING gave " + std::to_string(returned.size()) + " rows, the staged path " +
				std::to_string(staged.size()));
	}
	staged.Flatten();
	for (idx_t c = 0; c < set.columns.size(); c++) {
		if (target.columns[c].duckdb_type.id() == LogicalTypeId::BOOLEAN) {
			// The scan stores a bit's byte as it comes; SQL Server sends 0 or 1, this input anything. Folded here, so
			// this harness does not see a byte of 2 stored in a DuckDB bool.
			auto bytes = data_ptr_cast(FlatVector::GetDataMutable<bool>(staged.data[c]));
			for (idx_t r = 0; r < staged.size(); r++) {
				bytes[r] = bytes[r] != 0;
			}
		}
		for (idx_t r = 0; r < returned.size(); r++) {
			const auto a = Text(returned, c, r);
			const auto b = Text(staged, c, r);
			if (a != b) {
				Differs("column " + std::to_string(c) + " (" + set.columns[c].GetSqlTypeName() + " into " +
						target.columns[c].duckdb_type.ToString() + "), row " + std::to_string(r) + ": RETURNING read " +
						a + ", the staged path " + b);
			}
		}
	}
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (size < 2 || size > 1 << 18) {
		return 0;
	}
	const size_t choices = data[0] & 0x0F;
	if (size <= choices + 1) {
		return 0;
	}
	const uint8_t *choice = data + 1;
	data += choices + 1;
	size -= choices + 1;

	ResultSet set;
	const std::string malformed = Refusal([&]() {
		tds::TokenParser parser;
		Walk(
			parser, data, size,
			[&]() {
				set.ordinal++;
				set.columns = parser.GetColumnMetadata();
				set.rows.clear();
			},
			[&]() { set.rows.push_back(parser.GetRow()); });
	});
	if (!malformed.empty() || set.rows.empty() || set.columns.size() > 64 || set.rows.size() > STANDARD_VECTOR_SIZE) {
		return 0;
	}

	MSSQLInsertTarget target;
	target.schema_name = "dbo";
	target.table_name = "t";
	vector<idx_t> ids;
	vector<LogicalType> types;
	for (idx_t c = 0; c < set.columns.size(); c++) {
		MSSQLInsertColumn column;
		column.name = set.columns[c].name;
		if (!Refusal([&]() { column.duckdb_type = TargetType(c < choices ? choice[c] : 0, set.columns[c]); }).empty()) {
			return 0;  // a type nobody maps, so no catalog has a column of it
		}
		types.push_back(column.duckdb_type);
		target.columns.push_back(std::move(column));
		ids.push_back(c);
	}

	unique_ptr<DataChunk> returned;
	const std::string returning_refused = Refusal([&]() {
		MSSQLReturningParser parser(target, ids, true, tds::GeometryAs::Geometry);
		mssql::DmlBatchOptions options;
		parser.Attach(options);
		options.on_metadata(set.columns);
		for (auto &row : set.rows) {
			options.on_row(row, set.columns);
		}
		MSSQLReturningWarned warned;
		returned = parser.TakeResult(Context(), warned);
	});
	DataChunk staged;
	const std::string staged_refused = Refusal([&]() {
		staged.Initialize(Allocator::Get(Context()), types);
		ReadStaged(set, data, size, staged);
	});
	if (returning_refused.empty() && RefusesPair(set, staged_refused)) {
		Differs("only the staged path refused: " + staged_refused);
	}
	if (returned && staged_refused.empty()) {
		Compare(set, target, *returned, staged);
	}
	return 0;
}
