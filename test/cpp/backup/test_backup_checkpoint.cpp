// Spec 101 part 2 step B: In-Memory OLTP's checkpoint files (backup_checkpoint) over the committed fixture
// (test/data/backup/in_memory, SQL Server 2025): the PH6S tree's files, the root the boot page names, the live rows of
// each table's versions; then the same image damaged, each damage refused by name.

#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_checkpoint.hpp"
#include "backup/backup_crypto.hpp"

using namespace duckdb::mssql::backup;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

using Image = std::vector<uint8_t>;

//! The boot page's root GUID: page 1:9's (m_type 13), at its byte 1652 (E4).
std::string RootOf(const Image &image) {
	for (size_t at = 0; at + 8192 <= image.size(); at += 512) {
		if (image[at] == 1 && image[at + 1] == 13 && image[at + 2] == 0 && image[at + 3] == 0) {
			return CheckpointGuid(&image[at + 1652]);
		}
	}
	return "";
}

struct Read {
	CheckpointRoot root;
	ContainerFiles files;
	std::set<std::pair<uint64_t, uint32_t>> ended;
	std::vector<std::pair<uint32_t, std::pair<uint64_t, uint32_t>>> versions;

	size_t Live(const char *name) const {
		size_t rows = 0;
		for (const auto &table : root.tables) {
			if (table.name != name || table.next != XTP_NO_TABLE) {
				continue;
			}
			for (const auto *version : root.Versions(table.object_id)) {
				for (const auto &v : versions) {
					rows += v.first == version->xtp_id && ended.count(v.second) == 0;
				}
			}
		}
		return rows;
	}
	const CheckpointColumn *Column(const char *table, const char *column) const {
		for (const auto &t : root.tables) {
			for (const auto &c : t.columns) {
				if (t.name == table && c.name == column) {
					return &c;
				}
			}
		}
		return nullptr;
	}
};

Read ReadAll(const Image &image) {
	MemoryAccess file("in_memory.bak", image.data(), image.size());
	Read read;
	const auto layout = WalkMtf(file);
	const auto *block = layout.Find("PH6S");
	if (!block) {
		throw FormatError("no PH6S block");
	}
	AddContainerFiles(file, block->container_files, read.files);
	read.root = ReadCheckpointRoot(read.files, RootOf(image));
	for (const auto &entry : read.root.files) {
		if (entry.to != CHECKPOINT_NONE ||
			(entry.kind != CheckpointKind::DATA && entry.kind != CheckpointKind::DELTA)) {
			continue;
		}
		const auto *current = FindCheckpointFile(read.files, entry.guid);
		if (!current) {
			throw FormatError("no file " + entry.guid);
		}
		CheckpointReader reader(*current, entry.kind);
		CheckpointRow row;
		CheckpointDelta delta;
		if (entry.kind == CheckpointKind::DATA) {
			while (reader.NextRow(row)) {
				read.versions.emplace_back(row.xtp_id, std::make_pair(row.begin_ts, row.seq));
			}
		} else {
			while (reader.NextDelta(delta)) {
				read.ended.emplace(delta.begin_ts, delta.seq);
			}
		}
	}
	return read;
}

std::string ErrorOf(const Image &image) {
	try {
		ReadAll(image);
	} catch (FormatError &e) {
		return e.what();
	}
	return "";
}

bool Has(const std::string &text, const char *part) {
	return text.find(part) != std::string::npos;
}

std::vector<uint8_t> FileBytes(const std::string &path) {
	std::ifstream in(path, std::ios::binary);
	return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

//! Files encrypted under TDE (step B-2): each chunk alone (ReadCheckpointChunks) is the chunk its whole segment gives.
void Sealed() {
	const std::string dir = "test/data/backup/in_memory_tde/";
	const Image image = FileBytes(dir + "in_memory_tde_rotated.bak");
	const MemoryAccess stream("rotated", image.data(), image.size());
	const MtfLayout layout = WalkMtf(stream);
	ContainerFiles files;
	for (const auto &block : layout.blocks) {
		AddContainerFiles(stream, block.container_files, files);
	}
	std::vector<PrivateKey> keys;
	for (const char *name : {"sample_tde_cert.pvk", "sample_enc_cert.pvk"}) {
		keys.push_back(ReadPrivateKey(FileBytes(dir + name), "test-only sample key 087!", "pvk"));
	}
	std::set<std::string> deks;
	std::set<int> openers;
	size_t sealed = 0, chunks = 0, same = 0;
	for (auto &entry : files) {
		ContainerFile &file = entry.second;
		const CheckpointSeal seal = ReadCheckpointSeal(file);
		if (!seal.sealed) {
			continue;
		}
		sealed++;
		for (size_t k = 0; k < keys.size() && !file.key; k++) {
			try {
				auto key = std::make_shared<ContentKey>(
					UnwrapContentKey(keys[k], seal.wrapped.data(), seal.wrapped.size(), "a DEK"));
				deks.insert(std::string(key->key.data(), key->key.data() + key->key.size()));
				file.key = std::move(key);
				openers.insert(static_cast<int>(k));
			} catch (FormatError &) {
			}
		}
		uint8_t kind = 0;
		ReadContainerFile(file, 48, &kind, 1);
		CheckpointReader reader(file, static_cast<CheckpointKind>(kind));
		const uint8_t *data = nullptr;
		size_t size = 0;
		while (reader.NextChunk(data, size)) {
			std::vector<uint8_t> alone(size + CHECKPOINT_CHUNK_HEADER);
			ReadCheckpointChunks(file, reader.SegmentOffset(), reader.ChunkOffset(), alone.data(), alone.size());
			chunks++;
			same += std::memcmp(alone.data() + CHECKPOINT_CHUNK_HEADER, data, size) == 0;
		}
	}
	std::cout << "  (" << sealed << " encrypted files, " << chunks << " chunks)" << std::endl;
	Check(sealed > 3 && chunks > sealed && same == chunks, "a chunk decrypted alone is its segment's");
	Check(deks.size() == 2 && openers.size() == 2, "files under two DEKs and two certificates");
}

}  // namespace

