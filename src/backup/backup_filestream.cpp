#include "backup/backup_filestream.hpp"

#include <algorithm>

namespace duckdb {
namespace mssql {
namespace backup {

void FileStreams::Add(const RandomAccess &stream, const std::vector<FileStreamPiece> &found) {
	pieces_.reserve(pieces_.size() + found.size());
	for (auto piece : found) {
		piece.stream = &stream;
		pieces_.push_back(piece);
	}
}

void FileStreams::Finish() {
	std::sort(pieces_.begin(), pieces_.end(), [](const FileStreamPiece &a, const FileStreamPiece &b) {
		return a.name == b.name ? a.file_offset < b.file_offset : a.name < b.name;
	});
}

void FileStreams::PiecesOf(const FileStreamName &name, size_t &begin, size_t &end) const {
	const auto first =
		std::lower_bound(pieces_.begin(), pieces_.end(), name,
						 [](const FileStreamPiece &piece, const FileStreamName &n) { return piece.name < n; });
	begin = end = static_cast<size_t>(first - pieces_.begin());
	while (end < pieces_.size() && pieces_[end].name == name) {
		end++;
	}
}

bool FileStreams::Find(const FileStreamName &name, uint64_t &size, std::string &why) const {
	size_t begin, end;
	PiecesOf(name, begin, end);
	if (begin == end) {
		if (base_) {
			return base_->Find(name, size, why);
		}
		why = "the backup does not carry its FILESTREAM file " + name.Text();
		return false;
	}
	size = pieces_[begin].size;
	uint64_t at = 0;
	for (size_t i = begin; i < end; i++) {
		if (i > begin && pieces_[i].file_offset < at) {
			why = "the backup carries two files named " + name.Text() + ", its FILESTREAM file among them";
			return false;
		}
		if (pieces_[i].file_offset != at || pieces_[i].size != size) {
			why = "the backup does not carry its FILESTREAM file " + name.Text() + " in one run of pieces (byte " +
				  std::to_string(at) + ")";
			return false;
		}
		at += pieces_[i].length;
	}
	if (at != size) {
		why = "the backup carries " + std::to_string(at) + " bytes of its FILESTREAM file " + name.Text() + ", not " +
			  std::to_string(size);
		return false;
	}
	return true;
}

void FileStreams::Read(const FileStreamName &name, const std::function<void(const uint8_t *, size_t)> &data) const {
	size_t begin, end;
	PiecesOf(name, begin, end);
	if (begin == end && base_) {
		base_->Read(name, data);
		return;
	}
	std::vector<uint8_t> block;
	for (size_t i = begin; i < end; i++) {
		const FileStreamPiece &piece = pieces_[i];
		for (uint64_t at = 0; at < piece.length;) {
			const size_t take = static_cast<size_t>(std::min<uint64_t>(piece.length - at, READ_BYTES));
			if (block.size() < take) {
				block.resize(take);
			}
			piece.stream->ReadAt(piece.data_offset + at, block.data(), take);
			data(block.data(), take);
			at += take;
		}
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
