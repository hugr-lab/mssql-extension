#include "mssql_counted_bytes.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"

namespace duckdb {
namespace mssql {

CountedBytes::CountedBytes(CountedBytes &&other) noexcept : account_(std::move(other.account_)), bytes_(other.bytes_) {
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
		account_ = std::move(other.account_);
		bytes_ = other.bytes_;
		other.bytes_ = 0;
	}
	return *this;
}

CountedBytes::~CountedBytes() {
	Release();
}

void CountedBytes::Count(const shared_ptr<MemoryAccount> &account, idx_t bytes) {
	if (account_ != account) {
		account->Take(bytes);
		Release();
		account_ = account;
	} else if (bytes > bytes_) {
		account->Take(bytes - bytes_);
	} else {
		account->Give(bytes_ - bytes);
	}
	bytes_ = bytes;
}

void CountedBytes::Release() {
	if (account_) {
		account_->Give(bytes_);
		account_.reset();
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
