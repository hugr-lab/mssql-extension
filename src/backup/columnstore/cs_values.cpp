#include "backup/columnstore/cs_values.hpp"

#include "backup/backup_bytes.hpp"
#include "backup/backup_system_tables.hpp"

#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

namespace {

uint32_t U32(const uint8_t *p) {
	return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
		   static_cast<uint32_t>(p[3]) << 24;
}

//! A time's bytes at scale p (3 to 5), as time / datetime2 / datetimeoffset records hold it.
uint32_t TimeBytes(uint8_t scale) {
	return scale <= 2 ? 3 : scale <= 4 ? 4 : 5;
}

uint64_t Pow10(int n) {
	uint64_t v = 1;
	for (int i = 0; i < n; i++) {
		v *= 10;
	}
	return v;
}

//! The low `n` bytes of `v`, little-endian; bytes past its 8 are 0 (a decimal of 13 or 17 bytes).
inline void PutLow(uint8_t *out, uint64_t v, uint32_t n) {
	for (uint32_t i = 0; i < n; i++) {
		out[i] = i < 8 ? static_cast<uint8_t>(v >> (8 * i)) : 0;
	}
}

}  // namespace

//! A canonical value `c` (a float's bits) in the record form of `form`; `divisor` the time's (TimeDivisor).
template <RecordKind KIND>
inline void PackAs(const RecordForm &form, uint64_t divisor, uint64_t c, uint8_t *out) {
	const uint32_t width = form.width;
	switch (KIND) {
	case RecordKind::Integer:
	case RecordKind::Date:
		PutLow(out, c, width);
		break;
	case RecordKind::Bit:
		out[0] = c != 0 ? 1 : 0;
		break;
	case RecordKind::Decimal: {
		const bool negative = static_cast<int64_t>(c) < 0;
		out[0] = negative ? 0 : 1;
		PutLow(out + 1, negative ? 0 - c : c, width - 1);
		break;
	}
	case RecordKind::Float:
		std::memcpy(out, &c, 8);  // the double's bits
		break;
	case RecordKind::Real: {
		// A real's canonical value is the float widened; a double past float's range (only a corrupt one) is the
		// infinity of its sign, not a narrowing the language leaves undefined.
		double d;
		std::memcpy(&d, &c, 8);
		const float f =
			std::fabs(d) <= std::numeric_limits<float>::max() || std::isnan(d)
				? static_cast<float>(d)
				: (d > 0 ? std::numeric_limits<float>::infinity() : -std::numeric_limits<float>::infinity());
		std::memcpy(out, &f, 4);
		break;
	}
	case RecordKind::Time:
		PutLow(out, c / divisor, width);
		break;
	case RecordKind::Datetime2:
		PutLow(out, (c & 0xFFFFFFFFFFull) / divisor, width - 3);
		PutLow(out + width - 3, c >> 40, 3);
		break;
	case RecordKind::DatetimeOffset:
		PutLow(out, (c & 0xFFFFFFull) / divisor, 3);
		PutLow(out + 3, c >> 24, 3);
		PutLow(out + 6, c >> 48, 2);
		break;
	default:
		break;
	}
}

uint64_t RecordForm::TimeDivisor() const {
	return kind == RecordKind::Time || kind == RecordKind::Datetime2 ? Pow10(7 - scale)
		   : kind == RecordKind::DatetimeOffset						 ? Pow10(2 - scale)
																	 : 1;
}

void RecordForm::Pack(int64_t canonical, uint8_t *out) const {
	const uint64_t c = static_cast<uint64_t>(canonical), divisor = TimeDivisor();
	switch (kind) {
	case RecordKind::Integer:
		return PackAs<RecordKind::Integer>(*this, divisor, c, out);
	case RecordKind::Bit:
		return PackAs<RecordKind::Bit>(*this, divisor, c, out);
	case RecordKind::Decimal:
		return PackAs<RecordKind::Decimal>(*this, divisor, c, out);
	case RecordKind::Float:
		return PackAs<RecordKind::Float>(*this, divisor, c, out);
	case RecordKind::Real:
		return PackAs<RecordKind::Real>(*this, divisor, c, out);
	case RecordKind::Date:
		return PackAs<RecordKind::Date>(*this, divisor, c, out);
	case RecordKind::Time:
		return PackAs<RecordKind::Time>(*this, divisor, c, out);
	case RecordKind::Datetime2:
		return PackAs<RecordKind::Datetime2>(*this, divisor, c, out);
	case RecordKind::DatetimeOffset:
		return PackAs<RecordKind::DatetimeOffset>(*this, divisor, c, out);
	case RecordKind::None:
		break;
	}
}

