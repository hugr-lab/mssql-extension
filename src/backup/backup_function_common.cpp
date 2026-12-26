#include "backup/backup_function_common.hpp"

#include "backup/backup_bytes.hpp"
#include "backup/backup_collation.hpp"
#include "backup/backup_files.hpp"
#include "backup/backup_key_secret.hpp"
#include "backup/columnstore/cs_catalog.hpp"
#include "backup/columnstore/cs_rowgroup.hpp"
#include "catalog/mssql_column_info.hpp"
#include "codec/code_page/code_page.hpp"
#include "codec/day_ticks.hpp"
#include "connection/mssql_settings.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "tds/encoding/datetime_encoding.hpp"
#include "utf8proc_wrapper.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <unordered_set>

namespace duckdb {
namespace mssql {
namespace backup {

vector<std::string> PathsOf(const Value &value, const char *function) {
	vector<std::string> paths;
	if (value.IsNull()) {
		throw InvalidInputException("%s: the path is NULL", function);
	}
	if (value.type().id() == LogicalTypeId::LIST) {
		for (const auto &child : ListValue::GetChildren(value)) {
			if (child.IsNull()) {
				throw InvalidInputException("%s: a NULL in the list of paths", function);
			}
			paths.push_back(child.ToString());
		}
		if (paths.empty()) {
			throw InvalidInputException("%s: an empty list of paths", function);
		}
	} else {
		paths.push_back(value.ToString());
	}
	return paths;
}

vector<std::string> DiffPathsOf(const named_argument_map_t &named, const char *function) {
	for (const auto &kv : named) {
		if (kv.first == "diff" && !kv.second.IsNull()) {
			const auto id = kv.second.type().id();
			if (id != LogicalTypeId::VARCHAR &&
				!(id == LogicalTypeId::LIST &&
				  ListType::GetChildType(kv.second.type()).id() == LogicalTypeId::VARCHAR)) {
				throw InvalidInputException("%s: diff := takes a path or a list of paths, not a %s", function,
											kv.second.type().ToString());
			}
			return PathsOf(kv.second, function);
		}
	}
	return vector<std::string>();
}

void AddDiffParameter(TableFunction &function) {
	// VARCHAR or LIST(VARCHAR), as the path: one file, a glob, or a differential's stripes.
	function.GetSignature().AddKeywordOnly("diff", LogicalType::ANY, Value());
	// Spec 101 D3: which backup set of the differential's files.
	function.GetSignature().AddKeywordOnly("diff_position", LogicalType::INTEGER, Value(LogicalType::INTEGER));
}

FuzzyMode FuzzyModeOf(ClientContext &context, const std::string &given, const char *function) {
	std::string text = given;
	if (text.empty()) {
		text = MSSQLSettingString(context, "mssql_backup_fuzzy");
	}
	FuzzyMode mode = FuzzyMode::Warn;
	if (!text.empty() && !ParseFuzzyMode(text, mode)) {
		throw InvalidInputException("%s: fuzzy '%s' is not 'warn', 'error' or 'ignore'", function, text);
	}
	return mode;
}

void AddKeptKeysParameter(TableFunction &function) {
	const auto type = LogicalType::MAP(LogicalType::INTEGER, LogicalType::LIST(LogicalType::INTEGER));
	function.GetSignature().AddKeywordOnly("keys", type, Value(type));
}

bool KeptKeysOf(const named_argument_map_t &named, const char *function, KeptKeys &keys) {
	auto it = named.find("keys");
	if (it == named.end() || it->second.IsNull()) {
		return false;
	}
	for (const auto &entry : MapValue::GetChildren(it->second)) {
		const auto &pair = StructValue::GetChildren(entry);
		if (pair[0].IsNull() || pair[1].IsNull()) {
			continue;  // a NULL map key cannot be built; a NULL key list is no entry
		}
		std::vector<int32_t> ids;  // in key order, as given; a column named twice once
		for (const auto &id : ListValue::GetChildren(pair[1])) {
			if (id.IsNull() || id.GetValue<int32_t>() < 1) {
				throw InvalidInputException(
					"%s: keys := gives object %d a column id %s: a key is its columns' ids, from 1", function,
					pair[0].GetValue<int32_t>(), id.ToString());
			}
			if (std::find(ids.begin(), ids.end(), id.GetValue<int32_t>()) == ids.end()) {
				ids.push_back(id.GetValue<int32_t>());
			}
		}
		keys[pair[0].GetValue<int32_t>()] = std::move(ids);
	}
	return true;
}

void AddRecoveryParameter(TableFunction &function) {
	function.GetSignature().AddKeywordOnly("recovery", LogicalType::BOOLEAN, Value(LogicalType::BOOLEAN));
}

bool RecoveryParameterOf(ClientContext &context, const named_argument_map_t &named,
						 const std::vector<std::string> &paths) {
	auto it = named.find("recovery");
	if (it != named.end() && !it->second.IsNull()) {
		return it->second.GetValue<bool>();
	}
	return paths.size() == 1 && AttachedRecovery(context, paths.front());
}

void RequireRecoveryOfLogVersion(const OpenedCatalog &catalog, bool recovery, const std::string &function) {
	if (!recovery && catalog.opened.backup->IsLogVersion()) {
		throw InvalidInputException(
			"%s: the version read is the state at the end of a log backup, read under recovery "
			"only (recovery := false reads its base's pages, another time's)",
			function);
	}
}

std::shared_ptr<const RecoveredBackup> RecoverCatalog(ClientContext &context, OpenedCatalog &catalog,
													  const std::string &what) {
	BindFiles bound(catalog.Binding());
	// Spec 101 part 5: a kept state is the log's decrypted, served only to a statement whose session holds its keys, as
	// a build asks them (087 D4; the final review of #829).
	catalog.opened.backup->RequirePathLogKeys(context);
	// Built once per opened backup: the copy's whole model only for the build.
	auto stage = catalog.opened.backup->RecoveredIfBuilt();
	if (!stage) {
		stage = StatementRecovered(context, catalog.opened, *WholeModel(catalog, what));
	}
	catalog.recovered_unresolved = stage->store->Unresolved();
	if (catalog.pages->store->Unresolved().empty()) {  // else the open said so
		SayUnresolvedRows(context, catalog, catalog.recovered_unresolved);
	}
	catalog.tables = stage->tables.get();
	if (catalog.attached_final) {
		catalog.model = catalog.attached_final;	 // its ATTACH's, filtered as its entries are
	} else if (catalog.objects || catalog.wants_schema) {
		// An attached backup's filters kept over the final catalog (an ATTACH without recovery, a call with it).
		auto model = std::make_shared<CatalogModel>(*stage->model);
		FilterModel(*model, catalog.objects, catalog.wants_schema);
		catalog.model = std::move(model);
	} else {
		catalog.model = stage->model;
	}
	return stage;
}

RecoveryCoverage CoverageOf(const RecoveredBackup &stage, const RecoveredTable *own, const CatalogTable &t) {
	RecoveryCoverage coverage;
	if (t.memory_optimized) {
		// Spec 101 part 2: its rows are read as RESTORE gives them, the tail's LOP_HK records applied, with recovery
		// or without; no unit's.
		return coverage;
	}
	const std::vector<uint64_t> units = BaseUnitsOf(t);
	if (units.empty()) {
		// Every table has a base unit; the final catalog lists none of its when pass 1 gave a catalog table up (D10:
		// sysallocunits read as copied beside a new rowset). Never covered for want of units (issue #813: the listing
		// said recovered, the scan refused the table).
		coverage.unrecoverable = "restore mode's final catalog lists no allocation unit of it";
		return coverage;
	}
	bool covered = true;
	for (uint64_t unit : units) {
		auto u = stage.unrecoverable.find(unit);
		const bool mine = own && own->unrecoverable.count(unit);
		if (u != stage.unrecoverable.end() || mine) {
			const std::string &why = mine ? own->unrecoverable.at(unit) : u->second;
			coverage.unrecoverable = coverage.unrecoverable.empty() ? why : coverage.unrecoverable;
			covered = false;
			continue;
		}
		if (!KeepsFromRecovery(stage, unit)) {
			continue;  // planned, or guarded with no record in the tail: exact as copied (spec 090 PR 4)
		}
		auto g = stage.guarded.find(unit);
		if (g != stage.guarded.end()) {
			coverage.not_recovered = coverage.not_recovered.empty() ? g->second : coverage.not_recovered;
		}
		covered = false;
	}
	if (!covered && coverage.unrecoverable.empty() && coverage.not_recovered.empty()) {
		coverage.not_recovered = "restore mode does not recover an internal table";
	}
	return coverage;
}

const CatalogTable *FindByObject(const CatalogModel &model, int32_t id) {
	for (const auto &t : model.tables) {
		if (t.object_id == id) {
			return &t;
		}
	}
	for (const auto &t : model.indexed_views) {
		if (t.object_id == id) {
			return &t;
		}
	}
	return nullptr;
}

void JudgeAsCopied(RecoveryCoverage &coverage, const CatalogTable *copied, const CatalogTable &final_table) {
	if (coverage.Covered() || !coverage.unrecoverable.empty()) {
		return;
	}
	if (!copied) {
		coverage.unrecoverable = "it was made in the backup's log tail, and recovery does not recover it (" +
								 coverage.not_recovered + "): the backup's copy holds none of it";
	} else if (!SameDescription(*copied, final_table)) {
		coverage.unrecoverable = coverage.not_recovered + "; the backup's log tail changed its schema";
	} else {
		return;
	}
	coverage.not_recovered.clear();
}

// Whether `a` and `b` describe a table alike for its scan: the same base units and columns (id, name, type, length,
// precision, scale, collation, computed, sparse). The copy's and the final catalog's description of a table the tail
// changed no catalog row of are.
bool SameDescription(const CatalogTable &a, const CatalogTable &b) {
	// The units as sets: their order is the catalog rows' as read, which a split of sysallocunits in the tail changes.
	std::vector<uint64_t> units_a = BaseUnitsOf(a), units_b = BaseUnitsOf(b);
	std::sort(units_a.begin(), units_a.end());
	std::sort(units_b.begin(), units_b.end());
	if (units_a != units_b || a.columns.size() != b.columns.size()) {
		return false;
	}
	for (size_t i = 0; i < a.columns.size(); i++) {
		const CatalogColumn &x = a.columns[i], &y = b.columns[i];
		if (x.column_id != y.column_id || x.name != y.name || x.system_type_id != y.system_type_id ||
			x.user_type_id != y.user_type_id || x.max_length != y.max_length || x.precision != y.precision ||
			x.scale != y.scale || x.collation_id != y.collation_id || x.is_computed != y.is_computed ||
			x.is_persisted != y.is_persisted || x.is_sparse != y.is_sparse || x.is_encrypted != y.is_encrypted ||
			(x.is_encrypted && SqlTypeText(x) != SqlTypeText(y))) {
			return false;
		}
	}
	return true;
}

std::shared_ptr<const CatalogModel> CopiedModel::Get() {
	std::lock_guard<std::mutex> guard(lock_);
	if (!built_) {
		try {
			if (!store_ || !tables_) {
				throw FormatError("the backup's copy of the catalog is not known here");
			}
			model_ = std::make_shared<CatalogModel>(BuildCatalogModel(
				*store_, *tables_, [](const SqlVariant &v, const std::string &what) { (void)SqlVariantValue(v, what); },
				CatalogScope()));
		} catch (FileChangedError &) {
			throw;
		} catch (FormatError &e) {
			error_ = e.what();
		}
		built_ = true;
	}
	if (!model_) {
		throw FormatError(error_);
	}
	return model_;
}

const CatalogTable *CopiedModel::Find(int32_t id) {
	if (searched_first_) {
		const CatalogTable *found = FindByObject(*searched_first_, id);
		if (found || every_table_) {
			// Not found in a model of every table: the copy has no table of that id (an indexed view of it, which
			// the listing's model may leave out, dropped in the tail and the id taken again: a table made there).
			return found;
		}
	}
	return FindByObject(*Get(), id);
}

RecoveryCoverage JudgeRecovery(const RecoveredBackup &stage, const RecoveredTable *own, const CatalogTable &t,
							   bool log_version, CopiedModel &copy) {
	RecoveryCoverage coverage = CoverageOf(stage, own, t);
	if (coverage.Covered() || !coverage.unrecoverable.empty()) {
		return coverage;
	}
	if (log_version) {
		// Spec 090 C2a: the scan refuses it by name, never reading its base's pages as this version's.
		static const char *const BASE_PAGES = "; in a log version its pages as copied are its base's, of another time";
		coverage.unrecoverable = coverage.not_recovered + BASE_PAGES;
		coverage.not_recovered.clear();
		return coverage;
	}
	JudgeAsCopied(coverage, copy.Find(t.object_id), t);
	return coverage;
}

std::string RecoveryStatus(ClientContext &context, const OpenedForStatement &opened,
						   const std::shared_ptr<const RecoveredBackup> &stage, const CatalogTable &t,
						   CopiedModel &copy) {
	// Honest: recovered (owner 2026-12-06); its verdict alone when the entry keeps it, no pages (step 1.5b).
	const auto table = StatementRecoveredTable(context, opened, stage, t, false);
	const RecoveryCoverage coverage = JudgeRecovery(*stage, table.get(), t, opened.backup->IsLogVersion(), copy);
	if (!coverage.unrecoverable.empty()) {
		return "unrecoverable";
	}
	return coverage.Covered() ? "recovered" : std::string();
}

namespace {

//! A page of a table's rows as the scan reads it, for `what`: a recovered page the log last laid out for no rows (a
//! split root's interior page) is none of its data. `store` and `what` are to outlive it.
columnstore::DeleteBitmap::PageReader CountedPages(const PageStore &store, const std::string &what) {
	return [&store, &what](const SysAllocUnit &unit, const PagePointer &at, Page &out) {
		const auto rowless = [&] {
			return store.Recovered() &&
				   store.Recovered()->Meta().rowless.count(RecoveredPages::Key(at.file, at.page)) != 0;
		};
		try {
			return ReadUnitDataPage(store, unit, at, what, out);
		} catch (ZeroCopyError &) {	 // its copy zeros: taken into use after it was copied
			if (!rowless()) {
				throw;
			}
		} catch (PendingPageError &e) {
			if (dynamic_cast<UnreadablePageError *>(&e) || !rowless()) {
				throw;
			}
		}
		return false;
	};
}

//! The tuples of `p`'s delete bitmap in the rowgroups `live` (their rows by id).
int64_t DeletedOf(const PageStore &store, const BootstrapTables &tables, const CatalogTable &t,
				  const CatalogPartition &p, const std::unordered_map<int32_t, int64_t> &live, const std::string &name,
				  const columnstore::DeleteBitmap::PageReader &read) {
	int64_t deleted = 0;
	columnstore::DeleteBitmap::ForEach(
		store, tables, t.object_id, p.delete_bitmap, name, read, [&](int32_t rowgroup, uint32_t tuple) {
			const auto rows = live.find(rowgroup);
			// A tuple past the rowgroup's rows deletes nothing, as in the scan
			// (RowgroupReader).
			deleted += rows != live.end() && static_cast<int64_t>(tuple) < rows->second ? 1 : 0;
		});
	return deleted;
}

//! The rows of clustered columnstore `t` as the scan reads them, no value of one read.
int64_t ColumnstoreRows(const PageStore &store, const BootstrapTables &tables, const CatalogTable &t) {
	const std::string name = t.schema_name + "." + t.name;
	const std::string what = name + "'s delete bitmap", delta_name = name + "'s delta store";
	const auto read = CountedPages(store, what);
	int64_t rows = 0;
	for (const auto &p : t.partitions) {
		std::unordered_map<int32_t, int64_t> live;	// the compressed rowgroups' rows
		for (const auto &g : p.rowgroups) {
			const auto state = static_cast<columnstore::RowgroupState>(g.state);
			if (state == columnstore::RowgroupState::Compressed) {
				if (g.rows < 0) {
					throw FormatError("backup: " + name + " rowgroup " + std::to_string(g.id) + " has " +
									  std::to_string(g.rows) + " rows");
				}
				live[g.id] = g.rows;
				rows += g.rows;
				continue;
			}
			if (g.delta_store == 0 ||
				(state != columnstore::RowgroupState::Open && state != columnstore::RowgroupState::Closed)) {
				continue;
			}
			if (g.layout >= t.layouts.size()) {
				throw FormatError("backup: " + delta_name + " has no layout the catalog could check");
			}
			// Its rows are told by its records alone: the layout with no column.
			RowsetLayout records;
			records.table = delta_name;
			records.compression = t.layouts[g.layout].compression;
			ForEachRowsetRow(store, tables.InRowUnit(g.delta_store, delta_name), records,
							 [&rows](const SystemRow &) { rows++; });
		}
		rows -= DeletedOf(store, tables, t, p, live, name, read);
	}
	return rows;
}

//! The pages of a table whose PFS byte says they may hold row versions that MayHoldUndone reads for its answer: past
//! them the byte is the answer (a load that committed marks every page it wrote, a table's worth of them).
constexpr size_t MARKED_PAGES_READ = 64;

//! Whether a page of `u` may hold a row of a transaction `store` names aborted: of the pages recovery rebuilt and those
//! whose copy's PFS byte says they may, the records are asked; past MARKED_PAGES_READ of the latter (`marked`, the
//! table's so far), true.
bool MayHoldUndone(ClientContext &context, const PageStore &store, const CatalogUnit &u, const std::string &what,
				   size_t &marked) {
	const RecoveredPages *recovered = store.Recovered();
	const TaggedForm form = u.compression == 0 ? TaggedForm::FixedVar : TaggedForm::Compressed;
	PageVersions versions;
	Page page;
	const auto holds = [&](uint16_t file, uint32_t number) {
		if (!recovered || !recovered->Holds(RecoveredPages::Key(file, number))) {
			if (!store.CopyHoldsVersions(file, number)) {
				return false;
			}
			if (++marked > MARKED_PAGES_READ) {
				return true;
			}
		}
		// Not in use, another unit's by now, or of no rows: none of the table's.
		if (store.Fetch(file, number, page) != PageState::Present || page.header.AllocationUnit() != u.unit.auid ||
			page.header.type != static_cast<uint8_t>(PageType::Data) || page.header.level != 0) {
			return false;
		}
		VersionResolver *resolver = versions.Of(page);
		return resolver && resolver->PageHolds(page.bytes.data(), form, what.c_str());
	};
	// Its extents one by one, no list of its pages made (UnitPages: 8 bytes a page).
	const AuPages chain = ReadUnitChain(store, u.unit);
	for (const PagePointer &p : chain.single_pages) {
		if (holds(p.file, p.page)) {
			return true;
		}
	}
	for (const auto &run : chain.extents) {
		for (uint64_t e = run.first; e < static_cast<uint64_t>(run.first) + run.count; e++) {
			if (context.IsInterrupted()) {
				throw InterruptException();
			}
			for (uint32_t k = 0; k < PAGES_PER_EXTENT; k++) {
				if (holds(run.file, static_cast<uint32_t>(e * PAGES_PER_EXTENT + k))) {
					return true;
				}
			}
		}
	}
	const std::vector<PagePointer> *formatted = recovered ? recovered->Formatted(u.unit.auid) : nullptr;
	return formatted && std::any_of(formatted->begin(), formatted->end(),
									[&](const PagePointer &p) { return holds(p.file, p.page); });
}

}  // namespace

bool LiveDeletedRows(const PageStore &store, const BootstrapTables &tables, const CatalogTable &t, int64_t &deleted) {
	const std::string name = t.schema_name + "." + t.name;
	const std::string what = name + "'s delete bitmap";
	const auto read = CountedPages(store, what);
	deleted = 0;
	try {
		for (const auto &p : t.partitions) {
			bool replaced = false;
			std::unordered_map<int32_t, int64_t> live;	// the compressed rowgroups' rows
			for (const auto &g : p.rowgroups) {
				replaced = replaced || g.Replaced();
				if (static_cast<columnstore::RowgroupState>(g.state) == columnstore::RowgroupState::Compressed) {
					live[g.id] = g.rows;
				}
			}
			if (replaced) {
				deleted += DeletedOf(store, tables, t, p, live, name, read);
			}
		}
	} catch (FileChangedError &) {
		throw;
	} catch (FormatError &) {
		return false;
	}
	return true;
}

VersionedCount CountVersioned(ClientContext &context, const OpenedForStatement &opened,
							  const std::shared_ptr<const RecoveredBackup> &stage, const PageStore &store,
							  const BootstrapTables &tables, const CatalogTable &t, int64_t &rows) {
	// What the scan reads the table from: its own recovered pages, or the backup's copy of them.
	const PageStore *from = &store;
	const BootstrapTables *catalog = &tables;
	std::shared_ptr<const RecoveredTable> table;
	if (stage) {
		if (!stage->store || !stage->tables || !stage->store->Undone()) {
			return VersionedCount::Catalog;
		}
		from = stage->store.get();
		catalog = stage->tables.get();
		table = StatementRecoveredTable(context, opened, stage, t);
		if (table && table->store && CoverageOf(*stage, table.get(), t).Covered()) {
			from = table->store.get();
		} else if (opened.backup->IsLogVersion()) {
			// A catalog table's pages are the stage's (pass 1); of any other the version has no state to judge it by,
			// and the scan none to read.
			const auto units = BaseUnitsOf(t);
			if (units.empty() || !std::all_of(units.begin(), units.end(), [&](uint64_t unit) {
					return stage->units.count(unit) && !stage->unrecoverable.count(unit);
				})) {
				return VersionedCount::Catalog;
			}
		}
	}
	if (!from->Undone()) {
		return VersionedCount::Catalog;
	}
	try {
		if (t.shape == TableShape::Columnstore) {
			rows = ColumnstoreRows(*from, *catalog, t);
			return rows < 0 ? VersionedCount::Unknown : VersionedCount::Counted;
		}
		const std::string what = t.schema_name + "." + t.name;
		size_t marked = 0;
		for (const auto &u : t.units) {
			if (u.unit.type == 1 && u.index_id <= 1 && MayHoldUndone(context, *from, u, what, marked)) {
				return VersionedCount::Unknown;
			}
		}
	} catch (FileChangedError &) {
		throw;
	} catch (FormatError &) {
		return VersionedCount::Unknown;
	}
	return VersionedCount::Catalog;
}

bool RecoveredRowCount(ClientContext &context, const OpenedForStatement &opened,
					   const std::shared_ptr<const RecoveredBackup> &stage, const CatalogTable &t, int64_t &rows,
					   bool &exact) {
	// A sum below 0 is one of counts of different times, the changes below among them (ColumnstoreRowCount).
	if ((!t.row_count_known && t.row_count >= 0) || !stage->rows || !stage->row_counts) {
		return false;
	}
	const auto table = StatementRecoveredTable(context, opened, stage, t, false);
	if (!table || !CoverageOf(*stage, table.get(), t).Covered()) {
		return false;
	}
	// A clustered columnstore's rows that change one by one are its OPEN / CLOSED delta stores' and, each one a row
	// less, its delete bitmaps' (ColumnstoreRowCount); a compressed rowgroup's count is in the catalog's row of it.
	const bool columnstore = t.shape == TableShape::Columnstore;
	std::unordered_map<uint64_t, int> signs;
	std::unordered_set<uint64_t> replaced;	// the bitmaps of partitions with replaced rowgroups
	for (const auto &p : t.partitions) {
		if (!columnstore) {
			break;
		}
		if (p.delete_bitmap != 0) {
			signs[p.delete_bitmap] = -1;
		}
		for (const auto &g : p.rowgroups) {
			if (g.Replaced() && p.delete_bitmap != 0) {
				replaced.insert(p.delete_bitmap);
			}
			const auto state = static_cast<columnstore::RowgroupState>(g.state);
			if (g.delta_store != 0 &&
				(state == columnstore::RowgroupState::Open || state == columnstore::RowgroupState::Closed)) {
				signs[g.delta_store] = 1;
			}
		}
	}
	exact = t.row_count_exact;
	int64_t sum = t.row_count;
	for (const auto &u : t.units) {
		if (u.unit.type != 1 || (!columnstore && u.index_id > 1)) {
			continue;  // a nonclustered index's, a LOB or row-overflow unit: no rows of their own
		}
		int sign = 1;
		if (columnstore) {
			auto counted = signs.find(u.unit.owner_id);
			if (counted == signs.end()) {
				continue;  // the index's own rowset, a tombstone's delta store, a nonclustered index
			}
			sign = counted->second;
		}
		auto d = table->row_delta.find(u.unit.auid);
		auto logged = stage->rows_logged.find(u.unit.owner_id);
		const int64_t row_delta = d == table->row_delta.end() ? 0 : d->second;
		const int64_t rows_logged = logged == stage->rows_logged.end() ? 0 : logged->second;
		if ((row_delta != 0 || rows_logged != 0) && replaced.count(u.unit.owner_id)) {
			exact = false;	// tuples of the replaced rowgroups, or of live ones: only the bitmap's records say
			continue;
		}
		sum += sign * (row_delta + rows_logged);
	}
	int64_t deleted = 0;
	if (!exact && stage->tables) {
		const auto pages = StatementRecoveredTable(context, opened, stage, t);
		if (pages && pages->store && LiveDeletedRows(*pages->store, *stage->tables, t, deleted)) {
			sum -= deleted;
			exact = true;
		}
	}
	rows = sum;
	exact = exact && sum >= 0;	// below 0: counts that do not agree, none is listed
	return true;
}

bool LiveDeletedRowsUnderRecovery(ClientContext &context, const OpenedForStatement &opened,
								  const std::shared_ptr<const RecoveredBackup> &stage, const CatalogTable &t,
								  int64_t &deleted) {
	if (!stage->store || !stage->tables) {
		return false;
	}
	const auto table = StatementRecoveredTable(context, opened, stage, t);
	if (table && table->store && CoverageOf(*stage, table.get(), t).Covered()) {
		return LiveDeletedRows(*table->store, *stage->tables, t, deleted);
	}
	return !opened.backup->IsLogVersion() && LiveDeletedRows(*stage->store, *stage->tables, t, deleted);
}

bool RecoveryStatusIsSet(const RecoveredBackup &s, const CatalogTable &t) {
	bool covered = true;
	for (uint64_t unit : BaseUnitsOf(t)) {
		if (s.unrecoverable.count(unit)) {
			return true;
		}
		covered = covered && !KeepsFromRecovery(s, unit);
	}
	return covered;
}

void AddFuzzyParameter(TableFunction &function) {
	function.GetSignature().AddKeywordOnly("fuzzy", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
}

std::string FuzzyParameterOf(const named_argument_map_t &named, const char *function) {
	auto it = named.find("fuzzy");
	if (it == named.end() || it->second.IsNull()) {
		return std::string();
	}
	FuzzyMode mode;
	const std::string text = it->second.ToString();
	if (!ParseFuzzyMode(text, mode)) {
		throw InvalidInputException("%s: fuzzy '%s' is not 'warn', 'error' or 'ignore'", function, text);
	}
	return text;
}

TableFuzziness CheckFuzzyUnits(ClientContext &context, const FuzzySummary &tail, const PageStore &pages,
							   const std::vector<uint64_t> &units, const std::string &name, FuzzyMode mode,
							   const char *function, const UnitRecords &records, FuzzinessMemo *memo,
							   const std::string &not_recovered) {
	if (mode == FuzzyMode::Ignore) {
		return TableFuzziness();
	}
	const uint64_t budget = OpenedBackup::ShowingPageBudget(context);
	ReservedBytes memory(BufferManager::GetBufferManager(context), name + "'s fuzzy status");
	const auto hold = OpenedBackup::ShowingHold(context, memory);
	TableFuzziness fuzzy;
	try {
		fuzzy = memo ? memo->Of(tail, units, pages, records, budget, hold)
					 : FuzzinessOf(tail, units, pages, records, budget, hold);
	} catch (FileChangedError &e) {
		// A file changed under the statement: no page of it answers after that, as everywhere in the reader (review
		// of #755) -- an error, worded with the function's name, whatever the mode.
		throw InvalidInputException("%s: %s: %s", function, name, e.what());
	} catch (FormatError &e) {
		// The status reads the tail again (its units' records through the map): what fails there is the tail's
		// failure, worded as CheckStatementFuzzy words it (review of #748: it left with no function's name and failed
		// a read under 'warn'). A file that changed under the statement is not: it is thrown above.
		if (mode == FuzzyMode::Error) {
			throw InvalidInputException(
				"%s: %s: the backup's log tail is not read, so whether the table is consistent is unknown "
				"(fuzzy := 'error'): %s",
				function, name, e.what());
		}
		DUCKDB_LOG_WARNING(context, "%s: %s: the backup's log tail is not read, its fuzzy status unknown: %s", function,
						   name, e.what());
		return TableFuzziness();
	}
	if (fuzzy.Consistent()) {
		return fuzzy;
	}
	const std::string what = StringUtil::Format(
		"%s is %s in this backup: %u transaction(s) open at its LastLSN changed it (their changes may show), "
		"%u finished transaction(s) changed pages after their copy (those changes are missing); its rows are "
		"each page's as the backup copied it%s",
		name, fuzzy.Status(), fuzzy.open_transactions, fuzzy.stale_transactions,
		not_recovered.empty() ? std::string() : " (not recovered: " + not_recovered + ")");
	if (mode == FuzzyMode::Error) {
		throw InvalidInputException(
			"%s: %s. Refused (fuzzy := 'error'); fuzzy := 'warn' reads it anyway, as SQL Server would before "
			"recovery%s",
			function, what, not_recovered.empty() ? "; recovery := true reads it as RESTORE gives it" : "");
	}
	DUCKDB_LOG_WARNING(context, "%s: %s (fuzzy := 'error' refuses it)", function, what);
	return fuzzy;
}

//! The status unknown, the tail not read for `why`: refused when the call asks for a consistent table, else said.
static void TailNotRead(ClientContext &context, const std::string &given, FuzzyMode mode, const char *function,
						const std::string &why) {
	if (mode == FuzzyMode::Error) {
		throw InvalidInputException(
			"%s: %s: the backup's log tail is not read, so whether the table is consistent is "
			"unknown (fuzzy := 'error'): %s",
			function, given, why);
	}
	DUCKDB_LOG_WARNING(context, "%s: %s: the backup's log tail is not read, its fuzzy status unknown: %s", function,
					   given, why);
}

std::string StatusUnderDoubt(const std::string &status, const std::string &unresolved) {
	return status == "recovered" && !unresolved.empty() ? "unknown" : status;
}

void RequireResolved(const OpenedCatalog &catalog, const std::string &given, FuzzyMode mode, const char *function,
					 bool recovered) {
	const std::string unresolved = recovered ? catalog.recovered_unresolved : catalog.pages->store->Unresolved();
	if (mode == FuzzyMode::Error && !unresolved.empty()) {
		throw InvalidInputException(
			"%s: %s: rows of aborted transactions (accelerated database recovery) may be read "
			"(fuzzy := 'error'): %s",
			function, given, unresolved);
	}
}

void CheckStatementFuzzy(ClientContext &context, const OpenedCatalog &catalog, const std::vector<uint64_t> &units,
						 const std::string &name, const std::string &given, FuzzyMode mode, const char *function,
						 const std::string &not_recovered) {
	if (mode == FuzzyMode::Ignore) {
		return;
	}
	// Accelerated database recovery: which rows are an aborted transaction's is not known, or a row of the catalog that
	// describes the table is read as one left it. Under 'warn' the statement's open said so (SayUnresolved).
	RequireResolved(catalog, given, mode, function, false);
	BindFiles bound(catalog.Binding());
	const FuzzySummary *tail = nullptr;
	try {
		tail = &StatementTail(context, catalog.opened);
	} catch (FileChangedError &e) {
		// A file changed under the statement is an error, never a status unknown (review of #755).
		throw InvalidInputException("%s: %s: %s", function, given, e.what());
	} catch (FormatError &e) {
		TailNotRead(context, given, mode, function, e.what());
	} catch (HeldKeyMovedError &) {
		throw;	// D13: the secret to drop or the backup to open again, as for its pages
	} catch (MissingBackupKey &e) {
		// Spec 101 part 5: a log whose VLFs name a DEK no secret holds -- a certificate rotated along it, its older
		// VLFs naming the one before (not measured) -- is a tail not read, as any other (the final review of #829: a
		// scan under 'warn' failed).
		TailNotRead(context, given, mode, function, ErrorData(e).RawMessage());
	}
	if (tail) {
		CheckFuzzyUnits(context, *tail, *catalog.pages->store, units, name, mode, function,
						catalog.opened.backup->UnitRecordsOf(context), &catalog.opened.backup->Fuzziness(),
						not_recovered);
	}
}

void ThrowPendingOrFormat(ClientContext &context, const OpenedForStatement &opened, const ZeroCopyError &e) {
	const FuzzySummary *tail = nullptr;
	std::string why;
	try {
		tail = &StatementTail(context, opened);
	} catch (FileChangedError &) {
		throw;	// the file changed: that is the error, not the page's (review of #755)
	} catch (FormatError &t) {
		why = std::string("; the backup's log tail is not read: ") + t.what();
	} catch (HeldKeyMovedError &) {
		throw;
	} catch (MissingBackupKey &t) {
		why = std::string("; the backup's log tail is not read: ") + ErrorData(t).RawMessage();
	}
	bool formatted = tail && FormattedInTail(*tail, e.page.file, e.page.page);
	size_t counted = tail ? tail->formatted.size() : 0;
	bool path_searched = false;
	if (tail && !formatted && opened.backup->IsLogVersion()) {
		// Spec 090 C4b: a log version's pages are laid out anywhere along its path -- its base's tail, each log backup
		// on it --, not in its own log alone (chain_shapes: lob's root laid out in csh_log1, its copy in csh_full1 a
		// zero unit, read in csh_log2's version).
		try {
			const RecoveryInput input = opened.backup->RecoveryInputOf(context);
			counted = 0;
			for (const FuzzySummary *s : input.summaries) {
				counted += s->formatted.size();
				formatted = formatted || FormattedInTail(*s, e.page.file, e.page.page);
			}
			path_searched = true;
		} catch (FileChangedError &) {
			throw;
		} catch (HeldKeyMovedError &) {
			throw;
		} catch (FormatError &) {
			// The path's logs do not read: the page's own error stands, with what the version's log says.
		} catch (MissingBackupKey &) {
			// A log on the path whose key no secret holds: likewise.
		}
	}
	if (!formatted) {
		throw FormatError(std::string(e.what()) +
						  (tail ? "; the backup's log tail formats no such page (" + std::to_string(counted) +
									  " pages formatted in it" + (path_searched ? " and its path" : "") + ")"
								: why));
	}
	throw PendingPageError(
		"backup: page " + e.page.ToString() +
			" became live while the backup ran: its content is in the backup's log tail only (a fuzzy "
			"backup), replayed only under recovery := true (no copy of its own -- a zero unit, a pad or none -- in a "
			"backup of one data pass, the page formatted in its tail)",
		e.store);
}

Value RecordDatetimeValue(const std::string &record_form) {
	if (record_form.size() != 8) {
		return Value(LogicalType::TIMESTAMP);
	}
	uint8_t wire[8];
	std::memcpy(wire, record_form.data() + 4, 4);
	std::memcpy(wire + 4, record_form.data(), 4);
	return Value::TIMESTAMP(tds::encoding::DateTimeEncoding::ConvertDatetime(wire));
}

Value RecordSmallDatetimeValue(const std::string &record_form) {
	if (record_form.size() != 4) {
		return Value(LogicalType::TIMESTAMP);
	}
	uint8_t wire[4];
	std::memcpy(wire, record_form.data() + 2, 2);
	std::memcpy(wire + 2, record_form.data(), 2);
	return Value::TIMESTAMP(tds::encoding::DateTimeEncoding::ConvertSmallDatetime(wire));
}

Value GuidValue(const std::string &bytes, const std::string &what) {
	if (bytes.size() != 16) {
		throw FormatError("backup: " + what + " holds " + std::to_string(bytes.size()) +
						  " bytes, not a uniqueidentifier's 16");
	}
	const uint8_t *b = reinterpret_cast<const uint8_t *>(bytes.data());
	char text[37];
	snprintf(text, sizeof(text), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[3], b[2],
			 b[1], b[0], b[5], b[4], b[7], b[6], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
	return Value(text).DefaultCastAs(LogicalType::UUID);
}

namespace {

constexpr int64_t DAYS_0001_TO_EPOCH = 719162;
constexpr int64_t SECONDS_PER_DAY = 86400;
constexpr int64_t DAYS_0001_TO_9999_12_31 = 3652058;  // date's last day, counted from 0001-01-01

//! The bytes a time of `scale` takes (3, 4 or 5), as in TDS.
size_t TimeBytes(uint8_t scale) {
	return scale <= 2 ? 3 : scale <= 4 ? 4 : 5;
}

uint64_t LittleEndian(const uint8_t *data, size_t n) {
	uint64_t v = 0;
	for (size_t i = 0; i < n; i++) {
		v |= static_cast<uint64_t>(data[i]) << (8 * i);
	}
	return v;
}

int64_t Pow10(uint8_t n) {
	int64_t p = 1;
	for (uint8_t i = 0; i < n; i++) {
		p *= 10;
	}
	return p;
}

// The days of a date / datetime2 / datetimeoffset (3 bytes since 0001-01-01), within the type's
// range (0001-01-01 .. 9999-12-31), as days since 1970-01-01.
int64_t Days(const uint8_t *b, const std::string &what) {
	const int64_t days = static_cast<int64_t>(LittleEndian(b, 3));
	if (days > DAYS_0001_TO_9999_12_31) {
		throw FormatError("backup: " + what + " is a date past 9999-12-31 (day " + std::to_string(days) + ")");
	}
	return days - DAYS_0001_TO_EPOCH;
}

// The units of 10^-scale s since midnight of a time part (`n` bytes), within one day; at scale 7 a
// value with a 100 ns digit is refused, not cut to the microsecond the DuckDB types hold (a partition
// boundary cut so would put the rows between the two in the wrong partition; review of #551).
int64_t TimeUnits(const uint8_t *b, size_t n, uint8_t scale, const std::string &what) {
	const int64_t units = static_cast<int64_t>(LittleEndian(b, n));
	if (units >= SECONDS_PER_DAY * Pow10(scale)) {
		throw FormatError("backup: " + what + " is a time past midnight (" + std::to_string(units) + " units of 10^-" +
						  std::to_string(scale) + " s)");
	}
	return units;
}

void Require(const SqlVariant &v, size_t size, const std::string &what) {
	if (v.value.size() != size) {
		throw FormatError("backup: " + what + " holds " + std::to_string(v.value.size()) + " bytes of xtype " +
						  std::to_string(v.xtype) + ", which takes " + std::to_string(size));
	}
}

const uint8_t *VariantBytes(const SqlVariant &v) {
	return reinterpret_cast<const uint8_t *>(v.value.data());
}

//! A sql_variant's value by type family (D6), one reader per family: `SqlVariantValue` was a single
//! switch of 178 lines over 24 xtypes. Every refusal below is the one that switch raised, word for
//! word -- the messages name the column and the tests quote them -- and each reader takes the same
//! arguments so the table beneath can hold them all. A reader is reached only through that table, so
//! one that reads two types tells them apart with a single test and has no refusal of its own.
Value VariantInteger(const SqlVariant &v, const std::string &what) {
	const ByteReader r(VariantBytes(v), v.value.size(), what.c_str());
	switch (v.xtype) {
	case 48:  // tinyint
		Require(v, 1, what);
		return Value::UTINYINT(r.U8(0));
	case 52:  // smallint
		Require(v, 2, what);
		return Value::SMALLINT(r.I16(0));
	case 56:  // int
		Require(v, 4, what);
		return Value::INTEGER(r.I32(0));
	case 127:  // bigint
		Require(v, 8, what);
		return Value::BIGINT(r.I64(0));
	default:  // bit (104)
		Require(v, 1, what);
		return Value::BOOLEAN(r.U8(0) != 0);
	}
}

Value VariantApproximate(const SqlVariant &v, const std::string &what) {
	const uint8_t *b = VariantBytes(v);
	if (v.xtype == 59) {  // real
		Require(v, 4, what);
		float f;
		std::memcpy(&f, b, 4);
		return Value::FLOAT(f);
	}
	Require(v, 8, what);  // float (62)
	double d;
	std::memcpy(&d, b, 8);
	return Value::DOUBLE(d);
}

Value VariantMoney(const SqlVariant &v, const std::string &what) {
	const ByteReader r(VariantBytes(v), v.value.size(), what.c_str());
	if (v.xtype == 60) {  // money: i64 of 1/10,000
		Require(v, 8, what);
		return Value::DECIMAL(r.I64(0), 19, 4);
	}
	Require(v, 4, what);  // smallmoney (122): i32 of 1/10,000
	return Value::DECIMAL(static_cast<int64_t>(r.I32(0)), 10, 4);
}

//! decimal / numeric: a sign byte (1 positive), then the magnitude, little-endian.
Value VariantDecimal(const SqlVariant &v, const std::string &what) {
	const uint8_t *b = VariantBytes(v);
	if (v.value.size() < 2 || v.value.size() > 17 || v.precision < 1 || v.precision > 38 || v.scale > v.precision) {
		throw FormatError("backup: " + what + " is a decimal of " + std::to_string(v.value.size()) +
						  " bytes, precision " + std::to_string(v.precision) + ", scale " + std::to_string(v.scale));
	}
	const size_t n = v.value.size() - 1;
	hugeint_t magnitude(0);
	magnitude.lower = LittleEndian(b + 1, std::min<size_t>(n, 8));
	magnitude.upper = n > 8 ? static_cast<int64_t>(LittleEndian(b + 9, n - 8)) : 0;
	if (magnitude.upper < 0) {
		throw FormatError("backup: " + what + " is a decimal past 38 digits");
	}
	// The magnitude must fit the precision: a larger one is a crafted value, refused (D13), never cut.
	if (magnitude >= Hugeint::POWERS_OF_TEN[v.precision]) {
		throw FormatError("backup: " + what + " is a decimal(" + std::to_string(v.precision) + ", " +
						  std::to_string(v.scale) + ") whose value has more than " + std::to_string(v.precision) +
						  " digits");
	}
	const hugeint_t value = b[0] == 1 ? magnitude : -magnitude;
	if (v.precision <= 18) {
		return Value::DECIMAL(Hugeint::Cast<int64_t>(value), v.precision, v.scale);
	}
	return Value::DECIMAL(value, v.precision, v.scale);
}

//! date: 3 bytes of days since 0001-01-01.
Value VariantDate(const SqlVariant &v, const std::string &what) {
	const uint8_t *b = VariantBytes(v);
	Require(v, 3, what);
	return Value::DATE(date_t(static_cast<int32_t>(Days(b, what))));
}

//! time: units of 10^-scale s since midnight.
Value VariantTime(const SqlVariant &v, const std::string &what) {
	const uint8_t *b = VariantBytes(v);
	if (v.scale > 7) {
		throw FormatError("backup: " + what + " is a time of scale " + std::to_string(v.scale));
	}
	Require(v, TimeBytes(v.scale), what);
	const int64_t units = TimeUnits(b, v.value.size(), v.scale, what);
	if (v.scale == 7 && units % 10) {
		throw FormatError("backup: " + what + " is a time(7) with a 100 ns digit, which a TIME cannot hold");
	}
	const int64_t micros = v.scale <= 6 ? units * Pow10(6 - v.scale) : units / 10;
	return Value::TIME(dtime_t(micros));
}

//! datetime2: the time, then 3 bytes of days since 0001-01-01. datetimeoffset: the UTC time and
//! date, then i16 minutes of offset.
Value VariantDatetime2(const SqlVariant &v, const std::string &what) {
	const uint8_t *b = VariantBytes(v);
	if (v.scale > 7) {
		throw FormatError("backup: " + what + " is of scale " + std::to_string(v.scale));
	}
	const size_t time_bytes = TimeBytes(v.scale);
	Require(v, time_bytes + 3 + (v.xtype == 43 ? 2 : 0), what);
	const int64_t units = TimeUnits(b, time_bytes, v.scale, what);
	const int64_t days = Days(b + time_bytes, what);
	if (v.xtype == 43) {
		const int16_t offset = static_cast<int16_t>(LittleEndian(b + time_bytes + 3, 2));
		if (offset < -840 || offset > 840) {
			throw FormatError("backup: " + what + " is a datetimeoffset of offset " + std::to_string(offset) +
							  " minutes, outside -14:00..+14:00");
		}
		if (v.scale == 7 && units % 10) {
			throw FormatError("backup: " + what +
							  " is a datetimeoffset(7) with a 100 ns digit, which a TIMESTAMP_TZ cannot hold");
		}
	}
	// TIMESTAMP_NS holds 1677-09-21 00:12:43.145224194 .. 2262-04-11 23:47:16.854775806 (int64 nanoseconds): a
	// datetime2(7) value past it -- a 9999-12-31 sentinel, 0001-01-01 -- is refused by name (D13), where TYPE mssql's
	// read gives NULL. The column read's check, cut to the tick (#654: whole days refused both edge days).
	int64_t nanos = 0;
	if (v.xtype == 42 && v.scale == 7 &&
		!codec::DayTicksToFinite(days, units * 100, SECONDS_PER_DAY * 1000000000, nanos)) {
		throw FormatError("backup: " + what +
						  " is a datetime2(7) outside 1677-2262, which a TIMESTAMP_NS "
						  "cannot hold");
	}
	const int64_t micros_of_day = v.scale <= 6 ? units * Pow10(6 - v.scale) : units / 10;
	if (v.xtype == 43) {  // TIMESTAMP_TZ, µs at the UTC instant (D6)
		return Value::TIMESTAMPTZ(timestamp_tz_t(days * SECONDS_PER_DAY * 1000000 + micros_of_day));
	}
	if (v.scale == 0) {
		return Value::TIMESTAMPSEC(timestamp_sec_t(days * SECONDS_PER_DAY + units));
	}
	if (v.scale <= 3) {
		return Value::TIMESTAMPMS(timestamp_ms_t(days * SECONDS_PER_DAY * 1000 + units * Pow10(3 - v.scale)));
	}
	if (v.scale <= 6) {
		return Value::TIMESTAMP(timestamp_t(days * SECONDS_PER_DAY * 1000000 + micros_of_day));
	}
	return Value::TIMESTAMPNS(timestamp_ns_t(nanos));
}

//! datetime and smalldatetime, both in record form.
Value VariantRecordDatetime(const SqlVariant &v, const std::string &what) {
	if (v.xtype == 61) {  // datetime
		Require(v, 8, what);
		return RecordDatetimeValue(v.value);
	}
	Require(v, 4, what);  // smalldatetime (58)
	return RecordSmallDatetimeValue(v.value);
}

Value VariantGuid(const SqlVariant &v, const std::string &what) {
	return GuidValue(v.value, what);
}

Value VariantBinary(const SqlVariant &v, const std::string &) {
	return Value::BLOB(reinterpret_cast<const_data_ptr_t>(v.value.data()), v.value.size());
}

//! nvarchar / nchar: UTF-16LE, every surrogate paired.
Value VariantUtf16(const SqlVariant &v, const std::string &what) {
	const uint8_t *b = VariantBytes(v);
	if (v.value.size() % 2) {
		throw FormatError("backup: " + what + " holds an odd number of bytes of UTF-16");
	}
	// A surrogate without its pair is refused: Utf16LeToUtf8 would write U+FFFD for it, a guess.
	for (size_t i = 0; i + 1 < v.value.size(); i += 2) {
		const uint16_t unit = static_cast<uint16_t>(b[i] | (b[i + 1] << 8));
		const bool high = unit >= 0xD800 && unit <= 0xDBFF;
		const bool low = unit >= 0xDC00 && unit <= 0xDFFF;
		const uint16_t next = i + 3 < v.value.size() ? static_cast<uint16_t>(b[i + 2] | (b[i + 3] << 8)) : 0;
		if (low || (high && !(next >= 0xDC00 && next <= 0xDFFF))) {
			throw FormatError("backup: " + what + " is UTF-16 with an unpaired surrogate at byte " + std::to_string(i));
		}
		i += high ? 2 : 0;
	}
	return Value(Utf16LeToUtf8(b, v.value.size(), false));
}

//! varchar / char: the bytes of its collation's code page.
Value VariantCodePage(const SqlVariant &v, const std::string &what) {
	const uint8_t *b = VariantBytes(v);
	const CollationRow *collation = CollationById(static_cast<int32_t>(v.collation));
	if (!collation) {
		throw FormatError("backup: " + what + " is a varchar of collation " + std::to_string(v.collation) +
						  ", which the reader does not know");
	}
	if (collation->code_page == 65001) {
		if (!Utf8Proc::IsValid(v.value.data(), v.value.size())) {
			throw FormatError("backup: " + what + " is a UTF-8 varchar that is not UTF-8");
		}
		return Value(v.value);
	}
	// Every page the server stores a varchar in has a table, double-byte ones included: a backup has
	// no server to convert it, so the client does (spec 092's direction for the backup reader).
	const auto *page = codec::code_page::FindCodePage(static_cast<int32_t>(collation->code_page));
	if (!page) {
		throw FormatError("backup: " + what + " is a varchar of code page " + std::to_string(collation->code_page) +
						  ", which has no table");
	}
	std::string out(codec::code_page::Utf8Bound(v.value.size()), '\0');
	out.resize(codec::code_page::DecodeToUtf8(*page, b, v.value.size(), &out[0]));
	return Value(out);
}

using VariantReader = Value (*)(const SqlVariant &, const std::string &);

//! xtype -> reader, in the order the one switch had them, so a diff against it reads straight down.
struct VariantCase {
	uint8_t xtype;
	VariantReader read;
};

const VariantCase VARIANT_CASES[] = {
	{48, VariantInteger},		 {52, VariantInteger},	   {56, VariantInteger},	 {127, VariantInteger},
	{104, VariantInteger},		 {59, VariantApproximate}, {62, VariantApproximate}, {60, VariantMoney},
	{122, VariantMoney},		 {106, VariantDecimal},	   {108, VariantDecimal},	 {40, VariantDate},
	{41, VariantTime},			 {42, VariantDatetime2},   {43, VariantDatetime2},	 {61, VariantRecordDatetime},
	{58, VariantRecordDatetime}, {36, VariantGuid},		   {165, VariantBinary},	 {173, VariantBinary},
	{231, VariantUtf16},		 {239, VariantUtf16},	   {167, VariantCodePage},	 {175, VariantCodePage},
};

//! The cases by xtype, so a value's reader is one lookup; null for a type the reader does not read.
struct VariantReaders {
	VariantReader of[256];
	VariantReaders() : of() {
		for (const VariantCase &c : VARIANT_CASES) {
			of[c.xtype] = c.read;
		}
	}
};

const VariantReaders VARIANT_READERS;

}  // namespace

Value SqlVariantValue(const SqlVariant &v, const std::string &what) {
	const VariantReader read = VARIANT_READERS.of[v.xtype];
	if (!read) {
		throw FormatError("backup: " + what + " is a sql_variant of xtype " + std::to_string(v.xtype) +
						  ", which the reader does not read");
	}
	return read(v, what);
}

namespace {

// Why column `c` (called `type` in a reason) is read as its stored bytes for what its type is, or "":
// a type the reader does not know, or an xtype that is no storage type.
std::string RawByType(const CatalogColumn &c, const std::string &type) {
	switch (c.system_type_id) {
	case XTYPE_CLR:
		// A CLR system type is read by its kernel (TypeReading, before this); a user CLR type is opaque by
		// design (spec 093 § Scope), its bytes on every path.
		return type + " is a user CLR type, read as its serialized bytes";
	default:
		break;
	}
	if (c.system_type_name.empty()) {
		return type + " is a type the reader does not know";
	}
	// Only a storage type the record decoder knows is converted: the kernels are keyed by the TDS id the
	// xtype is passed as, and an xtype that is no storage type (a TDS-only id -- INTN, BITN, the legacy
	// forms -- in a crafted catalog) would be decoded as a form its bytes are not. Any other is its bytes
	// (review of #552).
	if (!KnownFixedXtype(c.system_type_id) && !KnownVariableXtype(c.system_type_id)) {
		return "xtype " + std::to_string(c.system_type_id) + " is not a storage type the reader decodes";
	}
	return std::string();
}

// A code-page text is converted through its collation's page: one the reader has no table for, or no
// collation at all, is its bytes -- never bytes of another page in a VARCHAR, which is UTF-8 (#224;
// review of #552). Why, or "".
std::string RawByCodePage(const CatalogColumn &c) {
	const bool code_page_text =
		c.system_type_id == XTYPE_VARCHAR || c.system_type_id == XTYPE_CHAR || c.system_type_id == XTYPE_TEXT;
	if (!code_page_text) {
		return std::string();
	}
	const CollationRow *collation = c.collation_id ? CollationById(static_cast<int32_t>(c.collation_id)) : nullptr;
	if (!collation) {
		return c.collation_id ? "its collation (CollationId " + std::to_string(c.collation_id) +
									") is newer than the code-page tables"
							  : std::string("it has no collation");
	}
	if (collation->code_page != 65001 && !codec::code_page::FindCodePage(static_cast<int32_t>(collation->code_page))) {
		return "its code page " + std::to_string(collation->code_page) + " has no table";
	}
	return std::string();
}

// The precision and scale are the file's: LogicalType::DECIMAL asserts what they must be (an
// assertion, not an exception), so a declaration no server writes is caught here. By the name too,
// which the type map dispatches on and the file's own sysscalartypes supplies (review of #549). Why
// the column is its bytes, or "".
std::string RawByDeclaration(const CatalogColumn &c, const std::string &type) {
	std::string name = c.system_type_name;
	std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) { return std::tolower(ch); });
	const bool decimal = c.system_type_id == XTYPE_DECIMAL || c.system_type_id == XTYPE_NUMERIC || name == "decimal" ||
						 name == "numeric";
	const bool scaled = c.system_type_id == XTYPE_TIME || c.system_type_id == XTYPE_DATETIME2 ||
						c.system_type_id == XTYPE_DATETIMEOFFSET || name == "time" || name == "datetime2" ||
						name == "datetimeoffset";
	if ((decimal && (c.precision < 1 || c.precision > 38 || c.scale > c.precision)) || (scaled && c.scale > 7)) {
		return type + " is declared with precision " + std::to_string(c.precision) + " and scale " +
			   std::to_string(c.scale) + ", which no SQL Server type has";
	}
	return std::string();
}

// The type column `c` is read as, its readability aside: converted, or its stored bytes (`raw`).
ColumnReading TypeReading(const CatalogColumn &c, const TypeForms &forms) {
	ColumnReading r;
	// Spec 093 T8 (D9): a type the TDS path's kernels read, read by them (backup_type_forms).
	if (IsClrSystemType(c)) {
		r.type = ClrSystemTypeOf(c, forms);
		return r;
	}
	// Spec 093 T8b: a sql_variant as TYPE mssql reads it, by T1's kernel (its disk form: DescribeSqlVariant).
	if (c.system_type_id == XTYPE_SQL_VARIANT) {
		r.type = LogicalType::VARIANT();
		return r;
	}
	// Spec 086 PR 6: a json column's stored binary form decoded (backup_json): JSON, its server's text, as TYPE
	// mssql reads the column (D7), or under json_as 'variant' a VARIANT.
	if (IsJsonColumn(c)) {
		r.type = forms.json_as == JsonAs::Variant ? LogicalType::VARIANT() : LogicalType::JSON();
		return r;
	}
	// Spec 086 PR 4: an xml column's stored MS-BINXML form rendered (codec/xml): VARCHAR, its server's text, as TYPE
	// mssql reads the column (CAST(x AS nvarchar(max))).
	if (IsXmlColumn(c)) {
		r.type = LogicalType::VARCHAR;
		return r;
	}
	const std::string type = c.system_type_name.empty()
								 ? (c.type_name.empty() ? "type " + std::to_string(c.user_type_id) : c.type_name)
								 : c.system_type_name;
	auto raw = [&](const std::string &why) {
		r.raw = true;
		r.type = LogicalType::BLOB;
		r.note = "its stored bytes, not converted: " + why;
		return r;
	};
	if (c.is_encrypted) {
		// Spec 101 (E10): the keys to it are the client's, not the backup's.
		const char *kind = c.encryption == ColumnEncryption::Deterministic ? " (deterministic)"
						   : c.encryption == ColumnEncryption::Randomized  ? " (randomized)"
																		   : "";
		return raw(std::string("the column is under Always Encrypted") + kind + ", and they are its ciphertext");
	}
	// Spec 093 T8d: a vector as TYPE mssql reads it, FLOAT[n], by T3's kernel over its stored bytes (the
	// 0xF5 wire value's, V4: DescribeVector); a declaration no vector(n) has, its bytes.
	if (IsVectorColumn(c)) {
		std::string vector_why;
		const uint16_t dimensions = VectorDeclaration(c, vector_why);
		if (dimensions == 0) {
			return raw(vector_why);
		}
		r.type = LogicalType::ARRAY(LogicalType::FLOAT, dimensions);
		return r;
	}
	std::string why = RawByType(c, type);
	if (why.empty()) {
		why = RawByCodePage(c);
	}
	if (why.empty()) {
		why = RawByDeclaration(c, type);
	}
	if (!why.empty()) {
		return raw(why);
	}
	try {
		// A datetime2(7) as the forms say (spec 093 T8c): TIMESTAMP_NS, a value outside 1677-2262 NULL with a
		// WARNING (RecordStager's TypeNote), or TIMESTAMP, its 100 ns digit truncated -- TYPE mssql's D8.
		r.type = MSSQLColumnInfo::MapSQLServerTypeToDuckDB(c.system_type_name, c.max_length, c.precision, c.scale,
														   forms.datetime2_read);
	} catch (std::exception &e) {
		return raw(type + " has no DuckDB type here (" + ErrorData(e).RawMessage() + ")");
	}
	return r;
}

}  // namespace

ColumnReading ReadingOf(const CatalogColumn &c, const TypeForms &forms) {
	// What is not readable still says the type it is declared as (raw included).
	ColumnReading r = TypeReading(c, forms);
	auto not_readable = [&](const std::string &why) {
		r.readable = false;
		r.note = why;
		return r;
	};
	if (c.graph == GraphRole::Internal) {
		r.by_name = true;
		return not_readable("a graph table's internal column, not in its SELECT *; read when it is named");
	}
	if (c.is_computed && !c.is_persisted) {
		return not_readable("a computed column that is not persisted has no stored value");
	}
	// A sparse column is read from the row's sparse vector (spec 086 PR 3); the column set over them is not
	// stored -- no physical column, no entry (E24) -- but computed from them, read like a computed column
	// that is not persisted (owner, 2026-11-24): its columns are read one by one.
	if (c.is_column_set) {
		return not_readable("a column set is computed from the sparse columns, not stored; they are read one by one");
	}
	return r;
}

ColumnState StateOf(const CatalogTable &t, const CatalogColumn &c, const TypeForms &forms) {
	const ColumnReading r = ReadingOf(c, forms);
	ColumnState s;
	auto join = [](const std::string &a, const std::string &b) { return a.empty() ? b : b.empty() ? a : a + "; " + b; };
	// A value stored off row is read like one in row since spec 085 PR 3 (row-overflow, LOB trees,
	// text pointers: backup_lob), so where a value lives says nothing about its state.
	if ((c.is_computed && !c.is_persisted) || c.is_column_set) {
		s.state = "not_stored";
		s.reason = r.note;
	} else if (r.raw) {
		s.state = "stored_bytes";
		s.reason = r.note;
	} else if (r.by_name) {
		s.reason = r.note;
	}
	if (!t.decodable) {
		s.reason = join(s.reason, "the table is not read: " + t.reason);
	}
	return s;
}

Value LsnValue(const Lsn &lsn) {
	// HEADERONLY's form: vlf, then block in 10 digits, then slot in 5 (< 10^25).
	const hugeint_t value =
		hugeint_t(static_cast<int64_t>(lsn.vlf)) * hugeint_t(static_cast<int64_t>(1000000000000000LL)) +
		hugeint_t(static_cast<int64_t>(lsn.block)) * hugeint_t(static_cast<int64_t>(100000)) +
		hugeint_t(static_cast<int64_t>(lsn.slot));
	return Value::DECIMAL(value, 25, 0);
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
