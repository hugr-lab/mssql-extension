//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_schema_changes.cpp
//
// Spec 085 task 24c (PR 4c-3, DQ-47): two catalog models compared.
//===----------------------------------------------------------------------===//

#include "backup/backup_schema_changes.hpp"

#include "backup/backup_bytes.hpp"

#include <algorithm>
#include <map>
#include <set>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

std::string TypeOf(const CatalogColumn &c) {
	// Always Encrypted turned on or off leaves the declared type as it is, and the values are of another.
	return SqlTypeText(c) + (c.is_encrypted ? " ENCRYPTED" : "");
}

SchemaChange TableChange(const std::string &type, const CatalogTable *now, const CatalogTable *old) {
	SchemaChange c;
	c.change_type = type;
	c.object_type = "table";
	const CatalogTable *any = now ? now : old;
	c.type = any->type;
	c.is_ms_shipped = any->is_ms_shipped;
	if (now) {
		c.object_id = now->object_id;
		c.schema_name = now->schema_name;
		c.name = now->name;
	}
	if (old) {
		c.old_object_id = old->object_id;
		c.old_schema_name = old->schema_name;
		c.old_name = old->name;
		if (!now) {
			c.object_id = old->object_id;
		}
	}
	return c;
}

//! A rowset's owner in one state: the object, and whether the rowset holds rows there.
struct RowsetOwner {
	int32_t object_id = 0;
	bool holds_rows = false;
};
using RowsetOwnerMap = std::map<uint64_t, RowsetOwner>;

bool HoldsRows(const CatalogTable &table, const CatalogPartition &p);

//! Every rowset of a model's tables: the object it belongs to, and whether it may hold rows there -- its count
//! (HoldsRows), or any page of its units: sysrowsets' count is written lazily, so a copy can say 0 of a rowset that
//! holds rows; a rowset nothing was put in has no IAM chain and no first page (a SWITCH OUT's empty target).
RowsetOwnerMap RowsetOwners(const CatalogModel &model) {
	RowsetOwnerMap owners;
	for (const auto &t : model.tables) {
		for (const auto &p : t.partitions) {
			RowsetOwner &o = owners[p.rowset_id];
			o.object_id = t.object_id;
			o.holds_rows = HoldsRows(t, p);
			for (const auto &u : t.units) {
				if (u.unit.owner_id == p.rowset_id && (!u.unit.first_iam.IsNull() || !u.unit.first_page.IsNull())) {
					o.holds_rows = true;
				}
			}
		}
	}
	return owners;
}

//! Whether a rowset kept from `old_table` to `new_table` was truncated, from its allocation units (in-row,
//! LOB, row-overflow), measured on the oracle fixture schema_changes.sql: a TRUNCATE frees every page, so
//! a unit's first IAM page goes when nothing was inserted since, and its first page is another when
//! something was (allocation starts anew); past 128 extents (a deferred drop) the unit itself is replaced. A DBCC
//! SHRINKFILE moves the IAM and root pages and leaves the unit's recorded first page as it was, and so does a DELETE of
//! every row: neither is a truncation.
bool Truncated(const CatalogTable &old_table, const CatalogTable &new_table, uint64_t rowset) {
	// A rowset has one unit of each type.
	std::map<uint8_t, const SysAllocUnit *> old_units;
	for (const auto &u : old_table.units) {
		if (u.unit.owner_id == rowset) {
			old_units[u.unit.type] = &u.unit;
		}
	}
	for (const auto &u : new_table.units) {
		if (u.unit.owner_id != rowset) {
			continue;
		}
		auto o = old_units.find(u.unit.type);
		if (o == old_units.end()) {
			continue;
		}
		const auto &before = *o->second;
		// A table past 128 extents is truncated by a deferred drop: its old unit goes, a new one takes its place.
		const bool unit_replaced = before.auid != u.unit.auid;
		const bool chain_gone = !before.first_iam.IsNull() && u.unit.first_iam.IsNull();
		const bool restarted =
			!before.first_page.IsNull() && !u.unit.first_page.IsNull() && !(before.first_page == u.unit.first_page);
		if (unit_replaced || chain_gone || restarted) {
			return true;
		}
	}
	return false;
}

