#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>
#include "codec/type_family.hpp"
#include "copy/target_resolver.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "mssql_memory_hook.hpp"
#include "mssql_pooled_memory.hpp"

namespace duckdb {

class BufferManager;

namespace tds {
class TdsConnection;
}  // namespace tds

namespace mssql {

struct BCPCopyTarget;
struct BCPColumnMetadata;

//===----------------------------------------------------------------------===//
// BCPWriter - Constructs and sends TDS BulkLoadBCP packets
//
// Handles the wire format encoding for:
// - COLMETADATA token (0x81): Column definitions
// - ROW token (0xD1): Row data
// - DONE token (0xFD): Batch completion
//
// Thread-safe for concurrent Sink operations via write_mutex.
//===----------------------------------------------------------------------===//

class BCPWriter {
public:
	//===----------------------------------------------------------------------===//
	// Construction
	//===----------------------------------------------------------------------===//

	// Create a BCPWriter for the given connection and target
	// @param conn TDS connection (must be in BulkLoad mode after INSERT BULK)
	// @param target Resolved copy target
	// @param columns Column metadata for encoding
	// @param column_mapping Optional column mapping for name-based source-to-target mapping
	//! Spec 099 D7: `buffers` and `write_budget` hold the encoded rows within DuckDB's memory_limit -- the accumulator
	//! reserved before it grows, a chunk encoded a slice of rows at a time within the budget, the accumulator drained
	//! before a slice it could not hold beside what it holds.
	//! `context` and `timeout_seconds` (mssql_query_timeout, 0 = none) bound the wait for a batch's response; the
	//! context is asked for an interrupt there and nowhere else, never by the destructor (issue #178).
	BCPWriter(tds::TdsConnection &conn, const BCPCopyTarget &target, vector<BCPColumnMetadata> columns,
			  vector<int32_t> column_mapping, BufferManager &buffers, idx_t write_budget, ClientContext &context,
			  int timeout_seconds);

	// D4 (spec 054): prints the per-writer counter summary at MSSQL_DEBUG>=2.
	~BCPWriter();

	// Non-copyable
	BCPWriter(const BCPWriter &) = delete;
	BCPWriter &operator=(const BCPWriter &) = delete;

	//===----------------------------------------------------------------------===//
	// BCP Protocol Operations
	//===----------------------------------------------------------------------===//

	//! TYPE_INFO of `col`: the token and its type-specific metadata, exactly as
	//! COLMETADATA carries it. Shared with RPC parameters (spec 083), whose
	//! TYPE_INFO has the same layout.
	static void WriteTypeInfo(HookedBuffer &buffer, const BCPColumnMetadata &col);

	// Write COLMETADATA token to start the bulk load
	// Must be called once before any WriteRows calls
	// @throws IOException on network error
	void WriteColmetadata();

	// Write ROW tokens for a batch of data
	// Thread-safe: multiple threads can call this concurrently
	// @param chunk DataChunk containing rows to write
	// @return Number of rows written
	// @throws IOException on network error
	idx_t WriteRows(DataChunk &chunk);

	// Write DONE token to complete the bulk load
	// @param row_count Total rows sent (for verification)
	// @throws IOException on network error
	void WriteDone(idx_t row_count);

	// Finalize the bulk load and read server response
	// @return Actual row count from server
	// @throws IOException on network error, or no response within the timeout
	// @throws InterruptException when the query is interrupted
	// @throws InvalidInputException on server error
	idx_t Finalize();

	// Flush current batch and reset for next batch
	// This sends DONE token, reads server response, and resets internal state.
	// After calling this, the connection returns to Idle state.
	// Caller must re-execute INSERT BULK and call WriteColmetadata() before
	// continuing with more rows.
	// @param row_count Rows in this batch (for DONE token)
	// @return Actual row count confirmed by server
	// @throws IOException on network error
	// @throws InvalidInputException on server error
	idx_t FlushBatch(idx_t row_count);

	// Reset writer state for a new batch (after FlushBatch)
	// Call this after re-executing INSERT BULK
	void ResetForNextBatch();

	//! What the server answered to a batch.
	struct BatchResponse {
		idx_t row_count = 0;
		//! A DONE of the batch's own; an ATTENTION's acknowledgement is none.
		bool found_done = false;
		//! An ERROR, or a DONE whose status says so.
		bool failed = false;
		//! The last ERROR's text; empty when the server sent none.
		string error_message;
		//! A DONE with DONE_ATTN is among the tokens.
		bool attention_acknowledged = false;
	};
	static BatchResponse ParseBatchResponse(const std::vector<uint8_t> &response);

