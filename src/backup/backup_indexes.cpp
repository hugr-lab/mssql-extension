//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_indexes.cpp
//
// Spec 089 PR 1b (task 3): sysidxstats and sysiscols as sys.indexes and sys.index_columns read them, and spec
// 089 D4's key pick. DuckDB-free.
//===----------------------------------------------------------------------===//

#include "backup/backup_indexes.hpp"

#include "catalog/mssql_rowid_key_choice.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <utility>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

// sysidxstats.status: the bits sys.indexes reads (its definition, OBJECT_DEFINITION(OBJECT_ID('sys.indexes'))).
constexpr int64_t IS_INDEX = 0x1;
constexpr int64_t IS_IND_UNIQUE = 0x8;
constexpr int64_t IS_IND_PRIMARY = 0x20;
constexpr int64_t IS_IND_UNIQUE_CO = 0x40;
constexpr int64_t IS_IND_OFFLINE = 0x80;	// is_disabled
constexpr int64_t IS_IND_ITWINDEX = 0x100;	// is_hypothetical
constexpr int64_t IS_HAS_FILTER = 0x20000;
constexpr int64_t IS_IND_RESUMABLE = 0x04000000;
// sysiscols.status: the bits sys.index_columns reads.
constexpr int64_t ISC_IND_COL = 0x2;
constexpr int64_t ISC_IC_DESC_KEY = 0x4;
constexpr int64_t ISC_IC_INCLUDED = 0x10;

const std::vector<CatalogIndex> NO_INDEXES;

// A column's type as IsRoundTripExactForKey and the rowid ordering take it.
mssql::RowIdKeyColumn KeyColumnOf(const CatalogColumn &c) {
	mssql::RowIdKeyColumn k;
	k.name = c.name;
	k.column_id = c.column_id;
	// The system type underneath (an alias type's base); a CLR type has none of the names the rule knows.
	k.type_name = c.system_type_name.empty() ? c.type_name : c.system_type_name;
	k.max_length = c.max_length;
	k.precision = c.precision;
	k.scale = c.scale;
	k.is_nullable = c.is_nullable;
	k.is_identity = c.is_identity;
	// Read unlike the server compares it: a sql_variant, a CLR type (hierarchyid, the spatial types, a user's),
	// json, vector (spec 093 D2's comparison_differs, the TYPE mssql path's).
	const std::string t = mssql::rowid_key_detail::Lower(k.type_name);
	k.comparison_differs = c.system_type_id == 98 || c.system_type_id == 240 || t == "sql_variant" || t == "json" ||
						   t == "vector" || t == "hierarchyid";
	// Spec 089 D4: a datetime2(7) is no key in either form it is read in -- rounded to the microsecond as TIMESTAMP,
	// NULL outside 1677-2262 as TIMESTAMP_NS (093 D8).
	k.datetime2_truncated = t == "datetime2" && c.scale == 7;
	return k;
}