//! What happened to a table's partitions from `old_table` to `new_table` (DQ-47, DQ-49), judged by rowset
//! -- a MERGE or SPLIT renumbers partitions, a rowset is the partition's data (review: by number, a
//! sliding window read as false switches):
//! - a rowset kept that was truncated (Truncated: one of its units' IAM chain gone, or its first page
//!   another; or, spec 089 PR 1c, `logged` says a TRUNCATE between the states emptied it -- a reload that took back
//!   the first page it freed leaves the units as they were): `truncated`;
//! - a new rowset that was another table's in the old state and may have held rows there (RowsetOwners): switched
//!   in, its pages unwritten since, so their LSNs say nothing of the rows -- a reload. One that held none there, no
//!   count and no page, is not (spec 089 PR 1c): a SWITCH OUT swaps its target's empty rowset into the partition it
//!   empties, and rows put in it since are on pages written since, which the row changes see;
//! - an old rowset that is another table's now: switched out, reported by its old partition number;
//! - a new rowset otherwise (a rebuild, a split, the empty partition a switch leaves), or an old one gone
//!   (rebuilt, merged, or switched out to a table since dropped): written pages, which the row changes
//!   see -- no event; but one `logged` says a TRUNCATE emptied first is read whole by the row changes
//!   (`truncated_rowsets`), its rows deleted for the truncate;
//! - but a clustered columnstore's partition whose rows moved to a rowset no table had from one no table keeps:
//!   `rebuilt` (Rebuilt).
struct PartitionEvents {
	std::vector<int32_t> truncated, switched_out, rebuilt;
	std::set<uint64_t> truncated_rowsets, switched_out_rowsets;	 // the same, by rowset (WholeRowsetsOf)
	bool rebuilt_whole = false;	   // rows moved between partitions of other numbers: the table's reload
	std::string switched_in_from;  // a reload's reasons, empty when none
};

//! Whether a partition holds rows, or may: a clustered columnstore's live rowgroups (OPEN, CLOSED, COMPRESSED; a
//! TOMBSTONE's rows are another's too) -- a count unknown (-1: a delta store not listed), or rowgroups that could not
//! be described (a table not decodable, none listed), counted as rows --, a rowstore's count (unknown counted as rows).
bool HoldsRows(const CatalogTable &table, const CatalogPartition &p) {
	if (table.shape != TableShape::Columnstore) {
		return p.rows != 0;
	}
	if (p.rowgroups.empty() && !table.decodable) {
		return true;
	}
	for (const auto &g : p.rowgroups) {
		if (g.rows != 0 && g.state >= 1 && g.state <= 3) {
			return true;
		}
	}
	return false;
}

//! A table made a clustered columnstore, or one no longer (CREATE CLUSTERED COLUMNSTORE INDEX, its DROP): every row's
//! key changes form, a page's for a rowgroup's or back (spec 088 D3) -- a reload of the whole table, rows or none
//! (review of #717: an empty columnstore made an empty heap had no event, and the change listing then refused its older
//! state).
bool ShapeChanged(const CatalogTable &old_table, const CatalogTable &new_table) {
	return (old_table.shape == TableShape::Columnstore) != (new_table.shape == TableShape::Columnstore);
}

