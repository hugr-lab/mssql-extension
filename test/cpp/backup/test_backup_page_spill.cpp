// Spec 090 D11 step 1.5b: the recovered pages' store (SpilledPages, RecoverySpill) over a real DuckDB buffer manager,
// with a memory limit below what is put and a temporary directory, so its blocks are evicted and pinned back (review of
// step 1.5b: the unit tests' spill was a map). DuckDB's own; no backup read.

#include <cstdio>
#include <iostream>
#include <string>
#include <vector>

#include "backup/backup_page_spill.hpp"
#include "duckdb.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/storage/buffer_manager.hpp"

using namespace duckdb;
using namespace duckdb::mssql::backup;

static int failures = 0;

static void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	failures += ok ? 0 : 1;
}

// `size` bytes for key `key`, version `v`: every byte telling them apart.
static std::vector<uint8_t> Bytes(uint64_t key, uint32_t v, size_t size) {
	std::vector<uint8_t> b(size);
	for (size_t i = 0; i < size; i++) {
		b[i] = static_cast<uint8_t>((key * 131 + v * 17 + i * 7) & 0xff);
	}
	return b;
}

int main() {
	const std::string temp = "build/test/page_spill_tmp";
	std::remove(temp.c_str());
	DuckDB db(nullptr);
	Connection con(db);
	con.Query("SET memory_limit = '24MB'");
	con.Query("SET temp_directory = '" + temp + "'");
	BufferManager &buffers = BufferManager::GetBufferManager(*con.context);

	std::cout << "SpilledPages: past the memory limit, evicted to the temporary directory and read back" << std::endl;
	{
		SpilledPages pages(buffers);
		constexpr uint64_t COUNT = 8000;  // 64 MB of 8 KB pages, under a 24 MB limit
		for (uint64_t k = 0; k < COUNT; k++) {
			const auto b = Bytes(k, 0, 8192);
			pages.Put(k, b.data(), b.size());
		}
		pages.Seal();
		bool same = true;
		std::vector<uint8_t> out;
		for (uint64_t k = 0; k < COUNT && same; k++) {
			same = pages.Get(k, out) && out == Bytes(k, 0, 8192);
		}
		Check(same, "every page read back as it was put");
		auto temp_bytes = con.Query("SELECT max(temporary_storage_bytes) FROM duckdb_memory()");
		auto chunk = temp_bytes->HasError() ? nullptr : temp_bytes->Fetch();
		Check(chunk && chunk->size() == 1 && chunk->GetValue(0, 0).GetValue<int64_t>() > 0,
			  "its blocks went to the temporary directory");
		Check(!pages.Get(COUNT + 1, out), "a page never put: none");
		const auto big = Bytes(7, 1, 3 * buffers.GetBlockSize());
		SpilledPages large(buffers);
		large.Put(7, big.data(), big.size());
		large.Seal();
		Check(large.Get(7, out) && out == big, "a value past one block: a block of its own, read back");
	}

	std::cout << "RecoverySpill: records kept by bucket past the memory limit, read back once in their order"
			  << std::endl;
	{
		RecoverySpill spill(buffers, buffers.GetMaxMemory(), 64ull << 20);
		const size_t buckets = spill.Buckets();
		Check(buckets >= 4, "buckets for 64 MB of records: " + std::to_string(buckets));
		std::vector<std::vector<uint8_t>> expected(buckets);
		for (uint64_t k = 0; k < 6000; k++) {  // ~60 MB of entries of 10 KB
			const auto b = Bytes(k, 2, 10000);
			const size_t bucket = k % buckets;
			spill.Keep(bucket, b.data(), b.size());
			expected[bucket].insert(expected[bucket].end(), b.begin(), b.end());
		}
		bool same = true;
		std::vector<uint8_t> out;
		const auto into = [&out](const uint8_t *data, size_t size) { out.insert(out.end(), data, data + size); };
		for (size_t bucket = 0; bucket < buckets && same; bucket++) {
			out.clear();
			spill.Read(bucket, into);
			same = out == expected[bucket];
		}
		Check(same, "every bucket streamed back in the order kept");
		out.clear();
		spill.Read(0, into);
		Check(out.empty(), "a bucket read once: let go");
		for (uint64_t k = 0; k < 10; k++) {
			spill.Emit(k, Bytes(k, 9, 8192));
		}
		spill.Retract(3);
		auto pages = spill.Pages();
		Check(pages->Count() == 9 && !pages->Get(3, out) && pages->Get(4, out) && out == Bytes(4, 9, 8192),
			  "the pages handed, one taken back");
	}

	std::cout << (failures ? "FAILED: " + std::to_string(failures) : std::string("all checks passed")) << std::endl;
	return failures ? 1 : 0;
}
