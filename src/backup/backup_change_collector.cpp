//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_change_collector.cpp
//
// Spec 085 task 24d (PR 4c-3, DQ-47): the row changes between two states of a table, collected for
// mssql_backup_table_changes -- the pages that may have changed read with their older versions, records
// compared, the rows that moved paired across the table (DuckDB's partitioned collections, spilling).
// [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_change_collector.hpp"
#include "backup/backup_scan_function.hpp"
#include "backup/backup_scan_internal.hpp"

#include "backup/backup_changes_function.hpp"
#include "backup/backup_function_common.hpp"
#include "backup/backup_hash.hpp"
#include "backup/backup_in_memory_rows.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_record_stager.hpp"
#include "backup/backup_recovery.hpp"
#include "backup/backup_reservation.hpp"
#include "backup/backup_schema_changes.hpp"
#include "backup/backup_versions.hpp"
#include "backup/columnstore/cs_rowgroup.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/radix_partitioning.hpp"
#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/common/sorting/sort.hpp"
#include "duckdb/common/types/column/partitioned_column_data.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/execution/physical_operator_states.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parallel/interrupt.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"
#include "mssql_function_docs.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace duckdb {
namespace mssql {
namespace backup {

//! A task's last LOB page of each state, kept across its rows (the roots of the values of a page's rows
//! lie side by side): what their nodes are compared on.
struct LobNodePages {
	uint64_t new_key = UINT64_MAX, old_key = UINT64_MAX;  // PageKeyOf, UINT64_MAX none
	Page new_page, old_page;
	bool old_live = false;	// the older state has the page (old_page)
};

namespace {

//! A value's digest and its length.
struct ValueDigest {
	Digest digest;
	uint64_t length = 0;
	bool operator==(const ValueDigest &other) const {
		return length == other.length && digest == other.digest;
	}
};

//! A live row of a page: its slot, _mssql_rid, and its record's bytes as stored.
struct PageRow {
	uint16_t slot = 0;
	std::string rid;
	std::string bytes;
	//! Values stored off row (a table whose LOB pages changed, OffRowCheck): its value trees touch a
	//! changed LOB page; then their values' hashes, one per off-row column in layout order.
	bool touches = false;
	std::vector<ValueDigest> hashes;
	//! The row's values but its off-row ones (a table with values stored off row: ReadPageRows): a shrink
	//! moves LOB pages and rewrites the pointers to them, and drops a dropped column's bytes, the values the
	//! same (measured, diffs.sql and lob_changes.sql).
	std::string masked;
};

//! A value's bytes hashed as they are assembled, with the length beside it.
class HashSink : public LobSink {
public:
	void Data(const uint8_t *data, size_t size) override {
		hash_.Update(data, size);
		length_ += size;
	}
	void UseSha256() {
		hash_.UseSha256();
	}
	ValueDigest Result() {
		ValueDigest v;
		v.digest = hash_.Finish();
		v.length = length_;
		return v;
	}

private:
	BytesHash hash_;
	uint64_t length_ = 0;
};

//! A value tree's pages, a map-only walk's (the leaves' places from their parents, not read).
class NodeSink : public LobSink {
public:
	void Data(const uint8_t *, size_t) override {}
	void Node(const LobNode &node) override {
		nodes.push_back(node);
	}
	std::vector<LobNode> nodes;
};

constexpr uint64_t MAX_CHANGE_VALUE_BYTES = (1ull << 31) - 1;
constexpr uint32_t VERSION_TAG_BYTES = 14;	// a record's version tag, CD or not (E20, E22)

uint64_t PageKeyOf(uint16_t file, uint32_t page);

//! The off-row side of a comparison (a table whose LOB / row-overflow pages changed): the state's pages,
//! the partition's units, the changed LOB pages; whether to tell a row's trees touching them, and to
//! hash a touching row's values.
struct OffRowCheck {
	const LobPageFetch *fetch = nullptr;
	const LobPageFetch *hash_fetch = nullptr;  // what a value's digest is read through (HashFetchOf)
	LobUnits units;
	const std::vector<uint64_t> *changed = nullptr;	 // PageKeyOf, sorted
	//! The older state's pages: a node on a changed page touches the change only when its record differs
	//! there (a page not live there: it does). None: every node on a changed page does.
	const PageStore *old_store = nullptr;
	LobNodePages *node_pages = nullptr;	 // with old_store: the task's
	//! The column ids of the newer and the older state's table (sorted): a row's values are compared in the
	//! newer state's columns (what the changes are given in), so a column the newer state no longer has is
	//! left out, and a column the older state did not have reads as it did there -- absent (its default
	//! too, as a record that holds none reads it). None: every column of the row's own layout.
	const std::vector<int32_t> *newer_columns = nullptr;
	const std::vector<int32_t> *older_columns = nullptr;
	bool Compared(int32_t id) const {
		return !newer_columns || std::binary_search(newer_columns->begin(), newer_columns->end(), id);
	}
	bool OlderHas(int32_t id) const {
		return !older_columns || std::binary_search(older_columns->begin(), older_columns->end(), id);
	}
	bool hash_always = false;  // hash every row's values, touching or not
	bool sha256 = false;	   // mssql_backup_change_hash
};

//! How rows are compared by their values rather than their record bytes (spec 086 PR 2): every row of the
//! table when a rowset of either state is PAGE-compressed (`by_value`: a PAGE record's bytes are its page's,
//! and a rowset rebuilt between ROW / none and PAGE holds the same rows in other bytes), has a sparse column
//! (spec 086 PR 3, E24: ALTER COLUMN … ADD / DROP SPARSE rewrites every row with its values the same, and a
//! vector keeps a dropped column's entries) or a column the engine adds (change tracking's, rewritten by an UPDATE
//! that sets a value to itself: measured on 2025, the row listed as an update with equal images; #850's review), in
//! the newer state's columns as OffRowCheck's lists say (none: every column of the row's own layout).
struct ValueForm {
	bool by_value = false;
	const std::vector<int32_t> *newer_columns = nullptr;
	const std::vector<int32_t> *older_columns = nullptr;
	bool Compared(int32_t id) const {
		return !newer_columns || std::binary_search(newer_columns->begin(), newer_columns->end(), id);
	}
	bool OlderHas(int32_t id) const {
		return !older_columns || std::binary_search(older_columns->begin(), older_columns->end(), id);
	}
};

//! Whether `v` (not NULL) of `c` reads as a record that holds no value of `c`: its default (a column added
//! with a default reads it from every older record; a rebuild then stores it in them).
bool IsColumnDefault(const PhysicalColumn &c, const ValueRef &v) {
	if (v.state == ValueState::Default) {
		return true;
	}
	if (!c.has_default || v.state == ValueState::OffRow) {
		return false;
	}
	const uint8_t *d = reinterpret_cast<const uint8_t *>(c.default_bytes.data());
	const uint32_t n = static_cast<uint32_t>(c.default_bytes.size());
	if (c.xtype == XTYPE_BIT) {
		return v.size >= 1 && n >= 1 && (((v.data[0] >> c.bit_position) & 1) != 0) == (d[0] != 0);
	}
	const uint32_t size = c.Unpadded(d, n);
	return v.size == size && std::memcmp(v.data, d, size) == 0;
}

//! Each off-row value of `row`, by layout index.
void ForEachOffRow(const RowsetLayout &layout, const RowRecord &row,
				   const std::function<void(size_t, const OffRowPointer &)> &fn) {
	for (size_t k = 0; k < layout.columns.size(); k++) {
		const PhysicalColumn &c = layout.columns[k];
		if (c.Dropped() || c.Uniquifier()) {
			continue;
		}
		const ValueRef v = row.Locate(layout, k);
		if (v.state == ValueState::OffRow) {
			fn(k, ParseOffRowPointer(v.data, v.size, layout.table + "." + c.name));
		}
	}
}

//! A FILESTREAM value told by its file's name, not its bytes (GBs, maybe): an UPDATE writes a file of another name. One
//! changed in place under its name (a FileTable's share, maybe: not measured) is told by its row's other columns alone.
void HashFileName(const OffRowPointer &pointer, LobSink &hash) {
	const std::string name = FileNameOf(pointer).Text();
	hash.Data(reinterpret_cast<const uint8_t *>(name.data()), name.size());
}

//! The value `pointer` names, assembled into `hash`. Spec 101 E11: one in a data file either state's backup leaves out
//! (HashFetchOf) is told by its pointer -- the same value in both states where the file is read-only, as a partial
//! backup leaves out --, its bytes not here to compare.
void HashOffRowValue(const LobPageFetch &fetch, const OffRowPointer &pointer, const LobUnits &units,
					 const std::string &what, LobSink &hash) {
	if (pointer.form == OffRowForm::File) {
		HashFileName(pointer, hash);
		return;
	}
	try {
		WalkLob(fetch, pointer, units, LobWalk::Assemble, MAX_CHANGE_VALUE_BYTES, what, hash);
	} catch (LeftOutPageError &) {
		hash.Data(pointer.bytes, pointer.size);
	}
}

//! `row`'s off-row values checked as `check` says, into `out`.
void CheckOffRow(const RowsetLayout &layout, const RowRecord &row, const OffRowCheck &check, PageRow &out) {
	ForEachOffRow(layout, row, [&](size_t k, const OffRowPointer &pointer) {
		const std::string what = layout.table + "." + layout.columns[k].name;
		if (!check.Compared(layout.columns[k].rscolid)) {
			return;
		}
		// A FILESTREAM value has no page: an UPDATE names another file in the record itself.
		if (check.changed && !check.changed->empty() && !out.touches && pointer.form != OffRowForm::File) {
			NodeSink nodes;
			try {
				WalkLob(*check.fetch, pointer, check.units, LobWalk::MapOnly, MAX_CHANGE_VALUE_BYTES, what, nodes);
			} catch (LeftOutPageError &) {	// not here to have changed: the nodes met before it are asked
			}
			// A node on a changed page whose record is the older state's at its place is that node: a value
			// whose every node is the same is the same value (each record holds its links, a leaf its bytes).
			// So a root on a page another value's change rewrote is no change (spec 085, the LOB tail:
			// measured on lob_changes.sql, a change rewrites its own root and leaves the roots beside it).
			const uint64_t unit = pointer.form == OffRowForm::RowOverflow ? check.units.row_overflow : check.units.lob;
			for (const auto &n : nodes.nodes) {
				if (!std::binary_search(check.changed->begin(), check.changed->end(),
										PageKeyOf(n.page.file, n.page.page))) {
					continue;
				}
				if (!check.old_store || !check.node_pages) {
					out.touches = true;
					break;
				}
				LobNodePages &pages = *check.node_pages;
				const uint64_t key = PageKeyOf(n.page.file, n.page.page);
				if (pages.new_key != key) {
					(*check.fetch)(n.page, pages.new_page);
					pages.new_key = key;
				}
				if (pages.old_key != key) {
					// Fetch, not Read: the older state may never have used the page (not live, or Pending in a
					// backup taken under load) -- the node is then another, never an error.
					pages.old_live =
						check.old_store->Fetch(n.page.file, n.page.page, pages.old_page) == PageState::Present;
					pages.old_key = key;
				}
				// A node the newer state holds no fragment for (a leaf the map-only walk did not read) touches
				// too: assembled, its value names what is wrong with it.
				const std::string record = LobFragmentRecord(pages.new_page, n.slot, unit);
				if (!pages.old_live || record.empty() || record != LobFragmentRecord(pages.old_page, n.slot, unit)) {
					out.touches = true;
					break;
				}
			}
		}
	});
	if (out.touches || check.hash_always) {
		ForEachOffRow(layout, row, [&](size_t k, const OffRowPointer &pointer) {
			if (!check.Compared(layout.columns[k].rscolid)) {
				return;
			}
			HashSink hash;
			if (check.sha256) {
				hash.UseSha256();
			}
			HashOffRowValue(*check.hash_fetch, pointer, check.units, layout.table + "." + layout.columns[k].name, hash);
			out.hashes.push_back(hash.Result());
		});
	}
}

//! Whether `v` of `c` is a value a comparison in `columns` takes: of a column the newer state has, not NULL,
//! and not the default of a column the older state did not have (a record that holds none reads it).
template <class COLUMNS>
bool HoldsComparedValue(const COLUMNS &columns, const PhysicalColumn &c, const ValueRef &v) {
	return columns.Compared(c.rscolid) && v.state != ValueState::Null &&
		   !(!columns.OlderHas(c.rscolid) && IsColumnDefault(c, v));
}

//! A bit's value: from its byte in the record, or from its default (a metadata-only ADD COLUMN: the
//! record has none).
bool BitIsSet(const PhysicalColumn &c, const ValueRef &v) {
	return v.state == ValueState::Default ? v.data[0] != 0 : ((v.data[0] >> c.bit_position) & 1) != 0;
}

void AppendU32(std::string &out, uint32_t value) {
	out.append(reinterpret_cast<const char *>(&value), sizeof(value));
}

//! The columns a compressed row's values are read for: its key's, and every column's (`all`) when its
//! off-row values are checked or its rows are compared by their values.
std::vector<bool> NeededColumns(const RowsetLayout &layout, const PartitionCursor &cursor, bool all) {
	std::vector<bool> needed(layout.columns.size(), all);
	for (size_t k : cursor.key) {
		needed[k] = true;
	}
	if (cursor.has_uniquifier) {
		needed[cursor.uniquifier] = true;
	}
	return needed;
}

//! Where each slot's record must end: each record bounded by the next one's start, as the scan bounds
//! it; two slots naming one record refused (review of #549).
const std::vector<uint16_t> &RecordBounds(const Page &page, uint16_t slots) {
	static thread_local std::vector<RecordSpan> spans;	// kept by the thread, page to page
	static thread_local std::vector<uint16_t> bound;
	RecordSpans(page.bytes.data(), page.bytes.size(), slots, spans);
	bound.assign(slots, 0);
	for (size_t i = 0; i < spans.size(); i++) {
		if (i > 0 && spans[i].offset == spans[i - 1].offset) {
			throw FormatError("backup: page " + page.header.page_id.ToString() + " has slots " +
							  std::to_string(spans[i - 1].slot) + " and " + std::to_string(spans[i].slot) +
							  " naming one record");
		}
		bound[spans[i].slot] = spans[i].end;
	}
	return bound;
}

//! A page's records read one slot at a time, in either record form. `row` points into this reader (its
//! CD row or its record view), so the reader outlives every use of it.
struct SlotReader {
	SlotReader(const ScanBindData &data, const RowsetLayout &layout, const Page &page, std::vector<bool> needed_p)
		: data(data),
		  layout(layout),
		  page(page),
		  slots(page.header.slot_count),
		  page_compressed(layout.compression == 2),
		  needed(std::move(needed_p)) {
		if (page_compressed && (page.header.type_flags & 0x80)) {
			ReadPageCompression(page.bytes.data(), page.bytes.size(), page.bytes.size() - 2u * slots,
								data.table.c_str(), page_ci);
		}
	}

	//! The record of `slot` at `offset`: false for one that is no live row (a ghost, a stub, another
	//! record type). `at` is where the row is, or was before it was forwarded.
	bool Read(uint16_t slot, uint16_t offset) {
		at.page = page.header.page_id;
		at.slot = slot;
		page.FirstPlace(slot, at.page, at.slot);
		return layout.compression == 1 || page_compressed ? ReadCompressed(offset) : ReadFixed(slot);
	}

	//! Whether the record carries a version tag: its 14 bytes at the end and the header bit that says so.
	bool Tagged() const {
		return layout.compression != 0 ? (cd.header & CD_VERSION_TAG) != 0 : fixed.HasVersionTag();
	}

	const ScanBindData &data;
	const RowsetLayout &layout;
	const Page &page;
	const uint16_t slots;
	const bool page_compressed;
	std::vector<bool> needed;
	PageCompression page_ci;  // a PAGE page's compression information (spec 086 PR 2)
	CdRecord cd;
	CdRow cd_row;
	RecordView fixed;
	RowRecord row;
	RowLocation at;
	uint32_t record_end = 0;

private:
	bool ReadCompressed(uint16_t offset) {
		if (page_ci.present && offset < page_ci.end) {
			throw FormatError("backup: page " + page.header.page_id.ToString() + " has a record at offset " +
							  std::to_string(offset) + " inside its compression information (to " +
							  std::to_string(page_ci.end) + ")");
		}
		ReadCdRecord(page.bytes.data(), page.bytes.size(), page.bytes.size() - 2u * slots, offset, data.table.c_str(),
					 cd);
		if (cd.kind == CdRecord::Kind::Ghost || cd.kind == CdRecord::Kind::Stub) {
			return false;
		}
		if (cd.kind == CdRecord::Kind::Forwarded) {
			cd.BackPointer(at.page.page, at.page.file, at.slot);
		}
		cd_row.Read(cd, layout, &needed, page_compressed ? &page_ci : nullptr);
		row = RowRecord::Compressed(cd, cd_row);
		record_end = cd.end;
		return true;
	}

