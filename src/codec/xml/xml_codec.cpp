#include "codec/xml/xml_codec.hpp"

#include "codec/xml/binxml.hpp"
#include "codec/xml/xml_compressed.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "tds/encoding/utf16.hpp"

namespace duckdb {
namespace mssql {
namespace codec {
namespace xml {

namespace {

//! The server's text in UTF-8, converted as the read path converts an NVARCHAR's UTF-16 (a lone surrogate alike).
//! `binxml`: a compressed value's MS-BINXML (XML_COMPRESSION), its capacity kept from value to value.
bool RenderUtf8(const uint8_t *data, size_t size, std::vector<uint8_t> &binxml, std::vector<uint8_t> &utf16,
				std::string &utf8, std::string &why) {
	if (IsCompressedXml(data, size)) {
		if (!UnwrapCompressedXml(data, size, binxml, why)) {
			return false;
		}
		data = binxml.data();
		size = binxml.size();
	}
	if (!RenderBinXml(data, size, utf16, why)) {
		return false;
	}
	utf8 = tds::encoding::Utf16LEDecode(utf16.data(), utf16.size());
	return true;
}

void Note(XmlColumnNotes *notes, const std::string &why) {
	if (notes && notes->malformed++ == 0) {
		notes->first_malformed = why;
	}
}

}  // namespace

void DecodeChunkFromStaging(const staging::ColumnStaging &st, idx_t count, const tds::ColumnMetadata &, Vector &out,
							XmlColumnNotes *notes) {
	auto writer = FlatVector::Writer<string_t>(out, count);
	std::vector<uint8_t> binxml, utf16;
	std::string text, why;
	for (idx_t row = 0; row < count; row++) {
		if (!st.IsValid(row)) {
			writer.WriteNull();
			continue;
		}
		if (!RenderUtf8(st.buffer.data() + st.offsets[row], st.lengths[row], binxml, utf16, text, why)) {
			Note(notes, why);
			writer.WriteNull();
			continue;
		}
		writer.WriteValue(string_t(text.data(), static_cast<uint32_t>(text.size())));
	}
}

void DecodeFromTds(const std::vector<uint8_t> &bytes, const tds::ColumnMetadata &, Vector &out, idx_t row,
				   XmlColumnNotes *notes) {
	std::vector<uint8_t> binxml, utf16;
	std::string text, why;
	if (!RenderUtf8(bytes.data(), bytes.size(), binxml, utf16, text, why)) {
		Note(notes, why);
		FlatVector::SetNull(out, row, true);
		return;
	}
	FlatVector::GetDataMutable<string_t>(out)[row] = StringVector::AddString(out, text);
}

}  // namespace xml
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
