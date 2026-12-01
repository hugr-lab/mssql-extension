#include "codec/xml/binxml.hpp"

#include <algorithm>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace duckdb {
namespace mssql {
namespace codec {
namespace xml {

namespace {

// [MS-BINXML] 2: the tokens this reader takes. Atomic values the fixtures showed (SQL Server 2022 writes these:
// an untyped value's text, typed xml's decimal / double / float / boolean / base64 / hex / dates with an offset);
// the rest of the grammar's are refused by name.
constexpr uint8_t SQL_REAL = 0x03;
constexpr uint8_t SQL_FLOAT = 0x04;
constexpr uint8_t SQL_NCHAR = 0x0E;
constexpr uint8_t SQL_NVARCHAR = 0x11;
constexpr uint8_t SQL_NTEXT = 0x18;
constexpr uint8_t XSD_TIMEOFFSET = 0x7A;
constexpr uint8_t XSD_DATETIMEOFFSET = 0x7B;
constexpr uint8_t XSD_DATEOFFSET = 0x7C;
constexpr uint8_t XSD_TIME2 = 0x7D;
constexpr uint8_t XSD_DATETIME2 = 0x7E;
constexpr uint8_t XSD_DATE2 = 0x7F;
constexpr uint8_t XSD_BINHEX = 0x84;
constexpr uint8_t XSD_BASE64 = 0x85;
constexpr uint8_t XSD_BOOLEAN = 0x86;
constexpr uint8_t XSD_DECIMAL = 0x87;
constexpr uint8_t FLUSH_DEFINED_NAME_TOKENS = 0xE9;
constexpr uint8_t EXTN_TOKEN = 0xEA;
constexpr uint8_t ENDNEST_TOKEN = 0xEB;
constexpr uint8_t NEST_TOKEN = 0xEC;
constexpr uint8_t QNAMEDEF_TOKEN = 0xEF;
constexpr uint8_t NAMEDEF_TOKEN = 0xF0;
constexpr uint8_t CDATAEND_TOKEN = 0xF1;
constexpr uint8_t CDATA_TOKEN = 0xF2;
constexpr uint8_t COMMENT_TOKEN = 0xF3;
constexpr uint8_t PI_TOKEN = 0xF4;
constexpr uint8_t ENDATTRIBUTES_TOKEN = 0xF5;
constexpr uint8_t ATTRIBUTE_TOKEN = 0xF6;
constexpr uint8_t ENDELEMENT_TOKEN = 0xF7;
constexpr uint8_t ELEMENT_TOKEN = 0xF8;
constexpr uint8_t XMLDECL_TOKEN = 0xFE;
constexpr uint8_t ENCODING_TOKEN = 0xFD;

//! A run of UTF-16LE code units in the input: a name's or a text's.
struct Span {
	const uint8_t *data = nullptr;
	size_t units = 0;
};

struct QName {
	uint32_t ns = 0;
	uint32_t prefix = 0;
	uint32_t local = 0;
};

class Malformed {
public:
	explicit Malformed(std::string why_p) : why(std::move(why_p)) {}
	std::string why;
};

class Reader {
public:
	Reader(const uint8_t *data, size_t size) : p_(data), end_(data + size), begin_(data) {}
	bool AtEnd() const {
		return p_ >= end_;
	}
	size_t Offset() const {
		return static_cast<size_t>(p_ - begin_);
	}
	int Peek() const {
		return p_ < end_ ? *p_ : -1;
	}
	uint8_t Byte() {
		if (p_ >= end_) {
			throw Malformed("the stream ends inside a token");
		}
		return *p_++;
	}
	const uint8_t *Take(size_t n) {
		if (static_cast<size_t>(end_ - p_) < n) {
			throw Malformed("a length of " + std::to_string(n) + " bytes runs past the value");
		}
		const uint8_t *at = p_;
		p_ += n;
		return at;
	}
	//! mb32 / mb64 ([MS-BINXML] 2.3.2): 7 bits a byte, the low byte first. The server reads mb64 as mb32 (<10>),
	//! so both are taken to 31 bits.
	uint32_t Mb() {
		uint64_t v = 0;
		for (int shift = 0;; shift += 7) {
			if (shift > 28) {
				throw Malformed("a multi-byte integer longer than five bytes");
			}
			const uint8_t c = Byte();
			v |= static_cast<uint64_t>(c & 0x7F) << shift;
			if (c < 0x80) {
				break;
			}
		}
		if (v > 0x7FFFFFFF) {
			throw Malformed("a multi-byte integer past 2^31 - 1");
		}
		return static_cast<uint32_t>(v);
	}
	//! textdata: a length in UTF-16 code units, then the units.
	Span Text() {
		Span s;
		s.units = Mb();
		s.data = Take(s.units * 2);
		return s;
	}
	uint64_t Le(size_t n) {
		const uint8_t *b = Take(n);
		uint64_t v = 0;
		for (size_t i = 0; i < n; i++) {
			v |= static_cast<uint64_t>(b[i]) << (8 * i);
		}
		return v;
	}

private:
	const uint8_t *p_;
	const uint8_t *end_;
	const uint8_t *begin_;
};

class Writer {
public:
	explicit Writer(std::vector<uint8_t> &out) : out_(out) {}
	void Unit(uint16_t u) {
		if (out_.size() + 2 > XML_MAX_TEXT_BYTES) {
			throw Malformed("the text runs past 2^31 - 1 bytes");
		}
		out_.push_back(static_cast<uint8_t>(u & 0xFF));
		out_.push_back(static_cast<uint8_t>(u >> 8));
	}
	void Ascii(const char *s) {
		while (*s) {
			Unit(static_cast<uint8_t>(*s++));
		}
	}
	void Ascii(const std::string &s) {
		Ascii(s.c_str());
	}
	void Raw(const Span &s) {
		if (out_.size() + s.units * 2 > XML_MAX_TEXT_BYTES) {
			throw Malformed("the text runs past 2^31 - 1 bytes");
		}
		out_.insert(out_.end(), s.data, s.data + s.units * 2);
	}

private:
	std::vector<uint8_t> &out_;
};

uint16_t UnitAt(const Span &s, size_t i) {
	return static_cast<uint16_t>(s.data[2 * i] | (s.data[2 * i + 1] << 8));
}

//! A value's text as the server escapes it: in text & < > and CR; in an attribute also " TAB LF.
void Escaped(Writer &w, const Span &s, bool attribute) {
	for (size_t i = 0; i < s.units; i++) {
		const uint16_t u = UnitAt(s, i);
		switch (u) {
		case '&':
			w.Ascii("&amp;");
			break;
		case '<':
			w.Ascii("&lt;");
			break;
		case '>':
			w.Ascii("&gt;");
			break;
		case '\r':
			w.Ascii("&#x0D;");
			break;
		case '"':
			attribute ? w.Ascii("&quot;") : w.Unit(u);
			break;
		case '\t':
			attribute ? w.Ascii("&#x09;") : w.Unit(u);
			break;
		case '\n':
			attribute ? w.Ascii("&#x0A;") : w.Unit(u);
			break;
		default:
			w.Unit(u);
		}
	}
}

bool IsXmlSpace(uint16_t u) {
	return u == ' ' || u == '\t' || u == '\n' || u == '\r';
}

//! A text node's value. One that is all whitespace has its last character written as a reference (&#x20;): the
//! server's text keeps the node a parse would otherwise drop.
void TextNode(Writer &w, const Span &s) {
	bool blank = s.units > 0;
	for (size_t i = 0; i < s.units && blank; i++) {
		blank = IsXmlSpace(UnitAt(s, i));
	}
	if (!blank) {
		Escaped(w, s, false);
		return;
	}
	Span head = s;
	head.units--;
	Escaped(w, head, false);
	switch (UnitAt(s, s.units - 1)) {
	case ' ':
		w.Ascii("&#x20;");
		break;
	case '\t':
		w.Ascii("&#x09;");
		break;
	case '\n':
		w.Ascii("&#x0A;");
		break;
	default:
		w.Ascii("&#x0D;");
	}
}

//! An ASCII rendering held as a span of its own units (an atomic value that is not text).
struct Rendered {
	std::vector<uint8_t> units;
	Span AsSpan() const {
		Span s;
		s.data = units.data();
		s.units = units.size() / 2;
		return s;
	}
	void Ascii(const std::string &a) {
		for (char c : a) {
			units.push_back(static_cast<uint8_t>(c));
			units.push_back(0);
		}
	}
};

//! A decimal ([MS-BINXML] 2.3.5) in the canonical form the server writes: no trailing fractional zeros, no point
//! left alone, no sign on zero.
std::string DecimalText(Reader &r) {
	const uint32_t length = r.Mb();
	if (length != 7 && length != 11 && length != 15 && length != 19) {
		throw Malformed("a decimal of length " + std::to_string(length));
	}
	const uint8_t *d = r.Take(length);
	const uint8_t precision = d[0];
	const uint8_t scale = d[1];
	const uint8_t sign = d[2];
	if (precision > 38 || scale > precision || sign > 1) {
		throw Malformed("a decimal with precision " + std::to_string(precision) + ", scale " + std::to_string(scale) +
						", sign " + std::to_string(sign));
	}
	// Up to 128 bits, little-endian, to decimal digits by repeated division.
	uint32_t words[4] = {0, 0, 0, 0};
	for (uint32_t i = 0; i + 3 < length; i++) {
		words[i / 4] |= static_cast<uint32_t>(d[3 + i]) << (8 * (i % 4));
	}
	std::string digits;
	bool any = true;
	while (any) {
		uint64_t rem = 0;
		any = false;
		for (int i = 3; i >= 0; i--) {
			const uint64_t cur = (rem << 32) | words[i];
			words[i] = static_cast<uint32_t>(cur / 10);
			rem = cur % 10;
			any = any || words[i] != 0;
		}
		digits.insert(digits.begin(), static_cast<char>('0' + rem));
	}
	if (digits.size() < static_cast<size_t>(scale) + 1) {
		digits.insert(0, static_cast<size_t>(scale) + 1 - digits.size(), '0');
	}
	std::string text = digits;
	if (scale > 0) {
		text.insert(text.size() - scale, ".");
		while (text.back() == '0') {
			text.pop_back();
		}
		if (text.back() == '.') {
			text.pop_back();
		}
	}
	if (sign == 0 && text != "0") {
		text.insert(0, "-");
	}
	return text;
}

//! `buf` as C writes numbers whatever the process's locale: its decimal separator (LC_NUMERIC: ',' under de_DE) made a
//! '.' (review of #693). %e / %f write no grouping separator.
std::string CNumber(const char *buf) {
	std::string t = buf;
	const char *point = localeconv()->decimal_point;
	const size_t width = point ? strlen(point) : 0;
	if (width > 0 && !(width == 1 && point[0] == '.')) {
		const size_t at = t.find(point);
		if (at != std::string::npos) {
			t.replace(at, width, ".");
		}
	}
	return t;
}

//! A double / float as the server writes it (XQuery's cast to string): between 1e-6 and 1e6 as a decimal of the
//! type's digits (15 / 7), trailing zeros dropped; else a mantissa with at least one fractional digit and E (0.0E0).
//! The range is decided on the value rounded to the type's digits (measured: a float 1e-6, 9.99999997e-7 held, is
//! 0.000001): the exponent %e writes, its mantissa normalised. Independent of the process's locale (review of #693).
std::string FloatText(double x, int digits) {
	// Measured on 2022 (review of #693): typed xml takes INF and -INF for xs:double and xs:float and writes them so;
	// NaN it refuses (6926), so a stored one is not the server's. Both before %e, which writes inf / nan unlike these.
	if (std::isinf(x)) {
		return x > 0 ? "INF" : "-INF";
	}
	if (std::isnan(x)) {
		throw Malformed("a NaN, which the server's xs:double does not take");
	}
	if (x == 0) {
		return std::signbit(x) ? "-0.0E0" : "0.0E0";
	}
	char buf[64];
	snprintf(buf, sizeof(buf), "%.*e", digits - 1, x);
	const std::string scientific = CNumber(buf);
	const size_t e = scientific.find('e');
	const int exponent = atoi(scientific.c_str() + e + 1);
	if (exponent >= -6 && exponent <= 5) {
		// The type's significant digits, in fixed form (measured: 1.23456789012345E-5 is 0.0000123456789012345).
		snprintf(buf, sizeof(buf), "%.*f", std::max(0, digits - 1 - exponent), x);
		std::string t = CNumber(buf);
		if (t.find('.') != std::string::npos) {
			while (t.back() == '0') {
				t.pop_back();
			}
			if (t.back() == '.') {
				t.pop_back();
			}
		}
		return t;
	}
	std::string mantissa = scientific.substr(0, e);
	if (mantissa.find('.') != std::string::npos) {
		while (mantissa.back() == '0') {
			mantissa.pop_back();
		}
		if (mantissa.back() == '.') {
			mantissa += '0';
		}
	} else {
		mantissa += ".0";
	}
	return mantissa + "E" + std::to_string(exponent);
}

//! Days since 0001-01-01 to a proleptic Gregorian date.
void CivilFromDays(int64_t days, int &year, int &month, int &day) {
	// From 0001-01-01 (day 0) to the algorithm's epoch 0000-03-01.
	int64_t z = days + 306;
	const int64_t era = z / 146097;
	const int64_t doe = z - era * 146097;
	const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64_t y = yoe + era * 400;
	const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const int64_t mp = (5 * doy + 2) / 153;
	day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
	month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
	year = static_cast<int>(y + (month <= 2 ? 1 : 0));
}

//! [MS-BINXML] 2.4: a version 2 date / time / offset, in the canonical form the server writes: the local time (the
//! stored one is UTC, the offset added back), the fraction's trailing zeros dropped, the offset Z or +hh:mm.
std::string Version2Date(Reader &r, uint8_t token) {
	uint8_t precision = 0;
	uint64_t ticks = 0;
	if (token != XSD_DATE2) {
		precision = r.Byte();
		if (precision > 7) {
			throw Malformed("a time of precision " + std::to_string(precision));
		}
		ticks = r.Le(precision <= 2 ? 3 : precision <= 4 ? 4 : 5);
	}
	const int64_t days = static_cast<int64_t>(r.Le(3));
	if (days > 3652058) {
		throw Malformed("a date past 9999-12-31 (day " + std::to_string(days) + ")");
	}
	int offset = 0;
	const bool zoned = token == XSD_TIMEOFFSET || token == XSD_DATETIMEOFFSET || token == XSD_DATEOFFSET;
	if (zoned) {
		offset = static_cast<int16_t>(r.Le(2));
		if (offset < -14 * 60 || offset > 14 * 60) {
			throw Malformed("a time zone offset of " + std::to_string(offset) + " minutes");
		}
	}
	static const uint64_t POW10[] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000};
	const uint64_t hundred_ns = ticks * POW10[7 - precision];
	if (hundred_ns >= 864000000000ULL) {
		throw Malformed("a time of day past 24:00:00");
	}
	// The stored time is UTC: local = UTC + offset, carried into the date. A date with an offset keeps its time too,
	// though [MS-BINXML] 2.4.3 says to ignore it: it is the UTC instant of the local midnight (measured:
	// 2024-01-02+01:00 is stored as 2024-01-01 23:00 UTC).
	int64_t total = static_cast<int64_t>(days) * 864000000000LL + static_cast<int64_t>(hundred_ns) +
					static_cast<int64_t>(offset) * 600000000LL;
	if (total < 0) {
		throw Malformed("a date before 0001-01-01");
	}
	const int64_t day_count = total / 864000000000LL;
	int64_t in_day = total % 864000000000LL;
	int year, month, day;
	CivilFromDays(day_count, year, month, day);
	const int hour = static_cast<int>(in_day / 36000000000LL);
	in_day %= 36000000000LL;
	const int minute = static_cast<int>(in_day / 600000000LL);
	in_day %= 600000000LL;
	const int second = static_cast<int>(in_day / 10000000LL);
	const int fraction = static_cast<int>(in_day % 10000000LL);
	char buf[96];
	std::string date_text;
	std::string time_text;
	snprintf(buf, sizeof(buf), "%04d-%02d-%02d", year, month, day);
	date_text = buf;
	snprintf(buf, sizeof(buf), "%02d:%02d:%02d", hour, minute, second);
	time_text = buf;
	if (fraction != 0) {
		snprintf(buf, sizeof(buf), ".%07d", fraction);
		std::string f = buf;
		while (f.back() == '0') {
			f.pop_back();
		}
		time_text += f;
	}
	std::string zone;
	if (zoned) {
		if (offset == 0) {
			zone = "Z";
		} else {
			snprintf(buf, sizeof(buf), "%c%02d:%02d", offset > 0 ? '+' : '-', std::abs(offset) / 60,
					 std::abs(offset) % 60);
			zone = buf;
		}
	}
	switch (token) {
	case XSD_DATETIMEOFFSET:
	case XSD_DATETIME2:
		return date_text + "T" + time_text + zone;
	case XSD_DATEOFFSET:
	case XSD_DATE2:
		return date_text + zone;
	default:
		return time_text + zone;
	}
}

const char BASE64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string Base64Text(const uint8_t *d, size_t n) {
	std::string out;
	out.reserve((n + 2) / 3 * 4);
	for (size_t i = 0; i < n; i += 3) {
		const uint32_t b0 = d[i];
		const uint32_t b1 = i + 1 < n ? d[i + 1] : 0;
		const uint32_t b2 = i + 2 < n ? d[i + 2] : 0;
		const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
		out += BASE64[(v >> 18) & 63];
		out += BASE64[(v >> 12) & 63];
		out += i + 1 < n ? BASE64[(v >> 6) & 63] : '=';
		out += i + 2 < n ? BASE64[v & 63] : '=';
	}
	return out;
}

std::string HexText(const uint8_t *d, size_t n) {
	static const char HEX[] = "0123456789ABCDEF";
	std::string out;
	out.reserve(n * 2);
	for (size_t i = 0; i < n; i++) {
		out += HEX[d[i] >> 4];
		out += HEX[d[i] & 15];
	}
	return out;
}

bool IsTextToken(uint8_t t) {
	return t == SQL_NVARCHAR || t == SQL_NCHAR || t == SQL_NTEXT;
}

bool IsAtomicToken(uint8_t t) {
	return t < 0xE9;
}

//! One atomic value read: its text in `text` (a span into the value for a string, else `rendered`'s).
Span AtomicValue(Reader &r, uint8_t token, Rendered &rendered) {
	rendered.units.clear();
	switch (token) {
	case SQL_NVARCHAR:
	case SQL_NTEXT:
	case SQL_NCHAR:
		return r.Text();
	case XSD_DECIMAL:
		rendered.Ascii(DecimalText(r));
		break;
	case SQL_FLOAT: {
		const uint64_t bits = r.Le(8);
		double x;
		std::memcpy(&x, &bits, 8);
		rendered.Ascii(FloatText(x, 15));
		break;
	}
	case SQL_REAL: {
		const uint32_t bits = static_cast<uint32_t>(r.Le(4));
		float x;
		std::memcpy(&x, &bits, 4);
		rendered.Ascii(FloatText(static_cast<double>(x), 7));
		break;
	}
	case XSD_BOOLEAN:
		rendered.Ascii(r.Byte() ? "true" : "false");
		break;
	case XSD_BASE64: {
		const uint32_t n = r.Mb();
		rendered.Ascii(Base64Text(r.Take(n), n));
		break;
	}
	case XSD_BINHEX: {
		const uint32_t n = r.Mb();
		rendered.Ascii(HexText(r.Take(n), n));
		break;
	}
	case XSD_TIMEOFFSET:
	case XSD_DATETIMEOFFSET:
	case XSD_DATEOFFSET:
	case XSD_TIME2:
	case XSD_DATETIME2:
	case XSD_DATE2:
		rendered.Ascii(Version2Date(r, token));
		break;
	default: {
		char buf[96];
		snprintf(buf, sizeof(buf), "an atomic value of token 0x%02X, a form the fixtures did not show", token);
		throw Malformed(buf);
	}
	}
	return rendered.AsSpan();
}

class Renderer {
public:
	Renderer(Reader &r, Writer &w) : r_(r), w_(w) {}

