#include "backup/backup_in_memory_value.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "backup/backup_bytes.hpp"
#include "backup/backup_system_tables.hpp"
#include "codec/code_page/code_page.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

namespace code_page = codec::code_page;

//===----------------------------------------------------------------------===//
// Types
//===----------------------------------------------------------------------===//

static uint32_t TimeBytes(uint32_t scale) {
	return scale <= 2 ? 3 : scale <= 4 ? 4 : 5;
}

static bool Set(InMemoryType &out, InMemoryKind kind, uint32_t width) {
	out.kind = kind;
	out.width = width;
	return true;
}

static bool SetText(InMemoryType &out, int32_t collation_id) {
	const auto *row = code_page::FindCollationById(collation_id);
	out.code_page = row ? row->code_page : code_page::CODE_PAGE_NOT_FOUND;
	return Set(out, InMemoryKind::Text, 0);
}

bool InMemoryType::OfCheckpoint(const CheckpointColumn &c, InMemoryType &out) {
	out = InMemoryType();
	out.precision = c.precision;
	out.scale = c.scale;
	const std::string &t = c.type;
	const bool padded = t == "HkChar" || t == "HkWChar" || t == "HkBin";
	out.padded = padded ? c.max_length : 0;
	const bool variable = t.find("Char") != std::string::npos || t.find("Bin") != std::string::npos;
	out.longest = variable && t.compare(0, 5, "HkMax") != 0 ? c.max_length : 0;
	if (t == "HkBit") {
		return Set(out, InMemoryKind::Bit, 1);
	}
	if (t == "HkTinyInt") {
		return Set(out, InMemoryKind::Int, 1);
	}
	if (t == "HkSmallInt") {
		return Set(out, InMemoryKind::Int, 2);
	}
	if (t == "HkInt") {
		return Set(out, InMemoryKind::Int, 4);
	}
	if (t == "HkBigInt") {
		return Set(out, InMemoryKind::Int, 8);
	}
	if (t == "HkSmallMoney") {
		return Set(out, InMemoryKind::Money, 4);
	}
	if (t == "HkMoney") {
		return Set(out, InMemoryKind::Money, 8);
	}
	if (t == "HkNumeric") {
		return c.precision >= 1 && c.precision <= 18 && c.scale <= c.precision && Set(out, InMemoryKind::Decimal, 8);
	}
	if (t == "HkLargeNumeric") {
		return c.precision >= 19 && c.precision <= 38 && c.scale <= c.precision && Set(out, InMemoryKind::Decimal, 16);
	}
	if (t == "HkFloat") {
		return Set(out, InMemoryKind::Float, 4);
	}
	if (t == "HkDouble") {
		return Set(out, InMemoryKind::Float, 8);
	}
	if (t == "HkDate") {
		return Set(out, InMemoryKind::Date, 4);
	}
	if (t == "HkTime") {
		return c.scale <= 7 && Set(out, InMemoryKind::Time, 8);
	}
	if (t == "HkSmallDateTime") {
		return Set(out, InMemoryKind::SmallDatetime, 4);
	}
	if (t == "HkDateTime") {
		return Set(out, InMemoryKind::Datetime, 8);
	}
	if (t == "HkDateTime2") {
		return c.scale <= 7 && Set(out, InMemoryKind::Datetime2, 8);
	}
	if (t == "HkGuid") {
		return Set(out, InMemoryKind::Guid, 16);
	}
	if (t == "HkChar" || t == "HkVarChar" || t == "HkMaxVarChar") {
		return SetText(out, static_cast<int32_t>(c.collation));
	}
	if (t == "HkWChar" || t == "HkVarWChar" || t == "HkMaxVarWChar") {
		return Set(out, InMemoryKind::UnicodeText, 0);
	}
	if (t == "HkBin" || t == "HkVarBin" || t == "HkMaxVarBin") {
		return Set(out, InMemoryKind::Bytes, 0);
	}
	return false;
}

InMemoryType InMemoryType::Record() const {
	InMemoryType out = *this;
	out.record = true;
	switch (kind) {
	case InMemoryKind::Decimal:
		out.width = precision <= 9 ? 5 : precision <= 19 ? 9 : precision <= 28 ? 13 : 17;
		break;
	case InMemoryKind::Date:
		out.width = 3;
		break;
	case InMemoryKind::Time:
		out.width = TimeBytes(scale);
		break;
	case InMemoryKind::Datetime2:
		out.width = TimeBytes(scale) + 3;
		break;
	default:
		break;
	}
	return out;
}

bool InMemoryType::OfCatalog(uint8_t xtype, uint32_t precision, uint32_t scale, int32_t max_length,
							 int32_t collation_id, InMemoryType &out) {
	out = InMemoryType();
	out.record = true;
	out.precision = precision;
	out.scale = scale;
	const bool padded = xtype == XTYPE_CHAR || xtype == XTYPE_NCHAR || xtype == XTYPE_BINARY;
	out.padded = padded && max_length > 0 ? static_cast<uint32_t>(max_length) : 0;
	const bool variable = padded || xtype == XTYPE_VARCHAR || xtype == XTYPE_NVARCHAR || xtype == XTYPE_VARBINARY;
	out.longest = variable && max_length > 0 ? static_cast<uint32_t>(max_length) : 0;
	switch (xtype) {
	case XTYPE_BIT:
		return Set(out, InMemoryKind::Bit, 1);
	case XTYPE_TINYINT:
		return Set(out, InMemoryKind::Int, 1);
	case XTYPE_SMALLINT:
		return Set(out, InMemoryKind::Int, 2);
	case XTYPE_INT:
		return Set(out, InMemoryKind::Int, 4);
	case XTYPE_BIGINT:
		return Set(out, InMemoryKind::Int, 8);
	case XTYPE_SMALLMONEY:
		return Set(out, InMemoryKind::Money, 4);
	case XTYPE_MONEY:
		return Set(out, InMemoryKind::Money, 8);
	case XTYPE_DECIMAL:
	case XTYPE_NUMERIC:
		return precision >= 1 && precision <= 38 && scale <= precision &&
			   Set(out, InMemoryKind::Decimal,
				   precision <= 9	 ? 5
				   : precision <= 19 ? 9
				   : precision <= 28 ? 13
									 : 17);
	case XTYPE_REAL:
		return Set(out, InMemoryKind::Float, 4);
	case XTYPE_FLOAT:
		return Set(out, InMemoryKind::Float, 8);
	case XTYPE_DATE:
		return Set(out, InMemoryKind::Date, 3);
	case XTYPE_TIME:
		return scale <= 7 && Set(out, InMemoryKind::Time, TimeBytes(scale));
	case XTYPE_SMALLDATETIME:
		return Set(out, InMemoryKind::SmallDatetime, 4);
	case XTYPE_DATETIME:
		return Set(out, InMemoryKind::Datetime, 8);
	case XTYPE_DATETIME2:
		return scale <= 7 && Set(out, InMemoryKind::Datetime2, TimeBytes(scale) + 3);
	case XTYPE_UNIQUEIDENTIFIER:
		return Set(out, InMemoryKind::Guid, 16);
	case XTYPE_CHAR:
	case XTYPE_VARCHAR:
		return SetText(out, collation_id);
	case XTYPE_NCHAR:
	case XTYPE_NVARCHAR:
		return Set(out, InMemoryKind::UnicodeText, 0);
	case XTYPE_BINARY:
	case XTYPE_VARBINARY:
		return Set(out, InMemoryKind::Bytes, 0);
	default:
		return false;
	}
}

