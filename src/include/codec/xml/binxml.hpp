//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// codec/xml/binxml.hpp
//
// Spec 086 PR 4: an xml value in its stored form, MS-BINXML ([MS-BINXML] 9.0: signature DF FF, version 1 / 2,
// encoding B0 04 = UTF-16LE, then a token stream: name and qname definitions, elements, attributes, atomic values)
// -- what a backup's record holds; over the wire the server sends the text. Rendered to the text the server gives
// for CAST(x AS nvarchar(max)), TYPE mssql's reading of the column: its empty-element form (<a/>), its escapes in
// text (&amp; &lt; &gt; &#x0D;) and in attributes (and &quot; &#x09; &#x0A;), a whitespace-only text node's last
// character as a reference, namespace declarations as attributes, typed xml's atomic values in their canonical
// forms. Measured on SQL Server 2022 against the server's own text (fixture test/backup/gen/xml.sql). DuckDB-free.
// Every length, index and count bounded; a token or value form the fixtures did not show is refused as malformed
// with its reason, never guessed (the json rule, spec 086 PR 6).
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace codec {
namespace xml {

//! The element nesting a document may hold: the server's own limit (128 levels, a text node one of them;
//! measured: 6335 past it).
constexpr uint32_t XML_MAX_DEPTH = 128;
//! The longest text a value renders to, in bytes of UTF-16: the backup reader's value limit (2^31 - 1). Names are
//! stored once and referenced by every element, so a value of a few MB can render past it -- read as malformed,
//! not truncated.
constexpr size_t XML_MAX_TEXT_BYTES = 0x7FFFFFFF;

//! The server's text of the stored xml value `data` / `size`, in UTF-16LE (`utf16`, replaced). False with `why`
//! when it is no MS-BINXML value this reader takes: a malformed stream, or a form the fixtures did not show.
bool RenderBinXml(const uint8_t *data, size_t size, std::vector<uint8_t> &utf16, std::string &why);

}  // namespace xml
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
