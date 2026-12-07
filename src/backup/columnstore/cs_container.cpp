#include "backup/columnstore/cs_container.hpp"

#include "backup/backup_bytes.hpp"
#include "backup/backup_lob.hpp"
#include "backup/backup_page.hpp"
#include "backup/backup_xpress.hpp"

#include <algorithm>
#include <cstring>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

namespace {

class BlobSink : public LobSink {
public:
	explicit BlobSink(size_t expected) {
		out.reserve(expected);
	}
	void Data(const uint8_t *data, size_t size) override {
		out.append(reinterpret_cast<const char *>(data), size);
	}
	std::string out;
};

uint32_t U32(const uint8_t *p) {
	return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
		   static_cast<uint32_t>(p[3]) << 24;
}

}  // namespace

BlobPageFetch StorePageFetch(const PageStore &store) {
	return [&store](const PagePointer &at, Page &out, const std::string &name) {
		store.ReadLive(at.file, at.page, out, name.c_str());
	};
}

std::string ReadBlob(const PageStore &store, uint64_t lob_unit, const std::string &data_ptr, int64_t on_disk_size,
					 const std::string &what) {
	return ReadBlob(StorePageFetch(store), lob_unit, data_ptr, on_disk_size, what);
}

std::string ReadOffRowEntry(const PageStore &store, uint64_t lob_unit, const std::string &pointer, uint32_t length,
							const std::string &what) {
	return ReadOffRowEntry(StorePageFetch(store), lob_unit, pointer, length, what);
}

std::string ReadBlob(const BlobPageFetch &fetch, uint64_t lob_unit, const std::string &data_ptr, int64_t on_disk_size,
					 const std::string &what, const LobLeavesAhead *ahead) {
	if (on_disk_size < 0 || static_cast<uint64_t>(on_disk_size) > 0x7FFFFFFFull) {
		throw FormatError("backup: " + what + " claims " + std::to_string(on_disk_size) + " bytes");
	}
	const OffRowPointer pointer =
		ParseOffRowPointer(reinterpret_cast<const uint8_t *>(data_ptr.data()), data_ptr.size(), what);
	if (pointer.form != OffRowForm::RootPointer) {
		throw FormatError("backup: " + what + "'s data_ptr is not a 16-byte root pointer");
	}
	const std::string name = "a LOB fragment of " + what;
	// Reserved up to a page's worth of fragments at most: the claimed size is the walk's bound, not yet the tree's.
	BlobSink sink(static_cast<size_t>(std::min<int64_t>(on_disk_size, 1 << 20)));
	LobUnits units;
	units.lob = lob_unit;
	LobPageFetch pages = [&](const PagePointer &at, Page &out) { fetch(at, out, name); };
	if (ahead) {
		pages = LeavesReadAhead(pages, pointer, static_cast<uint64_t>(on_disk_size), units,
								static_cast<uint64_t>(on_disk_size), what, *ahead);
	}
	WalkLob(pages, pointer, units, LobWalk::Assemble, static_cast<uint64_t>(on_disk_size), what, sink);
	if (sink.out.size() != static_cast<size_t>(on_disk_size)) {
		throw FormatError("backup: " + what + " is " + std::to_string(sink.out.size()) + " bytes, its on_disk_size " +
						  std::to_string(on_disk_size));
	}
	return std::move(sink.out);
}

std::string UnwrapBlob(const uint8_t *data, size_t size, uint64_t max_bytes, const std::string &what) {
	if (size < 4 || U32(data) != 0) {
		throw FormatError("backup: " + what + " is not a blob container (its first word is not 0)");
	}
	std::string out;
	size_t at = 4;
	while (at < size) {
		if (size - at < 8) {
			throw FormatError("backup: " + what + "'s container ends inside a frame header");
		}
		const uint32_t uncompressed = U32(data + at);
		const uint32_t compressed = U32(data + at + 4);
		at += 8;
		if (uncompressed == 0 || uncompressed > CONTAINER_FRAME_MAX || compressed == 0 || compressed > size - at) {
			throw FormatError("backup: " + what + "'s container has a frame of " + std::to_string(uncompressed) +
							  " bytes from " + std::to_string(compressed) + ", with " + std::to_string(size - at) +
							  " left");
		}
		if (out.size() + uncompressed > max_bytes) {
			throw FormatError("backup: " + what + "'s container holds more than " + std::to_string(max_bytes) +
							  " bytes");
		}
		const size_t from = out.size();
		out.resize(from + uncompressed);
		uint8_t *dst = reinterpret_cast<uint8_t *>(&out[from]);
		if (compressed == uncompressed) {
			std::memcpy(dst, data + at, uncompressed);	// a frame stored as it is
		} else {
			XpressHuffmanDecode(data + at, compressed, dst, uncompressed);
		}
		at += compressed;
	}
	return out;
}

std::string ReadOffRowEntry(const BlobPageFetch &fetch, uint64_t lob_unit, const std::string &pointer, uint32_t length,
							const std::string &what, const LobLeavesAhead *ahead) {
	// A LOB value's most (2^31 - 1, the rowstore's MAX_OFF_ROW_BYTES): a longer claim is no value's.
	if (length > 0x7FFFFFFFu) {
		throw FormatError("backup: " + what + " claims " + std::to_string(length) + " bytes, past a LOB's 2^31 - 1");
	}
	const OffRowPointer root =
		ParseOffRowPointer(reinterpret_cast<const uint8_t *>(pointer.data()), pointer.size(), what);
	if (root.form != OffRowForm::RootPointer) {
		throw FormatError("backup: " + what + "'s pointer is not a 16-byte root pointer");
	}
	// The container's most: its first word, a frame header a 64 KB frame, the value stored as it is.
	const uint64_t bound = 4 + 8 * (static_cast<uint64_t>(length) / CONTAINER_FRAME_MAX + 1) + length;
	const std::string name = "a LOB fragment of " + what;
	BlobSink sink(static_cast<size_t>(std::min<uint64_t>(bound, 1 << 20)));
	LobUnits units;
	units.lob = lob_unit;
	LobPageFetch pages = [&](const PagePointer &at, Page &out) { fetch(at, out, name); };
	if (ahead) {
		pages = LeavesReadAhead(pages, root, length, units, bound, what, *ahead);
	}
	WalkLob(pages, root, units, LobWalk::Assemble, bound, what, sink);
	// The content is the blob container (E5§3.5): a first word 0 and frames that unwrap to exactly `length`. Only
	// content that is not one, already `length` bytes, is the value as it is (E5's reading) -- tried second, so a
	// container whose frames happen to total `length` bytes is never taken for the value.
	const uint8_t *content = reinterpret_cast<const uint8_t *>(sink.out.data());
	const bool raw_length = sink.out.size() == length;
	if (sink.out.size() >= 4 && content[0] == 0 && content[1] == 0 && content[2] == 0 && content[3] == 0) {
		std::string value;
		std::string error;
		try {
			value = UnwrapBlob(content, sink.out.size(), length, what);
		} catch (FormatError &e) {
			error = e.what();
		}
		if (error.empty() && value.size() == length) {
			return value;
		}
		if (!raw_length) {
			throw FormatError(error.empty() ? "backup: " + what + " is " + std::to_string(value.size()) +
												  " bytes, its pointer says " + std::to_string(length)
											: error);
		}
	} else if (!raw_length) {
		throw FormatError("backup: " + what + " is " + std::to_string(sink.out.size()) +
						  " bytes and no blob container, its pointer says " + std::to_string(length));
	}
	return std::move(sink.out);
}

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
