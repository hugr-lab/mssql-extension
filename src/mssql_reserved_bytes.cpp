#include "mssql_reserved_bytes.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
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

uint64_t InFlightShare(BufferManager &buffers, uint64_t threads, uint64_t ceiling, uint64_t floor) {
	const uint64_t share = buffers.GetMaxMemory() / (threads * 4);
	return share > ceiling ? ceiling : (share < floor ? floor : share);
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
