#include "mssql_reserved_bytes.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/storage/buffer_manager.hpp"

namespace duckdb {
namespace mssql {

ReservedBytes::~ReservedBytes() {
	if (reserved_) {
		buffers_.FreeReservedMemory(reserved_);
	}
}

bool ReservedBytes::TryHold(uint64_t bytes, std::string &why) {
	const uint64_t target = (bytes + step_ - 1) / step_ * step_;
	if (target < reserved_) {
		buffers_.FreeReservedMemory(reserved_ - target);
		reserved_ = target;
	}
	while (reserved_ < target) {
		try {
			buffers_.ReserveMemory(step_);
		} catch (OutOfMemoryException &e) {
			why = ErrorData(e).RawMessage();
			return false;
		}
		reserved_ += step_;
	}
	return true;
}

uint64_t OperatorBudget(ClientContext &context) {
	return BufferManager::GetBufferManager(context).GetOperatorMemoryLimit();
}

void LogInFlightBudget(ClientContext &context, const char *what, uint64_t bytes) {
	DUCKDB_LOG_DEBUG(context, "MSSQL: %s at %s (the operator budget %s)", what,
					 StringUtil::BytesToHumanReadableString(bytes),
					 StringUtil::BytesToHumanReadableString(OperatorBudget(context)));
}

uint64_t InFlightShare(uint64_t budget, uint64_t threads, uint64_t ceiling, uint64_t floor) {
	const uint64_t share = budget / (threads * 4);
	return share > ceiling ? ceiling : (share < floor ? floor : share);
}

BatchTextMemory::BatchTextMemory(BufferManager &buffers, uint64_t budget, uint64_t threads, uint64_t max_bytes,
								 std::string what)
	: reserved_(buffers, std::move(what), 256 * 1024) {
	// mssql_insert_max_sql_bytes is a BIGINT checked positive only: a ceiling of its copies saturates (the review).
	const uint64_t ceiling = max_bytes > NumericLimits<uint64_t>::Maximum() / COPIES
								 ? NumericLimits<uint64_t>::Maximum()
								 : max_bytes * COPIES;
	const uint64_t share = InFlightShare(budget, threads, ceiling, 256 * 1024);
	limit_ = MinValue<uint64_t>(share / COPIES, max_bytes);	 // the floor may pass a small max_bytes' ceiling
}

bool BatchTextMemory::TryHold(uint64_t rows, uint64_t batch, std::string &why) {
	const uint64_t before = reserved_.Held();
	if (reserved_.TryHold(rows + (COPIES - 1) * batch, why)) {
		return true;
	}
	std::string ignored;
	reserved_.TryHold(before, ignored);	 // a shrink: never refused
	return false;
}

void ReservedBytes::Hold(uint64_t bytes) {
	std::string why;
	if (!TryHold(bytes, why)) {
		throw OutOfMemoryException("%s (%s) passes what DuckDB's memory_limit leaves: %s", what_,
								   StringUtil::BytesToHumanReadableString(bytes), why);
	}
}

}  // namespace mssql
}  // namespace duckdb
