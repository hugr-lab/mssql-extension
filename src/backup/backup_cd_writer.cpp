#include "backup/backup_cd_writer.hpp"

#include <cstdlib>
#include <cstring>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

[[noreturn]] void Fail(const char *what, const std::string &why) {
	throw FormatError(std::string("backup: writing the CD record of ") + what + ": " + why);
}

void PutU16(std::vector<uint8_t> &out, size_t v) {
	out.push_back(static_cast<uint8_t>(v));
	out.push_back(static_cast<uint8_t>(v >> 8));
}

}  // namespace

size_t WriteCdRecord(const CdParts &parts, std::vector<uint8_t> &out, const char *what, bool pad) {
	const size_t start = out.size();
	const size_t n = parts.fields.size();
	if (n > 0x7FFF) {
		Fail(what, std::to_string(n) + " columns, past a column count's 15 bits");
	}
	if (parts.type > 7) {
		Fail(what, "record type " + std::to_string(parts.type));
	}
	size_t longs = 0;
	for (const CdField &f : parts.fields) {
		longs += f.code == CD_LONG ? 1 : 0;
	}
	// The header: bit 0 CD, bit 1 a version tag, bits 2-4 the type, bit 5 a long region (E22).
	out.push_back(
		static_cast<uint8_t>(0x01 | (parts.version_tag ? CD_VERSION_TAG : 0) | (parts.type << 2) | (longs ? 0x20 : 0)));
	if (n < 0x80) {
		out.push_back(static_cast<uint8_t>(n));
	} else {
		out.push_back(static_cast<uint8_t>(0x80 | (n >> 8)));
		out.push_back(static_cast<uint8_t>(n));
	}
	// The CD array, low nibble first; an odd count's unused high nibble is 1 (E26).
	for (size_t i = 0; i < n; i += 2) {
		const uint8_t high = i + 1 < n ? parts.fields[i + 1].code : 1;
		out.push_back(static_cast<uint8_t>((parts.fields[i].code & 0x0F) | (high << 4)));
	}
	// With more than one cluster of 30 columns, the short bytes of each full cluster but the last.
	const size_t clusters = (n + CD_CLUSTER_COLUMNS - 1) / CD_CLUSTER_COLUMNS;
	const size_t cluster_bytes = clusters > 1 ? clusters - 1 : 0;
	const size_t cluster_at = out.size();
	out.resize(out.size() + cluster_bytes, 0);
	size_t cluster_short = 0;
	for (size_t i = 0; i < n; i++) {
		const CdField &f = parts.fields[i];
		if (f.code >= 2 && f.code <= 9) {
			if (f.size != f.code - 1) {
				Fail(what, "column " + std::to_string(i + 1) + " has code " + std::to_string(f.code) + " and " +
							   std::to_string(f.size) + " bytes");
			}
			out.insert(out.end(), f.data, f.data + f.size);
			cluster_short += f.size;
		} else if (f.code == CD_SYMBOL) {
			if (f.size != 1) {
				Fail(what, "column " + std::to_string(i + 1) + " is a symbol of " + std::to_string(f.size) + " bytes");
			}
			out.push_back(f.data[0]);
			cluster_short += 1;
		} else if (f.code > CD_SYMBOL) {
			Fail(what, "column " + std::to_string(i + 1) + " has code " + std::to_string(f.code));
		}
		if ((i + 1) % CD_CLUSTER_COLUMNS == 0 && (i + 1) < n) {
			if (cluster_short > 0xFF) {
				Fail(what, "a cluster of " + std::to_string(cluster_short) + " short bytes");
			}
			out[cluster_at + i / CD_CLUSTER_COLUMNS] = static_cast<uint8_t>(cluster_short);
			cluster_short = 0;
		}
	}
	if (longs) {
		// The long region: flags (0x01, E22), the count, each value's end offset (bit 15: complex), with more than one
		// cluster the long values of each but the last, then the data.
		out.push_back(0x01);
		PutU16(out, longs);
		size_t stop = 0;
		std::vector<size_t> per_cluster(clusters, 0);
		for (size_t i = 0; i < n; i++) {
			const CdField &f = parts.fields[i];
			if (f.code != CD_LONG) {
				continue;
			}
			stop += f.size;
			if (stop > 0x7FFF) {
				Fail(what, "a long region of " + std::to_string(stop) + " bytes");
			}
			PutU16(out, stop | (f.complex ? 0x8000 : 0));
			per_cluster[i / CD_CLUSTER_COLUMNS]++;
		}
		for (size_t c = 0; c < cluster_bytes; c++) {
			out.push_back(static_cast<uint8_t>(per_cluster[c]));
		}
		for (const CdField &f : parts.fields) {
			if (f.code == CD_LONG) {
				out.insert(out.end(), f.data, f.data + f.size);
			}
		}
	}
	if (parts.back_pointer) {
		out.insert(out.end(), parts.back_pointer, parts.back_pointer + 8);
	}
	if (parts.version_tag) {
		out.insert(out.end(), parts.version_tag, parts.version_tag + CD_VERSION_TAG_BYTES);
	}
	const size_t length = out.size() - start;
	if (pad && length < 9) {
		out.resize(start + 9, 0);  // every row record takes 9 bytes (E22); what pads it is no part of it
	}
	return length;
}