//===----------------------------------------------------------------------===//
// Values of any type
//===----------------------------------------------------------------------===//

namespace {

constexpr int64_t DAYS_TO_1900 = 693595;  // 0001-01-01 to 1900-01-01, the epoch of the row's dates
constexpr int64_t LAST_DAY = 3652058;	  // 9999-12-31, from 0001-01-01
constexpr int64_t DATETIME_TICKS_A_DAY = 25920000;
constexpr int64_t MINUTES_A_DAY = 1440;
constexpr int64_t UNITS_A_DAY = 864000000000;  // 100 ns
constexpr int64_t UNITS_A_MINUTE = 600000000;

//! A number of up to 160 bits: its magnitude, over 10^scale.
struct Number {
	bool negative = false;
	uint32_t limbs[5] = {0, 0, 0, 0, 0};
	uint32_t scale = 0;

	void SetMagnitude(uint64_t low, uint64_t high = 0) {
		limbs[0] = static_cast<uint32_t>(low);
		limbs[1] = static_cast<uint32_t>(low >> 32);
		limbs[2] = static_cast<uint32_t>(high);
		limbs[3] = static_cast<uint32_t>(high >> 32);
		limbs[4] = 0;
	}
	void SetSigned(int64_t value) {
		negative = value < 0;
		SetMagnitude(negative ? 0 - static_cast<uint64_t>(value) : static_cast<uint64_t>(value));
	}
	uint64_t Low() const {
		return limbs[0] | static_cast<uint64_t>(limbs[1]) << 32;
	}
	uint64_t High() const {
		return limbs[2] | static_cast<uint64_t>(limbs[3]) << 32;
	}
	bool Zero() const {
		return (Low() | High() | limbs[4]) == 0;
	}
	//! False past 160 bits.
	bool TimesTenPlus(uint32_t digit) {
		uint64_t carry = digit;
		for (auto &limb : limbs) {
			carry += static_cast<uint64_t>(limb) * 10;
			limb = static_cast<uint32_t>(carry);
			carry >>= 32;
		}
		return carry == 0;
	}
	uint32_t OverTen() {
		uint64_t rest = 0;
		for (int i = 4; i >= 0; i--) {
			rest = rest << 32 | limbs[i];
			limbs[i] = static_cast<uint32_t>(rest / 10);
			rest %= 10;
		}
		return static_cast<uint32_t>(rest);
	}
	//! At another scale: a digit dropped rounds half away from zero, or not at all (`truncate`).
	bool Rescale(uint32_t to, bool truncate = false) {
		uint32_t dropped = 0;
		while (scale > to) {
			dropped = OverTen();
			scale--;
		}
		while (scale < to) {
			if (!TimesTenPlus(0)) {
				return false;
			}
			scale++;
		}
		if (dropped >= 5 && !truncate) {
			for (auto &limb : limbs) {
				if (++limb != 0) {
					break;
				}
			}
		}
		return true;
	}
	std::string Digits() const {
		Number rest = *this;
		std::string digits;
		while (!rest.Zero() || digits.size() <= scale) {
			digits.insert(digits.begin(), static_cast<char>('0' + rest.OverTen()));
		}
		if (scale > 0) {
			digits.insert(digits.size() - scale, 1, '.');
		}
		return negative && !Zero() ? "-" + digits : digits;
	}
	//! [spaces][sign]digits[.digits][spaces]
	bool Parse(const std::string &text) {
		size_t at = text.find_first_not_of(' ');
		size_t end = text.find_last_not_of(' ');
		if (at == std::string::npos) {
			return false;
		}
		end++;
		if (text[at] == '-' || text[at] == '+') {
			negative = text[at] == '-';
			at++;
		}
		bool point = false;
		bool any = false;
		for (; at < end; at++) {
			if (text[at] == '.' && !point) {
				point = true;
				continue;
			}
			if (text[at] < '0' || text[at] > '9' || !TimesTenPlus(static_cast<uint32_t>(text[at] - '0'))) {
				return false;
			}
			any = true;
			scale += point;
		}
		return any;
	}
};

enum class Family : uint8_t { Number, Float, Temporal, Guid, Text, Bytes };

Family FamilyOf(InMemoryKind kind) {
	switch (kind) {
	case InMemoryKind::Bit:
	case InMemoryKind::Int:
	case InMemoryKind::Money:
	case InMemoryKind::Decimal:
		return Family::Number;
	case InMemoryKind::Float:
		return Family::Float;
	case InMemoryKind::Date:
	case InMemoryKind::Time:
	case InMemoryKind::SmallDatetime:
	case InMemoryKind::Datetime:
	case InMemoryKind::Datetime2:
		return Family::Temporal;
	case InMemoryKind::Guid:
		return Family::Guid;
	case InMemoryKind::Text:
	case InMemoryKind::UnicodeText:
		return Family::Text;
	case InMemoryKind::Bytes:
		break;
	}
	return Family::Bytes;
}

//! A value out of its slot; the members its family uses.
struct AnyValue {
	Number number;
	double real = 0;
	int64_t days = 0;	// since 1900-01-01
	int64_t units = 0;	// of 100 ns, in the day
	std::u16string text;
	const uint8_t *bytes = nullptr;
	size_t size = 0;
};

void Put(std::string &out, uint64_t value, size_t bytes) {
	for (size_t i = 0; i < bytes; i++) {
		out += static_cast<char>(value >> (8 * i));
	}
}

int64_t Power(uint32_t exponent) {
	int64_t power = 1;
	for (uint32_t i = 0; i < exponent; i++) {
		power *= 10;
	}
	return power;
}

//! `value` in units of `size` into whole days and the rest; before the epoch the days go down.
void SplitDays(int64_t value, int64_t day, int64_t &days, int64_t &rest) {
	days = value / day;
	rest = value % day;
	if (rest < 0) {
		rest += day;
		days--;
	}
}

std::string Ascii(const std::u16string &text) {
	std::string out;
	for (const char16_t c : text) {
		out += c < 0x80 ? static_cast<char>(c) : '?';
	}
	return out;
}

void FromAscii(const std::string &text, std::u16string &out) {
	out.assign(text.begin(), text.end());
}

//! A day SQL Server has: 0001-01-01 to 9999-12-31.
bool InCalendar(int64_t days_since_1900) {
	return days_since_1900 >= -DAYS_TO_1900 && days_since_1900 <= LAST_DAY - DAYS_TO_1900;
}

//! `bytes` of a record's value, low byte first.
uint64_t LowBytes(const uint8_t *value, size_t bytes) {
	uint64_t out = 0;
	for (size_t i = bytes; i-- > 0;) {
		out = out << 8 | value[i];
	}
	return out;
}

//! A decimal or a date's value in the record form, `type.width` bytes; any other is as in its slot.
bool ReadRecordValue(const InMemoryType &type, const uint8_t *value, AnyValue &out) {
	switch (type.kind) {
	case InMemoryKind::Decimal:
		out.number.negative = value[0] == 0;
		out.number.SetMagnitude(LowBytes(value + 1, std::min<size_t>(type.width - 1, 8)),
								type.width > 9 ? LowBytes(value + 9, type.width - 9) : 0);
		out.number.scale = type.scale;
		return true;
	case InMemoryKind::SmallDatetime:
		out.units = static_cast<int64_t>(LowBytes(value, 2)) * UNITS_A_MINUTE;
		out.days = static_cast<int64_t>(LowBytes(value + 2, 2));
		break;
	case InMemoryKind::Datetime:
		out.units = (static_cast<int64_t>(LowBytes(value, 4)) * 100000 + 1) / 3;
		out.days = static_cast<int32_t>(LowBytes(value + 4, 4));
		break;
	default: {
		const uint32_t time = type.kind == InMemoryKind::Date ? 0 : TimeBytes(type.scale);
		out.units = static_cast<int64_t>(LowBytes(value, time)) * Power(7 - (time == 0 ? 7 : type.scale));
		if (type.kind != InMemoryKind::Time) {
			out.days = static_cast<int64_t>(LowBytes(value + time, 3)) - DAYS_TO_1900;
		}
		break;
	}
	}
	return out.units < UNITS_A_DAY && InCalendar(out.days);
}

bool ReadValue(const InMemoryType &type, const uint8_t *value, size_t size, AnyValue &out) {
	ByteReader r(value, size, "a memory-optimized value");
	out.bytes = value;
	out.size = size;
	if (type.record && (type.kind == InMemoryKind::Decimal || FamilyOf(type.kind) == Family::Temporal)) {
		return ReadRecordValue(type, value, out);
	}
	switch (type.kind) {
	case InMemoryKind::Bit:
		out.number.SetMagnitude(r.U8(0) != 0);
		return true;
	case InMemoryKind::Int:
	case InMemoryKind::Money:
		out.number.SetSigned(type.width == 1   ? r.U8(0)
							 : type.width == 2 ? r.I16(0)
							 : type.width == 4 ? r.I32(0)
											   : r.I64(0));
		out.number.scale = type.kind == InMemoryKind::Money ? 4 : 0;
		return true;
	case InMemoryKind::Decimal:
		if (type.width == 8) {
			out.number.SetSigned(r.I64(0));
		} else {
			uint64_t low = r.U64(0);
			uint64_t high = r.U64(8);
			out.number.negative = (high >> 63) != 0;
			if (out.number.negative) {
				low = 0 - low;
				high = ~high + (low == 0);
			}
			out.number.SetMagnitude(low, high);
		}
		out.number.scale = type.scale;
		return true;
	case InMemoryKind::Float:
		if (type.width == 4) {
			const uint32_t bits = r.U32(0);
			float single;
			std::memcpy(&single, &bits, sizeof(single));
			out.real = single;
		} else {
			const uint64_t bits = r.U64(0);
			std::memcpy(&out.real, &bits, sizeof(out.real));
		}
		return true;
	case InMemoryKind::Date:
		out.days = r.I32(0);
		return InCalendar(out.days);
	case InMemoryKind::Time:
		out.units = r.I64(0);
		if (out.units < 0 || out.units >= 86400 * Power(type.scale)) {
			return false;
		}
		out.units *= Power(7 - type.scale);
		return true;
	case InMemoryKind::SmallDatetime:
		SplitDays(r.U32(0), MINUTES_A_DAY, out.days, out.units);
		out.units *= UNITS_A_MINUTE;
		return InCalendar(out.days);
	case InMemoryKind::Datetime:
		SplitDays(r.I64(0), DATETIME_TICKS_A_DAY, out.days, out.units);
		out.units = (out.units * 100000 + 1) / 3;
		return InCalendar(out.days);
	case InMemoryKind::Datetime2:
		SplitDays(r.I64(0), 86400 * Power(type.scale), out.days, out.units);
		out.units *= Power(7 - type.scale);
		return InCalendar(out.days);
	case InMemoryKind::Text: {
		if (type.code_page == code_page::CODE_PAGE_UTF8) {
			for (size_t i = 0; i < size;) {
				const uint8_t lead = value[i];
				const size_t length = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
				if (length > size - i) {
					return false;
				}
				uint32_t c = length == 1 ? lead : lead & (0xFF >> (length + 1));
				for (size_t k = 1; k < length; k++) {
					c = c << 6 | (value[i + k] & 0x3F);
				}
				if (c >= 0x10000) {
					out.text += static_cast<char16_t>(0xD800 + ((c - 0x10000) >> 10));
					c = 0xDC00 + ((c - 0x10000) & 0x3FF);
				}
				out.text += static_cast<char16_t>(c);
				i += length;
			}
			return true;
		}
		const auto *page = code_page::FindCodePage(type.code_page);
		if (!page) {
			return false;
		}
		out.text.resize(size);
		out.text.resize(size == 0 ? 0 : code_page::DecodeToUtf16(*page, value, size, &out.text[0]));
		return true;
	}
	case InMemoryKind::UnicodeText:
		for (size_t i = 0; i + 1 < size; i += 2) {
			out.text += static_cast<char16_t>(value[i] | value[i + 1] << 8);
		}
		return true;
	case InMemoryKind::Guid:
	case InMemoryKind::Bytes:
		break;
	}
	return true;
}

//===----------------------------------------------------------------------===//
// Any value as T-SQL's CONVERT writes it (style 0)
//===----------------------------------------------------------------------===//

void CivilOf(int64_t days_since_1900, int &year, int &month, int &day) {
	const int64_t z = days_since_1900 + DAYS_TO_1900 + 306;	 // from 0000-03-01
	const int64_t era = z / 146097;
	const int64_t doe = z - era * 146097;
	const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const int64_t mp = (5 * doy + 2) / 153;
	day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
	month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
	year = static_cast<int>(yoe + era * 400 + (month <= 2 ? 1 : 0));
}

std::string DateText(const InMemoryType &type, const AnyValue &v) {
	static const char *const MONTHS[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
										 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
	int year = 0;
	int month = 1;
	int day = 0;
	CivilOf(v.days, year, month, day);
	const int minutes = static_cast<int>(v.units / UNITS_A_MINUTE);
	char text[64];
	if (type.kind == InMemoryKind::Datetime || type.kind == InMemoryKind::SmallDatetime) {
		const int hour = minutes / 60;
		std::snprintf(text, sizeof(text), "%s %2d %04d %2d:%02d%s", MONTHS[month - 1], day, year,
					  hour % 12 == 0 ? 12 : hour % 12, minutes % 60, hour < 12 ? "AM" : "PM");
		return text;
	}
	std::string out;
	if (type.kind != InMemoryKind::Time) {
		std::snprintf(text, sizeof(text), "%04d-%02d-%02d", year, month, day);
		out = text;
	}
	if (type.kind != InMemoryKind::Date) {
		std::snprintf(text, sizeof(text), "%s%02d:%02d:%02d", out.empty() ? "" : " ", minutes / 60, minutes % 60,
					  static_cast<int>(v.units / 10000000 % 60));
		out += text;
		if (type.scale > 0) {
			std::snprintf(text, sizeof(text), ".%07d", static_cast<int>(v.units % 10000000));
			out += std::string(text).substr(0, 1 + type.scale);
		}
	}
	return out;
}

std::string FloatText(double value) {
	char text[40];
	std::snprintf(text, sizeof(text), "%.6g", value);
	std::string out = text;
	const size_t e = out.find('e');
	if (e != std::string::npos && out.size() - e == 4) {
		out.insert(e + 2, 1, '0');	// 1e+06 -> 1e+006
	}
	return out;
}

std::string GuidText(const uint8_t *bytes) {
	return CheckpointGuid(bytes);
}

//===----------------------------------------------------------------------===//
// Text and bytes as T-SQL reads them
//===----------------------------------------------------------------------===//

std::string Trimmed(const std::string &text) {
	const size_t at = text.find_first_not_of(' ');
	return at == std::string::npos ? std::string() : text.substr(at, text.find_last_not_of(' ') + 1 - at);
}

bool SameWord(const std::string &text, const char *word) {
	size_t i = 0;
	for (; i < text.size() && word[i] != '\0'; i++) {
		if ((text[i] | 0x20) != word[i]) {
			return false;
		}
	}
	return i == text.size() && word[i] == '\0';
}

//! A text as a number of `to`'s: nothing is 0 but for a decimal; a bit takes true and false, a money its $ and commas.
bool NumberOfText(const InMemoryType &to, const std::string &given, Number &out) {
	std::string text = Trimmed(given);
	if (to.kind == InMemoryKind::Decimal) {
		return out.Parse(text);
	}
	if (to.kind == InMemoryKind::Bit && (SameWord(text, "true") || SameWord(text, "false"))) {
		out.SetMagnitude(text.size() == 4);
		return true;
	}
	std::string digits;
	for (const char c : text) {
		if (c != ' ' && (to.kind != InMemoryKind::Money || (c != '$' && c != ','))) {
			digits += c;
		}
	}
	return digits.find_first_of("0123456789") == std::string::npos || out.Parse(digits);
}

//! 6F9619FF-8B86-D011-B42D-00C04FC964FF, in braces or not; what follows it is ignored.
bool GuidOfText(const std::string &text, std::string &out) {
	static const int PLACE[] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
	size_t at = !text.empty() && text[0] == '{' ? 1 : 0;
	uint8_t bytes[16];
	for (int i = 0; i < 16; i++) {
		if ((i == 4 || i == 6 || i == 8 || i == 10) && (at >= text.size() || text[at++] != '-')) {
			return false;
		}
		int value = 0;
		for (int k = 0; k < 2; k++, at++) {
			const char c = at < text.size() ? text[at] : ' ';
			const char lower = static_cast<char>(c | 0x20);
			if (c >= '0' && c <= '9') {
				value = value * 16 + (c - '0');
			} else if (lower >= 'a' && lower <= 'f') {
				value = value * 16 + (lower - 'a' + 10);
			} else {
				return false;
			}
		}
		bytes[PLACE[i]] = static_cast<uint8_t>(value);
	}
	out.assign(reinterpret_cast<const char *>(bytes), sizeof(bytes));
	return true;
}

//! The last `width` bytes, most significant first, as an integer: how a number and a datetime go into binary.
uint64_t LastBytes(const AnyValue &v, size_t width, size_t before = 0) {
	uint64_t value = 0;
	for (size_t i = 0; i < width; i++) {
		const size_t from_end = width - i + before;
		value = value << 8 | (from_end <= v.size ? v.bytes[v.size - from_end] : 0);
	}
	return value;
}

//! A binary read as a number; a decimal's is its precision, scale, a zero, its sign and its magnitude.
bool NumberOfBytes(const InMemoryType &to, const AnyValue &v, Number &out) {
	if (to.kind != InMemoryKind::Decimal) {
		const uint64_t value = LastBytes(v, to.width);
		const uint32_t unused = 64 - 8 * to.width;
		out.SetSigned(to.width == 1 ? static_cast<int64_t>(value) : static_cast<int64_t>(value << unused) >> unused);
		out.scale = to.kind == InMemoryKind::Money ? 4 : 0;
		return true;
	}
	if (v.size < 5 || v.size > 20 || v.bytes[1] > 38) {
		return false;
	}
	out.scale = v.bytes[1];
	out.negative = v.bytes[3] == 0;
	for (size_t i = 4; i < v.size; i++) {
		out.limbs[(i - 4) / 4] |= static_cast<uint32_t>(v.bytes[i]) << (8 * ((i - 4) % 4));
	}
	return true;
}

//! A number as a binary: an integer, a money and a float most significant byte first, a decimal as above.
void BytesOfNumber(const InMemoryType &from, const AnyValue &v, std::string &out) {
	if (from.kind != InMemoryKind::Decimal) {
		for (size_t i = from.width; i > 0; i--) {
			out += static_cast<char>(from.kind == InMemoryKind::Bit ? !v.number.Zero() : v.bytes[i - 1]);
		}
		return;
	}
	out += static_cast<char>(from.precision);
	out += static_cast<char>(from.scale);
	out += '\0';
	out += static_cast<char>(v.number.negative && !v.number.Zero() ? 0 : 1);
	int limbs = 4;
	while (limbs > 1 && v.number.limbs[limbs - 1] == 0) {
		limbs--;
	}
	for (int i = 0; i < limbs; i++) {
		Put(out, v.number.limbs[i], 4);
	}
}

bool TextOf(const InMemoryType &type, const AnyValue &v, std::u16string &out) {
	switch (FamilyOf(type.kind)) {
	case Family::Number: {
		Number n = v.number;
		if (type.kind == InMemoryKind::Money && !n.Rescale(2)) {
			return false;
		}
		FromAscii(n.Digits(), out);
		return true;
	}
	case Family::Float:
		FromAscii(FloatText(v.real), out);
		return true;
	case Family::Temporal:
		FromAscii(DateText(type, v), out);
		return true;
	case Family::Guid:
		FromAscii(GuidText(v.bytes), out);
		return true;
	case Family::Text:
		out = v.text;
		return true;
	case Family::Bytes:
		break;
	}
	return false;
}

void AppendUtf8(std::string &out, uint32_t c) {
	if (c < 0x80) {
		out += static_cast<char>(c);
	} else if (c < 0x800) {
		out += static_cast<char>(0xC0 | c >> 6);
		out += static_cast<char>(0x80 | (c & 0x3F));
	} else if (c < 0x10000) {
		out += static_cast<char>(0xE0 | c >> 12);
		out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
		out += static_cast<char>(0x80 | (c & 0x3F));
	} else {
		out += static_cast<char>(0xF0 | c >> 18);
		out += static_cast<char>(0x80 | (c >> 12 & 0x3F));
		out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
		out += static_cast<char>(0x80 | (c & 0x3F));
	}
}

//! `page` the other way: a UTF-16 unit's byte, or its pair with the lead first, 0 where the page has none. Of two that
//! read alike, the first.
std::vector<uint16_t> CharactersOf(const codec::code_page::CodePageTable &page) {
	std::vector<uint16_t> out(0x10000, 0);
	char16_t read[2];
	auto add = [&](uint16_t bytes, const uint8_t *data, size_t size) {
		if (code_page::DecodeToUtf16(page, data, size, read) == 1 && read[0] >= 0x80 && out[read[0]] == 0) {
			out[read[0]] = bytes;
		}
	};
	for (uint16_t b = 0x80; b < 0x100; b++) {
		const uint8_t one = static_cast<uint8_t>(b);
		add(b, &one, 1);
	}
	for (uint16_t lead = 0x81; code_page::IsDoubleByte(page) && lead < 0x100; lead++) {
		for (uint16_t trail = 0x40; trail < 0x100; trail++) {
			const uint8_t pair[2] = {static_cast<uint8_t>(lead), static_cast<uint8_t>(trail)};
			add(static_cast<uint16_t>(lead << 8 | trail), pair, 2);
		}
	}
	return out;
}

bool WriteText(const InMemoryType &to, const std::vector<uint16_t> *in_page, const std::u16string &text,
			   std::string &out) {
	if (to.kind == InMemoryKind::UnicodeText) {
		for (const char16_t c : text) {
			Put(out, c, 2);
		}
		return true;
	}
	if (to.code_page == code_page::CODE_PAGE_UTF8) {
		for (size_t i = 0; i < text.size(); i++) {
			uint32_t c = text[i];
			if (c >= 0xD800 && c < 0xDC00 && i + 1 < text.size() && text[i + 1] >= 0xDC00 && text[i + 1] < 0xE000) {
				c = 0x10000 + ((c - 0xD800) << 10) + (text[++i] - 0xDC00U);
			}
			AppendUtf8(out, c);
		}
		return true;
	}
	if (!in_page) {
		return false;
	}
	for (const char16_t c : text) {
		const uint16_t bytes = c < 0x80 ? static_cast<uint16_t>(c) : (*in_page)[c];
		if (c >= 0x80 && bytes == 0) {
			out += '?';	 // as the server writes one the page has not
			continue;
		}
		if (bytes > 0xFF) {
			out += static_cast<char>(bytes >> 8);
		}
		out += static_cast<char>(bytes);
	}
	return true;
}

//! Of the type's length: cut to it, char and nchar filled with spaces and binary with zeros. A money's text and a
//! number's bytes stand at the end (`right`), and are cut at their beginning, but for a decimal's.
void Fit(const InMemoryType &to, bool right, bool decimal, std::string &out) {
	if (to.longest != 0 && out.size() > to.longest) {
		out.erase(right && !decimal ? 0 : to.longest, out.size() - to.longest);
	}
	if (out.size() >= to.padded) {
		return;
	}
	std::string fill;
	while (fill.size() < to.padded - out.size()) {
		if (to.kind == InMemoryKind::UnicodeText) {
			Put(fill, ' ', 2);
		} else {
			fill += to.kind == InMemoryKind::Text ? ' ' : '\0';
		}
	}
	out.insert(right ? 0 : out.size(), fill);
}

//===----------------------------------------------------------------------===//
// Any value into a record form
//===----------------------------------------------------------------------===//

bool WriteNumber(const InMemoryType &to, Number n, bool truncate, std::string &out) {
	if (to.kind == InMemoryKind::Bit) {
		out += static_cast<char>(n.Zero() ? 0 : 1);
		return true;
	}
	if (!n.Rescale(to.kind == InMemoryKind::Decimal ? to.scale : to.kind == InMemoryKind::Money ? 4 : 0, truncate)) {
		return false;
	}
	if (to.kind == InMemoryKind::Decimal) {
		const size_t bytes = to.width - 1;
		if (n.limbs[4] != 0 || (bytes <= 12 && n.limbs[3] != 0) || (bytes <= 8 && n.limbs[2] != 0) ||
			(bytes <= 4 && n.limbs[1] != 0)) {
			return false;
		}
		out += static_cast<char>(n.negative && !n.Zero() ? 0 : 1);
		for (size_t i = 0; i < bytes / 4; i++) {
			Put(out, n.limbs[i], 4);
		}
		return true;
	}
	const uint64_t most = (static_cast<uint64_t>(1) << (8 * to.width - 1)) - 1 + (n.negative ? 1 : 0);
	if (n.High() != 0 || n.limbs[4] != 0 || n.Low() > (to.width == 1 ? 0xFF : most)) {
		return false;
	}
	Put(out, n.negative ? 0 - n.Low() : n.Low(), to.width);
	return true;
}

bool WriteFloat(const InMemoryType &to, double value, std::string &out) {
	if (to.width == 4) {
		const float single = static_cast<float>(value);
		uint32_t bits;
		std::memcpy(&bits, &single, sizeof(bits));
		Put(out, bits, 4);
	} else {
		uint64_t bits;
		std::memcpy(&bits, &value, sizeof(bits));
		Put(out, bits, 8);
	}
	return true;
}

bool WriteTemporal(const InMemoryType &to, int64_t days, int64_t units, std::string &out) {
	// Rounded to the type's step, half up; past midnight it takes the day with it, but where there is no next day (a
	// time's, the last one there is) it stays the day's last.
	auto round = [&](int64_t step) {
		units = (units + step / 2) / step * step;
		if (units < UNITS_A_DAY) {
			return;
		}
		if (to.kind == InMemoryKind::Time || days + DAYS_TO_1900 >= LAST_DAY) {
			units = UNITS_A_DAY - step;
		} else {
			units = 0;
			days++;
		}
	};
	if (to.kind != InMemoryKind::Time && !InCalendar(days)) {
		return false;
	}
	switch (to.kind) {
	case InMemoryKind::Date:
		Put(out, static_cast<uint64_t>(days + DAYS_TO_1900), 3);
		return true;
	case InMemoryKind::Time:
	case InMemoryKind::Datetime2:
		round(Power(7 - to.scale));
		Put(out, static_cast<uint64_t>(units / Power(7 - to.scale)), TimeBytes(to.scale));
		if (to.kind == InMemoryKind::Datetime2) {
			Put(out, static_cast<uint64_t>(days + DAYS_TO_1900), 3);
		}
		return true;
	case InMemoryKind::SmallDatetime:
		round(UNITS_A_MINUTE);
		if (days < 0 || days > 0xFFFF) {
			return false;
		}
		Put(out, static_cast<uint64_t>(units / UNITS_A_MINUTE), 2);
		Put(out, static_cast<uint64_t>(days), 2);
		return true;
	default: {
		int64_t ticks = (units * 3 + 50000) / 100000;
		if (ticks == DATETIME_TICKS_A_DAY) {
			ticks = 0;
			days++;
			if (!InCalendar(days)) {
				return false;
			}
		}
		Put(out, static_cast<uint64_t>(ticks), 4);
		Put(out, static_cast<uint64_t>(days), 4);
		return true;
	}
	}
}

//! Days since 1900-01-01 of a date; false where there is none. A year of two digits is of 1950 to 2049.
bool DaysOfDate(uint64_t year, size_t year_digits, uint64_t month, uint64_t day, int64_t &out) {
	if (year_digits < 4) {
		year += year < 50 ? 2000 : 1900;
	}
	if (year < 1 || year > 9999 || month < 1 || month > 12 || day < 1 || day > 31) {
		return false;
	}
	// Counted from March, so that a leap day ends its year.
	const int64_t y = static_cast<int64_t>(year) - (month <= 2);
	const int64_t of_year = (153 * ((static_cast<int64_t>(month) + 9) % 12) + 2) / 5 + static_cast<int64_t>(day) - 1;
	out = y * 365 + y / 4 - y / 100 + y / 400 + of_year - 693901;
	int back_year, back_month, back_day;
	CivilOf(out, back_year, back_month, back_day);
	return static_cast<uint64_t>(back_day) == day;	// not a February 30
}

//! 1 to 12 for an English month's name or its first three letters, else 0.
uint32_t MonthOfWord(const std::string &word) {
	static const char *const MONTHS[] = {"january", "february", "march",	 "april",	"may",		"june",
										 "july",	"august",	"september", "october", "november", "december"};
	for (uint32_t i = 0; i < 12; i++) {
		if (word == MONTHS[i] || word == std::string(MONTHS[i], 3)) {
			return i + 1;
		}
	}
	return 0;
}

//! A date and a time of a text, as T-SQL reads one under us_english (month, day, year). The server took the text once,
//! at the ALTER, so what it refuses need not be refused here: only the values of the texts it takes matter (measured
//! against 2022's CAST over 1119 texts and 8 types; where datetime's parser and datetime2's both take one, they agree).
bool TemporalOfText(const std::string &text, bool sevenths, int64_t &days, int64_t &units) {
	struct Token {
		char kind;	// '0' a number, 'a' a word, else the character
		uint64_t value;
		size_t digits;
		std::string word;
	};
	std::vector<Token> tokens;
	for (size_t i = 0; i < text.size();) {
		const char c = text[i];
		Token t{c, 0, 0, std::string()};
		if (c >= '0' && c <= '9') {
			t.kind = '0';
			for (; i < text.size() && text[i] >= '0' && text[i] <= '9'; i++, t.digits++) {
				t.value = t.value * 10 + static_cast<uint64_t>(text[i] - '0');
			}
			if (t.digits > 9) {
				return false;
			}
		} else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
			t.kind = 'a';
			for (; i < text.size() && ((text[i] | 0x20) >= 'a' && (text[i] | 0x20) <= 'z'); i++) {
				t.word += static_cast<char>(text[i] | 0x20);
			}
		} else {
			i++;
			if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
				continue;
			}
		}
		tokens.push_back(std::move(t));
	}
	auto kind = [&](size_t i) { return i < tokens.size() ? tokens[i].kind : '\0'; };
	auto half = [&](size_t i) { return kind(i) == 'a' && (tokens[i].word == "am" || tokens[i].word == "pm"); };
	std::vector<const Token *> numbers;
	uint32_t month = 0;
	bool timed = false;
	days = 0;
	units = 0;
	for (size_t i = 0; i < tokens.size(); i++) {
		const Token &t = tokens[i];
		if ((t.kind == '+' || t.kind == '-') && (timed || numbers.size() == 3 || numbers.size() == 1) &&
			kind(i + 1) == '0' && kind(i + 2) == ':' && kind(i + 3) == '0') {
			i += 3;	 // an offset, which the value goes without
			continue;
		}
		if (t.kind == 'a') {
			const uint32_t named = MonthOfWord(t.word);
			if (named ? month != 0 : t.word != "t" && t.word != "z") {
				return false;
			}
			month = named ? named : month;
			continue;
		}
		if (t.kind != '0') {
			if (t.kind != '-' && t.kind != '/' && t.kind != '.' && t.kind != ',') {
				return false;
			}
			continue;
		}
		if (kind(i + 1) != ':' && !half(i + 1)) {
			numbers.push_back(&t);
			continue;
		}
		// hour [: minute [: second [. fraction | : milliseconds]]] [AM | PM]
		uint64_t part[3] = {t.value, 0, 0};
		int64_t fraction = 0;
		for (size_t p = 1; p < 3 && kind(i + 1) == ':' && kind(i + 2) == '0'; p++) {
			i += 2;
			part[p] = tokens[i].value;
			if (p == 2 && (kind(i + 1) == '.' || kind(i + 1) == ':') && kind(i + 2) == '0') {
				const Token &f = tokens[i + 2];
				if (kind(i + 1) == ':') {
					if (f.value > 999) {
						return false;
					}
					fraction = static_cast<int64_t>(f.value) * 10000;
				} else if (f.digits <= 7) {
					fraction = static_cast<int64_t>(f.value) * Power(static_cast<uint32_t>(7 - f.digits));
				} else {
					// The digits past the seventh round it only where it keeps seven.
					const int64_t past = Power(static_cast<uint32_t>(f.digits - 7));
					fraction = (static_cast<int64_t>(f.value) + (sevenths ? past / 2 : 0)) / past;
				}
				i += 2;
			}
		}
		if (half(i + 1)) {
			i++;
			if (tokens[i].word == "pm") {
				part[0] += part[0] < 12 ? 12 : 0;
			} else if (part[0] == 12) {
				part[0] = 0;
			}
		}
		if (timed || part[0] > 23 || part[1] > 59 || part[2] > 59) {
			return false;
		}
		timed = true;
		units = static_cast<int64_t>(part[0] * 3600 + part[1] * 60 + part[2]) * 10000000 + fraction;
	}
	const size_t n = numbers.size();
	if (month) {
		if (n == 1 && numbers[0]->digits == 4) {
			return DaysOfDate(numbers[0]->value, 4, month, 1, days);
		}
		if (n != 2) {
			return false;
		}
		const size_t year = numbers[0]->digits == 4 ? 0 : 1;
		return DaysOfDate(numbers[year]->value, numbers[year]->digits, month, numbers[1 - year]->value, days);
	}
	if (n == 0) {
		return true;  // a time alone, or nothing: 1900-01-01
	}
	if (n == 1) {
		const uint64_t v = numbers[0]->value;
		const size_t digits = numbers[0]->digits;
		return digits == 4
				   ? DaysOfDate(v, 4, 1, 1, days)
				   : (digits == 6 || digits == 8) && DaysOfDate(v / 10000, digits - 4, v / 100 % 100, v % 100, days);
	}
	if (n != 3) {
		return false;
	}
	// The year is where its four digits are, else last; the month is before the day.
	const size_t year = numbers[0]->digits == 4 ? 0 : numbers[1]->digits == 4 ? 1 : 2;
	return DaysOfDate(numbers[year]->value, numbers[year]->digits, numbers[year == 0 ? 1 : 0]->value,
					  numbers[year == 2 ? 1 : 2]->value, days);
}

