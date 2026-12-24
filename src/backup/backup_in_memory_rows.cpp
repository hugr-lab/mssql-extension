#include "backup/backup_in_memory_rows.hpp"

#include "codec/staging/column_ops.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

std::vector<InMemoryColumn> InMemoryColumnsOf(const CatalogTable &t, const std::vector<int32_t> &ids,
											  const std::string &function) {
	std::vector<InMemoryColumn> columns;
	for (int32_t id : ids) {
		for (const auto &c : t.columns) {
			if (c.column_id != id) {
				continue;
			}
			InMemoryColumn column;
			column.column_id = id;
			column.name = c.name;
			if (!InMemoryType::OfCatalog(c.system_type_id, c.precision, c.scale, c.max_length,
										 static_cast<int32_t>(c.collation_id), column.type)) {
				throw InvalidInputException("%s: %s.%s.%s, of type %s in a memory-optimized table, is not read",
											function, t.schema_name, t.name, c.name, c.type_name);
			}
			columns.push_back(std::move(column));
		}
	}
	return columns;
}

//! What `row`'s values stored off row take while they are staged: their bytes read, and the staging's, which doubles.
static uint64_t OffRowBytes(const InMemoryScan &scan, InMemoryValueReader &values, const InMemoryRow &row) {
	uint64_t bytes = 0;
	std::string none;
	for (size_t c = 0; c < scan.Columns().size(); c++) {
		if (row.layout->OffRowTable(c) == 0) {
			continue;
		}
		const InMemoryValue v = row.layout->Value(row.data, row.size, c, none);
		if (v.state == InMemoryValue::State::OffRow) {
			bytes += 3 * values.Length(v.off_row_table_id, v.handle);
		}
	}
	return bytes;
}

size_t InMemoryRowsTogether(const InMemoryScan &scan, InMemoryValueReader &values, const InMemoryRow *rows, size_t most,
							uint64_t &bytes) {
	size_t count = 0;
	bytes = 0;
	for (; count < most; count++) {
		const uint64_t row = OffRowBytes(scan, values, rows[count]);
		if (count > 0 && bytes + row > codec::staging::STAGING_CHUNK_PAYLOAD_BUDGET_BYTES) {
			break;
		}
		bytes += row;
	}
	return count;
}

size_t ReserveInMemoryRows(const InMemoryScan &scan, InMemoryValueReader &values, const InMemoryRow *rows, size_t most,
						   uint64_t chunk, CallReservations &held, bool staged, std::string &what, uint64_t &asked) {
	uint64_t bytes = 0;
	size_t count = InMemoryRowsTogether(scan, values, rows, most, bytes);
	while (bytes > 0) {
		what = "a row's values stored off row";
		asked = bytes;
		try {
			if (held.TryAcquire(bytes, bytes)) {
				break;
			}
		} catch (ReservationRefused &) {
			if (count == 1 && !staged) {
				throw;	// past the whole budget alone
			}
		}
		if (count > 1) {
			count /= 2;
			bytes = 0;
			for (size_t i = 0; i < count; i++) {
				bytes += OffRowBytes(scan, values, rows[i]);
			}
			continue;
		}
		if (staged) {
			return 0;
		}
		asked = chunk + bytes;
		held.ReleaseAll();
		held.Acquire(asked, asked);
		break;
	}
	what.clear();
	asked = chunk;
	return count;
}

void StageInMemoryRows(const InMemoryScan &scan, InMemoryValueReader &reader, const InMemoryRow *rows, size_t count,
					   RecordStager &stager, const std::function<void(const std::string &)> &unread) {
	const uint8_t *values[STANDARD_VECTOR_SIZE];
	uint32_t sizes[STANDARD_VECTOR_SIZE];
	bool nulls[STANDARD_VECTOR_SIZE];
	std::vector<std::string> converted(count);
	std::vector<std::string> off_row;
	for (size_t c = 0; c < scan.Columns().size(); c++) {
		bool lost = false;
		for (size_t i = 0; i < count; i++) {
			InMemoryValue v = rows[i].layout->Value(rows[i].data, rows[i].size, c, converted[i]);
			if (v.state == InMemoryValue::State::OffRow) {
				off_row.resize(count);
				reader.Read(v.off_row_table_id, v.handle, off_row[i]);
				const auto *bytes = reinterpret_cast<const uint8_t *>(off_row[i].data());
				v.state = rows[i].layout->OffRowValue(c, bytes, off_row[i].size(), converted[i], v.data, v.size)
							  ? InMemoryValue::State::Value
							  : InMemoryValue::State::Unread;
			}
			nulls[i] = v.state != InMemoryValue::State::Value;
			lost = lost || v.state == InMemoryValue::State::Unread;
			values[i] = v.data;
			sizes[i] = v.size;
		}
		if (lost) {
			unread(scan.Columns()[c].name);
		}
		stager.StageColumnBytes(c, values, sizes, nulls, count);
		off_row.clear();
	}
	stager.CommitColumns(count);
}

void MarkReadsForACopy(ClientContext &context) {
	context.registered_state->GetOrCreate<ClientContextState>(READS_FOR_A_COPY);
}

static void SayOrRefuse(ClientContext &context, const std::string &what) {
	if (context.registered_state->Get<ClientContextState>(READS_FOR_A_COPY)) {
		throw InvalidInputException("%s: not written elsewhere as NULL", what);
	}
	DUCKDB_LOG_WARNING(context, "%s: read as NULL, the rows' other columns read", what);
}

void SayUnconvertedInMemory(ClientContext &context, const std::string &function, const std::string &table,
							const std::string &column) {
	SayOrRefuse(context, function + ": " + table + ": column " + column + ": a conversion the reader does not have");
}

void SayUnreadInMemory(ClientContext &context, const std::string &function, const std::string &table,
					   const std::string &column) {
	SayOrRefuse(context, function + ": " + table + ": column " + column +
							 " holds values that cannot be given in its type (damaged, or of a type before its ALTER)");
}

std::string InMemoryRowId(const RowVersion &version) {
	std::string rid(1, '\x04');
	for (int i = 0; i < 8; i++) {
		rid += static_cast<char>(version.first >> (8 * i) & 0xFF);
	}
	for (int i = 0; i < 4; i++) {
		rid += static_cast<char>(version.second >> (8 * i) & 0xFF);
	}
	return rid;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
