// Spec 085 task 24c (PR 4c-3, DQ-47): CompareCatalogs over synthetic catalog models -- the committed
// samples' states share one schema, so every change an importer applies is pinned here: tables created,
// dropped, renamed and reloaded (recreated under a new object id, rowsets changed, a history break),
// columns renamed, dropped, added, retyped and of another nullability, in DQ-49's order, and the views'
// events with their definitions.

#include <algorithm>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_log_tail.hpp"
#include "backup/backup_log_truncates.hpp"
#include "backup/backup_schema_changes.hpp"

using namespace duckdb::mssql::backup;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

CatalogColumn Column(int32_t id, const std::string &name, const std::string &type, uint8_t system_type_id,
					 bool nullable) {
	CatalogColumn c;
	c.column_id = id;
	c.name = name;
	c.type_name = type;
	c.system_type_name = type;
	c.system_type_id = system_type_id;
	c.max_length = system_type_id == 56 ? 4 : 8;
	c.is_nullable = nullable;
	return c;
}

CatalogTable Table(int32_t id, const std::string &schema, const std::string &name, uint64_t rowset,
				   std::vector<CatalogColumn> columns) {
	CatalogTable t;
	t.object_id = id;
	t.schema_name = schema;
	t.name = name;
	CatalogPartition p;
	p.rowset_id = rowset;
	p.partition_number = 1;
	p.rows = 10;
	t.partitions.push_back(p);
	CatalogUnit u;
	u.unit.auid = rowset * 10;
	u.unit.owner_id = rowset;
	u.unit.type = 1;
	u.unit.first_iam.file = 1;
	u.unit.first_iam.page = static_cast<uint32_t>(rowset);
	u.unit.first_page.file = 1;
	u.unit.first_page.page = static_cast<uint32_t>(rowset) + 1;
	t.units.push_back(u);
	t.columns = std::move(columns);
	return t;
}

CatalogView View(int32_t id, const std::string &name, const std::string &modified, const std::string &text,
				 bool indexed = false) {
	CatalogView v;
	v.object_id = id;
	v.schema_name = "dbo";
	v.name = name;
	v.modified = modified;
	v.definition.state = ModuleDefinition::State::Ready;
	v.definition.text = text;
	v.indexed = indexed;
	return v;
}

const ViewDefinition DEFINITION = [](bool, const CatalogView &v) { return v.definition.text; };

// Spec 089 PR 1b: an index of table `object` keyed by `columns` (column ids, in key order).
CatalogIndex Index(int32_t object, int32_t id, const std::string &name, uint8_t type, bool unique, bool pk,
				   std::vector<int32_t> columns) {
	CatalogIndex i;
	i.object_id = object;
	i.index_id = id;
	i.name = name;
	i.type = type;
	i.is_unique = unique;
	i.is_primary_key = pk;
	int32_t ordinal = 1;
	for (const auto c : columns) {
		CatalogIndexColumn k;
		k.column_id = c;
		k.key_ordinal = ordinal++;
		i.key_columns.push_back(k);
	}
	return i;
}

// A key's columns by name, in key order.
std::vector<std::string> Names(const std::vector<SchemaChange::KeyColumn> &columns) {
	std::vector<std::string> out;
	for (const auto &c : columns) {
		out.push_back(c.name);
	}
	return out;
}

std::vector<std::string> Types(const std::vector<SchemaChange> &changes) {
	std::vector<std::string> out;
	for (const auto &c : changes) {
		out.push_back(c.change_type +
					  (c.column_id ? ":" + std::to_string(c.column_id) : ":" + (c.name.empty() ? c.old_name : c.name)));
	}
	return out;
}

void Print(const std::vector<SchemaChange> &changes) {
	for (const auto &t : Types(changes)) {
		std::cout << "    " << t << std::endl;
	}
}

}  // namespace

