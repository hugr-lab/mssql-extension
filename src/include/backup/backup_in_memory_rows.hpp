//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_in_memory_rows.hpp
//
// Spec 101 part 2 step B: a memory-optimized table's rows staged for the codec's kernels, as mssql_backup_scan and the
// change functions both do. [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_catalog_model.hpp"
#include "backup/backup_in_memory_table.hpp"
#include "backup/backup_record_stager.hpp"
#include "backup/backup_reservation.hpp"

#include <functional>
#include <string>
#include <vector>

namespace duckdb {
class ClientContext;
namespace mssql {
namespace backup {

//! The columns `ids` of `t`, in that order, as an InMemoryScan reads them. A type no memory-optimized table has is an
//! InvalidInputException naming `function`.
std::vector<InMemoryColumn> InMemoryColumnsOf(const CatalogTable &t, const std::vector<int32_t> &ids,
											  const std::string &function);

//! How many of the `most` rows at `rows` one round stages (one at least), `bytes` what their values stored off row take
//! while they are.
size_t InMemoryRowsTogether(const InMemoryScan &scan, InMemoryValueReader &values, const InMemoryRow *rows, size_t most,
							uint64_t &bytes);

//! How many of the `most` rows at `rows` the chunk takes, the bytes of their values stored off row reserved in `held`
//! (D17), which holds `chunk` for the chunk already; 0: the next chunk begins with them (`staged`: this one has rows).
//! Never waiting while holding another reservation. `what` and `asked` are what a ReservationRefused was for.
size_t ReserveInMemoryRows(const InMemoryScan &scan, InMemoryValueReader &values, const InMemoryRow *rows, size_t most,
						   uint64_t chunk, CallReservations &held, bool staged, std::string &what, uint64_t &asked);

//! `count` rows at `rows` (a vector's at most) staged into `stager`, whose columns are the scan's, a column at a time;
//! `unread` is told a column with a value that cannot be given in its type (NULL then, the row's others read).
void StageInMemoryRows(const InMemoryScan &scan, InMemoryValueReader &values, const InMemoryRow *rows, size_t count,
					   RecordStager &stager, const std::function<void(const std::string &)> &unread);
//! What marks a session whose reads of a backup are written elsewhere (mssql_backup_apply's): a value that cannot be
//! given is an error there, as a damaged page's row is, never a NULL written as the source's.
constexpr const char *READS_FOR_A_COPY = "mssql_backup_reads_for_a_copy";
void MarkReadsForACopy(ClientContext &context);
//! A column of `table` of a type before its ALTER the reader has no conversion from: a WARNING, its values read as
//! NULL; in a session so marked, an error.
void SayUnconvertedInMemory(ClientContext &context, const std::string &function, const std::string &table,
							const std::string &column);
//! The same of a column with a value that cannot be given in its type.
void SayUnreadInMemory(ClientContext &context, const std::string &function, const std::string &table,
					   const std::string &column);

//! A row's _mssql_rid: 0x04, u64 its BeginTs, u32 its sequence number in its transaction: a version's own identity.
std::string InMemoryRowId(const RowVersion &version);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