RecordForm RecordForm::Of(uint8_t system_type_id, uint8_t precision, uint8_t scale) {
	RecordForm f;
	switch (system_type_id) {
	case XTYPE_TINYINT:
		f.kind = RecordKind::Integer;
		f.width = 1;
		break;
	case XTYPE_SMALLINT:
		f.kind = RecordKind::Integer;
		f.width = 2;
		break;
	case XTYPE_INT:
	case XTYPE_SMALLMONEY:
	case XTYPE_SMALLDATETIME:
		f.kind = RecordKind::Integer;
		f.width = 4;
		break;
	case XTYPE_BIGINT:
	case XTYPE_MONEY:
	case XTYPE_DATETIME:
		f.kind = RecordKind::Integer;
		f.width = 8;
		break;
	case XTYPE_BIT:
		f.kind = RecordKind::Bit;
		f.width = 1;
		break;
	case XTYPE_DECIMAL:
	case XTYPE_NUMERIC:
		// SQL Server's storage: a sign byte and 4, 8, 12 or 16 bytes of magnitude by precision. A canonical value is
		// an int64 (encodings 1 / 2 / 4 up to precision 18; encoding 5's canonical pages, task 5: precision 19 seen).
		if (precision >= 1 && precision <= 38) {
			f.kind = RecordKind::Decimal;
			f.precision = precision;
			f.width = precision <= 9 ? 5 : precision <= 19 ? 9 : precision <= 28 ? 13 : 17;
		}
		break;
	case XTYPE_FLOAT:
		f.kind = RecordKind::Float;
		f.width = 8;
		break;
	case XTYPE_REAL:
		f.kind = RecordKind::Real;
		f.width = 4;
		break;
	case XTYPE_DATE:
		f.kind = RecordKind::Date;
		f.width = 3;
		break;
	case XTYPE_TIME:
		if (scale <= 7) {
			f.kind = RecordKind::Time;
			f.scale = scale;
			f.width = TimeBytes(scale);
		}
		break;
	case XTYPE_DATETIME2:
		if (scale <= 7) {
			f.kind = RecordKind::Datetime2;
			f.scale = scale;
			f.width = TimeBytes(scale) + 3;
		}
		break;
	case XTYPE_DATETIMEOFFSET:
		if (scale <= 2) {
			f.kind = RecordKind::DatetimeOffset;
			f.scale = scale;
			f.width = TimeBytes(scale) + 5;
		}
		break;
	default:
		break;
	}
	return f;
}

ValueDictionary::ValueDictionary(const uint8_t *data, size_t size, const std::string &what) {
	if (size < 56) {
		throw FormatError("backup: " + what + " (a dictionary) is " + std::to_string(size) +
						  " bytes, shorter than its header");
	}
	if (U32(data + 4) != 2) {
		throw FormatError("backup: " + what + " is not a non-string dictionary (its kind " +
						  std::to_string(U32(data + 4)) + ", not 2)");
	}
	const uint32_t entry = U32(data + 48);
	const uint64_t count = U32(data + 52);
	if (entry != 4 && entry != 8) {
		throw FormatError("backup: " + what + " has entries of " + std::to_string(entry) + " bytes, not 4 or 8");
	}
	if (count > (size - 56) / entry) {
		throw FormatError("backup: " + what + " claims " + std::to_string(count) + " entries of " +
						  std::to_string(entry) + " bytes in " + std::to_string(size - 56));
	}
	entry_bytes_ = entry;
	entries_.resize(static_cast<size_t>(count));
	const uint8_t *p = data + 56;
	for (size_t k = 0; k < entries_.size(); k++, p += entry) {
		if (entry == 4) {
			entries_[k] = static_cast<int32_t>(U32(p));
		} else {
			entries_[k] = static_cast<int64_t>(static_cast<uint64_t>(U32(p)) | static_cast<uint64_t>(U32(p + 4)) << 32);
		}
	}
}