//! A date or a time out of a text; a datetime or a smalldatetime out of a number (days since 1900) or a binary (its own
//! days, then its time), any of them out of another.
bool ToTemporal(Family source, const InMemoryType &to, const AnyValue &v, std::string &out) {
	int64_t days = v.days;
	int64_t units = v.units;
	if (source == Family::Bytes) {
		const bool small = to.kind == InMemoryKind::SmallDatetime;
		const uint64_t time = LastBytes(v, small ? 2 : 4);
		const uint64_t day = LastBytes(v, small ? 2 : 4, small ? 2 : 4);
		if (time >= static_cast<uint64_t>(small ? MINUTES_A_DAY : DATETIME_TICKS_A_DAY)) {
			return false;
		}
		Put(out, time, small ? 2 : 4);
		Put(out, day, small ? 2 : 4);
		return true;
	} else if (source == Family::Text) {
		const bool sevenths = (to.kind == InMemoryKind::Time || to.kind == InMemoryKind::Datetime2) && to.scale == 7;
		if (!TemporalOfText(Ascii(v.text), sevenths, days, units)) {
			return false;
		}
		if (to.kind == InMemoryKind::SmallDatetime) {
			units = ((units * 3 + 50000) / 100000 * 100000 + 1) / 3;  // on datetime's ticks first
		}
	} else if (source != Family::Temporal) {
		const double value = source == Family::Float ? v.real : std::strtod(v.number.Digits().c_str(), nullptr);
		const double whole = std::floor(value);
		if (!(whole > -1e6 && whole < 1e7)) {
			return false;
		}
		days = static_cast<int64_t>(whole);
		// On datetime's ticks, a smalldatetime too.
		const int64_t ticks = static_cast<int64_t>(std::floor((value - whole) * DATETIME_TICKS_A_DAY + 0.5));
		units = (ticks * 100000 + 1) / 3;
	}
	return WriteTemporal(to, days, units, out);
}

