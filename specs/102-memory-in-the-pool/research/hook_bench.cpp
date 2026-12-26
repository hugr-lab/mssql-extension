// Spec 102 D2b: does a buffer over the hook cost more than std::vector? From the repository's root, after a release build:
// clang++ -std=c++17 -O2 -Iduckdb/src/include specs/102-memory-in-the-pool/research/hook_{bench,factory}.cpp \
//   -o /tmp/hook_bench -Lbuild/release/src -lduckdb -Wl,-rpath,$PWD/build/release/src
#include "hook_bench.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <vector>
template <class T>
struct HookAllocator {
	using value_type = T;
	explicit HookAllocator(BufferHook &h) : hook(&h) {}
	template <class U>
	HookAllocator(const HookAllocator<U> &o) : hook(o.hook) {}
	T *allocate(size_t n) { return reinterpret_cast<T *>(hook->Allocate(n * sizeof(T))); }
	void deallocate(T *p, size_t n) { hook->Free(reinterpret_cast<uint8_t *>(p), n * sizeof(T)); }
	template <class U>
	bool operator==(const HookAllocator<U> &o) const { return hook == o.hook; }
	template <class U>
	bool operator!=(const HookAllocator<U> &o) const { return hook != o.hook; }
	BufferHook *hook;
};
using Hooked = std::vector<uint8_t, HookAllocator<uint8_t>>;
using Clock = std::chrono::steady_clock;
static volatile uint8_t sink;
template <class V>
double Append(V &v, const uint8_t *src, size_t piece, size_t total) {
	auto start = Clock::now();
	for (size_t done = 0; done < total; done += piece) {
		v.insert(v.end(), src, src + piece);
	}
	sink = v[total / 2];
	return std::chrono::duration<double, std::nano>(Clock::now() - start).count() / double(total / piece);
}
int main() {
	std::vector<uint8_t> src(1 << 16, 7);
	BufferHook *hooks[] = {nullptr, &PlainHookOf(), &PoolHookOf()};
	const char *names[] = {"std::vector", "hook over new", "hook over the pool"};
	printf("ns an append; warm: the buffer keeps its capacity (as ours do); cold: a new buffer grown by doubling\n");
	for (size_t piece : {8, 100, 4096}) {
		const size_t total = piece * (piece == 8 ? 1000000 : piece == 100 ? 200000 : 4000);
		double warm[3] = {1e18, 1e18, 1e18}, cold[3] = {1e18, 1e18, 1e18};
		for (int round = 0; round < 40; round++) {
			for (int k = 0; k < 3; k++) {
				auto both = [&](auto &v) {
					cold[k] = std::min(cold[k], Append(v, src.data(), piece, total));
					v.clear();
					warm[k] = std::min(warm[k], Append(v, src.data(), piece, total));
				};
				if (k == 0) {
					std::vector<uint8_t> v;
					both(v);
				} else {
					Hooked v{HookAllocator<uint8_t>(*hooks[k])};
					both(v);
				}
			}
		}
		for (int k = 0; k < 3; k++) {
			printf("%5zu bytes  %-20s warm %7.2f  cold %7.2f\n", piece, names[k], warm[k], cold[k]);
		}
	}
}
