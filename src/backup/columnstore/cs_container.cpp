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

std::string ReadBlob(const PageStore &store, uint64_t lob_unit, const std::string &data_ptr, int64_t on_disk_size,
					 const std::string &what) {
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
	WalkLob([&](const PagePointer &at, Page &out) { store.ReadLive(at.file, at.page, out, name.c_str()); }, pointer,
			units, LobWalk::Assemble, static_cast<uint64_t>(on_disk_size), what, sink);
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

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
