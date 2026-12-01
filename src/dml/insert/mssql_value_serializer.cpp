#include "dml/insert/mssql_value_serializer.hpp"
#include <algorithm>
#include <cctype>
#include "catalog/mssql_column_info.hpp"
#include "codec/clr/spatial_codec.hpp"
#include "codec/literal_format.hpp"
#include "codec/sql_vector/vector_codec.hpp"
#include "codec/string_codec.hpp"
#include "codec/variant/variant_write.hpp"
#include "copy/target_resolver.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "query/mssql_identifier.hpp"

namespace duckdb {

//===----------------------------------------------------------------------===//
// Identifier and String Escaping
//===----------------------------------------------------------------------===//

string MSSQLValueSerializer::EscapeString(const string &value) {
	// SQL string escaping: ' becomes ''
	string result;
	result.reserve(value.size());
	for (char c : value) {
		if (c == '\'') {
			result.push_back('\'');
		}
		result.push_back(c);
	}
	return result;
}

//===----------------------------------------------------------------------===//
// Decimal Serialization
//===----------------------------------------------------------------------===//

string MSSQLValueSerializer::SerializeDecimal(const hugeint_t &value, uint8_t width, uint8_t scale) {
	// Convert hugeint to string preserving scale
	string unscaled = Hugeint::ToString(value);

	// Handle negative numbers
	bool negative = false;
	size_t start = 0;
	if (!unscaled.empty() && unscaled[0] == '-') {
		negative = true;
		start = 1;
	}

	string digits = unscaled.substr(start);

	// Pad with leading zeros if needed
	while (digits.size() <= scale) {
		digits = "0" + digits;
	}

	// Insert decimal point
	string result;
	if (negative) {
		result = "-";
	}

	if (scale == 0) {
		result += digits;
	} else {
		size_t int_len = digits.size() - scale;
		result += digits.substr(0, int_len);
		result += ".";
		result += digits.substr(int_len);
	}

	return result;
}

//===----------------------------------------------------------------------===//
// Main Entry Points
//===----------------------------------------------------------------------===//

string MSSQLValueSerializer::Serialize(const Value &value, const LogicalType &target_type, const string &column) {
	// All supported families route through the canonical codec dispatcher
	// (handles NULL + 9-arm family switch internally; FR-022 guarantees
	// byte-identity for LiteralContext::InsertValues vs Filter).
	auto &type = value.type();
	if (mssql::codec::sql_vector::IsVectorType(type)) {
		// Spec 093 T3: N'[...]', which the server converts to the column's vector type (its refusals name
		// the column themselves).
		return mssql::codec::sql_vector::FormatLiteral(value, column);
	}
	if (type.id() == LogicalTypeId::VARIANT) {
		// Spec 093 T2 (D3): CAST(CAST(<literal> AS <base type>) AS sql_variant), the base type by the
		// value's VARIANT tag; a value sql_variant cannot hold is refused naming the column.
		return mssql::codec::variant::FormatLiteral(value, column);
	}
	try {
		try {
			return mssql::codec::FormatSqlLiteral(value, type, mssql::codec::LiteralContext::InsertValues);
		} catch (const NotImplementedException &) {
			throw InvalidInputException("Cannot serialize DuckDB type '%s' for SQL Server INSERT", type.ToString());
		}
	} catch (const InvalidInputException &ex) {
		// Named as the bulk-load path names it (issue #460).
		mssql::codec::ThrowNamingColumn(ex, column);
	}
}

string MSSQLValueSerializer::SpatialLiteral(const Value &value, const string &mssql_type, uint32_t srid, bool native,
											const string &column,
											const shared_ptr<mssql::codec::spatial::SpatialValidator> &validator) {
	if (value.IsNull()) {
		return "NULL";
	}
	const bool geography = StringUtil::Lower(mssql_type) == "geography";
	Vector source(value.type(), 1);
	source.SetValue(0, value);
	UnifiedVectorFormat fmt;
	source.ToUnifiedFormat(1, fmt);
	mssql::BCPColumnMetadata col = mssql::BCPColumnMetadata::FromServerColumn(column, mssql_type, -1, 0, 0, true, "");
	col.srid = srid;
	col.spatial_native = native;
	col.validator = validator;
	duckdb::vector<uint8_t> framed;
	mssql::codec::spatial::EncodeToBcp(source, fmt, 0, col, framed);  // the PLP frame, then the bytes
	static const char *digits = "0123456789ABCDEF";
	const size_t size = framed.size() - 16;
	string literal = "CAST(0x";
	literal.reserve(literal.size() + 2 * size + 20);
	for (size_t i = 12; i < 12 + size; i++) {
		literal += digits[framed[i] >> 4];
		literal += digits[framed[i] & 15];
	}
	literal += geography ? " AS geography)" : " AS geometry)";
	return literal;
}

string MSSQLValueSerializer::SerializeFromVector(Vector &vector, idx_t index, const LogicalType &target_type,
												 const string &column) {
	// For simplicity, extract the value and serialize
	// This could be optimized for bulk operations
	auto value = vector.GetValue(index);
	return Serialize(value, target_type, column);
}

idx_t MSSQLValueSerializer::EstimateSerializedSize(const Value &value, const LogicalType &type) {
	if (value.IsNull()) {
		return 4;  // "NULL"
	}
	// VARCHAR is value-aware: codec wrapper overhead + worst-case escape
	// factor (every char might be a doubled single quote). All other families
	// delegate to the codec layer's per-family EstimateLiteralSize.
	if (type.id() == LogicalTypeId::VARCHAR) {
		auto str_val = StringValue::Get(value);
		return mssql::codec::string::EstimateLiteralSize(type) + str_val.size() * 2;
	}
	try {
		return mssql::codec::EstimateLiteralSize(type);
	} catch (const NotImplementedException &) {
		// Unreachable in practice — the only path here is Serialize() failing on
		// an unsupported family, which throws InvalidInputException before this
		// estimator is needed. 50 bytes is a conservative upper bound that won't
		// trigger an INSERT-batch StringBuffer realloc for any plausibly-sized
		// literal an unsupported family could produce.
		return 50;
	}
}

}  // namespace duckdb
