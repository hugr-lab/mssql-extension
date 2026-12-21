// Spec 090 C3's speed-ups (PR 1): what the step between two states did to one table, told without a page of it read
// (StepTouch / TouchOf) -- the step's written pages by unit, the two catalogs' unit rows, the table's description --
// and when that says both states hold its rows alike (Untouched): a delete bitmap's or a delta store's unit is one of
// the table's units, a unit's row changed or gone is a change, a catalog pass 1 did not make exact is trusted for
// nothing. Over built catalogs and stages; mssql_backup_step_untouched.test reads chain's versions end to end.

#include <iostream>
#include <memory>
#include <string>

#include "backup/backup_catalog_model.hpp"
#include "backup/backup_changes_function.hpp"
#include "backup/backup_opened.hpp"

using namespace duckdb::mssql::backup;

static int failures = 0;

static void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	failures += ok ? 0 : 1;
}

static CatalogUnit Unit(uint64_t auid, uint64_t owner, uint8_t type, int32_t index_id, uint32_t first) {
	CatalogUnit u;
	u.unit.auid = auid;
	u.unit.owner_id = owner;
	u.unit.type = type;
	u.unit.first_page.page = first;
	u.unit.first_page.file = 1;
	u.unit.root_page = u.unit.first_page;
	u.unit.first_iam.page = first + 1;
	u.unit.first_iam.file = 1;
	u.index_id = index_id;
	u.partition_number = 1;
	return u;
}

//! A clustered columnstore of one partition: its compressed rowgroup's segments under the partition's LOB unit (100),
//! a delete bitmap (rowset 20, unit 200) and a delta store (rowset 30, unit 300) beside it, a nonclustered index (unit
//! 400) -- every rowset of the object in its units, as AddRowset puts them.
static CatalogTable Columnstore() {
	CatalogTable t;
	t.object_id = 7;
	t.schema_name = "dbo";
	t.name = "cci";
	t.shape = TableShape::Columnstore;
	t.units.push_back(Unit(100, 10, 2, 1, 40));
	t.units.push_back(Unit(200, 20, 1, 1, 50));
	t.units.push_back(Unit(300, 30, 1, 1, 60));
	t.units.push_back(Unit(400, 40, 1, 2, 70));
	CatalogPartition p;
	p.rowset_id = 10;
	p.partition_number = 1;
	p.delete_bitmap = 20;
	CatalogRowgroup compressed;
	compressed.id = 0;
	compressed.state = 3;
	compressed.rows = 1000;
	CatalogRowgroup open;
	open.id = 1;
	open.state = 1;
	open.rows = 10;
	open.delta_store = 30;
	p.rowgroups = {compressed, open};
	t.partitions.push_back(p);
	CatalogColumn c;
	c.column_id = 1;
	c.name = "id";
	c.system_type_id = 56;
	c.user_type_id = 56;
	c.max_length = 4;
	t.columns.push_back(c);
	return t;
}

//! A step's written pages, those of `units` written.
static std::shared_ptr<WrittenPages> Step(std::initializer_list<uint64_t> units) {
	auto written = std::make_shared<WrittenPages>();
	for (uint64_t u : units) {
		written->by_unit[u].push_back(PagePointer{static_cast<uint32_t>(u), 1});
		written->pages.insert((uint64_t(1) << 32) | u);
	}
	return written;
}

