#include "backup/columnstore/cs_catalog.hpp"

#include "backup/backup_bytes.hpp"
#include "backup/backup_page.hpp"

#include <algorithm>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <map>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

namespace {

constexpr size_t ABSENT = std::numeric_limits<size_t>::max();

//! A base table's fields by name: the ones every version has, and the optional ones (D5: from 2022 only).
struct Fields {
	const SystemTable &table;

	size_t Need(const char *name) const {
		return table.Column(name);
	}
	size_t Optional(const char *name) const {
		const PhysicalColumn *c = table.layout.Find(name);
		return c ? static_cast<size_t>(c - table.layout.columns.data()) : ABSENT;
	}
	int64_t Int(size_t row, size_t column, int64_t null_value = 0) const {
		return table.Int(row, column, null_value);
	}
	//! A binary(16) data_ptr's bytes; empty when NULL or of another size (D5: the scan's NULLs).
	std::string Pointer(size_t row, size_t column) const {
		const SystemValue &v = table.rows[row].values[column];
		return v.is_null || v.off_row || v.bytes.size() != 16 ? std::string() : v.bytes;
	}
	//! A float column (magnitude): its IEEE bits, or a FormatError.
	double Float(size_t row, size_t column) const {
		const SystemValue &v = table.rows[row].values[column];
		if (v.is_null) {
			return 0;
		}
		if (v.off_row || table.layout.columns[column].xtype != XTYPE_FLOAT || v.bytes.size() != 8) {
			throw FormatError("backup: " + table.layout.table + "." + table.layout.columns[column].name +
							  " is not an 8-byte float");
		}
		double d;
		std::memcpy(&d, v.bytes.data(), 8);
		return d;
	}
};

}  // namespace

const Segment *ColumnstorePartition::FindSegment(int32_t rowgroup, int32_t hbcolid) const {
	for (const auto &s : segments) {
		if (s.rowgroup == rowgroup && s.hbcolid == hbcolid) {
			return &s;
		}
	}
	return nullptr;
}

const Dictionary *ColumnstorePartition::FindDictionary(int32_t hbcolid, int32_t id) const {
	for (const auto &d : dictionaries) {
		if (d.hbcolid == hbcolid && d.id == id) {
			return &d;
		}
	}
	return nullptr;
}

size_t ColumnstoreMetadata::MemoryBytes() const {
	size_t bytes = sizeof(*this);
	for (const auto &r : rowgroups_) {
		bytes += 64 + r.second.capacity() * sizeof(Rowgroup);
	}
	for (const auto &s : segments_) {
		bytes += 64 + s.second.capacity() * sizeof(Segment);
		for (const auto &x : s.second) {
			bytes += x.data_ptr.capacity() > 15 ? x.data_ptr.capacity() : 0;
		}
	}
	for (const auto &d : dictionaries_) {
		bytes += 64 + d.second.capacity() * sizeof(Dictionary);
		for (const auto &x : d.second) {
			bytes += x.data_ptr.capacity() > 15 ? x.data_ptr.capacity() : 0;
		}
	}
	return bytes;
}

