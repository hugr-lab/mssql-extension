// test/cpp/test_pooled_memory.cpp
//
// Spec 102 D2b / D3: the extension's buffers over DuckDB's buffer allocator -- counted in its pool, refused in the
// holder's words past memory_limit, and never refused once a drain has said so: what DuckDB refuses then is allocated
// outside the pool and freed where it came from.

#include "copy/target_resolver.hpp"
#include "duckdb.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "mssql_pooled_memory.hpp"
#include "tds/encoding/bcp_row_encoder.hpp"

#include <algorithm>
#include <cstdio>

using namespace duckdb;

#define CHECK(c)                                                \
	do {                                                        \
		if (!(c)) {                                             \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
			return 1;                                           \
		}                                                       \
	} while (0)

int main() {
	DuckDB duck(nullptr);
	auto &db = *duck.instance;
	auto &buffers = BufferManager::GetBufferManager(db);
	const idx_t MB = 1 << 20;
	buffers.SetMemoryLimit(16 * MB);
	const idx_t base = buffers.GetUsedMemory();
	{
		mssql::ConnectionMemory memory(BufferAllocator::Get(db), "some_catalog");
		mssql::HookedBuffer buffer{mssql::HookedAllocator<uint8_t>(&memory)};
		buffer.resize(4 * MB, 7);
		CHECK(buffers.GetUsedMemory() == base + 4 * MB);

		bool refused = false;
		try {
			buffer.reserve(20 * MB);
		} catch (const OutOfMemoryException &e) {
			const auto words = ErrorData(e).RawMessage();
			refused = StringUtil::Contains(words, "some_catalog") && StringUtil::Contains(words, "24.0 MiB");
		}
		CHECK(refused);
		CHECK(buffer.size() == 4 * MB && buffer[4 * MB - 1] == 7 && buffers.GetUsedMemory() == base + 4 * MB);

		memory.NeverRefuse();
		buffer.reserve(20 * MB);  // outside the pool; the 4 MB go back to it
		CHECK(buffer[4 * MB - 1] == 7 && buffers.GetUsedMemory() == base);
		buffer.resize(20 * MB);
		mssql::HookedBuffer small{mssql::HookedAllocator<uint8_t>(&memory)};
		small.resize(MB);  // what fits is the pool's still
		CHECK(buffers.GetUsedMemory() == base + MB);
	}
	CHECK(buffers.GetUsedMemory() == base);

	// Spec 102 D5: a bulk load's rows encoded into such a buffer. Counted as it grows; a growth that DuckDB refuses
	// throws in the load's words, and the buffer keeps the rows it had.
	{
		mssql::BulkLoadMemory memory(BufferAllocator::Get(db));
		mssql::HookedBuffer buffer(&memory);
		DataChunk chunk;
		chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR});
		for (idx_t r = 0; r < 100; r++) {
			chunk.SetValue(0, r, Value(std::string(20000, 'x')));
		}
		chunk.SetChildCardinality(100);
		const idx_t before = buffers.GetUsedMemory();
		const vector<mssql::BCPColumnMetadata> columns = {
			mssql::BCPColumnMetadata::FromServerColumn("c", "nvarchar", -1, 0, 0, true, "")};
		tds::encoding::BCPRowEncoder::EncodeChunk(buffer, chunk, columns);	// 4 MB
		CHECK(buffer.size() > 100 * 40000 && buffers.GetUsedMemory() == before + buffer.capacity());
		mssql::HookedBuffer plain;	// no hook: operator new, and the same bytes
		tds::encoding::BCPRowEncoder::EncodeChunk(plain, chunk, columns);
		CHECK(plain == buffer && buffers.GetUsedMemory() == before + buffer.capacity());

		const auto held = buffer.capacity();
		const auto first = buffer.size();
		bool refused = false;
		try {
			for (int i = 0; i < 10; i++) {
				tds::encoding::BCPRowEncoder::EncodeChunk(buffer, chunk, columns);
			}
		} catch (const OutOfMemoryException &e) {
			refused = StringUtil::Contains(ErrorData(e).RawMessage(), "a bulk load's encoded rows in flight");
		}
		CHECK(refused);
		CHECK(buffer.size() >= first && std::equal(plain.begin(), plain.end(), buffer.begin()));
		CHECK(buffer.capacity() >= held && buffers.GetUsedMemory() == before + buffer.capacity());
	}
	CHECK(buffers.GetUsedMemory() == base);
	printf("ok\n");
	return 0;
}