//! Spec 088 acceptance 8: a clustered columnstore's rows are keyed by their rowset (D3: `02 ‖ rowset ‖ rowgroup`), so
//! a REBUILD -- new rowsets, the old ones dropped (E11) -- gives every row of the partitions it rebuilt a new key,
//! where a rowstore's rebuild only writes the rows' pages anew, which the row changes see. Read from the rowsets: the
//! partitions whose rowset holding rows left for no table (`left`, the older state's numbers) and those whose rowset
//! holding rows came from no table (`arrived`, the newer state's). Neither, or only one of them, is no event: a rowset
//! gone with no rows put in its place (a switch out to a table since dropped, a MERGE or SPLIT of empty partitions),
//! or rows in a new rowset where none left (a switch in from a table since created, rows loaded into a partition a
//! SPLIT made) -- the row changes see those. Both, of the same numbers (a REBUILD keeps them): the partitions rebuilt,
//! `whole` false. Both, of other numbers -- a REBUILD in the window of a MERGE or SPLIT that renumbered it, the index
//! made anew on another partition scheme, a switch out beside a switch in --: rows moved where the numbers cannot say
//! which, `whole` true, a reload of the table (review of #717: such a REBUILD was not reported; the safe side). A
//! switch out to a table since dropped and rows loaded into the same partition (a rotating window) reads as a rebuild
//! of it, which is what it needs.
std::vector<int32_t> Rebuilt(const CatalogTable &old_table, const CatalogTable &new_table,
							 const std::map<uint64_t, const CatalogPartition *> &new_by_rowset,
							 const RowsetOwnerMap &old_owners, const RowsetOwnerMap &new_owners, bool &whole) {
	whole = false;
	std::vector<int32_t> rebuilt;
	if (old_table.shape != TableShape::Columnstore || new_table.shape != TableShape::Columnstore) {
		return rebuilt;
	}
	std::set<int32_t> left, arrived;
	for (const auto &o : old_table.partitions) {
		if (!new_by_rowset.count(o.rowset_id) && !new_owners.count(o.rowset_id) && HoldsRows(old_table, o)) {
			left.insert(o.partition_number);
		}
	}
	std::set<uint64_t> old_rowsets;
	for (const auto &o : old_table.partitions) {
		old_rowsets.insert(o.rowset_id);
	}
	for (const auto &n : new_table.partitions) {
		if (!old_rowsets.count(n.rowset_id) && !old_owners.count(n.rowset_id) && HoldsRows(new_table, n)) {
			arrived.insert(n.partition_number);
		}
	}
	if (left.empty() || arrived.empty()) {
		return rebuilt;
	}
	whole = left != arrived;
	rebuilt.assign(arrived.begin(), arrived.end());
	return rebuilt;
}

PartitionEvents ComparePartitions(const CatalogTable &old_table, const CatalogTable &new_table,
								  const RowsetOwnerMap &old_owners, const RowsetOwnerMap &new_owners,
								  const LoggedTruncates *logged) {
	PartitionEvents events;
	std::map<uint64_t, const CatalogPartition *> old_by_rowset, new_by_rowset;
	for (const auto &p : old_table.partitions) {
		old_by_rowset[p.rowset_id] = &p;
	}
	for (const auto &p : new_table.partitions) {
		new_by_rowset[p.rowset_id] = &p;
	}
	for (const auto &n : new_by_rowset) {
		const auto &p = *n.second;
		auto kept = old_by_rowset.find(n.first);
		if (kept != old_by_rowset.end()) {
			// Spec 089 PR 1c (review of #823): or the logs between the states say so -- a reload that took back the
			// first page the TRUNCATE freed leaves the units as they were (but the first IAM page, which a shrink
			// moves too).
			if (Truncated(old_table, new_table, n.first) || (logged && logged->Emptied(n.first, old_table))) {
				events.truncated.push_back(p.partition_number);
				events.truncated_rowsets.insert(n.first);
			}
			continue;
		}
		auto was = old_owners.find(n.first);
		if (was != old_owners.end() && was->second.object_id != new_table.object_id && was->second.holds_rows) {
			if (!events.switched_in_from.empty()) {
				events.switched_in_from += "; ";
			}
			events.switched_in_from += "partition " + std::to_string(p.partition_number) +
									   " was switched in from another table (object " +
									   std::to_string(was->second.object_id) +
									   "): its pages are unwritten since, so their LSNs say nothing of its rows";
		}
	}
	for (const auto &o : old_by_rowset) {
		if (new_by_rowset.count(o.first)) {
			continue;
		}
		auto now = new_owners.find(o.first);
		if (now != new_owners.end() && now->second.object_id != new_table.object_id) {
			events.switched_out.push_back(o.second->partition_number);
			events.switched_out_rowsets.insert(o.first);
		}
		// Spec 089 PR 1c (review of #823): a rowset gone otherwise (merged into another) that the logs between the
		// states say a TRUNCATE emptied: its older rows are none of the newer ones -- read whole, deleted for the
		// truncate (no event: no newer partition is it). One switched out keeps its cause: a sliding window truncates
		// its staging table after the SWITCH, the same rowset and units, the rows already gone from this table.
		else if (logged && logged->Emptied(o.first, old_table)) {
			events.truncated_rowsets.insert(o.first);
		}
	}
	events.rebuilt = Rebuilt(old_table, new_table, new_by_rowset, old_owners, new_owners, events.rebuilt_whole);
	return events;
}