	bool ReadFixed(uint16_t slot) {
		fixed = ReadSlot(page.bytes.data(), page.bytes.size(), slots, slot, data.table.c_str());
		if (fixed.Type() != RECORD_PRIMARY && fixed.Type() != RECORD_FORWARDED) {
			return false;
		}
		if (fixed.Type() == RECORD_FORWARDED) {
			at = ForwardedFrom(fixed, layout.table);
		}
		row = RowRecord::Fixed(fixed, layout);
		record_end = fixed.End();
		return true;
	}
};

//! The record's bytes as compared: without a version tag (row versioning adds and rewrites it, the values
//! the same) -- its 14 bytes at the end and the header bit that says it is there.
void ComparedRecordBytes(const SlotReader &reader, uint16_t offset, std::string &bytes) {
	const bool tagged = reader.Tagged();
	const uint32_t record_end = reader.record_end;
	const uint32_t compared_end =
		tagged && record_end >= VERSION_TAG_BYTES ? record_end - VERSION_TAG_BYTES : record_end;
	bytes.assign(reinterpret_cast<const char *>(reader.page.bytes.data()) + offset, compared_end);
	if (tagged && !bytes.empty()) {
		bytes[0] = static_cast<char>(static_cast<uint8_t>(bytes[0]) &
									 ~(reader.layout.compression != 0 ? CD_VERSION_TAG : STATUS_VERSION_TAG));
	}
}

//! The row's values as the scan takes them, its off-row ones left to their digests: what decides
//! whether a row whose record differs is another row. A shrink rewrites the off-row pointers (the
//! values the same; measured, diffs.sql) and drops the bytes of a dropped column as it moves a
//! record (measured on lob_changes.sql: the records of a table whose varchar(max) was dropped lost
//! its variable column; review of #580), and a version tag comes and goes. Per column (dropped
//! ones and the uniquifier, which the _mssql_rid holds, left out), in the layout's order: its
//! column id (two states' layouts differ when the table's columns changed between them: a column
//! copied into a new one and dropped holds the same value under another id) and the value -- off
//! row (its digest compared beside), or its length and bytes, a bit as 0 or 1 from its byte in the
//! record or from its default (a metadata-only ADD COLUMN: the record has none). Only the newer
//! state's columns (`check.Compared`), and only those that hold a value: NULL is none, and so is a
//! default of a column the older state did not have -- a column added between the two, the records
//! unchanged, is no change however the records move (review of #582). An off-row pointer must lie
//! in the compared bytes (`record`, `record_size`): equal records stand for equal pointers (the trees
//! are compared by them). A leading byte: a row whose every compared value is NULL has a form too
//! (empty means "not computed", no check).
void MaskedValues(const SlotReader &reader, const OffRowCheck &check, const uint8_t *record, size_t record_size,
				  uint16_t slot, std::string &masked) {
	const RowsetLayout &layout = reader.layout;
	masked.assign(1, '\1');
	const uint8_t *compared = record + record_size;
	for (size_t k = 0; k < layout.columns.size(); k++) {
		const PhysicalColumn &c = layout.columns[k];
		if (c.Dropped() || c.Uniquifier()) {
			continue;
		}
		const ValueRef v = reader.row.Locate(layout, k);
		if (!HoldsComparedValue(check, c, v)) {
			continue;
		}
		AppendU32(masked, static_cast<uint32_t>(c.rscolid));
		if (v.state == ValueState::OffRow) {
			if (v.data < record || v.data > compared || v.size > static_cast<size_t>(compared - v.data)) {
				throw FormatError("backup: page " + reader.page.header.page_id.ToString() + " slot " +
								  std::to_string(slot) + ": the off-row pointer of " + c.name +
								  " does not lie in its record");
			}
			masked.push_back('\2');
			continue;
		}
		masked.push_back('\1');
		if (c.xtype == XTYPE_BIT && v.size >= 1) {
			masked.push_back(BitIsSet(c, v) ? '\1' : '\0');
			continue;
		}
		AppendU32(masked, v.size);
		masked.append(reinterpret_cast<const char *>(v.data), v.size);
	}
}

//! A PAGE record's bytes are its page's: a symbol of its dictionary, a prefix of its anchor -- the
//! same row on another page (a split, a rebuild) or under another anchor is other bytes, and so is
//! the same row before a rebuild into PAGE. Compared, and digested when it is unpaired, by its
//! values in the uncompressed form instead, as `masked` is built (review of spec 086 PR 2: by the
//! layout's positions, a column added between the states or a default stored by a rebuild made
//! every row of a page an update): per column of the newer state that holds a value (dropped ones
//! and the uniquifier, which the _mssql_rid holds, left out; NULL none, and a default of a column
//! the older state did not have none) its column id and its bytes, a default and a stored value
//! alike; an off-row value by its pointer (a pointer rewritten by a shrink decides by `masked` and
//! the digests, as for any record).
void ValueBytes(const SlotReader &reader, const ValueForm &columns, std::string &bytes) {
	const RowsetLayout &layout = reader.layout;
	bytes.assign(1, '\3');
	for (size_t k = 0; k < layout.columns.size(); k++) {
		const PhysicalColumn &c = layout.columns[k];
		if (c.Dropped() || c.Uniquifier()) {
			continue;
		}
		const ValueRef v = reader.row.Locate(layout, k);
		if (!HoldsComparedValue(columns, c, v)) {
			continue;
		}
		AppendU32(bytes, static_cast<uint32_t>(c.rscolid));
		bytes.push_back(v.state == ValueState::OffRow ? '\2' : '\1');
		if (c.xtype == XTYPE_BIT && v.size >= 1 && v.state != ValueState::OffRow) {
			bytes.push_back(BitIsSet(c, v) ? '\1' : '\0');
			continue;
		}
		AppendU32(bytes, v.size);
		bytes.append(reinterpret_cast<const char *>(v.data), v.size);
	}
}

//! How a rowset lays its records out: its compression, and per physical column what places its value in a record.
//! Two layouts of one form hold one row in one record.
std::string LayoutForm(const RowsetLayout &layout) {
	std::string form(1, static_cast<char>(layout.compression));
	for (const auto &c : layout.columns) {
		AppendU32(form, static_cast<uint32_t>(c.rscolid));
		AppendU32(form, c.status);
		AppendU32(form,
				  static_cast<uint32_t>(static_cast<uint16_t>(c.offset)) | (static_cast<uint32_t>(c.null_bit) << 16));
		AppendU32(form, static_cast<uint32_t>(c.xtype) | (static_cast<uint32_t>(c.length) << 8));
		form.push_back(static_cast<char>(c.precision));
		form.push_back(static_cast<char>(c.scale));
		form.push_back(static_cast<char>(c.bit_position));
	}
	return form;
}

//! Spec 089 PR 1c (review of #823): the form of `side`'s _mssql_rid where it is a unique clustered key in every
//! partition -- the key columns' ids and types, in key order --, else empty: a heap, a non-unique clustered index (its
//! uniquifier), a delta store.
std::string UniqueKeyForm(const std::vector<PartitionCursor> &cursors) {
	std::string form;
	for (size_t i = 0; i < cursors.size(); i++) {
		const auto &c = cursors[i];
		if (!c.layout || c.key.empty() || c.has_uniquifier || c.delta_store) {
			return std::string();
		}
		std::string mine;
		for (size_t k : c.key) {
			const auto &column = c.layout->columns[k];
			AppendU32(mine, static_cast<uint32_t>(column.rscolid));
			AppendU32(mine, static_cast<uint32_t>(column.xtype) | (static_cast<uint32_t>(column.length) << 8));
			mine.push_back(static_cast<char>(column.precision));
			mine.push_back(static_cast<char>(column.scale));
			AppendU32(mine, column.collation);
		}
		if (i == 0) {
			form = std::move(mine);
		} else if (mine != form) {
			return std::string();
		}
	}
	return form;
}

//! The columns rows are compared by value in: `form`'s, else `check`'s lists, else every column.
ValueForm ValueColumns(const ValueForm *form, const OffRowCheck *check) {
	ValueForm columns;
	if (form) {
		columns = *form;
	} else if (check) {
		columns.newer_columns = check->newer_columns;
		columns.older_columns = check->older_columns;
	}
	return columns;
}

//! An off-row value's bytes into a row's digest as they are assembled, its length counted.
class IntoHash : public LobSink {
public:
	explicit IntoHash(BytesHash &hash) : hash_(hash) {}
	void Data(const uint8_t *data, size_t size) override {
		hash_.Update(data, size);
		length += size;
	}
	uint64_t length = 0;

private:
	BytesHash &hash_;
};

//! Spec 089 PR 1c: a row's values as rid_moves pairs them, whatever holds them -- the columns `columns` compares (as
//! every comparison takes them: NULL none, nor the default of a column the older state did not have), in column id
//! order, each its id, its bytes and then their length; a value stored off row assembled into it, so one value is one
//! digest in row or off row; a bit its 0 or 1. A record's form (ROW, PAGE, none), its page and its place, the
//! uniquifier and a dropped column's bytes do not enter it: the same values on any page, in any form, are one digest.
class RowValues {
public:
	RowValues(const RowsetLayout &layout, const ValueForm &columns) : layout_(layout), columns_(columns) {
		for (size_t k = 0; k < layout.columns.size(); k++) {
			if (!layout.columns[k].Dropped() && !layout.columns[k].Uniquifier()) {
				order_.push_back(k);
			}
		}
		std::stable_sort(order_.begin(), order_.end(), [&layout](size_t a, size_t b) {
			return layout.columns[a].rscolid < layout.columns[b].rscolid;
		});
	}

	//! The digest of `row` (read by a reader of this layout), its off-row values read through `fetch` in `units`.
	Digest Of(const RowRecord &row, const LobPageFetch &fetch, const LobUnits &units, BytesHash &hash) const {
		for (size_t k : order_) {
			const PhysicalColumn &c = layout_.columns[k];
			const ValueRef v = row.Locate(layout_, k);
			if (!HoldsComparedValue(columns_, c, v)) {
				continue;
			}
			const int32_t id = c.rscolid;
			hash.Update(&id, sizeof(id));
			uint64_t length = 0;
			if (v.state == ValueState::OffRow) {
				const std::string what = layout_.table + "." + c.name;
				IntoHash sink(hash);
				HashOffRowValue(fetch, ParseOffRowPointer(v.data, v.size, what), units, what, sink);
				length = sink.length;
			} else if (c.xtype == XTYPE_BIT && v.size >= 1) {
				const uint8_t bit = BitIsSet(c, v) ? 1 : 0;
				hash.Update(&bit, 1);
				length = 1;
			} else {
				hash.Update(v.data, v.size);
				length = v.size;
			}
			hash.Update(&length, sizeof(length));
		}
		return hash.Finish();
	}

private:
	const RowsetLayout &layout_;
	const ValueForm &columns_;
	std::vector<size_t> order_;	 // the columns that may hold a value, by column id
};

//! The place a heap's _mssql_rid names (RowId): false for any other.
bool HeapPlace(const std::string &rid, RecordPlace &at) {
	if (rid.size() != 9 || rid[0] != 0) {
		return false;
	}
	const auto *b = reinterpret_cast<const uint8_t *>(rid.data());
	at.page = b[1] | (b[2] << 8) | (b[3] << 16) | (static_cast<uint32_t>(b[4]) << 24);
	at.file = static_cast<uint16_t>(b[5] | (b[6] << 8));
	at.slot = static_cast<uint16_t>(b[7] | (b[8] << 8));
	return true;
}

//! Slot `slot`'s record offset on `page`.
uint16_t SlotOffset(const Page &page, uint16_t slot) {
	const size_t pos = page.bytes.size() - 2 - 2 * static_cast<size_t>(slot);
	return static_cast<uint16_t>(page.bytes[pos] | (page.bytes[pos + 1] << 8));
}

//! The place the stub in `slot` of `page` names, of zeros when it holds none.
RecordPlace StubOf(const Page &page, size_t slot, bool cd) {
	constexpr size_t STUB_BYTES = 9;
	RecordPlace at;
	const size_t slots = page.header.slot_count;
	if (slot >= slots || PAGE_HEADER_SIZE + 2 * slots > page.bytes.size()) {
		return at;
	}
	const size_t offset = SlotOffset(page, static_cast<uint16_t>(slot));
	if (offset < PAGE_HEADER_SIZE || offset + STUB_BYTES > page.bytes.size() - 2 * slots) {
		return at;
	}
	const uint8_t *b = page.bytes.data() + offset;
	if (cd ? ((*b >> 2) & 7) != CD_TYPE_STUB : ((*b >> 1) & 7) != RECORD_FORWARDING_STUB) {
		return at;
	}
	at.page = b[1] | (b[2] << 8) | (b[3] << 16) | (static_cast<uint32_t>(b[4]) << 24);
	at.file = static_cast<uint16_t>(b[5] | (b[6] << 8));
	at.slot = static_cast<uint16_t>(b[7] | (b[8] << 8));
	return at;
}

//! The live rows of `page` (a data page of `cursor`'s unit, read) as the scan finds them: ghosts and
//! stubs skipped, a forwarded record at its place before it moved.
void ReadPageRows(const ScanBindData &data, const PartitionCursor &cursor, const Page &page, std::vector<PageRow> &out,
				  const OffRowCheck *check = nullptr, int32_t only_slot = -1, const std::vector<bool> *skip = nullptr,
				  const ValueForm *form = nullptr) {
	out.clear();
	const RowsetLayout &layout = *cursor.layout;
	const uint16_t slots = page.header.slot_count;
	if (static_cast<size_t>(slots) * 2 + PAGE_HEADER_SIZE > page.bytes.size()) {
		throw FormatError("backup: page " + page.header.page_id.ToString() + " has " + std::to_string(slots) +
						  " slots, more than an 8 KB page holds");
	}
	const bool by_value = layout.compression == 2 || layout.sparse || (form && form->by_value);
	std::vector<bool> needed = NeededColumns(layout, cursor, check != nullptr || by_value);
	const std::vector<uint16_t> &bound = RecordBounds(page, slots);
	SlotReader reader(data, layout, page, std::move(needed));
	const ValueForm columns = ValueColumns(form, check);
	for (uint16_t slot = 0; slot < slots; slot++) {
		if ((only_slot >= 0 && slot != only_slot) || (skip && slot < skip->size() && (*skip)[slot])) {
			continue;
		}
		const uint16_t offset = SlotOffset(page, slot);
		if (offset < PAGE_HEADER_SIZE) {
			continue;  // a freed slot
		}
		if (!reader.Read(slot, offset)) {
			continue;
		}
		if (static_cast<size_t>(offset) + reader.record_end > bound[slot]) {
			throw FormatError("backup: page " + page.header.page_id.ToString() + " has a record at offset " +
							  std::to_string(offset) + " that runs past the next record's start (" +
							  std::to_string(bound[slot]) + ")");
		}
		PageRow r;
		r.slot = slot;
		r.rid = RowId(data, cursor, reader.row, reader.at);
		ComparedRecordBytes(reader, offset, r.bytes);
		if (check) {
			CheckOffRow(layout, reader.row, *check, r);
			MaskedValues(reader, *check, page.bytes.data() + offset, r.bytes.size(), slot, r.masked);
		}
		if (by_value) {
			ValueBytes(reader, columns, r.bytes);
		}
		out.push_back(std::move(r));
	}
}

//! Whether two versions of a page hold the same PAGE compression information (spec 086 PR 2): neither holds
//! one, or both the same bytes. A record the two share unchanged is then the same row.
bool SameCompressionInfo(const Page &a, const Page &b) {
	const bool in_a = (a.header.type_flags & 0x80) != 0, in_b = (b.header.type_flags & 0x80) != 0;
	if (!in_a && !in_b) {
		return true;
	}
	if (in_a != in_b) {
		return false;
	}
	// The record's size: u16 at 3, or at 5 when it holds a dictionary (E23); a wrong one fails the compare.
	auto size_of = [](const Page &p) -> size_t {
		const uint8_t *ci = p.bytes.data() + PAGE_HEADER_SIZE;
		return (ci[0] & 0x04) ? static_cast<size_t>(ci[5] | (ci[6] << 8)) : static_cast<size_t>(ci[3] | (ci[4] << 8));
	};
	const size_t size = size_of(a);
	return size == size_of(b) && PAGE_HEADER_SIZE + size <= PAGE_SIZE &&
		   std::equal(a.bytes.begin() + PAGE_HEADER_SIZE, a.bytes.begin() + PAGE_HEADER_SIZE + size,
					  b.bytes.begin() + PAGE_HEADER_SIZE);
}

uint64_t PageKeyOf(uint16_t file, uint32_t page) {
	return (static_cast<uint64_t>(file) << 32) | page;
}

//! Spec 089 PR 1c (review of #823): which partition of a state lists a page, kept by extent -- an entry per extent a
//! partition lists pages of (its key file << 32 | the extent's first page, the pages listed as bits), so a table's
//! pages cost two bytes or so each, not an entry each. Built from the partitions' page lists (each in page order); a
//! page two partitions list is refused.
class PageOwnerIndex {
public:
	PageOwnerIndex() = default;
	//! `side`'s partitions' pages, but those `skip` marks (the rowsets read whole) -- a page two partitions list
	//! refused first, whichever they are.
	PageOwnerIndex(const ChangeSide &side, const std::vector<bool> *skip) {
		for (size_t i = 0; i < side.cursors.size(); i++) {
			for (const auto &p : *side.cursors[i].pages) {
				const uint64_t key = PageKeyOf(p.file, p.page & ~uint32_t(7));
				const uint8_t bit = static_cast<uint8_t>(1u << (p.page & 7u));
				if (!entries_.empty() && entries_.back().key == key && entries_.back().partition == i) {
					if (entries_.back().mask & bit) {
						throw FormatError("backup: page " + p.ToString() + " of " + side.data.schema + "." +
										  side.data.table + " is listed twice by its partition's IAM chain");
					}
					entries_.back().mask |= bit;
				} else {
					entries_.push_back(Entry{key, static_cast<uint32_t>(i), bit});
				}
			}
		}
		std::sort(entries_.begin(), entries_.end());
		for (size_t i = 0; i < entries_.size();) {
			uint8_t seen = 0;
			size_t j = i;
			for (; j < entries_.size() && entries_[j].key == entries_[i].key; j++) {
				const uint8_t twice = seen & entries_[j].mask;
				if (twice) {
					uint32_t at = 0;
					while (!(twice & (1u << at))) {
						at++;
					}
					throw FormatError("backup: page " + std::to_string(entries_[j].key >> 32) + ":" +
									  std::to_string((entries_[j].key & 0xFFFFFFFFu) + at) + " of " + side.data.schema +
									  "." + side.data.table + " is listed by two of its partitions' IAM chains");
				}
				seen |= entries_[j].mask;
			}
			i = j;
		}
		if (skip) {
			entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
										  [skip](const Entry &e) { return (*skip)[e.partition]; }),
						   entries_.end());
		}
		entries_.shrink_to_fit();
	}

	//! The partition that lists `page`, or -1.
	int64_t Find(uint16_t file, uint32_t page) const {
		const Entry probe{PageKeyOf(file, page & ~uint32_t(7)), 0, 0};
		const uint8_t bit = static_cast<uint8_t>(1u << (page & 7u));
		for (auto it = std::lower_bound(entries_.begin(), entries_.end(), probe);
			 it != entries_.end() && it->key == probe.key; ++it) {
			if (it->mask & bit) {
				return it->partition;
			}
		}
		return -1;
	}

