#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace duckdb {
namespace mssql {

//! Whether `text` is well-formed UTF-8: Unicode's Table 3-7, so no overlong form, no surrogate, nothing past
//! U+10FFFF, no sequence cut short.
inline bool IsWellFormedUtf8(const std::string &text) {
	const std::size_t size = text.size();
	std::size_t i = 0;
	while (i < size) {
		const uint8_t lead = static_cast<uint8_t>(text[i++]);
		if (lead < 0x80) {
			continue;
		}
		if (lead < 0xC2 || lead > 0xF4) {
			return false;
		}
		// The first continuation byte's range depends on the lead; the others are 80..BF.
		uint8_t low = lead == 0xE0 ? 0xA0 : lead == 0xF0 ? 0x90 : 0x80;
		uint8_t high = lead == 0xED ? 0x9F : lead == 0xF4 ? 0x8F : 0xBF;
		for (int left = lead < 0xE0 ? 1 : lead < 0xF0 ? 2 : 3; left > 0; left--) {
			if (i == size || static_cast<uint8_t>(text[i]) < low || static_cast<uint8_t>(text[i]) > high) {
				return false;
			}
			i++;
			low = 0x80;
			high = 0xBF;
		}
	}
	return true;
}

//! THE identifier quoter (spec 079 W4): `[name]`, with every `]` doubled. Every
//! identifier the extension sends -- schema, table, column, alias -- goes
//! through here. There were eight copies of it, and six more places that
//! bracketed a name without doubling `]`, so a table or column named `a]b`
//! broke COPY's INSERT BULK and DELETE.
//!
//! A name that is not valid UTF-8 is refused (spec 103 D8): the server's names are UTF-16, so none can be it. The
//! message shows its bytes outside printable ASCII as \xNN, to be valid text itself.
//!
//! Self-contained (the standard library only) on purpose: header-only unit
//! tests build with `-I src/include` and no DuckDB (dml/mssql_identity_insert.hpp).
inline std::string QuoteIdentifier(const std::string &name) {
	if (!IsWellFormedUtf8(name)) {
		static const char HEX[] = "0123456789ABCDEF";
		std::string shown;
		for (char c : name) {
			const uint8_t byte = static_cast<uint8_t>(c);
			if (byte >= 0x20 && byte < 0x7F) {
				shown += c;
			} else {
				shown += "\\x";
				shown += HEX[byte >> 4];
				shown += HEX[byte & 0x0F];
			}
		}
		throw std::invalid_argument("MSSQL: identifier is not valid UTF-8: \"" + shown + "\"");
	}
	std::string out;
	out.reserve(name.size() + 2);
	out += '[';
	for (char c : name) {
		out += c;
		if (c == ']') {
			out += ']';
		}
	}
	out += ']';
	return out;
}

}  // namespace mssql
}  // namespace duckdb
