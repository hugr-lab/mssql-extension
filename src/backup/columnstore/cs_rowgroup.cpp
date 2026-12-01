#include "backup/columnstore/cs_rowgroup.hpp"

#include "backup/backup_record.hpp"
#include "backup/backup_type_forms.hpp"
#include "backup/columnstore/cs_container.hpp"
#include "backup/columnstore/cs_dictionary.hpp"
#include "backup/columnstore/cs_segment.hpp"
#include "backup/columnstore/cs_values.hpp"
#include "backup/columnstore/cs_vectors.hpp"
#include "backup/columnstore/cs_vld.hpp"
#include "codec/staging/column_staging.hpp"
#include "duckdb/common/types/selection_vector.hpp"
#include "duckdb/common/vector/constant_vector.hpp"

#include <algorithm>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

namespace {

const SysRowset &RowsetOf(const BootstrapTables &tables, int32_t object_id, uint64_t rowset_id,
						  const std::string &what) {
	for (const SysRowset *r : tables.RowsetsOf(object_id)) {
		if (r->rowset_id == rowset_id) {
			return *r;
		}
	}
	throw FormatError("backup: " + what + ": rowset " + std::to_string(rowset_id) + " is not one of its rowsets");
}

//! A blob of the columnstore, unwrapped when its version says it is wrapped.
std::string ReadUnwrapped(const PageStore &store, uint64_t lob_unit, const std::string &data_ptr, int64_t size,
						  uint32_t version, const std::string &what) {
	std::string stored = ReadBlob(store, lob_unit, data_ptr, size, what);
	if (!(version & BLOB_WRAPPED)) {
		return stored;
	}
	return UnwrapBlob(reinterpret_cast<const uint8_t *>(stored.data()), stored.size(), uint64_t(1) << 31, what);
}

//! The value bytes a chunk of a rowgroup stages at most through its encoding-5 columns: half the codec's per-chunk
//! payload budget (a code-page value counts twice there, a UTF-16 one carries its delimiter), one row at least.
constexpr uint64_t CHUNK_VALUE_BYTES = codec::staging::STAGING_CHUNK_PAYLOAD_BUDGET_BYTES / 2;

}  // namespace

DeleteBitmap DeleteBitmap::Read(const PageStore &store, const BootstrapTables &tables, int32_t object_id,
								uint64_t rowset_id, const std::string &what) {
	DeleteBitmap bitmap;
	if (rowset_id == 0) {
		return bitmap;
	}
	const SysRowset &rowset = RowsetOf(tables, object_id, rowset_id, what);
	RowsetLayout layout = tables.LayoutOf(object_id, rowset);
	layout.table = what + "'s delete bitmap";
	if (layout.columns.size() != 2) {
		throw FormatError("backup: " + layout.table + " has " + std::to_string(layout.columns.size()) +
						  " columns, not (rowgroup, tuple)");
	}
	auto value = [&layout](const SystemRow &row, size_t k) -> int32_t {
		const SystemValue &v = row.values[k];
		if (v.is_null || v.off_row || v.bytes.size() != 4) {
			throw FormatError("backup: " + layout.table + " holds a value that is no int at " + row.page.ToString() +
							  " slot " + std::to_string(row.slot));
		}
		const auto *b = reinterpret_cast<const uint8_t *>(v.bytes.data());
		return static_cast<int32_t>(static_cast<uint32_t>(b[0]) | static_cast<uint32_t>(b[1]) << 8 |
									static_cast<uint32_t>(b[2]) << 16 | static_cast<uint32_t>(b[3]) << 24);
	};
	// Its records are CD records (PAGE compressed, E5§3.7), read as a system table's are (PageRows: the slot array
	// checked, ghosts skipped, a page's compression information where it has one).
	ForEachRowsetRow(store, tables.InRowUnit(rowset_id, layout.table), layout, [&](const SystemRow &row) {
		const int32_t rowgroup = value(row, 0), tuple = value(row, 1);
		if (tuple < 0) {
			throw FormatError("backup: " + layout.table + " holds tuple " + std::to_string(tuple));
		}
		bitmap.deleted_[rowgroup].push_back(static_cast<uint32_t>(tuple));
	});
	for (auto &d : bitmap.deleted_) {
		std::sort(d.second.begin(), d.second.end());
		d.second.erase(std::unique(d.second.begin(), d.second.end()), d.second.end());
		bitmap.count_ += d.second.size();
	}
	return bitmap;
}

