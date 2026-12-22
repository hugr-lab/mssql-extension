// Spec 090's verdict on a table under recovery, the listings' rule (issue #813): JudgeRecovery -- CoverageOf, then,
// for a table one recovery does not cover with nothing unrecoverable yet, unrecoverable in a log version (its pages as
// copied are its base's), else JudgeAsCopied against the copy's model, built only then and only past a model of some
// tables searched first (CopiedModel; an unfiltered listing's holds every table, review of #840); a table the final
// catalog lists no base unit of is unrecoverable (CoverageOf). The rule mssql_backup_tables' fuzzy_status and the
// ATTACH (RecoveryStatus) and mssql_backup_changed_tables' status apply, the scan's BindCoverage taking the same steps.
// Over built stages and descriptions; xml_window's committed backup (a primary XML index REBUILT in its tail) is the
// case read end to end, mssql_backup_xml_window.test.

#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_catalog_model.hpp"
#include "backup/backup_function_common.hpp"
#include "backup/backup_opened.hpp"

using namespace duckdb::mssql::backup;

static int failures = 0;

static void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	failures += ok ? 0 : 1;
}

static bool Has(const std::string &text, const std::string &part) {
	return text.find(part) != std::string::npos;
}

//! A table of object `id` whose base unit is `auid` (in-row, the clustered index), with one int column `c` of type
//! `type`.
static CatalogTable Table(int32_t id, uint64_t auid, uint8_t type = 56) {
	CatalogTable t;
	t.object_id = id;
	t.schema_name = "sys";
	t.name = "xml_index_nodes_" + std::to_string(id);
	t.type = "IT";
	CatalogUnit u;
	u.unit.auid = auid;
	u.unit.type = 1;
	u.index_id = 1;
	u.partition_number = 1;
	t.units.push_back(u);
	CatalogUnit nonclustered;  // a secondary index's unit: not a base unit, never judged
	nonclustered.unit.auid = auid + 1000;
	nonclustered.unit.type = 1;
	nonclustered.index_id = 2;
	t.units.push_back(nonclustered);
	CatalogColumn c;
	c.column_id = 1;
	c.name = "c";
	c.system_type_id = type;
	c.user_type_id = type;
	c.max_length = 4;
	t.columns.push_back(c);
	return t;
}

//! The copy's model holding `tables`, as CopiedModel is given an ATTACH's.
static std::shared_ptr<const CatalogModel> CopyOf(std::vector<CatalogTable> tables) {
	auto model = std::make_shared<CatalogModel>();
	model->tables = std::move(tables);
	return model;
}

//! Whether `judge` asked `copy` for its model: a CopiedModel with no copy known fails every Get.
static bool AsksTheCopy(const std::function<void(CopiedModel &)> &judge) {
	CopiedModel unknown;
	try {
		judge(unknown);
	} catch (FormatError &) {
		return true;
	}
	return false;
}

static void TestCovered() {
	std::cout << "a table recovery covers" << std::endl;
	RecoveredBackup stage;
	stage.units = {100};
	const CatalogTable t = Table(7, 100);
	RecoveryCoverage coverage;
	const bool asked =
		AsksTheCopy([&](CopiedModel &copy) { coverage = JudgeRecovery(stage, nullptr, t, false, copy); });
	Check(!asked, "the copy's model is not built for a covered table");
	Check(coverage.Covered(), "covered: recovered");

	// A guarded unit the tail holds no record of: exact as copied (spec 090 PR 4).
	RecoveredBackup guarded;
	guarded.guarded[100] = "a columnstore's delete bitmap of no layout";
	guarded.untouched = {100};
	const bool asked_guarded =
		AsksTheCopy([&](CopiedModel &copy) { coverage = JudgeRecovery(guarded, nullptr, t, false, copy); });
	Check(!asked_guarded && coverage.Covered(), "a guarded unit the tail never touched is covered");
}

