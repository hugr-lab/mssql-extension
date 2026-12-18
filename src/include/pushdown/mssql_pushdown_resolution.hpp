#pragma once

#include <string>

#include "duckdb/common/shared_ptr.hpp"

namespace duckdb {

class ClientContext;
class MSSQLCatalog;
class MSSQLTableEntry;

namespace mssql {

//! Spec 079 § 0.1: the remote-pushdown rewriter's dry run
//! (Catalog::SupportsPushdown) takes no ClientContext, so it cannot look a
//! table up itself -- and a lookup by name without a context would read the
//! shared cache and miss the transaction's own layer (#380: a table the
//! transaction created or altered). But the rewriter resolves every base table
//! through Catalog::GetEntry(context, ...) first, on the same thread, just
//! before asking SupportsPushdown about it. So every entry MSSQLTableSet::GetEntry
//! hands out is noted here, thread-locally, and the dry run reads the one the
//! rewriter itself resolved.
//!
//! Weak references, but not per statement: the shared metadata cache holds
//! the entries too, so a note can outlive the statement that wrote it. That is
//! why a lookup always names the schema (the default one when the reference
//! names none) and the kept run (RemoteExecute) looks the table up again with
//! its own context. Written for every catalog: each is the rewriter's since
//! spec 079 D6's revision (2026-12-17), which decides per statement.
//!
//! The context that resolved it is noted with it: the dry run has none of its
//! own, and the statement's defaults (default_order, default_null_order) and
//! the extension's settings are that context's.
void NoteResolvedTable(ClientContext &context, const MSSQLCatalog &catalog, const shared_ptr<MSSQLTableEntry> &entry);

struct ResolvedTable {
	shared_ptr<MSSQLTableEntry> entry;
	shared_ptr<ClientContext> context;
	explicit operator bool() const {
		return entry && context;
	}
};

//! The entry most recently resolved on this thread for `schema`.`table` in
//! `catalog` (the exact spelling first, then any case), with the context that
//! resolved it; empty when there is none or either is gone.
ResolvedTable FindResolvedTable(const MSSQLCatalog &catalog, const std::string &schema, const std::string &table);

//! The context that most recently resolved a table of `catalog` on this thread (the statement the rewriter is asking
//! about: it asks a catalog only after resolving its tables), or null. For a node none of whose own tables is noted
//! -- one naming only a CTE of an enclosing scope -- whose session settings still decide.
shared_ptr<ClientContext> LastResolvingContext(const MSSQLCatalog &catalog);

}  // namespace mssql
}  // namespace duckdb