const std::vector<uint32_t> &DeleteBitmap::Of(int32_t rowgroup) const {
	static const std::vector<uint32_t> none;
	auto it = deleted_.find(rowgroup);
	return it == deleted_.end() ? none : it->second;
}

// A COMPRESSED rowgroup being read.
struct ColumnstoreRows::Compressed {
	enum class Kind { Null, Staged, Dictionary, Strings, Vld };
	struct Column {
		Kind kind = Kind::Null;
		bool staged = false;  // staged through the stager (Staged, Vld; a failed one stages NULLs)
		size_t stager_index = 0;
		bool max_column = false;  // a (max) / json column: encoding 5's values carry a prefix (MaxEntry)
		std::string what;
		std::string segment;
		std::unique_ptr<SegmentReader> reader;
		std::unique_ptr<ValueDictionary> value_primary, value_secondary;
		std::unique_ptr<StringDictionary> string_primary, string_secondary;
		std::unique_ptr<SegmentValues> values;
		std::unique_ptr<StringSlots> slots;
		std::unique_ptr<DictionaryColumn> dictionary;
		std::unique_ptr<VldReader> vld;
		// Encoding 5: the values of the window [window_at, window_end) VldReader::Next gave (valid until its next
		// call), a (max) column's parsed (MaxEntry).
		std::vector<const uint8_t *> data;
		std::vector<uint32_t> sizes;
		std::unique_ptr<bool[]> nulls;
		std::vector<MaxEntry> entries;
	};
	int32_t rowgroup = 0;
	uint64_t lob_unit = 0;
	uint64_t rows = 0;
	uint64_t position = 0;
	//! Rows of the encoding-5 columns read ahead of the chunks: a chunk is cut by their bytes (CHUNK_VALUE_BYTES), and
	//! the next one begins with the rest of the window, read once.
	idx_t window_at = 0, window_end = 0;
	const std::vector<uint32_t> *deleted = nullptr;
	size_t next_deleted = 0;
	std::vector<Column> columns;
	std::unique_ptr<RecordStager> stager;
};

// A delta store being read: its pages and the next slot.
struct ColumnstoreRows::Delta {
	const RowsetLayout *layout = nullptr;
	const SysAllocUnit *unit = nullptr;
	std::vector<PagePointer> pages;
	size_t next_page = 0;
	Page page;
	std::vector<uint16_t> offsets;	// the page's, by slot (CheckedSlotOffsets)
	bool have_page = false;
	uint16_t next_slot = 0;
	std::unique_ptr<RecordStager> stager;
};

ColumnstoreRows::ColumnstoreRows(const PageStore &store, const BootstrapTables &tables, const CatalogTable &table,
								 const ColumnstoreIndex &index, std::vector<int32_t> column_ids, const TypeForms &forms)
	: store_(store), tables_(tables), table_(table), index_(index), column_ids_(std::move(column_ids)), forms_(forms) {
	types_ = RecordStager(table_, column_ids_, forms_).Types();
	for (size_t p = 0; p < index_.partitions.size(); p++) {
		const auto &rowgroups = index_.partitions[p].rowgroups;
		for (size_t g = 0; g < rowgroups.size(); g++) {
			const RowgroupState state = rowgroups[g].State();
			if (state == RowgroupState::Compressed ||
				((state == RowgroupState::Open || state == RowgroupState::Closed) && rowgroups[g].delta_store != 0)) {
				units_.push_back({p, g});
			}
		}
	}
	fetch_ = [this](const PagePointer &at, Page &out) {
		store_.ReadLive(at.file, at.page, out, "a delta store's LOB");
	};
}

ColumnstoreRows::~ColumnstoreRows() = default;

void ColumnstoreRows::Note(const std::string &what) {
	if (std::find(notes_.begin(), notes_.end(), what) == notes_.end()) {
		notes_.push_back(what);
	}
}

void ColumnstoreRows::Close() {
	auto keep = [this](const std::vector<RecordStager::TypeNote> &notes) {
		type_notes_.insert(type_notes_.end(), notes.begin(), notes.end());
	};
	if (compressed_) {
		if (compressed_->stager) {
			keep(compressed_->stager->TypeNotes());
		}
		for (const auto &k : compressed_->columns) {
			if (k.dictionary) {
				keep(k.dictionary->TypeNotes());
			}
		}
	}
	if (delta_) {
		keep(delta_->stager->TypeNotes());
	}
	compressed_.reset();
	delta_.reset();
}