ColumnstoreMetadata ColumnstoreMetadata::Read(const PageStore &store, const BootstrapTables &tables, bool segments) {
	ColumnstoreMetadata m;
	// The base tables read side by side (RunSideBySide, spec 097 D8: over a remote file each one's pages a chain of
	// fetches), their errors raised in the order they are read below.
	const std::vector<std::string> names =
		segments ? std::vector<std::string>{"syscsrowgroups", "syscscolsegments", "syscsdictionaries"}
				 : std::vector<std::string>{"syscsrowgroups"};
	std::vector<SystemTable> read(names.size());
	std::vector<std::exception_ptr> errors(names.size());
	std::vector<std::function<void()>> jobs;
	for (size_t i = 0; i < names.size(); i++) {
		jobs.push_back([&, i]() {
			try {
				read[i] = ReadSystemTable(store, tables, names[i]);
			} catch (...) {
				errors[i] = std::current_exception();
			}
		});
	}
	RunSideBySide(jobs);
	auto take = [&](size_t i) -> SystemTable {
		if (errors[i]) {
			std::rethrow_exception(errors[i]);
		}
		return std::move(read[i]);
	};
	{
		const SystemTable t = take(0);
		const Fields f{t};
		const size_t hobt = f.Need("hobt_id"), id = f.Need("segment_id"), version = f.Optional("version"),
					 ds = f.Need("ds_hobtid"), rows = f.Need("row_count"), status = f.Need("status"),
					 flags = f.Optional("flags");
		for (size_t r = 0; r < t.rows.size(); r++) {
			Rowgroup g;
			g.id = static_cast<int32_t>(f.Int(r, id));
			g.version = version == ABSENT ? 0 : static_cast<int32_t>(f.Int(r, version));
			g.status = static_cast<int32_t>(f.Int(r, status));
			g.flags = flags == ABSENT ? 0 : static_cast<int32_t>(f.Int(r, flags));
			g.delta_store = static_cast<uint64_t>(f.Int(r, ds));
			g.row_count = f.Int(r, rows);
			m.rowgroups_[static_cast<uint64_t>(f.Int(r, hobt))].push_back(g);
		}
	}
	if (!segments) {
		return m;
	}
	{
		const SystemTable t = take(1);
		const Fields f{t};
		const size_t hobt = f.Need("hobt_id"), column = f.Need("column_id"), id = f.Need("segment_id"),
					 version = f.Need("version"), encoding = f.Need("encoding_type"), rows = f.Need("row_count"),
					 status = f.Need("status"), base = f.Need("base_id"), magnitude = f.Need("magnitude"),
					 primary = f.Need("primary_dictionary_id"), secondary = f.Need("secondary_dictionary_id"),
					 min_id = f.Need("min_data_id"), max_id = f.Need("max_data_id"), null_value = f.Need("null_value"),
					 size = f.Need("on_disk_size"), ptr = f.Need("data_ptr"), collation = f.Optional("collation_id");
		for (size_t r = 0; r < t.rows.size(); r++) {
			Segment s;
			s.hbcolid = static_cast<int32_t>(f.Int(r, column));
			s.rowgroup = static_cast<int32_t>(f.Int(r, id));
			s.version = static_cast<uint32_t>(f.Int(r, version));
			s.encoding = static_cast<int32_t>(f.Int(r, encoding));
			s.row_count = f.Int(r, rows);
			s.has_nulls = (f.Int(r, status) & 1) != 0;
			s.base_id = f.Int(r, base);
			s.magnitude = f.Float(r, magnitude);
			s.primary_dictionary = static_cast<int32_t>(f.Int(r, primary, -1));
			s.secondary_dictionary = static_cast<int32_t>(f.Int(r, secondary, -1));
			s.min_data_id = f.Int(r, min_id);
			s.max_data_id = f.Int(r, max_id);
			s.null_value = f.Int(r, null_value);
			s.on_disk_size = f.Int(r, size);
			s.data_ptr = f.Pointer(r, ptr);
			if (collation != ABSENT && !t.IsNull(r, collation)) {
				s.has_collation = true;
				s.collation = static_cast<int32_t>(f.Int(r, collation));
			}
			m.segments_[static_cast<uint64_t>(f.Int(r, hobt))].push_back(s);
		}
	}
	{
		const SystemTable t = take(2);
		const Fields f{t};
		const size_t hobt = f.Need("hobt_id"), column = f.Need("column_id"), id = f.Need("dictionary_id"),
					 version = f.Need("version"), type = f.Need("type"), flags = f.Optional("flags"),
					 last = f.Need("last_id"), entries = f.Need("entry_count"), size = f.Need("on_disk_size"),
					 ptr = f.Need("data_ptr");
		for (size_t r = 0; r < t.rows.size(); r++) {
			Dictionary d;
			d.hbcolid = static_cast<int32_t>(f.Int(r, column));
			d.id = static_cast<int32_t>(f.Int(r, id));
			d.version = static_cast<uint32_t>(f.Int(r, version));
			d.type = static_cast<int32_t>(f.Int(r, type));
			d.flags = flags == ABSENT ? 0 : f.Int(r, flags);
			d.last_id = f.Int(r, last);
			d.entry_count = f.Int(r, entries);
			d.on_disk_size = f.Int(r, size);
			d.data_ptr = f.Pointer(r, ptr);
			m.dictionaries_[static_cast<uint64_t>(f.Int(r, hobt))].push_back(d);
		}
	}
	return m;
}