	size_t Bytes() const {
		return entries_.capacity() * sizeof(Entry);
	}

private:
	struct Entry {
		uint64_t key;
		uint32_t partition;
		uint8_t mask;
		bool operator<(const Entry &other) const {
			return key != other.key ? key < other.key : partition < other.partition;
		}
	};
	std::vector<Entry> entries_;
};

//! The table's LOB / row-overflow pages written since the older state (`changed` the page filter, then
//! their LSNs). Measured (lob_changes.sql): a change to a value stored off row rewrites LOB pages only,
//! the data row's page and LSN untouched -- the data pages alone would miss it, so a row whose value tree
//! touches one of these is compared by its values too.
std::vector<uint64_t> ChangedOffRowPages(const ChangeSide &now, const std::function<bool(const PagePointer &)> &changed,
										 const Lsn &watermark) {
	std::vector<uint64_t> pages;				// PageKeyOf, sorted
	const PageStore &store = now.data.Store();	// the recovered state's under recovery (spec 089 D2)
	Page page;
	// A clustered columnstore's: its delta stores' only (spec 089 PR 1d) -- its columnstore rowset's LOB unit holds its
	// segments and dictionaries, and the blob containers of a delta store's longer (max) values: a changed value is a
	// new container and a new pointer in its row (an UPDATE there deletes the row and inserts another), so the data
	// pages show it.
	std::set<uint64_t> off_row;
	for (const auto &c : now.cursors) {
		off_row.insert(c.off_row.lob);
		off_row.insert(c.off_row.row_overflow);
	}
	for (const auto &u : now.data.entry->units) {
		if (u.unit.type != 2 && u.unit.type != 3) {
			continue;
		}
		if (now.columnstore && !off_row.count(u.unit.auid)) {
			continue;
		}
		if (!u.unit.first_iam.IsNull() && store.LeftOut(static_cast<uint16_t>(u.unit.first_iam.file))) {
			continue;  // spec 101 E11: not in the backup
		}
		for (const auto &p : UnitPages(store, u.unit)) {
			if (!changed(p)) {
				continue;
			}
			// An IAM chain lists its extents whole: a page of one that is not live holds nothing.
			if (!store.Read(p.file, p.page, page)) {
				continue;
			}
			if (watermark <= page.header.lsn) {	 // not below it: possibly written since (spec 089 D2)
				pages.push_back(PageKeyOf(p.file, p.page));
			}
		}
	}
	std::sort(pages.begin(), pages.end());
	pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
	return pages;
}

void AddChange(std::vector<ChangeItem> &items, bool old_side, size_t partition, const PagePointer &page,
			   const PageRow &row, ChangeKind kind) {
	ChangeItem item;
	item.old_side = old_side;
	item.partition = partition;
	item.page = page;
	item.slot = row.slot;
	item.kind = kind;
	items.push_back(std::move(item));
}

//! A row left unpaired on its page, as kept to pair across the table: where it lies (it is read again from
//! there) and digests of what it holds, not its bytes. Under rid_moves (spec 089 PR 1c) `record` is the digest of its
//! values (RowValues), and the others are not kept.
struct LoneRow {
	ChangeItem item;
	std::string rid;
	Digest record;
	bool has_masked = false;  // a table with values stored off row: the digest of its values but the off-row ones
	Digest masked;
	bool touches = false;  // its value trees touch a changed LOB page: `values` are its values' digests
	std::vector<ValueDigest> values;
};

//! DuckDB's radix partitions, a partition's allocator released once it is taken (the allocators are shared by
//! every task's partitions, so moving a collection out frees none of its blocks).
class ReleasablePartitions : public RadixPartitionedColumnData {
public:
	ReleasablePartitions(ClientContext &context, vector<LogicalType> types, idx_t radix_bits)
		: RadixPartitionedColumnData(context, std::move(types), radix_bits, 0) {}
	void Release(idx_t i) {
		if (i < partitions.size()) {
			partitions[i].reset();
		}
		if (i < allocators->allocators.size()) {
			allocators->allocators[i].reset();
		}
	}
};

//! The rows left unpaired, every unit's, in partitions by a hash of _mssql_rid -- or, `by_value` (rid_moves, spec 089
//! PR 1c), of the digest of their values (`record`) and _mssql_rid, so a value's rows spread over the partitions as
//! rids do (review of #823) and a row both states hold unchanged at one rid meets its other version: DuckDB's own
//! partitioned collections (its hash join's), in buffers DuckDB evicts to its temp_directory past memory_limit. The
//! pairing takes one partition at a time.
class LoneRows {
public:
	LoneRows(ClientContext &context, idx_t radix_bits, CollectMemory &memory, bool by_value = false)
		: radix_bits_(radix_bits),
		  by_value_(by_value),
		  data_(make_uniq<ReleasablePartitions>(context, Types(), radix_bits)),
		  memory_(memory) {}

	idx_t Partitions() const {
		return RadixPartitioning::NumberOfPartitions(radix_bits_);
	}

	//! The rows held, every partition's (once every unit is handed in).
	uint64_t Count() {
		uint64_t count = 0;
		for (auto &part : data_->GetPartitions()) {
			count += part ? part->Count() : 0;
		}
		return count;
	}

	//! A task's own partitions, appended to over its units and put with the others' when it is done (so
	//! a partition's chunks are filled, not cut at every unit).
	struct Appender {
		unique_ptr<PartitionedColumnData> data;
		unique_ptr<PartitionedColumnDataAppendState> state;	 // pins a chunk's blocks of each partition
		DataChunk chunk;
	};

	//! A unit's rows, into the task's own partitions.
	void Add(Appender &appender, const std::vector<LoneRow> &rows) {
		if (rows.empty()) {
			return;
		}
		if (!appender.data) {
			appender.data = data_->CreateShared();
			appender.state = make_uniq<PartitionedColumnDataAppendState>();
			appender.data->InitializeAppendState(*appender.state);
			appender.chunk.Initialize(Allocator::DefaultAllocator(), Types());
		}
		for (size_t from = 0; from < rows.size(); from += STANDARD_VECTOR_SIZE) {
			const idx_t count = std::min<idx_t>(STANDARD_VECTOR_SIZE, rows.size() - from);
			DataChunk &chunk = appender.chunk;
			chunk.Reset();
			auto *hash = FlatVector::GetDataMutable<hash_t>(chunk.data[0]);
			auto *rid = FlatVector::GetDataMutable<string_t>(chunk.data[1]);
			auto *old_side = FlatVector::GetDataMutable<bool>(chunk.data[2]);
			auto *partition = FlatVector::GetDataMutable<uint32_t>(chunk.data[3]);
			auto *file = FlatVector::GetDataMutable<uint16_t>(chunk.data[4]);
			auto *page = FlatVector::GetDataMutable<uint32_t>(chunk.data[5]);
			auto *slot = FlatVector::GetDataMutable<uint32_t>(chunk.data[6]);
			auto *record = FlatVector::GetDataMutable<uhugeint_t>(chunk.data[7]);
			auto *masked = FlatVector::GetDataMutable<uhugeint_t>(chunk.data[8]);
			auto &masked_valid = FlatVector::ValidityMutable(chunk.data[8]);
			auto *touches = FlatVector::GetDataMutable<bool>(chunk.data[9]);
			auto *values = FlatVector::GetDataMutable<string_t>(chunk.data[10]);
			auto *work = FlatVector::GetDataMutable<uint64_t>(chunk.data[11]);
			for (idx_t k = 0; k < count; k++) {
				const LoneRow &r = rows[from + k];
				// Under rid_moves by (values, rid): a value's rows spread over the partitions as rids do, however many
				// share it, and a row both states hold unchanged lands in one partition (DropUnchanged).
				hash[k] = by_value_ ? CombineHash(
										  Hash(reinterpret_cast<const char *>(r.record.bytes), sizeof(r.record.bytes)),
										  Hash(r.rid.data(), r.rid.size()))
									: Hash(r.rid.data(), r.rid.size());
				rid[k] = StringVector::AddStringOrBlob(chunk.data[1], r.rid);
				old_side[k] = r.item.old_side;
				partition[k] = static_cast<uint32_t>(r.item.partition);
				file[k] = r.item.page.file;
				page[k] = r.item.page.page;
				slot[k] = r.item.slot;
				// A digest as 16 fixed bytes, no string heap (review of #823: what a spilled row costs).
				std::memcpy(&record[k], r.record.bytes, sizeof(r.record.bytes));
				if (r.has_masked) {
					std::memcpy(&masked[k], r.masked.bytes, sizeof(r.masked.bytes));
				} else {
					masked_valid.SetInvalid(k);
				}
				touches[k] = r.touches;
				std::string encoded;
				for (const auto &v : r.values) {
					encoded.append(reinterpret_cast<const char *>(v.digest.bytes), sizeof(v.digest.bytes));
					encoded.append(reinterpret_cast<const char *>(&v.length), sizeof(v.length));
				}
				values[k] = StringVector::AddStringOrBlob(chunk.data[10], encoded);
				work[k] = r.item.work;
			}
			chunk.SetChildCardinality(count);
			appender.data->Append(*appender.state, chunk);
		}
	}

	//! A task's partitions, put with every other task's (any task, at once).
	void Finish(Appender &appender) {
		if (!appender.data) {
			return;
		}
		appender.data->FlushAppendState(*appender.state);
		data_->Combine(*appender.data);
		appender.state.reset();
		appender.data.reset();
		appender.chunk.Destroy();
	}

	//! Partition `i`'s rows, taken out (once every unit is handed in) and its blocks freed; `bytes` what
	//! they hold out of DuckDB's buffers, as rows and in a map by rid, reserved before they are built.
	std::vector<LoneRow> Take(idx_t i, uint64_t &bytes) {
		std::vector<LoneRow> rows;
		bytes = 0;
		auto &partitions = data_->GetPartitions();
		if (i >= partitions.size() || !partitions[i]) {
			return rows;
		}
		auto part = std::move(partitions[i]);
		bytes = part->Count() * (sizeof(LoneRow) + 96);
		memory_.Add(bytes);
		rows.reserve(part->Count());
		for (auto &chunk : part->Chunks()) {
			const auto *rid = FlatVector::GetData<string_t>(chunk.data[1]);
			const auto *old_side = FlatVector::GetData<bool>(chunk.data[2]);
			const auto *partition = FlatVector::GetData<uint32_t>(chunk.data[3]);
			const auto *file = FlatVector::GetData<uint16_t>(chunk.data[4]);
			const auto *page = FlatVector::GetData<uint32_t>(chunk.data[5]);
			const auto *slot = FlatVector::GetData<uint32_t>(chunk.data[6]);
			const auto *record = FlatVector::GetData<uhugeint_t>(chunk.data[7]);
			const auto *masked = FlatVector::GetData<uhugeint_t>(chunk.data[8]);
			const auto &masked_valid = FlatVector::Validity(chunk.data[8]);
			const auto *touches = FlatVector::GetData<bool>(chunk.data[9]);
			const auto *values = FlatVector::GetData<string_t>(chunk.data[10]);
			const auto *work = FlatVector::GetData<uint64_t>(chunk.data[11]);
			for (idx_t k = 0; k < chunk.size(); k++) {
				LoneRow r;
				r.item.work = work[k];
				r.rid = rid[k].GetString();
				r.item.old_side = old_side[k];
				r.item.partition = partition[k];
				r.item.page.file = file[k];
				r.item.page.page = page[k];
				r.item.slot = slot[k];
				std::memcpy(r.record.bytes, &record[k], sizeof(r.record.bytes));
				r.has_masked = masked_valid.RowIsValid(k);
				if (r.has_masked) {
					std::memcpy(r.masked.bytes, &masked[k], sizeof(r.masked.bytes));
				}
				r.touches = touches[k];
				const char *v = values[k].GetData();
				const size_t entry = sizeof(Digest::bytes) + sizeof(uint64_t);
				for (size_t at = 0; at + entry <= values[k].GetSize(); at += entry) {
					ValueDigest d;
					std::memcpy(d.digest.bytes, v + at, sizeof(d.digest.bytes));
					std::memcpy(&d.length, v + at + sizeof(d.digest.bytes), sizeof(d.length));
					r.values.push_back(d);
				}
				const uint64_t more = 2 * r.rid.size() + r.values.size() * sizeof(ValueDigest);
				memory_.Add(more);
				bytes += more;
				rows.push_back(std::move(r));
			}
		}
		part.reset();
		data_->Release(i);
		return rows;
	}

private:
	static vector<LogicalType> Types() {
		return {LogicalType::HASH,		LogicalType::BLOB,	   LogicalType::BOOLEAN,  LogicalType::UINTEGER,
				LogicalType::USMALLINT, LogicalType::UINTEGER, LogicalType::UINTEGER, LogicalType::UHUGEINT,
				LogicalType::UHUGEINT,	LogicalType::BOOLEAN,  LogicalType::BLOB,	  LogicalType::UBIGINT};
	}

	idx_t radix_bits_;
	bool by_value_;
	unique_ptr<ReleasablePartitions> data_;
	CollectMemory &memory_;
};

//! The rows that moved, once paired, in partitions by their page's place (ChangeItem::work, in the work list's
//! page order: a partition is a run of pages), DuckDB's partitioned collections again, evicted to its
//! temp_directory past memory_limit. Returned a partition at a time, sorted by place (KeepListed), so a page is
//! read once for its rows: in the pairing's partitions (by rid) every page holding a moved row was read again
//! for each of them (a rebuild's 16 times; in a compressed differential its block decoded again).
class PlacedChanges {
public:
	PlacedChanges(ClientContext &context, idx_t radix_bits, uint64_t works, CollectMemory &memory)
		: radix_bits_(radix_bits),
		  works_(std::max<uint64_t>(works, 1)),
		  data_(make_uniq<ReleasablePartitions>(context, Types(), radix_bits)),
		  memory_(memory) {
		appending_ = data_->CreateShared();
		state_ = make_uniq<PartitionedColumnDataAppendState>();
		appending_->InitializeAppendState(*state_);
		chunk_.Initialize(Allocator::DefaultAllocator(), Types());
	}

	idx_t Partitions() const {
		return RadixPartitioning::NumberOfPartitions(radix_bits_);
	}

	//! Paired items, from one task (the pairing's). (Items a unit pairs on its own pages are returned with the
	//! unit's and never come here: their `work` is not set.)
	void Append(const std::vector<ChangeItem> &items) {
		const uint64_t partitions = Partitions();
		const idx_t shift = RadixPartitioning::Shift(radix_bits_);
		for (size_t from = 0; from < items.size(); from += STANDARD_VECTOR_SIZE) {
			const idx_t count = std::min<idx_t>(STANDARD_VECTOR_SIZE, items.size() - from);
			chunk_.Reset();
			auto *hash = FlatVector::GetDataMutable<hash_t>(chunk_.data[0]);
			auto *old_side = FlatVector::GetDataMutable<bool>(chunk_.data[1]);
			auto *partition = FlatVector::GetDataMutable<uint64_t>(chunk_.data[2]);
			auto *file = FlatVector::GetDataMutable<uint16_t>(chunk_.data[3]);
			auto *page = FlatVector::GetDataMutable<uint32_t>(chunk_.data[4]);
			auto *slot = FlatVector::GetDataMutable<uint32_t>(chunk_.data[5]);
			auto *kind = FlatVector::GetDataMutable<uint8_t>(chunk_.data[6]);
			auto *work = FlatVector::GetDataMutable<uint64_t>(chunk_.data[7]);
			auto *cause = FlatVector::GetDataMutable<uint8_t>(chunk_.data[8]);
			auto *old_rid = FlatVector::GetDataMutable<string_t>(chunk_.data[9]);
			auto &old_rid_valid = FlatVector::ValidityMutable(chunk_.data[9]);
			for (idx_t k = 0; k < count; k++) {
				const ChangeItem &item = items[from + k];
				// The partition is the hash's radix bits: a run of the work list each.
				const uint64_t at = std::min<uint64_t>(partitions - 1, item.work * partitions / works_);
				hash[k] = static_cast<hash_t>(at) << shift;
				old_side[k] = item.old_side;
				partition[k] = item.partition;
				file[k] = item.page.file;
				page[k] = item.page.page;
				slot[k] = item.slot;
				kind[k] = static_cast<uint8_t>(item.kind);
				work[k] = item.work;
				cause[k] = static_cast<uint8_t>(item.cause);
				if (item.old_rid.empty()) {
					old_rid_valid.SetInvalid(k);
				} else {
					old_rid[k] = StringVector::AddStringOrBlob(chunk_.data[9], item.old_rid);
				}
			}
			chunk_.SetChildCardinality(count);
			appending_->Append(*state_, chunk_);
		}
	}

	//! Every item appended.
	void Finish() {
		appending_->FlushAppendState(*state_);
		data_->Combine(*appending_);
		state_.reset();	 // its pinned blocks, every partition's
		appending_.reset();
		chunk_.Reset();	 // reused for the scans
	}

	//! The next items, at most `most`, a partition at a time: a partition larger than that (its moved rows on few
	//! pages) in pieces, each its own list (its pages read once a piece). `bytes` what they hold out of DuckDB's
	//! buffers, reserved as they are built; false when every partition is returned.
	bool TakeNext(size_t most, std::vector<ChangeItem> &items, uint64_t &bytes) {
		items.clear();
		bytes = 0;
		auto &partitions = data_->GetPartitions();
		while (items.size() < most) {
			if (!current_) {
				if (next_ >= partitions.size()) {
					break;
				}
				current_index_ = next_++;
				current_ = std::move(partitions[current_index_]);
				if (!current_) {
					continue;
				}
				current_->InitializeScan(scan_);
			}
			if (!current_->Scan(scan_, chunk_)) {
				current_.reset();
				data_->Release(current_index_);
				if (!items.empty()) {
					break;	// a list of one partition
				}
				continue;
			}
			uint64_t more = chunk_.size() * sizeof(ChangeItem);
			const auto *old_rid = FlatVector::GetData<string_t>(chunk_.data[9]);
			const auto &old_rid_valid = FlatVector::Validity(chunk_.data[9]);
			for (idx_t k = 0; k < chunk_.size(); k++) {
				more += old_rid_valid.RowIsValid(k) ? old_rid[k].GetSize() : 0;
			}
			memory_.Add(more);
			bytes += more;
			const auto *old_side = FlatVector::GetData<bool>(chunk_.data[1]);
			const auto *partition = FlatVector::GetData<uint64_t>(chunk_.data[2]);
			const auto *file = FlatVector::GetData<uint16_t>(chunk_.data[3]);
			const auto *page = FlatVector::GetData<uint32_t>(chunk_.data[4]);
			const auto *slot = FlatVector::GetData<uint32_t>(chunk_.data[5]);
			const auto *kind = FlatVector::GetData<uint8_t>(chunk_.data[6]);
			const auto *work = FlatVector::GetData<uint64_t>(chunk_.data[7]);
			const auto *cause = FlatVector::GetData<uint8_t>(chunk_.data[8]);
			for (idx_t k = 0; k < chunk_.size(); k++) {
				ChangeItem item;
				item.old_side = old_side[k];
				item.partition = partition[k];
				item.page.file = file[k];
				item.page.page = page[k];
				item.slot = slot[k];
				item.kind = static_cast<ChangeKind>(kind[k]);
				item.work = work[k];
				item.cause = static_cast<ChangeCause>(cause[k]);
				if (old_rid_valid.RowIsValid(k)) {
					item.old_rid = old_rid[k].GetString();
				}
				items.push_back(std::move(item));
			}
		}
		return !items.empty();
	}

private:
	static vector<LogicalType> Types() {
		return {LogicalType::HASH,	   LogicalType::BOOLEAN,  LogicalType::UBIGINT,	 LogicalType::USMALLINT,
				LogicalType::UINTEGER, LogicalType::UINTEGER, LogicalType::UTINYINT, LogicalType::UBIGINT,
				LogicalType::UTINYINT, LogicalType::BLOB};
	}