void CompareColumns(const CatalogTable &old_table, const CatalogTable &new_table, std::vector<SchemaChange> &out) {
	std::map<int32_t, const CatalogColumn *> old_columns, new_columns;
	for (const auto &c : old_table.columns) {
		old_columns[c.column_id] = &c;
	}
	for (const auto &c : new_table.columns) {
		new_columns[c.column_id] = &c;
	}
	auto column = [&](const std::string &type, const CatalogColumn *now, const CatalogColumn *old) {
		SchemaChange c = TableChange(type, &new_table, &old_table);
		c.change_type = type;
		const CatalogColumn *any = now ? now : old;
		c.column_id = any->column_id;
		if (now) {
			c.column_name = now->name;
			c.sql_type = TypeOf(*now);
			c.is_nullable = now->is_nullable ? 1 : 0;
		}
		if (old) {
			c.old_column_name = old->name;
			c.old_sql_type = TypeOf(*old);
			c.old_is_nullable = old->is_nullable ? 1 : 0;
		}
		out.push_back(std::move(c));
	};
	// DQ-49's order: renames, drops, additions, then type and nullability changes.
	for (const auto &o : old_columns) {
		auto n = new_columns.find(o.first);
		if (n != new_columns.end() && n->second->name != o.second->name) {
			column("column_renamed", n->second, o.second);
		}
	}
	for (const auto &o : old_columns) {
		if (!new_columns.count(o.first)) {
			column("column_dropped", nullptr, o.second);
		}
	}
	for (const auto &n : new_columns) {
		if (!old_columns.count(n.first)) {
			column("column_added", n.second, nullptr);
		}
	}
	for (const auto &o : old_columns) {
		auto n = new_columns.find(o.first);
		if (n == new_columns.end()) {
			continue;
		}
		if (TypeOf(*n->second) != TypeOf(*o.second)) {
			column("column_type_changed", n->second, o.second);
		}
		if (n->second->is_nullable != o.second->is_nullable) {
			column("column_nullability_changed", n->second, o.second);
		}
	}
}

SchemaChange ViewChange(const std::string &type, const CatalogView *now, const CatalogView *old) {
	SchemaChange c;
	c.change_type = type;
	c.object_type = "view";
	c.type = "V";
	c.is_ms_shipped = (now ? now : old)->is_ms_shipped;
	if (now) {
		c.object_id = now->object_id;
		c.schema_name = now->schema_name;
		c.name = now->name;
	}
	if (old) {
		c.old_object_id = old->object_id;
		c.old_schema_name = old->schema_name;
		c.old_name = old->name;
		if (!now) {
			c.object_id = old->object_id;
		}
	}
	return c;
}

std::string NameKey(const std::string &schema, const std::string &name) {
	return schema + '\x1f' + name;
}

//! A model's tables by object id and by schema and name.
struct TableIndex {
	explicit TableIndex(const CatalogModel &model) {
		for (const auto &t : model.tables) {
			by_id[t.object_id] = &t;
			by_name[NameKey(t.schema_name, t.name)] = &t;
		}
	}
	std::map<int32_t, const CatalogTable *> by_id;
	std::map<std::string, const CatalogTable *> by_name;
};

//! Across a history break, where object ids compare as nothing: tables by name, a kept or new name a reload.
void CompareTablesByName(const TableIndex &old_tables, const TableIndex &new_tables, std::vector<SchemaChange> &out) {
	for (const auto &o : old_tables.by_name) {
		if (!new_tables.by_name.count(o.first)) {
			out.push_back(TableChange("table_dropped", nullptr, o.second));
		}
	}
	for (const auto &n : new_tables.by_name) {
		auto o = old_tables.by_name.find(n.first);
		auto c = TableChange("table_reload", n.second, o == old_tables.by_name.end() ? nullptr : o->second);
		c.reason = "the database was restored or recreated between the two states";
		out.push_back(std::move(c));
	}
}

//! A table dropped and another created under its name (a rebuild under a new object id) is one reload of
//! that name, not a drop and a creation: the object ids of both, old and new.
void ReloadsUnderNewId(const TableIndex &old_tables, const TableIndex &new_tables, std::set<int32_t> &reloaded_old,
					   std::set<int32_t> &reloaded_new, std::vector<SchemaChange> &out) {
	for (const auto &o : old_tables.by_id) {
		if (new_tables.by_id.count(o.first)) {
			continue;
		}
		auto same_name = new_tables.by_name.find(NameKey(o.second->schema_name, o.second->name));
		if (same_name != new_tables.by_name.end() && !old_tables.by_id.count(same_name->second->object_id)) {
			auto c = TableChange("table_reload", same_name->second, o.second);
			c.reason = "recreated under a new object id";
			out.push_back(std::move(c));
			reloaded_old.insert(o.first);
			reloaded_new.insert(same_name->second->object_id);
		}
	}
}

