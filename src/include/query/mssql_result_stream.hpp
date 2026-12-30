#pragma once

#include <atomic>
#include <memory>
#include "codec/staging/row_stager.hpp"
#include "codec/type_family.hpp"
#include "duckdb.hpp"
#include "duckdb/common/string_util.hpp"
#include "mssql_pooled_memory.hpp"
#include "mssql_reserved_bytes.hpp"
#include "tds/encoding/type_converter.hpp"
#include "tds/tds_connection.hpp"
#include "tds/tds_token_parser.hpp"

namespace duckdb {

class ClientContext;
class MSSQLCatalog;

namespace tds {
class ConnectionPool;
}  // namespace tds

//! The extra-info key of a statement's server error (an InvalidInputException): the SQL Server
//! error numbers of the statement, decimal, comma-separated, in the order they came (issue #570).
static constexpr const char *MSSQL_SERVER_ERROR_NUMBERS = "mssql_server_error_numbers";

namespace mssql {

//! Spec 093 T1 / T5: the WARNINGs a column's decode notes call for, in one wording for every reader of
//! a result set -- MSSQLResultStream and INSERT ... RETURNING (MSSQLReturningParser). Each is said once
//! a column a statement; the caller keeps what was said.
//!
//! The spatial ones, by kind: `warned` holds the SPATIAL_WARNED_* bits the column has logged; returned,
//! the whole set after this call (`warned` and what it logged).
static constexpr uint8_t SPATIAL_WARNED_NOT_GEOMETRY = 1;
static constexpr uint8_t SPATIAL_WARNED_MALFORMED = 2;
uint8_t LogSpatialNotes(ClientContext &context, const tds::ColumnMetadata &column,
						const codec::spatial::SpatialColumnNotes &notes, uint8_t warned);
//! The sql_variant one: whether it was logged (a column with no value read as its bytes logs nothing).
bool LogVariantNotes(ClientContext &context, const tds::ColumnMetadata &column,
					 const codec::variant::VariantColumnNotes &notes);

}  // namespace mssql

//===----------------------------------------------------------------------===//
// MSSQLResultStream - Streaming result iterator that yields DataChunks
//===----------------------------------------------------------------------===//

enum class MSSQLResultStreamState : uint8_t {
	Initializing,  // Waiting for COLMETADATA
	Streaming,	   // Yielding ROW tokens
	Draining,	   // Cancellation in progress
	Complete,	   // Final DONE received
	Error		   // Fatal error occurred
};

class MSSQLResultStream {
public:
	// Create result stream with shared connection.
	//
	// Issue #178 review: the destructor must NOT touch any ClientContext — it can
	// run on a worker thread while the client thread commits the query's
	// transaction (TSan: MetaTransaction::Get vs TransactionContext::Commit on
	// the same context). Instead the release targets are captured HERE, on the
	// client thread:
	//   pool_handle        — weak_ptr to the catalog's pool. lock() failure
	//                        (catalog torn down) degrades to dropping the
	//                        connection — a safe failure mode, never a dangling
	//                        dereference (PR #179 review).
	//   transaction_pinned — true when the connection is pinned to an explicit
	//                        DuckDB transaction; the destructor then just drops
	//                        its reference (the MSSQLTransaction owns the pin).
	// query_timeout_seconds: query execution timeout (0 = no timeout, default: 30)
	// reset_on_release: `mssql_reset_connection`, resolved on the client thread
	//                   for the same reason transaction_pinned is (issue #178).
	// client_transcode: the catalog's answer (spec 092 D4), fixed at ATTACH. No
	//                   default: a caller must not keep verbatim bytes by forgetting
	//                   it, nor transcode a catalog that turned it off.
	// geometry_as: the catalog's (spec 093 T5), fixed at ATTACH: what a geometry /
	//              geography column is read as. No default, for the same reason.
	MSSQLResultStream(std::shared_ptr<tds::TdsConnection> connection, const tds::Request &request,
					  const string &context_name, bool client_transcode, tds::GeometryAs geometry_as,
					  weak_ptr<tds::ConnectionPool> pool_handle = weak_ptr<tds::ConnectionPool>(),
					  bool transaction_pinned = false, int query_timeout_seconds = 30,
					  bool reset_on_release = tds::DEFAULT_RESET_CONNECTION);
	~MSSQLResultStream();