	idx_t radix_bits_;
	uint64_t works_;
	unique_ptr<ReleasablePartitions> data_;
	unique_ptr<PartitionedColumnData> appending_;  // the pairing's own partitions, put in data_ at Finish
	unique_ptr<PartitionedColumnDataAppendState> state_;
	DataChunk chunk_;  // appended from, then scanned into
	// The partition being returned (TakeNext).
	unique_ptr<ColumnDataCollection> current_;
	ColumnDataScanState scan_;
	idx_t current_index_ = 0;
	idx_t next_ = 0;
	CollectMemory &memory_;
};

//! Spec 089 PR 1c (review of #823): one state's rows the value pairing's first pass left, sorted by (the digest of
//! their values, _mssql_rid) through DuckDB's sort -- external past the operator budget, its runs in the buffer
//! manager's blocks, evicted to temp_directory --, then read back in that order a chunk at a time. No value's rows are
//! held at once: a heap of a million identical rows rebuilt is two sorted streams, paired as they are read.
class SortedRows {
public:
	//! A row as read back: where it lies and what pairs it.
	struct Row {
		Digest digest;
		std::string rid;
		ChangeItem item;
	};

	SortedRows(ClientContext &context, bool old_side)
		: old_side_(old_side), thread_(context), execution_(context, thread_, nullptr) {
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
							make_uniq<BoundReferenceExpression>(LogicalType::BLOB, 0ULL));
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
							make_uniq<BoundReferenceExpression>(LogicalType::BLOB, 1ULL));
		sort_ = make_uniq<Sort>(context, orders, Types(), vector<idx_t>());
		sink_ = sort_->GetGlobalSinkState(context);
		local_sink_ = sort_->GetLocalSinkState(execution_);
		chunk_.Initialize(Allocator::Get(context), Types());
	}

	//! One row, sunk once a chunk is full.
	void Add(const LoneRow &r) {
		const idx_t k = chunk_.size();
		FlatVector::GetDataMutable<string_t>(chunk_.data[0])[k] = StringVector::AddStringOrBlob(
			chunk_.data[0], string_t(reinterpret_cast<const char *>(r.record.bytes), sizeof(r.record.bytes)));
		FlatVector::GetDataMutable<string_t>(chunk_.data[1])[k] = StringVector::AddStringOrBlob(chunk_.data[1], r.rid);
		FlatVector::GetDataMutable<uint64_t>(chunk_.data[2])[k] = r.item.partition;
		FlatVector::GetDataMutable<uint16_t>(chunk_.data[3])[k] = r.item.page.file;
		FlatVector::GetDataMutable<uint32_t>(chunk_.data[4])[k] = r.item.page.page;
		FlatVector::GetDataMutable<uint32_t>(chunk_.data[5])[k] = r.item.slot;
		FlatVector::GetDataMutable<uint64_t>(chunk_.data[6])[k] = r.item.work;
		chunk_.SetChildCardinality(k + 1);
		if (chunk_.size() == STANDARD_VECTOR_SIZE) {
			Sink();
		}
	}

	//! Every row added: sorted, to be read (Next).
	void Finish() {
		Sink();
		InterruptState interrupt;
		OperatorSinkCombineInput combine{*sink_, *local_sink_, interrupt};
		sort_->Combine(execution_, combine);
		local_sink_.reset();
		if (sunk_ == 0) {
			return;
		}
		OperatorSinkFinalizeInput finalize{*sink_, interrupt};
		CheckInterrupt();
		sort_->Finalize(execution_.client, finalize);
		CheckInterrupt();
		source_ = sort_->GetGlobalSourceState(execution_.client, *sink_);
		local_source_ = sort_->GetLocalSourceState(execution_, *source_);
		chunk_.Reset();
		read_ = 0;
	}

	//! The next row in (digest, _mssql_rid) order; false after the last.
	bool Next(Row &out) {
		while (read_ >= chunk_.size()) {
			if (!source_ || finished_) {
				return false;
			}
			chunk_.Reset();
			read_ = 0;
			CheckInterrupt();
			InterruptState interrupt;
			OperatorSourceInput input{*source_, *local_source_, interrupt};
			const SourceResultType result = sort_->GetData(execution_, chunk_, input);
			if (result == SourceResultType::BLOCKED) {
				// Run outside a pipeline, nothing would wake it: never so at the pin (SortedRunMerger::GetData).
				throw InternalException("mssql backup: the sort of the changed rows by value blocked");
			}
			finished_ = result == SourceResultType::FINISHED;
		}
		const idx_t k = read_++;
		const string_t digest = FlatVector::GetData<string_t>(chunk_.data[0])[k];
		std::memcpy(out.digest.bytes, digest.GetData(), sizeof(out.digest.bytes));
		out.rid = FlatVector::GetData<string_t>(chunk_.data[1])[k].GetString();
		out.item = ChangeItem();
		out.item.old_side = old_side_;
		out.item.partition = FlatVector::GetData<uint64_t>(chunk_.data[2])[k];
		out.item.page.file = FlatVector::GetData<uint16_t>(chunk_.data[3])[k];
		out.item.page.page = FlatVector::GetData<uint32_t>(chunk_.data[4])[k];
		out.item.slot = FlatVector::GetData<uint32_t>(chunk_.data[5])[k];
		out.item.work = FlatVector::GetData<uint64_t>(chunk_.data[6])[k];
		return true;
	}

private:
	static vector<LogicalType> Types() {
		return {LogicalType::BLOB,	   LogicalType::BLOB,	  LogicalType::UBIGINT, LogicalType::USMALLINT,
				LogicalType::UINTEGER, LogicalType::UINTEGER, LogicalType::UBIGINT};
	}

	void CheckInterrupt() {
		if (execution_.client.IsInterrupted()) {
			throw InterruptException();
		}
	}

	void Sink() {
		if (chunk_.size() == 0) {
			return;
		}
		InterruptState interrupt;
		OperatorSinkInput input{*sink_, *local_sink_, interrupt};
		sort_->Sink(execution_, chunk_, input);
		sunk_ += chunk_.size();
		chunk_.Reset();
	}

	bool old_side_;
	ThreadContext thread_;
	ExecutionContext execution_;
	unique_ptr<Sort> sort_;
	unique_ptr<GlobalSinkState> sink_;
	unique_ptr<LocalSinkState> local_sink_;
	unique_ptr<GlobalSourceState> source_;
	unique_ptr<LocalSourceState> local_source_;
	DataChunk chunk_;  // added to, then read back into
	idx_t read_ = 0;
	uint64_t sunk_ = 0;
	bool finished_ = false;
};

}  // namespace

ChangeSide MakeSide(ClientContext &context, const std::shared_ptr<OpenedCatalog> &catalog, const CatalogTable &entry,
					const std::shared_ptr<const RecoveredBackup> &stage,
					const std::shared_ptr<const RecoveredTable> &table, const std::set<uint64_t> &left_out) {
	ChangeSide side;
	side.data.catalog = catalog;
	side.data.entry = &entry;
	side.data.schema = entry.schema_name;
	side.data.table = entry.name;
	if (stage) {
		// Before the cursors: a recovered unit's pages are listed through the recovered store (ListUnitPages).
		side.data.recovery = true;
		side.data.stage = stage;
		side.data.table_recovery = table;
		side.data.recovered = true;
	}
	if (entry.memory_optimized) {
		return side;  // no page's: OpenInMemoryStep
	}
	if (entry.shape == TableShape::Columnstore) {
		AddColumnstoreSide(context, side, left_out);  // spec 089 PR 1d
		return side;
	}
	for (const auto &p : entry.partitions) {
		if (!left_out.count(p.rowset_id)) {
			side.cursors.push_back(BuildPartition(side.data, p));
		}
	}
	return side;
}

std::set<uint64_t> RowsetsNotCompared(const CatalogTable &new_table, const CatalogTable *old_table) {
	std::set<uint64_t> out;
	std::set<uint64_t> of[2];
	const CatalogTable *tables[2] = {&new_table, old_table};
	for (int i = 0; i < 2; i++) {
		if (!tables[i]) {
			continue;
		}
		for (const auto &p : tables[i]->partitions) {
			of[i].insert(p.rowset_id);
			if (!p.left_out.empty()) {
				out.insert(p.rowset_id);
			}
		}
	}
	if (old_table && !out.empty()) {
		std::set_symmetric_difference(of[0].begin(), of[0].end(), of[1].begin(), of[1].end(),
									  std::inserter(out, out.end()));
	}
	return out;
}

bool RowsMayCrossLeftOut(const PageStore &new_store, const CatalogTable &new_table, const PageStore *old_store,
						 const CatalogTable *old_table, const std::set<uint64_t> &left_out) {
	if (!old_table || !old_store || left_out.empty()) {
		return false;  // no partition is left out, or the newer state's rows are listed alone
	}
	size_t same = 0;
	for (const auto &p : new_table.partitions) {
		if (p.left_out.empty()) {
			continue;
		}
		for (const auto &o : old_table->partitions) {
			if (o.rowset_id != p.rowset_id || o.left_out.empty()) {
				continue;
			}
			const auto *now = new_store.LeftOutOfFilegroup(static_cast<uint32_t>(p.filegroup_id));
			const auto *before = old_store->LeftOutOfFilegroup(static_cast<uint32_t>(o.filegroup_id));
			same += now && before && !now->read_only_lsn.IsZero() && now->read_only_lsn <= before->read_only_lsn &&
							before->read_only_lsn <= now->read_only_lsn
						? 1
						: 0;
		}
	}
	return same < left_out.size();
}

std::string UnknownLeftOut(const PageStore &new_store, const CatalogTable &new_table, const PageStore *old_store,
						   const CatalogTable *old_table) {
	std::map<uint64_t, const AllocationMap::LeftOutFile *> older;  // by unit
	if (old_table && old_store) {
		for (const auto &u : old_table->units) {
			const auto *file = u.index_id <= 1 ? LeftOutFileOf(*old_store, u.unit) : nullptr;
			if (file) {
				older[u.unit.auid] = file;
			}
		}
	}
	for (const auto &u : new_table.units) {
		const auto *now = u.index_id <= 1 ? LeftOutFileOf(new_store, u.unit) : nullptr;
		if (!now) {
			continue;
		}
		auto before = older.find(u.unit.auid);
		if (before == older.end() || now->read_only_lsn.IsZero() ||
			!(now->read_only_lsn <= before->second->read_only_lsn &&
			  before->second->read_only_lsn <= now->read_only_lsn)) {
			return now->name;
		}
		older.erase(before);
	}
	return older.empty() ? "" : older.begin()->second->name;  // one the newer state carries, or has no more
}

//! Where a state has a heap's row first at `home`, by the stub there, which the two states have otherwise.
struct HeapMove {
	RecordPlace home, at;
	bool old_side = false;
};

//! What a task found on a unit's pages.
struct CollectTask {
	size_t work = 0;  // the page of the work list it reads
	std::vector<ChangeItem> items;
	std::vector<LoneRow> lone;	  // the rows left unpaired on a unit's pages
	LoneRows::Appender appender;  // all its units' rows left unpaired
	BytesHash hash;
	// Its buffers, reused page to page.
	Page page, old_page;
	std::vector<PageRow> rows, old_rows;
	std::vector<bool> old_same, new_same;
	LobNodePages node_pages;
	std::vector<HeapMove> moves;					 // the page's (NoteMoves)
	std::unordered_map<uint64_t, bool> passed_over;	 // PassedOver's answers, by PageKeyOf
	//! Spec 089 PR 1d: a columnstore's rows staged for their digests (ColumnstoreDigests), a side each, and the
	//! digests' buffers.
	std::unique_ptr<RecordStager> stagers[2];
	DataChunk staged[2];
	std::shared_ptr<ColumnstoreDigests::Scratch> digest_scratch;
	std::vector<Digest> full, common;
	std::vector<std::string> keys;
};

namespace {

//! What a page of the collection is read for.
enum class WorkKind : uint8_t {
	Compare,	// a newer state's page, with its older version
	OldOnly,	// an older state's page the newer table no longer has (freed, moved by a shrink): its rows to pair
	InsertAll,	// a newer state's page whose rows are all inserted (a table created or reloaded, a truncated rowset's)
	DeleteAll,	// an older state's page of a rowset read whole (spec 089 PR 1c): its rows all deleted, `cause` why
};

//! A page of the collection: of the newer state's table, or one of the older state's the newer table no
//! longer has (freed, moved by a shrink), or of a rowset read whole.
struct CollectWork {
	WorkKind kind = WorkKind::Compare;
	ChangeCause cause = ChangeCause::None;
	size_t partition = 0;
	PagePointer page;
};

}  // namespace

