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
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector/unified_vector_format.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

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

//! Spec 088 task 7 (C of #705's review): a segment's blob, its bytes read where they are wanted -- stored, or its
//! content unwrapped when its version says it is wrapped --, its first window of leaves read ahead.
std::unique_ptr<BlobBytes> OpenSegmentBlob(const BlobPageFetch &fetch, uint64_t lob_unit, const Segment &s,
										   const std::string &what, const LobLeavesAhead &ahead) {
	std::unique_ptr<BlobBytes> blob = OpenStoredBlob(fetch, lob_unit, s.data_ptr, s.on_disk_size, what, &ahead);
	if (s.version & BLOB_WRAPPED) {
		blob = OpenUnwrapped(std::move(blob), uint64_t(1) << 31, what);
	}
	blob->Prefetch();
	return blob;
}

}  // namespace

void DeleteBitmap::ForEach(const PageStore &store, const BootstrapTables &tables, int32_t object_id, uint64_t rowset_id,
						   const std::string &what, const PageReader &read_page,
						   const std::function<void(int32_t rowgroup, uint32_t tuple)> &tuple_of) {
	if (rowset_id == 0) {
		return;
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
			tuple_of(rowgroup, static_cast<uint32_t>(tuple));
		});
	}
}

DeleteBitmap DeleteBitmap::Read(const PageStore &store, const BootstrapTables &tables, int32_t object_id,
								uint64_t rowset_id, const std::string &what, const PageReader &read_page) {
	DeleteBitmap bitmap;
	ForEach(store, tables, object_id, rowset_id, what, read_page,
			[&bitmap](int32_t rowgroup, uint32_t tuple) { bitmap.deleted_[rowgroup].push_back(tuple); });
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
	//! Spec 088 task 7: the segment read a window at a time through its blob (`words` for encodings 1-4, `pages` for
	//! 5), not held whole; `reader_bytes` what its reader keeps of the head (the RLE runs; VLD's decoded pages).
	std::unique_ptr<BlobBytes> blob;
	std::unique_ptr<WordSource> words;
	std::unique_ptr<VldPageSource> pages;
	//! A segment of SmallSegmentBytes() or fewer: read whole and held, its readers over it (a stream's page, window and
	//! frames would hold more).
	std::vector<uint8_t> whole;
	uint64_t reader_bytes = 0;
	//! Spec 088 task 7 (D4): the statement's shared primary dictionary, when it has one; `shared_column` its decoded
	//! column where the segment has no secondary (sliced as it is), else `dictionary` combines the two.
	std::shared_ptr<const SharedPrimary> primary;
	const DictionaryColumn *shared_column = nullptr;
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
	//! The dictionary column a chunk slices.
	const DictionaryColumn *Dict() const {
		return dictionary ? dictionary.get() : shared_column;
	}
};

std::shared_ptr<PrimaryDictionaries::Slot> PrimaryDictionaries::SlotOf(uint64_t rowset, int32_t hbcolid, int32_t id,
																	   const std::string &data_ptr, bool strings) {
	std::lock_guard<std::mutex> guard(lock_);
	auto &slot = slots_[std::make_tuple(rowset, hbcolid, id, data_ptr, strings)];
	if (!slot) {
		slot = std::make_shared<Slot>();
	}
	return slot;
}

std::shared_ptr<const SharedPrimary> PrimaryDictionaries::Get(
	uint64_t rowset, int32_t hbcolid, int32_t id, const std::string &data_ptr, bool strings,
	const std::function<std::shared_ptr<SharedPrimary>()> &build) {
	const std::shared_ptr<Slot> slot = SlotOf(rowset, hbcolid, id, data_ptr, strings);
	std::lock_guard<std::mutex> guard(slot->lock);
	if (!slot->failed.empty()) {
		throw FormatError(slot->failed);  // refused once: not read again by every rowgroup after (the review of #750)
	}
	std::shared_ptr<const SharedPrimary> held = slot->value.lock();
	if (!held) {
		try {
			held = build();
		} catch (PendingPageError &) {
			throw;	// the scan's policy, and a page that may read next time: not kept
		} catch (ZeroCopyError &) {
			throw;
		} catch (FileChangedError &) {
			throw;
		} catch (FormatError &e) {
			slot->failed = e.what();
			throw;
		}
		slot->value = held;
		builds++;
	}
	return held;
}