	// Non-copyable, non-movable (manages connection)
	MSSQLResultStream(const MSSQLResultStream &) = delete;
	MSSQLResultStream &operator=(const MSSQLResultStream &) = delete;

	//! The stream's in-flight buffers -- the token parser's, the column staging -- allocated by DuckDB's buffer
	//! allocator, that of `buffers` (spec 102 D4), so within its memory_limit. Spec 099 D3: a chunk closes
	//! on its staged bytes at `budget`'s share of one of DuckDB's `threads` (mssql::InFlightShare; `budget` the
	//! statement's operator budget, D9), never past STAGING_CHUNK_PAYLOAD_BUDGET_BYTES.
	//! Called on the client thread before Initialize; a stream never given one is not accounted.
	void AccountMemory(BufferManager &buffers, uint64_t budget, idx_t threads);
	//! The staged bytes a chunk closes at (AccountMemory's; the 32 MB ceiling when not accounted).
	idx_t PayloadBudget() const {
		return payload_budget_;
	}
	//! The least a chunk's payload budget falls to: a chunk holds a row whatever it is (D4 refuses one too large).
	static constexpr idx_t MIN_PAYLOAD_BUDGET_BYTES = 256 * 1024;

	// Initialize the stream (send query, wait for COLMETADATA)
	// Returns true if initialization succeeded
	// Throws on connection or protocol error
	bool Initialize();

	// Get column information (valid after Initialize)
	const vector<LogicalType> &GetColumnTypes() const {
		return column_types_;
	}
	const vector<string> &GetColumnNames() const {
		return column_names_;
	}
	//! One per column, in the order of GetColumnTypes.
	const std::vector<tds::ColumnMetadata> &GetColumnMetadata() const {
		return column_metadata_;
	}
	idx_t GetColumnCount() const {
		return column_types_.size();
	}

	// Fill a DataChunk with rows (streaming interface)
	// Returns number of rows written (0 when complete)
	// Throws on error
	idx_t FillChunk(DataChunk &chunk);

	// Request cancellation of the query
	void Cancel();

	// Check if query is complete
	bool IsComplete() const {
		return state_ == MSSQLResultStreamState::Complete;
	}

	// Check if cancelled
	bool IsCancelled() const {
		return is_cancelled_.load(std::memory_order_acquire);
	}

	// Get accumulated errors
	const std::vector<tds::TdsError> &GetErrors() const {
		return errors_;
	}

	// Get total rows read
	uint64_t GetRowsRead() const {
		return rows_read_;
	}

	// Get the connection (for pool return)
	std::shared_ptr<tds::TdsConnection> GetConnection() const {
		return connection_;
	}

	// Set the number of columns to fill in output chunks
	// This may be less than GetColumnCount() when DuckDB only projects virtual columns (e.g., COUNT(*))
	// When set to 0, rows are counted but no column data is filled
	void SetColumnsToFill(idx_t count) {
		columns_to_fill_ = count;
	}

	// Set a mapping from SQL result column indices to output chunk column indices
	// This is needed when virtual columns (like rowid) are interspersed with data columns
	// If not set, SQL column i is written to output position i
	void SetOutputColumnMapping(vector<idx_t> mapping) {
		output_column_mapping_ = std::move(mapping);
	}

	// Set target vectors for writing (bypasses chunk.data)
	// Used for composite PK rowid-only case where we write directly to STRUCT children
	void SetTargetVectors(vector<Vector *> targets) {
		target_vectors_ = std::move(targets);
		targets_checked_ = false;
	}

	//! Mark this stream as belonging to a catalog table scan rather than a raw
	//! mssql_scan(). Only affects which remediation a warning suggests: the two
	//! paths give the caller different levers -- an mssql_scan() caller wrote the
	//! T-SQL and can cast in it, while a catalog scan's SQL is generated.
	void MarkCatalogScan() {
		is_catalog_scan_ = true;
	}

	//! Surface warnings to DuckDB's log. Idempotent and incremental, so it is
	//! safe -- and necessary -- to call more than once per stream: the column
	//! warnings fire on the first call and never again, and INFO messages
	//! resume from where the previous call stopped.
	//!
	//! Call it once the stream has its COLMETADATA and again when it is drained.
	//! Only the drain-end call existed at first, and a query that stops early
	//! (any LIMIT, and the executor simply not asking for another chunk) never
	//! reached it -- so the shape most likely to meet a code-page column for the
	//! first time was the one shape that said nothing.
	void SurfaceWarnings(ClientContext &context);