namespace {

//! The parts every rewrite of `stored` keeps: its type, a forwarded record's back pointer, its version tag.
CdParts KeptParts(const CdRecord &stored) {
	CdParts parts;
	parts.type = static_cast<uint8_t>((stored.header >> 2) & 7);
	if (parts.type == CD_TYPE_FORWARDED || parts.type == CD_TYPE_GHOST_FORWARDED) {
		parts.back_pointer = stored.data + stored.back_pointer;
	}
	if (stored.header & CD_VERSION_TAG) {
		// After everything else: a tagged record is longer than the 9 bytes, so its end is the tag's.
		parts.version_tag = stored.data + stored.end - CD_VERSION_TAG_BYTES;
	}
	return parts;
}

bool IsRecordOfValues(const CdRecord &r) {
	const uint8_t type = (r.header >> 2) & 7;
	return type != CD_TYPE_STUB && type != CD_TYPE_GHOST_VERSION;
}

}  // namespace

void LoneCompressionInfo::Read(const uint8_t *data, size_t size, const char *what) {
	constexpr size_t AT = 96;
	if (size + AT > 8192) {
		Fail(what, "a compression-information record of " + std::to_string(size) + " bytes, past a page");
	}
	page_.assign(8192, 0);
	std::memcpy(page_.data() + AT, data, size);
	ReadPageCompression(page_.data(), page_.size(), page_.size(), what, info_);
	if (info_.end != AT + size) {
		Fail(what, "a compression-information record of " + std::to_string(size) + " bytes that says it holds " +
					   std::to_string(info_.end - AT));
	}
}