static void TestUnrecoverableFirst() {
	std::cout << "a unit recovery could not make exact (D7) decides before the copy" << std::endl;
	RecoveredBackup stage;
	stage.unrecoverable[200] = "a record of no layout";
	const CatalogTable t = Table(7, 200);
	RecoveryCoverage coverage;
	const bool asked =
		AsksTheCopy([&](CopiedModel &copy) { coverage = JudgeRecovery(stage, nullptr, t, false, copy); });
	Check(!asked, "the copy's model is not built");
	Check(coverage.unrecoverable == "a record of no layout", "unrecoverable, D7's reason: " + coverage.unrecoverable);
	Check(coverage.not_recovered.empty(), "nothing not_recovered beside it");
}

static void TestInternalTable() {
	std::cout << "an internal table (no unit planned) read as copied" << std::endl;
	RecoveredBackup stage;	// plans nothing: an internal table's units are none of its units
	const CatalogTable final_table = Table(7, 300);

	// The tail changed no catalog row of it: as copied, D11's status deciding.
	CopiedModel same(CopyOf({Table(5, 50), Table(7, 300)}));
	RecoveryCoverage coverage = JudgeRecovery(stage, nullptr, final_table, false, same);
	Check(coverage.unrecoverable.empty(), "described alike: not unrecoverable");
	Check(coverage.not_recovered == "restore mode does not recover an internal table",
		  "not_recovered: " + coverage.not_recovered);

	// A REBUILD in the tail gave it a new unit: read as copied it is not what RESTORE gives.
	CopiedModel rebuilt(CopyOf({Table(7, 299)}));
	coverage = JudgeRecovery(stage, nullptr, final_table, false, rebuilt);
	Check(Has(coverage.unrecoverable, "restore mode does not recover an internal table") &&
			  Has(coverage.unrecoverable, "the backup's log tail changed its schema"),
		  "a new unit: unrecoverable: " + coverage.unrecoverable);
	Check(coverage.not_recovered.empty(), "and no longer not_recovered");

	// An ALTER of a column in the tail.
	CopiedModel altered(CopyOf({Table(7, 300, 127)}));
	coverage = JudgeRecovery(stage, nullptr, final_table, false, altered);
	Check(Has(coverage.unrecoverable, "the backup's log tail changed its schema"),
		  "a column's type changed: unrecoverable: " + coverage.unrecoverable);

	// Made in the tail: the copy has no table of its object id.
	CopiedModel none(CopyOf({Table(5, 50)}));
	coverage = JudgeRecovery(stage, nullptr, final_table, false, none);
	Check(Has(coverage.unrecoverable, "it was made in the backup's log tail") &&
			  Has(coverage.unrecoverable, "the backup's copy holds none of it"),
		  "made in the tail: unrecoverable: " + coverage.unrecoverable);
}

static void TestGuardedChanged() {
	std::cout << "a guarded unit the tail changed" << std::endl;
	RecoveredBackup stage;
	stage.guarded[400] = "a clustered columnstore its catalog does not describe";
	const CatalogTable final_table = Table(9, 400);
	CopiedModel same(CopyOf({Table(9, 400)}));
	RecoveryCoverage coverage = JudgeRecovery(stage, nullptr, final_table, false, same);
	Check(coverage.unrecoverable.empty() &&
			  coverage.not_recovered == "a clustered columnstore its catalog does not describe",
		  "described alike: not_recovered, the guard's reason: " + coverage.not_recovered);
	CopiedModel rebuilt(CopyOf({Table(9, 401)}));
	coverage = JudgeRecovery(stage, nullptr, final_table, false, rebuilt);
	Check(Has(coverage.unrecoverable,
			  "a clustered columnstore its catalog does not describe; the backup's log tail "
			  "changed its schema"),
		  "a new unit: unrecoverable: " + coverage.unrecoverable);
}