int main() {
	std::cout << "In-Memory OLTP checkpoint files (spec 101 part 2)" << std::endl;
	std::ifstream in("test/data/backup/in_memory/in_memory_full.bak", std::ios::binary);
	const Image image((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	Check(!image.empty(), "the fixture is there");
	if (image.empty()) {
		return 1;
	}
	const auto read = ReadAll(image);
	Check(read.root.upper_ts > 0, "the root's own entry gives its upper TS");
	Check(read.Live("m_rows") == 401 && read.Live("m_hash") == 300 && read.Live("m_schema_only") == 0,
		  "live rows: m_rows " + std::to_string(read.Live("m_rows")) + ", m_hash " +
			  std::to_string(read.Live("m_hash")) + ", m_schema_only " + std::to_string(read.Live("m_schema_only")));
	const auto *d = read.Column("m_rows", "d");
	const auto *doc = read.Column("m_rows", "doc");
	const auto *nv = read.Column("m_rows", "nv");
	const auto *id = read.Column("m_rows", "id");
	Check(d && d->precision == 18 && d->scale == 4 && d->nullable && d->off_row_table_id == 0, "d decimal(18, 4) NULL");
	Check(doc && doc->off_row_table_id != 0, "doc nvarchar(max): an off-row table");
	Check(nv && nv->type == "HkVarWChar" && nv->max_length == 40, "nv nvarchar(20)");
	Check(id && !id->nullable && id->column_id == 1 && !id->has_default, "id int NOT NULL");
	bool durable = true;
	for (const auto &table : read.root.tables) {
		durable = table.name == "m_schema_only" ? durable && !table.durable : durable && table.durable;
	}
	Check(durable, "only m_schema_only is not durable");

	const auto root = RootOf(image);
	const auto *file = FindCheckpointFile(read.files, root);
	std::cout << "  (the root: " << file->pieces.size() << " pieces, " << file->size << " bytes)" << std::endl;
	// `value` at the root file's byte `offset`, in whichever piece holds it.
	auto damaged = [&](size_t offset, uint8_t value) {
		Image copy(image);
		for (const auto &piece : file->pieces) {
			if (offset >= piece.file_offset && offset - piece.file_offset < piece.length) {
				copy[static_cast<size_t>(piece.data_offset + offset - piece.file_offset)] = value;
			}
		}
		return ErrorOf(copy);
	};
	Check(Has(damaged(40, 'X'), "not a checkpoint file's header"), "a header without CKPT is refused");
	Check(Has(damaged(48, 2), "of kind 2, not 1"), "a root of another kind is refused");
	Check(Has(damaged(4096, 0x77), "no valid segment"), "a segment of an unknown magic is refused");
	Check(Has(damaged(4096 + 7, 0x7F), "no valid segment"), "a segment past its file is refused");
	Check(Has(damaged(4096 + 28, 2), "encrypted under TDE"), "a sealed segment is named");
	Check(Has(damaged(4096 + 32 + 3, 0x7F), "does not fit its segment"), "a chunk past its segment is refused");
	Check(!damaged(4096 + 40 + 3, 0x7F).empty(), "a row record past its chunk is refused");
	{
		std::string error;
		try {
			ReadCheckpointRoot({}, root);
		} catch (FormatError &e) {
			error = e.what();
		}
		Check(Has(error, "which the backup does not carry"), "a root the backup lacks is named");
		try {
			ReadCheckpointRoot({}, "00000000-0000-0000-0000-000000000000");
		} catch (FormatError &e) {
			error = e.what();
		}
		Check(Has(error, "names no In-Memory OLTP root"), "a boot page with no root (SQL Server 2014) is said");
		// No root, and which backups are of a database with no memory-optimized filegroup yet (spec 101 E16).
		BackupSetHeader set;
		DatabaseFile f;
		f.type = 'D';
		set.files.push_back(f);
		set.software_major = 12;
		Check(!BeforeInMemory(set, {}), "SQL Server 2014: its boot page names no root, whatever the database has");
		set.software_major = 13;
		Check(BeforeInMemory(set, {}), "no container and no checkpoint file: none yet");
		f.type = 'S';
		set.files.push_back(f);
		Check(BeforeInMemory(set, {}), "a later version's container with none (FILESTREAM's)");
		ContainerFiles files;
		files["a"].path = "/filestream.hdr";
		Check(BeforeInMemory(set, files), "a FILESTREAM container's own file is no checkpoint file");
		files["b"].path = "/$HKv2/{b}.hkckp";
		Check(!BeforeInMemory(set, files), "a checkpoint file and no root: refused, not empty");
	}
	Sealed();
	std::cout << (failures ? "FAILED" : "passed") << std::endl;
	return failures ? 1 : 0;
}
