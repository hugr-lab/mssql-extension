//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// codec/staging/row_stager.hpp
//
// The staged read path's row walk (spec 055 T5).
//
// WHAT CHANGES
// ------------
// The shipped path decomposes every ROW token into `tds::RowData` — a
// vector<vector<uint8_t>>, one heap buffer per column — and then walks that a
// second time, dispatching on the TDS type for every single cell. Two passes
// over the same bytes and a type switch in each.
//
// Here the row is walked ONCE. Per-column dispatch was resolved after
// COLMETADATA (`ResolveColumnOps`), so the walk carries one switch over a
// column-invariant arm, and a 1:1 type lands straight in the output vector with
// no intermediate buffer at all.
//
// WHY THE WALK NEEDS NO BOUNDS CHECKS
// -----------------------------------
// The parser hands rows up in raw-row mode, which returns a row only once
// SkipRow has established its exact length — so every byte of it is present.
// The walk therefore needs no "do I have enough data" test per value, and no
// rollback for a row that straddles a receive boundary. That is the single
// biggest reason this is a separate mode rather than a flag inside RowReader.
//===----------------------------------------------------------------------===//

#pragma once

#include "codec/clr/hierarchyid_codec.hpp"
#include "codec/clr/spatial_codec.hpp"
#include "codec/json/json_codec.hpp"
#include "codec/sql_vector/vector_codec.hpp"
#include "codec/staging/column_ops.hpp"
#include "codec/staging/column_staging.hpp"
#include "codec/variant/variant_codec.hpp"
#include "codec/xml/xml_codec.hpp"
#include "duckdb/common/types/vector.hpp"
#include "tds/tds_column_metadata.hpp"
#include "tds/tds_row_reader.hpp"

#include <vector>

namespace duckdb {
namespace mssql {
namespace codec {
namespace staging {

//! What the staged path did, for `MSSQL_DEBUG>=2` (spec 055 D10).
//!
//! Every field is accumulated PER COLUMN PER CHUNK or per event — nothing here
//! is reachable from the per-value path, which is why the whole block can be
//! filled without a branch anywhere near an append.
struct StagingCounters {
	//! Rows that arrived as NBCROW (0xD2) rather than ROW (0xD1). The one field
	//! counted per ROW rather than per column-chunk, so it sits behind the same
	//! gate as the rest and costs a predicted branch when they are off.
	//!
	//! Worth having beyond the tests: whether a workload's rows arrive NBC
	//! decides which of two walks its time is spent in, and the server's choice
	//! depends on the result set's shape, so it is not something you can read off
	//! the schema (spec 059 D1a).
	uint64_t nbc_rows = 0;
	//! Wire bytes staged, and time spent publishing them, by kernel. `staged` is
	//! 0 for the direct kernels by construction: those values never enter a
	//! staging buffer at all.
	uint64_t staged_bytes[FINALIZE_KERNEL_COUNT] = {};
	uint64_t kernel_ns[FINALIZE_KERNEL_COUNT] = {};
	uint64_t kernel_values[FINALIZE_KERNEL_COUNT] = {};
	//! Values that bypassed staging entirely — wire form was DuckDB's, so they
	//! were stored straight into the output vector.
	uint64_t direct_values = 0;
	//! String column-chunks by how their boundaries were found.
	uint64_t boundary[BOUNDARY_STRATEGY_COUNT] = {};
	//! Code units replaced with U+FFFD (invalid UTF-16, legal in UCS-2).
	uint64_t replaced_units = 0;
	//! Column-chunks published as a CONSTANT vector (spec 056): every value the
	//! same, or every value NULL. The second is counted apart because it costs
	//! nothing to detect and skips the kernel outright.
	uint64_t constant_columns = 0;
	uint64_t constant_null_columns = 0;
	//! Columns by how their payload was sized, counted once per result set.
	//! `bounded`: growth stops at the column's worst case (spec 083 D4: reached
	//! on demand, not reserved). `capped` is the interesting one: a bound
	//! existed but was too large to stop at, so the column finds its size by
	//! growing.
	uint64_t prealloc_bounded_columns = 0;
	uint64_t prealloc_capped_columns = 0;
	uint64_t unbounded_columns = 0;
};

//! Publish one staged column into `out` through its finalize kernel: a family's batch decode, or for
//! FinalizeKernel::Text the issue-#89 rendering as text; None does nothing (the values were written
//! straight into the vector). Validity is not touched: PublishStagedValidity. Shared by RowStager and
//! the backup reader's RecordStager (spec 085 PR 2d), so a column decodes the one way.
//! `variant_notes`, for a Variant column: what its values needed beyond their decode (spec 093 T1);
//! `spatial_notes`, for a Spatial one: the values read as NULL (T5). `hierarchyid_notes`, for a HierarchyId
//! one: where the values it cannot read as NULL go (T8, a backup's pages); nullptr refuses such a value
//! (the server's own values). No defaults: a caller says where its notes go, or passes nullptr when its
//! kernels are never Variant or Spatial (a WARNING is not lost by omission) -- for `hierarchyid_notes`,
//! nullptr is the refusal. `vector_notes`, for a Vector one, is hierarchyid_notes' rule (T8d): a backup's
//! value that is no vector of the column's shape read as NULL; nullptr refuses it (the server's own).
void FinalizeStagedColumn(FinalizeKernel kernel, const ColumnStaging &st, idx_t count, const tds::ColumnMetadata &meta,
						  Vector &out, variant::VariantColumnNotes *variant_notes,
						  spatial::SpatialColumnNotes *spatial_notes,
						  hierarchyid::HierarchyIdColumnNotes *hierarchyid_notes,
						  sql_vector::VectorColumnNotes *vector_notes, json::JsonColumnNotes *json_notes = nullptr,
						  xml::XmlColumnNotes *xml_notes = nullptr);

//! AND the staged NULLs of `count` rows into `out`'s mask (a kernel may have set NULLs of its own,
//! which must stay); nothing when the column staged none.
void PublishStagedValidity(const ColumnStaging &st, idx_t count, Vector &out);

//! Walks TDS row bytes into DuckDB vectors, column-major where it pays.
//!
//! Owned by MSSQLResultStream, one per stream, reused across chunks and result
//! sets.
class RowStager {
public:
	RowStager() = default;