//! The changes of the table between the two states (DQ-47). Built at InitGlobal; its pages are claimed a
//! unit at a time by DuckDB's tasks of the call (`CollectUnit`, inside a BindFiles of both states), as the
//! scan's are, and each unit's changes returned by its task; the last task to find no unit left pairs
//! what every unit left (`PairPartition`). Each newer-state page written past the older state's watermark (spec 089 D2)
//! (one the differential holds, when it lies over the older state's full) is read with its older version,
//! the records both hold unchanged at one offset skipped (the same bytes: one row, unchanged) and the
//! others paired by _mssql_rid; the older state's pages the newer table no longer has give their rows; a
//! row left unpaired on one page (moved, a page split) is paired across the table at the end.
class ChangeCollector::Impl {
public:
	Impl(ClientContext &context, const TableChangesBindData &data, const ChangeSide &now, const ChangeSide *before,
		 const WholeRowsets &whole, CollectMemory &memory, bool sha256, std::shared_ptr<const WrittenPages> written)
		: context_(context),
		  data_(data),
		  written_(std::move(written)),
		  now_(now),
		  before_(before),
		  memory_(memory),
		  new_store_(now.data.Store()),
		  name_(data.schema + "." + data.table),
		  sha256_(sha256) {
		new_fetch_ = FetchOf(new_store_);
		if (now.in_memory) {
			PairInMemory(context);
			return;
		}
		if (now.columnstore) {
			// Spec 089 PR 1d: a columnstore's compressed changes, a job a rowgroup (its delta stores are the cursors).
			compressed_ = make_uniq<CompressedChanges>(context, now, before, whole);
		}
		if (!before) {
			// Every page of the newer state's partitions, each row inserted.
			for (size_t i = 0; i < now.cursors.size(); i++) {
				AddSegment(false, i, WorkKind::InsertAll, ChangeCause::None);
			}
			return;
		}
		old_store_ = &before->data.Store();
		old_fetch_ = FetchOf(*old_store_);
		if ((now.data.entry && now.data.entry->rows_left_out) ||
			(before->data.entry && before->data.entry->rows_left_out)) {
			new_hash_fetch_ = HashFetchOf(new_fetch_, *old_store_);
			old_hash_fetch_ = HashFetchOf(old_fetch_, new_store_);
		} else {
			new_hash_fetch_ = new_fetch_;
			old_hash_fetch_ = old_fetch_;
		}
		if (now.columnstore && before->columnstore) {
			// Spec 089 PR 1d: a columnstore's moved rows (the tuple mover, a REORGANIZE merge) pair by D4's key when
			// both states have the same one -- equal values no change --, else under rid_moves by their values; either
			// by digests of their values as DuckDB holds them (ColumnstoreDigests).
			const std::vector<int32_t> key = StepKey(context);
			if (!key.empty() || data.rid_moves) {
				digests_ = make_uniq<ColumnstoreDigests>(data, key, sha256);
				if (!key.empty() && !digests_->Keyed()) {
					digests_.reset();  // a key column one state lacks
					if (data.rid_moves) {
						digests_ = make_uniq<ColumnstoreDigests>(data, std::vector<int32_t>(), sha256);
					}
				}
			}
		}
		for (const auto &c : data.new_table->columns) {
			newer_columns_.push_back(c.column_id);
		}
		for (const auto &c : data.old_table->columns) {
			older_columns_.push_back(c.column_id);
		}
		std::sort(newer_columns_.begin(), newer_columns_.end());
		std::sort(older_columns_.begin(), older_columns_.end());
		form_.newer_columns = &newer_columns_;
		form_.older_columns = &older_columns_;
		// Spec 089 task 5 (E25 2): by their values too when the two states lay their records out in more than one form
		// -- a REBUILD drops a dropped column's bytes and may put the records in ROW form, an ALTER COLUMN rewrites
		// them, the values the same (measured: every row of the rebuilt table an update with equal values, E25's t_ck2
		// and moves.sql's c_alter / c_rowcomp).
		std::set<std::string> layouts;
		for (const ChangeSide *side : {&now, before}) {
			for (const auto &cursor : side->cursors) {
				const RowsetLayout &layout = *cursor.layout;
				form_.by_value = form_.by_value || layout.compression == 2 || layout.sparse || layout.engine_columns;
				layouts.insert(LayoutForm(layout));
			}
		}
		// And every table under accelerated database recovery, for its heaps: a row an aborted transaction moved is the
		// same row in a record of another form (its first place in it), the values the same -- after the version
		// cleaner has put it back and forgotten the transaction too (measured on 2019, 2022, 2025).
		form_.by_value = form_.by_value || layouts.size() > 1 || now.data.Store().RowVersions() ||
						 before->data.Store().RowVersions();
		watermark_ = data.states.old_watermark;
		older_undone_ = data.states.same_full && (now.data.Store().Undone() || before->data.Store().Undone()) &&
						ChangedByOpen(context_, *before->data.catalog, *before->data.entry);
		// Spec 089 PR 1c (D3): a rowset a TRUNCATE emptied, or a SWITCH OUT took, is read whole -- its older rows
		// deleted
		// (`cause`), a truncated one's newer rows inserted --, none of them paired with another row: a reload may take
		// the freed pages, so a row of one would pair by place with a row of the other. Its pages are left out of the
		// owners the other pages pair against.
		std::vector<bool> new_whole(now.cursors.size(), false), old_whole(before->cursors.size(), false);
		std::vector<ChangeCause> old_cause(before->cursors.size(), ChangeCause::None);
		// A cursor's partition's rowset: a columnstore's delta stores go with their partition (spec 089 PR 1d).
		for (size_t i = 0; i < now.cursors.size(); i++) {
			new_whole[i] = whole.truncated.count(now.cursors[i].partition->rowset_id) > 0;
		}
		for (size_t i = 0; i < before->cursors.size(); i++) {
			const uint64_t rowset = before->cursors[i].partition->rowset_id;
			old_cause[i] = whole.truncated.count(rowset)	  ? ChangeCause::Truncate
						   : whole.switched_out.count(rowset) ? ChangeCause::SwitchOut
															  : ChangeCause::None;
			old_whole[i] = old_cause[i] != ChangeCause::None;
		}
		// The work, read off the partitions' page lists as units claim it (review of #823: no entry a page): the newer
		// state's pages, each compared with its older version or, of a rowset read whole, its rows inserted; then the
		// older state's, each of a rowset read whole its rows deleted, or one the newer table no longer has (freed,
		// moved by a shrink) its rows to pair. The owners are kept by extent (PageOwnerIndex), the call's.
		for (size_t i = 0; i < now.cursors.size(); i++) {
			AddSegment(false, i, new_whole[i] ? WorkKind::InsertAll : WorkKind::Compare, ChangeCause::None);
		}
		for (size_t i = 0; i < before->cursors.size(); i++) {
			AddSegment(true, i, old_whole[i] ? WorkKind::DeleteAll : WorkKind::OldOnly, old_cause[i]);
		}
		old_owners_ = PageOwnerIndex(*before, &old_whole);
		new_owners_ = PageOwnerIndex(now, &new_whole);
		memory_.Add(old_owners_.Bytes() + new_owners_.Bytes());
		changed_lob_ = ChangedOffRowPages(
			now, [this](const PagePointer &p) { return MayHaveChanged(p); }, watermark_);
		memory_.Add(changed_lob_.size() * sizeof(uint64_t));
		lob_changed_ = !changed_lob_.empty();
		// The rows left unpaired: at most every row of both states (an index rebuilt moves them all), about
		// 240 bytes each while paired; partitions enough that one is half of the operator budget (paired when every
		// other task is done) and no more: each task buffers a chunk of every partition, measured on 20
		// million rows under 1 GB: 16 partitions 4.9 s, 32 6.5 s, 64 9.7 s.
		const uint64_t rows =
			std::max<uint64_t>(static_cast<uint64_t>(std::max<int64_t>(0, data.new_table->row_count)) +
								   static_cast<uint64_t>(std::max<int64_t>(0, data.old_table->row_count)),
							   works_ * 64);  // a stale or unknown count: a page holds dozens of rows
		const idx_t bits = LoneBits(context, rows);
		// Spec 089 PR 1c: under rid_moves every changed row is kept by the digest of its values, paired by it first;
		// the rows it leaves are paired by _mssql_rid in partitions of their own.
		// Review of #823: where _mssql_rid is a unique key both states form alike, equal values are one rid -- no row
		// moves to another, and the value pairing is skipped (its rows paired by _mssql_rid, as without rid_moves).
		const std::string key_form = UniqueKeyForm(now.cursors);
		rid_moves_ = now.columnstore
						 ? digests_ && !digests_->Keyed()
						 : data.rid_moves && (key_form.empty() || key_form != UniqueKeyForm(before->cursors));
		lone_ = make_uniq<LoneRows>(context, bits, memory, rid_moves_);
		if (rid_moves_) {
			by_rid_ = make_uniq<LoneRows>(context, bits, memory);
		}
		// A table with values stored off row compares the rows whose records differ by their values: the
		// in-row ones, then the off-row ones' digests where those agree (a shrink moved the LOB pages).
		for (const auto &c : now.cursors) {
			off_row_table_ = off_row_table_ || c.off_row.lob != 0 || c.off_row.row_overflow != 0;
		}
	}

	//! The radix bits of the partitions `rows` rows left unpaired at most are kept in.
	static idx_t LoneBits(ClientContext &context, uint64_t rows) {
		const uint64_t limit = mssql::OperatorBudget(context);	// spec 099 D9: the partitions spill past it
		idx_t bits = 4;
		while (bits < 10 && ((rows * 240) >> bits) > limit / 2) {
			bits++;
		}
		return bits;
	}

	//! Spec 101 part 2 step B-3: a memory-optimized table's changes: the row versions one state has and the other has
	//! not (InMemoryStep), a unit a job. Where both states have some, each is digested (ColumnstoreDigests) and paired
	//! by its key -- a durable table always has a primary key --, or under rid_moves with no such key by its values,
	//! else by its _mssql_rid. A step that only inserts, or only deletes, has nothing to pair: its rows are returned as
	//! they are read.
	void PairInMemory(ClientContext &context) {
		const InMemoryStep &step = *now_.in_memory;
		bool sides[2] = {false, false};
		for (const auto &job : step.Jobs()) {
			sides[job.old_side ? 1 : 0] = true;
		}
		if (!before_ || !sides[0] || !sides[1]) {
			return;
		}
		digests_ = make_uniq<ColumnstoreDigests>(data_, StepKey(context), sha256_);
		rid_moves_ = data_.rid_moves && !digests_->Keyed();
		const idx_t bits = LoneBits(context, step.RowsAtMost());
		lone_ = make_uniq<LoneRows>(context, bits, memory_, rid_moves_);
		if (rid_moves_) {
			by_rid_ = make_uniq<LoneRows>(context, bits, memory_);
		}
	}

	//! The work at `index` of the work list (the segments' pages in order); false for an older page the newer table
	//! still has (its rows are compared there).
	bool WorkAt(uint64_t index, CollectWork &w) const {
		auto it = std::upper_bound(segments_.begin(), segments_.end(), index,
								   [](uint64_t i, const WorkSegment &s) { return i < s.start; });
		const WorkSegment &segment = *(it - 1);
		w.kind = segment.kind;
		w.cause = segment.cause;
		w.partition = segment.partition;
		w.page = (*segment.pages)[index - segment.start];
		return w.kind != WorkKind::OldOnly || new_owners_.Find(w.page.file, w.page.page) < 0;
	}

	void Work(CollectTask &task, uint64_t index) {
		CollectWork w;
		if (!WorkAt(index, w)) {
			return;
		}
		if (!before_ || w.kind == WorkKind::InsertAll) {
			InsertAll(task, w);
		} else if (w.kind == WorkKind::DeleteAll) {
			DeleteAll(task, w);
		} else {
			task.moves.clear();
			if (w.kind == WorkKind::OldOnly) {
				OldOnly(task, w);
			} else {
				Compare(task, w);
			}
			KeepUnwrittenPlaces(task);
		}
	}

	//! Whether the step's moved rows are noted (NoteMoves): a heap's, of a database that keeps row versions.
	bool MovesNoted() const {
		return now_.data.entry->shape == TableShape::Heap && !digests_ &&
			   (new_store_.RowVersions() || old_store_->RowVersions());
	}

	//! Accelerated database recovery: the stubs of a heap's page (`older`, `newer`: its versions, null for none) that
	//! the two states have otherwise, into task.moves. A move writes its row's first place, not always the record it
	//! leaves (VersionResolver::Left).
	void NoteMoves(CollectTask &task, const Page *older, bool older_cd, const Page *newer, bool newer_cd) const {
		if (!MovesNoted()) {
			return;
		}
		const size_t slots =
			std::max<size_t>(older ? older->header.slot_count : 0, newer ? newer->header.slot_count : 0);
		for (size_t slot = 0; slot < slots; slot++) {
			const RecordPlace was = older ? StubOf(*older, slot, older_cd) : RecordPlace();
			const RecordPlace is = newer ? StubOf(*newer, slot, newer_cd) : RecordPlace();
			if (was == is) {
				continue;
			}
			HeapMove move;
			const PagePointer &home = (older ? older : newer)->header.page_id;
			move.home.file = home.file;
			move.home.page = home.page;
			move.home.slot = static_cast<uint16_t>(slot);
			for (int side = 0; side < 2; side++) {
				move.old_side = side == 1;
				move.at = move.old_side ? was : is;
				if (!(move.at == RecordPlace())) {
					task.moves.push_back(move);
				}
			}
		}
	}

	//! The rows of task.moves on pages Compare passes over, which no work of the step reads: kept unpaired, or a row
	//! would be listed as inserted at its new place, or its delete would be missed.
	void KeepUnwrittenPlaces(CollectTask &task) {
		for (const HeapMove &move : task.moves) {
			const PageOwnerIndex &owners = move.old_side ? old_owners_ : new_owners_;
			PagePointer at;
			at.file = move.at.file;
			at.page = move.at.page;
			const int64_t owner = owners.Find(at.file, at.page);
			if (owner < 0 || new_owners_.Find(at.file, at.page) < 0 || !PassedOver(task, at)) {
				continue;
			}
			const size_t partition = static_cast<size_t>(owner);
			const ChangeSide &side = move.old_side ? *before_ : now_;
			if (!ReadSidePage(side, partition, at, task.old_page)) {
				continue;
			}
			OffRowCheck check = move.old_side ? MaskOnly(partition) : NewCheck(partition);
			if (!move.old_side) {
				check.node_pages = &task.node_pages;
			}
			ReadPageRows(side.data, side.cursors[partition], task.old_page, task.old_rows,
						 off_row_table_ && !(move.old_side && rid_moves_) ? &check : nullptr, move.at.slot, nullptr,
						 &form_);
			RecordPlace home;
			if (task.old_rows.size() != 1 || !HeapPlace(task.old_rows.front().rid, home) || !(home == move.home)) {
				continue;
			}
			if (rid_moves_) {
				std::vector<uint16_t> slots(1, move.at.slot);
				KeepDigested(task, move.old_side, partition, at, task.old_page, task.old_rows, slots);
			} else {
				KeepLone(task, move.old_side, partition, at, task.old_rows.front());
			}
		}
	}

	static bool Compressed(const ChangeSide &side, size_t partition) {
		return side.cursors[partition].layout->compression != 0;
	}

	//! Whether Compare passes over page `p` of both states: not written since the older one.
	bool PassedOver(CollectTask &task, const PagePointer &p) {
		if (!MayHaveChanged(p, true)) {
			return true;
		}
		constexpr size_t KEPT_MOST = 4096;	// pages: the rows of one page moved from few others
		if (task.passed_over.size() >= KEPT_MOST) {
			task.passed_over.clear();
		}
		const auto known = task.passed_over.emplace(PageKeyOf(p.file, p.page), false);
		if (known.second) {
			const int64_t owner = new_owners_.Find(p.file, p.page);
			known.first->second = owner >= 0 && ReadSidePage(now_, static_cast<size_t>(owner), p, task.page) &&
								  !(watermark_ <= task.page.header.lsn);
		}
		return known.first->second;
	}

	//! Pages a unit takes, as the scan's.
	static constexpr size_t UNIT_PAGES = 64;

	//! The page units, then a unit a compressed rowgroup's job (spec 089 PR 1d).
	size_t PageUnits() const {
		return static_cast<size_t>((works_ + UNIT_PAGES - 1) / UNIT_PAGES);
	}
	size_t Units() const {
		return PageUnits() + Jobs();
	}

	//! The units that are no pages': a columnstore's rowgroups, a memory-optimized table's jobs.
	size_t Jobs() const {
		return now_.in_memory ? now_.in_memory->Jobs().size() : compressed_ ? compressed_->Jobs().size() : 0;
	}

	const CompressedChanges *Compressed() const {
		return compressed_.get();
	}

	void SayUnread(std::function<void(const std::string &)> say) {
		say_unread_ = std::move(say);
	}

	void LimitReaders(uint64_t new_allowance, uint64_t old_allowance) {
		reader_allowance_[0] = new_allowance;
		reader_allowance_[1] = old_allowance;
	}

	//! The changes of one unit's pages into `task` (its items, its rows left unpaired).
	void CollectUnit(CollectTask &task, size_t unit) {
		if (sha256_) {
			task.hash.UseSha256();
		}
		if (unit >= PageUnits()) {
			// A compressed rowgroup's job: its tuples returned as its rowgroup is read (ChangeItem::WHOLE_JOB) -- or,
			// to pair (spec 089 PR 1d: not a rowset read whole), each tuple digested and kept unpaired.
			const size_t j = unit - PageUnits();
			if (now_.in_memory) {
				CollectInMemory(task, j);
				return;
			}
			const CompressedJob &job = compressed_->Jobs()[j];
			if (digests_ && !job.whole) {
				DigestJob(task, j);
				return;
			}
			ChangeItem item;
			item.old_side = job.old_side;
			item.partition = j;
			item.page.file = ChangeItem::COMPRESSED_FILE;
			item.page.page = static_cast<uint32_t>(job.rowgroup_id);
			item.slot = ChangeItem::WHOLE_JOB;
			item.kind = job.kind;
			item.cause = job.cause;
			item.work = works_ + j;
			task.items.push_back(item);
			return;
		}
		const uint64_t from = static_cast<uint64_t>(unit) * UNIT_PAGES;
		for (uint64_t i = from; i < std::min<uint64_t>(works_, from + UNIT_PAGES); i++) {
			task.work = i;
			ReadAhead(i);
			Work(task, i);
		}
	}

	//! Spec 090 C3: over a remote backup the units' pages were read one block after another, every task waiting for
	//! the one search of their pass (measured at 100 ms each way: 46 requests in turn, 9 of a call's 12 s). The task
	//! that first comes to a work past what was fetched fetches the next window's extents side by side
	//! (FetchAhead), the others that need it wait. The first window is small, each later one twice the one
	//! before it (review of #884: a LIMIT stops after the first). What fails is dropped, one that is no damage or I/O
	//! logged (ReportWarmUpErrors): the units read their pages and meet it again.
	void ReadAhead(uint64_t index) {
		if (index < fetched_to_.load(std::memory_order_acquire)) {
			return;
		}
		std::lock_guard<std::mutex> guard(fetch_lock_);
		uint64_t at = fetched_to_.load(std::memory_order_relaxed);
		if (index < at) {
			return;
		}
		auto strict = [](const ChangeSide &side) { return side.data.catalog->opened.backup->StrictLayout(); };
		if (at == 0 && (!StatementReadsAheadPay() || strict(now_) || (before_ && strict(*before_)))) {
			fetched_to_.store(works_, std::memory_order_release);
			return;
		}
		// From the last window's end, not from `index`: the works between are other tasks', claimed and not yet read.
		try {
			while (at <= index) {
				at = FetchWindow(at);
			}
		} catch (...) {
			ReportWarmUpErrors({std::current_exception()}, &said_error_);
			at = works_;  // no more of it
		}
		fetched_to_.store(at, std::memory_order_release);
	}

	//! The pages the works from `at` on read, a window of them: the work after its last.
	uint64_t FetchWindow(uint64_t at) {
		constexpr uint64_t WORKS_MOST = 1ull << 20;	 // looked at: a large table few pages of which changed
		const ReadAheadWindow window(context_);
		// The older version of a page is read once the newer one is seen written since: fetched ahead only where the
		// pages written are known (MayHaveChanged by the step's log or the differential), not where every page may be.
		const bool known = written_ || (data_.states.same_full && !older_undone_);
		std::vector<PagePointer> newer, older;
		size_t stretches = 0;
		auto add = [&window, &stretches](const ChangeSide &side, std::vector<PagePointer> &pages,
										 const PagePointer &p) {
			if (side.data.recovered && RecoveredOf(side.data).Holds(RecoveredPages::Key(p.file, p.page))) {
				return;	 // its copy is read by nobody
			}
			stretches += pages.empty() || window.StretchOf(pages.back().file, pages.back().page) !=
											  window.StretchOf(p.file, p.page)
							 ? 1
							 : 0;
			pages.push_back(p);
		};
		const uint64_t end = std::min<uint64_t>(works_, at + WORKS_MOST);
		const size_t most = std::min(window.stretches, window_stretches_);
		for (; at < end && stretches < most; at++) {
			CollectWork w;
			if (!WorkAt(at, w)) {
				continue;
			}
			if (!before_ || w.kind == WorkKind::InsertAll) {
				add(now_, newer, w.page);
			} else if (w.kind != WorkKind::Compare) {
				add(*before_, older, w.page);
			} else if (MayHaveChanged(w.page, true)) {
				add(now_, newer, w.page);
				if (known && old_owners_.Find(w.page.file, w.page.page) >= 0) {
					add(*before_, older, w.page);
				}
			} else if (lob_changed_) {
				add(now_, newer, w.page);
			}
		}
		if (stretches > 0 && window_stretches_ < window.stretches) {
			window_stretches_ *= 2;
		}
		uint64_t extents = FetchAhead(context_, new_store_, newer, 0, &said_error_);
		if (before_) {
			extents += FetchAhead(context_, *old_store_, older, 0, &said_error_);
		}
		if (extents > 0 && !said_ahead_) {
			said_ahead_ = true;
			DUCKDB_LOG_DEBUG(context_,
							 "mssql_backup_table_changes: pages read ahead, extents in the first window: %llu",
							 static_cast<unsigned long long>(extents));
		}
		return at;
	}

	//! A unit's rows left unpaired, kept by its task.
	void HandIn(CollectTask &task) {
		if (lone_) {
			lone_->Add(task.appender, task.lone);
		}
		task.lone.clear();
	}

	//! A task about to claim units.
	void Enter() {
		active_.fetch_add(1);
	}

	//! A task that found no unit left: its rows put with the others'; true for the one task that pairs
	//! them all (`PairPartition`), the last to leave -- every unit is claimed, and done by then.
	bool Leave(CollectTask &task) {
		if (lone_) {
			lone_->Finish(task.appender);
		}
		return active_.fetch_sub(1) == 1 && !paired_.exchange(true);
	}