// Why `index` cannot be `table`'s key (D4), or "" when it can; `candidate` its key columns as the rule takes them.
// The decision is the TYPE mssql path's (rowid_key_detail::Unusable), in an import's words; between its index faults
// and its column faults, the two checks of the backup's own: a key column the table does not hold, one the reader
// does not read.
std::string Unusable(const CatalogTable &table, const CatalogIndex &index, mssql::RowIdKeyCandidate &candidate) {
	candidate.has_filter = index.has_filter;
	candidate.is_disabled = index.is_disabled;
	candidate.is_hypothetical = index.is_hypothetical;
	const CatalogIndexColumn *missing = nullptr;
	const CatalogColumn *not_stored = nullptr;
	for (const auto &k : index.key_columns) {
		const CatalogColumn *column = nullptr;
		for (const auto &c : table.columns) {
			if (c.column_id == k.column_id) {
				column = &c;
				break;
			}
		}
		if (!column) {
			missing = missing ? missing : &k;
			continue;
		}
		if (!not_stored && ((column->is_computed && !column->is_persisted) || column->is_column_set)) {
			not_stored = column;
		}
		candidate.columns.push_back(KeyColumnOf(*column));
		candidate.columns.back().key_ordinal = k.key_ordinal;
	}
	const auto rejection = mssql::rowid_key_detail::Unusable(candidate);
	switch (rejection.fault) {
	case mssql::RowIdKeyFault::Filtered:
		return "it is filtered: rows outside its filter are not unique by it";
	case mssql::RowIdKeyFault::Disabled:
		return "it is disabled";
	case mssql::RowIdKeyFault::Hypothetical:
		return "it is hypothetical";
	case mssql::RowIdKeyFault::NotUnique:  // not a candidate: PickRowKey asks only of unique indexes
		return "it is not unique";
	default:
		break;
	}
	if (index.key_columns.empty()) {
		return "it has no key columns";
	}
	if (missing) {	// the candidate lacks it: before its column faults (or its NoColumns, every column missing)
		return "its key column " + std::to_string(missing->column_id) + " is not among the table's columns";
	}
	// Before the column faults: a computed column that is not persisted is nullable as the catalog types it.
	if (not_stored) {
		return "its key column '" + not_stored->name + "' is not stored (" +
			   (not_stored->is_column_set ? std::string("a column set") : "a computed column that is not persisted") +
			   "): the reader does not read it";
	}
	if (rejection.fault == mssql::RowIdKeyFault::None) {
		return std::string();
	}
	const auto &c = candidate.columns[static_cast<size_t>(rejection.column)];
	switch (rejection.fault) {
	case mssql::RowIdKeyFault::Nullable:
		return "its key column '" + c.name +
			   "' is nullable: a unique index admits one NULL key, which a match by key never finds";
	case mssql::RowIdKeyFault::NotRead:
		return "its key column '" + c.name + "' has type " + c.type_name +
			   ", whose value as read is not what the server compares";
	default:  // NotRoundTrip
		return "its key column '" + c.name + "' has type " + c.type_name + "(7)" +
			   (c.datetime2_truncated ? ", read rounded to the microsecond as TIMESTAMP and NULL past 2262 as "
										"TIMESTAMP_NS"
									  : ", read rounded to the microsecond") +
			   ": two keys may read alike";
	}
}

}  // namespace

const std::vector<CatalogIndex> &IndexCatalog::Of(int32_t object_id) const {
	auto it = by_object.find(object_id);
	return it == by_object.end() ? NO_INDEXES : it->second;
}

std::string IndexTypeName(uint8_t type) {
	switch (type) {
	case 0:
		return "heap";
	case 1:
		return "clustered";
	case 2:
		return "nonclustered";
	case 3:
		return "xml";
	case 4:
		return "spatial";
	case 5:
		return "clustered columnstore";
	case 6:
		return "nonclustered columnstore";
	case 7:
		return "nonclustered hash";
	default:
		return "type " + std::to_string(type);
	}
}

// sysschobjs.status2: a memory-optimized table (sys.index_columns' definition).
static constexpr int64_t OBJTAB2_HEKATON = 0x8;