bool ColumnstoreRows::Open() {
	Close();
	if (next_unit_ == units_.size()) {
		return false;
	}
	const Unit unit = units_[next_unit_++];
	const ColumnstorePartition &p = index_.partitions[unit.partition];
	const Rowgroup &g = p.rowgroups[unit.rowgroup];
	const std::string where = table_.schema_name + "." + table_.name + " partition " +
							  std::to_string(p.partition_number) + " rowgroup " + std::to_string(g.id);
	if (g.State() != RowgroupState::Compressed) {
		// A delta store: a rowstore of the table's columns, read as a rowstore table is, through the layout the
		// catalog model checked (CatalogRowgroup::layout: declared types, unpadded columns, added defaults).
		const RowsetLayout *layout = nullptr;
		for (const auto &cp : table_.partitions) {
			for (const auto &cg : cp.rowgroups) {
				if (cp.partition_number == p.partition_number && cg.id == g.id &&
					cg.layout != CatalogRowgroup::NO_LAYOUT && cg.layout < table_.layouts.size()) {
					layout = &table_.layouts[cg.layout];
				}
			}
		}
		if (!layout) {
			throw FormatError("backup: " + where + "'s delta store has no layout the catalog could check (" +
							  table_.reason + ")");
		}
		if (layout->compression != 0) {
			throw FormatError("backup: " + where + "'s delta store is compressed (level " +
							  std::to_string(layout->compression) + "), where a delta store is a plain rowstore");
		}
		delta_.reset(new Delta());
		Delta &d = *delta_;
		d.layout = layout;
		d.unit = &tables_.InRowUnit(g.delta_store, where + "'s delta store");
		d.pages = UnitPages(store_, *d.unit);
		std::sort(d.pages.begin(), d.pages.end(), [](const PagePointer &x, const PagePointer &y) {
			return x.file != y.file ? x.file < y.file : x.page < y.page;
		});
		d.pages.erase(std::unique(d.pages.begin(), d.pages.end(),
								  [](const PagePointer &x, const PagePointer &y) {
									  return x.file == y.file && x.page == y.page;
								  }),
					  d.pages.end());
		d.stager.reset(new RecordStager(table_, column_ids_, forms_));
		d.stager->UseLayout(*d.layout);
		d.stager->UseValuePrefix();	 // its (max) / json values carry E5§3.5's prefix byte (measured)
		LobUnits units;
		const SysAllocUnit *lob = tables_.FindLobUnit(g.delta_store);
		units.lob = lob ? lob->auid : 0;
		d.stager->UseOffRow(&fetch_, units);
		return true;
	}
	compressed_.reset(new Compressed());
	Compressed &c = *compressed_;
	c.rowgroup = g.id;
	c.lob_unit = p.lob_unit;
	c.rows = static_cast<uint64_t>(std::max<int64_t>(g.row_count, 0));
	auto bitmap = bitmaps_.find(unit.partition);
	if (bitmap == bitmaps_.end()) {
		bitmap = bitmaps_
					 .emplace(unit.partition, DeleteBitmap::Read(store_, tables_, index_.object_id, p.delete_bitmap,
																 table_.schema_name + "." + table_.name))
					 .first;
	}
	c.deleted = &bitmap->second.Of(g.id);
	if (!c.deleted->empty() && c.deleted->back() >= c.rows) {
		// Invariant 4: the rowgroup's rows are row_count less its bitmap's tuples; one past them deletes nothing.
		Note(where + ": its delete bitmap holds tuple " + std::to_string(c.deleted->back()) + ", past its " +
			 std::to_string(c.rows) + " rows (ignored)");
	}
	std::map<int32_t, int32_t> hbcolid;	 // column id -> hbcolid
	for (const auto &m : ColumnsOf(tables_, index_.object_id, p.columnstore)) {
		hbcolid[m.column_id] = m.hbcolid;
	}
	std::vector<int32_t> staged_ids;
	c.columns.resize(column_ids_.size());
	for (size_t i = 0; i < column_ids_.size(); i++) {
		const CatalogColumn *col = nullptr;
		for (const auto &x : table_.columns) {
			col = x.column_id == column_ids_[i] ? &x : col;
		}
		Compressed::Column &k = c.columns[i];
		k.what = where + " column " + (col ? col->name : std::to_string(column_ids_[i]));
		auto h = hbcolid.find(column_ids_[i]);
		const Segment *s = col && h != hbcolid.end() ? p.FindSegment(g.id, h->second) : nullptr;
		if (!s) {
			Note(k.what + ": no segment, read as NULL");
			continue;
		}
		if (s->row_count != g.row_count) {
			// Invariant 2: every column of a rowgroup yields its rows.
			Note(k.what + ": a segment of " + std::to_string(s->row_count) + " rows in a rowgroup of " +
				 std::to_string(g.row_count) + ", read as NULL");
			continue;
		}
		k.max_column = col->max_length == -1 || IsJsonColumn(*col);
		const RecordForm form = RecordForm::Of(col->system_type_id, col->precision, col->scale);
		try {
			k.segment = ReadUnwrapped(store_, p.lob_unit, s->data_ptr, s->on_disk_size, s->version, k.what);
			const uint8_t *bytes = reinterpret_cast<const uint8_t *>(k.segment.data());
			auto value_dictionary = [&](int32_t id, std::unique_ptr<ValueDictionary> &out) -> int64_t {
				const Dictionary *d = id >= 0 ? p.FindDictionary(s->hbcolid, id) : nullptr;
				if (!d) {
					return 0;
				}
				const std::string blob = ReadUnwrapped(store_, p.lob_unit, d->data_ptr, d->on_disk_size, d->version,
													   k.what + " dictionary " + std::to_string(id));
				out.reset(new ValueDictionary(reinterpret_cast<const uint8_t *>(blob.data()), blob.size(), k.what));
				return d->last_id;
			};
			auto string_dictionary = [&](int32_t id, std::unique_ptr<StringDictionary> &out) -> int64_t {
				const Dictionary *d = id >= 0 ? p.FindDictionary(s->hbcolid, id) : nullptr;
				if (!d) {
					return 0;
				}
				const std::string blob = ReadUnwrapped(store_, p.lob_unit, d->data_ptr, d->on_disk_size, d->version,
													   k.what + " dictionary " + std::to_string(id));
				out.reset(new StringDictionary(reinterpret_cast<const uint8_t *>(blob.data()), blob.size(),
											   uint64_t(1) << 31, k.what));
				return d->last_id;
			};
			switch (s->encoding) {
			case 1:
			case 4:
				k.reader.reset(new SegmentReader(bytes, k.segment.size(), s->encoding == 4, c.rows, k.what));
				k.values.reset(new SegmentValues(*s, form, nullptr, 0, nullptr, k.what));
				k.kind = Compressed::Kind::Staged;
				break;
			case 2: {
				k.reader.reset(new SegmentReader(bytes, k.segment.size(), false, c.rows, k.what));
				const int64_t last = value_dictionary(s->primary_dictionary, k.value_primary);
				value_dictionary(s->secondary_dictionary, k.value_secondary);
				k.values.reset(
					new SegmentValues(*s, form, k.value_primary.get(), last, k.value_secondary.get(), k.what));
				k.dictionary.reset(new DictionaryColumn(table_, col->column_id, forms_, *k.values));
				k.kind = Compressed::Kind::Dictionary;
				break;
			}
			case 3: {
				k.reader.reset(new SegmentReader(bytes, k.segment.size(), false, c.rows, k.what));
				const int64_t last = string_dictionary(s->primary_dictionary, k.string_primary);
				string_dictionary(s->secondary_dictionary, k.string_secondary);
				k.slots.reset(new StringSlots(*s, k.string_primary.get(), last, k.string_secondary.get(), k.what));
				StringEntries entries(k.string_primary.get(), k.string_secondary.get(), k.max_column, &store_,
									  p.lob_unit, k.what);
				k.dictionary.reset(new DictionaryColumn(table_, col->column_id, forms_, entries, true));
				k.kind = Compressed::Kind::Strings;
				break;
			}
			case 5:
				k.vld.reset(new VldReader(bytes, k.segment.size(), c.rows, form, k.what));
				k.data.resize(STANDARD_VECTOR_SIZE);
				k.sizes.resize(STANDARD_VECTOR_SIZE);
				k.nulls.reset(new bool[STANDARD_VECTOR_SIZE]);
				k.kind = Compressed::Kind::Vld;
				break;
			default:
				Note(k.what + ": encoding " + std::to_string(s->encoding) + ", read as NULL");
				break;
			}
		} catch (FormatError &e) {
			Note(std::string(e.what()) + " -- " + k.what + " read as NULL");
			const std::string what = k.what;
			k = Compressed::Column();
			k.what = what;
		}
		if (k.kind == Compressed::Kind::Staged || k.kind == Compressed::Kind::Vld) {
			k.staged = true;
			k.stager_index = staged_ids.size();
			staged_ids.push_back(column_ids_[i]);
		}
	}
	if (!staged_ids.empty()) {
		c.stager.reset(new RecordStager(table_, staged_ids, forms_));
	}
	return true;
}