	idx_t LonePartitions() const {
		return lone_ ? lone_->Partitions() : 0;
	}

	//! Rows that moved, once every unit is handed in, one partition of `from` at a time: one rid unpaired on both
	//! sides is one row, changed or not -- or, under rid_moves (the rows the value pairing left), changed.
	std::vector<ChangeItem> PairPartition(LoneRows &from, idx_t partition) {
		uint64_t held = 0;
		std::vector<LoneRow> rows = from.Take(partition, held);	 // reserved by Take
		std::vector<ChangeItem> items;
		{
			std::unordered_map<std::string, std::pair<int64_t, int64_t>> by_rid;  // old, new index into rows
			by_rid.reserve(rows.size());
			for (size_t k = 0; k < rows.size(); k++) {
				auto &entry = by_rid.emplace(rows[k].rid, std::make_pair(int64_t(-1), int64_t(-1))).first->second;
				int64_t &at = rows[k].item.old_side ? entry.first : entry.second;
				if (at >= 0) {
					Duplicate(rows[k].item.old_side ? "two pages of the older state" : "two pages of the newer state");
				}
				at = static_cast<int64_t>(k);
			}
			for (const auto &e : by_rid) {
				if (e.second.first < 0) {
					items.push_back(rows[e.second.second].item);
					items.back().kind = ChangeKind::Insert;
				} else if (e.second.second < 0) {
					items.push_back(rows[e.second.first].item);
					items.back().kind = ChangeKind::Delete;
				} else if (rid_moves_ || !SameLone(rows[e.second.first], rows[e.second.second])) {
					items.push_back(rows[e.second.first].item);
					items.back().kind = ChangeKind::Preimage;
					items.push_back(rows[e.second.second].item);
					items.back().kind = ChangeKind::Postimage;
				}
			}
		}
		memory_.Release(held);
		return items;
	}

	//! Spec 089 PR 1c: the value pairing's first pass over one partition of the changed rows (rid_moves; by their
	//! values and _mssql_rid, so a partition holds at most a row of each state per (value, rid), however many rows
	//! share a value), once every unit is handed in: a row both states hold at one _mssql_rid with one value is none
	//! (its record rewritten, its values the same); the others go to the two sorted streams (`older`, `newer`) the
	//! second pass pairs.
	void DropUnchanged(idx_t partition, SortedRows &older, SortedRows &newer) {
		uint64_t held = 0;
		std::vector<LoneRow> rows = lone_->Take(partition, held);  // reserved by Take
		std::vector<size_t> order(rows.size());
		for (size_t k = 0; k < order.size(); k++) {
			order[k] = k;
		}
		std::sort(order.begin(), order.end(), [&rows](size_t a, size_t b) {
			const int by_value = std::memcmp(rows[a].record.bytes, rows[b].record.bytes, sizeof(rows[a].record.bytes));
			if (by_value != 0) {
				return by_value < 0;
			}
			return std::tie(rows[a].rid, rows[a].item.old_side) < std::tie(rows[b].rid, rows[b].item.old_side);
		});
		for (size_t from = 0; from < order.size();) {
			const LoneRow &first = rows[order[from]];
			size_t to = from + 1;
			while (to < order.size() && rows[order[to]].record == first.record && rows[order[to]].rid == first.rid) {
				to++;
			}
			// One rid twice on one side is a copy at odds with itself, as PairPartition says (two of other values are
			// each paired as its own row).
			size_t older_count = 0;
			for (size_t k = from; k < to; k++) {
				older_count += rows[order[k]].item.old_side ? 1 : 0;
			}
			if (older_count > 1 || to - from - older_count > 1) {
				Duplicate(older_count > 1 ? "two pages of the older state" : "two pages of the newer state");
			}
			if (to - from == 1) {
				(first.item.old_side ? older : newer).Add(first);
			}
			from = to;
		}
		std::vector<LoneRow>().swap(rows);	// its storage, before the reservation is given back
		memory_.Release(held);
	}

	//! Spec 089 PR 1c: the value pairing's second pass, the two sorted streams read side by side: within a value the
	//! older rows and the newer ones the first pass left are paired in _mssql_rid order, each pair a move -- its
	//! preimage, and its postimage with the older rid (a multiset tie, identical rows, pairs any with any: the same
	//! rows). What no value pairs goes to `by_rid_`, to pair by _mssql_rid. A chunk of each stream is held, and the
	//! items and rows a chunk's worth at a time.
	void PairSorted(ClientContext &context, SortedRows &older, SortedRows &newer) {
		LoneRows::Appender appender;
		std::vector<ChangeItem> items;
		std::vector<LoneRow> rest;
		auto flush = [&](bool all) {
			if (all || items.size() >= STANDARD_VECTOR_SIZE) {
				placed_->Append(items);
				items.clear();
			}
			if (all || rest.size() >= STANDARD_VECTOR_SIZE) {
				by_rid_->Add(appender, rest);
				rest.clear();
			}
		};
		auto keep = [&](const SortedRows::Row &row) {
			LoneRow lone;
			lone.item = row.item;
			lone.rid = row.rid;
			lone.record = row.digest;
			rest.push_back(std::move(lone));
		};
		SortedRows::Row was, now;
		bool has_was = older.Next(was);
		bool has_now = newer.Next(now);
		uint64_t read = 0;
		while (has_was || has_now) {
			if ((++read & 0xFFFF) == 0 && context.IsInterrupted()) {
				throw InterruptException();
			}
			const Digest value =
				!has_now || (has_was && std::memcmp(was.digest.bytes, now.digest.bytes, sizeof(was.digest.bytes)) <= 0)
					? was.digest
					: now.digest;
			while (has_was && has_now && was.digest == value && now.digest == value) {
				items.push_back(was.item);
				items.back().kind = ChangeKind::Preimage;
				items.push_back(now.item);
				items.back().kind = ChangeKind::Postimage;
				items.back().old_rid = was.rid;
				flush(false);
				has_was = older.Next(was);
				has_now = newer.Next(now);
			}
			while (has_was && was.digest == value) {
				keep(was);
				flush(false);
				has_was = older.Next(was);
			}
			while (has_now && now.digest == value) {
				keep(now);
				flush(false);
				has_now = newer.Next(now);
			}
		}
		flush(true);
		by_rid_->Finish(appender);
	}

	//! Every partition of the rows left unpaired paired, into partitions by place (PlacedChanges), once every
	//! unit is handed in: the pairing's task. Partitions enough that one is at most a 32nd of the operator budget
	//! (an item a row at most: a moved row's two versions are one item or none), and no more than an eighth of
	//! it holds the chunks of while they are added to (a block each). Under rid_moves, by value first (DropUnchanged,
	//! then PairSorted), then what that leaves by _mssql_rid.
	void PlaceAll(ClientContext &context) {
		auto &buffers = BufferManager::GetBufferManager(context);
		const uint64_t limit = mssql::OperatorBudget(context);	// spec 099 D9
		const uint64_t most = (lone_ ? lone_->Count() : 0) * sizeof(ChangeItem);
		idx_t bits = 0;
		while (bits < RadixPartitioning::MAX_RADIX_BITS && (most >> bits) > limit / 32 &&
			   (uint64_t(2) << bits) * buffers.GetBlockAllocSize() <= limit / 8) {
			bits++;
		}
		placed_ = make_uniq<PlacedChanges>(context, bits, works_ + Jobs(), memory_);
		if (rid_moves_) {
			SortedRows older(context, true), newer(context, false);
			for (idx_t i = 0; i < LonePartitions(); i++) {
				if (context.IsInterrupted()) {
					throw InterruptException();
				}
				DropUnchanged(i, older, newer);
			}
			older.Finish();
			newer.Finish();
			PairSorted(context, older, newer);
		}
		LoneRows *by_rid = rid_moves_ ? by_rid_.get() : lone_.get();  // none: no older state, nothing to pair
		for (idx_t i = 0; by_rid && i < by_rid->Partitions(); i++) {
			if (context.IsInterrupted()) {
				throw InterruptException();
			}
			placed_->Append(PairPartition(*by_rid, i));
		}
		placed_->Finish();
	}

	//! The next list of the paired rows (PlaceAll): at most a 32nd of the operator budget, held (`bytes`) until
	//! ReleaseItems; false when none is left.
	bool TakePlaced(ClientContext &context, std::vector<ChangeItem> &items, uint64_t &bytes) {
		const uint64_t limit = mssql::OperatorBudget(context);	// spec 099 D9
		const size_t most =
			static_cast<size_t>(std::max<uint64_t>(STANDARD_VECTOR_SIZE, limit / 32 / sizeof(ChangeItem)));
		return placed_ && placed_->TakeNext(most, items, bytes);
	}
	void ReleaseItems(uint64_t bytes) {
		memory_.Release(bytes);
	}

private:
	//! A value's fragments read through the state's pages; a long walk asks for interruption.
	LobPageFetch FetchOf(const PageStore &store) {
		ClientContext *context = &context_;
		const PageStore *at_store = &store;
		auto fetched = std::make_shared<std::atomic<uint32_t>>(0);
		return LobPageFetch([at_store, context, fetched](const PagePointer &at, Page &out) {
			if ((++*fetched & 255) == 0 && context->IsInterrupted()) {
				throw InterruptException();
			}
			at_store->ReadLive(at.file, at.page, out, "a fragment of a value stored off row");
		});
	}

	//! Spec 101 E11: `fetch`, refusing also a fragment in a data file the other state's backup leaves out: a value
	//! there is told by its pointer in both states, or an untouched one would differ from itself.
	static LobPageFetch HashFetchOf(const LobPageFetch &fetch, const PageStore &other) {
		const PageStore *other_store = &other;
		return LobPageFetch([fetch, other_store](const PagePointer &at, Page &out) {
			if (other_store->LeftOut(at.file)) {
				throw LeftOutPageError("backup: a value in a data file one of the states leaves out", other_store);
			}
			fetch(at, out);
		});
	}

	//! Changed since the older state: a page the differential holds when it lies over the older state's full
	//! (the rest is the full's, unchanged), every page otherwise; then by its LSN. Under recovery (spec 089 D2) the
	//! older state is not the full's copy, nor the newer the differential's: also a page either state's recovery
	//! rewrote (the newer state's tail may change a page the differential does not hold), one whose allocation either
	//! recovery set, and -- `data_page` -- a page of the table the older state does not list (a bulk load by a
	//! transaction undone there, committed by the newer state: its pages the full's copies, which no differential
	//! holds).
	bool MayHaveChanged(const PagePointer &p, bool data_page = false) const {
		if (written_) {
			// Spec 090 C3: the pages the step's log backups write past the older state's W, a page either recovery
			// rewrote or allocated that the other did not (a bulk load undone in one), and a page new to the table.
			const uint64_t key = RecoveredPages::Key(p.file, p.page);
			return written_->pages.count(key) || RecoveryRewrote(now_.data, key) ||
				   (before_ && RecoveryRewrote(before_->data, key)) || AllocationRecovered(now_.data, key) ||
				   (before_ && AllocationRecovered(before_->data, key)) ||
				   (data_page && before_ && old_owners_.Find(p.file, p.page) < 0);
		}
		if (!data_.states.same_full) {
			return true;
		}
		PageLocation location;
		if (older_undone_ || now_.data.catalog->pages->index.LocateOwn(p.file, p.page, location)) {
			return true;
		}
		if (!data_.recovery) {
			return false;
		}
		const uint64_t key = RecoveredPages::Key(p.file, p.page);
		return RecoveryRewrote(now_.data, key) || (before_ && RecoveryRewrote(before_->data, key)) ||
			   AllocationRecovered(now_.data, key) || (before_ && AllocationRecovered(before_->data, key)) ||
			   (data_page && before_ && old_owners_.Find(p.file, p.page) < 0);
	}

	//! The pages `side`'s recovery holds: its table's, over the catalog stage's.
	static const RecoveredPages &RecoveredOf(const ScanBindData &side) {
		return side.table_recovery ? side.table_recovery->pages : side.stage->pages;
	}

	//! Whether `side`'s recovery rewrote page `key` (its table's recovered pages, or the catalog stage's beneath them).
	static bool RecoveryRewrote(const ScanBindData &side, uint64_t key) {
		return side.recovered && RecoveredOf(side).Rewrote(key);
	}

	//! Whether `side`'s recovery set page `key`'s allocation (its PFS byte, the tail's changes of it redone and
	//! undone).
	static bool AllocationRecovered(const ScanBindData &side, uint64_t key) {
		return side.recovered && RecoveredOf(side).Meta().allocated.count(key);
	}

	//! A state's PageVersions (`old_side`'s, else the newer's) for as long as it lives, given back for the next page of
	//! whichever thread: the pages it keeps are not read again for every page (a heap's stubs, for its moved rows).
	class KeptVersions {
	public:
		KeptVersions(const Impl &impl, bool old_side) : impl_(impl), side_(old_side ? 1 : 0) {
			std::lock_guard<std::mutex> guard(impl_.versions_lock_);
			auto &free = impl_.versions_[side_];
			if (!free.empty()) {
				versions_ = std::move(free.back());
				free.pop_back();
			}
			if (!versions_) {
				versions_ = make_uniq<PageVersions>();
			}
		}
		~KeptVersions() {
			std::lock_guard<std::mutex> guard(impl_.versions_lock_);
			try {
				impl_.versions_[side_].push_back(std::move(versions_));
			} catch (...) {	 // no memory for the list: the pages it kept are read again
			}
		}
		KeptVersions(const KeptVersions &) = delete;
		KeptVersions &operator=(const KeptVersions &) = delete;
		PageVersions &operator*() const {
			return *versions_;
		}

	private:
		const Impl &impl_;
		const int side_;
		unique_ptr<PageVersions> versions_;
	};

	//! Page `p` of `side`'s partition `partition` read, false when it holds none of the table's rows
	//! (ReadUnitDataPage). Under recovery a page the backup took into use and recovery holds no state of, which the
	//! tail last laid out for no rows (RecoveredPages::rowless: an index's interior page a split laid out), holds none:
	//! passed over, as the recovered scan passes it over, not refused as a page whose rows are in the tail only.
	bool ReadSidePage(const ChangeSide &side, size_t partition, const PagePointer &p, Page &out) const {
		const PageStore &store = side.data.Store();
		try {
			try {
				if (!ReadUnitDataPage(store, *side.cursors[partition].unit, p, name_, out)) {
					return false;
				}
				out.moved.clear();
				if (!store.RowVersions()) {
					return true;  // no version to look for, so none of the kept pages
				}
				const KeptVersions versions(*this, &side != &now_);
				return PutInState(store, *versions, out, side.cursors[partition].layout->compression, name_);
			} catch (ZeroCopyError &e) {
				if (!side.data.recovered) {
					throw;	// ThrowChangesError asks the tail about it
				}
				ThrowPendingOrFormat(context_, side.data.catalog->opened, e);
			}
		} catch (PendingPageError &e) {
			if (!side.data.recovered || dynamic_cast<UnreadablePageError *>(&e) ||
				!store.Recovered()->Meta().rowless.count(RecoveredPages::Key(p.file, p.page))) {
				throw;
			}
		}
		return false;
	}

	[[noreturn]] void Duplicate(const std::string &where) const {
		throw FormatError("backup: " + name_ + " holds two rows of one _mssql_rid on " + where);
	}

	//! The checks of a partition's newer rows: their value trees against the changed LOB pages (hashed when
	//! they touch one).
	OffRowCheck NewCheck(size_t partition) const {
		OffRowCheck check;
		check.fetch = &new_fetch_;
		check.hash_fetch = &new_hash_fetch_;
		check.units = now_.cursors[partition].off_row;
		check.changed = &changed_lob_;
		check.old_store = old_store_;
		check.newer_columns = &newer_columns_;
		check.older_columns = &older_columns_;
		check.sha256 = sha256_;
		return check;
	}

	//! The older rows' check: their in-row values only, no tree walked, no value hashed.
	OffRowCheck MaskOnly(size_t partition) const {
		OffRowCheck check;
		check.fetch = &old_fetch_;
		check.hash_fetch = &old_hash_fetch_;
		check.units = before_->cursors[partition].off_row;
		check.newer_columns = &newer_columns_;
		check.older_columns = &older_columns_;
		return check;
	}

	std::vector<ValueDigest> HashesOf(bool old_state, size_t partition, const PagePointer &p, uint16_t slot) const {
		const ChangeSide &side = old_state ? *before_ : now_;
		OffRowCheck check;
		check.fetch = old_state ? &old_fetch_ : &new_fetch_;
		check.hash_fetch = old_state ? &old_hash_fetch_ : &new_hash_fetch_;
		check.units = side.cursors[partition].off_row;
		check.hash_always = true;
		check.sha256 = sha256_;
		check.newer_columns = &newer_columns_;
		check.older_columns = &older_columns_;
		static thread_local Page one_page;	// kept by the thread: no page allocated a value
		std::vector<PageRow> one;
		if (ReadSidePage(side, partition, p, one_page)) {
			ReadPageRows(side.data, side.cursors[partition], one_page, one, &check, slot, nullptr, &form_);
		}
		return one.empty() ? std::vector<ValueDigest>() : one.front().hashes;
	}

	//! SameRow over two rows left unpaired, by their digests.
	bool SameLone(const LoneRow &old_row, const LoneRow &new_row) const {
		if (now_.in_memory) {
			return old_row.record == new_row.record ||
				   (old_row.has_masked && new_row.has_masked && old_row.masked == new_row.masked &&
					old_row.values == new_row.values);
		}
		if (old_row.record == new_row.record) {
			return !new_row.touches ||
				   HashesOf(true, old_row.item.partition, old_row.item.page, old_row.item.slot) == new_row.values;
		}
		if (!off_row_table_ || !old_row.has_masked || !new_row.has_masked || old_row.masked != new_row.masked) {
			return false;
		}
		const auto new_values = new_row.touches
									? new_row.values
									: HashesOf(false, new_row.item.partition, new_row.item.page, new_row.item.slot);
		return HashesOf(true, old_row.item.partition, old_row.item.page, old_row.item.slot) == new_values;
	}