	//===----------------------------------------------------------------------===//
	// State Accessors
	//===----------------------------------------------------------------------===//

	// Check if COLMETADATA has been sent
	bool IsColmetadataSent() const {
		return colmetadata_sent_;
	}

	// Get total rows sent so far
	idx_t GetRowsSent() const {
		return rows_sent_.load();
	}

	// Get total bytes sent so far
	idx_t GetBytesSent() const {
		return bytes_sent_.load();
	}

	// Get rows accumulated in current batch (not yet sent to server)
	idx_t GetRowsInCurrentBatch() const {
		return rows_in_batch_.load();
	}

	//! Phase counters (spec 057). Zero unless the timers ran; see the members.
	uint64_t GetBuildSendNs() const {
		return counter_build_send_ns_.load();
	}
	uint64_t GetServerWaitNs() const {
		return counter_server_wait_ns_.load();
	}
	idx_t GetSendCalls() const {
		return counter_send_calls_.load();
	}

	// Get current accumulator buffer size in bytes
	size_t GetAccumulatorSize() const {
		return accumulator_buffer_.size();
	}

private:
	//===----------------------------------------------------------------------===//
	// Token Builders
	//===----------------------------------------------------------------------===//

	// Build COLMETADATA token into buffer
	void BuildColmetadataToken(HookedBuffer &buffer);

	// Build DONE token into buffer
	void BuildDoneToken(HookedBuffer &buffer, idx_t row_count);

	//===----------------------------------------------------------------------===//
	// Type-specific Encoding
	//===----------------------------------------------------------------------===//

	// Encode a column value into the buffer
	void EncodeColumnValue(HookedBuffer &buffer, DataChunk &chunk, idx_t col_idx, idx_t row_idx,
						   const BCPColumnMetadata &col);

	//===----------------------------------------------------------------------===//
	// Wire Helpers
	//===----------------------------------------------------------------------===//

	// Send buffer as BULK_LOAD packet
	//! Frame `length` bytes at `data` into TDS packets and write them to the
	//! socket, marking end-of-message only when `eom`.
	//!
	//! Replaces the BuildBulkLoadMultiPacket round trip, which materialised a
	//! `vector<TdsPacket>` — one allocation and one copy of the payload per
	//! frame, the whole batch duplicated in memory — and then copied each frame
	//! AGAIN inside TdsSocket::SendPacket's Serialize(). Here one reusable frame
	//! buffer is filled and written, so the batch is copied once and nothing is
	//! allocated per frame.
	void WriteFrames(const uint8_t *data, size_t length, bool eom);

	//! Spec 099 D7 / 102 D5: what the two buffers are allocated by, DuckDB's buffer allocator. Before them: it outlives
	//! them. Used, as they are, by one thread at a time: WriteRows takes write_mutex_, the rest is the session's owner.
	BulkLoadMemory memory_;

	//! Reused across every frame of every batch; sized at the negotiated packet
	//! size when the writer is built, so that a load is not refused over it once rows are on their way.
	HookedBuffer frame_buffer_;

	//! Push whole frames out of the accumulator, keeping only the tail that does
	//! not fill one.
	void DrainWholeFrames();

	//! Chunks encoded since the last drain. Guarded by write_mutex_.
	idx_t chunks_since_drain_ = 0;

	//! The batch's whole response into `response`; throws, the connection closed, when there is none.
	//! After a timeout the server did not acknowledge it returns a failed batch's answer with the connection closed.
	void ReceiveResponse(std::vector<uint8_t> &response);

	// Write little-endian integers
	static void WriteUInt8(HookedBuffer &buffer, uint8_t value);
	static void WriteUInt16LE(HookedBuffer &buffer, uint16_t value);
	static void WriteUInt32LE(HookedBuffer &buffer, uint32_t value);
	static void WriteUInt64LE(HookedBuffer &buffer, uint64_t value);
	static void WriteInt16LE(HookedBuffer &buffer, int16_t value);

	// Write string as UTF-16LE with B_VARCHAR format (length prefix + data)
	static void WriteUTF16LEString(HookedBuffer &buffer, const string &str);

	//===----------------------------------------------------------------------===//
	// Member Variables
	//===----------------------------------------------------------------------===//

	// TDS connection reference
	tds::TdsConnection &conn_;

	// Target table information
	BCPCopyTarget target_;

	// Column metadata
	vector<BCPColumnMetadata> columns_;

