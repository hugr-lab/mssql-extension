#include "catalog/mssql_bind_anchors.hpp"

#include "catalog/mssql_catalog.hpp"
#include "catalog/mssql_metadata_pool.hpp"
#include "catalog/mssql_schema_entry.hpp"
#include "catalog/mssql_table_entry.hpp"
#include "duckdb/main/client_context.hpp"

namespace duckdb {

void MSSQLBindAnchors::QueryEnd(ClientContext &context) {
	// Drop both anchor vectors. If entries_ already dropped its shared_ptr
	// via a concurrent Invalidate during this query, the underlying entry
	// is freed RIGHT HERE (this is the destructor moment user asked for —
	// "bind ends → ref goes away → record dies"). If entries_ still holds
	// its shared_ptr, our drop just decrements refcount; entry stays alive
	// in the live cache for future binds.
	//
	// Held mutex briefly because two threads could in principle race on
	// QueryEnd vs Anchor* if the same ClientContext fan-outs (it shouldn't
	// per DuckDB single-context-per-thread, but cheap to be safe).
	shared_ptr<mssql::MetadataPool> pool;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		table_anchors_.clear();
		schema_anchors_.clear();
		column_anchors_.clear();
		anchored_columns_.clear();
		added_.clear();
		schemas_in_scan_ = optional_idx();
		listing_failed_ = false;
		pool = pool_;
	}
	// Spec 102 D6b: what this query held past mssql_catalog_cache_limit may go now.
	if (pool) {
		pool->Trim();
	}
}

bool MSSQLBindAnchors::MarkListingFailed() {
	std::lock_guard<std::mutex> lock(mutex_);
	const bool first = !listing_failed_;
	listing_failed_ = true;
	return first;
}

bool MSSQLBindAnchors::ListingFailed() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return listing_failed_;
}

void MSSQLBindAnchors::SetSchemasInScan(idx_t count) {
	std::lock_guard<std::mutex> lock(mutex_);
	schemas_in_scan_ = count;
}

optional_idx MSSQLBindAnchors::SchemasInScan() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return schemas_in_scan_;
}

void MSSQLBindAnchors::AnchorTable(shared_ptr<MSSQLTableEntry> entry) {
	if (!entry) {
		return;
	}
	std::lock_guard<std::mutex> lock(mutex_);
	table_anchors_.push_back(std::move(entry));
}

void MSSQLBindAnchors::AnchorSchema(shared_ptr<MSSQLSchemaEntry> entry) {
	if (!entry) {
		return;
	}
	std::lock_guard<std::mutex> lock(mutex_);
	schema_anchors_.push_back(std::move(entry));
}

void MSSQLBindAnchors::AnchorColumns(vector<shared_ptr<MSSQLTableColumns>> columns, bool loaded) {
	std::lock_guard<std::mutex> lock(mutex_);
	// A schema's hit gives again what the load that filled the cache gave: once is enough.
	for (auto &table : columns) {
		if (loaded) {
			added_.insert(table.get());
		}
		if (anchored_columns_.insert(table.get()).second) {
			column_anchors_.push_back(std::move(table));
		}
	}
}

void MSSQLBindAnchors::NoteAdded(const std::vector<shared_ptr<MSSQLTableEntry>> &entries) {
	std::lock_guard<std::mutex> lock(mutex_);
	for (auto &entry : entries) {
		added_.insert(entry.get());
	}
}

void MSSQLBindAnchors::DropAdded() {
	shared_ptr<mssql::MetadataPool> pool;
	std::unordered_set<const void *> added;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		added.swap(added_);
		pool = pool_;
	}
	if (pool) {
		pool->Drop(added);
	}
}

size_t MSSQLBindAnchors::TableAnchorCount() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return table_anchors_.size();
}

size_t MSSQLBindAnchors::SchemaAnchorCount() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return schema_anchors_.size();
}

MSSQLBindAnchors &MSSQLBindAnchors::For(ClientContext &context, const MSSQLCatalog &catalog) {
	// Per-catalog key ensures two ATTACH'es on the same connection get
	// separate anchor lists (lifetimes are independent).
	static const string KEY_PREFIX = "mssql_bind_anchors:";
	const string key = KEY_PREFIX + catalog.GetContextName();
	auto state = context.registered_state->GetOrCreate<MSSQLBindAnchors>(key);
	{
		std::lock_guard<std::mutex> lock(state->mutex_);
		if (!state->pool_) {
			state->pool_ = catalog.GetMetadataPool();
		}
	}
	return *state;
}

}  // namespace duckdb