bool PrimaryDictionaries::Holds(uint64_t rowset, int32_t hbcolid, int32_t id, const std::string &data_ptr,
								bool strings) {
	const std::shared_ptr<Slot> slot = SlotOf(rowset, hbcolid, id, data_ptr, strings);
	std::unique_lock<std::mutex> guard(slot->lock, std::try_to_lock);
	// Being built: held once it is. Refused: Get throws its error, nothing to read for it.
	return !guard.owns_lock() || !slot->value.expired() || !slot->failed.empty();
}

SegmentBounds::SegmentBounds(const CatalogTable &table, int32_t column_id, const TypeForms &forms)
	: table_(table), column_id_(column_id), forms_(forms) {
	const CatalogColumn *col = nullptr;
	for (const auto &c : table.columns) {
		col = c.column_id == column_id ? &c : col;
	}
	if (col) {
		form_ = RecordForm::Of(col->system_type_id, col->precision, col->scale);
		usable_ = form_.kind != RecordKind::None;
	}
}

unique_ptr<BaseStatistics> SegmentBounds::Statistics(const Segment &s) {
	if (!usable_ || (s.encoding != 1 && s.encoding != 2 && s.encoding != 4)) {
		return nullptr;
	}
	// A float's bounds (its bits) and a datetimeoffset's (its offset in the top bits) order as the values only where
	// measured, encoding 4 (task 2: cs_enc_wide's negative floats, its offsets); under 1 and 2 their order is unknown.
	if ((form_.Floating() || form_.kind == RecordKind::DatetimeOffset) && s.encoding != 4) {
		return nullptr;
	}
	// A bound out of the column's width is no value of it (SegmentValues reads such an id as NULL, D5).
	if (!form_.Fits(static_cast<uint64_t>(s.min_data_id)) || !form_.Fits(static_cast<uint64_t>(s.max_data_id))) {
		return nullptr;
	}
	if (!stager_) {
		// The two bounds as a chunk of two rows of the column, through its kernel (its type the scan's, D8's range).
		stager_ = make_uniq<RecordStager>(table_, std::vector<int32_t>{column_id_}, forms_);
		type_ = stager_->Types()[0];
		switch (type_.id()) {
		case LogicalTypeId::BOOLEAN:
		case LogicalTypeId::TINYINT:
		case LogicalTypeId::SMALLINT:
		case LogicalTypeId::INTEGER:
		case LogicalTypeId::BIGINT:
		case LogicalTypeId::UTINYINT:
		case LogicalTypeId::FLOAT:
		case LogicalTypeId::DOUBLE:
		case LogicalTypeId::DECIMAL:
		case LogicalTypeId::DATE:
		case LogicalTypeId::TIME:
		case LogicalTypeId::TIMESTAMP:
		case LogicalTypeId::TIMESTAMP_SEC:
		case LogicalTypeId::TIMESTAMP_MS:
		case LogicalTypeId::TIMESTAMP_NS:
		case LogicalTypeId::TIMESTAMP_TZ:
			break;
		default:
			usable_ = false;  // a type whose statistics hold no min and max here
			return nullptr;
		}
		bounds_.Initialize(Allocator::DefaultAllocator(), vector<LogicalType>{type_});
		records_.resize(2 * static_cast<size_t>(form_.width));
	}
	form_.Pack(s.min_data_id, records_.data());
	form_.Pack(s.max_data_id, records_.data() + form_.width);
	bool nulls[2] = {false, false};
	bounds_.Reset();
	stager_->BeginChunk(bounds_);
	stager_->StageColumn(0, records_.data(), nulls, 2);
	stager_->CommitColumns(2);
	stager_->FinalizeChunk(bounds_);
	const Value min = bounds_.GetValue(0, 0), max = bounds_.GetValue(0, 1);
	if (min.IsNull() || max.IsNull() || max < min) {
		return nullptr;	 // out of the type's range (D8), or no bounds (DuckDB's statistics would refuse them)
	}
	auto stats = make_uniq<BaseStatistics>(BaseStatistics::CreateEmpty(type_));
	NumericStats::SetMin(*stats, min);
	NumericStats::SetMax(*stats, max);
	// NULLs whatever the segment's has_nulls says: one the reader cannot decode is read as NULL (D5), and a filter
	// that passes NULL (IS NULL, COALESCE) must find its rows.
	stats->SetHasNoNull();
	stats->SetHasNull();
	return stats;
}

