//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_checkpoint.hpp
//
// Spec 101 part 2 step B (E4, E5): In-Memory OLTP's checkpoint files, as a backup carries them in its PH6S block. A
// file is a header block, then segments of chunks; a DATA file's chunks hold row records, a DELTA file's the versions
// ended. The ROOT is a stream of row records too, of the engine's own tables: every table version with its columns
// (XML) and the inventory of files. The boot page names the current root. DuckDB-free (D15).
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "backup/backup_crypto.hpp"
#include "backup/backup_mtf.hpp"
#include "backup/backup_set.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

enum class CheckpointKind : uint8_t { ROOT = 1, DATA = 2, DELTA = 3, LARGE_DATA = 4 };

//! "No checkpoint": a table version not dropped, a file still current.
constexpr uint64_t CHECKPOINT_NONE = ~static_cast<uint64_t>(0);
//! "No table": the version chain's end.
constexpr uint32_t XTP_NO_TABLE = 0xFFFFFE0B;
//! CheckpointTable::fixed_schema of the off-row table of a MAX column, whose values lie in the LARGE DATA files.
constexpr uint32_t XTP_LARGE_SCHEMA = 3;

//! A row record: a row version is identified by (begin_ts, seq). `row` lives until the next segment is read.
struct CheckpointRow {
	uint32_t xtp_id = 0;
	uint32_t seq = 0;
	uint64_t begin_ts = 0;
	const uint8_t *row = nullptr;
	size_t size = 0;
};

//! A DELTA record: the version (begin_ts, seq) ended at end_ts.
struct CheckpointDelta {
	uint64_t end_ts = 0;
	uint64_t begin_ts = 0;
	uint32_t seq = 0;
};

//! A LARGE DATA record: a piece of a value stored off row.
struct CheckpointPiece {
	uint32_t xtp_id = 0;
	uint64_t begin_ts = 0;
	uint64_t handle = 0;
	//! Where it starts in the value, and whether it is its last.
	uint32_t value_offset = 0;
	bool last = false;
	const uint8_t *data = nullptr;
	size_t size = 0;
};

//! The bytes before a chunk's own: u32 of the whole chunk's, u32 of its data's.
constexpr size_t CHECKPOINT_CHUNK_HEADER = 8;
//! A segment's, as measured.
constexpr size_t CHECKPOINT_SEGMENT_BYTES = 256U << 10;

//! The rows of `chunk`, a DATA file's chunk, and the pieces of a LARGE DATA file's.
void ForEachCheckpointRow(const uint8_t *chunk, size_t size, const std::function<void(const CheckpointRow &)> &visit);
void ForEachCheckpointPiece(const uint8_t *chunk, size_t size,
							const std::function<void(const CheckpointPiece &)> &visit);

//! `count` bytes of `file` from `offset`, from the pieces the backup carries it in, as stored.
void ReadContainerFile(const ContainerFile &file, uint64_t offset, uint8_t *dest, size_t count);
//! `count` bytes from `offset` within the chunks of the segment at `segment`, in clear.
//! Under TDE a segment past its header is one CBC run, its IV zeros, so what lies before `offset` is not read but for
//! the cipher block before it.
void ReadCheckpointChunks(const ContainerFile &file, uint64_t segment, uint64_t offset, uint8_t *dest, size_t count);
//! A backup's checkpoint files, each by its GUID as CheckpointGuid writes it.
using ContainerFiles = std::map<std::string, ContainerFile>;

//! The files of a PH6S block of `stream` added to `files`: a striped set deals a file's pieces out to its families.
void AddContainerFiles(const RandomAccess &stream, const std::vector<ContainerFile> &found, ContainerFiles &files);

//! A checkpoint file read front to back, a segment (256 KB as measured) in memory at a time.
class CheckpointReader {
public:
	//! Checks the header block; a file of another kind than `kind` is a FormatError. Keeps a reference to `file`, one
	//! AddContainerFiles gave.
	CheckpointReader(const ContainerFile &file, CheckpointKind kind);

	//! The next chunk's bytes; false at the end. An abandoned chunk (length 0) is skipped.
	bool NextChunk(const uint8_t *&data, size_t &size);
	//! Where in the file the last chunk's header lies, its bytes after it.
	uint64_t ChunkOffset() const {
		return chunk_offset_;
	}
	//! And its segment.
	uint64_t SegmentOffset() const {
		return segment_at_;
	}
	//! The next row record (ROOT, DATA); false at the end.
	bool NextRow(CheckpointRow &row);
	//! What it holds: a segment.
	uint64_t HeldBytes() const {
		return segment_.capacity() > CHECKPOINT_SEGMENT_BYTES ? segment_.capacity() : CHECKPOINT_SEGMENT_BYTES;
	}
	//! The next segment read, the rows of the one before gone; false at the end.
	bool NextSegment();
	//! The next row record of the segment NextSegment read; false at its end.
	bool NextRowInSegment(CheckpointRow &row);
	//! The next ended version (DELTA); false at the end.
	bool NextDelta(CheckpointDelta &delta);

private:
	bool NextChunkInSegment(const uint8_t *&data, size_t &size);
	bool HasRecord(bool in_segment);
	bool ReadRow(CheckpointRow &row);
	std::string Where(uint64_t offset) const;