IndexCatalog ReadIndexCatalog(const PageStore &store, const BootstrapTables &tables,
							  const std::unordered_set<int32_t> *objects) {
	IndexCatalog out;
	auto doubt = [&out](int32_t object, const std::string &why) {
		if (!out.doubtful.count(object)) {
			out.doubtful[object] = why + " (a copy taken under writes): the first row read, its key not judged";
		}
	};
	auto open = [&tables](const char *name, RowsetLayout &layout) {
		const SysObject *object = tables.SystemObject(name);
		if (!object) {
			throw FormatError(std::string("backup: the database has no system table ") + name);
		}
		layout = tables.BaseLayout(object->id);
		layout.table = name;
		return tables.InRowUnit(layout.rowset_id, name);
	};
	// Both tables warmed together where that pays (a remote file: spec 097 task 5), not one round each.
	WarmSystemTables(store, tables, {"sysidxstats", "sysiscols", "sysschobjs"});
	std::map<std::pair<int32_t, int32_t>, CatalogIndex> indexes;
	RowsetLayout idx;
	const SysAllocUnit idx_unit = open("sysidxstats", idx);
	const size_t id = idx.IndexOf("id"), indid = idx.IndexOf("indid"), name = idx.IndexOf("name"),
				 status = idx.IndexOf("status"), type = idx.IndexOf("type");
	ForEachRowsetRow(store, idx_unit, idx, [&](const SystemRow &row) {
		const int64_t s = ValueInt(idx, status, row.values[status]);
		const int32_t object = static_cast<int32_t>(ValueInt(idx, id, row.values[id]));
		if (!(s & IS_INDEX) || (s & IS_IND_RESUMABLE) || (objects && !objects->count(object))) {
			return;	 // a statistic, a resumable build, or a table not asked for: not held
		}
		CatalogIndex index;
		index.object_id = object;
		index.index_id = static_cast<int32_t>(ValueInt(idx, indid, row.values[indid]));
		index.name = row.values[name].is_null ? std::string() : ValueText(idx, name, row.values[name]);
		index.type = static_cast<uint8_t>(ValueInt(idx, type, row.values[type]));
		index.is_unique = (s & IS_IND_UNIQUE) != 0;
		index.is_primary_key = (s & IS_IND_PRIMARY) != 0;
		index.is_unique_constraint = (s & IS_IND_UNIQUE_CO) != 0;
		index.is_disabled = (s & IS_IND_OFFLINE) != 0;
		index.is_hypothetical = (s & IS_IND_ITWINDEX) != 0;
		index.has_filter = (s & IS_HAS_FILTER) != 0;
		const int32_t index_id = index.index_id;
		if (!indexes.emplace(std::make_pair(object, index_id), std::move(index)).second) {
			doubt(object, "sysidxstats lists its index " + std::to_string(index_id) + " twice");
		}
	});
	// Spec 101 part 2: a memory-optimized table's (sysschobjs.status2 0x8, OBJTAB2_HEKATON) indexes list no included
	// column but in index 1 -- sys.index_columns' own filter (ISC_IC_INCLUDED, OBJTAB2_HEKATON): sysiscols holds every
	// column of its rows as included.
	std::set<int32_t> hekaton;
	{
		RowsetLayout sch;
		const SysAllocUnit sch_unit = open("sysschobjs", sch);
		const size_t oid = sch.IndexOf("id"), status2 = sch.IndexOf("status2");
		ForEachRowsetRow(store, sch_unit, sch, [&](const SystemRow &row) {
			const int32_t object = static_cast<int32_t>(ValueInt(sch, oid, row.values[oid]));
			if ((!objects || objects->count(object)) && !row.values[status2].is_null &&
				(ValueInt(sch, status2, row.values[status2]) & OBJTAB2_HEKATON) != 0) {
				hekaton.insert(object);
			}
		});
	}
	RowsetLayout isc;
	const SysAllocUnit isc_unit = open("sysiscols", isc);
	const size_t im = isc.IndexOf("idmajor"), in = isc.IndexOf("idminor"), sub = isc.IndexOf("subid"),
				 st = isc.IndexOf("status"), ip = isc.IndexOf("intprop"), t1 = isc.IndexOf("tinyprop1");
	// Each index's columns by index column id (sys.index_columns' order; one listed twice doubted), then put in place.
	std::map<std::pair<int32_t, int32_t>, std::map<int32_t, CatalogIndexColumn>> columns;
	ForEachRowsetRow(store, isc_unit, isc, [&](const SystemRow &row) {
		const int64_t s = ValueInt(isc, st, row.values[st]);
		if (!(s & ISC_IND_COL)) {
			return;	 // a statistic's column
		}
		const auto key = std::make_pair(static_cast<int32_t>(ValueInt(isc, im, row.values[im])),
										static_cast<int32_t>(ValueInt(isc, in, row.values[in])));
		if (!indexes.count(key)) {
			return;	 // a statistic's, a resumable build's, or a table not asked for
		}
		CatalogIndexColumn column;
		column.column_id = static_cast<int32_t>(ValueInt(isc, ip, row.values[ip]));
		// A key column's ordinal; an included column (0x10) has none. A partitioning column the index carries for its
		// scheme alone has neither, and neither list holds it.
		const bool included = (s & ISC_IC_INCLUDED) != 0;
		if (included && key.second != 1 && hekaton.count(key.first)) {
			return;
		}
		column.key_ordinal = included ? 0 : static_cast<int32_t>(ValueInt(isc, t1, row.values[t1]));
		if (!included && column.key_ordinal <= 0) {
			return;
		}
		column.is_descending = !included && (s & ISC_IC_DESC_KEY) != 0;
		const int32_t subid = static_cast<int32_t>(ValueInt(isc, sub, row.values[sub]));
		if (!columns[key].emplace(subid, column).second) {
			doubt(key.first, "sysiscols lists column " + std::to_string(subid) + " of its index " +
								 std::to_string(key.second) + " twice");
		}
	});
	for (auto &i : indexes) {
		auto c = columns.find(i.first);
		if (c != columns.end()) {
			for (const auto &column : c->second) {
				if (column.second.key_ordinal > 0) {
					i.second.key_columns.push_back(column.second);
				} else {
					i.second.included_columns.push_back(column.second);
				}
			}
		}
		auto &keys = i.second.key_columns;
		std::stable_sort(keys.begin(), keys.end(), [](const CatalogIndexColumn &a, const CatalogIndexColumn &b) {
			return a.key_ordinal < b.key_ordinal;
		});
		out.by_object[i.first.first].push_back(std::move(i.second));  // by index id: the map's order
	}
	return out;
}

