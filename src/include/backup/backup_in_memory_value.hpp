//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_in_memory_value.hpp
//
// Spec 101 part 2 step B (E5): one value of a memory-optimized table's row, from the place it has in the engine's C
// struct to the form an uncompressed record holds it in. ALTER COLUMN rewrites no rows there (measured: every
// change of type the server took): an old row keeps its old type and the server converts it as it is read. So does
// this, as T-SQL's CONVERT. DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "backup/backup_checkpoint.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

enum class InMemoryKind : uint8_t {
	Bit,
	Int,
	Money,
	Decimal,
	Float,
	Date,
	Time,
	SmallDatetime,
	Datetime,
	Datetime2,
	Guid,
	Text,		  // code page bytes
	UnicodeText,  // UTF-16LE
	Bytes
};

//! A column's type, as a table version's description gives it (`width` its slot in the row) or as the catalog does
//! (`width` its record form).
struct InMemoryType {
	InMemoryKind kind = InMemoryKind::Int;
	//! Bytes of a value; 0 for a variable one.
	uint32_t width = 0;
	uint32_t precision = 0;
	uint32_t scale = 0;
	//! char, nchar and binary: every value is this long, padded; 0 for the others.
	uint32_t padded = 0;
	//! The bytes a string or a binary holds at most; 0 for a (max) one and for a fixed type.
	uint32_t longest = 0;
	//! Text's.
	int32_t code_page = 0;
	//! Its values are in the record form (the catalog's types, and Record()'s), not in a row's slot.
	bool record = false;

	bool Fixed() const {
		return kind < InMemoryKind::Text;
	}
	//! False for a type this does not know.
	static bool OfCheckpoint(const CheckpointColumn &column, InMemoryType &out);
	//! False for a type no memory-optimized table has.
	static bool OfCatalog(uint8_t xtype, uint32_t precision, uint32_t scale, int32_t max_length, int32_t collation_id,
						  InMemoryType &out);
	//! This type with its values in the record form.
	InMemoryType Record() const;
	bool operator==(const InMemoryType &other) const {
		return kind == other.kind && width == other.width && precision == other.precision && scale == other.scale &&
			   padded == other.padded && longest == other.longest && code_page == other.code_page &&
			   record == other.record;
	}
};

//! Values of type `from` put in the record form of `to`.
class InMemoryConversion {
public:
	InMemoryConversion() = default;
	InMemoryConversion(const InMemoryType &from, const InMemoryType &to);

	//! Whether `from` converts to `to` at all: false for a pair no ALTER COLUMN takes.
	bool Known() const {
		return how_ != How::Unknown;
	}
	//! `value` in the record form, at `out_data`: `value` itself, or `scratch`'s bytes. False for a value that has
	//! none: the server checked every row before it took the ALTER, so a damaged one.
	bool Convert(const uint8_t *value, size_t size, std::string &scratch, const uint8_t *&out_data,
				 uint32_t &out_size) const;

private:
	enum class How : uint8_t { Unknown, AsIs, General };
	How how_ = How::Unknown;
	InMemoryType from_;
	InMemoryType to_;
	//! Of a code page `to` whose characters are looked up: a UTF-16 unit's byte, or its pair (the lead first), 0 for
	//! none.
	std::shared_ptr<const std::vector<uint16_t>> in_page_;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
