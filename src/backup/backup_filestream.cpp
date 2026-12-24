#include "backup/backup_filestream.hpp"

#include <algorithm>

namespace duckdb {
namespace mssql {
namespace backup {

void FileStreams::Add(const RandomAccess &stream, const std::vector<FileStreamPiece> &found) {
	for (auto piece : found) {
		piece.stream = &stream;
		pieces_.push_back(piece);
	}
}

using Pieces = std::vector<FileStreamPiece>;

//! Whether [begin, end), by their place in the file, are one file's from its first byte to its last.
static bool IsWhole(Pieces::const_iterator begin, Pieces::const_iterator end) {
	uint64_t at = 0;
	for (auto i = begin; i != end; ++i) {
		if (i->file_offset != at || i->size != begin->size || i->path_hash != begin->path_hash) {
			return false;
		}
		at += i->length;
	}
	return begin != end && at == begin->size;
}

//! `group`, the pieces of one name in the order they were added, stream by stream: by their place in the file; where
//! one path is carried more than once, those of one whole copy. A stream's pieces of a copy come one after another,
//! from the file's first byte. Of copies of two sizes a stream's last says the file's; streams that disagree leave it
//! unread, as nothing says which is the later.
static void PutInOrder(Pieces &group) {
	const Pieces carried = group;
	auto by_offset = [](const FileStreamPiece &a, const FileStreamPiece &b) { return a.file_offset < b.file_offset; };
	std::stable_sort(group.begin(), group.end(), by_offset);
	if (IsWhole(group.begin(), group.end())) {
		return;
	}
	const uint64_t size = carried.back().size;
	for (size_t i = 0; i < carried.size(); i++) {
		const bool last_of_stream = i + 1 == carried.size() || carried[i + 1].stream != carried[i].stream;
		if (carried[i].path_hash != carried[0].path_hash || (last_of_stream && carried[i].size != size)) {
			return;
		}
	}
	for (auto end = carried.end(); end != carried.begin();) {
		auto begin = end - 1;
		while (begin != carried.begin() && begin->file_offset != 0 && (begin - 1)->stream == begin->stream) {
			--begin;
		}
		if (begin->size == size && IsWhole(begin, end)) {
			group.assign(begin, end);
			return;
		}
		end = begin;
	}
	// No stream has a whole copy: the pieces of all of them, each place once.
	Pieces once;
	for (auto &piece : group) {
		if (piece.size != size) {
			continue;
		}
		if (!once.empty() && once.back().file_offset == piece.file_offset && once.back().length == piece.length) {
			once.back() = piece;
		} else {
			once.push_back(piece);
		}
	}
	if (IsWhole(once.begin(), once.end())) {
		group.swap(once);
	}
}

void FileStreams::Finish() {
	std::stable_sort(pieces_.begin(), pieces_.end(),
					 [](const FileStreamPiece &a, const FileStreamPiece &b) { return a.name < b.name; });
	size_t kept = 0;
	Pieces group;
	for (size_t begin = 0, end; begin < pieces_.size(); begin = end) {
		for (end = begin + 1; end < pieces_.size() && pieces_[end].name == pieces_[begin].name; end++) {
		}
		if (end - begin == 1) {
			pieces_[kept++] = pieces_[begin];
			continue;
		}
		group.assign(pieces_.begin() + static_cast<std::ptrdiff_t>(begin),
					 pieces_.begin() + static_cast<std::ptrdiff_t>(end));
		PutInOrder(group);
		for (auto &piece : group) {
			pieces_[kept++] = piece;
		}
	}
	pieces_.resize(kept);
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

bool FileStreams::Has(const FileStreamName &name) const {
	size_t begin, end;
	PiecesOf(name, begin, end);
	return begin != end || (base_ && base_->Has(name));
}

bool FileStreams::Find(const FileStreamName &name, uint64_t &size, std::string &why) const {
	size_t begin, end;
	PiecesOf(name, begin, end);
	if (begin == end) {
		for (const auto *part : parts_) {
			if (!(base_ && base_->Has(name)) && part->Has(name)) {
				return part->Find(name, size, why);
			}
		}
		if (base_) {
			return base_->Find(name, size, why);
		}
		why = "the backup does not carry its FILESTREAM file " + name.Text();
		return false;
	}
	size = pieces_[begin].size;
	for (size_t i = begin + 1; i < end; i++) {
		// Two empty ones are the same value, whichever is its.
		if (pieces_[i].path_hash != pieces_[begin].path_hash && (size != 0 || pieces_[i].size != 0)) {
			why = "the backup carries two files named " + name.Text() + ", its FILESTREAM file among them";
			return false;
		}
	}
	uint64_t at = 0;
	for (size_t i = begin; i < end; i++) {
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
	if (begin == end) {
		for (const auto *part : parts_) {
			if (!(base_ && base_->Has(name)) && part->Has(name)) {
				part->Read(name, data);
				return;
			}
		}
	}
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
