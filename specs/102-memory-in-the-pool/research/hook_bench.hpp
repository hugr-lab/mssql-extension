#pragma once
#include <cstddef>
#include <cstdint>
struct BufferHook {
	virtual ~BufferHook() = default;
	virtual uint8_t *Allocate(size_t n) = 0;
	virtual void Free(uint8_t *p, size_t n) = 0;
};
BufferHook &PoolHookOf();
BufferHook &PlainHookOf();