bool ColumnstoreRows::NextCompressed(DataChunk &out) {
	Compressed &c = *compressed_;
	// From here on column k is NULL in this rowgroup (D5): its rows before stay as read.
	auto fail = [&](Compressed::Column &k, const std::string &why) {
		Note(why + " -- " + k.what + " read as NULL from row " + std::to_string(c.position));
		k.kind = Compressed::Kind::Null;
	};
	while (c.position < c.rows) {
		if (c.window_at == c.window_end) {
			// The encoding-5 columns' next values, a vector's at most.
			const idx_t n = static_cast<idx_t>(std::min<uint64_t>(STANDARD_VECTOR_SIZE, c.rows - c.position));
			for (auto &k : c.columns) {
				if (k.kind != Compressed::Kind::Vld) {
					continue;
				}
				try {
					k.vld->Next(n, k.data.data(), k.sizes.data(), k.nulls.get());
					if (k.max_column) {
						// A (max) / json value by value carries its prefix: inline, or off row (MaxEntry).
						k.entries.resize(n);
						for (idx_t r = 0; r < n; r++) {
							if (!k.nulls[r]) {
								k.entries[r] = ParseMaxEntry(k.data[r], k.sizes[r], k.what);
							}
						}
					}
				} catch (FormatError &e) {
					fail(k, e.what());
				}
			}
			c.window_at = 0;
			c.window_end = n;
		}
		// The chunk's rows: the window's rest, cut where its encoding-5 values pass CHUNK_VALUE_BYTES (one row at
		// least), so a chunk of long values stays under the codec's payload budget whatever its row count.
		idx_t n = 0;
		uint64_t bytes = 0;
		while (c.window_at + n < c.window_end) {
			const idx_t r = c.window_at + n;
			uint64_t row_bytes = 0;
			for (const auto &k : c.columns) {
				if (k.kind == Compressed::Kind::Vld && !k.nulls[r]) {
					row_bytes += !k.max_column			? k.sizes[r]
								 : k.entries[r].off_row ? k.entries[r].length
														: k.entries[r].size;
				}
			}
			if (n > 0 && bytes + row_bytes > CHUNK_VALUE_BYTES) {
				break;
			}
			bytes += row_bytes;
			n++;
		}
		out.Reset();
		std::vector<Vector *> targets;
		for (size_t i = 0; i < c.columns.size(); i++) {
			if (c.columns[i].staged) {
				targets.push_back(&out.data[i]);
			}
		}
		if (c.stager) {
			c.stager->BeginChunk(targets);
		}
		std::vector<int64_t> ids(n);
		std::vector<uint8_t> records;
		std::vector<uint32_t> slots(n);
		std::vector<const uint8_t *> data(n);
		std::vector<uint32_t> sizes(n);
		std::unique_ptr<bool[]> nulls(new bool[n]);
		std::vector<std::string> resolved;
		for (size_t i = 0; i < c.columns.size(); i++) {
			Compressed::Column &k = c.columns[i];
			try {
				switch (k.kind) {
				case Compressed::Kind::Staged:
					k.reader->Next(ids.data(), n);
					records.resize(static_cast<size_t>(n) * k.values->Form().width);
					k.values->Records(ids.data(), n, records.data(), nulls.get());
					c.stager->StageColumn(k.stager_index, records.data(), nulls.get(), n);
					break;
				case Compressed::Kind::Vld: {
					const idx_t at = c.window_at;
					if (k.max_column) {
						resolved.clear();
						resolved.reserve(n);
						for (idx_t r = 0; r < n; r++) {
							nulls[r] = k.nulls[at + r];
							if (nulls[r]) {
								continue;
							}
							const MaxEntry &e = k.entries[at + r];
							if (e.off_row) {
								resolved.push_back(ReadOffRowEntry(store_, c.lob_unit, e.pointer, e.length, k.what));
								data[r] = reinterpret_cast<const uint8_t *>(resolved.back().data());
								sizes[r] = e.length;
							} else {
								data[r] = e.data;
								sizes[r] = e.size;
							}
						}
						c.stager->StageColumnBytes(k.stager_index, data.data(), sizes.data(), nulls.get(), n);
					} else {
						c.stager->StageColumnBytes(k.stager_index, k.data.data() + at, k.sizes.data() + at,
												   k.nulls.get() + at, n);
					}
					break;
				}
				case Compressed::Kind::Dictionary:
					k.reader->Next(ids.data(), n);
					k.dictionary->Slice(*k.values, ids.data(), n, out.data[i]);
					break;
				case Compressed::Kind::Strings:
					k.reader->Next(ids.data(), n);
					k.slots->Slots(ids.data(), n, slots.data());
					k.dictionary->Slice(slots.data(), n, out.data[i]);
					break;
				case Compressed::Kind::Null:
					break;
				}
			} catch (FormatError &e) {
				// Thrown before the column was staged (StageColumn / StageColumnBytes check every value first), so
				// the column takes this chunk's NULLs below.
				fail(k, e.what());
			}
			if (k.kind == Compressed::Kind::Null) {
				if (k.staged) {
					std::fill(nulls.get(), nulls.get() + n, true);
					c.stager->StageColumnBytes(k.stager_index, data.data(), sizes.data(), nulls.get(), n);
				} else {
					ConstantVector::SetNull(out.data[i], count_t(n));
				}
			}
		}
		if (c.stager) {
			c.stager->CommitColumns(n);
			c.stager->FinalizeChunk();
		}
		out.SetChildCardinality(n);
		// The deleted tuples of [position, position + n) dropped (the delete bitmap, ascending).
		const uint64_t from = c.position;
		c.position += n;
		c.window_at += n;
		const auto &deleted = *c.deleted;
		while (c.next_deleted < deleted.size() && deleted[c.next_deleted] < from) {
			c.next_deleted++;
		}
		if (c.next_deleted == deleted.size() || deleted[c.next_deleted] >= c.position) {
			compressed_rows += n;
			return true;
		}
		SelectionVector sel(n);
		idx_t kept = 0;
		for (idx_t r = 0; r < n; r++) {
			if (c.next_deleted < deleted.size() && deleted[c.next_deleted] == from + r) {
				c.next_deleted++;
				deleted_rows++;
				continue;
			}
			sel.set_index(kept++, r);
		}
		if (kept == 0) {
			continue;
		}
		out.Slice(sel, kept);
		compressed_rows += kept;
		return true;
	}
	return false;
}