	//! For tests: another limit than TDS_HELD_ANSWER_MAX on the messages held, set before Initialize.
	void SetMessageLimit(size_t bytes) {
		message_limit_ = bytes;
	}

	//! A warning the stream found while filling a chunk and has not logged yet (spec 093 D8: a
	//! datetime2 value read as NULL for not fitting TIMESTAMP_NS; T1: a sql_variant value read as its
	//! bytes). A scan's Execute asks after every FillChunk and calls SurfaceWarnings when it is true,
	//! so a query that stops early still says it.
	bool HasPendingWarnings() const {
		return warnings_pending_;
	}

	//! Issue #559: the columns (by result index, `true` for each) that identify the rows of a table with
	//! no usable key -- its hidden key columns (spec 080 D3, rung 3) -- and the table. A value of such a
	//! column read as NULL for not fitting its target is not a warning but a refusal by name: matched
	//! NULL-safely, the row would update another one. (A rowid's key is checked by the DML that takes it.)
	void RefuseOutOfRangeIn(std::vector<bool> key_columns, std::string table) {
		refuse_out_of_range_ = std::move(key_columns);
		refuse_table_ = std::move(table);
	}

private:
	//! Notes that a value of column `c` was read as NULL for not fitting its target (once per column);
	//! throws for a column RefuseOutOfRangeIn named.
	void NoteOutOfRange(idx_t c);

	// Read more data from connection into parser
	// timeout_ms: socket receive timeout in milliseconds
	bool ReadMoreData(int timeout_ms);

	//! Initialize's part in one token: true once the stream has its columns (Streaming) or its final
	//! DONE with none (Complete).
	bool ConsumeInitialToken(tds::ParsedTokenType token);
	//! The parser's COLMETADATA as the stream's columns: names, types, and the counters' per-column facts.
	void AdoptColumnMetadata();
	//! The parser's ERROR token, kept; a fatal one (severity >= 20) throws at once.
	void NoteServerError();

	// The parts of FillChunk, in the order it runs them.

	//! False when there is nothing to read: the stream is over, or was cancelled (and is drained here).
	bool ReadyToFill();
	//! Whether this chunk takes the staged read path, which is then set up for it.
	bool BeginStagedChunk(DataChunk &chunk);
	//! Spec 103 D1: refuse a target vector whose type the wire's bytes cannot be written into.
	void RequireWritableTargets(const DataChunk &chunk);
	//! FillChunk's phase times, in nanoseconds (measured only when timing_enabled_).
	struct FillPhaseTimes {
		uint64_t parse_ns = 0;
		uint64_t read_ns = 0;
		uint64_t process_ns = 0;
	};
	//! The token loop: rows into the chunk until it is full, the stream ends, or a read gives nothing
	//! more. Returns the rows read.
	idx_t ReadRows(DataChunk &chunk, bool staged, FillPhaseTimes &times);
	//! Any token of the loop but a row. True when the chunk ends here.
	bool ConsumeStreamToken(tds::ParsedTokenType token, idx_t row_count, uint64_t &read_time_ns);
	//! A DONE token: throws on its error bit, ends the stream on a final one.
	void ConsumeDone();
	//! The parser has no whole token: read another packet. True when the chunk ends here -- the stream
	//! is complete, or the read failed with rows already in the chunk (with none, it throws).
	bool ReadForMoreRows(idx_t row_count, uint64_t &read_time_ns);
	//! The stream Complete, its connection back to Idle.
	void FinishStream();
	[[noreturn]] void FailOnParseError();
	//! A second COLMETADATA: the rest of the response is drained and the batch refused.
	[[noreturn]] void RefuseSecondResultSet();
	//! Publishes the staged chunk and notes what its columns call a warning for.
	void FinishStagedChunk(DataChunk &chunk, idx_t row_count);
	void NoteStagedColumn(idx_t c);

