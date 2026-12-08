#include "backup/columnstore/cs_rowgroup.hpp"

#include "backup/backup_bytes.hpp"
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
std::string ReadUnwrapped(const BlobPageFetch &fetch, uint64_t lob_unit, const std::string &data_ptr, int64_t size,
						  uint32_t version, const std::string &what, const LobLeavesAhead &ahead) {
	std::string stored = ReadBlob(fetch, lob_unit, data_ptr, size, what, &ahead);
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
								uint64_t rowset_id, const std::string &what, const PageReader &read_page) {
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
	// Its records are CD records (PAGE compressed, E5§3.7), read as a system table's are (ForEachPageRow: the slot
	// array checked, ghosts skipped, a page's compression information where it has one).
	const SysAllocUnit &unit = tables.InRowUnit(rowset_id, layout.table);
	Page page;
	for (const PagePointer &at : UnitPages(store, unit)) {
		if (!(read_page ? read_page(unit, at, page) : ReadUnitDataPage(store, unit, at, layout.table, page))) {
			continue;
		}
		ForEachPageRow(page, layout, [&](const SystemRow &row) {
			const int32_t rowgroup = value(row, 0), tuple = value(row, 1);
			if (tuple < 0) {
				throw FormatError("backup: " + layout.table + " holds tuple " + std::to_string(tuple));
			}
			bitmap.deleted_[rowgroup].push_back(static_cast<uint32_t>(tuple));
		});
	}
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

// A projected column of the rowgroup.
struct RowgroupReader::Column {
	enum class Kind { Null, Staged, Dictionary, Strings, Vld };
	Kind kind = Kind::Null;
	bool staged = false;  // staged through the stager (Staged, Vld; a failed one stages NULLs)
	size_t stager_index = 0;
	bool max_column = false;  // a (max) / json column: encoding 5's values carry a prefix (MaxEntry)
	std::string name;
	std::string what;
	std::string segment;
	std::unique_ptr<SegmentReader> reader;
	std::unique_ptr<ValueDictionary> value_primary, value_secondary;
	std::unique_ptr<StringDictionary> string_primary, string_secondary;
	std::unique_ptr<SegmentValues> values;
	std::unique_ptr<StringSlots> slots;
	std::unique_ptr<DictionaryColumn> dictionary;
	std::unique_ptr<VldReader> vld;
	// Encoding 5: the values of the window [window_at_, window_end_) VldReader::Next gave (valid until its next call),
	// a (max) column's parsed (MaxEntry).
	std::vector<const uint8_t *> data;
	std::vector<uint32_t> sizes;
	std::unique_ptr<bool[]> nulls;
	std::vector<MaxEntry> entries;
};

std::map<int32_t, int32_t> HbColIds(const BootstrapTables &tables, int32_t object_id, uint64_t columnstore) {
	std::map<int32_t, int32_t> out;
	for (const auto &m : ColumnsOf(tables, object_id, columnstore)) {
		out[m.column_id] = m.hbcolid;
	}
	return out;
}

uint64_t RowgroupReader::StoredBytes(const ColumnstorePartition &partition, const Rowgroup &rowgroup,
									 const std::vector<int32_t> &hbcolids, size_t *blobs) {
	uint64_t bytes = 0;
	size_t count = 0;
	for (int32_t h : hbcolids) {
		const Segment *s = partition.FindSegment(rowgroup.id, h);
		if (!s) {
			continue;
		}
		bytes += static_cast<uint64_t>(std::max<int64_t>(s->on_disk_size, 0));
		count++;
		for (int32_t id : {s->primary_dictionary, s->secondary_dictionary}) {
			const Dictionary *d = id >= 0 ? partition.FindDictionary(h, id) : nullptr;
			bytes += d ? static_cast<uint64_t>(std::max<int64_t>(d->on_disk_size, 0)) : 0;
			count += d ? 1 : 0;
		}
	}
	if (blobs) {
		*blobs = count;
	}
	return bytes;
}

RowgroupReader::RowgroupReader(const PageStore &store, const BootstrapTables &tables, const CatalogTable &table,
							   const ColumnstorePartition &p, const Rowgroup &g, std::vector<int32_t> column_ids,
							   const TypeForms &forms, std::shared_ptr<const DeleteBitmap> bitmap, BlobPageFetch fetch,
							   BlobReadRunner run, LobLeavesAhead ahead)
	: store_(store),
	  fetch_(fetch ? std::move(fetch) : StorePageFetch(store)),
	  ahead_(std::move(ahead)),
	  table_(table),
	  column_ids_(std::move(column_ids)),
	  bitmap_(std::move(bitmap)),
	  limit_(CHUNK_VALUE_BYTES) {
	types_ = RecordStager(table_, column_ids_, forms).Types();
	const std::string where = table_.schema_name + "." + table_.name + " partition " +
							  std::to_string(p.partition_number) + " rowgroup " + std::to_string(g.id);
	rowgroup_ = g.id;
	lob_unit_ = p.lob_unit;
	rows_ = static_cast<uint64_t>(std::max<int64_t>(g.row_count, 0));
	// A rowgroup holds at most 2^20 rows (the format's; review of #705: syscsrowgroups' count was taken as it was, and
	// a crafted 56-byte segment then gave 2^32 rows, its tuple ids wrapping in _mssql_rid).
	constexpr uint64_t MAX_ROWGROUP_ROWS = 1ULL << 20;
	if (rows_ > MAX_ROWGROUP_ROWS) {
		throw FormatError("backup: " + where + ": " + std::to_string(rows_) + " rows, past a rowgroup's " +
						  std::to_string(MAX_ROWGROUP_ROWS));
	}
	static const std::vector<uint32_t> none;
	deleted_ = bitmap_ ? &bitmap_->Of(g.id) : &none;
	if (!deleted_->empty() && deleted_->back() >= rows_) {
		// Invariant 4: the rowgroup's rows are row_count less its bitmap's tuples; one past them deletes nothing.
		Note(std::string(), where + ": its delete bitmap holds tuple " + std::to_string(deleted_->back()) +
								", past its " + std::to_string(rows_) + " rows (ignored)");
	}
	const std::map<int32_t, int32_t> hbcolid = HbColIds(tables, table_.object_id, p.columnstore);
	// Spec 088 task 7b: the projected columns' blobs -- each segment and its dictionaries -- read side by side first
	// (`run`), each read whole as it would be one after another; decoded below, in column order, from what was read.
	// A blob whose read failed is read again below, where its error is raised as it is (a pending page, a changed
	// file: the scan's policy). Measured: a rowgroup's 5 columns read one after another were its task's time over a
	// lab link of 20-100 ms.
	struct Prefetched {
		std::string data_ptr;
		int64_t size = 0;
		uint32_t version = 0;
		std::string what;
		std::string bytes;
		bool done = false;
	};
	std::vector<Prefetched> prefetched;
	if (run) {
		for (size_t i = 0; i < column_ids_.size(); i++) {
			const CatalogColumn *col = nullptr;
			for (const auto &x : table_.columns) {
				col = x.column_id == column_ids_[i] ? &x : col;
			}
			auto h = hbcolid.find(column_ids_[i]);
			const Segment *s = col && h != hbcolid.end() ? p.FindSegment(g.id, h->second) : nullptr;
			if (!s || s->row_count != g.row_count) {
				continue;
			}
			const std::string what = where + " column " + col->name;
			prefetched.push_back(Prefetched{s->data_ptr, s->on_disk_size, s->version, what});
			for (int32_t id : {s->primary_dictionary, s->secondary_dictionary}) {
				const Dictionary *d = id >= 0 ? p.FindDictionary(s->hbcolid, id) : nullptr;
				if (d) {
					prefetched.push_back(Prefetched{d->data_ptr, d->on_disk_size, d->version,
													what + " dictionary " + std::to_string(id)});
				}
			}
		}
		if (prefetched.size() > 1) {
			std::vector<std::function<void(const BlobPageFetch &)>> jobs;
			const uint64_t lob_unit = p.lob_unit;
			const LobLeavesAhead *ahead = &ahead_;
			for (auto &w : prefetched) {
				Prefetched *want = &w;
				jobs.push_back([want, lob_unit, ahead](const BlobPageFetch &job_fetch) {
					try {
						want->bytes = ReadUnwrapped(job_fetch, lob_unit, want->data_ptr, want->size, want->version,
													want->what, *ahead);
						want->done = true;
					} catch (std::exception &) {
						want->bytes.clear();  // read again below, its error raised there as it is
					}
				});
			}
			run(jobs);
		} else {
			prefetched.clear();	 // one blob: nothing to read side by side
		}
	}
	// A blob read side by side (moved out: each is taken once), else read now.
	auto read_blob = [&](const std::string &data_ptr, int64_t size, uint32_t version, const std::string &what) {
		for (auto &w : prefetched) {
			if (w.done && w.data_ptr == data_ptr) {
				w.done = false;
				return std::move(w.bytes);
			}
		}
		return ReadUnwrapped(fetch_, p.lob_unit, data_ptr, size, version, what, ahead_);
	};
	std::vector<int32_t> staged_ids;
	for (size_t i = 0; i < column_ids_.size(); i++) {
		const CatalogColumn *col = nullptr;
		for (const auto &x : table_.columns) {
			col = x.column_id == column_ids_[i] ? &x : col;
		}
		columns_.emplace_back(new Column());
		Column &k = *columns_.back();
		k.name = col ? col->name : std::to_string(column_ids_[i]);
		k.what = where + " column " + k.name;
		auto h = hbcolid.find(column_ids_[i]);
		const Segment *s = col && h != hbcolid.end() ? p.FindSegment(g.id, h->second) : nullptr;
		if (!s) {
			Note(k.name, k.what + ": no segment, read as NULL");
		} else if (s->row_count != g.row_count) {
			// Invariant 2: every column of a rowgroup yields its rows.
			Note(k.name, k.what + ": a segment of " + std::to_string(s->row_count) + " rows in a rowgroup of " +
							 std::to_string(g.row_count) + ", read as NULL");
		} else {
			k.max_column = col->max_length == -1 || IsJsonColumn(*col);
			const RecordForm form = RecordForm::Of(col->system_type_id, col->precision, col->scale);
			try {
				k.segment = read_blob(s->data_ptr, s->on_disk_size, s->version, k.what);
				blobs_read++;
				held_bytes_ += k.segment.size();
				const uint8_t *bytes = reinterpret_cast<const uint8_t *>(k.segment.data());
				auto dictionary_blob = [&](int32_t id, std::string &blob) -> const Dictionary * {
					const Dictionary *d = id >= 0 ? p.FindDictionary(s->hbcolid, id) : nullptr;
					if (d) {
						blob = read_blob(d->data_ptr, d->on_disk_size, d->version,
										 k.what + " dictionary " + std::to_string(id));
						blobs_read++;
						held_bytes_ += blob.size();	 // the dictionary keeps its entries, about as many bytes
					}
					return d;
				};
				auto value_dictionary = [&](int32_t id, std::unique_ptr<ValueDictionary> &out) -> int64_t {
					std::string blob;
					const Dictionary *d = dictionary_blob(id, blob);
					if (d) {
						out.reset(
							new ValueDictionary(reinterpret_cast<const uint8_t *>(blob.data()), blob.size(), k.what));
					}
					return d ? d->last_id : 0;
				};
				auto string_dictionary = [&](int32_t id, std::unique_ptr<StringDictionary> &out) -> int64_t {
					std::string blob;
					const Dictionary *d = dictionary_blob(id, blob);
					if (d) {
						out.reset(new StringDictionary(reinterpret_cast<const uint8_t *>(blob.data()), blob.size(),
													   uint64_t(1) << 31, k.what));
					}
					return d ? d->last_id : 0;
				};
				switch (s->encoding) {
				case 1:
				case 4:
					k.reader.reset(new SegmentReader(bytes, k.segment.size(), s->encoding == 4, rows_, k.what));
					k.values.reset(new SegmentValues(*s, form, nullptr, 0, nullptr, k.what));
					k.kind = Column::Kind::Staged;
					break;
				case 2: {
					k.reader.reset(new SegmentReader(bytes, k.segment.size(), false, rows_, k.what));
					const int64_t last = value_dictionary(s->primary_dictionary, k.value_primary);
					value_dictionary(s->secondary_dictionary, k.value_secondary);
					k.values.reset(
						new SegmentValues(*s, form, k.value_primary.get(), last, k.value_secondary.get(), k.what));
					k.dictionary.reset(new DictionaryColumn(table_, col->column_id, forms, *k.values));
					held_bytes_ += k.dictionary->DecodedBytes();
					k.kind = Column::Kind::Dictionary;
					break;
				}
				case 3: {
					k.reader.reset(new SegmentReader(bytes, k.segment.size(), false, rows_, k.what));
					const int64_t last = string_dictionary(s->primary_dictionary, k.string_primary);
					string_dictionary(s->secondary_dictionary, k.string_secondary);
					k.slots.reset(new StringSlots(*s, k.string_primary.get(), last, k.string_secondary.get(), k.what));
					StringEntries entries(k.string_primary.get(), k.string_secondary.get(), k.max_column, &store_,
										  p.lob_unit, k.what);
					k.dictionary.reset(new DictionaryColumn(table_, col->column_id, forms, entries, true));
					held_bytes_ += k.dictionary->DecodedBytes();
					k.kind = Column::Kind::Strings;
					break;
				}
				case 5:
					k.vld.reset(new VldReader(bytes, k.segment.size(), rows_, form, k.what));
					k.data.resize(STANDARD_VECTOR_SIZE);
					k.sizes.resize(STANDARD_VECTOR_SIZE);
					k.nulls.reset(new bool[STANDARD_VECTOR_SIZE]);
					k.kind = Column::Kind::Vld;
					break;
				default:
					Note(k.name, k.what + ": encoding " + std::to_string(s->encoding) + ", read as NULL");
					break;
				}
			} catch (PendingPageError &) {
				throw;	// the scan's policy (fuzzy), as a rowstore page's
			} catch (ZeroCopyError &) {
				throw;
			} catch (FileChangedError &) {
				throw;
			} catch (FormatError &e) {
				Note(k.name, std::string(e.what()) + " -- " + k.what + " read as NULL");
				Column failed;
				failed.name = k.name;
				failed.what = k.what;
				k = std::move(failed);
			}
		}
		if (k.kind == Column::Kind::Staged || k.kind == Column::Kind::Vld) {
			k.staged = true;
			k.stager_index = staged_ids.size();
			staged_ids.push_back(column_ids_[i]);
		}
	}
	if (!staged_ids.empty()) {
		stager_.reset(new RecordStager(table_, staged_ids, forms));
	}
}

RowgroupReader::~RowgroupReader() = default;

void RowgroupReader::Note(const std::string &column, const std::string &text) {
	for (const auto &n : notes_) {
		if (n.column == column && n.text == text) {
			return;
		}
	}
	notes_.push_back(RowgroupNote{column, text});
}

std::vector<RecordStager::TypeNote> RowgroupReader::TypeNotes() const {
	std::vector<RecordStager::TypeNote> notes;
	if (stager_) {
		notes = stager_->TypeNotes();
	}
	for (const auto &k : columns_) {
		if (k->dictionary) {
			const auto &more = k->dictionary->TypeNotes();
			notes.insert(notes.end(), more.begin(), more.end());
		}
	}
	return notes;
}

void RowgroupReader::Fail(Column &k, const std::string &why) {
	// From here on column k is NULL in this rowgroup (D5): its rows before stay as read.
	Note(k.name, why + " -- " + k.what + " read as NULL from row " + std::to_string(position_));
	k.kind = Column::Kind::Null;
}

void RowgroupReader::ReadWindow() {
	// The encoding-5 columns' next values, a vector's at most.
	const idx_t n = static_cast<idx_t>(std::min<uint64_t>(STANDARD_VECTOR_SIZE, rows_ - position_));
	for (auto &column : columns_) {
		Column &k = *column;
		if (k.kind != Column::Kind::Vld) {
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
		} catch (PendingPageError &) {
			throw;
		} catch (ZeroCopyError &) {
			throw;
		} catch (FileChangedError &) {
			throw;
		} catch (FormatError &e) {
			Fail(k, e.what());
		}
	}
	window_at_ = 0;
	window_end_ = n;
}

void RowgroupReader::Plan() {
	if (planned_) {
		return;
	}
	if (window_at_ == window_end_) {
		ReadWindow();
	}
	// The chunk's rows: the window's rest, cut where its encoding-5 values pass limit_ (one row at least), so a chunk
	// of long values stays within what the scan reserves for it whatever its row count.
	idx_t n = 0;
	uint64_t bytes = 0;
	while (window_at_ + n < window_end_) {
		const idx_t r = window_at_ + n;
		uint64_t row_bytes = 0;
		for (const auto &column : columns_) {
			const Column &k = *column;
			if (k.kind == Column::Kind::Vld && !k.nulls[r]) {
				row_bytes += !k.max_column			? k.sizes[r]
							 : k.entries[r].off_row ? k.entries[r].length
													: k.entries[r].size;
			}
		}
		if (n > 0 && bytes + row_bytes > limit_) {
			break;
		}
		bytes += row_bytes;
		n++;
	}
	planned_ = true;
	planned_rows_ = n;
	planned_bytes_ = bytes;
}

uint64_t RowgroupReader::PeekChunkBytes() {
	if (position_ >= rows_) {
		return 0;
	}
	Plan();
	return planned_bytes_;
}

bool RowgroupReader::Next(DataChunk &out) {
	tuples_.clear();
	if (position_ < rows_) {
		Plan();
		const idx_t n = planned_rows_;
		planned_ = false;
		out.Reset();
		std::vector<Vector *> targets;
		for (size_t i = 0; i < columns_.size(); i++) {
			if (columns_[i]->staged) {
				targets.push_back(&out.data[i]);
			}
		}
		if (stager_) {
			stager_->BeginChunk(targets);
		}
		std::vector<int64_t> ids(n);
		std::vector<uint8_t> records;
		std::vector<uint32_t> slots(n);
		std::vector<const uint8_t *> data(n);
		std::vector<uint32_t> sizes(n);
		std::unique_ptr<bool[]> nulls(new bool[n]);
		std::vector<std::string> resolved;
		for (size_t i = 0; i < columns_.size(); i++) {
			Column &k = *columns_[i];
			try {
				switch (k.kind) {
				case Column::Kind::Staged:
					k.reader->Next(ids.data(), n);
					records.resize(static_cast<size_t>(n) * k.values->Form().width);
					k.values->Records(ids.data(), n, records.data(), nulls.get());
					if (k.values->TakeOutOfRange() > 0) {
						Note(k.name, k.what +
										 ": values out of the column's range (a corrupt data id or base), read as "
										 "NULL");
					}
					stager_->StageColumn(k.stager_index, records.data(), nulls.get(), n);
					break;
				case Column::Kind::Vld: {
					const idx_t at = window_at_;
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
								resolved.push_back(
									ReadOffRowEntry(fetch_, lob_unit_, e.pointer, e.length, k.what, &ahead_));
								data[r] = reinterpret_cast<const uint8_t *>(resolved.back().data());
								sizes[r] = e.length;
							} else {
								data[r] = e.data;
								sizes[r] = e.size;
							}
						}
						stager_->StageColumnBytes(k.stager_index, data.data(), sizes.data(), nulls.get(), n);
					} else {
						stager_->StageColumnBytes(k.stager_index, k.data.data() + at, k.sizes.data() + at,
												  k.nulls.get() + at, n);
					}
					break;
				}
				case Column::Kind::Dictionary:
					k.reader->Next(ids.data(), n);
					k.dictionary->Slice(*k.values, ids.data(), n, out.data[i]);
					break;
				case Column::Kind::Strings:
					k.reader->Next(ids.data(), n);
					k.slots->Slots(ids.data(), n, slots.data());
					k.dictionary->Slice(slots.data(), n, out.data[i]);
					break;
				case Column::Kind::Null:
					break;
				}
			} catch (PendingPageError &) {
				throw;	// the scan's policy (fuzzy), as a rowstore page's
			} catch (ZeroCopyError &) {
				throw;
			} catch (FileChangedError &) {
				throw;
			} catch (FormatError &e) {
				// Thrown before the column was staged (StageColumn / StageColumnBytes check every value first), so
				// the column takes this chunk's NULLs below.
				Fail(k, e.what());
			}
			if (k.kind == Column::Kind::Null) {
				if (k.staged) {
					std::fill(nulls.get(), nulls.get() + n, true);
					stager_->StageColumnBytes(k.stager_index, data.data(), sizes.data(), nulls.get(), n);
				} else {
					ConstantVector::SetNull(out.data[i], count_t(n));
				}
			}
		}
		if (stager_) {
			stager_->CommitColumns(n);
			stager_->FinalizeChunk();
		}
		out.SetChildCardinality(n);
		// The deleted tuples of [position, position + n) dropped (the delete bitmap, ascending).
		const uint64_t from = position_;
		position_ += n;
		window_at_ += n;
		const auto &deleted = *deleted_;
		while (next_deleted_ < deleted.size() && deleted[next_deleted_] < from) {
			next_deleted_++;
		}
		if (next_deleted_ == deleted.size() || deleted[next_deleted_] >= position_) {
			for (idx_t r = 0; r < n; r++) {
				tuples_.push_back(static_cast<uint32_t>(from + r));
			}
			returned_rows += n;
			return true;
		}
		SelectionVector sel(n);
		idx_t kept = 0;
		for (idx_t r = 0; r < n; r++) {
			if (next_deleted_ < deleted.size() && deleted[next_deleted_] == from + r) {
				next_deleted_++;
				deleted_rows++;
				continue;
			}
			sel.set_index(kept++, r);
			tuples_.push_back(static_cast<uint32_t>(from + r));
		}
		if (kept == 0) {
			out.Reset();  // every row of the chunk deleted: an empty chunk, the next one reserved anew by the scan
			return true;
		}
		out.Slice(sel, kept);
		returned_rows += kept;
		return true;
	}
	out.Reset();
	return false;
}

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
