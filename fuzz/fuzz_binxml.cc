// Fuzz harness: an xml value in its stored MS-BINXML form (spec 086 PR 4) rendered as the server's text,
// DuckDB-free (codec/xml/binxml). The input is one value's bytes, as a record or its off-row tree assembles them.
// Checked beyond "no crash": a refusal says why; a rendering is whole UTF-16 code units within the value limit, and
// is a function of the bytes alone (twice the same text). Seeds: values of the xml fixture (fuzz/corpus/binxml).

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "codec/xml/binxml.hpp"

using namespace duckdb::mssql::codec::xml;

static void Require(bool ok) {
	if (!ok) {
		__builtin_trap();
	}
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	std::vector<uint8_t> text;
	std::string why;
	if (!RenderBinXml(data, size, text, why)) {
		Require(!why.empty() && text.empty());
		return 0;
	}
	Require(text.size() % 2 == 0 && text.size() <= XML_MAX_TEXT_BYTES);
	std::vector<uint8_t> again;
	std::string why_again;
	Require(RenderBinXml(data, size, again, why_again) && again == text);
	return 0;
}