//! Why `table`'s index rows in a state are not to be trusted (IndexCatalog::doubtful), or "".
std::string DoubtOf(const CatalogTable &table, const IndexCatalog &indexes) {
	auto doubt = indexes.doubtful.find(table.object_id);
	return doubt == indexes.doubtful.end() ? std::string() : doubt->second;
}

//! A key as `reason` names it: "the primary key pk_x", "none", not judged with why, or -- `given` (keys :=), no
//! usable index of the state on it -- "the key given for it" ("none, as given": the table matched by _mssql_rid).
std::string KeyText(const RowKey &key, const std::string &doubt, bool given = false) {
	if (!doubt.empty()) {
		return "not judged (" + doubt + ")";
	}
	if (!key.Found()) {
		return !given ? "none" : key.columns.empty() ? "none, as given" : "the key given for it";
	}
	return "the " + key.kind + " " + key.index_name;
}

//! `key`'s columns in `table`, in key order.
std::vector<SchemaChange::KeyColumn> KeyColumns(const CatalogTable &table, const RowKey &key) {
	std::vector<SchemaChange::KeyColumn> columns;
	for (const int32_t id : key.columns) {
		SchemaChange::KeyColumn k;
		k.column_id = id;
		for (const auto &c : table.columns) {
			if (c.column_id == id) {
				k.name = c.name;
				k.duckdb_name = c.DuckDBName();
				break;
			}
		}
		columns.push_back(std::move(k));
	}
	return columns;
}

//! The column of id `id` in `table`, or null.
const CatalogColumn *ColumnOf(const CatalogTable &table, int32_t id) {
	for (const auto &c : table.columns) {
		if (c.column_id == id) {
			return &c;
		}
	}
	return nullptr;
}

//! Spec 089 PR 1b: a table_key_changed when the table's key in the newer state is another set of columns (by column
//! id: a renamed column is the same column, a key re-created on the same columns the same key), or the same columns,
//! one of another type (a value the server converted -- binary(4) to binary(8), datetime to datetime2 -- need not
//! equal the lake's). With `given` (the importer's key, keys :=; review of #816) the older side is that key, which
//! the newer state keeps while a usable candidate is keyed on exactly its columns -- an index made again under
//! another id, or another unique index added, moves no key --, else the newer state's D4 pick. Without it, each
//! state's D4 pick: a caller that follows these events holds the pick of each state it reaches, so a key that goes
//! is never missed between calls (a key kept without the importer's own would be: kept from v1 into v2, where D4
//! picks another, it is gone at v3 with no event between v2 and v3). A state not judged (its index rows twice in a
//! fuzzy copy) is an event with that side unknown; two are none: nothing is known of either key. A given key is
//! known whatever the older state holds.
void CompareKeys(const CatalogTable &old_table, const CatalogTable &new_table, const IndexCatalog &old_indexes,
				 const IndexCatalog &new_indexes, const std::vector<int32_t> *given, std::vector<SchemaChange> &out) {
	const std::string new_doubt = DoubtOf(new_table, new_indexes);
	std::string old_doubt = DoubtOf(old_table, old_indexes);
	auto sorted = [](std::vector<int32_t> ids) {
		std::sort(ids.begin(), ids.end());
		return ids;
	};
	RowKey old_key;
	if (given) {
		// The given key, named by the older state's index on exactly its columns when it has a usable one.
		if (old_doubt.empty()) {
			old_key = PickRowKey(old_table, old_indexes.Of(old_table.object_id), std::string(), given);
		}
		if (sorted(old_key.columns) != sorted(*given)) {
			old_key = RowKey();
			old_key.columns = *given;
		}
		old_doubt.clear();
	} else {
		if (!old_doubt.empty() && !new_doubt.empty()) {
			return;
		}
		old_key = PickRowKey(old_table, old_indexes.Of(old_table.object_id), old_doubt);
	}
	const RowKey new_key = PickRowKey(new_table, new_indexes.Of(new_table.object_id), new_doubt, given);
	const std::vector<int32_t> old_ids = sorted(old_key.columns), new_ids = sorted(new_key.columns);
	std::string retyped;
	if (old_doubt.empty() && new_doubt.empty() && old_ids == new_ids) {
		for (const int32_t id : new_ids) {
			const CatalogColumn *was = ColumnOf(old_table, id), *now = ColumnOf(new_table, id);
			if (was && now && TypeOf(*was) != TypeOf(*now)) {
				retyped = "; its key column " + now->name + " changed type, " + TypeOf(*was) + " to " + TypeOf(*now);
				break;
			}
		}
		if (retyped.empty()) {
			return;
		}
	}
	auto c = TableChange("table_key_changed", &new_table, &old_table);
	c.has_keys = true;
	c.key_judged = new_doubt.empty();
	c.old_key_judged = old_doubt.empty();
	c.key_columns = KeyColumns(new_table, new_key);
	c.old_key_columns = KeyColumns(old_table, old_key);
	std::string now = KeyText(new_key, new_doubt), was = KeyText(old_key, old_doubt, given != nullptr);
	if (now == was && retyped.empty()) {
		was += " on other columns";	 // a key column dropped and added again under its name: another column id
	}
	c.reason = "the key is " + now + ", was " + was + retyped;
	out.push_back(std::move(c));
}

