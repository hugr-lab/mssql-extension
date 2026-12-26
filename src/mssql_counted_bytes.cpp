#include "mssql_counted_bytes.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/buffer/buffer_pool.hpp"

namespace duckdb {
namespace mssql {

shared_ptr<CountedPool> CountedPool::Get(DatabaseInstance &db) {
	return db.GetObjectCache().GetOrCreate<CountedPool>(ObjectType(), db.GetBufferPool());
}

idx_t CountedPool::Count(idx_t bytes) {
	const idx_t limit = pool_.GetMaxMemory() / LIMIT_SHARE;
	idx_t before = counted_.load();
	idx_t taken;
	do {
		taken = before < limit ? MinValue<idx_t>(bytes, limit - before) : 0;
	} while (!counted_.compare_exchange_weak(before, before + taken));
	pool_.UpdateUsedMemory(MemoryTag::EXTENSION, NumericCast<int64_t>(taken));
	return taken;
}

void CountedPool::Release(idx_t bytes) {
	counted_ -= bytes;
	pool_.UpdateUsedMemory(MemoryTag::EXTENSION, -NumericCast<int64_t>(bytes));
}

CountedBytes::CountedBytes(CountedBytes &&other) noexcept : pool_(std::move(other.pool_)), bytes_(other.bytes_) {
	other.bytes_ = 0;
}

CountedBytes &CountedBytes::operator=(const CountedBytes &other) {
	if (this != &other) {
		Release();
	}
	return *this;
}

CountedBytes &CountedBytes::operator=(CountedBytes &&other) noexcept {
	if (this != &other) {
		Release();
		pool_ = std::move(other.pool_);
		bytes_ = other.bytes_;
		other.bytes_ = 0;
	}
	return *this;
}

CountedBytes::~CountedBytes() {
	Release();
}

void CountedBytes::Count(const shared_ptr<CountedPool> &pool, idx_t bytes) {
	Release();
	bytes_ = pool->Count(bytes);
	pool_ = pool;
}

void CountedBytes::Release() {
	if (pool_) {
		pool_->Release(bytes_);
		pool_.reset();
	}
	bytes_ = 0;
}

idx_t HeapBytes(const std::string &value) {
	const auto *object = reinterpret_cast<const char *>(&value);
	const bool inside = value.data() >= object && value.data() < object + sizeof(value);
	return inside ? 0 : value.capacity() + 1;
}

idx_t HeapBytes(const LogicalType &type) {
	const auto extension = type.GetExtensionInfo();
	if (!extension) {
		return 0;
	}
	idx_t bytes = sizeof(LogicalTypeInfo) + HeapBytes(type.GetTypeInfo().alias) + sizeof(ExtensionTypeInfo) +
				  extension->modifiers.capacity() * sizeof(LogicalTypeModifier);
	for (const auto &modifier : extension->modifiers) {
		bytes += HeapBytes(modifier.label);
		if (!modifier.value.IsNull() && modifier.value.type().id() == LogicalTypeId::VARCHAR) {
			// The value's own object with the string in it.
			bytes += 2 * sizeof(void *) + sizeof(string) + HeapBytes(StringValue::Get(modifier.value));
		}
	}
	return bytes;
}

}  // namespace mssql
}  // namespace duckdb