ColumnstoreIndex ColumnstoreMetadata::IndexOf(const BootstrapTables &tables, int32_t object_id,
											  const std::string &table) const {
	ColumnstoreIndex index;
	index.object_id = object_id;
	const auto rowsets = tables.RowsetsOf(object_id);
	std::map<int32_t, ColumnstorePartition> by_partition;
	std::map<uint64_t, int64_t> rows_of;  // rcrows by rowset, for the delta stores
	for (const SysRowset *r : rowsets) {
		rows_of[r->rowset_id] = r->rows;
		if (r->index_id != 1 || !tables.FindInRowUnit(r->rowset_id)) {
			continue;  // another index, or a deferred drop (the model's test of a live rowset)
		}
		if (r->owner_type == OWNER_COLUMNSTORE && r->compression >= 3) {
			ColumnstorePartition &p = by_partition[r->partition_number];
			if (p.columnstore != 0) {
				throw FormatError("backup: " + table + " has two columnstore rowsets in partition " +
								  std::to_string(r->partition_number));
			}
			p.partition_number = r->partition_number;
			p.columnstore = r->rowset_id;
			p.compression = r->compression;
			const SysAllocUnit *lob = tables.FindLobUnit(r->rowset_id);
			p.lob_unit = lob ? lob->auid : 0;
		} else if (r->owner_type == OWNER_DELETE_BITMAP) {
			by_partition[r->partition_number].delete_bitmap = r->rowset_id;
		} else if (r->owner_type == OWNER_DELTA_STORE) {
			by_partition[r->partition_number].delta_stores.push_back(r->rowset_id);
		}
	}
	for (auto &entry : by_partition) {
		ColumnstorePartition &p = entry.second;
		if (p.columnstore == 0) {
			continue;  // a delete bitmap or delta store of no live columnstore (a deferred drop's)
		}
		auto g = rowgroups_.find(p.columnstore);
		if (g != rowgroups_.end()) {
			p.rowgroups = g->second;
		}
		for (auto &rg : p.rowgroups) {
			const RowgroupState state = rg.State();
			if (rg.delta_store != 0 &&
				(state == RowgroupState::Open || state == RowgroupState::Closed || state == RowgroupState::Tombstone)) {
				auto rows = rows_of.find(rg.delta_store);
				rg.row_count = rows == rows_of.end() || rows->second < 0 ? -1 : rows->second;
			}
		}
		std::sort(p.rowgroups.begin(), p.rowgroups.end(),
				  [](const Rowgroup &a, const Rowgroup &b) { return a.id < b.id; });
		auto s = segments_.find(p.columnstore);
		if (s != segments_.end()) {
			p.segments = s->second;
		}
		std::sort(p.segments.begin(), p.segments.end(), [](const Segment &a, const Segment &b) {
			return a.rowgroup != b.rowgroup ? a.rowgroup < b.rowgroup : a.hbcolid < b.hbcolid;
		});
		auto d = dictionaries_.find(p.columnstore);
		if (d != dictionaries_.end()) {
			p.dictionaries = d->second;
		}
		std::sort(p.dictionaries.begin(), p.dictionaries.end(), [](const Dictionary &a, const Dictionary &b) {
			return a.hbcolid != b.hbcolid ? a.hbcolid < b.hbcolid : a.id < b.id;
		});
		index.partitions.push_back(std::move(p));
	}
	if (index.partitions.empty()) {
		throw FormatError("backup: " + table + " has no columnstore rowset");
	}
	return index;
}

std::vector<ColumnMapping> ColumnsOf(const BootstrapTables &tables, int32_t object_id, uint64_t columnstore) {
	std::map<int32_t, int32_t> hbcolid_of;	// rscolid -> hbcolid, the rowset's live columns
	for (const SysRsCol &c : tables.rscols) {
		if (c.rowset_id == columnstore && (c.status & 0x2) == 0) {
			hbcolid_of[c.rscolid] = c.hbcolid;
		}
	}
	std::vector<ColumnMapping> columns;
	for (const SysColumn &c : tables.columns) {
		if (c.object_id != object_id || c.number != 0) {
			continue;
		}
		auto h = hbcolid_of.find(c.column_id);
		if (h == hbcolid_of.end()) {
			continue;  // not stored in the rowset (computed and not persisted)
		}
		ColumnMapping m;
		m.column_id = c.column_id;
		m.name = c.name;
		m.rscolid = c.column_id;
		m.hbcolid = h->second;
		columns.push_back(m);
	}
	std::sort(columns.begin(), columns.end(),
			  [](const ColumnMapping &a, const ColumnMapping &b) { return a.column_id < b.column_id; });
	return columns;
}

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