//! A table both states hold: its rename, what happened to its partitions, its columns, its key.
void CompareKeptTable(const CatalogTable &old_table, const CatalogTable &new_table, const RowsetOwnerMap &old_owners,
					  const RowsetOwnerMap &new_owners, const IndexCatalog *old_indexes,
					  const IndexCatalog *new_indexes, const KeptKeys *kept_keys, const LoggedTruncates *logged,
					  std::vector<SchemaChange> &out) {
	if (old_table.name != new_table.name || old_table.schema_name != new_table.schema_name) {
		out.push_back(TableChange("table_renamed", &new_table, &old_table));
	}
	const auto events = ComparePartitions(old_table, new_table, old_owners, new_owners, logged);
	// One reload a table: of the whole table for a switch in, a change of shape or rows moved between partitions of
	// other numbers, else of the partitions rebuilt (their numbers the newer state's).
	std::string reload = events.switched_in_from;
	const auto append = [&reload](const std::string &why) { reload += (reload.empty() ? "" : "; ") + why; };
	if (ShapeChanged(old_table, new_table)) {
		append(new_table.shape == TableShape::Columnstore
				   ? "made a clustered columnstore: its rows are keyed by rowgroup since, not by page"
				   : "no longer a clustered columnstore: its rows are keyed by page since, not by rowgroup");
	}
	const bool whole = !reload.empty() || events.rebuilt_whole;
	if (!events.rebuilt.empty()) {
		std::string which;
		for (const auto p : events.rebuilt) {
			which += (which.empty() ? "" : ", ") + std::to_string(p);
		}
		append(
			events.rebuilt_whole
				? "rows of the clustered columnstore left rowsets no table keeps and arrived in rowsets of their own "
				  "under other partition numbers (" +
					  which +
					  " in the newer state: a REBUILD beside a MERGE or SPLIT, the index made on another scheme, a "
					  "switch out beside a switch in), so the keys that changed cannot be told by partition"
				: (events.rebuilt.size() == 1 ? "partition " : "partitions ") + which +
					  ": its rows moved to a rowset of their own (a REBUILD, or a switch out and a load), and a "
					  "clustered columnstore's row is keyed by its rowset, so every key there changed");
	}
	if (!reload.empty()) {
		auto c = TableChange("table_reload", &new_table, &old_table);
		c.reason = reload;
		if (!whole) {
			c.partitions = events.rebuilt;
		}
		out.push_back(std::move(c));
	}
	if (!events.truncated.empty()) {
		auto c = TableChange("table_truncated", &new_table, &old_table);
		c.partitions = events.truncated;
		out.push_back(std::move(c));
	}
	if (!events.switched_out.empty()) {
		auto c = TableChange("partition_switched_out", &new_table, &old_table);
		c.partitions = events.switched_out;
		out.push_back(std::move(c));
	}
	CompareColumns(old_table, new_table, out);
	if (old_indexes && new_indexes) {
		const std::vector<int32_t> *given = nullptr;
		if (kept_keys) {
			auto k = kept_keys->find(old_table.object_id);
			if (k != kept_keys->end()) {
				given = &k->second;
			}
		}
		CompareKeys(old_table, new_table, *old_indexes, *new_indexes, given, out);
	}
}