size_t CdRecordRowForm(const CdRecord &stored, const PageCompression *ci, std::vector<uint8_t> &out,
					   std::vector<std::vector<uint8_t>> &scratch, const char *what) {
	if (!IsRecordOfValues(stored)) {
		Fail(what, "a forwarding stub or a version ghost is no record of values");
	}
	CdParts parts = KeptParts(stored);
	const size_t n = stored.column_count;
	parts.fields.resize(n);
	if (scratch.size() < n) {
		scratch.resize(n);
	}
	const bool paged = ci && ci->present;
	for (size_t i = 0; i < n; i++) {
		const CdValue &v = stored.values[i];
		CdField &f = parts.fields[i];
		if (v.code == CD_NULL || v.code == CD_BIT_ONE || v.complex) {
			f.code = v.code;
			f.complex = v.complex;
			f.data = stored.data + v.offset;
			f.size = v.complex ? v.size : 0;
			continue;
		}
		const uint8_t *p = stored.data + v.offset;
		size_t size = v.code == CD_EMPTY ? 0 : v.size;
		bool rebuilt = false;
		if (paged) {
			// As CdRow::RebuildFromPage (spec 086 PR 2) puts it: a symbol its entry, EMPTY under an anchor the anchor's
			// value, any other value of an anchored column its prefix of the anchor and its suffix.
			const bool anchored = ci->has_anchor && i < ci->anchor.column_count && ci->anchor.values[i].code != CD_NULL;
			const CdValue *anchor = anchored ? &ci->anchor.values[i] : nullptr;
			if (anchor && (anchor->complex || anchor->code == CD_SYMBOL || anchor->code == CD_BIT_ONE)) {
				Fail(what, "column " + std::to_string(i + 1) + " has an anchor value of code " +
							   std::to_string(anchor->code));
			}
			const uint8_t *anchor_data = anchor ? ci->anchor.data + anchor->offset : nullptr;
			const size_t anchor_size = anchor && anchor->code != CD_EMPTY ? anchor->size : 0;
			if (v.code == CD_SYMBOL) {
				const size_t symbol = p[0];
				if (symbol >= ci->dictionary.size()) {
					Fail(what, "column " + std::to_string(i + 1) + " holds symbol " + std::to_string(symbol) +
								   " of a dictionary of " + std::to_string(ci->dictionary.size()));
				}
				p = ci->page + ci->dictionary[symbol].first;
				size = ci->dictionary[symbol].second;
				rebuilt = true;
			} else if (v.code == CD_EMPTY && anchor) {
				p = anchor_data;
				size = anchor_size;
				rebuilt = true;
			}
			if (anchor && v.code != CD_EMPTY) {
				if (size == 0) {
					Fail(what, "column " + std::to_string(i + 1) + " holds no prefix length beside its anchor");
				}
				size_t prefix = p[0];
				size_t skip = 1;
				if (prefix & 0x80) {
					if (size < 2) {
						Fail(what, "column " + std::to_string(i + 1) + " holds a two-byte prefix length of one byte");
					}
					prefix = ((prefix & 0x7F) << 8) | p[1];
					skip = 2;
				}
				if (prefix > anchor_size) {
					Fail(what, "column " + std::to_string(i + 1) + " holds a prefix of " + std::to_string(prefix) +
								   " bytes of an anchor value of " + std::to_string(anchor_size));
				}
				std::vector<uint8_t> &buffer = scratch[i];
				buffer.assign(anchor_data, anchor_data + prefix);
				buffer.insert(buffer.end(), p + skip, p + size);
				p = buffer.data();
				size = buffer.size();
				rebuilt = true;
			}
		} else if (v.code == CD_SYMBOL) {
			Fail(what, "column " + std::to_string(i + 1) + " holds a dictionary symbol on a page with no dictionary");
		}
		// A value the page rebuilt takes the code of its size; any other keeps its own (its bytes are as stored).
		f.code = rebuilt ? CdCodeForSize(size) : v.code;
		f.data = p;
		f.size = static_cast<uint16_t>(size);
	}
	return WriteCdRecord(parts, out, what);
}

PageEncoder::PageEncoder(const PageCompression &ci) {
	if (ci.has_anchor) {
		anchors_.resize(ci.anchor.column_count);
		for (size_t i = 0; i < ci.anchor.column_count; i++) {
			const CdValue &a = ci.anchor.values[i];
			if (a.code == CD_NULL) {
				continue;
			}
			if (a.complex || a.code == CD_SYMBOL || a.code == CD_BIT_ONE) {
				Fail("a page's anchor",
					 "column " + std::to_string(i + 1) + " has an anchor value of code " + std::to_string(a.code));
			}
			anchors_[i].present = true;
			anchors_[i].data = ci.anchor.data + a.offset;
			anchors_[i].size = a.code == CD_EMPTY ? 0 : a.size;
		}
	}
	for (size_t e = 0; e < ci.dictionary.size() && e < 0x100; e++) {
		const auto &entry = ci.dictionary[e];
		dictionary_.emplace(std::string(reinterpret_cast<const char *>(ci.page + entry.first), entry.second),
							static_cast<uint8_t>(e));
	}
}

