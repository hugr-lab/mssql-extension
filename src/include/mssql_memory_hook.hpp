//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// mssql_memory_hook.hpp
//
// Spec 102 D2b: where a buffer of the extension's gets its memory from. In the extension the hook is DuckDB's buffer
// allocator (mssql::PooledMemory), so a buffer is counted within memory_limit, and refused by it, as DuckDB's own
// are; without a hook it is operator new, as in the DuckDB-free tests and fuzz harnesses. DuckDB-free: the TDS layer
// includes it.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <type_traits>
#include <vector>

namespace duckdb {
namespace mssql {

class MemoryHook {
public:
	virtual ~MemoryHook() = default;
	//! `bytes` (never 0), aligned as operator new aligns them. Throws to refuse them (DuckDB's out of memory).
	virtual void *Allocate(size_t bytes) = 0;
	//! Allocate's, with the size it was asked for. Never throws.
	virtual void Free(void *memory, size_t bytes) noexcept = 0;
	//! From here on Allocate gives what it is asked for whatever the limit: what a drain, a cancel or a destructor
	//! reads is discarded, and must not fail.
	virtual void NeverRefuse() {}
};

//! A std allocator over a MemoryHook, which outlives every buffer that has it; null: operator new. Only an allocation
//! calls it: an append within the capacity is std::vector's own inlined code. ALIGN past operator new's is made here.
template <class T, size_t ALIGN = alignof(std::max_align_t)>
class HookedAllocator {
public:
	using value_type = T;
	using propagate_on_container_copy_assignment = std::true_type;
	using propagate_on_container_move_assignment = std::true_type;
	using propagate_on_container_swap = std::true_type;
	using is_always_equal = std::false_type;
	template <class U>
	struct rebind {
		using other = HookedAllocator<U, ALIGN>;
	};
	static_assert(ALIGN <= 128 && (ALIGN & (ALIGN - 1)) == 0, "the shift is kept in one byte");

	HookedAllocator() = default;
	HookedAllocator(MemoryHook *hook) : hook_(hook) {}	// NOLINT: converting, so a buffer is built from its hook
	template <class U>
	HookedAllocator(const HookedAllocator<U, ALIGN> &other)	 // NOLINT: converting, as the allocator contract asks
		: hook_(other.Hook()) {}

	T *allocate(size_t n) {
		if (n > (std::numeric_limits<size_t>::max() - ALIGN) / sizeof(T)) {
			throw std::bad_alloc();
		}
		const size_t bytes = n * sizeof(T);
		if (!hook_) {
			return static_cast<T *>(::operator new(bytes, std::align_val_t(ALIGN)));
		}
		if (ALIGN <= alignof(std::max_align_t)) {
			return static_cast<T *>(hook_->Allocate(bytes));
		}
		// Room to start on a boundary past the first byte, and how far past it kept in the byte before.
		auto *memory = static_cast<uint8_t *>(hook_->Allocate(bytes + ALIGN));
		const size_t shift = ALIGN - (reinterpret_cast<uintptr_t>(memory) & (ALIGN - 1));
		memory[shift - 1] = static_cast<uint8_t>(shift);
		return reinterpret_cast<T *>(memory + shift);
	}
	void deallocate(T *p, size_t n) noexcept {
		const size_t bytes = n * sizeof(T);
		if (!hook_) {
			::operator delete(p, std::align_val_t(ALIGN));
		} else if (ALIGN <= alignof(std::max_align_t)) {
			hook_->Free(p, bytes);
		} else {
			auto *start = reinterpret_cast<uint8_t *>(p);
			hook_->Free(start - start[-1], bytes + ALIGN);
		}
	}
	MemoryHook *Hook() const {
		return hook_;
	}
	template <class U>
	bool operator==(const HookedAllocator<U, ALIGN> &other) const {
		return hook_ == other.Hook();
	}
	template <class U>
	bool operator!=(const HookedAllocator<U, ALIGN> &other) const {
		return hook_ != other.Hook();
	}

private:
	MemoryHook *hook_ = nullptr;
};

using HookedBuffer = std::vector<uint8_t, HookedAllocator<uint8_t>>;

}  // namespace mssql
}  // namespace duckdb