	// Column mapping: mapping[target_idx] = source_idx, or -1 if source doesn't have this column
	// Empty if no mapping needed (1:1 positional match)
	vector<int32_t> column_mapping_;

	// State tracking
	bool colmetadata_sent_ = false;
	std::atomic<idx_t> rows_sent_{0};	   // Total rows sent across all batches
	std::atomic<idx_t> bytes_sent_{0};	   // Total bytes sent across all batches
	std::atomic<idx_t> rows_in_batch_{0};  // Rows in current batch (resets on flush)

	// Spec 057 step 1 gate: the two halves of what the COPY counters report as a
	// single `flush`. Instrumented in the PRIMITIVES rather than in FlushBatch,
	// because the final batch does not go through FlushBatch at all —
	// BCPCopyFinalize calls WriteDone + Finalize directly, and at the default
	// batch size that is a whole batch of server time. Counting where the work
	// happens covers every caller by construction.
	//
	//   build_send  WriteFrames: fragmenting the accumulator into TDS
	//               packets, prepending headers, and the send() calls. This is
	//               D5b's target and, until now, invisible.
	//   server_wait Finalize: blocking until SQL Server confirms the batch.
	std::atomic<uint64_t> counter_build_send_ns_{0};
	std::atomic<uint64_t> counter_server_wait_ns_{0};
	std::atomic<idx_t> counter_send_calls_{0};

	// Packet ID counter for TDS protocol
	uint8_t packet_id_ = 1;

	// Thread safety
	std::mutex write_mutex_;

	// Accumulator buffer for all BCP data (COLMETADATA + ROWs + DONE)
	// Used to send all data in a single message
	HookedBuffer accumulator_buffer_;
	//! Spec 099 D7 (the constructor's): the bytes a slice of rows and the accumulator keep to.
	idx_t write_budget_ = 0;
	//! The constructor's: read in ReceiveResponse only.
	ClientContext &context_;
	int timeout_seconds_ = 0;
	//! `chunk` encoded a slice of rows at a time, each within write_budget_ by its estimate, the accumulator drained
	//! once it reaches the budget.
	void EncodeWithin(DataChunk &chunk, const vector<int32_t> *mapping);
	//! Room for `bytes` more in the accumulator; DuckDB counts the old buffer beside the new one while it is copied.
	void ReserveAccumulator(size_t bytes);

	//! Chunks to accumulate before whole frames are pushed to the socket.
	//!
	//! The batch used to be built in full before anything went out — 102400 rows
	//! x 44 columns is ~63 MB, and the vector's capacity doubling made the peak
	//! larger still — so the wire idled through the encode and the encoder wrote
	//! far past any cache for the send to read back from DRAM. Measured on that
	//! table, the writer's own footprint drops from ~180 MB to ~5 MB and the COPY
	//! from 12.24 s to 10.07 s.
	//!
	//! Counted in CHUNKS rather than bytes because a byte threshold means
	//! different things at different table widths: 256 KB is "drain every chunk"
	//! for 44 columns and "drain every eighth" for three. A chunk count is the
	//! same policy either way, and narrow tables still regulate themselves —
	//! DrainWholeFrames emits only WHOLE frames, so a chunk pair that does not
	//! fill one simply stays until it does.
	static constexpr idx_t STREAM_BLOCK_CHUNKS = 2;

	// D4 (spec 054): per-writer debug counters, active only at MSSQL_DEBUG>=2
	// (latched at construction). Mutated under write_mutex_ in WriteRows —
	// plain integers, no extra atomics. values_per_family counts every
	// (row × target column) encode INCLUDING NULLs (the NULL check happens
	// inside BCPRowEncoder::EncodeRow, not visible here); family/PLP column
	// counts are precomputed once in the constructor.
	bool counters_enabled_ = false;
	uint64_t counter_chunks_ = 0;
	uint64_t counter_values_per_family_[codec::TYPE_FAMILY_COUNT] = {};
	uint64_t counter_unknown_family_values_ = 0;
	uint64_t counter_plp_values_ = 0;
	uint64_t counter_utf16_fallbacks_ = 0;
	uint64_t counter_write_rows_us_ = 0;
	//! Spec 099 task 1: the accumulator's capacity at its peak (what the writer holds of DuckDB's pool, its frame
	//! buffer aside).
	uint64_t counter_peak_accumulator_ = 0;
	uint64_t family_col_count_[codec::TYPE_FAMILY_COUNT] = {};	// columns per family (per row)
	uint64_t unknown_family_col_count_ = 0;
	uint64_t plp_col_count_ = 0;
};

}  // namespace mssql
}  // namespace duckdb
