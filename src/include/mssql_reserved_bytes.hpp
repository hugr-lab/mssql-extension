//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// mssql_reserved_bytes.hpp
//
// Memory the extension allocates itself held against DuckDB's memory_limit (BufferManager::ReserveMemory) in steps
// of STEP, and given back by Hold(0) or the destructor. Spec 085 D17's, the backup reader's (the log tail's summary,
// the chunk its cursor reads); since spec 099 the TDS paths' in-flight buffers' too (D1). One holder grows it: not
// thread-safe. Past what DuckDB can give, an OutOfMemoryException naming `what`. The buffer manager outlives every
// holder: DuckDB resets its attached databases and its ObjectCache before it, and a result stream is the query's.
// Freeing a reservation only adjusts the pool's counters, so a holder may be destroyed on any thread.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <utility>

namespace duckdb {

class BufferManager;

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

//! Spec 099 D3 / D7: the bytes one result stream or one bulk-load writer keeps in flight -- a quarter of DuckDB's
//! max_memory over its `threads` (the rest for the staging's doubling, the chunk's heap, the parser's row; or the
//! source's chunk beside the encoded rows), never past `ceiling`, never under `floor`.
uint64_t InFlightShare(BufferManager &buffers, uint64_t threads, uint64_t ceiling, uint64_t floor);

}  // namespace mssql
}  // namespace duckdb