	void Document(bool nested) {
		if (r_.Byte() != 0xDF || r_.Byte() != 0xFF) {
			throw Malformed("no MS-BINXML signature (DF FF)");
		}
		const uint8_t version = r_.Byte();
		if (version > 2) {
			throw Malformed("MS-BINXML version " + std::to_string(version));
		}
		if (r_.Byte() != 0xB0 || r_.Byte() != 0x04) {
			throw Malformed("an encoding other than UTF-16LE (B0 04)");
		}
		// Nested documents count against the nesting as elements do: each is a recursion here.
		if (nested && open_.size() + nest_depth_ >= XML_MAX_DEPTH) {
			throw Malformed("documents and elements nested deeper than " + std::to_string(XML_MAX_DEPTH));
		}
		nest_depth_ += nested ? 1 : 0;
		// A nested document's names are its own ([MS-BINXML] 2.1.9).
		std::vector<Span> saved_names;
		std::vector<QName> saved_qnames;
		saved_names.swap(names_);
		saved_qnames.swap(qnames_);
		ResetTables();
		Content(nested);
		names_.swap(saved_names);
		qnames_.swap(saved_qnames);
		nest_depth_ -= nested ? 1 : 0;
	}

private:
	void ResetTables() {
		names_.assign(1, Span());
		qnames_.assign(1, QName());
	}
	const Span &Name(uint32_t i) const {
		if (i >= names_.size()) {
			throw Malformed("a name reference " + std::to_string(i) + " past the " + std::to_string(names_.size() - 1) +
							" defined");
		}
		return names_[i];
	}
	const QName &QNameAt(uint32_t i) const {
		if (i == 0 || i >= qnames_.size()) {
			throw Malformed("a qname reference " + std::to_string(i) + " outside the " +
							std::to_string(qnames_.size() - 1) + " defined");
		}
		return qnames_[i];
	}
	//! A metadata token's body read; false when `t` is none.
	bool Metadata(uint8_t t) {
		switch (t) {
		case NAMEDEF_TOKEN:
			names_.push_back(r_.Text());
			return true;
		case QNAMEDEF_TOKEN: {
			QName q;
			q.ns = r_.Mb();
			q.prefix = r_.Mb();
			q.local = r_.Mb();
			Name(q.ns);
			Name(q.prefix);
			Name(q.local);
			qnames_.push_back(q);
			return true;
		}
		case FLUSH_DEFINED_NAME_TOKENS:
			ResetTables();
			return true;
		case EXTN_TOKEN:
			// Ignored, as the server's parser ignores what it does not know ([MS-BINXML] 1.7, <8>).
			r_.Take(r_.Mb());
			return true;
		default:
			return false;
		}
	}
	//! An element's or attribute's name: prefix:local, or a namespace declaration's prefix alone (xmlns, xmlns:p:
	//! [MS-BINXML] 2.1.7, its local name empty).
	void WriteQName(const QName &q) {
		const Span &prefix = Name(q.prefix);
		const Span &local = Name(q.local);
		if (local.units == 0) {
			w_.Raw(prefix);
			return;
		}
		if (prefix.units > 0) {
			w_.Raw(prefix);
			w_.Unit(':');
		}
		w_.Raw(local);
	}
	void CloseStartTag() {
		if (start_open_) {
			w_.Unit('>');
			start_open_ = false;
		}
	}
	void Element() {
		if (open_.size() + nest_depth_ >= XML_MAX_DEPTH) {
			throw Malformed("elements nested deeper than " + std::to_string(XML_MAX_DEPTH));
		}
		CloseStartTag();
		const QName q = QNameAt(r_.Mb());
		w_.Unit('<');
		WriteQName(q);
		open_.push_back(Open{Name(q.prefix), Name(q.local)});
		start_open_ = true;
		// Attributes, metadata between them ([MS-BINXML] 2.1.6).
		bool any = false;
		while (true) {
			const int p = r_.Peek();
			if (p == ATTRIBUTE_TOKEN) {
				r_.Byte();
				Attribute();
				any = true;
				continue;
			}
			if (p == ENDATTRIBUTES_TOKEN && any) {
				r_.Byte();
				break;
			}
			if (p == NAMEDEF_TOKEN || p == QNAMEDEF_TOKEN || p == FLUSH_DEFINED_NAME_TOKENS || p == EXTN_TOKEN) {
				// Metadata before the first attribute, or before the content when there is none.
				Metadata(r_.Byte());
				continue;
			}
			break;
		}
	}
	void Attribute() {
		const QName q = QNameAt(r_.Mb());
		w_.Unit(' ');
		WriteQName(q);
		w_.Ascii("=\"");
		// Zero or more atomic values, metadata among them; the server accepts several (<4>): written in turn.
		Rendered rendered;
		while (true) {
			const int p = r_.Peek();
			if (p < 0 || p == ATTRIBUTE_TOKEN || p == ENDATTRIBUTES_TOKEN) {
				break;
			}
			const uint8_t t = r_.Byte();
			if (Metadata(t)) {
				continue;
			}
			if (!IsAtomicToken(t)) {
				char buf[64];
				snprintf(buf, sizeof(buf), "token 0x%02X in an attribute's value", t);
				throw Malformed(buf);
			}
			Escaped(w_, AtomicValue(r_, t, rendered), true);
		}
		w_.Unit('"');
	}
	void EndElement() {
		if (open_.empty()) {
			throw Malformed("an end of element with none open");
		}
		const Open e = open_.back();
		open_.pop_back();
		if (start_open_) {
			w_.Ascii("/>");
			start_open_ = false;
			return;
		}
		w_.Ascii("</");
		if (e.local.units == 0) {
			w_.Raw(e.prefix);
		} else {
			if (e.prefix.units > 0) {
				w_.Raw(e.prefix);
				w_.Unit(':');
			}
			w_.Raw(e.local);
		}
		w_.Unit('>');
	}
	void Content(bool nested) {
		Rendered rendered;
		const size_t depth = open_.size();
		while (!r_.AtEnd()) {
			const uint8_t t = r_.Byte();
			if (Metadata(t)) {
				continue;
			}
			switch (t) {
			case ELEMENT_TOKEN:
				Element();
				break;
			case ENDELEMENT_TOKEN:
				if (open_.size() <= depth) {
					throw Malformed(depth == 0 ? "an end of element with none open"
											   : "an end of element closing one its nested document did not open");
				}
				EndElement();
				break;
			case COMMENT_TOKEN: {
				CloseStartTag();
				const Span s = r_.Text();
				w_.Ascii("<!--");
				w_.Raw(s);
				w_.Ascii("-->");
				break;
			}
			case PI_TOKEN: {
				CloseStartTag();
				const Span &target = Name(r_.Mb());
				const Span data = r_.Text();
				w_.Ascii("<?");
				w_.Raw(target);
				w_.Unit(' ');
				w_.Raw(data);
				w_.Ascii("?>");
				break;
			}
			case CDATA_TOKEN: {
				// One section in chunks, written as text ([MS-BINXML] 2.1.8).
				CloseStartTag();
				Escaped(w_, r_.Text(), false);
				while (r_.Peek() == CDATA_TOKEN) {
					r_.Byte();
					Escaped(w_, r_.Text(), false);
				}
				if (r_.Byte() != CDATAEND_TOKEN) {
					throw Malformed("a CDATA section with no end");
				}
				break;
			}
			case XMLDECL_TOKEN:
				// The declaration is not part of the server's text.
				r_.Text();
				if (r_.Peek() == ENCODING_TOKEN) {
					r_.Byte();
					r_.Text();
				}
				if (r_.Byte() > 2) {
					throw Malformed("an XML declaration's standalone flag past 2");
				}
				break;
			case NEST_TOKEN:
				Document(true);
				break;
			case ENDNEST_TOKEN:
				if (!nested) {
					throw Malformed("an end of a nested document outside one");
				}
				if (open_.size() != depth) {
					throw Malformed("a nested document ends with its elements open");
				}
				return;
			default: {
				if (!IsAtomicToken(t)) {
					char buf[64];
					snprintf(buf, sizeof(buf), "token 0x%02X, a form the fixtures did not show", t);
					throw Malformed(buf);
				}
				const Span s = AtomicValue(r_, t, rendered);
				// An empty string adds no text: the element stays empty (<s/>); any other value, an empty one
				// included (an empty base64), is content (<b64></b64>).
				if (s.units > 0 || !IsTextToken(t)) {
					CloseStartTag();
					TextNode(w_, s);
				}
			}
			}
		}
		if (nested) {
			throw Malformed("a nested document with no end");
		}
		if (open_.size() != depth) {
			throw Malformed("the value ends with " + std::to_string(open_.size()) + " elements open");
		}
	}

	struct Open {
		Span prefix;
		Span local;
	};
	Reader &r_;
	Writer &w_;
	std::vector<Span> names_;
	std::vector<QName> qnames_;
	std::vector<Open> open_;
	uint32_t nest_depth_ = 0;
	bool start_open_ = false;
};

}  // namespace

bool RenderBinXml(const uint8_t *data, size_t size, std::vector<uint8_t> &utf16, std::string &why) {
	utf16.clear();
	try {
		Reader r(data, size);
		Writer w(utf16);
		Renderer renderer(r, w);
		renderer.Document(false);
		return true;
	} catch (Malformed &e) {
		why = e.why;
		utf16.clear();
		return false;
	} catch (std::bad_alloc &) {
		why = "out of memory rendering the value";
		utf16.clear();
		return false;
	}
}

}  // namespace xml
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
