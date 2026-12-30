//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// codec/declared_width.hpp
//
// Spec 103 D3: a value read one at a time is as wide as its column says. The
// decoders of the nullable fixed families choose the C++ type they write by the
// value's length, while the vector was typed from the column's, so a value of
// another length would be written at the wrong width.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/exception.hpp"
#include "tds/tds_column_metadata.hpp"
#include "tds/tds_types.hpp"

#include <cstddef>
#include <cstdint>

namespace duckdb {
namespace mssql {
namespace codec {

//! `nullable_type`: the family's length-prefixed wire type (INTN, FLOATN, ...). Its fixed ones (INT, FLT8, ...)
//! carry no length: the row reader cuts them at the type's own width.
inline void RequireDeclaredWidth(size_t size, const tds::ColumnMetadata &col, uint8_t nullable_type) {
	if (col.type_id == nullable_type && size != col.max_length) {
		throw InvalidInputException(
			"MSSQL: column '%s' is declared %d bytes wide and a value of it arrived with %d. The TDS stream is "
			"malformed.",
			col.name, static_cast<int>(col.max_length), static_cast<int>(size));
	}
}

//! The same for whichever family the column is of, for the text rendering of a value (issue #89), which picks its
//! reader by the value's length too.
inline void RequireDeclaredWidth(size_t size, const tds::ColumnMetadata &col) {
	switch (col.type_id) {
	case tds::TDS_TYPE_INTN:
	case tds::TDS_TYPE_BITN:
	case tds::TDS_TYPE_FLOATN:
	case tds::TDS_TYPE_MONEYN:
	case tds::TDS_TYPE_DATETIMEN:
	case tds::TDS_TYPE_UNIQUEIDENTIFIER:
		RequireDeclaredWidth(size, col, col.type_id);
		break;
	default:
		break;
	}
}

}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