std::map<int32_t, int32_t> HbColIds(const BootstrapTables &tables, int32_t object_id, uint64_t columnstore) {
	std::map<int32_t, int32_t> out;
	for (const auto &m : ColumnsOf(tables, object_id, columnstore)) {
		out[m.column_id] = m.hbcolid;
	}
	return out;
}

uint64_t RowgroupReader::OpenBytes(const ColumnstorePartition &partition, const Rowgroup &rowgroup,
								   const std::vector<int32_t> &hbcolids, size_t *blobs, uint64_t *dictionaries) {
	uint64_t bytes = 0, stored = 0;
	size_t count = 0;
	for (int32_t h : hbcolids) {
		const Segment *s = partition.FindSegment(rowgroup.id, h);
		if (!s) {
			continue;
		}
		bytes += std::min<uint64_t>(static_cast<uint64_t>(std::max<int64_t>(s->on_disk_size, 0)), OPEN_SEGMENT_BYTES);
		count++;
		for (int32_t id : {s->primary_dictionary, s->secondary_dictionary}) {
			const Dictionary *d = id >= 0 ? partition.FindDictionary(h, id) : nullptr;
			if (d) {
				// Read whole, then decoded: a slot an entry (DictionaryColumn's 16-byte values), and its bytes -- a
				// string dictionary's three times (the blob read, the StringDictionary's entries, the decoded column's
				// copy of each string past a slot; the review of #750). A Huffman or wrapped one decodes to more than
				// it stores: HeldBytes counts that from the next chunk.
				const uint64_t size = static_cast<uint64_t>(std::max<int64_t>(d->on_disk_size, 0));
				bytes +=
					(d->type == 3 ? 3 : 1) * size + 16 * static_cast<uint64_t>(std::max<int64_t>(d->entry_count, 0));
				stored += size;
				count++;
			}
		}
	}
	if (blobs) {
		*blobs = count;
	}
	if (dictionaries) {
		*dictionaries = stored;
	}
	return bytes;
}

uint64_t RowgroupReader::HeldBytes() const {
	uint64_t bytes = held_bytes_;
	for (const auto &k : columns_) {
		bytes += k->whole.capacity() + (k->blob ? 0 : k->reader_bytes);
		if (!k->blob) {
			continue;
		}
		// Its blob's map, page and frames, its reader's runs or pages (a VLD page read among them), and its window of
		// words.
		const uint64_t size = k->blob->Size();
		bytes += k->reader_bytes + k->blob->HeldBytes();
		bytes += k->words ? std::min<uint64_t>(std::max<uint64_t>(BlobWords::Window(), 16 << 10), size) : 0;
	}
	return bytes;
}

static GraphRole RoleOf(const CatalogTable &table, int32_t column_id) {
	for (const auto &c : table.columns) {
		if (c.column_id == column_id) {
			return c.graph;
		}
	}
	return GraphRole::None;
}

