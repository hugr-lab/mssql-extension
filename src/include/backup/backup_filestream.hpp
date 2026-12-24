//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_filestream.hpp
//
// Spec 101 (E8): the values of varbinary(max) FILESTREAM columns, a FileTable's file_stream among them. Each value
// but NULL is a file of the database's FILESTREAM container, named by the LSN that made it, 00000027-000001c8-003b, in
// a directory of its rowset's GUID and its column's. The backup carries the files in its PH6S block's tree
// (backup_mtf), in pieces; the row holds a pointer of 48 bytes with that LSN at its end (backup_lob's
// OffRowForm::File). An UPDATE writes a file of another name. Measured on 2022. DuckDB-free (D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_bytes.hpp"
#include "backup/backup_mtf.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! The FILESTREAM files a backup carries, by the LSN of their names, over those of the backup under it: a
//! differential's over its full's, a log backup's over the version before it. Keeps the streams its pieces lie in by
//! reference; read by several threads at once.
class FileStreams {
public:
	FileStreams() = default;
	//! The files under this backup's own; must outlive this.
	void SetBase(const FileStreams *base) {
		base_ = base;
	}
	//! Spec 101 E12: the files of a backup that supplies a container this one leaves out: asked for a name neither this
	//! backup nor one under it has (a name is never given to a second file). Must outlive this.
	void AddPart(const FileStreams *part) {
		parts_.push_back(part);
	}
	//! The pieces of a PH6S block of `stream`, in its order; Finish once all are added. A file carried more than once
	//! (a log backup does so) is then one whole copy, a
	//! stream's last (PutInOrder).
	void Add(const RandomAccess &stream, const std::vector<FileStreamPiece> &found);
	void Finish();

	//! The file `name` names: its length into `size`. False, `why` saying so, when neither this backup nor one under
	//! it carries it whole.
	bool Find(const FileStreamName &name, uint64_t &size, std::string &why) const;
	//! Its bytes in order, READ_BYTES at a time at most; Find first.
	void Read(const FileStreamName &name, const std::function<void(const uint8_t *, size_t)> &data) const;

	static constexpr size_t READ_BYTES = 1U << 20;

	size_t MemoryBytes() const {
		return pieces_.capacity() * sizeof(FileStreamPiece);
	}

private:
	//! Its pieces, [begin, end) of pieces_; empty when this backup has none.
	void PiecesOf(const FileStreamName &name, size_t &begin, size_t &end) const;

	std::vector<FileStreamPiece> pieces_;  // by name, then by their place in the file
	//! Whether this backup, or one under it, has pieces of `name`.
	bool Has(const FileStreamName &name) const;
	const FileStreams *base_ = nullptr;
	std::vector<const FileStreams *> parts_;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
