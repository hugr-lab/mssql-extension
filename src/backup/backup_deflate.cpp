#include "backup/backup_deflate.hpp"

#include <libdeflate.h>

#include <string>

#include "backup/backup_bytes.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

//! One decompressor per thread, as ZstdDecode's context.
struct ThreadDecompressor {
	libdeflate_decompressor *decompressor = nullptr;
	ThreadDecompressor() {}
	~ThreadDecompressor() {
		libdeflate_free_decompressor(decompressor);
	}
	ThreadDecompressor(const ThreadDecompressor &) = delete;
	ThreadDecompressor &operator=(const ThreadDecompressor &) = delete;
};

[[noreturn]] void Fail(const std::string &what) {
	throw FormatError("QAT_DEFLATE block: " + what);
}

}  // namespace

void GzipDecode(const uint8_t *input, size_t input_size, uint8_t *output, size_t output_size) {
	static thread_local ThreadDecompressor thread;
	if (!thread.decompressor) {
		// Created on first use, and again after a failed creation.
		thread.decompressor = libdeflate_alloc_decompressor();
		if (!thread.decompressor) {
			Fail("no decompressor (out of memory)");
		}
	}
	size_t at = 0;
	size_t written = 0;
	// Every member takes bytes of the input (its header and trailer at least), so the loop ends.
	do {
		size_t used = 0;
		size_t made = 0;
		const libdeflate_result result = libdeflate_gzip_decompress_ex(
			thread.decompressor, input + at, input_size - at, output + written, output_size - written, &used, &made);
		if (result == LIBDEFLATE_INSUFFICIENT_SPACE) {
			Fail("its gzip data decodes to more than the block's " + std::to_string(output_size) + " bytes");
		}
		if (result != LIBDEFLATE_SUCCESS || used == 0) {
			Fail("no valid gzip member at byte " + std::to_string(at) + " of " + std::to_string(input_size));
		}
		at += used;
		written += made;
	} while (at < input_size);
	if (written != output_size) {
		Fail("its gzip data decodes to " + std::to_string(written) + " bytes, not the block's " +
			 std::to_string(output_size));
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