static void TestNoUnits() {
	std::cout << "a table the final catalog lists no base unit of" << std::endl;
	// Pass 1 gave sysallocunits up beside a new rowset (xml_window before ROOT_CHANGE's fields 6-8): the final catalog
	// has the table with no unit. Not covered for want of units: the scan refuses it.
	RecoveredBackup stage;
	stage.units = {300};
	CatalogTable t = Table(7, 300);
	t.units.clear();
	RecoveryCoverage coverage;
	const bool asked =
		AsksTheCopy([&](CopiedModel &copy) { coverage = JudgeRecovery(stage, nullptr, t, false, copy); });
	Check(!asked, "the copy's model is not built");
	Check(coverage.unrecoverable == "restore mode's final catalog lists no allocation unit of it",
		  "unrecoverable: " + coverage.unrecoverable);
	Check(RecoveryStatusIsSet(stage, t), "its status is set whatever its own recovery finds");
	// A nonclustered index's unit is no base unit.
	CatalogTable only_nonclustered = Table(7, 300);
	only_nonclustered.units.erase(only_nonclustered.units.begin());
	coverage = CoverageOf(stage, nullptr, only_nonclustered);
	Check(!coverage.unrecoverable.empty(), "a nonclustered index's unit alone: unrecoverable too");
}

static void TestLogVersion() {
	std::cout << "a log version: its copy is its base's" << std::endl;
	RecoveredBackup stage;
	const CatalogTable t = Table(7, 300);
	RecoveryCoverage coverage;
	const bool asked = AsksTheCopy([&](CopiedModel &copy) { coverage = JudgeRecovery(stage, nullptr, t, true, copy); });
	Check(!asked, "the base's model is not built");
	Check(Has(coverage.unrecoverable, "restore mode does not recover an internal table") &&
			  Has(coverage.unrecoverable, "in a log version its pages as copied are its base's, of another time"),
		  "not covered: unrecoverable: " + coverage.unrecoverable);
	Check(coverage.not_recovered.empty(), "and not not_recovered");

	RecoveredBackup covers;
	covers.units = {300};
	CopiedModel unknown;
	coverage = JudgeRecovery(covers, nullptr, t, true, unknown);
	Check(coverage.Covered(), "a covered table of a log version: recovered");
}

static void TestCopiedModelOnce() {
	std::cout << "CopiedModel: a build that failed fails again, not built again" << std::endl;
	CopiedModel unknown;
	std::string first, second;
	try {
		unknown.Get();
	} catch (FormatError &e) {
		first = e.what();
	}
	try {
		unknown.Get();
	} catch (FormatError &e) {
		second = e.what();
	}
	Check(!first.empty() && first == second, "the same error twice: " + first);
	CopiedModel given(CopyOf({Table(7, 300)}));
	Check(given.Get()->tables.size() == 1, "a model given is the model");
}

static void TestSearchedFirst() {
	std::cout << "CopiedModel: the statement's model searched first, the whole one built only past it" << std::endl;
	// An unfiltered listing's model holds every table (review of #840): a table not in it is no table of the copy, and
	// the whole model is not built again to say so. No copy is known here, so a build would fail.
	CopiedModel every;
	every.Set(nullptr, nullptr, CopyOf({Table(5, 50)}), true);
	bool built = false;
	const CatalogTable *found = nullptr, *missing = nullptr;
	try {
		found = every.Find(5);
		missing = every.Find(7);
	} catch (FormatError &) {
		built = true;
	}
	Check(!built, "a model of every table: the whole model is not built");
	Check(found && found->object_id == 5 && !missing, "found in it, or none of the copy's");
	RecoveryCoverage coverage;
	coverage.not_recovered = "restore mode does not recover an internal table";
	JudgeAsCopied(coverage, every.Find(7), Table(7, 300));
	Check(Has(coverage.unrecoverable, "it was made in the backup's log tail"),
		  "made in the tail: " + coverage.unrecoverable);

	// A filtered listing's model holds some tables: a table not in it is looked for in the whole model.
	CopiedModel some;
	some.Set(nullptr, nullptr, CopyOf({Table(5, 50)}), false);
	Check(some.Find(5) != nullptr, "found in the model searched first, nothing built");
	built = false;
	try {
		some.Find(7);
	} catch (FormatError &) {
		built = true;
	}
	Check(built, "not in a filtered model: the whole model is asked for");
	// With no model searched first, every_table means nothing.
	CopiedModel none;
	none.Set(nullptr, nullptr, nullptr, true);
	built = false;
	try {
		none.Find(5);
	} catch (FormatError &) {
		built = true;
	}
	Check(built, "no model searched first: the whole model is asked for");
}

