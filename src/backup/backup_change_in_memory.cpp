//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_change_in_memory.cpp
//
// Spec 101 part 2 step B-3: a memory-optimized table's two states as an InMemoryStep reads them. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_change_collector.hpp"
#include "backup/backup_in_memory_rows.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "mssql_reserved_bytes.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

constexpr uint8_t XTYPE_VARBINARY = 165, XTYPE_VARCHAR = 167, XTYPE_NVARCHAR = 231;

//! Whether an ALTER gave column `now` another type than `before`: a row version written before it may then read as
//! another value in the newer state. A longer varchar, nvarchar or varbinary reads the same; a shorter one has lost
//! blanks or zeros.
bool TypeChanged(const CatalogColumn &before, const CatalogColumn &now) {
	const bool variable = now.system_type_id == XTYPE_VARBINARY || now.system_type_id == XTYPE_VARCHAR ||
						  now.system_type_id == XTYPE_NVARCHAR;
	const bool longer =
		variable && before.max_length != -1 && (now.max_length == -1 || now.max_length > before.max_length);
	return before.system_type_id != now.system_type_id || before.precision != now.precision ||
		   before.scale != now.scale || before.collation_id != now.collation_id ||
		   (before.max_length != now.max_length && !longer);
}

//! Whether a row version both states have may read as another value in the newer one.
bool AnyTypeChanged(const CatalogTable &before, const CatalogTable &now) {
	for (const auto &c : now.columns) {
		for (const auto &o : before.columns) {
			if (o.column_id == c.column_id && TypeChanged(o, c)) {
				return true;
			}
		}
	}
	return false;
}

InMemoryPoll InterruptPoll(ClientContext &context) {
	return [&context]() {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
	};
}

//! `name`: the table's, "schema.table".
InMemoryState StateOf(ClientContext &context, const std::string &function, const std::string &name,
					  const OpenedCatalog &catalog, const CatalogTable &t, const std::vector<int32_t> &columns,
					  const char *which) {
	InMemoryState state;
	state.tables = StatementInMemory(context, catalog.opened);
	state.object_id = t.object_id;
	state.columns = InMemoryColumnsOf(t, columns, function);
	state.logs = catalog.opened.backup->InMemoryLogs();
	if (state.tables->Versions(t.object_id).empty() && !state.tables->Dropped(t.object_id)) {
		throw FormatError("backup: " + name + which + ": the In-Memory OLTP checkpoint describes no such table");
	}
	auto held = std::make_shared<ReservedBytes>(BufferManager::GetBufferManager(context),
												"memory-optimized table " + name + which);
	state.hold = [held](uint64_t bytes) { held->Hold(bytes); };
	return state;
}

}  // namespace

std::shared_ptr<const InMemoryStep> OpenInMemoryStep(ClientContext &context, const TableChangesBindData &data) {
	const std::string name = data.schema + "." + data.table;
	InMemoryState now = StateOf(context, data.function, name, *data.states.new_catalog, *data.new_table,
								data.columns.column_ids, " (the newer state)");
	InMemoryState before;
	bool every = false;
	const bool compared = data.old_table && !data.all_inserts;
	if (compared) {
		before = StateOf(context, data.function, name, *data.states.old_catalog, *data.old_table, data.old_staged,
						 " (the older state)");
		every = AnyTypeChanged(*data.old_table, *data.new_table);
	}
	std::shared_ptr<const InMemoryStep> step =
		std::make_shared<InMemoryStep>(std::move(now), compared ? &before : nullptr, every, InterruptPoll(context));
	for (int old_side = 0; old_side < (compared ? 2 : 1); old_side++) {
		for (const auto &column : step->Scan(old_side == 1).Unconverted()) {
			DUCKDB_LOG_WARNING(context,
							   "%s: %s.%s: column %s: a conversion the reader does not have: read as NULL, the rows' "
							   "other columns read",
							   data.function, data.schema, data.table, column);
		}
	}
	struct Holding {
		std::shared_ptr<ReservedBytes> held;
		std::shared_ptr<const InMemoryStep> step;
	};
	auto holding = std::make_shared<Holding>();
	holding->held =
		std::make_shared<ReservedBytes>(BufferManager::GetBufferManager(context), "memory-optimized table " + name);
	holding->held->Hold(step->HeldBytes());
	holding->step = std::move(step);
	return std::shared_ptr<const InMemoryStep>(holding, holding->step.get());
}

bool InMemoryMayHaveChanged(ClientContext &context, const char *function, const OpenedCatalog &newer,
							const CatalogTable &new_table, const OpenedCatalog &older, const CatalogTable &old_table) {
	const std::string name = new_table.schema_name + "." + new_table.name;
	const InMemoryState before = StateOf(context, function, name, older, old_table, {}, " (the older state)");
	const InMemoryStep step(StateOf(context, function, name, newer, new_table, {}, " (the newer state)"), &before,
							AnyTypeChanged(old_table, new_table), InterruptPoll(context));
	return !step.Jobs().empty();
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
