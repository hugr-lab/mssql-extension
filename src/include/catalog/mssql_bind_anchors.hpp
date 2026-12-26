// ============================================================================
// Spec 052 Option D — per-ClientContext bind-lifetime anchors for catalog
// entries. Replaces the per-catalog graveyard with a per-query holder of
// shared_ptr that releases at QueryEnd (= bind+execute done).
//
// Problem: DuckDB's catalog API returns optional_ptr<CatalogEntry> (non-owning
// raw pointer). The window between LookupEntry returning the raw pointer and
// our extension code (GetScanFunction / PlanInsert / etc.) running creates a
// UAF if another thread Invalidate()s the entry in that window.
//
// Solution: at LookupEntry time (our override), stash the shared_ptr<entry>
// into a per-ClientContext anchors list. DuckDB calls QueryEnd on every
// ClientContextState at end of each query — that's where we drop the list.
// While the query runs, the anchor keeps the entry alive even if entries_
// dropped its ref via a concurrent Invalidate.
//
// Per-context (not per-catalog) so each connection's anchors are isolated:
// two parallel binds on different connections don't share anchors.
// Per-catalog isolation via the registry key ("mssql_bind_anchors:<context>")
// so two ATTACH'es with different DSNs don't share anchors either.
// ============================================================================

#pragma once

#include <mutex>
#include <unordered_set>
#include <vector>
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/main/client_context_state.hpp"

namespace duckdb {

class MSSQLTableEntry;
struct MSSQLTableColumns;
class MSSQLSchemaEntry;
class ClientContext;
class MSSQLCatalog;

namespace mssql {
class MetadataPool;
}

class MSSQLBindAnchors : public ClientContextState {
public:
	MSSQLBindAnchors() = default;
	~MSSQLBindAnchors() override = default;

	// DuckDB calls this at the end of every query on this ClientContext.
	// Dropping the anchors here releases our reference; if entries_ already
	// dropped its ref (concurrent Invalidate during the query), the
	// underlying entry is freed here.
	void QueryEnd(ClientContext &context) override;

	// Stash a shared_ptr to keep the entry alive until QueryEnd. Called from
	// MSSQLSchemaEntry::LookupEntry and MSSQLCatalog::LookupSchema.
	void AnchorTable(shared_ptr<MSSQLTableEntry> entry);
	void AnchorSchema(shared_ptr<MSSQLSchemaEntry> entry);
	//! Spec 102 D6b: the columns a listing reads, held until QueryEnd (MSSQLMetadataPins); `loaded`: by this query.
	void AnchorColumns(vector<shared_ptr<MSSQLTableColumns>> columns, bool loaded);
	//! Table entries this query's listing put in the pool, held in `entries` or anchored.
	void NoteAdded(const std::vector<shared_ptr<MSSQLTableEntry>> &entries);
	//! A listing that does not fit: what this query's listings added leaves the pool, what was there before stays.
	void DropAdded();

	//! How many schemas this query's system-catalog scan asks for (MSSQLCatalog::GetSchemasForScan),
	//! so a filtered lookup can budget across all of them (MSSQLSchemaEntry::Scan). Unset when no
	//! such scan ran; cleared at QueryEnd.
	void SetSchemasInScan(idx_t count);
	optional_idx SchemasInScan() const;

	//! Issue #752: a listing of the catalog failed in this query (MSSQLCatalog::ListGuarded). Under skip_on_error
	//! the rest of the query lists it as empty without asking the server again -- one wait for an unreachable
	//! server, not one per schema. Cleared at QueryEnd: the next query asks again. Mark answers whether this call
	//! was the first to say so.
	bool MarkListingFailed();
	bool ListingFailed() const;

	// For diagnostics / tests only.
	size_t TableAnchorCount() const;
	size_t SchemaAnchorCount() const;

	// Retrieve (or create) the anchors holder for the given context+catalog
	// pair. Key includes catalog context_name so two ATTACH'es on the same
	// connection don't share anchors.
	static MSSQLBindAnchors &For(ClientContext &context, const MSSQLCatalog &catalog);

private:
	mutable std::mutex mutex_;
	std::vector<shared_ptr<MSSQLTableEntry>> table_anchors_;
	std::vector<shared_ptr<MSSQLSchemaEntry>> schema_anchors_;
	std::vector<shared_ptr<MSSQLTableColumns>> column_anchors_;
	std::unordered_set<const MSSQLTableColumns *> anchored_columns_;  // those in column_anchors_
	std::unordered_set<const void *> added_;  // the entries and columns this query's listings added, all held
	shared_ptr<mssql::MetadataPool> pool_;	  // the catalog's: trimmed at QueryEnd of what this query held
	optional_idx schemas_in_scan_;
	bool listing_failed_ = false;
};

}  // namespace duckdb