	//! Resolve per-column dispatch for a result set. `targets[i] == nullptr`
	//! marks a column that is parsed for its length but discarded.
	//!
	//! `metadata` must outlive this stager: the walk reads column metadata on the
	//! Convert arm, and the legacy reader holds a reference to it.
	void Configure(const std::vector<tds::ColumnMetadata> &metadata, const std::vector<Vector *> &targets);

	//! Turn on the D10 counters. Latched once, at MSSQL_DEBUG>=2, by the stream
	//! that owns this stager. Off, finalize takes no clock readings at all —
	//! steady_clock::now() costs ~15 ns and would otherwise be paid twice per
	//! column per chunk for a line nobody reads.
	void EnableCounters() {
		counters_enabled_ = true;
	}
	const StagingCounters &Counters() const {
		return counters_;
	}
	const StagingArena &Arena() const {
		return arena_;
	}

	//! True once Configure has run for the current result set.
	bool IsConfigured() const {
		return configured_;
	}
	//! Drop the resolution so the next chunk re-resolves (a new result set, or an
	//! output layout that changed under us).
	void Invalidate() {
		configured_ = false;
	}

	//! Start a chunk: re-point Direct columns at this chunk's output storage.
	//! `targets` must be the same vectors Configure saw, re-resolved for this
	//! chunk — DataChunk::Reset restores cached data pointers, it does not
	//! guarantee the same address forever.
	void BeginChunk(const std::vector<Vector *> &targets);

	//! Walk one row. `row`/`row_length` are the token's payload exactly as it sits
	//! on the wire, NULL bitmap included for the NBC form.
	//!
	//! Returns bytes consumed, which for a well-framed row equals `row_length` —
	//! the walk already computes it for the debug assertion, so the tests that
	//! compare this walk against `RowReader::SkipValue` get it for free (spec 059
	//! D2), and spec 058 needs the parser to learn it from here.
	size_t StageRow(const uint8_t *row, size_t row_length, idx_t row_idx);
	size_t StageNBCRow(const uint8_t *row, size_t row_length, idx_t row_idx);

	//! Publish staged state into the output vectors and close the chunk.
	void FinalizeChunk(idx_t row_count);

	//! Has this chunk staged more than `budget` bytes in the columns that can reach it?
	//!
	//! Checked once per ROW, so it must cost nothing when there is nothing to
	//! check. A bounded column's whole chunk is at most max_length * 2048, so the
	//! bounded columns are counted only when those worst cases together reach the
	//! budget (SetPayloadBudget); the MAX-typed ones always. A result set with none
	//! to count exits on a member test, with no call and no loop. (It first shipped
	//! as an out-of-line call summing every column, which cost a measured +5.8% on an
	//! all-bigint scan that could never trip it.)
	inline bool StagedBytesExceed(idx_t budget) const {
		if (!has_budgeted_column_) {
			return false;
		}
		idx_t total = 0;
		for (idx_t i = 0; i < budgeted_columns_.size(); i++) {
			total += budgeted_columns_[i]->PayloadSize();
		}
		return total >= budget;
	}

	//! Spec 099 D3: the budget StagedBytesExceed is asked about, before Configure. The bounded Var columns are counted
	//! beside the MAX-typed ones when their chunks' worst cases together reach it -- two full nvarchar(4000) columns
	//! pass a low limit's 8 MB, three pass 32 MB, twenty nvarchar(500) pass 8 MB (review of #772: such a chunk never
	//! closed early, and its staging's growth was refused as if one row did not fit). From half of it where the limit
	//! cut the budget: a chunk that fills half has its strings measured (FinalizeChunk). 0, the default: never counted.
	void SetPayloadBudget(idx_t budget) {
		payload_budget_ = budget;
	}