static void TestEveryTableScope() {
	std::cout << "CatalogScope::EveryTable" << std::endl;
	CatalogScope scope;
	Check(scope.EveryTable(), "no scope: every table");
	scope.no_views = true;
	Check(scope.EveryTable(), "views left out: still every table (mssql_backup_tables' scope)");
	CatalogScope by_schema = scope;
	by_schema.by_schema = true;
	by_schema.schemas = {"dbo"};
	Check(!by_schema.EveryTable(), "by schema: not every table");
	CatalogScope by_table = scope;
	by_table.by_table = true;
	by_table.tables = {"t"};
	Check(!by_table.EveryTable(), "by table: not every table");
	CatalogScope no_tables;
	no_tables.no_tables = true;
	Check(!no_tables.EveryTable(), "no tables (mssql_backup_views'): not every table");
	CatalogScope filtered;
	filtered.objects = std::make_shared<const std::function<bool(const std::string &, const std::string &)>>(
		[](const std::string &, const std::string &) { return true; });
	Check(!filtered.EveryTable(), "an ATTACH's filters: not every table");

	// An attached backup's model is its ATTACH's, cut by its filters whatever the statement's scope: the listings
	// claim every table only when it has none.
	OpenedCatalog files;
	Check(!files.FilteredByAttach(), "files, or an ATTACH with no filters: not filtered");
	OpenedCatalog attached;
	attached.wants_schema = [](const std::string &schema) { return schema == "dbo"; };
	Check(attached.FilteredByAttach(), "an ATTACH's schema filter: filtered");
	OpenedCatalog by_name;
	by_name.objects = filtered.objects;
	Check(by_name.FilteredByAttach(), "an ATTACH's table filter: filtered");
}

static void TestDoubt() {
	std::cout << "accelerated database recovery: aborted transactions not all known" << std::endl;
	Check(StatusUnderDoubt("recovered", "why") == "unknown" && StatusUnderDoubt("recovered", "") == "recovered",
		  "a recovered table: unknown under a doubt alone");
	Check(StatusUnderDoubt("unrecoverable", "why") == "unrecoverable" &&
			  StatusUnderDoubt("not_recovered", "why") == "not_recovered" && StatusUnderDoubt("", "why").empty(),
		  "unrecoverable and not_recovered stand, as does a table recovery gives no status");
	OpenedCatalog catalog;
	auto refusal = [&catalog](FuzzyMode mode) {
		try {
			RequireResolved(catalog, "dbo.t", mode, "mssql_backup_scan", true);
		} catch (std::exception &e) {
			return std::string(e.what());
		}
		return std::string();
	};
	Check(refusal(FuzzyMode::Error).empty(), "no doubt: fuzzy := 'error' reads the recovered state");
	catalog.recovered_unresolved = "the version store is not recovered: page 1:9";
	const std::string error = refusal(FuzzyMode::Error);
	Check(Has(error,
			  "mssql_backup_scan: dbo.t: rows of aborted transactions (accelerated database recovery) may be "
			  "read (fuzzy := 'error'): the version store is not recovered: page 1:9"),
		  "a doubt: refused under 'error', saying why: " + error);
	Check(refusal(FuzzyMode::Warn).empty() && refusal(FuzzyMode::Ignore).empty(), "read under 'warn' and 'ignore'");
}

int main() {
	TestDoubt();
	TestCovered();
	TestUnrecoverableFirst();
	TestInternalTable();
	TestGuardedChanged();
	TestNoUnits();
	TestLogVersion();
	TestCopiedModelOnce();
	TestSearchedFirst();
	TestEveryTableScope();
	std::cout << (failures ? "FAILED: " : "PASSED") << (failures ? std::to_string(failures) : std::string())
			  << std::endl;
	return failures ? 1 : 0;
}
