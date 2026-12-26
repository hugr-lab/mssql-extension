// Spec 102 D1: UseHostAllocator. The test's own copy of DuckDB stands for the extension's, an allocator that counts for
// the host's. No SQL Server.
#include "duckdb.hpp"
#include "duckdb/common/allocator.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "mssql_host_allocator.hpp"

#include <cstdio>
#include <cstdlib>

using namespace duckdb;

#define CHECK(x)                                                         \
	do {                                                                 \
		if (!(x)) {                                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
			return 1;                                                    \
		}                                                                \
	} while (0)

struct Counting : public PrivateAllocatorData {
	idx_t allocated = 0;
	idx_t freed = 0;
};

static data_ptr_t CountingAllocate(PrivateAllocatorData *data, idx_t size) {
	static_cast<Counting *>(data)->allocated += size;
	return static_cast<data_ptr_t>(malloc(size));
}
static void CountingFree(PrivateAllocatorData *data, data_ptr_t pointer, idx_t size) {
	static_cast<Counting *>(data)->freed += size;
	free(pointer);
}
static data_ptr_t CountingReallocate(PrivateAllocatorData *data, data_ptr_t pointer, idx_t old_size, idx_t size) {
	static_cast<Counting *>(data)->allocated += size;
	static_cast<Counting *>(data)->freed += old_size;
	return static_cast<data_ptr_t>(realloc(pointer, size));
}

static shared_ptr<Allocator> MakeCounting(Counting *&counts) {
	auto data = make_uniq<Counting>();
	counts = data.get();
	return make_shared_ptr<Allocator>(CountingAllocate, CountingFree, CountingReallocate, std::move(data));
}

int main() {
	auto *former = Allocator::DefaultAllocatorReference().get();
	auto before = Allocator::DefaultAllocator().Allocate(4096);	 // given out before the switch

	Counting *host = nullptr;
	DBConfig config;
	config.default_allocator = MakeCounting(host);
	mssql::UseHostAllocator(config);
	CHECK(Allocator::DefaultAllocatorReference().get() == config.default_allocator.get());

	// A chunk by the default allocator, and its strings: the host's from here on.
	{
		DataChunk chunk;
		chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR});
		const idx_t vectors = host->allocated;
		CHECK(vectors > 0);
		FlatVector::GetDataMutable<string_t>(chunk.data[0])[0] =
			StringVector::AddString(chunk.data[0], std::string(1 << 20, 'x'));
		CHECK(host->allocated >= vectors + (1 << 20));
	}
	CHECK(host->allocated == host->freed);

	// What the former allocator gave out goes back to it, not to the host's.
	CHECK(before.GetAllocator() == former);
	const idx_t freed = host->freed;
	before.Reset();
	CHECK(host->freed == freed);

	// Once a process: a second instance, with an allocator of its own, changes nothing.
	Counting *second = nullptr;
	DBConfig other;
	other.default_allocator = MakeCounting(second);
	mssql::UseHostAllocator(other);
	CHECK(Allocator::DefaultAllocatorReference().get() == config.default_allocator.get());

	// The host's outlives the instance that brought it.
	config.default_allocator.reset();
	auto after = Allocator::DefaultAllocator().Allocate(64);
	CHECK(host->allocated == host->freed + 64);
	after.Reset();
	printf("ok\n");
	return 0;
}
