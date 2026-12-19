//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/columnstore/cs_values.hpp
//
// Spec 088 task 3: a segment of encoding 1, 2 or 4 read as its column's values in the form a record holds them --
// what a delta store's rows hold (task 6) -- so the reader's RecordStager stages them a column at a time
// (StageColumn) and the codec's kernels convert them, as for a rowstore table: one path into DuckDB's types.
//
// A data id's canonical value (E5§3.2-3.4):
//   encoding 1  integer domains (id + base_id) x magnitude; float / real (id + base_id) / magnitude
//   encoding 2  its dictionary's entry: ids 3 .. primary.last_id the primary's at id - 3, larger the secondary's
//               at id - primary.last_id - 3 (with no primary, the secondary's at id - 3); a float's IEEE bits
//   encoding 4  id + base_id, times magnitude for an integer domain (E5's decoder; 1 in every fixture, read as 1
//               where 0); a float's IEEE bits of id + base_id
// NULL where the segment has NULLs and, under encodings 1 and 2, the id is null_value; under 4 the value id + base_id
// is (measured on test/data/backup/columnstore: cs_enc_wide.i, base_id -2146345036 = null_value, its NULLs id 0).
//
// The canonical value as a record holds it:
//   tinyint .. bigint, money, smallmoney   its low 1 / 2 / 4 / 8 bytes (two's complement; money in 1/10000)
//   datetime, smalldatetime                its low 8 / 4 bytes: ticks u32 + days i32 / minutes u16 + days u16
//   bit                                    one byte, 0 or 1
//   decimal / numeric                      the unscaled integer as a sign byte (1 positive) + magnitude, 4 / 8 / 12 /
//                                          16 bytes by precision (encodings 1 / 2 / 4 up to 18; encoding 5's canonical
//                                          pages, 19 seen)
//   float / real                           the double / the float (a real's canonical value is widened to double)
//   date                                   3 bytes, days since 0001-01-01
//   time(p)                                the time in 100 ns / 10^(7 - p), in 3 to 5 bytes
//   datetime2(p)                           days << 40 | time in 100 ns: the time as time(p)'s, then 3 bytes of days
//   datetimeoffset(p <= 2)                 offset << 48 | UTC days << 24 | UTC time in 10 ms: the time in 10 ms /
//                                          10^(2 - p) in 3 bytes, 3 bytes of days, i16 offset minutes
// A type with no canonical form here is RecordKind::None: strings, binaries and uniqueidentifier (encodings 3 / 5,
// tasks 4-5) and datetimeoffset(p > 2) (encoding 5 only, its row bytes). DuckDB-free (085 D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/columnstore/cs_catalog.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

enum class RecordKind : uint8_t { None, Integer, Bit, Decimal, Float, Real, Date, Time, Datetime2, DatetimeOffset };

//! How a column's canonical values are put in its record form.
struct RecordForm {
	RecordKind kind = RecordKind::None;
	uint32_t width = 0;		// the record's bytes of a value
	uint8_t scale = 0;		// time / datetime2 / datetimeoffset: the column's
	uint8_t precision = 0;	// a decimal's

	//! The form of a column of system type `system_type_id` (XTYPE_*), `precision`, `scale`.
	static RecordForm Of(uint8_t system_type_id, uint8_t precision, uint8_t scale);
	//! A canonical value (a float's bits) put in this form at `out` (`width` bytes): one value, where SegmentValues
	//! puts a run (encoding 5's canonical pages, task 5).
	void Pack(int64_t canonical, uint8_t *out) const;
	//! What a time's 100 ns (datetimeoffset's 10 ms) are divided by for the column's scale.
	uint64_t TimeDivisor() const;
	//! Whether `canonical` is a value of this form: an integer, a date's days, a decimal's magnitude within the width
	//! (a wider one, packed, would be another value; SegmentValues reads such an id as NULL, D5).
	bool Fits(uint64_t canonical) const;
	bool Floating() const {
		return kind == RecordKind::Float || kind == RecordKind::Real;
	}
};

