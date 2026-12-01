//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// codec/xml/xml_codec.hpp
//
// Spec 086 PR 4: an xml column in its stored form (ColumnMetadata::xml_disk_form: a backup's record; the server
// sends the text over the wire) into a VARCHAR of the server's own text (binxml's RenderBinXml, converted to UTF-8 as
// an NVARCHAR is: what CAST(x AS nvarchar(max)) gives, TYPE mssql's reading of the column). The staged kernel
// (FinalizeKernel::Xml, a chunk's column) and the per-value form, as every family's. A value that is no MS-BINXML this
// reader takes is NULL, counted for the caller's WARNING -- never an error. [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "codec/staging/column_staging.hpp"
#include "duckdb/common/types/vector.hpp"
#include "tds/tds_column_metadata.hpp"

#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace codec {
namespace xml {

//! An xml column's values read as NULL because their stored bytes are no MS-BINXML this reader takes, and the
//! first's reason (for the WARNING, once a column).
struct XmlColumnNotes {
	idx_t malformed = 0;
	std::string first_malformed;
};

//! The staged values of `count` rows (`st`: Var staging, NULL rows invalid) into `out`, a fresh flat VARCHAR.
void DecodeChunkFromStaging(const staging::ColumnStaging &st, idx_t count, const tds::ColumnMetadata &col, Vector &out,
							XmlColumnNotes *notes);

//! One value (`bytes`, its stored form) into `out` at `row` (the per-value path), counted into `notes` as the
//! chunk path counts.
void DecodeFromTds(const std::vector<uint8_t> &bytes, const tds::ColumnMetadata &col, Vector &out, idx_t row,
				   XmlColumnNotes *notes);

}  // namespace xml
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
