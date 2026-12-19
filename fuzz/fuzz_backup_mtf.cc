// Fuzz harness: a SQL Server backup's MTF layer (spec 085 tasks 3 and 9).
//
// A .bak is untrusted input (spec 085 § Security). The bytes are a plain family file: the strict
// MTF walk (descriptor blocks, checksums, streams to their SPAD), the backup set's header fields
// (TAPE / SSET / VOLB / the trailer's SCIN, SFGI and SFIN records), and the TAPE-only walk a
// compressed container's media label takes, and (spec 101) a set of a file of several, placed by the filemark
// list of its last block, and its SSET's identity read where it is placed. Every malformed input must end in a
// FormatError;
// any sanitizer report, signal or other exception is a real bug.

#include <cstddef>
#include <cstdint>

#include "backup/backup_bytes.hpp"
#include "backup/backup_mtf.hpp"
#include "backup/backup_set.hpp"

using namespace duckdb::mssql::backup;

static volatile size_t g_sink = 0;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	MemoryAccess file("fuzz.bak", data, size);
	try {
		auto layout = WalkMtf(file);
		auto set = ReadBackupSet(file, layout);
		g_sink += set.files.size() + set.backup_size + set.database_name.size();
	} catch (FormatError &) {
	}
	try {
		auto tape = WalkMtfTape(file);
		BackupSetHeader set;
		ReadMediaFields(file, tape, set);
		g_sink += set.family_count;
	} catch (FormatError &) {
	}
	try {
		auto layout = WalkMtfDataSet(file, 4096);
		g_sink += layout.blocks.size();
	} catch (FormatError &) {
	}
	// Spec 101: a file of several backup sets -- the filemark list of its last block, read whatever it says, and a
	// later set walked alone from it (the first and a second, the input's own count past them refused).
	for (uint32_t position = 1; position <= 3; position++) {
		try {
			uint32_t sets = 0;
			auto layout = WalkMtfSet(file, position, &sets);
			auto set = ReadBackupSet(file, layout);
			g_sink += sets + set.backup_size;
		} catch (FormatError &) {
		}
	}
	// The review of #815, (4): the sets located once, and each one's SSET read where they place it -- the identity a
	// refresh checks a set read before by.
	try {
		const auto located = LocateMtfFileSets(file);
		for (uint32_t position = 1; position <= 3; position++) {
			try {
				const auto sset = SsetHeaderOf(file, located, position);
				Guid guid;
				uint32_t number = 0;
				if (ReadSsetIdentity(sset.data(), sset.size(), guid, number)) {
					g_sink += number + guid.bytes[0];
				}
			} catch (FormatError &) {
			}
		}
	} catch (FormatError &) {
	}
	for (const uint32_t block : {512u, 4096u}) {
		try {
			const auto sets = LocateMtfSets(file, block, {block, 2 * static_cast<uint64_t>(block)});
			for (const auto &b : sets) {
				g_sink += b.before + b.tail + b.close;
			}
		} catch (FormatError &) {
		}
	}
	return 0;
}