//! Tables by object id: reloads under a new id, drops, the kept ones, creations.
void CompareTablesById(const TableIndex &old_tables, const TableIndex &new_tables, const RowsetOwnerMap &old_owners,
					   const RowsetOwnerMap &new_owners, const IndexCatalog *old_indexes,
					   const IndexCatalog *new_indexes, const KeptKeys *kept_keys, const LoggedTruncates *logged,
					   std::vector<SchemaChange> &out) {
	std::set<int32_t> reloaded_old, reloaded_new;
	ReloadsUnderNewId(old_tables, new_tables, reloaded_old, reloaded_new, out);
	for (const auto &o : old_tables.by_id) {
		if (!new_tables.by_id.count(o.first) && !reloaded_old.count(o.first)) {
			out.push_back(TableChange("table_dropped", nullptr, o.second));
		}
	}
	for (const auto &o : old_tables.by_id) {
		auto n = new_tables.by_id.find(o.first);
		if (n != new_tables.by_id.end()) {
			CompareKeptTable(*o.second, *n->second, old_owners, new_owners, old_indexes, new_indexes, kept_keys, logged,
							 out);
		}
	}
	for (const auto &n : new_tables.by_id) {
		if (!old_tables.by_id.count(n.first) && !reloaded_new.count(n.first)) {
			out.push_back(TableChange("table_created", n.second, nullptr));
		}
	}
}

//! A view's text into `text` (`has` set), or why it could not be read added to `c`'s reason; an encrypted
//! view's is not asked for.
void ReadViewDefinition(const ViewDefinition &definition, bool old_state, const CatalogView &v, SchemaChange &c,
						std::string &text, bool &has) {
	if (v.is_encrypted) {
		return;
	}
	try {
		text = definition(old_state, v);
		has = true;
	} catch (FormatError &e) {
		std::string why = e.what();
		if (why.compare(0, 8, "backup: ") == 0) {
			why = why.substr(8);
		}
		c.reason = c.reason.empty() ? why : c.reason + "; " + why;
	}
}

void WithDefinitions(const ViewDefinition &definition, SchemaChange &c, const CatalogView *now,
					 const CatalogView *old) {
	if (now) {
		ReadViewDefinition(definition, false, *now, c, c.definition, c.has_definition);
	}
	if (old) {
		ReadViewDefinition(definition, true, *old, c, c.old_definition, c.has_old_definition);
	}
}

//! A view both states hold: its rename, its definition, whether it is indexed.
void CompareKeptView(const CatalogView &old_view, const CatalogView &new_view, const ViewDefinition &definition,
					 std::vector<SchemaChange> &out) {
	if (old_view.name != new_view.name || old_view.schema_name != new_view.schema_name) {
		out.push_back(ViewChange("view_renamed", &new_view, &old_view));
	}
	// The definitions are compared as stored; reading them is what costs (an off-row one), so only a
	// modification date that moved asks.
	if (old_view.modified != new_view.modified || old_view.definition.state != new_view.definition.state) {
		auto c = ViewChange("view_definition_changed", &new_view, &old_view);
		WithDefinitions(definition, c, &new_view, &old_view);
		const bool both_read = c.has_definition && c.has_old_definition;
		// A text that could not be read on either side (encrypted, unreadable) is a change the
		// modification date vouches for, said with NULL texts and the reason (review: else it was lost).
		if (!both_read || c.definition != c.old_definition) {
			if (!both_read && (new_view.is_encrypted || old_view.is_encrypted)) {
				c.reason = c.reason.empty() ? "the view is encrypted (WITH ENCRYPTION): its text is not stored readably"
											: c.reason;
			}
			out.push_back(std::move(c));
		}
	}
	if (old_view.indexed != new_view.indexed) {
		out.push_back(ViewChange(new_view.indexed ? "view_indexed" : "view_unindexed", &new_view, &old_view));
	}
}