	// Process parsed row into DataChunk
	void ProcessRow(DataChunk &chunk, idx_t row_idx);
	//! How many of the SQL columns ProcessRow fills.
	idx_t ColumnsToFill(const DataChunk &chunk) const;
	//! What a value ProcessRow converted calls a warning for: its spatial / sql_variant notes, a vector
	//! read from its text. Called for the columns of those kinds only; the rest of ProcessRow's work per
	//! value stays in its loop.
	void NoteDecodeNotes(idx_t col_idx, const Vector &target_vector,
						 const mssql::codec::variant::VariantColumnNotes *variant_notes,
						 const mssql::codec::spatial::SpatialColumnNotes *spatial_notes);

	// Staged read path (spec 055 T5). Resolve the output vector for each SQL
	// column exactly once per chunk, applying the same target_vectors_ /
	// output_column_mapping_ / columns_to_fill_ rules ProcessRow applies per row.
	// A column the query does not fill gets a null entry and is walked for its
	// length only.
	void ResolveStagedTargets(DataChunk &chunk);

	// Handle cancellation draining
	void DrainAfterCancel();

	// Drain remaining TDS tokens after detecting an error (e.g., multiple result sets)
	// Similar to DrainAfterCancel but without sending ATTENTION signal
	void DrainRemainingTokens();

	//! The next token of a drain. False when the response cannot be parsed (the row reader threw): the
	//! connection is then closed and the stream in Error, and the drain is over (issue #682).
	bool DrainNextToken(tds::ParsedTokenType &token);

	// Connection (shared with pool)
	std::shared_ptr<tds::TdsConnection> connection_;

	// Context name for pool release
	string context_name_;

	// Release targets captured at construction on the client thread so the
	// destructor never dereferences a ClientContext (issue #178 review: TSan
	// race vs TransactionContext::Commit) nor a raw catalog pointer.
	weak_ptr<tds::ConnectionPool> pool_handle_;
	bool transaction_pinned_;
	// Spec 075: set once ExecuteBatch has accepted the batch. The destructor
	// closes a non-Idle connection only when it was THIS stream that put it in
	// that state -- a stream whose Initialize was refused because the pinned
	// connection was busy must not close it under the stream that owns it.
	bool batch_sent_ = false;
	//! `mssql_reset_connection` (issue #189). Captured here, not read in the
	//! destructor: this is a release path, and it is THE release path for every
	//! `mssql_scan` and table scan — the one that decides whether a `##temp`
	//! table created by one statement is still there for the next.
	bool reset_on_release_;
	// The catalog's mssql_client_transcode, fixed at ATTACH (spec 092 D4).
	bool client_transcode_;
	// The catalog's geometry_as, fixed at ATTACH (spec 093 T5).
	tds::GeometryAs geometry_as_;

	// Query
	string sql_;
	//! Spec 083: the RPC body when the request is a procedure call; `sql_` then
	//! describes it.
	tds::Request request_;

	// State
	MSSQLResultStreamState state_;
	std::atomic<bool> is_cancelled_;

	// Parser
	//! What the in-flight buffers are allocated from (AccountMemory). Declared before the parser and the staging, so
	//! it outlives them; freed on whatever thread ends the stream.
	class InFlightMemory final : public mssql::PooledMemory {
	public:
		InFlightMemory(BufferManager &buffers, std::string context_name);

	protected:
		//! 099 D4: DuckDB's out of memory, worded for the user: a value is read whole.
		std::string Refusal(size_t bytes, size_t held, const std::string &why) const override;

	private:
		BufferManager &buffers_;
		std::string context_name_;
	};
	std::unique_ptr<InFlightMemory> memory_;
	//! The staged bytes past which a chunk closes (D3; AccountMemory).
	idx_t payload_budget_ = mssql::codec::staging::STAGING_CHUNK_PAYLOAD_BUDGET_BYTES;
	tds::TokenParser parser_;

	// Column info (set after COLMETADATA)
	vector<LogicalType> column_types_;
	vector<string> column_names_;
	std::vector<tds::ColumnMetadata> column_metadata_;

	// Accumulated messages
	std::vector<tds::TdsError> errors_;
	std::vector<tds::TdsInfo> info_messages_;  // since SurfaceWarnings last logged them
	//! What both hold, at most message_limit_ (spec 103 D15); a message past it is counted, not kept.
	size_t message_bytes_ = 0;
	size_t message_limit_ = tds::TDS_HELD_ANSWER_MAX;
	size_t messages_dropped_ = 0;
	bool KeepMessage(size_t bytes);
	void KeepInfo();

