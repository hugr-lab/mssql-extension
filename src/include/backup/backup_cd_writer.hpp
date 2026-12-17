//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_cd_writer.hpp
//
// Spec 090 PR 4c (PAGE compression in recovery): the writer of a CD record and the PAGE encoder, by E22's layout
// (specs/086-backup-row-formats-and-types/measured/E22-cd-records.md) and E26's rule
// (specs/085-backup-reader-core/research/experiments/E26-compressed-log.md, "A page's encoding is a function of its
// CI").
//
// Redo keeps a PAGE-compressed page's records in ROW form (spec 090 D8 as amended for 4c): a copied record's values are
// put in their ROW form against the copy's compression information (CI) -- a dictionary symbol its entry, an anchored
// column's value its prefix of the anchor and its suffix, EMPTY under an anchor the anchor's value --, and the page is
// rendered in PAGE form again against its current CI, value by value:
// - a column with an anchor value A: V equal to A is EMPTY; otherwise the length of V's common prefix with A (one
//   byte, or two with the top bit set) followed by the rest of V;
// - a column with no anchor value: V as it is;
// - then, if those bytes equal a dictionary entry, a symbol (code 12) with the entry's index.
// NULL, bit = 1 and a complex (off-row) value are kept as they are. The record is then laid out as E22 says, the
// CD array's unused high nibble 1 (E26), its long region's flags 0x01.
// DuckDB-free (085 D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_cd_record.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! One value of a CD record as the writer lays it out: its code, and for a stored value (codes 2-10, 12) its bytes.
struct CdField {
	uint8_t code = CD_NULL;
	bool complex = false;  // a long value that is an off-row pointer (its end offset's bit 15)
	const uint8_t *data = nullptr;
	uint16_t size = 0;
};

//! A CD record's parts as the writer takes them. `type`: the header's bits 2-4 (a primary record, a ghost, a forwarded
//! record ...); a forwarding stub and a version ghost are no CD record and are not written here (their bytes are kept
//! whole). `back_pointer`: a forwarded record's 8 bytes (page, file, slot), after its data. `version_tag`: 14 bytes at
//! the end (header bit 1).
struct CdParts {
	uint8_t type = CD_TYPE_PRIMARY;
	std::vector<CdField> fields;
	const uint8_t *back_pointer = nullptr;
	const uint8_t *version_tag = nullptr;
};

//! `parts` laid out as a CD record (E22), appended to `out`; returns its structural length (what follows it to the
//! 9 bytes every row record takes is zero). `pad`: pad to those 9 bytes (a row record; not an anchor record or a
//! key element). A value that cannot be laid out -- a short code whose size is not its own, a symbol of other than
//! one byte, a long region past 0x7FFF bytes, a count past 0x7FFF -- is a FormatError naming `what`.
size_t WriteCdRecord(const CdParts &parts, std::vector<uint8_t> &out, const char *what, bool pad = true);

//! The ROW-form code of a value of `size` bytes: EMPTY for none, 2-9 for 1-8 bytes, long past 8 (E22).
inline uint8_t CdCodeForSize(size_t size) {
	return size == 0 ? CD_EMPTY : size <= 8 ? static_cast<uint8_t>(size + 1) : CD_LONG;
}

//! A page's compression information as the encoder uses it: the anchor's value of each column (or none), the
//! dictionary's entries by their bytes (the first entry of equal bytes wins).
class PageEncoder {
public:
	//! `ci` read by ReadPageCompression; the encoder points into its page, which must outlive it. A one-byte symbol
	//! names one of the first 256 entries: only those are matched.
	explicit PageEncoder(const PageCompression &ci);

	//! `row_form` -- a record in ROW form, read by ReadCdBytes -- encoded against the CI and laid out, appended to
	//! `out`; returns its structural length. A stub and a version ghost are not CD records: the caller keeps them.
	size_t Encode(const CdRecord &row_form, std::vector<uint8_t> &out, const char *what);

private:
	struct Anchor {
		bool present = false;
		const uint8_t *data = nullptr;
		size_t size = 0;
	};
	std::vector<Anchor> anchors_;
	std::unordered_map<std::string, uint8_t> dictionary_;
	std::vector<std::vector<uint8_t>> encoded_;	 // each value's PAGE bytes, kept until the record is laid out
};

//! A compression-information record held apart from its page (a page's state under recovery, a COMPRESSION_INFO's
//! payload; spec 090 PR 4c): laid at offset 96 of a page of its own and read by ReadPageCompression, so the decoder and
//! the encoder take it as they take a page's. Not copyable: its PageCompression points into its page.
class LoneCompressionInfo {
public:
	LoneCompressionInfo() = default;
	LoneCompressionInfo(const LoneCompressionInfo &) = delete;
	LoneCompressionInfo &operator=(const LoneCompressionInfo &) = delete;

	//! `size` bytes at `data`, a CI whole: a FormatError naming `what` when it does not read, or its own size is not
	//! `size`.
	void Read(const uint8_t *data, size_t size, const char *what);
	const PageCompression &Info() const {
		return info_;
	}

private:
	std::vector<uint8_t> page_;
	PageCompression info_;
};

//! `stored` -- a record of a PAGE page whose CI is `ci` (`ci.present`), or of a page with none -- in ROW form,
//! appended to `out`; returns its structural length. Each value as the anchor and the dictionary make it (spec 086
//! PR 2's RebuildFromPage); a value the page rebuilt takes the code of its size, any other keeps its own. `scratch`
//! holds the rebuilt values until the record is written.
size_t CdRecordRowForm(const CdRecord &stored, const PageCompression *ci, std::vector<uint8_t> &out,
					   std::vector<std::vector<uint8_t>> &scratch, const char *what);

//! Test-only (spec 090 PR 4c, MSSQL_TEST_BACKUP_CD_ROUNDTRIP=1): a CD record read from a page is put in ROW form,
//! encoded back against its page's CI (when it has one), and compared with its stored bytes to its structural end
//! (E26's prototype check). A difference is a FormatError naming the record and the first byte that differs.
inline bool CdRoundTripChecked() {
	static const bool on = [] {
		const char *v = std::getenv("MSSQL_TEST_BACKUP_CD_ROUNDTRIP");
		return v && *v && std::strcmp(v, "0") != 0;
	}();
	return on;
}
void CheckCdRoundTrip(const CdRecord &stored, const PageCompression *ci, const char *what);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