	const ContainerFile &file_;
	std::vector<uint8_t> segment_;
	uint64_t segment_at_ = 0;
	uint64_t next_segment_;
	size_t chunk_at_ = 0;
	uint64_t chunk_offset_ = 0;
	uint32_t chunks_left_ = 0;
	const uint8_t *chunk_ = nullptr;
	size_t chunk_size_ = 0;
	size_t record_at_ = 0;
};

struct CheckpointColumn {
	std::string name;
	int32_t column_id = 0;
	//! The internal table holding its values, 0 when they are in the row.
	uint32_t off_row_table_id = 0;
	std::string type;  // HkInt, HkVarWChar, ...
	bool nullable = false;
	uint32_t precision = 0;
	uint32_t scale = 0;
	uint32_t max_length = 0;
	uint32_t collation = 0;
	//! A row of a version without this column reads its default (an ALTER ... ADD that rewrote nothing).
	bool has_default = false;
	//! The default as a row's slot holds it.
	std::string default_value;
};

struct CheckpointTable {
	uint32_t xtp_id = 0;
	uint64_t dropped = CHECKPOINT_NONE;
	uint64_t created_ts = 0;
	uint32_t next = XTP_NO_TABLE;
	uint32_t previous = XTP_NO_TABLE;
	//! The rest is a user table's; an off-row table has a fixed schema (its number) and none of it.
	uint32_t fixed_schema = 0;
	std::string name;
	std::string schema;
	int32_t object_id = 0;
	bool durable = true;
	std::vector<CheckpointColumn> columns;
};

struct CheckpointFileEntry {
	uint64_t to = CHECKPOINT_NONE;	// CHECKPOINT_NONE: current
	CheckpointKind kind = CheckpointKind::DATA;
	uint64_t lower_ts = 0;
	uint64_t upper_ts = 0;
	std::string guid;
	//! A DELTA's DATA file, and the DATA file's DELTA.
	std::string partner;
};

//! The versions of table `object_id` whose rows are the table's, the current one first: an ALTER that rewrote nothing
//! leaves the rows before it under the version before it. Empty when `tables` has no such table.
std::vector<const CheckpointTable *> VersionsOf(const std::vector<CheckpointTable> &tables, int32_t object_id);

struct CheckpointRoot {
	//! Every transaction at or below it is in the checkpoint's files; the log's later ones are not.
	uint64_t upper_ts = 0;
	std::vector<CheckpointTable> tables;
	std::vector<CheckpointFileEntry> files;

	std::vector<const CheckpointTable *> Versions(int32_t object_id) const {
		return VersionsOf(tables, object_id);
	}
};

//! 16 bytes of a GUID as SQL Server writes it: "C2476820-206A-413B-B6A0-890ED28167CD".
std::string CheckpointGuid(const uint8_t *bytes);
//! The file named by `guid` among `files`, or null.
const ContainerFile *FindCheckpointFile(const ContainerFiles &files, const std::string &guid);
//! A checkpoint file's encryption (spec 101 part 2 step B-2): whether its segments are encrypted under TDE (its first
//! says so; the server encrypts a file whole), and the DEK its header names, in a file the server wrote in clear or
//! decrypted into the backup too. A DEK or certificate changed since leaves the older files under the older one.
struct CheckpointSeal {
	bool sealed = false;
	Thumbprint thumbprint{};
	std::vector<uint8_t> wrapped;  // empty: names none
};
CheckpointSeal ReadCheckpointSeal(const ContainerFile &file);
//! The root `guid` (the boot page's), read whole. A FormatError when the backup does not carry it. Empty: a database
//! that had no memory-optimized filegroup yet, so no tables and no files, whatever the logs after it did.
CheckpointRoot ReadCheckpointRoot(const ContainerFiles &files, const std::string &guid);
//! Whether a backup whose boot page names no root is of a database that had no memory-optimized filegroup yet: `files`,
//! its containers', hold no checkpoint file (a FILESTREAM container's own may be among them). Never of SQL Server 2014,
//! which names no root where there is one, and whose log is not read for such tables: the missing root is
//! ReadCheckpointRoot's to refuse.
bool BeforeInMemory(const BackupSetHeader &set, const ContainerFiles &files);
//! `table` from its description: a user table's XML, an off-row table's fixed schema.
void ParseTableDescription(const std::string &text, CheckpointTable &table);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