std::vector<int32_t> StoredColumnsOf(const CatalogTable &table, const std::vector<int32_t> &requested) {
	std::vector<int32_t> stored;
	std::vector<int32_t> sources;
	for (int32_t id : requested) {
		const GraphRole role = RoleOf(table, id);
		if (!IsGraphId(role)) {
			stored.push_back(id);
			continue;
		}
		const GraphSources from = GraphSourcesOf(role);
		sources.push_back(from.id_column);
		if (from.object_column) {
			sources.push_back(from.object_column);
		}
	}
	for (int32_t id : sources) {
		if (std::find(stored.begin(), stored.end(), id) == stored.end()) {
			stored.push_back(id);
		}
	}
	return stored;
}

RowgroupReader::RowgroupReader(const PageStore &store, const BootstrapTables &tables, const CatalogTable &table,
							   const ColumnstorePartition &p, const Rowgroup &g, std::vector<int32_t> column_ids,
							   const TypeForms &forms, std::shared_ptr<const DeleteBitmap> bitmap, BlobPageFetch fetch,
							   BlobReadRunner run, LobLeavesAhead ahead, PrimaryDictionaries *primaries)
	: store_(store),
	  fetch_(fetch ? std::move(fetch) : StorePageFetch(store)),
	  primaries_(primaries),
	  ahead_(std::move(ahead)),
	  table_(table),
	  column_ids_(StoredColumnsOf(table, column_ids)),
	  bitmap_(std::move(bitmap)),
	  limit_(CHUNK_VALUE_BYTES) {
	types_ = RecordStager(table_, column_ids, forms).Types();
	auto at = [&](int32_t id) {
		return static_cast<size_t>(std::find(column_ids_.begin(), column_ids_.end(), id) - column_ids_.begin());
	};
	for (size_t i = 0; i < column_ids.size(); i++) {
		const GraphRole role = RoleOf(table_, column_ids[i]);
		requested_at_.push_back(IsGraphId(role) ? DConstants::INVALID_INDEX : at(column_ids[i]));
		if (IsGraphId(role)) {
			const GraphSources from = GraphSourcesOf(role);
			GraphOutput g;
			g.output = i;
			g.id_at = at(from.id_column);
			g.object_at = from.object_column ? at(from.object_column) : DConstants::INVALID_INDEX;
			graph_.push_back(g);
		}
	}
	if (!graph_.empty()) {
		stored_.Initialize(Allocator::DefaultAllocator(), RecordStager(table_, column_ids_, forms).Types());
	}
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
	// Spec 088 task 7b: the projected columns' blobs opened side by side first (`run`) -- each segment's tree mapped,
	// its head read and its first window of leaves read ahead (task 7: then read a window at a time, not held whole),
	// each dictionary read whole --, decoded below, in column order. A blob whose read failed is read again below,
	// where its error is raised as it is (a pending page, a changed file: the scan's policy). Measured: a rowgroup's 5
	// columns read one after another were its task's time over a lab link of 20-100 ms.
	struct Prefetched {
		const Segment *segment = nullptr;  // a segment's, else a dictionary's
		std::string data_ptr;
		int64_t size = 0;
		uint32_t version = 0;
		std::string what;
		std::unique_ptr<BlobBytes> blob;  // a segment's, and its head
		std::vector<uint8_t> head;
		std::string bytes;	// a dictionary's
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
			Prefetched segment;
			segment.segment = s;
			segment.what = what;
			prefetched.push_back(std::move(segment));
			for (int32_t id : {s->primary_dictionary, s->secondary_dictionary}) {
				const Dictionary *d = id >= 0 ? p.FindDictionary(s->hbcolid, id) : nullptr;
				if (d && id == s->primary_dictionary && primaries_ &&
					primaries_->Holds(p.columnstore, s->hbcolid, id, d->data_ptr, s->encoding == 3)) {
					continue;  // a primary the statement's readers hold: not read again
				}
				if (d) {
					Prefetched dictionary;
					dictionary.data_ptr = d->data_ptr;
					dictionary.size = d->on_disk_size;
					dictionary.version = d->version;
					dictionary.what = what + " dictionary " + std::to_string(id);
					prefetched.push_back(std::move(dictionary));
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
						if (want->segment) {
							want->blob = OpenSegmentBlob(job_fetch, lob_unit, *want->segment, want->what, *ahead);
							want->head = ReadSegmentHead(*want->blob, want->segment->encoding == 5);
						} else {
							want->bytes = ReadUnwrapped(job_fetch, lob_unit, want->data_ptr, want->size, want->version,
														want->what, *ahead);
						}
						want->done = true;
					} catch (std::exception &) {
						// Opened again below, its error raised there as it is.
						want->blob.reset();
						want->head.clear();
						want->bytes.clear();
					}
				});
			}
			run(jobs);
		} else {
			prefetched.clear();	 // one blob: nothing to read side by side
		}
	}
	// A dictionary read side by side (moved out: each is taken once), else read now.
	auto read_blob = [&](const std::string &data_ptr, int64_t size, uint32_t version, const std::string &what) {
		for (auto &w : prefetched) {
			if (w.done && !w.segment && w.data_ptr == data_ptr) {
				w.done = false;
				return std::move(w.bytes);
			}
		}
		return ReadUnwrapped(fetch_, p.lob_unit, data_ptr, size, version, what, ahead_);
	};
	// A segment opened side by side (its pages read through the reader's fetch from here, on this thread), else now.
	auto open_segment = [&](const Segment &segment, const std::string &what,
							std::vector<uint8_t> &head) -> std::unique_ptr<BlobBytes> {
		for (auto &w : prefetched) {
			if (w.done && w.segment == &segment) {
				w.done = false;
				w.blob->Use(fetch_);
				head = std::move(w.head);
				return std::move(w.blob);
			}
		}
		std::unique_ptr<BlobBytes> blob = OpenSegmentBlob(fetch_, p.lob_unit, segment, what, ahead_);
		head = ReadSegmentHead(*blob, segment.encoding == 5);
		return blob;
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
				std::vector<uint8_t> head;
				k.blob = open_segment(*s, k.what, head);
				blobs_read++;
				// A small segment held whole, as before task 7's follow-up: fewer bytes than a stream's page, window
				// and frames (measured: a rowgroup of 3,000 rows and 27 columns reserved 460 KiB streamed).
				if (k.blob->Size() <= SmallSegmentBytes()) {
					k.whole.resize(static_cast<size_t>(k.blob->Size()));
					k.blob->Read(0, k.whole.size(), k.whole.data());
					k.blob.reset();
				}
				// Its reader over the head, its words or pages read through the blob a window at a time; or over the
				// segment held whole.
				auto segment_reader = [&](bool wide) {
					if (!k.blob) {
						k.reader.reset(new SegmentReader(k.whole.data(), k.whole.size(), wide, rows_, k.what));
					} else {
						k.words.reset(new BlobWords(*k.blob, SegmentReader::HeadBytes(head.data(), head.size())));
						k.reader.reset(
							new SegmentReader(head.data(), head.size(), k.blob->Size(), wide, rows_, *k.words, k.what));
					}
					k.reader_bytes = k.reader->Runs().capacity() * sizeof(SegmentRun);
				};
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
				// Spec 088 task 7 (D4): the primary the statement's readers share, read and decoded by the first that
				// needs it (each reader holding it counts its bytes); the secondary this rowgroup's own.
				const Dictionary *primary_d =
					s->primary_dictionary >= 0 ? p.FindDictionary(s->hbcolid, s->primary_dictionary) : nullptr;
				auto shared_primary = [&](bool strings) -> bool {
					if (!primaries_ || !primary_d) {
						return false;
					}
					k.primary = primaries_->Get(
						p.columnstore, s->hbcolid, s->primary_dictionary, primary_d->data_ptr, strings, [&]() {
							auto shared = std::make_shared<SharedPrimary>();
							const std::string blob =
								read_blob(primary_d->data_ptr, primary_d->on_disk_size, primary_d->version,
										  k.what + " dictionary " + std::to_string(s->primary_dictionary));
							blobs_read++;
							const auto *bytes = reinterpret_cast<const uint8_t *>(blob.data());
							shared->last_id = primary_d->last_id;
							if (strings) {
								shared->strings.reset(
									new StringDictionary(bytes, blob.size(), uint64_t(1) << 31, k.what));
								StringEntries alone(shared->strings.get(), nullptr, k.max_column, &store_, p.lob_unit,
													k.what);
								shared->column.reset(new DictionaryColumn(table_, col->column_id, forms, alone, true));
							} else {
								shared->values.reset(new ValueDictionary(bytes, blob.size(), k.what));
								SegmentValues alone(*s, form, shared->values.get(), shared->last_id, nullptr, k.what);
								shared->column.reset(new DictionaryColumn(table_, col->column_id, forms, alone));
							}
							shared->bytes = blob.size() + shared->column->DecodedBytes();
							return shared;
						});
					held_bytes_ += k.primary->bytes;
					return true;
				};
				switch (s->encoding) {
				case 1:
				case 4:
					segment_reader(s->encoding == 4);
					k.values.reset(new SegmentValues(*s, form, nullptr, 0, nullptr, k.what));
					k.kind = Column::Kind::Staged;
					break;
				case 2: {
					segment_reader(false);
					const ValueDictionary *primary = nullptr;
					int64_t last = 0;
					if (shared_primary(false)) {
						primary = k.primary->values.get();
						last = k.primary->last_id;
					} else {
						last = value_dictionary(s->primary_dictionary, k.value_primary);
						primary = k.value_primary.get();
					}
					value_dictionary(s->secondary_dictionary, k.value_secondary);
					k.values.reset(new SegmentValues(*s, form, primary, last, k.value_secondary.get(), k.what));
					if (k.primary && !k.value_secondary) {
						k.shared_column = k.primary->column.get();
					} else {
						k.dictionary.reset(k.primary ? new DictionaryColumn(*k.primary->column, table_, col->column_id,
																			forms, *k.values)
													 : new DictionaryColumn(table_, col->column_id, forms, *k.values));
						held_bytes_ += k.dictionary->DecodedBytes();
					}
					k.kind = Column::Kind::Dictionary;
					break;
				}
				case 3: {
					segment_reader(false);
					const StringDictionary *primary = nullptr;
					int64_t last = 0;
					if (shared_primary(true)) {
						primary = k.primary->strings.get();
						last = k.primary->last_id;
					} else {
						last = string_dictionary(s->primary_dictionary, k.string_primary);
						primary = k.string_primary.get();
					}
					string_dictionary(s->secondary_dictionary, k.string_secondary);
					k.slots.reset(new StringSlots(*s, primary, last, k.string_secondary.get(), k.what));
					if (k.primary && !k.string_secondary) {
						k.shared_column = k.primary->column.get();
					} else {
						StringEntries entries(primary, k.string_secondary.get(), k.max_column, &store_, p.lob_unit,
											  k.what);
						k.dictionary.reset(
							k.primary
								? new DictionaryColumn(*k.primary->column, table_, col->column_id, forms, entries, true)
								: new DictionaryColumn(table_, col->column_id, forms, entries, true));
						held_bytes_ += k.dictionary->DecodedBytes();
					}
					k.kind = Column::Kind::Strings;
					break;
				}
				case 5:
					// It keeps the head's arrays and its decoded pages (cs_vld); streamed, a page's stored bytes too.
					if (!k.blob) {
						k.vld.reset(new VldReader(k.whole.data(), k.whole.size(), rows_, form, k.what));
						k.reader_bytes = k.vld->HeldBytesBound();
					} else {
						k.pages.reset(new BlobPages(*k.blob));
						k.vld.reset(
							new VldReader(head.data(), head.size(), k.blob->Size(), rows_, *k.pages, form, k.what));
						k.reader_bytes = k.vld->HeldBytesBound() + k.vld->LargestStoredPage();
					}
					k.data.resize(STANDARD_VECTOR_SIZE);
					k.sizes.resize(STANDARD_VECTOR_SIZE);
					k.nulls.reset(new bool[STANDARD_VECTOR_SIZE]);
					k.kind = Column::Kind::Vld;
					break;
				default:
					Note(k.name, k.what + ": encoding " + std::to_string(s->encoding) + ", read as NULL");
					k.blob.reset();	 // not read: not held
					std::vector<uint8_t>().swap(k.whole);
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
		if (k->Dict()) {
			const auto &more = k->Dict()->TypeNotes();
			notes.insert(notes.end(), more.begin(), more.end());
		}
	}
	return notes;
}

