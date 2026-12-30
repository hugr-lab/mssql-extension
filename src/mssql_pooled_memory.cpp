#include "mssql_pooled_memory.hpp"

#include <algorithm>

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"

namespace duckdb {
namespace mssql {

void *PooledMemory::Allocate(size_t bytes) {
	std::string why;
	try {
		auto *memory = allocator_.AllocateData(bytes);
		held_ += bytes;
		return memory;
	} catch (const std::exception &e) {
		ErrorData error(e);
		if (!never_refuse_ && error.Type() != ExceptionType::OUT_OF_MEMORY) {
			throw;
		}
		why = error.RawMessage();
	}
	if (!never_refuse_) {
		throw OutOfMemoryException("%s", Refusal(bytes, held_, why));
	}
	outside_.reserve(outside_.size() + 1);	// first: nothing is lost if it fails
	auto *memory = ::operator new(bytes);
	outside_.push_back(memory);
	return memory;
}

void PooledMemory::Free(void *memory, size_t bytes) noexcept {
	if (!outside_.empty()) {
		auto it = std::find(outside_.begin(), outside_.end(), memory);
		if (it != outside_.end()) {
			outside_.erase(it);
			::operator delete(memory);
			return;
		}
	}
	held_ -= bytes;
	allocator_.FreeData(static_cast<data_ptr_t>(memory), bytes);
}

std::string ConnectionMemory::Refusal(size_t bytes, size_t held, const std::string &why) const {
	return StringUtil::Format(
		"MSSQL: a connection to '%s' needs %s for its read buffer, more than DuckDB's "
		"memory_limit leaves: raise memory_limit or run fewer statements at a time (%s)",
		catalog_, StringUtil::BytesToHumanReadableString(held + bytes), why);
}

std::string StatementMemory::Refusal(size_t bytes, size_t held, const std::string &why) const {
	return StringUtil::Format(
		"MSSQL: a statement on '%s' returns a row that needs %s to be read, more than DuckDB's memory_limit leaves "
		"(%s)",
		catalog_, StringUtil::BytesToHumanReadableString(held + bytes), why);
}

std::string BulkLoadMemory::Refusal(size_t bytes, size_t held, const std::string &why) const {
	return StringUtil::Format(
		"MSSQL: a bulk load's encoded rows in flight (%s) passes what DuckDB's memory_limit leaves: %s",
		StringUtil::BytesToHumanReadableString(held + bytes), why);
}

}  // namespace mssql
}  // namespace duckdb