int main() {
	std::cout << "schema changes (spec 085 task 24c)" << std::endl;
	{
		CatalogModel old_model, new_model;
		old_model.tables.push_back(Table(10, "dbo", "orders", 100,
										 {Column(1, "id", "int", 56, false), Column(2, "amount", "int", 56, true),
										  Column(3, "note", "int", 56, true), Column(4, "qty", "int", 56, true)}));
		old_model.tables.push_back(Table(20, "dbo", "gone", 200, {Column(1, "id", "int", 56, false)}));
		new_model.tables.push_back(Table(10, "sales", "orders2", 100,
										 {Column(1, "id", "int", 56, false), Column(2, "total", "bigint", 127, true),
										  Column(4, "qty", "int", 56, false), Column(5, "added", "int", 56, true)}));
		new_model.tables.push_back(Table(30, "dbo", "fresh", 300, {Column(1, "id", "int", 56, false)}));
		const auto changes = CompareCatalogs(old_model, new_model, false, DEFINITION);
		const std::vector<std::string> want = {"table_dropped:gone",
											   "table_renamed:orders2",
											   "column_renamed:2",
											   "column_dropped:3",
											   "column_added:5",
											   "column_type_changed:2",
											   "column_nullability_changed:4",
											   "table_created:fresh"};
		Check(Types(changes) == want,
			  "drops, then the kept table's rename and columns in DQ-49's order, then creations");
		if (Types(changes) != want) {
			Print(changes);
		}
		if (changes.size() == want.size()) {
			Check(changes[1].old_schema_name == "dbo" && changes[1].old_name == "orders" &&
					  changes[1].schema_name == "sales",
				  "a rename carries the old and new names");
			Check(changes[2].old_column_name == "amount" && changes[2].column_name == "total",
				  "a column renamed by its id");
			Check(changes[5].old_sql_type == "int" && changes[5].sql_type == "bigint", "a type change, old and new");
			Check(changes[6].old_is_nullable == 1 && changes[6].is_nullable == 0, "a nullability change");
			Check(changes[0].object_id == 20 && changes[0].old_name == "gone", "a drop carries the old object");
		}
	}
	{
		// A table rebuilt under a new object id: one reload, not a drop and a creation.
		CatalogModel old_model, new_model;
		old_model.tables.push_back(Table(10, "dbo", "t", 100, {Column(1, "id", "int", 56, false)}));
		new_model.tables.push_back(Table(12, "dbo", "t", 120, {Column(1, "id", "int", 56, false)}));
		const auto changes = CompareCatalogs(old_model, new_model, false, DEFINITION);
		Check(Types(changes) == std::vector<std::string>({"table_reload:t"}) && changes[0].old_object_id == 10 &&
				  changes[0].object_id == 12 && changes[0].reason.find("new object id") != std::string::npos,
			  "recreated under a new object id: a reload naming both ids");
	}
	{
		// Every table is compared (review of #612): each event carries its object's type and is_ms_shipped --
		// a dropped table its old state's --, so a consumer mirroring the user's objects filters the rest out.
		CatalogModel old_model, new_model;
		auto queue = Table(40, "sys", "queue_messages_1", 400, {Column(1, "id", "int", 56, false)});
		queue.type = "IT";
		queue.is_ms_shipped = true;
		old_model.tables.push_back(queue);
		new_model.tables.push_back(Table(41, "dbo", "fresh", 410, {Column(1, "id", "int", 56, false)}));
		new_model.views.push_back(View(42, "v", "2026-11-23", "SELECT 1 AS x"));
		const auto changes = CompareCatalogs(old_model, new_model, false, DEFINITION);
		Check(Types(changes) == std::vector<std::string>(
									{"table_dropped:queue_messages_1", "table_created:fresh", "view_created:v"}) &&
				  changes[0].type == "IT" && changes[0].is_ms_shipped && changes[1].type == "U" &&
				  !changes[1].is_ms_shipped && changes[2].type == "V" && !changes[2].is_ms_shipped,
			  "an event's type and is_ms_shipped: an internal table's, a user table's, a view's");
	}
	{
		// Partitions (DQ-47 / DQ-49), judged by rowset: a rebuild is nothing (its pages are written anew), a
		// TRUNCATE keeps the rowset and starts its IAM chain anew -- or leaves none when nothing was inserted
		// since --, a partition switched in from another table is a reload and its source switched out.
		CatalogModel old_model, new_model;
		old_model.tables.push_back(Table(10, "dbo", "rebuilt", 100, {Column(1, "id", "int", 56, false)}));
		new_model.tables.push_back(Table(10, "dbo", "rebuilt", 101, {Column(1, "id", "int", 56, false)}));
		// Measured (schema_changes.sql): a TRUNCATE then an INSERT starts the unit at another first page; a
		// shrink moves the IAM page and leaves the recorded first page; past 128 extents the unit is replaced.
		auto truncated = Table(11, "dbo", "truncated", 110, {Column(1, "id", "int", 56, false)});
		old_model.tables.push_back(truncated);
		truncated.units[0].unit.first_page.page = 999;
		new_model.tables.push_back(truncated);
		auto shrunk = Table(19, "dbo", "shrunk", 190, {Column(1, "id", "int", 56, false)});
		old_model.tables.push_back(shrunk);
		shrunk.units[0].unit.first_iam.page = 7;
		new_model.tables.push_back(shrunk);
		auto deferred = Table(22, "dbo", "deferred", 220, {Column(1, "id", "int", 56, false)});
		old_model.tables.push_back(deferred);
		deferred.units[0].unit.auid = 1;
		deferred.units[0].unit.first_iam = PagePointer();
		deferred.units[0].unit.first_page = PagePointer();
		new_model.tables.push_back(deferred);
		auto emptied = Table(17, "dbo", "emptied", 170, {Column(1, "id", "int", 56, false)});
		old_model.tables.push_back(emptied);
		emptied.units[0].unit.first_iam = PagePointer();  // truncated, nothing inserted since
		emptied.partitions[0].rows = 0;
		new_model.tables.push_back(emptied);
		// A clustered columnstore: its in-row unit holds no pages, its LOB unit (the segments) does.
		auto columnstore = Table(18, "dbo", "columnstore", 180, {Column(1, "id", "int", 56, false)});
		columnstore.units[0].unit.first_iam = PagePointer();
		columnstore.units[0].unit.first_page = PagePointer();
		CatalogUnit lob = columnstore.units[0];
		lob.unit.type = 2;
		lob.unit.auid = 1801;
		lob.unit.first_iam.file = 1;
		lob.unit.first_iam.page = 1985;
		lob.unit.first_page.file = 1;
		lob.unit.first_page.page = 1000;
		columnstore.units.push_back(lob);
		old_model.tables.push_back(columnstore);
		columnstore.units[1].unit.first_iam = PagePointer();
		columnstore.units[1].unit.first_page = PagePointer();
		new_model.tables.push_back(columnstore);
		old_model.tables.push_back(Table(12, "dbo", "target", 120, {Column(1, "id", "int", 56, false)}));
		old_model.tables.push_back(Table(13, "dbo", "staging", 130, {Column(1, "id", "int", 56, false)}));
		new_model.tables.push_back(Table(12, "dbo", "target", 130, {Column(1, "id", "int", 56, false)}));
		new_model.tables.push_back(Table(13, "dbo", "staging", 131, {Column(1, "id", "int", 56, false)}));
		auto purged_new = Table(16, "dbo", "purged", 161, {Column(1, "id", "int", 56, false)});
		purged_new.partitions[0].rows = 0;
		old_model.tables.push_back(Table(16, "dbo", "purged", 160, {Column(1, "id", "int", 56, false)}));
		new_model.tables.push_back(purged_new);
		const auto changes = CompareCatalogs(old_model, new_model, false, DEFINITION);
		const std::vector<std::string> want = {"table_truncated:truncated",		 "table_reload:target",
											   "partition_switched_out:staging", "table_truncated:emptied",
											   "table_truncated:columnstore",	 "table_truncated:deferred"};
		Check(Types(changes) == want,
			  "by rowset: a rebuild and a shrink nothing, truncates (restarted, emptied, columnstore, a deferred "
			  "drop), a "
			  "switch in (a reload, its source switched out), a rowset replaced by an empty one "
			  "nothing (the row changes say what left)");
		if (Types(changes) != want) {
			Print(changes);
		} else {
			Check(changes[0].partitions == std::vector<int32_t>({1}), "the partitions concerned");
			Check(changes[1].reason.find("switched in") != std::string::npos, "the switch in says why");
		}
	}
	{
		// An ATTACH whose filters leave the switch's source out (review of #580): the models compared hold
		// the target alone, the rowset's owner is found in every object's models.
		CatalogModel old_whole, new_whole, old_kept, new_kept;
		old_whole.tables.push_back(Table(12, "dbo", "target", 120, {Column(1, "id", "int", 56, false)}));
		old_whole.tables.push_back(Table(13, "dbo", "staging", 130, {Column(1, "id", "int", 56, false)}));
		new_whole.tables.push_back(Table(12, "dbo", "target", 130, {Column(1, "id", "int", 56, false)}));
		new_whole.tables.push_back(Table(13, "dbo", "staging", 131, {Column(1, "id", "int", 56, false)}));
		old_kept.tables.push_back(old_whole.tables[0]);
		new_kept.tables.push_back(new_whole.tables[0]);
		Check(CompareCatalogs(old_kept, new_kept, false, DEFINITION).empty(),
			  "the narrowed models alone: the switch in unseen");
		Check(Types(CompareCatalogs(old_kept, new_kept, false, DEFINITION, &old_whole, &new_whole)) ==
				  std::vector<std::string>({"table_reload:target"}),
			  "owners from every object's models: the target a reload, the source left out of the report");
	}
	{
		// Spec 089 PR 1c: a SWITCH OUT trades rowsets -- the target's empty one into the partition emptied. A rowset
		// that held no rows switched in, its count 0 and no page in its units, is no reload (rows put in it since are
		// on pages written since); one that held rows is.
		CatalogModel old_model, new_model;
		auto source = Table(30, "dbo", "source", 300, {Column(1, "id", "int", 56, false)});
		auto out = Table(31, "dbo", "out", 310, {Column(1, "id", "int", 56, false)});
		out.partitions[0].rows = 0;
		out.units[0].unit.first_iam = PagePointer();  // nothing was ever put in it
		out.units[0].unit.first_page = PagePointer();
		old_model.tables.push_back(source);
		old_model.tables.push_back(out);
		auto source_now = Table(30, "dbo", "source", 310, {Column(1, "id", "int", 56, false)});
		source_now.partitions[0].rows = 0;
		new_model.tables.push_back(source_now);
		new_model.tables.push_back(Table(31, "dbo", "out", 300, {Column(1, "id", "int", 56, false)}));
		// A table TRUNCATEd and loaded again (its unit's first page another), beside it.
		auto emptied = Table(32, "dbo", "emptied", 320, {Column(1, "id", "int", 56, false)});
		old_model.tables.push_back(emptied);
		emptied.units[0].unit.first_page.page = 999;
		new_model.tables.push_back(emptied);
		const auto changes = CompareCatalogs(old_model, new_model, false, DEFINITION);
		const std::vector<std::string> want = {"partition_switched_out:source", "table_reload:out",
											   "partition_switched_out:out", "table_truncated:emptied"};
		Check(
			Types(changes) == want,
			"a switch out: the source switched out, not a reload (the empty rowset it took held no rows); the target a "
			"reload");
		if (Types(changes) != want) {
			Print(changes);
		}
		// The rowsets the change listing reads whole (WholeRowsetsOf): the source's switched out, the truncated one.
		const auto source_whole = WholeRowsetsOf(old_model.tables[0], new_model.tables[0], old_model, new_model);
		Check(source_whole.switched_out == std::set<uint64_t>({300}) && source_whole.truncated.empty(),
			  "the source's rowset switched out, read whole");
		const auto emptied_whole = WholeRowsetsOf(old_model.tables[2], new_model.tables[2], old_model, new_model);
		Check(emptied_whole.truncated == std::set<uint64_t>({320}) && emptied_whole.switched_out.empty(),
			  "the truncated rowset, read whole on both sides");
		const auto out_whole = WholeRowsetsOf(old_model.tables[1], new_model.tables[1], old_model, new_model);
		Check(out_whole.switched_out == std::set<uint64_t>({310}) && out_whole.truncated.empty(),
			  "the target's empty rowset, switched out to the source");
		// sysrowsets' count is written lazily: a target whose copy counts no row but whose unit lists pages may have
		// held rows -- the source a reload, the safe side.
		old_model.tables[1].units[0].unit.first_iam.file = 1;
		old_model.tables[1].units[0].unit.first_iam.page = 77;
		const std::vector<std::string> stale = {"table_reload:source", "partition_switched_out:source",
												"table_reload:out", "partition_switched_out:out",
												"table_truncated:emptied"};
		Check(Types(CompareCatalogs(old_model, new_model, false, DEFINITION)) == stale,
			  "a switched-in rowset whose count is 0 and whose unit lists pages: a reload");
	}
	{
		// A sliding window: p1 switched out to archive, MERGE at the low end, SPLIT at the top -- the
		// partitions renumbered, which by number read as false switches (review).
		auto partitioned = [](int32_t id, std::vector<std::pair<int32_t, uint64_t>> parts) {
			CatalogTable t = Table(id, "dbo", "events", parts.front().second, {Column(1, "id", "int", 56, false)});
			t.partitions.clear();
			t.units.clear();
			for (const auto &p : parts) {
				CatalogPartition partition;
				partition.partition_number = p.first;
				partition.rowset_id = p.second;
				partition.rows = 10;
				t.partitions.push_back(partition);
				CatalogUnit u;
				u.unit.owner_id = p.second;
				u.unit.type = 1;
				u.unit.first_iam.file = 1;
				u.unit.first_iam.page = static_cast<uint32_t>(p.second);
				t.units.push_back(u);
			}
			return t;
		};
		CatalogModel old_model, new_model;
		old_model.tables.push_back(partitioned(20, {{1, 201}, {2, 202}, {3, 203}, {4, 204}}));
		new_model.tables.push_back(partitioned(20, {{1, 202}, {2, 203}, {3, 204}, {4, 205}}));
		new_model.tables.push_back(Table(21, "dbo", "archive", 201, {Column(1, "id", "int", 56, false)}));
		const auto changes = CompareCatalogs(old_model, new_model, false, DEFINITION);
		Check(Types(changes) == std::vector<std::string>({"partition_switched_out:events", "table_created:archive"}),
			  "renumbered partitions: one switch out, no false truncate or reload");
		if (changes.size() == 2) {
			Check(changes[0].partitions == std::vector<int32_t>({1}), "reported by its old partition number");
		} else {
			Print(changes);
		}
	}
	{
		// Spec 088 acceptance 8: a clustered columnstore's rows are keyed by their rowset (D3), so a REBUILD -- new
		// rowsets, the old ones dropped (E11) -- is a reload of the partitions it rebuilt, paired by number; a table
		// made a columnstore or no longer one a reload of the whole table; rowsets that come and go with no rows
		// moved are no event.
		struct Part {
			int32_t number;
			uint64_t rowset;
			int64_t rows;  // in one COMPRESSED rowgroup; 0: none; -1: an OPEN one of unknown rows
		};
		auto columnstore = [](int32_t id, const std::string &name, std::vector<Part> parts) {
			CatalogTable t = Table(id, "dbo", name, parts.front().rowset, {Column(1, "id", "int", 56, false)});
			t.shape = TableShape::Columnstore;
			t.decodable = true;	 // its rowgroups described: an empty partition holds none (undescribed counts as rows)
			t.partitions.clear();
			t.units.clear();
			for (const auto &p : parts) {
				CatalogPartition partition;
				partition.partition_number = p.number;
				partition.rowset_id = p.rowset;
				if (p.rows) {
					CatalogRowgroup g;
					g.state = p.rows < 0 ? 1 : 3;
					g.rows = p.rows;
					partition.rowgroups.push_back(g);
				}
				t.partitions.push_back(partition);
				CatalogUnit u;
				u.unit.auid = p.rowset * 10 + 2;
				u.unit.owner_id = p.rowset;
				u.unit.type = 2;
				u.unit.first_iam.file = 1;
				u.unit.first_iam.page = static_cast<uint32_t>(p.rowset);
				u.unit.first_page.file = 1;
				u.unit.first_page.page = static_cast<uint32_t>(p.rowset) + 1;
				t.units.push_back(u);
			}
			return t;
		};
		CatalogModel old_model, new_model;
		// REBUILD PARTITION = 2; and a whole table's REBUILD.
		old_model.tables.push_back(columnstore(30, "cs_part", {{1, 301, 100}, {2, 302, 100}, {3, 303, 100}}));
		new_model.tables.push_back(columnstore(30, "cs_part", {{1, 301, 100}, {2, 312, 100}, {3, 303, 100}}));
		old_model.tables.push_back(columnstore(31, "cs_whole", {{1, 401, 100}}));
		new_model.tables.push_back(columnstore(31, "cs_whole", {{1, 411, 50}}));
		// A sliding window: partition 1 switched out to a table since dropped, a MERGE and a SPLIT of empty
		// partitions -- rowsets gone and new, no rows moved.
		old_model.tables.push_back(columnstore(32, "cs_window", {{1, 501, 100}, {2, 502, 100}, {3, 503, 0}}));
		new_model.tables.push_back(columnstore(32, "cs_window", {{1, 502, 100}, {2, 503, 0}, {3, 505, 0}}));
		// The same window and a switch in from a table since created, into the partition the SPLIT made: rows left
		// and arrived under other numbers -- the table's reload (review of #717: the safe side).
		old_model.tables.push_back(columnstore(33, "cs_window_in", {{1, 521, 100}, {2, 522, 100}, {3, 523, 0}}));
		new_model.tables.push_back(columnstore(33, "cs_window_in", {{1, 522, 100}, {2, 523, 0}, {3, 526, 100}}));
		// A switch in from a table since created, into an empty partition, whose rowset that table holds now.
		old_model.tables.push_back(columnstore(34, "cs_in", {{1, 601, 100}, {2, 602, 0}}));
		new_model.tables.push_back(columnstore(34, "cs_in", {{1, 601, 100}, {2, 606, 100}}));
		new_model.tables.push_back(columnstore(35, "cs_in_staging", {{1, 602, 0}}));
		// A heap made a clustered columnstore, and a clustered columnstore made a heap: every key changes form.
		old_model.tables.push_back(Table(36, "dbo", "cs_from_heap", 701, {Column(1, "id", "int", 56, false)}));
		new_model.tables.push_back(columnstore(36, "cs_from_heap", {{1, 711, 10}}));
		old_model.tables.push_back(columnstore(38, "cs_to_heap", {{1, 901, 10}}));
		new_model.tables.push_back(Table(38, "dbo", "cs_to_heap", 911, {Column(1, "id", "int", 56, false)}));
		// A REBUILD of a table whose rows were all deleted before it: nothing moved.
		old_model.tables.push_back(columnstore(37, "cs_emptied", {{1, 801, 100}}));
		new_model.tables.push_back(columnstore(37, "cs_emptied", {{1, 811, 0}}));
		// A rotating window: partition 2 switched out to a table since dropped, rows loaded into it again -- read as
		// a rebuild, and a reload of the partition is what it needs.
		old_model.tables.push_back(columnstore(39, "cs_rotate", {{1, 1001, 100}, {2, 1002, 100}}));
		new_model.tables.push_back(columnstore(39, "cs_rotate", {{1, 1001, 100}, {2, 1012, 100}}));
		// A delta store of unknown rows (not listed in sysrowsets) counts as rows.
		old_model.tables.push_back(columnstore(40, "cs_unknown", {{1, 1101, -1}}));
		new_model.tables.push_back(columnstore(40, "cs_unknown", {{1, 1111, 5}}));
		// A slide (partition 1 switched out to a table since dropped, a MERGE) and REBUILD PARTITION of the old 3, now
		// 2: left {1, 3}, arrived {2} -- the table's reload.
		old_model.tables.push_back(
			columnstore(41, "cs_slide_rebuild", {{1, 1201, 100}, {2, 1202, 100}, {3, 1203, 100}, {4, 1204, 0}}));
		new_model.tables.push_back(columnstore(41, "cs_slide_rebuild", {{1, 1202, 100}, {2, 1213, 100}, {3, 1204, 0}}));
		// The index made anew on another scheme (DROP_EXISTING): the rows under partition 2, partition 1 empty; and a
		// partitioned table made one of a single partition.
		old_model.tables.push_back(columnstore(42, "cs_rescheme", {{1, 1301, 100}}));
		new_model.tables.push_back(columnstore(42, "cs_rescheme", {{1, 1311, 0}, {2, 1312, 100}}));
		old_model.tables.push_back(columnstore(43, "cs_unpartitioned", {{1, 1401, 0}, {2, 1402, 100}}));
		new_model.tables.push_back(columnstore(43, "cs_unpartitioned", {{1, 1411, 100}}));
		// Two partitions rebuilt: both named.
		old_model.tables.push_back(columnstore(44, "cs_two", {{1, 1501, 100}, {2, 1502, 100}, {3, 1503, 100}}));
		new_model.tables.push_back(columnstore(44, "cs_two", {{1, 1511, 100}, {2, 1512, 100}, {3, 1503, 100}}));
		// A switch in from a table the older state has, beside a REBUILD: one reload, the table's (a SWITCH trades
		// rowsets, so each side is switched in and out, as 085 reports it). The source took the target's partition 2 in
		// exchange, of no rows but pages listed (its segments' unit): it may have held rows, a reload (spec 089 PR 1c).
		old_model.tables.push_back(columnstore(45, "cs_in_rebuilt", {{1, 1601, 100}, {2, 1602, 0}}));
		old_model.tables.push_back(columnstore(46, "cs_in_source", {{1, 1606, 100}}));
		new_model.tables.push_back(columnstore(45, "cs_in_rebuilt", {{1, 1611, 100}, {2, 1606, 100}}));
		new_model.tables.push_back(columnstore(46, "cs_in_source", {{1, 1602, 0}}));
		// An empty columnstore made an empty heap: a change of shape, rows or none.
		old_model.tables.push_back(columnstore(47, "cs_empty_to_heap", {{1, 1701, 0}}));
		auto empty_heap = Table(47, "dbo", "cs_empty_to_heap", 1711, {Column(1, "id", "int", 56, false)});
		empty_heap.partitions[0].rows = 0;
		new_model.tables.push_back(empty_heap);
		const auto changes = CompareCatalogs(old_model, new_model, false, DEFINITION);
		const std::vector<std::string> want = {"table_reload:cs_part",			"table_reload:cs_whole",
											   "table_reload:cs_window_in",		"partition_switched_out:cs_in",
											   "table_reload:cs_from_heap",		"table_reload:cs_to_heap",
											   "table_reload:cs_rotate",		"table_reload:cs_unknown",
											   "table_reload:cs_slide_rebuild", "table_reload:cs_rescheme",
											   "table_reload:cs_unpartitioned", "table_reload:cs_two",
											   "table_reload:cs_in_rebuilt",	"partition_switched_out:cs_in_rebuilt",
											   "table_reload:cs_in_source",		"partition_switched_out:cs_in_source",
											   "table_reload:cs_empty_to_heap", "table_created:cs_in_staging"};
		Check(
			Types(changes) == want,
			"a columnstore's REBUILD (a partition, the table, two), a rotating window, a delta store of unknown rows: "
			"reloads of their partitions; rows moved under other numbers (a slide, a switch out beside a switch in, "
			"another scheme, unpartitioned), a switch in beside a REBUILD, a change of shape with rows or none: the "
			"table's; a sliding window alone, a switch in from a table since created and a REBUILD of no rows: none");
		if (Types(changes) != want) {
			Print(changes);
		} else {
			auto at = [&changes](const std::string &name) -> const SchemaChange & {
				for (const auto &c : changes) {
					if (c.name == name && c.change_type == "table_reload") {
						return c;
					}
				}
				return changes.front();
			};
			Check(at("cs_part").partitions == std::vector<int32_t>({2}) &&
					  at("cs_part").reason.find("partition 2:") == 0 &&
					  at("cs_part").reason.find("REBUILD") != std::string::npos,
				  "a partition's REBUILD: a reload naming it (" + at("cs_part").reason + ")");
			Check(at("cs_whole").partitions == std::vector<int32_t>({1}) &&
					  at("cs_two").partitions == std::vector<int32_t>({1, 2}) &&
					  at("cs_two").reason.find("partitions 1, 2:") == 0 &&
					  at("cs_rotate").partitions == std::vector<int32_t>({2}) &&
					  at("cs_unknown").partitions == std::vector<int32_t>({1}),
				  "the table's REBUILD, two partitions, a rotating window, an unknown delta store: their partitions");
			bool whole = true;
			for (const char *name : {"cs_window_in", "cs_slide_rebuild", "cs_rescheme", "cs_unpartitioned",
									 "cs_in_rebuilt", "cs_from_heap", "cs_to_heap", "cs_empty_to_heap"}) {
				whole = whole && at(name).partitions.empty();
			}
			Check(whole && at("cs_slide_rebuild").reason.find("other partition numbers") != std::string::npos &&
					  at("cs_in_rebuilt").reason.find("switched in") != std::string::npos &&
					  at("cs_from_heap").reason.find("made a clustered columnstore") == 0 &&
					  at("cs_empty_to_heap").reason.find("no longer a clustered columnstore") == 0,
				  "rows moved under other numbers, a switch in, a change of shape: the whole table, saying why");
		}
	}
	{
		// Across a history break object ids compare as nothing: every table a reload, by name.
		CatalogModel old_model, new_model;
		old_model.tables.push_back(Table(10, "dbo", "t", 100, {Column(1, "id", "int", 56, false)}));
		old_model.tables.push_back(Table(11, "dbo", "only_old", 110, {Column(1, "id", "int", 56, false)}));
		new_model.tables.push_back(Table(10, "dbo", "u", 100, {Column(1, "id", "int", 56, false)}));
		new_model.tables.push_back(Table(55, "dbo", "t", 120, {Column(1, "id", "int", 56, false)}));
		const auto changes = CompareCatalogs(old_model, new_model, true, DEFINITION);
		Check(
			Types(changes) == std::vector<std::string>({"table_dropped:only_old", "table_reload:t", "table_reload:u"}),
			"a history break: the old-only table dropped, every new table a reload, by name");
		if (Types(changes).size() != 3) {
			Print(changes);
		}
	}
	{
		// Views: created, dropped, renamed, redefined (and a modification date alone is no change),
		// indexed.
		CatalogModel old_model, new_model;
		old_model.views.push_back(View(40, "v_old", "m1", "SELECT 1"));
		old_model.views.push_back(View(41, "v_rename", "m1", "SELECT 2"));
		old_model.views.push_back(View(42, "v_redef", "m1", "SELECT 3"));
		old_model.views.push_back(View(43, "v_touched", "m1", "SELECT 4"));
		old_model.views.push_back(View(44, "v_index", "m1", "SELECT 5"));
		new_model.views.push_back(View(41, "v_renamed", "m1", "SELECT 2"));
		new_model.views.push_back(View(42, "v_redef", "m2", "SELECT 33"));
		new_model.views.push_back(View(43, "v_touched", "m2", "SELECT 4"));
		new_model.views.push_back(View(44, "v_index", "m1", "SELECT 5", true));
		new_model.views.push_back(View(45, "v_new", "m1", "SELECT 6"));
		const auto changes = CompareCatalogs(old_model, new_model, false, DEFINITION);
		Check(Types(changes) == std::vector<std::string>({"view_dropped:v_old", "view_renamed:v_renamed",
														  "view_definition_changed:v_redef", "view_indexed:v_index",
														  "view_created:v_new"}),
			  "views: dropped, renamed, redefined, indexed, created; a date alone no change");
		if (Types(changes).size() != 5) {
			Print(changes);
		}
		if (changes.size() == 5) {
			Check(changes[0].old_name == "v_old" && changes[0].has_old_definition &&
					  changes[0].old_definition == "SELECT 1",
				  "a dropped view keeps its old T-SQL");
			Check(changes[2].old_definition == "SELECT 3" && changes[2].definition == "SELECT 33",
				  "a redefinition carries both texts");
			Check(changes[4].has_definition && changes[4].definition == "SELECT 6", "a created view its T-SQL");
		}
	}
	{
		// A definition that cannot be read is said, not thrown.
		CatalogModel old_model, new_model;
		new_model.views.push_back(View(50, "v", "m1", "SELECT 7"));
		const ViewDefinition broken = [](bool, const CatalogView &) -> std::string {
			throw FormatError("backup: the definition is off row past the limit");
		};
		const auto changes = CompareCatalogs(old_model, new_model, false, broken);
		Check(changes.size() == 1 && !changes[0].has_definition &&
				  changes[0].reason.find("past the limit") != std::string::npos,
			  "an unreadable definition: NULL, with the reason");
	}
	{
		// An encrypted view altered: its date moved, its text unreadable on both sides -- the change said, with
		// NULL texts and the reason (review: it was lost).
		CatalogModel old_model, new_model;
		auto v_old = View(60, "secret", "m1", "");
		v_old.is_encrypted = true;
		auto v_new = View(60, "secret", "m2", "");
		v_new.is_encrypted = true;
		old_model.views.push_back(v_old);
		new_model.views.push_back(v_new);
		const auto changes = CompareCatalogs(old_model, new_model, false, DEFINITION);
		Check(changes.size() == 1 && changes[0].change_type == "view_definition_changed" &&
				  !changes[0].has_definition && changes[0].reason.find("encrypted") != std::string::npos,
			  "an encrypted view altered: the change, NULL texts, the reason");
	}
	{
		CatalogModel same;
		same.tables.push_back(Table(10, "dbo", "t", 100, {Column(1, "id", "int", 56, false)}));
		same.views.push_back(View(40, "v", "m1", "SELECT 1"));
		Check(CompareCatalogs(same, same, false, DEFINITION).empty(), "one state: no change");
	}

	std::cout << "the key an import matches rows by (spec 089 D4, PR 1b)" << std::endl;
	{
		// (a) the unique clustered index over a nonclustered primary key.
		auto t = Table(
			10, "dbo", "t", 100,
			{Column(1, "a", "int", 56, false), Column(2, "b", "int", 56, false), Column(3, "c", "int", 56, false)});
		std::vector<CatalogIndex> indexes = {Index(10, 1, "cx", 1, true, false, {1, 2}),
											 Index(10, 2, "pk", 2, true, true, {3})};
		auto key = PickRowKey(t, indexes);
		Check(key.index_name == "cx" && key.kind == "clustered index" && key.columns == std::vector<int32_t>({1, 2}),
			  "(a) the unique clustered index before the primary key");
		indexes[0].is_unique = false;
		key = PickRowKey(t, indexes);
		Check(key.index_name == "pk" && key.kind == "primary key",
			  "(b) the primary key when the clustered index is not unique");
		indexes[1].is_disabled = true;
		key = PickRowKey(t, indexes);
		Check(!key.Found() && key.unusable.count(2) && key.unusable.at(2) == "it is disabled",
			  "a disabled primary key: no key, and why");
		// The rowid choice's order among unique indexes: the single identity column first, then the fewest columns.
		auto u = Table(
			20, "dbo", "u", 200,
			{Column(1, "id", "int", 56, false), Column(2, "a", "int", 56, false), Column(3, "b", "int", 56, false)});
		u.columns[0].is_identity = true;
		std::vector<CatalogIndex> unique = {Index(20, 2, "ux_ab", 2, true, false, {2, 3}),
											Index(20, 3, "ux_id", 2, true, false, {1})};
		Check(PickRowKey(u, unique).index_name == "ux_id", "the identity column's unique index first");
		// Not a candidate: a nullable key column, a computed column not persisted, a datetime2(7), a sql_variant.
		auto n = Table(30, "dbo", "n", 300, {Column(1, "k", "int", 56, true)});
		key = PickRowKey(n, {Index(30, 1, "cx", 1, true, false, {1})});
		Check(!key.Found() && key.unusable.at(1).find("nullable") != std::string::npos, "a nullable key column");
		auto computed =
			Table(40, "dbo", "computed", 400, {Column(1, "a", "int", 56, false), Column(2, "b", "int", 56, false)});
		computed.columns[1].is_computed = true;
		key = PickRowKey(computed, {Index(40, 2, "ux_b", 2, true, false, {2})});
		Check(!key.Found() && key.unusable.at(2).find("not stored") != std::string::npos,
			  "a computed column that is not persisted");
		computed.columns[1].is_persisted = true;
		Check(PickRowKey(computed, {Index(40, 2, "ux_b", 2, true, false, {2})}).Found(), "a persisted one is stored");
		auto dt = Table(50, "dbo", "dt", 500, {Column(1, "k", "datetime2", 42, false)});
		dt.columns[0].scale = 7;
		key = PickRowKey(dt, {Index(50, 1, "pk", 1, true, true, {1})});
		Check(!key.Found() && key.unusable.at(1).find("datetime2(7)") != std::string::npos, "a datetime2(7) key");
		dt.columns[0].scale = 3;
		Check(PickRowKey(dt, {Index(50, 1, "pk", 1, true, true, {1})}).Found(), "a datetime2(3) key");
		auto variant = Table(60, "dbo", "variant", 600, {Column(1, "k", "sql_variant", 98, false)});
		Check(!PickRowKey(variant, {Index(60, 1, "pk", 1, true, true, {1})}).Found(), "a sql_variant key");
		// The index's faults before the column's: a filtered index on a column the table does not hold, filtered;
		// a key column missing before a nullable one.
		auto filtered = Index(10, 3, "fx", 2, true, false, {7});
		filtered.has_filter = true;
		key = PickRowKey(t, {filtered});
		Check(key.unusable.at(3).find("it is filtered") == 0, "a filtered index on a missing column: filtered");
		key = PickRowKey(n, {Index(30, 2, "ux", 2, true, false, {1, 7})});
		Check(key.unusable.at(2) == "its key column 7 is not among the table's columns",
			  "a key column missing before a nullable one");
		// A doubted table (its index rows twice in a fuzzy copy) picks none.
		key = PickRowKey(t, {Index(10, 1, "cx", 1, true, false, {1, 2})}, "twice");
		Check(!key.Found() && key.unusable.at(1) == "twice", "a doubted table's key not judged");
		// The key kept (review of #816): ux_a made again under a higher id than ux_b, which D4 alone picks then.
		auto two = Table(70, "dbo", "two", 700, {Column(1, "a", "int", 56, false), Column(2, "b", "int", 56, false)});
		const std::vector<CatalogIndex> remade = {Index(70, 3, "ux_b", 2, true, false, {2}),
												  Index(70, 4, "ux_a", 2, true, false, {1})};
		Check(PickRowKey(two, remade).index_name == "ux_b", "D4 alone: the lower index id");
		const std::vector<int32_t> on_a = {1};
		Check(PickRowKey(two, remade, std::string(), &on_a).index_name == "ux_a", "the key kept on its columns");
		const std::vector<int32_t> on_ab = {2, 1};
		Check(PickRowKey(two, remade, std::string(), &on_ab).index_name == "ux_b",
			  "a key no candidate is on exactly: D4's pick");
		auto unusable = remade;
		unusable[1].is_disabled = true;
		Check(PickRowKey(two, unusable, std::string(), &on_a).index_name == "ux_b", "a kept key disabled: D4's pick");
	}
	{
		// The key kept between two states (review of #816): with the importer's key given (keys :=), no event while a
		// usable index of the newer state is on exactly its columns; without it, each state's D4 pick compared.
		CatalogModel old_model;
		old_model.tables.push_back(
			Table(10, "dbo", "remade", 100, {Column(1, "a", "int", 56, false), Column(2, "b", "int", 56, false)}));
		old_model.tables.push_back(
			Table(20, "dbo", "clustered", 200, {Column(1, "id", "int", 56, false), Column(2, "a", "int", 56, false)}));
		old_model.tables.push_back(
			Table(30, "dbo", "given", 300, {Column(1, "a", "int", 56, false), Column(2, "b", "int", 56, false)}));
		const CatalogModel new_model = old_model;
		IndexCatalog old_indexes, new_indexes;
		old_indexes.by_object[10] = {Index(10, 2, "ux_a", 2, true, false, {1}),
									 Index(10, 3, "ux_b", 2, true, false, {2})};
		new_indexes.by_object[10] = {Index(10, 3, "ux_b", 2, true, false, {2}),
									 Index(10, 4, "ux_a", 2, true, false, {1})};
		old_indexes.by_object[20] = {Index(20, 2, "pk", 2, true, true, {1})};
		new_indexes.by_object[20] = {Index(20, 1, "cx", 1, true, false, {2}), Index(20, 2, "pk", 2, true, true, {1})};
		// D4 picks ux_b in the older state (the lower id); the newer drops ux_a.
		old_indexes.by_object[30] = {Index(30, 2, "ux_b", 2, true, false, {2}),
									 Index(30, 3, "ux_a", 2, true, false, {1})};
		new_indexes.by_object[30] = {Index(30, 2, "ux_b", 2, true, false, {2})};
		auto changes =
			CompareCatalogs(old_model, new_model, false, DEFINITION, nullptr, nullptr, &old_indexes, &new_indexes);
		Check(Types(changes) == std::vector<std::string>({"table_key_changed:remade", "table_key_changed:clustered"}) &&
				  changes[0].reason == "the key is the unique index ux_b, was the unique index ux_a",
			  "no key given: each state's D4 pick, an index made again or a clustered one added an event");
		KeptKeys kept;
		kept[10] = {1};
		kept[20] = {1};
		changes = CompareCatalogs(old_model, new_model, false, DEFINITION, nullptr, nullptr, &old_indexes, &new_indexes,
								  &kept);
		Check(changes.empty(), "the key given kept: an index made again, a unique clustered index added: no event");
		if (!changes.empty()) {
			Print(changes);
		}
		// The importer's key given: on a (the older state's D4 pick is b), which the newer state drops. The other
		// tables given the keys they keep, so each case below is one table's event.
		kept[30] = {1};
		changes = CompareCatalogs(old_model, new_model, false, DEFINITION, nullptr, nullptr, &old_indexes, &new_indexes,
								  &kept);
		Check(changes.size() == 1 && changes[0].name == "given" &&
				  changes[0].reason == "the key is the unique index ux_b, was the unique index ux_a" &&
				  Names(changes[0].old_key_columns) == std::vector<std::string>({"a"}) &&
				  Names(changes[0].key_columns) == std::vector<std::string>({"b"}),
			  "a given key the newer state no longer holds: the event, from it");
		// A given key no index of the older state is on, listed in the order given; one with a column the table does
		// not hold, which has no names; none given (the table matched by _mssql_rid) while the newer state has a key.
		kept[30] = {2};
		kept[10] = {2, 1};
		changes = CompareCatalogs(old_model, new_model, false, DEFINITION, nullptr, nullptr, &old_indexes, &new_indexes,
								  &kept);
		Check(changes.size() == 1 &&
				  changes[0].reason == "the key is the unique index ux_b, was the key given for it" &&
				  Names(changes[0].old_key_columns) == std::vector<std::string>({"b", "a"}),
			  "a given key no index is on: the newer state's D4 pick, the given key in its order");
		kept[10] = {99};
		changes = CompareCatalogs(old_model, new_model, false, DEFINITION, nullptr, nullptr, &old_indexes, &new_indexes,
								  &kept);
		Check(changes.size() == 1 && changes[0].old_key_columns.size() == 1 &&
				  changes[0].old_key_columns[0].column_id == 99 && changes[0].old_key_columns[0].name.empty(),
			  "a given key on a column the table does not hold: its id, no names");
		kept[10] = {};
		changes = CompareCatalogs(old_model, new_model, false, DEFINITION, nullptr, nullptr, &old_indexes, &new_indexes,
								  &kept);
		Check(changes.size() == 1 && changes[0].reason == "the key is the unique index ux_b, was none, as given" &&
				  changes[0].old_key_columns.empty(),
			  "no key given (_mssql_rid) while the newer state has one: the event, until the importer re-keys");
		// The older state doubted, the key given known; the newer state doubted: that side not judged.
		kept[10] = {1};
		kept[30] = {2};
		auto doubted = old_indexes;
		doubted.doubtful[30] = "twice";
		changes =
			CompareCatalogs(old_model, new_model, false, DEFINITION, nullptr, nullptr, &doubted, &new_indexes, &kept);
		Check(changes.empty(), "the older state doubted, the key given still a key: no event");
		kept[30] = {1};
		changes =
			CompareCatalogs(old_model, new_model, false, DEFINITION, nullptr, nullptr, &doubted, &new_indexes, &kept);
		Check(changes.size() == 1 && changes[0].old_key_judged &&
				  changes[0].reason == "the key is the unique index ux_b, was the key given for it",
			  "the older state doubted, the key given gone: the event, judged");
		auto new_doubted = new_indexes;
		new_doubted.doubtful[30] = "twice";
		kept[30] = {2};
		changes = CompareCatalogs(old_model, new_model, false, DEFINITION, nullptr, nullptr, &old_indexes, &new_doubted,
								  &kept);
		Check(changes.size() == 1 && !changes[0].key_judged && changes[0].old_key_judged &&
				  changes[0].reason == "the key is not judged (twice), was the unique index ux_b",
			  "the newer state doubted, a key given: the event, that side not judged");
		// A key column of another type, the key given: kept, still an event.
		auto retyped = new_model;
		retyped.tables[2].columns[1].type_name = retyped.tables[2].columns[1].system_type_name = "bigint";
		retyped.tables[2].columns[1].system_type_id = 127;
		changes =
			CompareCatalogs(old_model, retyped, false, DEFINITION, nullptr, nullptr, &old_indexes, &new_indexes, &kept);
		Check(Types(changes) == std::vector<std::string>({"column_type_changed:2", "table_key_changed:given"}) &&
				  changes[1].reason.find("changed type, int to bigint") != std::string::npos,
			  "a given key's column retyped: the event");
	}
	{
		// Stepping through three states (the review's case): v1 keyed by pk [1]; v2 adds a unique clustered index on
		// [2] (D4 picks it); v3 drops pk. A caller that follows the events, with no key given, moves to [2] at v2 and
		// stays keyed; one that keeps [1] (keys :=) hears of it at v3.
		CatalogModel model;
		model.tables.push_back(
			Table(10, "dbo", "t", 100, {Column(1, "id", "int", 56, false), Column(2, "a", "int", 56, false)}));
		IndexCatalog v1, v2, v3;
		v1.by_object[10] = {Index(10, 2, "pk", 2, true, true, {1})};
		v2.by_object[10] = {Index(10, 1, "cx", 1, true, false, {2}), Index(10, 2, "pk", 2, true, true, {1})};
		v3.by_object[10] = {Index(10, 1, "cx", 1, true, false, {2})};
		auto first = CompareCatalogs(model, model, false, DEFINITION, nullptr, nullptr, &v1, &v2);
		auto second = CompareCatalogs(model, model, false, DEFINITION, nullptr, nullptr, &v2, &v3);
		Check(first.size() == 1 && Names(first[0].key_columns) == std::vector<std::string>({"a"}) && second.empty(),
			  "no key given: the key moves at v2, none is lost at v3");
		KeptKeys kept;
		kept[10] = {1};
		first = CompareCatalogs(model, model, false, DEFINITION, nullptr, nullptr, &v1, &v2, &kept);
		second = CompareCatalogs(model, model, false, DEFINITION, nullptr, nullptr, &v2, &v3, &kept);
		Check(first.empty() && second.size() == 1 &&
				  second[0].reason == "the key is the clustered index cx, was the primary key pk",
			  "the key given kept at v2, its loss at v3 an event");
	}
	{
		// table_key_changed: a primary key added, one re-created on the same columns (none), a key column renamed
		// (none), the clustered index dropped beside a primary key (re-picked), after the column events.
		CatalogModel old_model, new_model;
		old_model.tables.push_back(Table(10, "dbo", "add_pk", 100, {Column(1, "id", "int", 56, false)}));
		old_model.tables.push_back(Table(20, "dbo", "same", 200, {Column(1, "id", "int", 56, false)}));
		old_model.tables.push_back(Table(30, "dbo", "renamed", 300, {Column(1, "id", "int", 56, false)}));
		old_model.tables.push_back(
			Table(40, "dbo", "repick", 400, {Column(1, "a", "int", 56, false), Column(2, "c", "int", 56, false)}));
		new_model = old_model;
		new_model.tables[2].columns[0].name = "rid";
		IndexCatalog old_indexes, new_indexes;
		old_indexes.by_object[20] = {Index(20, 1, "pk_same", 1, true, true, {1})};
		old_indexes.by_object[30] = {Index(30, 1, "pk_renamed", 1, true, true, {1})};
		old_indexes.by_object[40] = {Index(40, 1, "cx", 1, true, false, {1}), Index(40, 2, "pk", 2, true, true, {2})};
		new_indexes.by_object[10] = {Index(10, 2, "pk_add", 2, true, true, {1})};
		new_indexes.by_object[20] = {Index(20, 2, "ux_same", 2, true, false, {1})};
		new_indexes.by_object[30] = {Index(30, 1, "pk_renamed_2", 1, true, true, {1})};
		new_indexes.by_object[40] = {Index(40, 2, "pk", 2, true, true, {2})};
		const auto changes =
			CompareCatalogs(old_model, new_model, false, DEFINITION, nullptr, nullptr, &old_indexes, &new_indexes);
		const std::vector<std::string> want = {"table_key_changed:add_pk", "column_renamed:1",
											   "table_key_changed:repick"};
		Check(Types(changes) == want, "key changes by column set, after the column events");
		if (Types(changes) != want) {
			Print(changes);
		}
		if (changes.size() == want.size()) {
			Check(changes[0].has_keys && Names(changes[0].key_columns) == std::vector<std::string>({"id"}) &&
					  changes[0].key_columns[0].column_id == 1 && changes[0].key_columns[0].duckdb_name == "id" &&
					  changes[0].old_key_columns.empty() &&
					  changes[0].reason == "the key is the primary key pk_add, was none",
				  "a key added: its columns, none before, the reason");
			Check(Names(changes[2].key_columns) == std::vector<std::string>({"c"}) &&
					  Names(changes[2].old_key_columns) == std::vector<std::string>({"a"}),
				  "a key re-picked: the new and the old columns");
		}
		Check(CompareCatalogs(old_model, new_model, false, DEFINITION).size() == 1, "no indexes given: no key events");
		// A key column of another type on the same columns; one state's index rows doubted (that side not judged);
		// both doubted (nothing known: none).
		auto retyped = new_model;
		retyped.tables[1].columns[0].type_name = retyped.tables[1].columns[0].system_type_name = "bigint";
		retyped.tables[1].columns[0].system_type_id = 127;
		auto same_ids = new_indexes;
		same_ids.by_object[20] = {Index(20, 1, "pk_same", 1, true, true, {1})};
		auto keyed = CompareCatalogs(old_model, retyped, false, DEFINITION, nullptr, nullptr, &old_indexes, &same_ids);
		bool found = false;
		for (const auto &k : keyed) {
			if (k.change_type == "table_key_changed" && k.name == "same") {
				found = k.reason.find("changed type, int to bigint") != std::string::npos;
			}
		}
		Check(found, "a key column of another type is a key change");
		auto doubted = new_indexes;
		doubted.doubtful[10] = "twice";
		auto one = CompareCatalogs(old_model, new_model, false, DEFINITION, nullptr, nullptr, &old_indexes, &doubted);
		Check(!one.empty() && one[0].name == "add_pk" && !one[0].key_judged && one[0].old_key_judged &&
				  one[0].reason == "the key is not judged (twice), was none",
			  "one state doubted: the event, that side not judged");
		auto both_old = old_indexes;
		both_old.doubtful[10] = "twice";
		auto both = CompareCatalogs(old_model, new_model, false, DEFINITION, nullptr, nullptr, &both_old, &doubted);
		Check(both.empty() || both[0].name != "add_pk", "both states doubted: none");
		Check(CompareCatalogs(old_model, new_model, true, DEFINITION, nullptr, nullptr, &old_indexes, &new_indexes)
					  .size() == 4,
			  "across a history break every table reloads, no key events");
	}

	{
		// Spec 089 PR 1c (review of #823): the TRUNCATEs a log holds (TruncateScanner, LoggedTruncates) -- records laid
		// out as measured with fn_dblog on 2017 to 2025.
		std::vector<std::vector<uint8_t>> held;	 // the records' bytes, alive while scanned
		auto record = [&held](uint32_t block, uint16_t slot, uint64_t transaction, uint8_t op, uint8_t context,
							  uint16_t fixed) {
			held.emplace_back(std::max<size_t>(fixed, 24), 0);
			LogRecord r;
			r.lsn.vlf = 1;
			r.lsn.block = block;
			r.lsn.slot = slot;
			r.transaction = transaction;
			r.op = op;
			r.context = context;
			r.fixed_length = fixed;
			r.length = static_cast<uint16_t>(held.back().size());
			r.bytes = held.back().data();
			return r;
		};
		auto put32 = [](uint8_t *p, uint32_t v) {
			for (int i = 0; i < 4; i++) {
				p[i] = static_cast<uint8_t>(v >> (8 * i));
			}
		};
		// LOP_HOBT_DDL ALTER_HOBT of rowset `index << 48 | object << 16 | part`.
		auto altered = [&](uint32_t block, uint16_t slot, uint64_t transaction, uint32_t object) {
			LogRecord r = record(block, slot, transaction, log_op::HOBT_DDL, 0, 36);
			uint8_t *b = held.back().data();
			put32(b + 24, object);
			b[28] = 0x00;
			b[29] = 0x01;  // index part 0x100
			put32(b + 32, 2);
			return r;
		};
		// A SET_BITS in an IAM context clearing an extent's bit (the value set, @52, 0) of unit `unit`.
		auto freed = [&](uint32_t block, uint16_t slot, uint64_t transaction, uint64_t unit) {
			LogRecord r = record(block, slot, transaction, log_op::SET_BITS, log_context::IAM, 54);
			r.has_page = r.has_slot = true;
			r.file = 1;
			r.page = 263;
			r.has_allocation_unit = true;
			r.allocation_unit = unit;
			return r;
		};
		auto marker = [&](uint32_t block, uint16_t slot, uint64_t transaction, uint8_t op) {
			return record(block, slot, transaction, op, 0, 24);
		};
		const uint64_t rowset = (uint64_t(0x100) << 48) | (uint64_t(0x8e) << 16);
		const uint64_t unit = 72057594053984256ULL;
		Lsn last;
		last.vlf = 1;
		last.block = 1000;
		TruncateScanner one(last);
		// 0x10: a TRUNCATE (its extents freed, then its rowset altered), committed.
		one.Add(marker(10, 1, 0x10, log_op::BEGIN_XACT));
		one.Add(freed(10, 2, 0x10, unit));
		one.Add(altered(10, 3, 0x10, 0x8e));
		one.Add(altered(10, 4, 0x10, 0x8e));
		one.Add(marker(10, 5, 0x10, log_op::COMMIT_XACT));
		// 0x11: an ALTER COLUMN (the rowset altered alone); 0x12: a DELETE that frees extents (no HOBT_DDL); 0x13: a
		// REBUILD (both, and the rowset's sysrowsets row deleted); 0x14: a TRUNCATE rolled back.
		one.Add(marker(11, 1, 0x11, log_op::BEGIN_XACT));
		one.Add(altered(11, 2, 0x11, 0x8f));
		one.Add(marker(11, 3, 0x11, log_op::COMMIT_XACT));
		one.Add(marker(12, 1, 0x12, log_op::BEGIN_XACT));
		one.Add(freed(12, 2, 0x12, unit + 65536));
		one.Add(marker(12, 3, 0x12, log_op::COMMIT_XACT));
		one.Add(marker(13, 1, 0x13, log_op::BEGIN_XACT));
		one.Add(freed(13, 2, 0x13, unit + 131072));
		one.Add(altered(13, 3, 0x13, 0x90));
		LogRecord dropped = record(13, 4, 0x13, log_op::DELETE_ROWS, 0, 48);
		dropped.has_allocation_unit = true;
		dropped.allocation_unit = 5ull << 16;  // sys.sysrowsets
		one.Add(dropped);
		one.Add(marker(13, 5, 0x13, log_op::COMMIT_XACT));
		one.Add(marker(14, 1, 0x14, log_op::BEGIN_XACT));
		one.Add(freed(14, 2, 0x14, unit + 196608));
		one.Add(altered(14, 3, 0x14, 0x91));
		one.Add(marker(14, 4, 0x14, log_op::ABORT_XACT));
		// 0x15: a TRUNCATE open at LastLSN, its commit in the next log; 0x16: one committed past LastLSN (not the
		// backup's).
		one.Add(marker(15, 1, 0x15, log_op::BEGIN_XACT));
		one.Add(freed(15, 2, 0x15, unit + 262144));
		one.Add(altered(15, 3, 0x15, 0x92));
		one.Add(marker(16, 1, 0x16, log_op::BEGIN_XACT));
		one.Add(freed(16, 2, 0x16, unit + 327680));
		one.Add(altered(16, 3, 0x16, 0x93));
		one.Add(marker(1001, 1, 0x16, log_op::COMMIT_XACT));
		const BackupTruncates first = one.Finish();
		Check(first.transactions.size() == 3 && first.transactions.count(0x10) && first.transactions.count(0x15) &&
				  first.transactions.count(0x16),
			  "a log keeps a TRUNCATE committed with both kinds, and those open at its end; not an ALTER COLUMN, a "
			  "DELETE, a REBUILD or one rolled back");
		Check(first.transactions.at(0x10).rowsets == std::vector<uint64_t>({rowset}) &&
				  first.transactions.at(0x10).units == std::vector<uint64_t>({unit}),
			  "its rowset as HOBT_DDL names it (index << 48 | object << 16 | partition), its unit as the IAM record's");
		TruncateScanner two{last, Lsn()};  // the next log backup: from the first's LastLSN
		two.Add(marker(2000, 1, 0x15, log_op::COMMIT_XACT));
		const BackupTruncates second = two.Finish();
		const auto merged = LoggedTruncates::Merge({&first, &second}, Lsn(), Lsn());
		Check(merged.truncates.size() == 2, "merged: the TRUNCATE of one log, and the one its next log commits");
		Lsn after;
		after.vlf = 1;
		after.block = 11;
		Check(LoggedTruncates::Merge({&first, &second}, after, Lsn()).truncates.size() == 1,
			  "one committed before the older state is not the step's");
		CatalogTable table = Table(40, "dbo", "t", rowset, {Column(1, "id", "int", 56, false)});
		table.units[0].unit.auid = unit;
		Check(merged.Emptied(rowset, table), "the rowset whose unit it freed extents of, emptied");
		table.units[0].unit.auid = unit + 1;
		Check(!merged.Emptied(rowset, table), "not one whose units it did not free");
		// WholeRowsetsOf and CompareCatalogs with the log's: a TRUNCATE whose reload took back its first page (the
		// units as they were) read whole, and table_truncated.
		CatalogModel old_model, new_model;
		table.units[0].unit.auid = unit;
		old_model.tables.push_back(table);
		new_model.tables.push_back(table);
		Check(WholeRowsetsOf(table, table, old_model, new_model).truncated.empty(),
			  "without the log, the units say nothing of the TRUNCATE");
		Check(WholeRowsetsOf(table, table, old_model, new_model, &merged).truncated == std::set<uint64_t>({rowset}),
			  "with it, the rowset read whole");
		Check(Types(CompareCatalogs(old_model, new_model, false, DEFINITION, nullptr, nullptr, nullptr, nullptr,
									nullptr, &merged)) == std::vector<std::string>({"table_truncated:t"}),
			  "and table_truncated");
		// A rowset gone since (merged into another) that the log says a TRUNCATE emptied: read whole, no event.
		CatalogModel merged_model;
		CatalogTable moved = Table(40, "dbo", "t", rowset + 65536, {Column(1, "id", "int", 56, false)});
		merged_model.tables.push_back(moved);
		const auto gone = WholeRowsetsOf(table, moved, old_model, merged_model, &merged);
		Check(gone.truncated == std::set<uint64_t>({rowset}), "a rowset gone that a TRUNCATE emptied, read whole");
		// Review of #823: a sliding window -- the rowset switched out to a staging table, which is then truncated (the
		// same rowset and units): its rows left by the switch, their cause switch_out.
		CatalogTable staging = Table(41, "dbo", "staging", rowset, {Column(1, "id", "int", 56, false)});
		staging.units[0].unit.auid = unit;
		merged_model.tables.push_back(staging);
		const auto switched = WholeRowsetsOf(table, moved, old_model, merged_model, &merged);
		Check(switched.switched_out == std::set<uint64_t>({rowset}) && switched.truncated.empty(),
			  "a rowset switched out, then truncated in its new table: switched out, not truncated");
		// Review of #823: a transaction a log holds part of, no BEGIN in any log read (its start, and maybe the
		// deletion that makes it a REBUILD, in a log not read): none.
		TruncateScanner partial(last);
		partial.Add(freed(20, 1, 0x20, unit));
		partial.Add(altered(20, 2, 0x20, 0x8e));
		partial.Add(marker(20, 3, 0x20, log_op::COMMIT_XACT));
		const BackupTruncates part = partial.Finish();
		Check(part.transactions.count(0x20) && LoggedTruncates::Merge({&part}, Lsn(), Lsn()).truncates.empty(),
			  "a transaction no log read begins: none");
		// A TRUNCATE rolled back to a savepoint, its transaction committed: the extents set again in compensation.
		TruncateScanner savepoint(last);
		savepoint.Add(marker(21, 1, 0x21, log_op::BEGIN_XACT));
		savepoint.Add(freed(21, 2, 0x21, unit));
		savepoint.Add(altered(21, 3, 0x21, 0x8e));
		LogRecord regain = freed(21, 4, 0x21, unit);
		held.back()[52] = 1;  // the value set: 1, an extent allocated again
		regain.flags = LogRecord::COMPENSATION;
		savepoint.Add(regain);
		savepoint.Add(marker(21, 5, 0x21, log_op::COMMIT_XACT));
		const BackupTruncates rolled = savepoint.Finish();
		Check(LoggedTruncates::Merge({&rolled}, Lsn(), Lsn()).truncates.empty(),
			  "a TRUNCATE rolled back to a savepoint: none");
		// The step's bounds: a LastLSN is the record after its state's, so a commit at the older state's LastLSN is the
		// step's and one at the newer state's is not.
		Lsn commit;
		commit.vlf = 1;
		commit.block = 10;
		commit.slot = 5;
		Check(LoggedTruncates::Merge({&first}, commit, Lsn()).truncates.size() == 1,
			  "a commit at the older state's LastLSN: the step's");
		Check(LoggedTruncates::Merge({&first}, Lsn(), commit).truncates.empty(),
			  "a commit at the newer state's LastLSN: not the step's");

		// Second review of #823 (A): a transaction begun before a backup's end with nothing of a TRUNCATE yet, its
		// TRUNCATE and commit in the next log -- an ETL transaction open across a log backup, or across the older
		// state's own backup.
		TruncateScanner begins(last);
		begins.Add(marker(30, 1, 0x30, log_op::BEGIN_XACT));
		const BackupTruncates begun_only = begins.Finish();
		Check(begun_only.transactions.count(0x30) && begun_only.transactions.at(0x30).begun,
			  "a transaction begun and open at LastLSN, no evidence yet: kept, its BEGIN read");
		TruncateScanner ends{last, Lsn()};
		ends.Add(freed(2001, 1, 0x30, unit));
		ends.Add(altered(2001, 2, 0x30, 0x8e));
		ends.Add(marker(2001, 3, 0x30, log_op::COMMIT_XACT));
		const BackupTruncates ended = ends.Finish();
		Check(LoggedTruncates::Merge({&begun_only, &ended}, Lsn(), Lsn()).truncates.size() == 1,
			  "its TRUNCATE in the next log: the step's");
		Check(LoggedTruncates::Merge({&ended}, Lsn(), Lsn()).truncates.empty(),
			  "without the log holding its BEGIN: none");

		// (C) A TRUNCATE rolled back to a savepoint, then a TRUNCATE again in the same transaction: the unit's last
		// word is the second free.
		TruncateScanner again(last);
		again.Add(marker(31, 1, 0x31, log_op::BEGIN_XACT));
		again.Add(freed(31, 2, 0x31, unit));
		again.Add(altered(31, 3, 0x31, 0x8e));
		LogRecord regained = freed(31, 4, 0x31, unit);
		held.back()[52] = 1;
		regained.flags = LogRecord::COMPENSATION;
		again.Add(regained);
		again.Add(freed(31, 5, 0x31, unit));
		again.Add(altered(31, 6, 0x31, 0x8e));
		again.Add(marker(31, 7, 0x31, log_op::COMMIT_XACT));
		const BackupTruncates twice = again.Finish();
		Check(LoggedTruncates::Merge({&twice}, Lsn(), Lsn()).truncates.size() == 1,
			  "a TRUNCATE rolled back to a savepoint, then another: the second is one");
		// Across two logs: freed in the first (open at its end), given back in the second, which commits: none; the
		// logs in the order their LastLSNs come.
		TruncateScanner open_free(last);
		open_free.Add(marker(32, 1, 0x32, log_op::BEGIN_XACT));
		open_free.Add(freed(32, 2, 0x32, unit));
		open_free.Add(altered(32, 3, 0x32, 0x8e));
		const BackupTruncates freed_first = open_free.Finish();
		TruncateScanner given_back{last, Lsn()};
		LogRecord regain_later = freed(2002, 1, 0x32, unit);
		held.back()[52] = 1;
		regain_later.flags = LogRecord::COMPENSATION;
		given_back.Add(regain_later);
		given_back.Add(marker(2002, 2, 0x32, log_op::COMMIT_XACT));
		const BackupTruncates regain_second = given_back.Finish();
		Check(LoggedTruncates::Merge({&freed_first, &regain_second}, Lsn(), Lsn()).truncates.empty(),
			  "freed in one log, given back in the next: none");
		// A compensation record clearing an extent's bit (an allocation rolled back to a savepoint) frees nothing.
		TruncateScanner undone_allocation(last);
		undone_allocation.Add(marker(33, 1, 0x33, log_op::BEGIN_XACT));
		undone_allocation.Add(altered(33, 2, 0x33, 0x8e));
		LogRecord cleared = freed(33, 3, 0x33, unit);
		cleared.flags = LogRecord::COMPENSATION;
		undone_allocation.Add(cleared);
		undone_allocation.Add(marker(33, 4, 0x33, log_op::COMMIT_XACT));
		const BackupTruncates allocation = undone_allocation.Finish();
		Check(LoggedTruncates::Merge({&allocation}, Lsn(), Lsn()).truncates.empty(),
			  "an ALTER COLUMN beside an allocation rolled back: none");

		// (D) A REBUILD of one table and a TRUNCATE of another in one transaction: the rowset whose catalog rows it
		// deletes is none, the other is one. A DELETE_ROWS as measured on the moves fixture's log: its row image
		// element 0 (a primary record), sysrowsets' rowsetid at 4, sysallocunits' ownerid at 13.
		auto deleted = [&](uint32_t block, uint16_t slot, uint64_t transaction, uint64_t catalog_unit,
						   uint64_t dropped_rowset, uint64_t dropped_unit) {
			const uint16_t fixed = 62;
			const uint16_t row_length = catalog_unit == (5ull << 16) ? 57 : 73;
			const size_t at = (fixed + 2 + 2 + 3) & ~size_t(3);
			held.emplace_back(at + row_length, 0);
			uint8_t *b = held.back().data();
			b[fixed] = 1;  // one element
			b[fixed + 2] = static_cast<uint8_t>(row_length);
			uint8_t *row = b + at;
			row[0] = 0x10;	// a primary record with a null bitmap
			const size_t place = catalog_unit == (5ull << 16) ? 4 : 13;
			for (int i = 0; i < 8; i++) {
				row[place + i] = static_cast<uint8_t>(dropped_rowset >> (8 * i));
				if (catalog_unit == (7ull << 16)) {
					row[4 + i] = static_cast<uint8_t>(dropped_unit >> (8 * i));	 // sysallocunits' auid
				}
			}
			LogRecord r;
			r.lsn.vlf = 1;
			r.lsn.block = block;
			r.lsn.slot = slot;
			r.transaction = transaction;
			r.op = log_op::DELETE_ROWS;
			r.fixed_length = fixed;
			r.length = static_cast<uint16_t>(held.back().size());
			r.bytes = b;
			r.has_allocation_unit = true;
			r.allocation_unit = catalog_unit;
			return r;
		};
		const uint64_t rebuilt = (uint64_t(0x100) << 48) | (uint64_t(0x94) << 16);
		TruncateScanner etl(last);
		etl.Add(marker(34, 1, 0x34, log_op::BEGIN_XACT));
		etl.Add(freed(34, 2, 0x34, unit + 393216));
		etl.Add(altered(34, 3, 0x34, 0x94));
		etl.Add(deleted(34, 4, 0x34, 5ull << 16, rebuilt, 0));
		etl.Add(deleted(34, 5, 0x34, 7ull << 16, rebuilt, unit + 393216));
		etl.Add(freed(34, 6, 0x34, unit));
		etl.Add(altered(34, 7, 0x34, 0x8e));
		etl.Add(marker(34, 8, 0x34, log_op::COMMIT_XACT));
		// A REBUILD alone, its deletions read: none.
		etl.Add(marker(35, 1, 0x35, log_op::BEGIN_XACT));
		etl.Add(freed(35, 2, 0x35, unit + 393216));
		etl.Add(altered(35, 3, 0x35, 0x94));
		etl.Add(deleted(35, 4, 0x35, 7ull << 16, rebuilt, unit + 393216));
		etl.Add(marker(35, 5, 0x35, log_op::COMMIT_XACT));
		const BackupTruncates batch = etl.Finish();
		Check(batch.transactions.count(0x34) && !batch.transactions.count(0x35),
			  "a REBUILD and a TRUNCATE in one transaction kept; a REBUILD alone not");
		const auto etl_merged = LoggedTruncates::Merge({&batch}, Lsn(), Lsn());
		Check(etl_merged.truncates.size() == 1 && etl_merged.truncates[0].rowsets == std::vector<uint64_t>({rowset}) &&
				  etl_merged.truncates[0].units == std::vector<uint64_t>({unit}),
			  "its TRUNCATE's rowset and unit, not the rebuilt one's (the unit it drops)");
		Check(etl_merged.Emptied(rowset, table), "the truncated table emptied");
		CatalogTable rebuilt_table = Table(42, "dbo", "r", rebuilt, {Column(1, "id", "int", 56, false)});
		rebuilt_table.units[0].unit.auid = unit + 393216;
		Check(!etl_merged.Emptied(rebuilt, rebuilt_table), "the rebuilt one not");

		// Second review of #823 (finding 1 of the agent review): parts of one transaction from logs that leave a gap
		// between them -- a full's tail and a differential's that starts later, a log backup missing -- are not put
		// together: what lies in the gap (a rollback to a savepoint, a REBUILD's deletion) is not read.
		Lsn upto_gap;
		upto_gap.vlf = 1;
		upto_gap.block = 40;
		TruncateScanner before_gap{Lsn(), upto_gap};
		before_gap.Add(marker(36, 1, 0x36, log_op::BEGIN_XACT));
		before_gap.Add(freed(36, 2, 0x36, unit));
		before_gap.Add(altered(36, 3, 0x36, 0x8e));
		const BackupTruncates gap_first = before_gap.Finish();
		auto commit_from = [&](uint32_t from_block) {
			Lsn from;
			from.vlf = 1;
			from.block = from_block;
			TruncateScanner after_gap{from, Lsn()};
			after_gap.Add(marker(2003, 1, 0x36, log_op::COMMIT_XACT));
			return after_gap.Finish();
		};
		const BackupTruncates gapped = commit_from(50);
		const BackupTruncates joined_on = commit_from(40);
		Check(LoggedTruncates::Merge({&gap_first, &gapped}, Lsn(), Lsn()).truncates.empty(),
			  "a transaction's parts across a gap in the logs read: none");
		Check(LoggedTruncates::Merge({&gap_first, &joined_on}, Lsn(), Lsn()).truncates.size() == 1,
			  "the same parts from logs that meet: one");
		// A log holding the transaction whole -- its TRUNCATE rolled back to a savepoint -- refuses it; two other logs
		// that each hold a part of it (a full's tail with its BEGIN and free, a later tail with its commit) do not
		// make it one.
		TruncateScanner whole_log{Lsn()};
		whole_log.Add(marker(37, 1, 0x37, log_op::BEGIN_XACT));
		whole_log.Add(freed(37, 2, 0x37, unit));
		whole_log.Add(altered(37, 3, 0x37, 0x8e));
		LogRecord rolled_back = freed(37, 4, 0x37, unit);
		held.back()[52] = 1;
		rolled_back.flags = LogRecord::COMPENSATION;
		whole_log.Add(rolled_back);
		whole_log.Add(marker(2004, 1, 0x37, log_op::COMMIT_XACT));
		const BackupTruncates seen_whole = whole_log.Finish();
		Check(std::find(seen_whole.refused.begin(), seen_whole.refused.end(), 0x37) != seen_whole.refused.end(),
			  "a log holding it whole keeps its refusal");
		Lsn tail_end;
		tail_end.vlf = 1;
		tail_end.block = 38;
		TruncateScanner head_part{Lsn(), tail_end};
		head_part.Add(marker(37, 1, 0x37, log_op::BEGIN_XACT));
		head_part.Add(freed(37, 2, 0x37, unit));
		head_part.Add(altered(37, 3, 0x37, 0x8e));
		const BackupTruncates head = head_part.Finish();
		TruncateScanner commit_part{tail_end, Lsn()};  // from where the first part's ends
		commit_part.Add(marker(2004, 1, 0x37, log_op::COMMIT_XACT));
		const BackupTruncates tail_part = commit_part.Finish();
		Check(LoggedTruncates::Merge({&head, &tail_part}, Lsn(), Lsn()).truncates.size() == 1,
			  "two parts alone (the rollback in neither) read as one");
		Check(LoggedTruncates::Merge({&head, &seen_whole, &tail_part}, Lsn(), Lsn()).truncates.empty(),
			  "with the log that holds it whole: none");

		// Spec 089 PR 1d: a clustered columnstore's ADD COLUMN alters its rowset, then allocates and frees extents of
		// its LOB unit (measured: HOBT_DDLs, 64 allocations, 63 frees); a TRUNCATE frees first. A unit allocated to
		// before any free is none -- in one log, and across two (the allocation open at the first's end) --; a TRUNCATE
		// and its reload in one transaction (frees, then allocations) is one.
		auto allocated = [&](uint32_t block, uint16_t slot, uint64_t transaction, uint64_t of_unit) {
			LogRecord r = freed(block, slot, transaction, of_unit);
			held.back()[52] = 1;  // the value set: 1, an extent allocated
			return r;
		};
		TruncateScanner add_column(last);
		add_column.Add(marker(38, 1, 0x38, log_op::BEGIN_XACT));
		add_column.Add(altered(38, 2, 0x38, 0x8e));
		add_column.Add(allocated(38, 3, 0x38, unit));
		add_column.Add(freed(38, 4, 0x38, unit));
		add_column.Add(marker(38, 5, 0x38, log_op::COMMIT_XACT));
		const BackupTruncates added = add_column.Finish();
		Check(LoggedTruncates::Merge({&added}, Lsn(), Lsn()).truncates.empty(),
			  "a rowset altered, its unit allocated to, then freed: none");
		TruncateScanner first_part(last);
		first_part.Add(marker(39, 1, 0x39, log_op::BEGIN_XACT));
		first_part.Add(altered(39, 2, 0x39, 0x8e));
		first_part.Add(allocated(39, 3, 0x39, unit));
		const BackupTruncates allocated_first = first_part.Finish();
		TruncateScanner second_part{last, Lsn()};
		second_part.Add(freed(2005, 1, 0x39, unit));
		second_part.Add(marker(2005, 2, 0x39, log_op::COMMIT_XACT));
		const BackupTruncates freed_later = second_part.Finish();
		Check(LoggedTruncates::Merge({&allocated_first, &freed_later}, Lsn(), Lsn()).truncates.empty(),
			  "allocated in one log, freed in the next: none");
		TruncateScanner etl_reload(last);
		etl_reload.Add(marker(40, 1, 0x40, log_op::BEGIN_XACT));
		etl_reload.Add(freed(40, 2, 0x40, unit));
		etl_reload.Add(altered(40, 3, 0x40, 0x8e));
		etl_reload.Add(allocated(40, 4, 0x40, unit));
		etl_reload.Add(marker(40, 5, 0x40, log_op::COMMIT_XACT));
		const BackupTruncates reloaded = etl_reload.Finish();
		Check(LoggedTruncates::Merge({&reloaded}, Lsn(), Lsn()).truncates.size() == 1,
			  "a TRUNCATE and its reload in one transaction: one");
		// A unit's first word over the parts decides (review of PR 1d): a TRUNCATE rolled back to a savepoint at the
		// first log's end, the table reloaded and truncated again in the next -- its allocation there no first word.
		TruncateScanner rolled_part(last);
		rolled_part.Add(marker(41, 1, 0x41, log_op::BEGIN_XACT));
		rolled_part.Add(freed(41, 2, 0x41, unit));
		rolled_part.Add(altered(41, 3, 0x41, 0x8e));
		LogRecord set_again = freed(41, 4, 0x41, unit);
		held.back()[52] = 1;
		set_again.flags = LogRecord::COMPENSATION;
		rolled_part.Add(set_again);
		const BackupTruncates rolled_first = rolled_part.Finish();
		TruncateScanner again_part{last, Lsn()};
		again_part.Add(allocated(2006, 1, 0x41, unit));
		again_part.Add(freed(2006, 2, 0x41, unit));
		again_part.Add(marker(2006, 3, 0x41, log_op::COMMIT_XACT));
		const BackupTruncates truncated_again = again_part.Finish();
		Check(LoggedTruncates::Merge({&rolled_first, &truncated_again}, Lsn(), Lsn()).truncates.size() == 1,
			  "rolled back in one log, reloaded and truncated again in the next: one");
		// The same in one log: one.
		TruncateScanner one_log(last);
		one_log.Add(marker(42, 1, 0x42, log_op::BEGIN_XACT));
		one_log.Add(freed(42, 2, 0x42, unit));
		one_log.Add(altered(42, 3, 0x42, 0x8e));
		LogRecord set_back = freed(42, 4, 0x42, unit);
		held.back()[52] = 1;
		set_back.flags = LogRecord::COMPENSATION;
		one_log.Add(set_back);
		one_log.Add(allocated(42, 5, 0x42, unit));
		one_log.Add(freed(42, 6, 0x42, unit));
		one_log.Add(marker(42, 7, 0x42, log_op::COMMIT_XACT));
		const BackupTruncates again_one = one_log.Finish();
		Check(LoggedTruncates::Merge({&again_one}, Lsn(), Lsn()).truncates.size() == 1,
			  "rolled back, reloaded and truncated again in one log: one");
	}

	if (failures) {
		std::cout << failures << " FAILED" << std::endl;
		return 1;
	}
	std::cout << "all passed" << std::endl;
	return 0;
}
