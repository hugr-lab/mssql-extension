//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_gam.hpp
//
// Spec 085 § Rules, allocation: a GAM page's place and layout, in one place for the readers of it -- AllocationMap
// (which pages are live), PageIndex (what a pass copied), the IAM chains and recovery (review of #884). An interval is
// 511,232 pages; its GAM is page 2 of the first one and the first page of every later one (E17), a 7,988-byte bitmap at
// 194, bit i (LSB first) for the interval's extent i, 1 = free. DuckDB-free (D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_bytes.hpp"
#include "backup/backup_page.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

static constexpr uint32_t GAM_INTERVAL_PAGES = 511232;
static constexpr uint32_t GAM_INTERVAL_EXTENTS = GAM_INTERVAL_PAGES / PAGES_PER_EXTENT;
static constexpr size_t GAM_BITMAP_AT = 194;
static constexpr size_t GAM_BITMAP_BYTES = 7988;
static constexpr uint8_t PAGE_TYPE_GAM = 8;

//! The GAM page of GAM interval `interval` of a file.
inline uint32_t GamPageOf(uint32_t interval) {
	return interval == 0 ? 2 : interval * GAM_INTERVAL_PAGES;
}

//! The GAM's place in the first extent of the interval that starts at extent `first_extent`.
inline uint32_t GamUnitOf(uint32_t first_extent) {
	return GamPageOf(first_extent / GAM_INTERVAL_EXTENTS) % PAGES_PER_EXTENT;
}

//! Whether a GAM's bitmap marks extent `within` of its interval free.
inline bool GamMarksFree(const uint8_t *bitmap, uint32_t within) {
	return ((bitmap[within / 8] >> (within % 8)) & 1) != 0;
}

//! `bytes`, the copy of allocation page (file, page), checked: a page, that page, of m_type `type`; a FormatError
//! otherwise.
inline void CheckAllocationPage(const std::vector<uint8_t> &bytes, uint16_t file, uint32_t page, uint8_t type,
								const char *what) {
	ByteReader r(bytes.data(), bytes.size(), what, 0);
	const auto name = [&]() { return std::to_string(file) + ":" + std::to_string(page); };
	if (r.U8(0) != 1 || r.U32(32) != page || r.U16(36) != file) {
		throw FormatError("backup: " + std::string(what) + " (page " + name() + ") is not that page");
	}
	// The page is where the format puts this allocation page: if it is of another type, the format's
	// arithmetic does not hold here (as a later interval's +2 / +3 did not, E17).
	if (r.U8(1) != type) {
		throw FormatError("backup: " + std::string(what) + " (page " + name() + ") is a page of type " +
						  std::to_string(r.U8(1)) + ", not " + std::to_string(type));
	}
}

//! The bitmap of `bytes`, the copy of GAM page (file, page), checked as CheckAllocationPage does.
inline std::vector<uint8_t> GamBitmapOf(const std::vector<uint8_t> &bytes, uint16_t file, uint32_t page) {
	CheckAllocationPage(bytes, file, page, PAGE_TYPE_GAM, "a GAM page");
	const uint8_t *b = ByteReader(bytes.data(), bytes.size(), "a GAM page", 0).Bytes(GAM_BITMAP_AT, GAM_BITMAP_BYTES);
	return std::vector<uint8_t>(b, b + GAM_BITMAP_BYTES);
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