SegmentValues::SegmentValues(const Segment &segment, const RecordForm &form, const ValueDictionary *primary,
							 int64_t primary_last_id, const ValueDictionary *secondary, const std::string &what)
	: form_(form),
	  encoding_(segment.encoding),
	  has_nulls_(segment.has_nulls),
	  null_value_(segment.null_value),
	  base_(segment.base_id),
	  primary_(primary),
	  primary_last_id_(primary_last_id),
	  secondary_(secondary),
	  what_(what) {
	auto refuse = [&](const std::string &why) { throw FormatError("backup: " + what + ": " + why); };
	// A decimal past 18 digits is no canonical int64's: encoding 5 holds it (E5§3.3), never 1, 2 or 4.
	if (form.kind == RecordKind::None || (form.kind == RecordKind::Decimal && form.precision > 18)) {
		refuse("a column of a type encodings 1, 2 and 4 do not hold");
	}
	if (encoding_ != 1 && encoding_ != 2 && encoding_ != 4) {
		refuse("encoding " + std::to_string(encoding_) + ", not 1, 2 or 4");
	}
	if (encoding_ == 2 && !primary && !secondary) {
		refuse("encoding 2 with no dictionary");
	}
	if (encoding_ == 2 && form.Floating() &&
		((primary && primary->EntryBytes() != 8) || (secondary && secondary->EntryBytes() != 8))) {
		// A floating column's entries are a double's bits (a real's widened): 4 bytes would be read as other bits.
		refuse("a dictionary of 4-byte entries for a floating column, whose values take 8");
	}
	if (encoding_ == 1 && form.Floating()) {
		if (!(segment.magnitude > 0) || !std::isfinite(segment.magnitude)) {
			refuse("magnitude " + std::to_string(segment.magnitude));
		}
		float_magnitude_ = segment.magnitude;
	} else if (encoding_ != 2 && !form.Floating()) {
		// An integer domain's: encoding 1's a power of ten (E5§3.2), encoding 4's 1 (E5's decoder multiplies by it,
		// reading 0 as 1; every encoding 4 segment of the fixtures has 1). A float under 4 is its bits: none.
		const double m = encoding_ == 4 && segment.magnitude == 0 ? 1 : segment.magnitude;
		if (!(m >= 1 && m <= 1e18) || std::floor(m) != m) {
			refuse("magnitude " + std::to_string(segment.magnitude) + ", not a whole number from 1 to 10^18");
		}
		magnitude_ = static_cast<int64_t>(m);
	}
	time_divisor_ = form.TimeDivisor();
}

// An entry index, in unsigned arithmetic: an id below 3 (or below the primary's last) wraps past every dictionary,
// a defined miss; a corrupt id near INT64_MIN does not overflow a signed subtraction.
static uint64_t Index(int64_t id, int64_t below) {
	return static_cast<uint64_t>(id) - static_cast<uint64_t>(below) - 3;
}

int64_t SegmentValues::Entry(int64_t id) const {
	if (primary_ && id <= primary_last_id_) {
		const uint64_t k = Index(id, 0);
		if (k < primary_->Size()) {
			return primary_->At(static_cast<size_t>(k));
		}
	} else if (secondary_) {
		// Past the primary's last id, the secondary's entry id - primary.last_id - 3 (E5's decoder; no non-string
		// primary with a secondary is in a fixture: the server made none, E5§5); with no primary, id - 3.
		const uint64_t k = Index(id, primary_ ? primary_last_id_ : 0);
		if (k < secondary_->Size()) {
			return secondary_->At(static_cast<size_t>(k));
		}
	}
	throw FormatError("backup: " + what_ + ": data id " + std::to_string(id) + " is in none of its dictionaries");
}