bool WriteValue(const InMemoryType &from, const InMemoryType &to, const std::vector<uint16_t> *in_page,
				const AnyValue &v, std::string &out) {
	const Family source = FamilyOf(from.kind);
	switch (FamilyOf(to.kind)) {
	case Family::Number: {
		if (source == Family::Text || source == Family::Bytes) {
			Number n;
			return (source == Family::Text ? NumberOfText(to, Ascii(v.text), n) : NumberOfBytes(to, v, n)) &&
				   WriteNumber(to, n, false, out);
		}
		if (source == Family::Float && to.kind == InMemoryKind::Bit) {
			out += static_cast<char>(v.real != 0);
			return true;
		}
		if (source == Family::Float) {
			// A whole number takes the integer part; the others, the value rounded at their scale.
			const bool whole = to.kind == InMemoryKind::Int;
			char text[400];
			std::snprintf(text, sizeof(text), "%.*f",
						  whole								 ? 0
						  : to.kind == InMemoryKind::Decimal ? static_cast<int>(to.scale)
															 : 4,
						  whole ? std::trunc(v.real) : v.real);
			Number n;
			return n.Parse(text) && WriteNumber(to, n, false, out);
		}
		// A decimal gives its integer part, a money the nearest.
		return WriteNumber(to, v.number, from.kind == InMemoryKind::Decimal && to.kind == InMemoryKind::Int, out);
	}
	case Family::Float: {
		if (source == Family::Float) {
			return WriteFloat(to, v.real, out);
		}
		const std::string text = source == Family::Text ? Trimmed(Ascii(v.text)) : v.number.Digits();
		if (text.empty()) {
			return WriteFloat(to, 0, out);
		}
		char *end = nullptr;
		const double value = std::strtod(text.c_str(), &end);
		return end != text.c_str() && WriteFloat(to, value, out);
	}
	case Family::Temporal:
		return ToTemporal(source, to, v, out);
	case Family::Guid:
		if (source == Family::Text) {
			return GuidOfText(Ascii(v.text), out);
		}
		out.assign(reinterpret_cast<const char *>(v.bytes), v.size);
		out.resize(16);
		return true;
	case Family::Text: {
		if (source == Family::Bytes) {
			// As they are: a code page's bytes, or UTF-16.
			out.assign(reinterpret_cast<const char *>(v.bytes), v.size);
			out.resize(to.kind == InMemoryKind::UnicodeText ? (v.size + 1) / 2 * 2 : v.size);
			Fit(to, false, false, out);
			return true;
		}
		std::u16string text;
		if (!TextOf(from, v, text) || !WriteText(to, in_page, text, out)) {
			return false;
		}
		if (from.kind == InMemoryKind::Int && to.longest != 0 && out.size() > to.longest) {
			out = "*";
		}
		Fit(to, from.kind == InMemoryKind::Money, false, out);
		return true;
	}
	case Family::Bytes: {
		const bool number = source == Family::Number || source == Family::Float;
		if (number) {
			BytesOfNumber(from, v, out);
		} else {
			out.assign(reinterpret_cast<const char *>(v.bytes), v.size);
		}
		Fit(to, number, from.kind == InMemoryKind::Decimal, out);
		return true;
	}
	}
	return false;
}

