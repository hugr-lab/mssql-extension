//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// mssql_reserved_bytes.hpp
//
// Memory the extension allocates itself held against DuckDB's memory_limit (BufferManager::ReserveMemory) in steps
// of STEP, and given back by Hold(0) or the destructor. Spec 085 D17's, the backup reader's (the log tail's summary,
// the chunk its cursor reads); since spec 099 the TDS paths' in-flight buffers' too (D1). One holder grows it: not
// thread-safe. Past what DuckDB can give, an OutOfMemoryException naming `what`. The buffer manager outlives every
// holder: DuckDB resets its attached databases and its ObjectCache before it, and a result stream is the query's. A
// holder that may outlive its statement -- an opened backup's stages, kept in the instance's ObjectCache or an
// attached catalog and read by every connection -- reserves through the instance's buffer manager
// (GetBufferManager(*context.db)), never a connection's: DuckDB 2.0's GetBufferManager(context) is the connection's
// ClientBufferManager, which ends with it (spec 099's amendment, its risk).
// Freeing a reservation only adjusts the pool's counters, so a holder may be destroyed on any thread.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <utility>

namespace duckdb {

class BufferManager;
class ClientContext;

namespace mssql {

class ReservedBytes {
public:
	static constexpr uint64_t STEP = 4ull << 20;
	//! `step`: what each reservation rounds up to -- STEP (the backup reader's), or less for a holder that many run at
	//! once (a TDS stream's, spec 099).
	ReservedBytes(BufferManager &buffers, std::string what, uint64_t step = STEP)
		: buffers_(buffers), what_(std::move(what)), step_(step) {}
	~ReservedBytes();
	ReservedBytes(const ReservedBytes &) = delete;
	ReservedBytes &operator=(const ReservedBytes &) = delete;
	//! Holds `bytes`, rounded up to a step: grown or shrunk to it.
	void Hold(uint64_t bytes);
	//! The same without throwing: false, with DuckDB's reason in `why`, when the pool cannot give them (what could be
	//! reserved of them stays held, as Hold's).
	bool TryHold(uint64_t bytes, std::string &why);
	uint64_t Held() const {
		return reserved_;
	}

private:
	BufferManager &buffers_;
	std::string what_;
	uint64_t step_;
	uint64_t reserved_ = 0;
};

//! Spec 099 D9: the memory one statement sizes what it holds by -- DuckDB's operator budget, the connection's
//! `operator_memory_limit` within `memory_limit` (the client buffer manager's GetOperatorMemoryLimit), `memory_limit`
//! when the setting is unset. What outlives the statement (the opened backups of the instance's ObjectCache) is sized
//! by `memory_limit` instead: one connection's setting must not size what every connection reads.
uint64_t OperatorBudget(ClientContext &context);

//! A debug log line saying where `what` closes -- `bytes` -- and the operator budget it was sized by (D9): what the
//! setting did, seen in duckdb_logs (spec 099 D12's tests).
void LogInFlightBudget(ClientContext &context, const char *what, uint64_t bytes);

//! Spec 099 D3 / D7: the bytes one result stream or one bulk-load writer keeps in flight -- a quarter of `budget`
//! (OperatorBudget, D9) over its `threads` (the rest for the staging's doubling, the chunk's heap, the parser's row;
//! or the source's chunk beside the encoded rows), never past `ceiling`, never under `floor`. DuckDB's own
//! GetMaxThreadMemory, with its bounds.
uint64_t InFlightShare(uint64_t budget, uint64_t threads, uint64_t ceiling, uint64_t floor);

//! Spec 099 D10 (e): a VALUES batch's statement text in flight -- reserved with DuckDB as rows are added, and the
//! bytes of text past which the batch closes: InFlightShare of `budget` over its copies, never past `max_bytes`. One
//! batch a statement (an INSERT's or an UPDATE's executor is the statement's, not a thread's), so the share is not
//! divided by DuckDB's threads (review of #790). A batch's first row is the floor (D11): it goes alone whatever its
//! size, refused by name only where `memory_limit` cannot hold it.
class BatchTextMemory {
public:
	//! The text's copies: the rows' literals or values, the statement built from them, its UTF-16 for the wire (two
	//! bytes a byte).
	static constexpr uint64_t COPIES = 4;
	BatchTextMemory(BufferManager &buffers, uint64_t budget, uint64_t max_bytes, std::string what);
	//! The batch's text closes past this.
	uint64_t Limit() const {
		return limit_;
	}
	//! Holds `rows` bytes -- the pending rows as they are kept, an INSERT's literals or an UPDATE's values -- and a
	//! batch of `batch` bytes of text built into a statement and its UTF-16 (three times), grown or shrunk to them;
	//! false, with DuckDB's reason, when the pool cannot give them -- and then what was held before, no more: a refused
	//! attempt keeps nothing it grabbed while the batch goes out (the review: it held nearly all the pool had left for
	//! the round trip).
	bool TryHold(uint64_t rows, uint64_t batch, std::string &why);

private:
	ReservedBytes reserved_;
	uint64_t limit_;
};

}  // namespace mssql
}  // namespace duckdb
