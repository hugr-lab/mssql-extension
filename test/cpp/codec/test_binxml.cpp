// Spec 086 PR 4: codec/xml/binxml -- an xml value's stored MS-BINXML form rendered as the server's text. The
// fixture's values are checked against the server in test/sql/backup/mssql_backup_xml.test; these are the streams
// built by hand: [MS-BINXML]'s own examples, a nested document, and every refusal (a malformed stream, a form the
// fixtures did not show, the limits).
#include "codec/xml/binxml.hpp"
#include "codec/xml/xml_compressed.hpp"

#include <algorithm>
#include <clocale>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

using namespace duckdb::mssql::codec::xml;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

using Bytes = std::vector<uint8_t>;

Bytes Header(uint8_t version = 1) {
	return Bytes{0xDF, 0xFF, version, 0xB0, 0x04};
}

//! An mb32 (7 bits a byte, the low first).
void Mb(Bytes &b, uint32_t v) {
	while (v >= 0x80) {
		b.push_back(static_cast<uint8_t>(v | 0x80));
		v >>= 7;
	}
	b.push_back(static_cast<uint8_t>(v));
}

//! textdata: a length in UTF-16 units, then the units (ASCII here).
void Text(Bytes &b, const std::string &s) {
	Mb(b, static_cast<uint32_t>(s.size()));
	for (char c : s) {
		b.push_back(static_cast<uint8_t>(c));
		b.push_back(0);
	}
}

void NameDef(Bytes &b, const std::string &s) {
	b.push_back(0xF0);
	Text(b, s);
}

void QNameDef(Bytes &b, uint32_t ns, uint32_t prefix, uint32_t local) {
	b.push_back(0xEF);
	Mb(b, ns);
	Mb(b, prefix);
	Mb(b, local);
}

void NVarchar(Bytes &b, const std::string &s) {
	b.push_back(0x11);
	Text(b, s);
}

//! The rendered text as ASCII (every test value is), or "ERROR <why>".
std::string Render(const Bytes &b) {
	std::vector<uint8_t> utf16;
	std::string why;
	if (!RenderBinXml(b.data(), b.size(), utf16, why)) {
		return "ERROR " + why;
	}
	std::string text;
	for (size_t i = 0; i + 1 < utf16.size(); i += 2) {
		text += static_cast<char>(utf16[i]);
	}
	return text;
}

bool Refused(const Bytes &b, const std::string &because) {
	const std::string got = Render(b);
	const bool ok = got.rfind("ERROR ", 0) == 0 && got.find(because) != std::string::npos;
	if (!ok) {
		std::cout << "        got: " << got << std::endl;
	}
	return ok;
}

//! <a> holding `inner`'s tokens: name "a" = 1, qname 1.
Bytes Element(const Bytes &inner) {
	Bytes b = Header();
	NameDef(b, "a");
	QNameDef(b, 0, 0, 1);
	b.push_back(0xF8);
	Mb(b, 1);
	b.insert(b.end(), inner.begin(), inner.end());
	b.push_back(0xF7);
	return b;
}

}  // namespace