//! Views, by object id (by name across a break): drops, the kept ones, creations.
void CompareViews(const CatalogModel &old_model, const CatalogModel &new_model, bool history_break,
				  const ViewDefinition &definition, std::vector<SchemaChange> &out) {
	std::map<std::string, const CatalogView *> old_views, new_views;
	for (const auto &v : old_model.views) {
		old_views[history_break ? NameKey(v.schema_name, v.name) : std::to_string(v.object_id)] = &v;
	}
	for (const auto &v : new_model.views) {
		new_views[history_break ? NameKey(v.schema_name, v.name) : std::to_string(v.object_id)] = &v;
	}
	for (const auto &o : old_views) {
		if (!new_views.count(o.first)) {
			auto c = ViewChange("view_dropped", nullptr, o.second);
			WithDefinitions(definition, c, nullptr, o.second);
			out.push_back(std::move(c));
		}
	}
	for (const auto &o : old_views) {
		auto n = new_views.find(o.first);
		if (n != new_views.end()) {
			CompareKeptView(*o.second, *n->second, definition, out);
		}
	}
	for (const auto &n : new_views) {
		if (!old_views.count(n.first)) {
			auto c = ViewChange("view_created", n.second, nullptr);
			WithDefinitions(definition, c, n.second, nullptr);
			out.push_back(std::move(c));
		}
	}
}

}  // namespace

std::vector<SchemaChange> CompareCatalogs(const CatalogModel &old_model, const CatalogModel &new_model,
										  bool history_break, const ViewDefinition &definition,
										  const CatalogModel *old_owners_model, const CatalogModel *new_owners_model,
										  const IndexCatalog *old_indexes, const IndexCatalog *new_indexes,
										  const KeptKeys *kept_keys, const LoggedTruncates *logged) {
	std::vector<SchemaChange> out;
	// Tables, by object id -- by name across a break, where object ids compare as nothing.
	const TableIndex old_tables(old_model), new_tables(new_model);
	if (history_break) {
		CompareTablesByName(old_tables, new_tables, out);
	} else {
		const auto old_owners = RowsetOwners(old_owners_model ? *old_owners_model : old_model);
		const auto new_owners = RowsetOwners(new_owners_model ? *new_owners_model : new_model);
		CompareTablesById(old_tables, new_tables, old_owners, new_owners, old_indexes, new_indexes, kept_keys, logged,
						  out);
	}
	CompareViews(old_model, new_model, history_break, definition, out);
	return out;
}

bool AsksLoggedTruncates(const CatalogTable &old_table, const CatalogTable &new_table,
						 const std::function<bool(const PagePointer &, bool allocation)> &maybe_written) {
	std::set<uint64_t> new_rowsets;
	for (const auto &p : new_table.partitions) {
		new_rowsets.insert(p.rowset_id);
	}
	std::map<uint64_t, const SysAllocUnit *> old_units;
	for (const auto &u : old_table.units) {
		old_units[u.unit.auid] = &u.unit;
	}
	for (const auto &p : old_table.partitions) {
		if (!new_rowsets.count(p.rowset_id)) {
			return true;  // gone: whether a TRUNCATE emptied it first, only the logs say
		}
		if (Truncated(old_table, new_table, p.rowset_id)) {
			continue;  // the units say so
		}
		for (const auto &u : new_table.units) {
			if (u.unit.owner_id != p.rowset_id) {
				continue;
			}
			auto o = old_units.find(u.unit.auid);
			if (o == old_units.end() || o->second->first_page.IsNull()) {
				continue;  // a unit the older state lacks, or one with no page there: none of its rows to lose
			}
			if (u.unit.first_page.IsNull()) {
				return true;
			}
			// A TRUNCATE frees the IAM chain too (with nothing reloaded its first IAM page goes, Truncated): a reload
			// that took the first page back allocated anew, so its first IAM page is another or was written in the
			// step.
			if (o->second->first_page == u.unit.first_page && maybe_written(u.unit.first_page, false) &&
				(!(o->second->first_iam == u.unit.first_iam) || u.unit.first_iam.IsNull() ||
				 maybe_written(u.unit.first_iam, true))) {
				return true;
			}
		}
	}
	return false;
}

WholeRowsets WholeRowsetsOf(const CatalogTable &old_table, const CatalogTable &new_table, const CatalogModel &old_whole,
							const CatalogModel &new_whole, const LoggedTruncates *logged) {
	const auto events =
		ComparePartitions(old_table, new_table, RowsetOwners(old_whole), RowsetOwners(new_whole), logged);
	WholeRowsets whole;
	whole.truncated = events.truncated_rowsets;
	whole.switched_out = events.switched_out_rowsets;
	return whole;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