	//! A row left unpaired on its page, kept by its digests.
	static void KeepLone(CollectTask &task, bool old_side, size_t partition, const PagePointer &page,
						 const PageRow &row) {
		LoneRow r;
		r.item.old_side = old_side;
		r.item.partition = partition;
		r.item.page = page;
		r.item.slot = row.slot;
		r.item.work = task.work;
		r.rid = row.rid;
		r.record = task.hash.Of(row.bytes);
		r.has_masked = !row.masked.empty();
		if (r.has_masked) {
			r.masked = task.hash.Of(row.masked);
		}
		r.touches = row.touches;
		r.values = row.hashes;
		task.lone.push_back(std::move(r));
	}

	//! Spec 089 PR 1c: the rows of `page` (`side`'s partition `partition`) whose slots `slots` lists, kept unpaired by
	//! the digest of their values (rid_moves: RowValues); `rows` (the page's, read) gives each its _mssql_rid.
	void KeepDigested(CollectTask &task, bool old_side, size_t partition, const PagePointer &at, const Page &page,
					  const std::vector<PageRow> &rows, std::vector<uint16_t> &slots) {
		if (slots.empty()) {
			return;
		}
		std::sort(slots.begin(), slots.end());
		if (digests_) {
			KeepValued(task, old_side, partition, at, page, rows, slots);
			return;
		}
		const ChangeSide &side = old_side ? *before_ : now_;
		const PartitionCursor &cursor = side.cursors[partition];
		const RowsetLayout &layout = *cursor.layout;
		SlotReader reader(side.data, layout, page, std::vector<bool>(layout.columns.size(), true));
		const RowValues values(layout, form_);
		const LobPageFetch &fetch = old_side ? old_hash_fetch_ : new_hash_fetch_;
		for (const auto &r : rows) {
			if (!std::binary_search(slots.begin(), slots.end(), r.slot)) {
				continue;
			}
			if (!reader.Read(r.slot, SlotOffset(page, r.slot))) {
				throw FormatError("backup: page " + page.header.page_id.ToString() + " slot " + std::to_string(r.slot) +
								  " of " + name_ + " is no longer a row on its second read");
			}
			LoneRow lone;
			lone.item.old_side = old_side;
			lone.item.partition = partition;
			lone.item.page = at;
			lone.item.slot = r.slot;
			lone.item.work = task.work;
			lone.rid = r.rid;
			lone.record = values.Of(reader.row, fetch, cursor.off_row, task.hash);
			task.lone.push_back(std::move(lone));
		}
	}

	//! Whether a row's two versions are one: the same record, unless its value tree touches a changed LOB
	//! page (then its values decide); a record that differs only in its off-row pointers decides by its
	//! values too.
	bool SameRow(const PageRow &old_row, size_t old_partition, const PagePointer &old_page, const PageRow &new_row,
				 size_t new_partition, const PagePointer &new_page) const {
		if (old_row.bytes == new_row.bytes) {
			return !new_row.touches || HashesOf(true, old_partition, old_page, old_row.slot) == new_row.hashes;
		}
		if (!off_row_table_ || old_row.masked.empty() || old_row.masked != new_row.masked) {
			return false;
		}
		const auto new_hashes =
			new_row.touches ? new_row.hashes : HashesOf(false, new_partition, new_page, new_row.slot);
		return HashesOf(true, old_partition, old_page, old_row.slot) == new_hashes;
	}

	//! Created, or to reload: every row of the newer state inserted.
	void InsertAll(CollectTask &task, const CollectWork &w) {
		if (!ReadSidePage(now_, w.partition, w.page, task.page)) {
			return;
		}
		ReadPageRows(now_.data, now_.cursors[w.partition], task.page, task.rows, nullptr, -1, nullptr, &form_);
		for (const auto &r : task.rows) {
			AddChange(task.items, false, w.partition, w.page, r, ChangeKind::Insert);
		}
	}

	//! Spec 089 PR 1c: an older page of a rowset read whole: its rows deleted, for `w.cause`.
	void DeleteAll(CollectTask &task, const CollectWork &w) {
		if (!ReadSidePage(*before_, w.partition, w.page, task.page)) {
			return;
		}
		ReadPageRows(before_->data, before_->cursors[w.partition], task.page, task.old_rows, nullptr, -1, nullptr,
					 &form_);
		for (const auto &r : task.old_rows) {
			AddChange(task.items, true, w.partition, w.page, r, ChangeKind::Delete);
			task.items.back().cause = w.cause;
		}
	}

	//! An older page the newer table no longer has: its rows, to pair across the table.
	void OldOnly(CollectTask &task, const CollectWork &w) {
		if (!ReadSidePage(*before_, w.partition, w.page, task.page)) {
			return;
		}
		NoteMoves(task, &task.page, Compressed(*before_, w.partition), nullptr, false);
		const OffRowCheck mask_only = MaskOnly(w.partition);
		ReadPageRows(before_->data, before_->cursors[w.partition], task.page, task.old_rows,
					 off_row_table_ && !rid_moves_ ? &mask_only : nullptr, -1, nullptr, &form_);
		if (rid_moves_ || digests_) {
			std::vector<uint16_t> slots;
			for (const auto &r : task.old_rows) {
				slots.push_back(r.slot);
			}
			KeepDigested(task, true, w.partition, w.page, task.page, task.old_rows, slots);
			return;
		}
		for (const auto &r : task.old_rows) {
			KeepLone(task, true, w.partition, w.page, r);
		}
	}

	//! A page not written since the older state holds the same rows, but a row's value stored off row may
	//! have changed under it: when any LOB page changed, the row's two versions on the page (`read`: whether
	//! task.page already holds it).
	void Unwritten(CollectTask &task, const CollectWork &w, bool read) {
		const int64_t owner = old_owners_.Find(w.page.file, w.page.page);
		if (owner < 0) {
			return;
		}
		const size_t owner_partition = static_cast<size_t>(owner);
		if (!read && !ReadSidePage(now_, w.partition, w.page, task.page)) {
			return;
		}
		OffRowCheck check = NewCheck(w.partition);
		check.node_pages = &task.node_pages;
		ReadPageRows(now_.data, now_.cursors[w.partition], task.page, task.rows, &check, -1, nullptr, &form_);
		std::vector<uint16_t> changed;
		for (const auto &r : task.rows) {
			if (!r.touches) {
				continue;
			}
			const auto older = HashesOf(true, owner_partition, w.page, r.slot);
			if (older == r.hashes || (older.empty() && MovesNoted())) {
				continue;  // the same values, or a row elsewhere in the older state (KeepUnwrittenPlaces)
			}
			if (rid_moves_) {
				changed.push_back(r.slot);	// by value, as every changed row
				continue;
			}
			AddChange(task.items, true, owner_partition, w.page, r, ChangeKind::Preimage);	// the same record
			AddChange(task.items, false, w.partition, w.page, r, ChangeKind::Postimage);
		}
		if (changed.empty()) {
			return;
		}
		if (!ReadSidePage(*before_, owner_partition, w.page, task.old_page)) {
			// No older version to digest (not a data page of the table there): updates in place, as without rid_moves.
			for (const auto &r : task.rows) {
				if (std::binary_search(changed.begin(), changed.end(), r.slot)) {
					AddChange(task.items, true, owner_partition, w.page, r, ChangeKind::Preimage);
					AddChange(task.items, false, w.partition, w.page, r, ChangeKind::Postimage);
				}
			}
			return;
		}
		// The older version of the page: the same records, their values off row the older state's.
		std::vector<uint16_t> old_changed = changed;
		KeepDigested(task, true, owner_partition, w.page, task.old_page, task.rows, old_changed);
		KeepDigested(task, false, w.partition, w.page, task.page, task.rows, changed);
	}

	void Compare(CollectTask &task, const CollectWork &w) {
		const size_t i = w.partition;
		const PagePointer &p = w.page;
		if (!MayHaveChanged(p, true)) {
			if (lob_changed_) {
				Unwritten(task, w, false);
			}
			return;
		}
		const bool live = ReadSidePage(now_, i, p, task.page);
		if (live && !(watermark_ <= task.page.header.lsn)) {
			if (lob_changed_) {
				Unwritten(task, w, true);
			}
			return;	 // not written since the older state
		}
		task.rows.clear();
		task.old_rows.clear();
		size_t old_partition = 0;
		bool old_live = false;
		const int64_t owner = old_owners_.Find(p.file, p.page);
		if (owner >= 0) {
			old_partition = static_cast<size_t>(owner);
			old_live = ReadSidePage(*before_, old_partition, p, task.old_page);
		}
		NoteMoves(task, old_live ? &task.old_page : nullptr, old_live && Compressed(*before_, old_partition),
				  live ? &task.page : nullptr, Compressed(now_, i));
		// The records both versions hold unchanged are skipped (no _mssql_rid built for them) -- unless a
		// value stored off row may have changed under one (its record the same, its LOB pages not).
		// On a PAGE page a record's bytes mean what its page's compression information says: unchanged bytes
		// are an unchanged row only beside an unchanged record of it (spec 086 PR 2).
		const bool skip_same = live && old_live && !lob_changed_ && task.page.bytes.size() == PAGE_SIZE &&
							   task.old_page.bytes.size() == PAGE_SIZE && SameCompressionInfo(task.old_page, task.page);
		if (skip_same) {
			SameRecords(task.old_page.bytes.data(), task.old_page.header.slot_count, task.page.bytes.data(),
						task.page.header.slot_count, PAGE_SIZE, now_.data.entry->shape == TableShape::Heap,
						task.old_same, task.new_same);
		}
		OffRowCheck check = NewCheck(i);
		check.node_pages = &task.node_pages;
		if (live) {
			ReadPageRows(now_.data, now_.cursors[i], task.page, task.rows, off_row_table_ ? &check : nullptr, -1,
						 skip_same ? &task.new_same : nullptr, &form_);
		}
		if (old_live) {
			const OffRowCheck mask_only = MaskOnly(old_partition);
			ReadPageRows(before_->data, before_->cursors[old_partition], task.old_page, task.old_rows,
						 off_row_table_ ? &mask_only : nullptr, -1, skip_same ? &task.old_same : nullptr, &form_);
		}
		std::map<std::string, const PageRow *> old_by_rid;
		for (const auto &r : task.old_rows) {
			if (!old_by_rid.emplace(r.rid, &r).second) {
				Duplicate("page " + p.ToString() + " of the older state");
			}
		}
		std::unordered_set<std::string> new_rids;
		// Under rid_moves (spec 089 PR 1c) every changed row is paired by its values first, across the table: a row
		// whose rid holds other values may be one that moved there.
		std::vector<uint16_t> moved_new, moved_old;
		for (const auto &r : task.rows) {
			if (!new_rids.insert(r.rid).second) {
				Duplicate("page " + p.ToString() + " of the newer state");
			}
			auto o = old_by_rid.find(r.rid);
			if (o == old_by_rid.end()) {
				if (rid_moves_ || digests_) {
					moved_new.push_back(r.slot);
				} else {
					KeepLone(task, false, i, p, r);
				}
				continue;
			}
			// The same record may hold another value off row (its tree's pages rewritten, measured), and
			// another record the same values (its pointers rewritten by a shrink).
			if (!SameRow(*o->second, old_partition, p, r, i, p)) {
				if (rid_moves_) {
					moved_old.push_back(o->second->slot);
					moved_new.push_back(r.slot);
				} else {
					AddChange(task.items, true, old_partition, p, *o->second, ChangeKind::Preimage);
					AddChange(task.items, false, i, p, r, ChangeKind::Postimage);
				}
			}
			old_by_rid.erase(o);
		}
		for (const auto &o : old_by_rid) {
			if (rid_moves_ || digests_) {
				moved_old.push_back(o.second->slot);
			} else {
				KeepLone(task, true, old_partition, p, *o.second);
			}
		}
		if (rid_moves_ || digests_) {
			KeepDigested(task, false, i, p, task.page, task.rows, moved_new);
			KeepDigested(task, true, old_partition, p, task.old_page, task.old_rows, moved_old);
		}
	}

	//! Spec 089 PR 1d: D4's key of a columnstore, or of a memory-optimized table -- the same index columns in both
	//! states (PickRowKey over each state's indexes) --, none when either state has none or they differ (a key change
	//! is the applier's D7 compare).
	std::vector<int32_t> StepKey(ClientContext &context) const {
		auto pick = [&](const ChangeSide &side, const CatalogTable &table, const char *which) {
			const IndexCatalog indexes =
				ReadStateIndexes(*side.data.catalog, side.data.Store(), *side.data.catalog->tables, which);
			auto doubt = indexes.doubtful.find(table.object_id);
			return PickRowKey(table, indexes.Of(table.object_id),
							  doubt == indexes.doubtful.end() ? std::string() : doubt->second);
		};
		const RowKey newer = pick(now_, *data_.new_table, "the newer state's");
		const RowKey older = pick(*before_, *data_.old_table, "the older state's");
		if (newer.index_id < 0 || older.index_id < 0 || newer.columns != older.columns) {
			return std::vector<int32_t>();
		}
		return newer.columns;
	}

	//! Spec 089 PR 1d: rows `slots` of a columnstore's delta-store page (`side`'s cursor `partition`), staged as the
	//! listing stages them and kept unpaired by the digests of their values (ColumnstoreDigests): keyed, by the key's
	//! digest -- paired by it (PairPartition) --; else (rid_moves) by their _mssql_rid.
	void KeepValued(CollectTask &task, bool old_side, size_t partition, const PagePointer &at, const Page &page,
					const std::vector<PageRow> &rows, const std::vector<uint16_t> &slots) {
		const ChangeSide &side = old_side ? *before_ : now_;
		const PartitionCursor &cursor = side.cursors[partition];
		const RowsetLayout &layout = *cursor.layout;
		const int s = old_side ? 1 : 0;
		if (!task.stagers[s]) {
			task.stagers[s] = make_uniq<RecordStager>(old_side ? *data_.old_table : *data_.new_table,
													  digests_->Columns(old_side), data_.forms);
			task.staged[s].Initialize(Allocator::Get(context_), task.stagers[s]->Types());
		}
		if (!task.digest_scratch) {
			task.digest_scratch = digests_->NewScratch(context_);
		}
		RecordStager &stager = *task.stagers[s];
		stager.UseLayout(layout);
		stager.UseValuePrefix(cursor.delta_store);
		stager.UseOffRow(old_side ? &old_fetch_ : &new_fetch_, cursor.off_row);
		std::vector<bool> needed;
		stager.MarkNeeded(needed);
		SlotReader reader(side.data, layout, page, needed);
		std::vector<const PageRow *> pending;
		uint64_t held = 0;
		auto flush = [&]() {
			if (pending.empty()) {
				return;
			}
			const idx_t count = stager.Count();
			stager.FinalizeChunk();
			task.staged[s].SetChildCardinality(count);
			digests_->Of(context_, *task.digest_scratch, old_side, task.staged[s], count, task.full, task.keys);
			for (idx_t k = 0; k < count; k++) {
				LoneRow lone;
				lone.item.old_side = old_side;
				lone.item.partition = partition;
				lone.item.page = at;
				lone.item.slot = pending[k]->slot;
				lone.item.work = task.work;
				lone.rid = digests_->Keyed() ? task.keys[k] : pending[k]->rid;
				lone.record = task.full[k];
				task.lone.push_back(std::move(lone));
			}
			pending.clear();
			memory_.Release(held);
			held = 0;
		};
		bool begun = false;
		for (const auto &r : rows) {
			if (!std::binary_search(slots.begin(), slots.end(), r.slot)) {
				continue;
			}
			if (!reader.Read(r.slot, SlotOffset(page, r.slot))) {
				throw FormatError("backup: page " + page.header.page_id.ToString() + " slot " + std::to_string(r.slot) +
								  " of " + name_ + " is no longer a row on its second read");
			}
			if (begun && stager.Full()) {
				flush();
				begun = false;
			}
			if (!begun) {
				task.staged[s].Reset();
				stager.BeginChunk(task.staged[s]);
				begun = true;
			}
			const OffRowNeed need = stager.PrepareRow(reader.row);
			memory_.Add(need.Total());	// its values off row, while the chunk is digested
			held += need.Total();
			stager.Append(reader.row);
			pending.push_back(&r);
		}
		if (begun) {
			flush();
		}
	}

	//! Spec 101 part 2 step B-3: job `j`'s rows, a memory-optimized table's: returned as they are read again
	//! (ChangeItem::WHOLE_JOB) when nothing is paired, else each digested and kept unpaired, by its key's digest or its
	//! _mssql_rid, handed to the unpaired rows' partitions a chunk at a time.
	void CollectInMemory(CollectTask &task, size_t j) {
		const InMemoryStep &step = *now_.in_memory;
		const bool old_side = step.Jobs()[j].old_side;
		ChangeItem item;
		item.old_side = old_side;
		item.partition = j;
		item.page.file = ChangeItem::IN_MEMORY_FILE;
		item.slot = ChangeItem::WHOLE_JOB;
		item.kind = old_side ? ChangeKind::Delete : ChangeKind::Insert;
		item.work = works_ + j;
		if (!digests_) {
			task.items.push_back(item);
			return;
		}
		CollectMemoryHold versions(memory_), held(memory_);
		const auto reader = step.Open(j, [&versions](uint64_t bytes) { versions.Hold(bytes); });
		if (!reader) {
			return;
		}
		const InMemoryScan &scan = step.Scan(old_side);
		const int s = old_side ? 1 : 0;
		if (!task.stagers[s]) {
			task.stagers[s] = make_uniq<RecordStager>(old_side ? *data_.old_table : *data_.new_table,
													  digests_->Columns(old_side), data_.forms);
			task.stagers[s]->LimitBytes(reader_allowance_[s], 0);
			task.staged[s].Initialize(Allocator::Get(context_), task.stagers[s]->Types());
		}
		if (!task.digest_scratch) {
			task.digest_scratch = digests_->NewScratch(context_);
		}
		RecordStager &stager = *task.stagers[s];
		// A chunk's staging, as the listing sizes it (TableChangesInit).
		const uint64_t chunk =
			stager.FixedStagingBytes() +
			(reader_allowance_[s] ? reader_allowance_[s] : 2 * STANDARD_VECTOR_SIZE * stager.VarRowBytes()) +
			InMemoryValueReader::HELD_BYTES;
		InMemoryValueReader values(scan);
		std::vector<InMemoryRow> rows;
		uint64_t place = 0;
		// A row version both states have reads, in a column added since, what every row before the ALTER does: no
		// change of it (SameLone), as a disk table's untouched record is none.
		const bool versioned = step.Every() && digests_->Added();
		while (reader->Next(STANDARD_VECTOR_SIZE, rows)) {
			if (context_.IsInterrupted()) {
				throw InterruptException();
			}
			for (size_t next = 0; next < rows.size();) {
				task.staged[s].Reset();
				stager.BeginChunk(task.staged[s]);
				const size_t most = std::min<size_t>(stager.Room(), rows.size() - next);
				uint64_t off_row = 0;
				const size_t count = InMemoryRowsTogether(scan, values, rows.data() + next, most, off_row);
				held.Hold(chunk + reader->HeldBytes() + off_row);
				StageInMemoryRows(scan, values, rows.data() + next, count, stager, say_unread_);
				stager.FinalizeChunk();
				task.staged[s].SetChildCardinality(count);
				digests_->Of(context_, *task.digest_scratch, old_side, task.staged[s], count, task.full, task.keys,
							 versioned ? &task.common : nullptr);
				for (size_t k = 0; k < count; k++) {
					if (place >= ChangeItem::WHOLE_JOB) {
						throw FormatError("backup: " + name_ + " changes more than 4294967295 rows in one file");
					}
					LoneRow lone;
					lone.item = item;
					lone.item.slot = static_cast<uint32_t>(place++);
					lone.rid = digests_->Keyed() ? task.keys[k] : InMemoryRowId(rows[next + k].version);
					lone.record = task.full[k];
					if (versioned && k < task.common.size()) {
						lone.has_masked = true;
						lone.masked = task.common[k];
						ValueDigest version;
						const auto &v = rows[next + k].version;
						std::memset(version.digest.bytes, 0, sizeof(version.digest.bytes));
						std::memcpy(version.digest.bytes, &v.first, sizeof(v.first));
						version.length = v.second;
						lone.values.push_back(version);
					}
					task.lone.push_back(std::move(lone));
				}
				lone_->Add(task.appender, task.lone);  // into the partitions, which spill
				task.lone.clear();
				next += count;
			}
		}
	}

