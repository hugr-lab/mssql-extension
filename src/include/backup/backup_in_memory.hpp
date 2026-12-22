//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_in_memory.hpp
//
// Spec 101 part 2 step B (E4, E5): what a memory-optimized table's bytes say -- the operations of a log record of In-
// Memory OLTP (LOP_HK), and a row's values, laid out as the C struct the server compiles for the table: its fixed
// columns by size (16, 8, 4, 2, 1 bytes), a null bit a nullable column, the ends of its variable ones, their bytes.
// A value is given in the form an uncompressed record holds it, so RecordStager reads it as any table's. DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "backup/backup_checkpoint.hpp"
#include "backup/backup_in_memory_value.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

//! What an operation of a LOP_HK record does. An UPDATE is an End and an Insert.
struct InMemoryOp {
	enum class Kind : uint8_t {
		Insert,	 // the row version (commit_ts, seq)
		End,	 // the version (old_begin_ts, old_seq) ends
		Large,	 // a piece of a value stored off row
		Commit
	};
	Kind kind = Kind::Commit;
	uint32_t xtp_id = 0;
	uint64_t commit_ts = 0;
	uint32_t seq = 0;
	uint64_t old_begin_ts = 0;
	uint32_t old_seq = 0;
	//! Large: the value's handle, where the piece starts in it, and whether it is its last.
	uint64_t handle = 0;
	uint32_t value_offset = 0;
	bool last = false;
	//! Insert's row, Large's piece: in the record.
	const uint8_t *data = nullptr;
	size_t size = 0;
};

//! The commit timestamp of LOP_HK record `record` (whole, its header first); 0 for one of the engine's own.
uint64_t InMemoryCommitTs(const uint8_t *record, size_t size, const std::string &where);
//! Its operations, in order. An unknown one, or one past the record's end, is a FormatError naming `where`.
void ForEachInMemoryOp(const uint8_t *record, size_t size, const std::string &where,
					   const std::function<void(const InMemoryOp &)> &visit);

//! A column a table is read as: the catalog's.
struct InMemoryColumn {
	int32_t column_id = 0;
	std::string name;
	InMemoryType type;
};

//! A value of a row.
struct InMemoryValue {
	enum class State : uint8_t {
		Null,
		Value,	 // `data`, in the record form
		OffRow,	 // stored under `handle` in table `off_row_table_id`: InMemoryRowLayout::OffRowValue gives its form
		Unread,	 // it has no value of the column's type (the server checked each before it took the ALTER)
	};
	State state = State::Null;
	uint32_t off_row_table_id = 0;
	uint64_t handle = 0;
	const uint8_t *data = nullptr;
	uint32_t size = 0;
};

//! Where the columns a table is read as lie in one of its versions' rows. An ALTER rewrites no row it need not: a
//! column the version lacks reads its default (or NULL), one of another type is converted.
class InMemoryRowLayout {
public:
	//! The rows of `versions[version]`, `versions` the table's, the current one first (CheckpointRoot::Versions). A
	//! value goes through every type its column had since, as the server reads it (decimal(9, 4) made (9, 2), then (9,
	//! 4) again, has lost two digits); a column added since reads the default of the version that added it. A
	//! FormatError for a column of a type not known.
	InMemoryRowLayout(const std::vector<const CheckpointTable *> &versions, size_t version,
					  const std::vector<InMemoryColumn> &columns);

	//! Column `column` (an index into the constructor's) of `row`; converted bytes live in `scratch`. A row it does not
	//! fit is a FormatError.
	InMemoryValue Value(const uint8_t *row, size_t size, size_t column, std::string &scratch) const;
	//! The bytes of an off-row value of `column` in its record form, as InMemoryConversion::Convert.
	bool OffRowValue(size_t column, const uint8_t *value, size_t size, std::string &scratch, const uint8_t *&data,
					 uint32_t &out_size) const {
		return Convert(fields_[column].steps, value, size, scratch, data, out_size);
	}
	//! The off-row table `column`'s values lie in, 0 for one in the row.
	uint32_t OffRowTable(size_t column) const {
		return fields_[column].off_row_table_id;
	}
	//! The columns whose values this cannot convert, each with its types: they read as NULL.
	const std::vector<std::string> &Unconverted() const {
		return unconverted_;
	}

private:
	enum class Place : uint8_t { Constant, Fixed, Variable, OffRow };
	struct Field {
		std::string name;
		Place place = Place::Constant;
		uint32_t at = 0;	 // Fixed, OffRow: its offset; Variable: its index
		uint32_t width = 0;	 // Fixed: its slot
		int32_t null_bit = -1;
		uint32_t off_row_table_id = 0;
		std::vector<InMemoryConversion> steps;	// one at least
		bool constant_null = true;
		std::string constant;  // the default, in the record form
	};
	static bool Convert(const std::vector<InMemoryConversion> &steps, const uint8_t *value, size_t size,
						std::string &scratch, const uint8_t *&data, uint32_t &out_size);

	std::string table_;
	std::vector<Field> fields_;
	std::vector<std::string> unconverted_;
	uint32_t null_bits_at_ = 0;
	uint32_t ends_at_ = 0;
	uint32_t fixed_size_ = 0;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