//! The pairs T-SQL converts without a CAST, which is what an ALTER COLUMN takes (measured over 676 pairs of types).
bool KnownPair(Family from, InMemoryKind to) {
	const bool number = from == Family::Number || from == Family::Float;
	switch (FamilyOf(to)) {
	case Family::Number:
		return number || from == Family::Text || from == Family::Bytes;
	case Family::Float:
		return number || from == Family::Text;
	case Family::Temporal:
		// An ALTER of a text to a date or a time leaves the rows as they are on SQL Server 2017 and 2019; 2022 and 2025
		// rewrite them, whatever the session's language (measured).
		return from == Family::Temporal || from == Family::Text ||
			   ((number || from == Family::Bytes) &&
				(to == InMemoryKind::Datetime || to == InMemoryKind::SmallDatetime));
	case Family::Guid:
		return from == Family::Guid || from == Family::Bytes || from == Family::Text;
	case Family::Text:
		return true;
	case Family::Bytes:
		return number || from == Family::Bytes || from == Family::Guid;
	}
	return false;
}

}  // namespace

InMemoryConversion::InMemoryConversion(const InMemoryType &from, const InMemoryType &to) : from_(from), to_(to) {
	const bool same = from.kind == to.kind;
	if (same && !to.Fixed()) {
		// A char(5) read as a char(9) is padded, a varchar(9) as a varchar(5) cut: the server checked it loses spaces.
		const bool fits = to.longest == 0 || (from.longest != 0 && from.longest <= to.longest);
		const bool as_is = from.code_page == to.code_page && fits && (to.padded == 0 || to.padded == from.padded);
		how_ = as_is ? How::AsIs : How::General;
	} else if (same && from.width == to.width &&
			   (from.kind == InMemoryKind::Int || from.kind == InMemoryKind::Money ||
				from.kind == InMemoryKind::Float || from.kind == InMemoryKind::Guid)) {
		how_ = How::AsIs;
	} else {
		how_ = KnownPair(FamilyOf(from.kind), to.kind) ? How::General : How::Unknown;
	}
	const auto *page =
		to.kind == InMemoryKind::Text && how_ == How::General && to.code_page != code_page::CODE_PAGE_UTF8
			? code_page::FindCodePage(to.code_page)
			: nullptr;
	if (page) {
		in_page_ = std::make_shared<const std::vector<uint16_t>>(CharactersOf(*page));
	}
}

bool InMemoryConversion::Convert(const uint8_t *value, size_t size, std::string &scratch, const uint8_t *&out_data,
								 uint32_t &out_size) const {
	if (how_ == How::Unknown || (from_.Fixed() && size != from_.width)) {
		return false;
	}
	if (how_ == How::AsIs) {
		out_data = value;
		out_size = static_cast<uint32_t>(size);
		return true;
	}
	scratch.clear();
	AnyValue any;
	if (!ReadValue(from_, value, size, any) || !WriteValue(from_, to_, in_page_.get(), any, scratch)) {
		return false;
	}
	out_data = reinterpret_cast<const uint8_t *>(scratch.data());
	out_size = static_cast<uint32_t>(scratch.size());
	return true;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