	//! Spec 089 PR 1d: job `j`'s tuples (a compressed rowgroup's, not of a rowset read whole), its rowgroup read a
	//! chunk at a time (RowgroupReader, the digests' columns), each it names digested and kept unpaired -- keyed, by
	//! the key's digest; else (rid_moves) by its _mssql_rid --, handed to the unpaired rows' partitions a chunk at a
	//! time (review of 1d: a rowgroup is up to a million rows). D17 as the scan's: its open, then each chunk, held
	//! while it is used.
	void DigestJob(CollectTask &task, size_t j) {
		const CompressedJob &job = compressed_->Jobs()[j];
		const ChangeSide &side = job.old_side ? *before_ : now_;
		const auto &ip = side.columnstore->index.partitions[job.index_partition];
		const auto &g = ip.rowgroups[job.rowgroup];
		const CatalogTable &table = job.old_side ? *data_.old_table : *data_.new_table;
		const std::vector<int32_t> &columns = digests_->Columns(job.old_side);
		if (!task.digest_scratch) {
			task.digest_scratch = digests_->NewScratch(context_);
		}
		const auto hbcolid = columnstore::HbColIds(*side.data.catalog->tables, table.object_id, ip.columnstore);
		std::vector<int32_t> hbcolids;
		for (int32_t id : columns) {
			auto h = hbcolid.find(id);
			if (h != hbcolid.end()) {
				hbcolids.push_back(h->second);
			}
		}
		CollectMemoryHold held(memory_);
		held.Hold(columnstore::RowgroupReader::OpenBytes(ip, g, hbcolids));
		columnstore::RowgroupReader reader(side.data.Store(), *side.data.catalog->tables, table, ip, g, columns,
										   data_.forms, nullptr, columnstore::BlobPageFetch(),
										   columnstore::BlobReadRunner(), LobLeavesAhead(),
										   &primaries_[job.old_side ? 1 : 0]);
		const uint64_t allowance = reader_allowance_[job.old_side ? 1 : 0];
		if (allowance != 0) {
			// The scan's rule, at the allowance its side's stager is sized to (over the columns it stages; review of
			// spec 089 PR 1d).
			reader.LimitBytes(std::max<uint64_t>(1, allowance / 2));
		}
		DataChunk chunk, picked;
		chunk.Initialize(Allocator::Get(context_), reader.Types());
		picked.Initialize(Allocator::Get(context_), reader.Types());
		CompressedChanges::ListCursor list(*compressed_, job);
		uint32_t next = 0;
		bool listed_left = list.Next(next);
		SelectionVector sel(STANDARD_VECTOR_SIZE);
		std::vector<uint32_t> tuples;
		while (true) {
			if (context_.IsInterrupted()) {
				throw InterruptException();
			}
			held.Hold(reader.HeldBytes() + 2 * reader.PeekChunkBytes());
			chunk.Reset();
			const bool more = reader.Next(chunk);
			idx_t count = 0;
			tuples.clear();
			for (idx_t r = 0; r < chunk.size(); r++) {
				const uint32_t tuple = reader.Tuples()[r];
				while (listed_left && next < tuple) {
					listed_left = list.Next(next);
				}
				const bool listed = listed_left && next == tuple;
				if (listed != job.except) {
					sel.set_index(count++, r);
					tuples.push_back(tuple);
				}
			}
			if (count > 0) {
				picked.Reset();
				for (idx_t c = 0; c < chunk.ColumnCount(); c++) {
					picked.data[c].Slice(chunk.data[c], sel, count);
				}
				picked.SetChildCardinality(count);
				digests_->Of(context_, *task.digest_scratch, job.old_side, picked, count, task.full, task.keys);
				for (idx_t k = 0; k < count; k++) {
					LoneRow lone;
					lone.item.old_side = job.old_side;
					lone.item.partition = j;
					lone.item.page.file = ChangeItem::COMPRESSED_FILE;
					lone.item.page.page = static_cast<uint32_t>(job.rowgroup_id);
					lone.item.slot = tuples[k];
					lone.item.work = works_ + j;
					lone.rid =
						digests_->Keyed() ? task.keys[k] : CompressedRowId(job.columnstore, job.rowgroup_id, tuples[k]);
					lone.record = task.full[k];
					task.lone.push_back(std::move(lone));
				}
				lone_->Add(task.appender, task.lone);  // into the partitions, which spill
				task.lone.clear();
			}
			if (!more) {
				break;
			}
		}
	}

	ClientContext &context_;
	const TableChangesBindData &data_;
	std::shared_ptr<const WrittenPages> written_;  // spec 090 C3: the step's written pages, when known
	const ChangeSide &now_;
	const ChangeSide *before_;
	CollectMemory &memory_;
	const PageStore &new_store_;
	const PageStore *old_store_ = nullptr;
	std::vector<int32_t> newer_columns_, older_columns_;  // the two tables' column ids, sorted (OffRowCheck)
	ValueForm form_;									  // how rows are compared by value (ReadPageRows)
	std::string name_;
	bool sha256_;
	Lsn watermark_;
	//! Accelerated database recovery, a differential over the older state's full: a transaction open at the older
	//! state's end had changed the table. Its rows are on the full's pages, undone in the older state; its COMMIT (or,
	//! the copies read as they are, its abort) writes no page, so no page the differential holds says so.
	bool older_undone_ = false;
	LobPageFetch new_fetch_, old_fetch_;
	LobPageFetch new_hash_fetch_, old_hash_fetch_;	// HashFetchOf where a state leaves out some of the table
	PageOwnerIndex old_owners_, new_owners_;
	std::vector<uint64_t> changed_lob_;	 // PageKeyOf, sorted
	bool lob_changed_ = false;
	bool off_row_table_ = false;
	//! The work list (WorkAt): a segment a partition's page list, each from its place `start` in the list.
	struct WorkSegment {
		uint64_t start = 0;
		size_t partition = 0;
		WorkKind kind = WorkKind::Compare;
		ChangeCause cause = ChangeCause::None;
		const std::vector<PagePointer> *pages = nullptr;
	};
	std::vector<WorkSegment> segments_;
	mutable std::mutex versions_lock_;	// KeptVersions: each state's, the newer's first, none in use
	mutable std::vector<unique_ptr<PageVersions>> versions_[2];
	//! ReadAhead: the works below it had their pages fetched (or never will), one task fetching at a time.
	std::atomic<uint64_t> fetched_to_{0};
	std::mutex fetch_lock_;
	//! The next window's stretches (ReadAheadWindow), under fetch_lock_: few at first, for a LIMIT.
	size_t window_stretches_ = 8;
	bool said_ahead_ = false;
	std::atomic<bool> said_error_{false};  // one WARNING for all the windows (ReportWarmUpErrors)
	uint64_t works_ = 0;				   // the list's length

	void AddSegment(bool old_side, size_t partition, WorkKind kind, ChangeCause cause) {
		const auto &pages = *(old_side ? before_ : &now_)->cursors[partition].pages;
		if (pages.empty()) {
			return;
		}
		WorkSegment segment;
		segment.start = works_;
		segment.partition = partition;
		segment.kind = kind;
		segment.cause = cause;
		segment.pages = &pages;
		segments_.push_back(segment);
		works_ += pages.size();
	}
	std::unique_ptr<LoneRows> lone_;
	std::unique_ptr<CompressedChanges> compressed_;	 // a columnstore's (spec 089 PR 1d)
	std::unique_ptr<ColumnstoreDigests> digests_;	 // a columnstore's, when its rows are paired (spec 089 PR 1d)
	//! A columnstore's shared primary dictionaries, its jobs' readers', a cache a state (the newer's, the older's): a
	//! primary is decoded as its state's table reads the column (review of spec 089 PR 1d).
	columnstore::PrimaryDictionaries primaries_[2];
	std::function<void(const std::string &)> say_unread_ = [](const std::string &) {};
	uint64_t reader_allowance_[2] = {0, 0};	 // each side's chunk allowance (LimitReaders), the newer's first
	bool rid_moves_ = false;
	std::unique_ptr<LoneRows> by_rid_;	// under rid_moves: the rows no value paired, by _mssql_rid
	std::unique_ptr<PlacedChanges> placed_;
	std::atomic<size_t> active_{0};
	std::atomic<bool> paired_{false};
};

ChangeCollector::ChangeCollector(ClientContext &context, const TableChangesBindData &data, const ChangeSide &now,
								 const ChangeSide *before, const WholeRowsets &whole, CollectMemory &memory,
								 bool sha256, std::shared_ptr<const WrittenPages> written)
	: impl_(new Impl(context, data, now, before, whole, memory, sha256, std::move(written))) {}
ChangeCollector::~ChangeCollector() = default;

size_t ChangeCollector::Units() const {
	return impl_->Units();
}
const CompressedChanges *ChangeCollector::Compressed() const {
	return impl_->Compressed();
}
void ChangeCollector::SayUnread(std::function<void(const std::string &)> say) {
	impl_->SayUnread(std::move(say));
}
void ChangeCollector::LimitReaders(uint64_t new_allowance, uint64_t old_allowance) {
	impl_->LimitReaders(new_allowance, old_allowance);
}
std::shared_ptr<CollectTask> ChangeCollector::NewTask() const {
	return std::make_shared<CollectTask>();
}
void ChangeCollector::CollectUnit(CollectTask &task, size_t unit, std::vector<ChangeItem> &items) {
	task.items.clear();
	impl_->CollectUnit(task, unit);
	items.swap(task.items);
}
void ChangeCollector::HandIn(CollectTask &task) {
	impl_->HandIn(task);
}
void ChangeCollector::Enter() {
	impl_->Enter();
}
idx_t ChangeCollector::LonePartitions() const {
	return impl_->LonePartitions();
}
bool ChangeCollector::Leave(CollectTask &task) {
	return impl_->Leave(task);
}
void ChangeCollector::PlaceAll(ClientContext &context) {
	impl_->PlaceAll(context);
}
bool ChangeCollector::TakePlaced(ClientContext &context, std::vector<ChangeItem> &items, uint64_t &bytes) {
	return impl_->TakePlaced(context, items, bytes);
}
void ChangeCollector::ReleaseItems(uint64_t bytes) {
	impl_->ReleaseItems(bytes);
}

namespace {

//! The slots of the page's live forwarded records whose rows have left them (VersionResolver::Left).
std::vector<uint16_t> LeftRecords(const PageStore &store, const Page &page, bool cd, const std::string &what,
								  PageVersions &versions) {
	std::vector<uint16_t> left;
	const size_t slots = page.header.slot_count;
	if (PAGE_HEADER_SIZE + 2 * slots > page.bytes.size()) {
		throw FormatError("backup: page " + page.header.page_id.ToString() + " has " + std::to_string(slots) +
						  " slots, more than an 8 KB page holds");
	}
	const size_t slot_array = page.bytes.size() - 2 * slots;
	CdRecord record;
	for (size_t slot = 0; slot < slots; slot++) {
		const uint8_t *entry = page.bytes.data() + page.bytes.size() - 2 - 2 * slot;
		const size_t offset = entry[0] | (entry[1] << 8);
		if (offset < PAGE_HEADER_SIZE || offset >= slot_array) {
			continue;  // a freed slot, or one its reader refuses
		}
		const uint8_t *bytes = page.bytes.data() + offset;
		RecordPlace home, place;
		if (cd) {
			if (((*bytes >> 2) & 7) != CD_TYPE_FORWARDED) {
				continue;
			}
			ReadCdBytes(bytes, slot_array - offset, what.c_str(), record);
			record.BackPointer(home.page, home.file, home.slot);
		} else {
			if (((*bytes >> 1) & 7) != RECORD_FORWARDED) {
				continue;
			}
			const RecordView view = ReadRecordBytes(bytes, slot_array - offset, 0, what.c_str());
			if (view.GhostForwarded()) {
				continue;
			}
			const RowLocation at = ForwardedFrom(view, what);
			home.file = at.page.file;
			home.page = at.page.page;
			home.slot = at.slot;
		}
		place.file = page.header.page_id.file;
		place.page = page.header.page_id.page;
		place.slot = static_cast<uint16_t>(slot);
		if (versions.Left(store, home, place, cd ? TaggedForm::Compressed : TaggedForm::FixedVar)) {
			left.push_back(place.slot);
		}
	}
	return left;
}

}  // namespace

bool PutInState(const PageStore &store, PageVersions &versions, Page &page, int compression, const std::string &what) {
	page.moved.clear();	 // the page read before into the same object
	if (!store.RowVersions()) {
		return true;
	}
	const bool cd = compression != 0;
	const std::vector<uint16_t> left = LeftRecords(store, page, cd, what, versions);
	VersionResolver *resolver = versions.Of(page);
	if (!resolver && left.empty()) {
		return true;
	}
	const TaggedForm form = cd ? TaggedForm::Compressed : TaggedForm::FixedVar;
	const std::string where = "backup: page " + page.header.page_id.ToString() + " of " + what;
	// Recovery's page: its slots' records, a PAGE page's in ROW form against its compression information.
	RecoveredPage state = RecoveredPage::FromCopy(page, cd, compression == 2);
	ResolvedRecord resolved;
	bool any = !left.empty();
	for (uint16_t slot : left) {
		state.slots[slot].clear();
	}
	for (size_t slot = 0; resolver && slot < state.slots.size(); slot++) {
		std::string &record = state.slots[slot];
		if (record.empty()) {
			continue;  // a freed slot
		}
		const uint8_t *bytes = reinterpret_cast<const uint8_t *>(record.data());
		const uint8_t type = cd ? (*bytes >> 2) & 7 : (*bytes >> 1) & 7;
		if (type == (cd ? CD_TYPE_STUB : RECORD_FORWARDING_STUB) || !PageVersions::Tagged(bytes, form)) {
			continue;
		}
		any = true;
		RecordPlace place;
		place.file = page.header.page_id.file;
		place.page = page.header.page_id.page;
		place.slot = static_cast<uint16_t>(slot);
		resolver->Resolve(bytes, record.size(), form, what.c_str(), resolved, &place);
		switch (resolved.outcome) {
		case ResolvedRecord::Outcome::NoRow:
			record.clear();
			break;
		case ResolvedRecord::Outcome::Rebuilt:
			// A moved row's version may be from before the move, with no back pointer: its first place, by the page's
			// own record, is kept beside the page.
			if (resolved.moved || type == (cd ? CD_TYPE_FORWARDED : RECORD_FORWARDED)) {
				Page::MovedRow m;
				m.slot = static_cast<uint16_t>(slot);
				if (resolved.moved) {
					m.home.file = resolved.home.file;
					m.home.page = resolved.home.page;
					m.home_slot = resolved.home.slot;
				} else if (cd) {
					CdRecord stored;
					ReadCdBytes(bytes, record.size(), what.c_str(), stored);
					stored.BackPointer(m.home.page, m.home.file, m.home_slot);
				} else {
					const RowLocation home =
						ForwardedFrom(ReadRecordBytes(bytes, record.size(), 0, what.c_str()), what);
					m.home = home.page;
					m.home_slot = home.slot;
				}
				page.moved.push_back(m);
			}
			record = RecordWithoutVersion(
				std::string(reinterpret_cast<const char *>(resolved.bytes.data()), resolved.bytes.size()), cd,
				what.c_str());
			break;
		case ResolvedRecord::Outcome::AsStored:
			record = RecordWithoutVersion(record, cd, what.c_str());
			break;
		case ResolvedRecord::Outcome::NotFound:
			throw FormatError(where + " slot " + std::to_string(slot) +
							  ": the row's version is not found: " + resolved.why);
		}
	}
	if (!any) {
		return true;
	}
	std::vector<uint8_t> out(PAGE_SIZE, 0);
	std::string why;
	// The rows an aborted transaction shrank may have given their room to others since: with their versions before it
	// the page takes more than 8 KB. No page of the database, only the readers' here: laid out in as much as a slot's
	// offset reaches.
	static constexpr size_t WIDE_PAGE_SIZE = 65536;
	if (!state.Render(out, &why) && !(why.empty() && state.Render(out, &why, WIDE_PAGE_SIZE))) {
		throw FormatError(where +
						  ": its rows in the state's versions (accelerated database recovery) are not laid out" +
						  (why.empty() ? "" : " (" + why + ")"));
	}
	page.bytes = std::move(out);
	page.header.slot_count = static_cast<uint16_t>(
		page.bytes[22] | (page.bytes[23] << 8));  // as rendered: Render may drop trailing empty slots
	page.versions = nullptr;
	return true;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