size_t PageEncoder::Encode(const CdRecord &row_form, std::vector<uint8_t> &out, const char *what) {
	if (!IsRecordOfValues(row_form)) {
		Fail(what, "a forwarding stub or a version ghost is no record of values");
	}
	CdParts parts = KeptParts(row_form);
	const size_t n = row_form.column_count;
	parts.fields.resize(n);
	if (encoded_.size() < n) {
		encoded_.resize(n);
	}
	std::string key;
	for (size_t i = 0; i < n; i++) {
		const CdValue &v = row_form.values[i];
		CdField &f = parts.fields[i];
		if (v.code == CD_NULL || v.code == CD_BIT_ONE || v.complex) {
			f.code = v.code;
			f.complex = v.complex;
			f.data = row_form.data + v.offset;
			f.size = v.complex ? v.size : 0;
			continue;
		}
		if (v.code == CD_SYMBOL) {
			Fail(what, "column " + std::to_string(i + 1) + " is a dictionary symbol in a record in ROW form");
		}
		const uint8_t *value = row_form.data + v.offset;
		const size_t size = v.code == CD_EMPTY ? 0 : v.size;
		std::vector<uint8_t> &bytes = encoded_[i];
		bytes.clear();
		const Anchor *anchor = i < anchors_.size() && anchors_[i].present ? &anchors_[i] : nullptr;
		if (anchor) {
			if (size == anchor->size && (size == 0 || std::memcmp(value, anchor->data, size) == 0)) {
				f.code = CD_EMPTY;	// the anchor's value whole
				f.size = 0;
				continue;
			}
			size_t prefix = 0;
			const size_t most = size < anchor->size ? size : anchor->size;
			while (prefix < most && value[prefix] == anchor->data[prefix]) {
				prefix++;
			}
			if (prefix > 0x7FFF) {
				Fail(what, "column " + std::to_string(i + 1) + " shares " + std::to_string(prefix) +
							   " bytes with its anchor, past a prefix length's 15 bits");
			}
			if (prefix < 0x80) {
				bytes.push_back(static_cast<uint8_t>(prefix));
			} else {
				bytes.push_back(static_cast<uint8_t>(0x80 | (prefix >> 8)));
				bytes.push_back(static_cast<uint8_t>(prefix));
			}
			bytes.insert(bytes.end(), value + prefix, value + size);
		} else {
			bytes.assign(value, value + size);
		}
		if (!dictionary_.empty() && !bytes.empty()) {
			key.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
			auto it = dictionary_.find(key);
			if (it != dictionary_.end()) {
				bytes.assign(1, it->second);
				f.code = CD_SYMBOL;
				f.data = bytes.data();
				f.size = 1;
				continue;
			}
		}
		// A prefix-coded value takes the code of its size; a value as it is keeps its own.
		f.code = anchor ? CdCodeForSize(bytes.size()) : v.code;
		f.data = bytes.data();
		f.size = static_cast<uint16_t>(bytes.size());
	}
	return WriteCdRecord(parts, out, what);
}

void CheckCdRoundTrip(const CdRecord &stored, const PageCompression *ci, const char *what) {
	if (!IsRecordOfValues(stored)) {
		return;	 // kept whole by the render: nothing is rewritten
	}
	thread_local std::vector<uint8_t> row_bytes;
	thread_local std::vector<uint8_t> again;
	thread_local std::vector<std::vector<uint8_t>> scratch;
	thread_local CdRecord row_form;
	row_bytes.clear();
	again.clear();
	const size_t row_length = CdRecordRowForm(stored, ci, row_bytes, scratch, what);
	const std::vector<uint8_t> *written = &row_bytes;
	size_t length = row_length;
	if (ci && ci->present) {
		ReadCdBytes(row_bytes.data(), row_bytes.size(), what, row_form);
		PageEncoder encoder(*ci);
		length = encoder.Encode(row_form, again, what);
		written = &again;
	}
	// To the structural end: a record padded to 9 bytes keeps whatever its padding held (E26). The stored record's
	// end is its structural one, or the 9 bytes it is padded to.
	const bool same_length = stored.end == length || (stored.end == 9 && length < 9);
	size_t differs = same_length ? SIZE_MAX : (length < stored.end ? length : stored.end);
	for (size_t b = 0; b < length && b < stored.end; b++) {
		if ((*written)[b] != stored.data[b]) {
			differs = b;
			break;
		}
	}
	if (differs != SIZE_MAX) {
		throw FormatError(std::string("backup: the CD record of ") + what + " at offset " +
						  std::to_string(stored.offset) + " is not written back as stored (" +
						  (ci && ci->present ? "PAGE" : "ROW") + "): byte " + std::to_string(differs) + " differs (" +
						  std::to_string(length) + " bytes written, " + std::to_string(stored.end) + " stored)");
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
