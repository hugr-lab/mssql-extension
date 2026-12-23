//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_deflate.hpp
//
// Spec 101 part 3 (E9): the blocks of a backup compressed WITH (ALGORITHM = QAT_DEFLATE). Each block's payload is a
// gzip member as Intel's QATzip frames it (an extra field 'QZ' with both sizes), its CRC-32 and size checked by the
// decoder. libdeflate from vcpkg, statically linked, as zstd is (vcpkg.json's notes). DuckDB-free (D15).
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>

namespace duckdb {
namespace mssql {
namespace backup {

//! Decodes the gzip members `input` is -- one in every block measured; QATzip cuts an input past its buffer into
//! several -- into exactly `output_size` bytes at `output`, or throws.
void GzipDecode(const uint8_t *input, size_t input_size, uint8_t *output, size_t output_size);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