RowKey PickRowKey(const CatalogTable &table, const std::vector<CatalogIndex> &indexes, const std::string &doubt,
				  const std::vector<int32_t> *kept) {
	RowKey key;
	typedef std::pair<const CatalogIndex *, mssql::RowIdKeyCandidate> Usable;
	std::vector<Usable> usable;
	for (const auto &index : indexes) {
		if (!index.is_unique || (index.type != 1 && index.type != 2)) {
			continue;  // not a unique B-tree index: no candidate (a columnstore's, an xml or spatial index's)
		}
		if (!doubt.empty()) {
			key.unusable[index.index_id] = doubt;
			continue;
		}
		mssql::RowIdKeyCandidate candidate;
		candidate.index_id = index.index_id;
		candidate.index_name = index.name;
		candidate.is_primary_key = index.is_primary_key;
		candidate.is_unique = true;
		const std::string why = Unusable(table, index, candidate);
		if (!why.empty()) {
			key.unusable[index.index_id] = why;
			continue;
		}
		usable.emplace_back(&index, std::move(candidate));
	}
	// D4's order over `among`: (a) the clustered index, (b) the primary key, else the rowid choice's order.
	auto choose = [](const std::vector<const Usable *> &among) -> const Usable * {
		for (const auto *u : among) {
			if (u->first->type == 1) {
				return u;
			}
		}
		for (const auto *u : among) {
			if (u->first->is_primary_key) {
				return u;
			}
		}
		const Usable *pick = nullptr;
		for (const auto *u : among) {
			if (!pick || mssql::rowid_key_detail::Before(u->second, pick->second)) {
				pick = u;
			}
		}
		return pick;
	};
	const Usable *pick = nullptr;
	if (kept) {	 // the key kept while a candidate is on exactly its columns (review of #816)
		std::vector<int32_t> want(*kept);
		std::sort(want.begin(), want.end());
		std::vector<const Usable *> same;
		for (const auto &u : usable) {
			std::vector<int32_t> ids;
			for (const auto &c : u.first->key_columns) {
				ids.push_back(c.column_id);
			}
			std::sort(ids.begin(), ids.end());
			if (ids == want) {
				same.push_back(&u);
			}
		}
		pick = choose(same);
	}
	if (!pick) {
		std::vector<const Usable *> all;
		for (const auto &u : usable) {
			all.push_back(&u);
		}
		pick = choose(all);
	}
	if (pick) {
		key.index_id = pick->first->index_id;
		key.index_name = pick->first->name;
		key.kind = pick->first->type == 1 ? (pick->first->is_primary_key ? "clustered primary key" : "clustered index")
				   : pick->first->is_primary_key ? "primary key"
												 : "unique index";
		for (const auto &c : pick->first->key_columns) {
			key.columns.push_back(c.column_id);
		}
	}
	return key;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