	// Whether the one-shot column warnings have been emitted.
	bool collations_warned_ = false;
	//! Spec 093 D8: per column, 1 once a datetime2 value of it was read as NULL (not fitting
	//! TIMESTAMP_NS), 2 once that was logged; and whether any is still to be logged. Never reset: a
	//! stream is one result set (a second COLMETADATA throws), so its columns never change under it.
	std::vector<uint8_t> out_of_range_;
	bool warnings_pending_ = false;
	//! RefuseOutOfRangeIn's columns and table (issue #559).
	std::vector<bool> refuse_out_of_range_;
	std::string refuse_table_;
	//! Spec 093 T1: per column, whether its sql_variant values read as bytes were logged; and the
	//! per-value path's counts (ProcessRow: target vectors, e.g. a composite rowid), beside the stager's.
	std::vector<bool> variant_notes_warned_;
	//! Spec 093 D4: per column, a vector read into FLOAT[n] from its JSON text (1), and said (2).
	std::vector<uint8_t> vector_text_;
	void NoteVectorText(idx_t c);
	std::vector<mssql::codec::variant::VariantColumnNotes> row_variant_notes_;
	//! Spec 093 T5: per column, which of its spatial WARNINGs were logged (mssql::SPATIAL_WARNED_* bits);
	//! and the per-value path's counts, beside the stager's.
	std::vector<uint8_t> spatial_warned_;
	std::vector<mssql::codec::spatial::SpatialColumnNotes> row_spatial_notes_;
	//! The column's spatial counts, the stager's and the per-value path's together.
	mssql::codec::spatial::SpatialColumnNotes SpatialNotesOf(idx_t c) const;
	//! Whether column `c` has spatial NULLs of a kind not yet logged.
	bool SpatialWarningPending(idx_t c) const;
	//! Log the spatial WARNINGs not yet logged, one a column for each kind.
	void SurfaceSpatialWarnings(ClientContext &context);
	//! SurfaceWarnings' other parts, each once a column: datetime2 values read as NULL, a vector read
	//! from its text, sql_variant values read as their bytes, code-page bytes handed over verbatim.
	void SurfaceOutOfRangeWarnings(ClientContext &context);
	void SurfaceVectorTextWarnings(ClientContext &context);
	void SurfaceVariantWarnings(ClientContext &context);
	void SurfaceCollationWarnings(ClientContext &context);
	//! What SurfaceCollationWarnings tells the caller to do about it.
	const char *VerbatimBytesFix() const;
	bool is_catalog_scan_ = false;

	// Statistics
	uint64_t rows_read_;

	// Number of columns to fill in output chunk
	// May be less than column_metadata_.size() when DuckDB projects virtual columns
	// Default: maximum value means use column_metadata_.size()
	idx_t columns_to_fill_ = static_cast<idx_t>(-1);

	// Mapping from SQL result column index to output chunk column index
	// If empty, SQL column i is written to output position i
	// Example: for output [id, rowid, name] with SQL [id, name], mapping is [0, 2]
	vector<idx_t> output_column_mapping_;

	// Target vectors for writing (alternative to chunk.data)
	// Used for composite PK rowid-only case where we write to STRUCT children
	// If non-empty, these vectors are used instead of chunk.data
	vector<Vector *> target_vectors_;
	// Spec 103 D1: their types were compared with the wire's (once: RequireWritableTargets).
	bool targets_checked_ = false;

	// Staged read path (spec 055 T5): one walk of each row, column-major where
	// the wire form is already DuckDB's. Not used when target_vectors_ is set —
	// those vectors are STRUCT children the caller owns and may have written
	// validity into already, and the staged path publishes a whole column's
	// validity mask at once.
	mssql::codec::staging::RowStager stager_;
	std::vector<Vector *> staged_targets_;