int main() {
	std::cout << "[1] [MS-BINXML] 3.1: <root>, a PI and a comment between new lines" << std::endl;
	{
		Bytes b = Header();
		NameDef(b, "root");
		QNameDef(b, 0, 0, 1);
		b.push_back(0xF8);
		Mb(b, 1);
		NVarchar(b, "\n\t");
		NameDef(b, "pi");
		b.push_back(0xF4);
		Mb(b, 2);
		Text(b, "text");
		NVarchar(b, "\n\t");
		b.push_back(0xF3);
		Text(b, "comment");
		NVarchar(b, "\n");
		b.push_back(0xF7);
		// A whitespace-only text node ends in a reference (the server's text keeps it).
		Check(Render(b) == "<root>\n&#x09;<?pi text?>\n&#x09;<!--comment-->&#x0A;</root>", Render(b));
	}

	std::cout << "[2] [MS-BINXML] 3.2: a prefixed name and its namespace declaration" << std::endl;
	{
		Bytes b = Header();
		NameDef(b, "ns");
		NameDef(b, "prefix");
		NameDef(b, "localName");
		QNameDef(b, 1, 2, 3);
		b.push_back(0xF8);
		Mb(b, 1);
		NameDef(b, "xmlns:prefix");
		QNameDef(b, 0, 4, 0);
		b.push_back(0xF6);
		Mb(b, 2);
		NVarchar(b, "ns");
		b.push_back(0xF5);
		b.push_back(0xF7);
		Check(Render(b) == "<prefix:localName xmlns:prefix=\"ns\"/>", Render(b));
	}

	std::cout << "[3] a nested document: its own names, written in place" << std::endl;
	{
		Bytes inner = Header();
		NameDef(inner, "b");
		QNameDef(inner, 0, 0, 1);
		inner.push_back(0xF8);
		Mb(inner, 1);
		NVarchar(inner, "x");
		inner.push_back(0xF7);
		Bytes content{0xEC};
		content.insert(content.end(), inner.begin(), inner.end());
		content.push_back(0xEB);
		NVarchar(content, "&");
		Check(Render(Element(content)) == "<a><b>x</b>&amp;</a>", Render(Element(content)));
	}

	std::cout << "[4] an empty value, an empty string, metadata only" << std::endl;
	{
		Check(Render(Header()).empty(), "a header alone: the empty text");
		Bytes empty;
		NVarchar(empty, "");
		Check(Render(Element(empty)) == "<a/>", "an empty string leaves the element empty");
		Bytes b = Header();
		b.push_back(0xE9);
		b.push_back(0xEA);
		Mb(b, 3);
		b.insert(b.end(), {1, 2, 3});
		Check(Render(b).empty(), "a flush and an extension: ignored");
	}

	std::cout << "[5] malformed streams, refused with their reason" << std::endl;
	{
		Check(Refused(Bytes{0xDF, 0xFE, 1, 0xB0, 0x04}, "signature"), "no signature");
		Check(Refused(Bytes{0xDF, 0xFF, 3, 0xB0, 0x04}, "version 3"), "version 3");
		Check(Refused(Bytes{0xDF, 0xFF, 1, 0xE9, 0xFD}, "UTF-16LE"), "another encoding");
		Check(Refused(Bytes{0xDF, 0xFF}, "ends inside"), "a header cut short");
		Bytes cut = Header();
		cut.push_back(0xF0);
		Mb(cut, 10);
		cut.push_back('a');
		Check(Refused(cut, "runs past"), "a name longer than the value");
		Bytes zero = Header();
		zero.push_back(0xF8);
		Mb(zero, 0);
		Check(Refused(zero, "qname reference 0"), "qname 0");
		Bytes bad_name = Header();
		QNameDef(bad_name, 0, 0, 7);
		Check(Refused(bad_name, "name reference 7"), "a name never defined");
		Bytes stray = Header();
		stray.push_back(0xF7);
		Check(Refused(stray, "none open"), "an end with nothing open");
		Bytes open = Header();
		NameDef(open, "a");
		QNameDef(open, 0, 0, 1);
		open.push_back(0xF8);
		Mb(open, 1);
		Check(Refused(open, "elements open"), "an element never ended");
		Bytes deep = Header();
		NameDef(deep, "e");
		QNameDef(deep, 0, 0, 1);
		for (uint32_t i = 0; i <= XML_MAX_DEPTH; i++) {
			deep.push_back(0xF8);
			Mb(deep, 1);
		}
		Check(Refused(deep, "deeper than 128"), "past the server's nesting");
		Bytes long_mb = Header();
		long_mb.push_back(0xF0);
		long_mb.insert(long_mb.end(), {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01});
		Check(Refused(long_mb, "longer than five bytes"), "an mb32 of six bytes");
		Bytes decimal;
		decimal.push_back(0x87);
		Mb(decimal, 8);
		decimal.insert(decimal.end(), {10, 0, 1, 1, 0, 0, 0, 0});
		Check(Refused(Element(decimal), "decimal of length 8"), "a decimal of a length the grammar has not");
		Bytes nan{0x04, 0, 0, 0, 0, 0, 0, 0xF8, 0x7F};
		Check(Refused(Element(nan), "NaN"), "a NaN double");
	}

	std::cout << "[6] forms the fixtures did not show: refused by name, never guessed" << std::endl;
	{
		Check(Refused(Element(Bytes{0x02, 1, 0, 0, 0}), "token 0x02"), "SQL-INT");
		Check(Refused(Element(Bytes{0x12, 0, 0, 0, 0, 0, 0, 0, 0}), "token 0x12"), "SQL-DATETIME");
		Bytes doctype = Header();
		doctype.push_back(0xFC);
		Text(doctype, "a");
		Check(Refused(doctype, "token 0xFC"), "a DOCTYPE");
	}

	std::cout << "[7] values the server renders by rule" << std::endl;
	{
		Bytes d;
		d.push_back(0x87);
		Mb(d, 7);
		d.insert(d.end(), {6, 4, 1, 0x5E, 0x0D, 0x03, 0x00});  // [MS-BINXML] 2.3.5: 20.003 at scale 4
		Check(Render(Element(d)) == "<a>20.003</a>", Render(Element(d)));
		Bytes neg_zero;
		neg_zero.push_back(0x87);
		Mb(neg_zero, 7);
		neg_zero.insert(neg_zero.end(), {6, 2, 0, 0, 0, 0, 0});
		Check(Render(Element(neg_zero)) == "<a>0</a>", "a negative zero decimal: no sign");
		Bytes b64{0x85};
		Mb(b64, 0);
		Check(Render(Element(b64)) == "<a></a>", "an empty base64 is content");
	}

	std::cout << "[8] review: nested documents bounded, dates bounded, a small double's digits" << std::endl;
	{
		Bytes nest = Header();
		for (int i = 0; i < 200; i++) {
			nest.insert(nest.end(), {0xEC, 0xDF, 0xFF, 0x02, 0xB0, 0x04});
		}
		Check(Refused(nest, "nested deeper than 128"), "200 nested documents: refused, not recursed");
		Bytes far{0x7F, 0xFF, 0xFF, 0xFF};
		Check(Refused(Element(far), "past 9999-12-31"), "a date past 9999-12-31");
		Bytes long_time{0x7E, 0x00, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00};
		Check(Refused(Element(long_time), "past 24:00:00"), "a time of day past 24:00:00");
		auto Double = [](double v) {
			Bytes b{0x04};
			uint64_t bits;
			std::memcpy(&bits, &v, 8);
			for (int i = 0; i < 8; i++) {
				b.push_back(static_cast<uint8_t>(bits >> (8 * i)));
			}
			return b;
		};
		Check(Render(Element(Double(1.23456789012345E-5))) == "<a>0.0000123456789012345</a>",
			  Render(Element(Double(1.23456789012345E-5))));
		Check(Render(Element(Double(0.000099999999999999999))) == "<a>0.0001</a>", "rounded to 15 digits first");
	}

	std::cout << "[9] review of #693: a double's text whatever the process's locale" << std::endl;
	{
		const char *comma = nullptr;
		for (const char *name : {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8", "ru_RU.UTF-8"}) {
			if (setlocale(LC_NUMERIC, name)) {
				comma = name;
				break;
			}
		}
		auto Double = [](double v) {
			Bytes b{0x04};
			uint64_t bits;
			std::memcpy(&bits, &v, 8);
			for (int i = 0; i < 8; i++) {
				b.push_back(static_cast<uint8_t>(bits >> (8 * i)));
			}
			return b;
		};
		if (!comma) {
			// CI installs one and sets the variable (review of #693): a skip there is a failure, not a line of output.
			const char *required = std::getenv("MSSQL_TEST_REQUIRE_COMMA_LOCALE");
			if (required && *required) {
				Check(false, "no comma-decimal locale installed, and MSSQL_TEST_REQUIRE_COMMA_LOCALE asks for one");
			} else {
				std::cout << "  skip no comma-decimal locale installed" << std::endl;
			}
		} else {
			Check(Render(Element(Double(1.5))) == "<a>1.5</a>" && Render(Element(Double(1e300))) == "<a>1.0E300</a>" &&
					  Render(Element(Double(1.23456789012345E-5))) == "<a>0.0000123456789012345</a>",
				  std::string("under ") + comma + ": " + Render(Element(Double(1.5))) + " " +
					  Render(Element(Double(1e300))));
			setlocale(LC_NUMERIC, "C");
		}
	}

	std::cout << "[10] review of #693: a non-finite xs:double / xs:float as the server writes it" << std::endl;
	{
		// Measured on 2022: typed xml takes INF and -INF for both and writes them so; NaN it refuses (6926).
		auto Double = [](double v) {
			Bytes b{0x04};
			uint64_t bits;
			std::memcpy(&bits, &v, 8);
			for (int i = 0; i < 8; i++) {
				b.push_back(static_cast<uint8_t>(bits >> (8 * i)));
			}
			return b;
		};
		auto Float = [](float v) {
			Bytes b{0x03};
			uint32_t bits;
			std::memcpy(&bits, &v, 4);
			for (int i = 0; i < 4; i++) {
				b.push_back(static_cast<uint8_t>(bits >> (8 * i)));
			}
			return b;
		};
		const double inf = std::numeric_limits<double>::infinity();
		Check(Render(Element(Double(inf))) == "<a>INF</a>", Render(Element(Double(inf))));
		Check(Render(Element(Double(-inf))) == "<a>-INF</a>", Render(Element(Double(-inf))));
		Check(Render(Element(Float(static_cast<float>(inf)))) == "<a>INF</a>",
			  Render(Element(Float(static_cast<float>(inf)))));
		Check(Render(Element(Float(static_cast<float>(-inf)))) == "<a>-INF</a>",
			  Render(Element(Float(static_cast<float>(-inf)))));
	}

	// XML_COMPRESSION: a value SQL Server 2025 stored (fixture xml_compression, one frame), and crafted ones.
	{
		const std::string hex =
			"e8e801003b010000ac0200002f010000ac02000018000000425405006000000050000000000000000600000000000000"
			"600000000000000060000000000000000000000000000000606056006000606000660600000000000000000000000000"
			"000000000000000000000000000000000600000000000000000000000000000000000000000000600000000000000060"
			"050060560500006006000000000000000000000000000000000000000000000000006000000000006500000000000000"
			"060000000000006000000000000000000000000000000000000000000000000000000000000000000000000000000000"
			"00000000000000000000000000000000000000000000000000000000000000000000000000000000a4dbb0d58d4c24c1"
			"6d9083e63dcc9205b6c19798a64ce50c5a8e8eca461d9f65e5158a275f321ec100c0ff5b020000";
		Bytes wrapped;
		for (size_t i = 0; i < hex.size(); i += 2) {
			wrapped.push_back(static_cast<uint8_t>(std::stoi(hex.substr(i, 2), nullptr, 16)));
		}
		std::string expected = "<r>", why;
		for (int i = 0; i < 20; i++) {
			expected += "<item code=\"A1\">same same</item>";
		}
		expected += "</r>";
		Bytes plain;
		Check(IsCompressedXml(wrapped.data(), wrapped.size()) &&
				  UnwrapCompressedXml(wrapped.data(), wrapped.size(), plain, why) && plain.size() == 684 &&
				  Render(plain) == expected,
			  "a compressed value: " + why);
		Check(!IsCompressedXml(plain.data(), plain.size()), "its MS-BINXML is not wrapped");
		auto refused = [&](const std::string &what, const std::string &because,
						   const std::function<void(Bytes &)> &change) {
			Bytes b = wrapped, out;
			change(b);
			std::string said;
			Check(!UnwrapCompressedXml(b.data(), b.size(), out, said) && said.find(because) != std::string::npos,
				  what + ": " + said);
		};
		refused("another version", "header", [](Bytes &b) { b[2] = 2; });
		refused("cut short", "header says", [](Bytes &b) { b.pop_back(); });
		refused("a header alone", "header", [](Bytes &b) { b.resize(12); });
		refused("a first frame inside the header", "first frame", [](Bytes &b) { b[20] = 12; });
		refused("a first frame past the value", "first frame", [](Bytes &b) { b[21] = 0xFF; });
		refused("a frame past the value", "a frame of", [](Bytes &b) { b[13] = 0x7F; });
		refused("a frame longer than the value holds", "a frame of", [](Bytes &b) { b[17] = 0x7F; });
		refused("more in the header than in the frames", "frames hold", [](Bytes &b) { b[9] = 0x7F; });
		refused("a stream that is not one", "does not decode",
				[](Bytes &b) { std::fill(b.begin() + 24, b.begin() + 280, uint8_t(0)); });
	}

	std::cout << (failures ? "FAILED" : "PASSED") << std::endl;
	return failures ? 1 : 0;
}
