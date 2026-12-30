//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// mssql_pooled_memory.hpp
//
// Spec 102 D2b / D3: the MemoryHook over DuckDB's buffer allocator (BufferAllocator, tag ALLOCATOR): what a buffer
// asks for is evicted for, counted and allocated by DuckDB. One holder's -- a result stream's, a connection's --, used
// by one thread at a time. The allocator is the instance's buffer manager's, which outlives the attached catalogs and
// the queries.
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <vector>

#include "mssql_memory_hook.hpp"

namespace duckdb {

class Allocator;

namespace mssql {

class PooledMemory : public MemoryHook {
public:
	explicit PooledMemory(Allocator &allocator) : allocator_(allocator) {}
	void *Allocate(size_t bytes) override;
	void Free(void *memory, size_t bytes) noexcept override;
	void NeverRefuse() override {
		never_refuse_ = true;
	}

protected:
	//! The words of a refusal: `bytes` more were asked for beside the `held` ones; `why` is DuckDB's reason.
	virtual std::string Refusal(size_t bytes, size_t held, const std::string &why) const = 0;

private:
	Allocator &allocator_;
	size_t held_ = 0;
	bool never_refuse_ = false;
	//! What DuckDB refused after NeverRefuse, allocated outside its pool: rare, and few.
	std::vector<void *> outside_;
};

//! A connection's socket buffer.
class ConnectionMemory final : public PooledMemory {
public:
	ConnectionMemory(Allocator &allocator, std::string catalog)
		: PooledMemory(allocator), catalog_(std::move(catalog)) {}

protected:
	std::string Refusal(size_t bytes, size_t held, const std::string &why) const override;

private:
	std::string catalog_;
};

//! What an mssql_exec statement has read of a row that has not ended.
class StatementMemory final : public PooledMemory {
public:
	StatementMemory(Allocator &allocator, std::string catalog)
		: PooledMemory(allocator), catalog_(std::move(catalog)) {}

protected:
	std::string Refusal(size_t bytes, size_t held, const std::string &why) const override;

private:
	std::string catalog_;
};

//! A bulk load's encoded rows (spec 102 D5): one writer's.
class BulkLoadMemory final : public PooledMemory {
public:
	using PooledMemory::PooledMemory;

protected:
	std::string Refusal(size_t bytes, size_t held, const std::string &why) const override;
};

}  // namespace mssql
}  // namespace duckdb