int main() {
	const CatalogTable table = Columnstore();
	RecoveredBackup exact_old, exact_new;

	std::cout << "the step known, nothing of the table written or changed" << std::endl;
	StepTouch touch = TouchOf(Step({999}).get(), &exact_old, &exact_new, table, table);
	Check(touch.known && touch.catalogs_exact && touch.Untouched(), "untouched");

	std::cout << "the step not known (two data versions, a bulk-logged step)" << std::endl;
	touch = TouchOf(nullptr, &exact_old, &exact_new, table, table);
	Check(!touch.known && !touch.Untouched(), "not untouched");

	std::cout << "not recovered" << std::endl;
	touch = TouchOf(Step({}).get(), nullptr, nullptr, table, table);
	Check(!touch.catalogs_exact && !touch.Untouched(), "not untouched");

	std::cout << "a write to one of the table's rowsets alone" << std::endl;
	touch = TouchOf(Step({200}).get(), &exact_old, &exact_new, table, table);
	Check(touch.written_units.size() == 1 && touch.written_units[0] == 200 && !touch.described_otherwise &&
			  touch.changed_units.empty() && !touch.Untouched(),
		  "its delete bitmap (a DELETE of compressed rows, no rowgroup row changed): touched, by that unit");
	touch = TouchOf(Step({300}).get(), &exact_old, &exact_new, table, table);
	Check(touch.written_units == std::vector<uint64_t>{300} && !touch.described_otherwise && !touch.Untouched(),
		  "its delta store (rows into an OPEN rowgroup): touched, by that unit");
	touch = TouchOf(Step({400}).get(), &exact_old, &exact_new, table, table);
	Check(touch.written_units == std::vector<uint64_t>{400} && !touch.Untouched(), "its nonclustered index: touched");
	touch = TouchOf(Step({100}).get(), &exact_old, &exact_new, table, table);
	Check(touch.written_units == std::vector<uint64_t>{100} && !touch.Untouched(), "its segments' unit: touched");

	std::cout << "a unit's row changed, or one state's alone" << std::endl;
	CatalogTable truncated = table;
	truncated.units[0].unit.first_iam = PagePointer();	// a TRUNCATE with no reload: its IAM chain freed
	touch = TouchOf(Step({}).get(), &exact_old, &exact_new, table, truncated);
	Check(touch.changed_units == std::vector<uint64_t>{100} && touch.written_units.empty() && !touch.Untouched(),
		  "the IAM chain freed (no page written): changed");
	CatalogTable rooted = table;
	rooted.units[3].unit.root_page.page = 77;
	touch = TouchOf(Step({}).get(), &exact_old, &exact_new, table, rooted);
	Check(touch.changed_units == std::vector<uint64_t>{400} && !touch.Untouched(), "another root: changed");
	CatalogTable replaced = table;
	replaced.units[0].unit.auid = 101;	// a deferred drop's new unit, a REBUILD
	touch = TouchOf(Step({}).get(), &exact_old, &exact_new, table, replaced);
	Check(touch.changed_units.size() == 2 && !touch.Untouched(), "a unit replaced: the new one and the gone one");
	CatalogTable dropped_index = table;
	dropped_index.units.pop_back();
	touch = TouchOf(Step({400}).get(), &exact_old, &exact_new, table, dropped_index);
	Check(touch.changed_units == std::vector<uint64_t>{400} && touch.written_units == std::vector<uint64_t>{400} &&
			  !touch.Untouched(),
		  "a unit the newer state lacks, written before it went: changed and written");

	std::cout << "described otherwise" << std::endl;
	CatalogTable moved = table;
	moved.partitions[0].rowgroups[1].state = 2;	 // the delta store CLOSED
	touch = TouchOf(Step({}).get(), &exact_old, &exact_new, table, moved);
	Check(touch.described_otherwise && !touch.Untouched(), "a rowgroup's state");
	CatalogTable bitmap = table;
	bitmap.partitions[0].delete_bitmap = 21;
	touch = TouchOf(Step({}).get(), &exact_old, &exact_new, table, bitmap);
	Check(touch.described_otherwise && !touch.Untouched(), "another delete bitmap");
	CatalogTable widened = table;
	widened.columns[0].system_type_id = 127;
	widened.columns[0].user_type_id = 127;
	widened.columns[0].max_length = 8;
	touch = TouchOf(Step({}).get(), &exact_old, &exact_new, table, widened);
	Check(touch.described_otherwise && !touch.Untouched(), "a column's type");

	std::cout << "a catalog pass 1 did not make exact" << std::endl;
	RecoveredBackup given_up;
	given_up.unrecoverable[7] = "sysallocunits' records of no layout";
	touch = TouchOf(Step({}).get(), &exact_old, &given_up, table, table);
	Check(!touch.catalogs_exact && !touch.Untouched(),
		  "a catalog unit unrecoverable in one state: its unit rows the copy's, trusted for nothing");
	RecoveredBackup defining;
	defining.rows.reset(new RecoveryPlan());
	defining.rows->defining[7] = DefiningUnit();
	touch = TouchOf(Step({}).get(), &defining, &exact_new, table, table);
	Check(!touch.catalogs_exact && !touch.Untouched(), "a defining unit kept back: trusted for nothing");
	RecoveredBackup planned;
	planned.rows.reset(new RecoveryPlan());
	touch = TouchOf(Step({}).get(), &planned, &exact_new, table, table);
	Check(touch.catalogs_exact && touch.Untouched(), "a plan with no defining unit left: exact");

	std::cout << (failures ? "FAILED: " : "PASSED") << (failures ? std::to_string(failures) : std::string())
			  << std::endl;
	return failures ? 1 : 0;
}