	// D4 (spec 054): per-stream debug counters, active only at MSSQL_DEBUG>=2
	// (counters_enabled_ latched at construction). Plain integers — a stream
	// is filled from one thread at a time. Printed once on destruction.
	struct StreamDebugCounters {
		uint64_t chunks = 0;
		uint64_t nulls = 0;
		uint64_t values_per_family[mssql::codec::TYPE_FAMILY_COUNT] = {};  // indexed by codec::TypeFamily
		uint64_t unknown_family_values = 0;
		uint64_t wire_bytes_in = 0;		// TDS value bytes across all columns
		uint64_t string_bytes_out = 0;	// UTF-8 bytes written to string vectors
		uint64_t plp_values = 0;		// non-NULL values in PLP (MAX-typed) columns
		uint64_t utf16_fallbacks = 0;	// legacy-converter dispatches (invalid UTF-16)
		// Phase timing, accumulated in NANOSECONDS. Microseconds were wrong here:
		// these intervals are per row, a row is processed in ~100 ns, and
		// duration_cast<microseconds> truncated every one of them to zero — so
		// fill_process reported ~0 no matter how much work it did. Only the rare,
		// long socket waits ever crossed a microsecond boundary.
		uint64_t fill_total_ns = 0;	   // wall time inside FillChunk, accumulated
		uint64_t fill_parse_ns = 0;	   // TDS token/row framing
		uint64_t fill_read_ns = 0;	   // socket wait (server + network term)
		uint64_t fill_process_ns = 0;  // per-value decode + chunk fill
		// Spec 099 task 1: what the stream holds in flight, at its peak (checked once a chunk): the token parser's
		// buffer, the staging arrays (neither seen by DuckDB's memory_limit), and the finished chunk's vectors
		// with their string heaps (DuckDB's, accounted).
		uint64_t peak_parser_bytes = 0;
		uint64_t peak_staging_bytes = 0;
		uint64_t peak_chunk_bytes = 0;
	};

	// Count one processed row into counters_ (called from ProcessRow when
	// counters_enabled_; keeps the conversion hot loop untouched).
	void CountRowForDebug(DataChunk &chunk, idx_t row_idx, idx_t cols_to_fill);

	// Staged-path equivalent, once per chunk instead of once per row. Everything
	// it needs is derivable from the finished chunk plus the stager's per-column
	// NULL counts, so the staged walk itself carries no counter code at all.
	void CountChunkForDebug(DataChunk &chunk, idx_t row_count);

	// Print the close summary to stderr (destructor, counters_enabled_ only).
	void PrintDebugCounters();
	// The staged path's own block (spec 055 D10): per-kernel time and staged
	// bytes, the direct-write bypass, string boundary strategies, and the
	// arena's sizing decisions. Silent for a stream that never staged.
	void PrintStagingCounters();

	bool counters_enabled_ = false;
	// Phase timing is opt-in (MSSQL_DEBUG>=1), separately from the counters
	// (>=2), because the FillChunk summary log lives at level 1. It has to be
	// gated at all because steady_clock::now() costs ~15 ns per call on ARM64
	// and the fill loop took FOUR of them per row — ~59 ns/row measured, on a
	// path whose entire per-row budget is of that order. It was unconditional
	// in release builds, so every user paid for instrumentation nobody read.
	bool timing_enabled_ = false;
	StreamDebugCounters counters_;
	// Per-column decode family (value = codec::TypeFamily, 0xFF = unknown)
	// and PLP-ness, precomputed once after COLMETADATA.
	std::vector<uint8_t> counter_col_family_;
	std::vector<bool> counter_col_plp_;

	// Timeouts
	int read_timeout_ms_ = 30000;  // Normal read timeout (30 seconds)
	// Cancel drain: read data as fast as possible, timeout runs in parallel
	// Very short per-read timeout (10ms) to quickly consume buffered data
	// Overall timeout determines when we give up and close connection
	int cancel_timeout_ms_ = 5000;	   // Overall cancel timeout - if no DONE+ATTN in 5s, close connection
	int cancel_read_timeout_ms_ = 10;  // Per-read timeout during cancel (10ms - just poll for data)

	// Last socket error for better error reporting
	string last_socket_error_;

	// Check if last error was a timeout
	bool IsTimeoutError() const {
		return last_socket_error_.find("timeout") != string::npos;
	}

	// Get formatted timeout error message
	string GetTimeoutErrorMessage() const {
		int timeout_seconds = read_timeout_ms_ / 1000;
		if (timeout_seconds <= 0) {
			return "MSSQL query timed out";
		}
		return StringUtil::Format(
			"MSSQL query timed out after %d seconds. "
			"Use SET mssql_query_timeout to increase the timeout.",
			timeout_seconds);
	}
};

}  // namespace duckdb