template <RecordKind KIND>
void SegmentValues::Pack(uint64_t c, uint8_t *out) const {
	PackAs<KIND>(form_, time_divisor_, c, out);
}

// An integer within its width's bytes (a tinyint unsigned; a 2- or 4-byte one signed or unsigned, as smalldatetime's
// minutes and days are), a date's day count within its three bytes, a decimal's magnitude within its bytes: packed into
// fewer bytes, a wider value would be another, defined one.
template <RecordKind KIND>
static bool FitsWidth(uint32_t w, uint64_t c) {
	switch (KIND) {
	case RecordKind::Integer: {
		if (w >= 8) {
			return true;
		}
		if (w == 1) {
			return c <= 0xFF;
		}
		const int64_t v = static_cast<int64_t>(c);
		return v >= -(static_cast<int64_t>(1) << (8 * w - 1)) && v < (static_cast<int64_t>(1) << (8 * w));
	}
	case RecordKind::Date:
		return w >= 8 || c < (static_cast<uint64_t>(1) << (8 * w));
	case RecordKind::Decimal: {
		const uint64_t m = static_cast<int64_t>(c) < 0 ? 0 - c : c;
		return w - 1 >= 8 || m < (static_cast<uint64_t>(1) << (8 * (w - 1)));
	}
	default:
		return true;
	}
}

template <RecordKind KIND>
bool SegmentValues::Fits(uint64_t c) const {
	return FitsWidth<KIND>(form_.width, c);
}

bool RecordForm::Fits(uint64_t canonical) const {
	switch (kind) {
	case RecordKind::Integer:
		return FitsWidth<RecordKind::Integer>(width, canonical);
	case RecordKind::Date:
		return FitsWidth<RecordKind::Date>(width, canonical);
	case RecordKind::Decimal:
		return FitsWidth<RecordKind::Decimal>(width, canonical);
	default:
		return true;
	}
}

template <int ENCODING, RecordKind KIND>
void SegmentValues::Run(const int64_t *ids, size_t count, uint8_t *out, bool *nulls) const {
	const uint32_t width = form_.width;
	for (size_t k = 0; k < count; k++, out += width) {
		const int64_t id = ids[k];
		// Unsigned arithmetic: a corrupt id wraps, a defined if meaningless value (int64 overflow is not).
		const int64_t value = ENCODING == 2 ? 0 : static_cast<int64_t>(static_cast<uint64_t>(id) + base_);
		nulls[k] = has_nulls_ && (ENCODING == 4 ? value : id) == null_value_;
		if (nulls[k]) {
			continue;
		}
		uint64_t c;
		if (ENCODING == 2) {
			c = static_cast<uint64_t>(Entry(id));  // a float's bits
		} else if (ENCODING == 1 && (KIND == RecordKind::Float || KIND == RecordKind::Real)) {
			const double d = static_cast<double>(value) / float_magnitude_;
			std::memcpy(&c, &d, 8);
		} else if (KIND == RecordKind::Float || KIND == RecordKind::Real) {
			c = static_cast<uint64_t>(value);  // encoding 4: the bits
		} else {
			c = static_cast<uint64_t>(value) * static_cast<uint64_t>(magnitude_);
		}
		if (!Fits<KIND>(c)) {
			nulls[k] = true;
			out_of_range_++;
			continue;
		}
		Pack<KIND>(c, out);
	}
}

template <RecordKind KIND>
void SegmentValues::PackEntries(size_t first, size_t count, uint8_t *out) const {
	const size_t primary = primary_ ? primary_->Size() : 0;
	for (size_t k = first; k < first + count; k++, out += form_.width) {
		const int64_t c = k < primary ? primary_->At(k) : secondary_->At(k - primary);
		if (!Fits<KIND>(static_cast<uint64_t>(c))) {
			throw FormatError("backup: " + what_ + ": dictionary entry " + std::to_string(k) +
							  " out of the column's range");
		}
		Pack<KIND>(static_cast<uint64_t>(c), out);
	}
}

