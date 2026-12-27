#include "mssql_host_allocator.hpp"
#include "duckdb/common/allocator.hpp"

#include <mutex>

namespace duckdb {
namespace mssql {

void UseHostAllocator(DBConfig &config) {
	static std::once_flag once;
	std::call_once(once, [&config] {
		auto &own = Allocator::DefaultAllocatorReference();
		if (!config.default_allocator || config.default_allocator.get() == own.get()) {
			return;	 // the same one already: a platform whose loader shares DuckDB's symbols
		}
		// Such a platform with an allocator the host gave its first database (DBConfig::default_allocator, C++ only):
		// that one becomes the process's default. Accepted: nothing tells it from an extension's own copy.
		// Both are kept for the process's life, never destroyed: what the former gave out until now is freed through
		// it, and a static of the extension may free through the host's after the host's own statics are gone.
		static auto *kept = new pair<shared_ptr<Allocator>, shared_ptr<Allocator>>(own, config.default_allocator);
		own = kept->second;
	});
}

}  // namespace mssql
}  // namespace duckdb
