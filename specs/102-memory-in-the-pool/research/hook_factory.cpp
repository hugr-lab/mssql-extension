// Spec 102 D2b: the hook over DuckDB's allocator, in a file of its own as in the extension: hook_bench.cpp sees only the
// interface, so its calls stay virtual.
#include "duckdb.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "hook_bench.hpp"
#include <new>
namespace {
struct PoolHook final : BufferHook {
	explicit PoolHook(duckdb::Allocator &a) : allocator(a) {}
	uint8_t *Allocate(size_t n) override { return allocator.AllocateData(n); }
	void Free(uint8_t *p, size_t n) override { allocator.FreeData(p, n); }
	duckdb::Allocator &allocator;
};
struct PlainHook final : BufferHook {
	uint8_t *Allocate(size_t n) override { return static_cast<uint8_t *>(::operator new(n)); }
	void Free(uint8_t *p, size_t) override { ::operator delete(p); }
};
}  // namespace
BufferHook &PoolHookOf() {
	static duckdb::DuckDB db(nullptr);
	static PoolHook hook(duckdb::BufferAllocator::Get(*db.instance));
	return hook;
}
BufferHook &PlainHookOf() {
	static PlainHook hook;
	return hook;
}