bool ColumnstoreRows::NextDelta(DataChunk &out) {
	Delta &d = *delta_;
	out.Reset();
	d.stager->BeginChunk(out);
	const std::string what = table_.schema_name + "." + table_.name + "'s delta store";
	while (!d.stager->Full()) {
		if (!d.have_page) {
			if (d.next_page == d.pages.size()) {
				break;
			}
			if (!ReadUnitDataPage(store_, *d.unit, d.pages[d.next_page++], what, d.page)) {
				continue;
			}
			// The slot array checked as the rowstore's readers check it: within the page, no two slots at one
			// record, no record running into the next.
			d.offsets = CheckedSlotOffsets(d.page, what + " page " + d.page.header.page_id.ToString(), false);
			d.have_page = true;
			d.next_slot = 0;
		}
		if (d.next_slot >= d.offsets.size()) {
			d.have_page = false;
			continue;
		}
		const uint16_t s = d.next_slot++;
		if (d.offsets[s] == 0) {
			continue;  // a freed slot
		}
		const RecordView record = ReadSlot(d.page.bytes.data(), PAGE_SIZE, d.page.header.slot_count, s, what.c_str());
		if (record.Type() != RECORD_PRIMARY) {
			continue;  // ghosts (a delta store's deletes are physical), index records
		}
		d.stager->Append(record);
	}
	d.stager->FinalizeChunk(out);
	delta_rows += out.size();
	return out.size() > 0;
}

bool ColumnstoreRows::Next(DataChunk &out) {
	if (failed_) {
		throw FormatError("backup: " + table_.schema_name + "." + table_.name +
						  ": the columnstore's rows are read on after an error (" + failed_why_ + ")");
	}
	try {
		while (true) {
			if (!compressed_ && !delta_ && !Open()) {
				out.Reset();  // a last chunk whose rows were all deleted leaves none behind
				return false;
			}
			if (compressed_ ? NextCompressed(out) : NextDelta(out)) {
				return true;
			}
			Close();
		}
	} catch (std::exception &e) {
		// A unit read part-way (a bitmap or a delta store page that failed its checks, a delta store row the stager
		// refused) cannot be resumed: its rows would be skipped, silently. The reader is done.
		failed_ = true;
		failed_why_ = e.what();
		throw;
	}
}

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