//! A non-string dictionary (sys.column_store_dictionaries.type 1 integer, 4 float; E5§3.4): a 48-byte header whose
//! word +4 is 2 (a string dictionary's is 3), u32 entry size (4 or 8) at +48, u32 count N at +52, then the N
//! entries in hash order -- int32 / int64 canonical values, or a float's IEEE bits. Entry k is data id k + 3.
class ValueDictionary {
public:
	//! A FormatError naming `what` for a string dictionary, another entry size, or entries past `size`.
	ValueDictionary(const uint8_t *data, size_t size, const std::string &what);
	size_t Size() const {
		return entries_.size();
	}
	//! Its entries' size: 4 or 8 bytes.
	uint32_t EntryBytes() const {
		return entry_bytes_;
	}
	int64_t At(size_t k) const {
		return entries_[k];
	}

private:
	std::vector<int64_t> entries_;
	uint32_t entry_bytes_ = 8;
};

//! A segment of encoding 1, 2 or 4 of a column of `form`, its data ids read as record forms.
class SegmentValues {
public:
	//! For encoding 2 its dictionaries: `primary` (its `primary_last_id`) and `secondary`, either null when the
	//! segment has none. A FormatError naming `what` for another encoding, a form of RecordKind::None, encoding 2
	//! with no dictionary, or an integer domain's magnitude that is not a whole number from 1 to 10^18.
	SegmentValues(const Segment &segment, const RecordForm &form, const ValueDictionary *primary,
				  int64_t primary_last_id, const ValueDictionary *secondary, const std::string &what);

	//! The values of `count` data ids: each at `out + k * Form().width`, `nulls[k]` set for a NULL (its bytes left as
	//! they were). An id of encoding 2 outside its dictionaries is a FormatError naming it (invariant 3).
	void Records(const int64_t *ids, size_t count, uint8_t *out, bool *nulls) const;
	//! How many values Records read as NULL since it was last asked, being out of the column's range: a corrupt id or
	//! base (review of #705, D5: never a wrong value, as a narrower width's bytes of it would be).
	uint64_t TakeOutOfRange() const {
		const uint64_t n = out_of_range_;
		out_of_range_ = 0;
		return n;
	}

	const RecordForm &Form() const {
		return form_;
	}

	//! Encoding 2's dictionary vector (D2): its dictionaries' entries, the primary's then the secondary's, are
	//! decoded once (EntryRecords: entries [first, first + count) in record form), and a chunk's values are their
	//! slots (Slots: primary entry k at k, secondary entry k at the primary's size + k, a NULL at DictionarySize(),
	//! the vector's NULL slot; an id in no dictionary a FormatError, invariant 3).
	size_t DictionarySize() const;
	void EntryRecords(size_t first, size_t count, uint8_t *out) const;
	void Slots(const int64_t *ids, size_t count, uint32_t *slots) const;

private:
	template <RecordKind KIND>
	void Pack(uint64_t canonical, uint8_t *out) const;
	template <RecordKind KIND>
	void PackEntries(size_t first, size_t count, uint8_t *out) const;
	template <int ENCODING, RecordKind KIND>
	void Run(const int64_t *ids, size_t count, uint8_t *out, bool *nulls) const;
	//! Whether canonical `c` is a value of the column's record form (Run, PackEntries).
	template <RecordKind KIND>
	bool Fits(uint64_t c) const;
	template <int ENCODING>
	void ByKind(const int64_t *ids, size_t count, uint8_t *out, bool *nulls) const;
	int64_t Entry(int64_t id) const;

	RecordForm form_;
	//! Records' values out of the column's range since TakeOutOfRange, read as NULL (one reader a column: no lock).
	mutable uint64_t out_of_range_ = 0;
	int encoding_ = 0;
	bool has_nulls_ = false;
	int64_t null_value_ = 0;
	int64_t base_ = 0;
	int64_t magnitude_ = 1;		  // an integer domain's (encodings 1, 4)
	double float_magnitude_ = 1;  // a float's (encoding 1)
	uint64_t time_divisor_ = 1;	  // time / datetime2: 10^(7 - p); datetimeoffset: 10^(2 - p)
	const ValueDictionary *primary_ = nullptr;
	int64_t primary_last_id_ = 0;
	const ValueDictionary *secondary_ = nullptr;
	std::string what_;
};

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