	//! What the staging is allocated from (spec 102 D4; null: operator new); before Configure.
	void SetMemoryHook(mssql::MemoryHook *hook) {
		arena_.SetMemoryHook(hook);
	}
	//! Spec 099 task 1: the bytes every column's staging arrays hold (their capacities: growth keeps its high-water
	//! mark), for MSSQL_COUNTERS.
	idx_t HeldBytes() const;

	//! NULLs in column `c` during the chunk just finalized. Counted by the append
	//! arm, so this is free and always available (D4/D10 counters).
	idx_t ChunkNulls(idx_t c) const {
		return chunk_nulls_[c];
	}

	//! Values of column `c` in the chunk just finalized that its kernel read as NULL because they do
	//! not fit the target -- a datetime2 outside 1677-2262 read as TIMESTAMP_NS (issue #168; spec 093
	//! D8's warning). Counted only for a datetime2 column read as TIMESTAMP_NS, else 0; a spatial column's
	//! NULLs are its SpatialNotes.
	idx_t ChunkOutOfRange(idx_t c) const {
		return chunk_out_of_range_[c];
	}
	//! A Variant column's values read as their bytes since the stager was configured (spec 093 T1): a
	//! collation with no code page, UTF-8 bytes that are not UTF-8. For the stream's WARNING.
	const variant::VariantColumnNotes &VariantNotes(idx_t c) const {
		return variant_notes_[c];
	}
	//! A Spatial column's values read as NULL since the stager was configured (spec 093 T5): curves etc.
	//! into a GEOMETRY, values that cannot be read. For the stream's WARNINGs.
	const spatial::SpatialColumnNotes &SpatialNotes(idx_t c) const {
		return spatial_notes_[c];
	}

	//! The kernel that publishes column `c` (spec 093 T3: the stream asks whether a vector column was read
	//! from its text).
	FinalizeKernel KernelOf(idx_t c) const {
		return ops_[c].kernel;
	}

	//! True when column `c` never reaches an output vector (Skip arm).
	bool IsSkipped(idx_t c) const {
		return ops_[c].arm == AppendArm::Skip;
	}

private:
	//! Fold one finished column into the counters. Out of line and called only
	//! when they are on.
	void CountColumn(idx_t c, const ColumnStaging &st, idx_t row_count, uint64_t elapsed_ns);

	//! Publish the column as a CONSTANT vector when every row holds the same
	//! value, or every row is NULL (spec 056). Returns true when it did, in which
	//! case no kernel runs and no flat validity is published.
	//!
	//! Cheap to fail: a mixed-NULL column exits on a counter comparison, and a
	//! column of distinct values exits at row 1.
	bool TryEmitConstant(idx_t c, const ColumnStaging &st, const tds::ColumnMetadata &meta, idx_t row_count);
	//! Decode row 0 into slot 0 for a staged family, one call per column-chunk.
	void DecodeFirstValue(idx_t c, const ColumnStaging &st, const tds::ColumnMetadata &meta, Vector &out);

	StagingArena arena_;
	std::vector<ColumnOps> ops_;
	//! The staging for column c, bound once per result set.
	//!
	//! The arena holds its columns behind unique_ptr precisely so their addresses
	//! are stable, and this is why: reaching them through the arena costs TWO
	//! out-of-line calls per value — duckdb::vector's bounds check and
	//! duckdb::unique_ptr's null check, both of which can throw and therefore
	//! neither inline nor fold. In the hottest loop in the extension, that was
	//! two calls before every single append. A plain pointer array has neither.
	std::vector<ColumnStaging *> staging_;
	//! Output vectors for this chunk, indexed by SQL column. Null for Skip.
	std::vector<Vector *> targets_;
	//! Per-column NULL count for the chunk just finalized (D4 counters).
	std::vector<idx_t> chunk_nulls_;
	//! Per-column values read as NULL for not fitting the target (ChunkOutOfRange).
	std::vector<idx_t> chunk_out_of_range_;
	//! Per-column VariantNotes.
	std::vector<variant::VariantColumnNotes> variant_notes_;
	//! Per-column SpatialNotes.
	std::vector<spatial::SpatialColumnNotes> spatial_notes_;
	//! Columns StagedBytesExceed counts: those whose staged size is not bounded by their declared width (PLP), and
	//! the bounded Var ones when their worst cases reach payload_budget_. A code-page column is listed twice.
	//! Pointers, not indices: this list is walked once per ROW.
	std::vector<ColumnStaging *> budgeted_columns_;
	bool has_budgeted_column_ = false;
	idx_t payload_budget_ = 0;
	const std::vector<tds::ColumnMetadata> *metadata_ = nullptr;
	unique_ptr<tds::RowReader> reader_;
	//! Same reason as `staging_`: duckdb::unique_ptr's operator-> is a checked,
	//! out-of-line, throwing call, and the Skip arm takes it once per value.
	tds::RowReader *reader_ptr_ = nullptr;
	bool configured_ = false;
	bool counters_enabled_ = false;
	StagingCounters counters_;
};

}  // namespace staging
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
