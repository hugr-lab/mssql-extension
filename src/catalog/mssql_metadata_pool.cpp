#include "catalog/mssql_metadata_pool.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/buffer/buffer_pool.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "mssql_reserved_bytes.hpp"

namespace duckdb {
namespace mssql {

MetadataPool::MetadataPool(DatabaseInstance &db)
	: buffers_(BufferManager::GetBufferManager(db)), buffer_pool_(db.GetBufferPool()) {}

shared_ptr<MetadataPool> MetadataPool::Get(DatabaseInstance &db) {
	return db.GetObjectCache().GetOrCreate<MetadataPool>(ObjectType(), db);
}

MetadataPool::ParsedLimit MetadataPool::ParseLimit(const std::string &limit) {
	ParsedLimit parsed;
	if (limit.empty()) {
		return parsed;
	}
	parsed.set = true;
	if (limit.back() == '%') {
		double percent = 0;
		if (TryCast::Operation<string_t, double>(string_t(limit.substr(0, limit.size() - 1)), percent) &&
			percent >= 0 && percent <= 100) {
			parsed.percent = true;
			parsed.share = percent / 100;
			return parsed;
		}
	} else if (StringUtil::TryParseFormattedBytes(limit, parsed.bytes).empty()) {
		return parsed;
	}
	throw InvalidInputException(
		"mssql_catalog_cache_limit takes a size ('256MB') or a percentage of memory_limit ('10%%'), not '%s'; "
		"RESET it for no limit",
		limit);
}

void MetadataPool::CheckLimit(const std::string &limit) {
	ParseLimit(limit);
}

void MetadataPool::SetLimit(const std::string &limit) {
	{
		std::lock_guard<std::mutex> guard(lock_);
		if (limit != limit_text_) {
			limit_ = ParseLimit(limit);
			limit_text_ = limit;
		}
		// Every catalog lookup comes here: while a query holds more than the limit, each would walk the whole list for
		// nothing.
		const auto bytes = LimitLocked();
		if (bytes == applied_limit_) {
			return;
		}
		applied_limit_ = bytes;
	}
	Trim();
}

void MetadataPool::Configure(const std::string &limit, int64_t ttl_seconds) {
	ttl_seconds_ = ttl_seconds;
	SetLimit(limit);
}

optional_idx MetadataPool::Limit() {
	std::lock_guard<std::mutex> guard(lock_);
	return LimitLocked();
}

optional_idx MetadataPool::LimitLocked() const {
	if (!limit_.set) {
		return optional_idx();
	}
	if (!limit_.percent) {
		return limit_.bytes;
	}
	const idx_t memory = buffer_pool_.GetMaxMemory();
	return limit_.share >= 1 ? memory : idx_t(double(memory) * limit_.share);
}

void MetadataPool::Take(idx_t bytes) {
	for (bool retried = false;; retried = true) {
		try {
			buffers_.ReserveMemory(bytes);
			held_ += bytes;
			return;
		} catch (OutOfMemoryException &e) {
			if (!retried && Evict(0)) {
				continue;
			}
			throw OutOfMemoryException(
				"MSSQL: the metadata of the attached catalogs (%s kept) does not fit memory_limit. %s "
				"mssql_catalog_cache_limit (such as '10%%') to keep only what was used last, drop it with "
				"mssql_invalidate_cache(), DETACH a catalog, or raise memory_limit: %s",
				StringUtil::BytesToHumanReadableString(held_.load()), Limit().IsValid() ? "Lower" : "Set",
				ErrorData(e).RawMessage());
		}
	}
}

void MetadataPool::Give(idx_t bytes) {
	held_ -= bytes;
	buffers_.FreeReservedMemory(bytes);
}

bool MetadataPool::Trim() {
	const auto limit = Limit();
	const idx_t held = held_.load();
	Evict(limit.IsValid() && held > limit.GetIndex() ? held - limit.GetIndex() : 0);
	return !limit.IsValid() || held_.load() <= limit.GetIndex();
}

bool MetadataPool::Evict(idx_t need) {
	// Destroyed after the lock is released, by which their memory is given back.
	vector<std::shared_ptr<void>> dropped;
	idx_t freed = 0;
	{
		std::lock_guard<std::mutex> guard(lock_);
		const auto drop = [&](std::list<KeptItem *>::iterator place) {
			auto &item = **place;
			dropped.push_back(item.TakeValue());
			freed += item.bytes_;
			item.listed_ = false;
			return items_.erase(place);
		};
		const int64_t ttl = ttl_seconds_.load();
		const auto now = std::chrono::steady_clock::now();
		const auto expired = [&](KeptItem::time_point loaded_at) {
			return ttl > 0 && loaded_at <= now &&
				   std::chrono::duration_cast<std::chrono::seconds>(now - loaded_at).count() >= ttl;
		};
		if (expired(oldest_)) {
			oldest_ = KeptItem::time_point::max();
			for (auto place = items_.begin(); place != items_.end();) {
				if (expired((*place)->loaded_at_) && !(*place)->InUse()) {
					place = drop(place);
					continue;
				}
				oldest_ = MinValue(oldest_, (*place)->loaded_at_);
				++place;
			}
		}
		for (auto place = items_.end(); freed < need && place != items_.begin();) {
			--place;
			if (!(*place)->InUse()) {
				place = drop(place);
			}
		}
	}
	return freed > 0;
}

void MetadataPool::Drop(const std::unordered_set<const void *> &values) {
	vector<std::shared_ptr<void>> dropped;	// destroyed after the lock is released
	std::lock_guard<std::mutex> guard(lock_);
	for (auto place = items_.begin(); place != items_.end();) {
		auto &item = **place;
		if (values.count(item.Value()) == 0) {
			++place;
			continue;
		}
		dropped.push_back(item.TakeValue());
		item.listed_ = false;
		place = items_.erase(place);
	}
}

void MetadataPool::Add(KeptItem &item) {
	std::lock_guard<std::mutex> guard(lock_);
	item.place_ = items_.insert(items_.begin(), &item);
	item.listed_ = true;
	oldest_ = MinValue(oldest_, item.loaded_at_);
}

void MetadataPool::Remove(KeptItem &item) {
	std::lock_guard<std::mutex> guard(lock_);
	if (item.listed_) {
		items_.erase(item.place_);
		item.listed_ = false;
	}
}

void MetadataPool::TouchLocked(KeptItem &item) {
	items_.splice(items_.begin(), items_, item.place_);
}

//===----------------------------------------------------------------------===//
// TransactionMemory
//===----------------------------------------------------------------------===//

TransactionMemory::TransactionMemory(ClientContext &context, std::string catalog)
	: buffers_(BufferManager::GetBufferManager(*context.db)),
	  catalog_(std::move(catalog)),
	  budget_(OperatorBudget(context)) {}

void TransactionMemory::Refresh(ClientContext &context) {
	budget_ = OperatorBudget(context);
}

void TransactionMemory::Take(idx_t bytes) {
	const idx_t held = held_.fetch_add(bytes) + bytes;
	const idx_t budget = budget_.load();
	std::string why;
	if (held <= budget) {
		try {
			buffers_.ReserveMemory(bytes);
			return;
		} catch (OutOfMemoryException &e) {
			why = ErrorData(e).RawMessage();
		}
	} else {
		why = "operator_memory_limit gives it " + StringUtil::BytesToHumanReadableString(budget);
	}
	held_ -= bytes;
	throw OutOfMemoryException(
		"MSSQL: the metadata of catalog '%s' this transaction reads for itself (%s) does not fit: %s. Raise "
		"operator_memory_limit or memory_limit, or list fewer tables (table_filter, schema_filter)",
		catalog_, StringUtil::BytesToHumanReadableString(held), why);
}

void TransactionMemory::Give(idx_t bytes) {
	held_ -= bytes;
	buffers_.FreeReservedMemory(bytes);
}

}  // namespace mssql
}  // namespace duckdb