void RowgroupReader::Fail(Column &k, const std::string &why) {
	// From here on column k is NULL in this rowgroup (D5): its rows before stay as read. Its stream goes with it, so
	// what the reader holds (HeldBytes) no longer counts it.
	Note(k.name, why + " -- " + k.what + " read as NULL from row " + std::to_string(position_));
	k.kind = Column::Kind::Null;
	k.reader.reset();
	k.vld.reset();
	k.words.reset();
	k.pages.reset();
	k.blob.reset();
	std::vector<uint8_t>().swap(k.whole);
	k.reader_bytes = 0;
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
	if (graph_.empty()) {
		return NextStored(out);
	}
	const bool more = NextStored(stored_);
	const idx_t n = stored_.size();
	out.Reset();
	for (size_t i = 0; i < requested_at_.size(); i++) {
		if (requested_at_[i] != DConstants::INVALID_INDEX) {
			out.data[i].Reference(stored_.data[requested_at_[i]]);
		}
	}
	for (const auto &g : graph_) {
		// The ids in the forms their segments gave them: a dictionary, a slice past the deleted rows, flat.
		UnifiedVectorFormat ids, objects;
		stored_.data[g.id_at].ToUnifiedFormat(ids);
		const bool own = g.object_at == DConstants::INVALID_INDEX;
		if (!own) {
			stored_.data[g.object_at].ToUnifiedFormat(objects);
		}
		const std::string *name = own ? table_.graph_names->Find(table_.object_id) : nullptr;
		Vector &target = out.data[g.output];
		auto *text = FlatVector::GetDataMutable<string_t>(target);
		for (idx_t r = 0; r < n; r++) {
			const idx_t id = ids.sel->get_index(r);
			const idx_t object = own ? 0 : objects.sel->get_index(r);
			const std::string *prefix = name;
			if (!own) {
				prefix = objects.validity.RowIsValid(object)
							 ? table_.graph_names->Find(UnifiedVectorFormat::GetData<int32_t>(objects)[object])
							 : nullptr;
			}
			if (!prefix || !ids.validity.RowIsValid(id)) {
				FlatVector::SetNull(target, r, true);
				continue;
			}
			text[r] =
				StringVector::AddString(target, GraphIdText(*prefix, UnifiedVectorFormat::GetData<int64_t>(ids)[id]));
		}
	}
	out.SetChildCardinality(n);
	return more;
}

bool RowgroupReader::NextStored(DataChunk &out) {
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
					k.Dict()->Slice(*k.values, ids.data(), n, out.data[i]);
					break;
				case Column::Kind::Strings:
					k.reader->Next(ids.data(), n);
					k.slots->Slots(ids.data(), n, slots.data());
					k.Dict()->Slice(slots.data(), n, out.data[i]);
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