size_t SegmentValues::DictionarySize() const {
	return (primary_ ? primary_->Size() : 0) + (secondary_ ? secondary_->Size() : 0);
}

void SegmentValues::EntryRecords(size_t first, size_t count, uint8_t *out) const {
	if (encoding_ != 2 || first + count > DictionarySize()) {
		throw std::logic_error("backup: SegmentValues::EntryRecords of " + what_ + " past its dictionaries");
	}
	switch (form_.kind) {
	case RecordKind::Integer:
		return PackEntries<RecordKind::Integer>(first, count, out);
	case RecordKind::Bit:
		return PackEntries<RecordKind::Bit>(first, count, out);
	case RecordKind::Decimal:
		return PackEntries<RecordKind::Decimal>(first, count, out);
	case RecordKind::Float:
		return PackEntries<RecordKind::Float>(first, count, out);
	case RecordKind::Real:
		return PackEntries<RecordKind::Real>(first, count, out);
	case RecordKind::Date:
		return PackEntries<RecordKind::Date>(first, count, out);
	case RecordKind::Time:
		return PackEntries<RecordKind::Time>(first, count, out);
	case RecordKind::Datetime2:
		return PackEntries<RecordKind::Datetime2>(first, count, out);
	case RecordKind::DatetimeOffset:
		return PackEntries<RecordKind::DatetimeOffset>(first, count, out);
	case RecordKind::None:
		break;
	}
}

void SegmentValues::Slots(const int64_t *ids, size_t count, uint32_t *slots) const {
	const size_t primary = primary_ ? primary_->Size() : 0;
	const uint32_t null_slot = static_cast<uint32_t>(DictionarySize());
	for (size_t k = 0; k < count; k++) {
		const int64_t id = ids[k];
		if (has_nulls_ && id == null_value_) {
			slots[k] = null_slot;
			continue;
		}
		if (primary_ && id <= primary_last_id_) {
			const uint64_t e = Index(id, 0);
			if (e < primary) {
				slots[k] = static_cast<uint32_t>(e);
				continue;
			}
		} else if (secondary_) {
			const uint64_t e = Index(id, primary_ ? primary_last_id_ : 0);
			if (e < secondary_->Size()) {
				slots[k] = static_cast<uint32_t>(primary + static_cast<size_t>(e));
				continue;
			}
		}
		throw FormatError("backup: " + what_ + ": data id " + std::to_string(id) + " is in none of its dictionaries");
	}
}

template <int ENCODING>
void SegmentValues::ByKind(const int64_t *ids, size_t count, uint8_t *out, bool *nulls) const {
	switch (form_.kind) {
	case RecordKind::Integer:
		return Run<ENCODING, RecordKind::Integer>(ids, count, out, nulls);
	case RecordKind::Bit:
		return Run<ENCODING, RecordKind::Bit>(ids, count, out, nulls);
	case RecordKind::Decimal:
		return Run<ENCODING, RecordKind::Decimal>(ids, count, out, nulls);
	case RecordKind::Float:
		return Run<ENCODING, RecordKind::Float>(ids, count, out, nulls);
	case RecordKind::Real:
		return Run<ENCODING, RecordKind::Real>(ids, count, out, nulls);
	case RecordKind::Date:
		return Run<ENCODING, RecordKind::Date>(ids, count, out, nulls);
	case RecordKind::Time:
		return Run<ENCODING, RecordKind::Time>(ids, count, out, nulls);
	case RecordKind::Datetime2:
		return Run<ENCODING, RecordKind::Datetime2>(ids, count, out, nulls);
	case RecordKind::DatetimeOffset:
		return Run<ENCODING, RecordKind::DatetimeOffset>(ids, count, out, nulls);
	case RecordKind::None:
		break;
	}
}

void SegmentValues::Records(const int64_t *ids, size_t count, uint8_t *out, bool *nulls) const {
	switch (encoding_) {
	case 1:
		return ByKind<1>(ids, count, out, nulls);
	case 2:
		return ByKind<2>(ids, count, out, nulls);
	default:
		return ByKind<4>(ids, count, out, nulls);
	}
}

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
