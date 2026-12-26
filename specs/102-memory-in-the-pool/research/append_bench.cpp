// Spec 102 D5: what an allocator of its own costs an append. c++ -O3 -std=c++17 append_bench.cpp && ./a.out
// std::vector over std::allocator, over an allocator shaped as duckdb::stl_allocator (its construct / destroy), and
// over the same without them (as HookedAllocator). ns an operation, best of 7.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <vector>
struct Mem {
	void *(*a)(size_t);
	void (*f)(void *);
};
static void *A(size_t n) {
	return malloc(n);
}
static void F(void *p) {
	free(p);
}
static Mem mem{A, F};
template <class T, bool C>
struct Al {
	using value_type = T;
	using is_always_equal = std::false_type;
	std::reference_wrapper<Mem> m;
	template <class U>
	struct rebind {
		using other = Al<U, C>;
	};
	Al() : m(mem) {}
	template <class U>
	Al(const Al<U, C> &o) : m(o.m) {}
	T *allocate(size_t n) {
		return (T *)m.get().a(n * sizeof(T));
	}
	void deallocate(T *p, size_t) noexcept {
		m.get().f(p);
	}
	template <class U, class... X, bool D = C, class = typename std::enable_if<D>::type>
	void construct(U *p, X &&...x) {
		::new (p) U(std::forward<X>(x)...);
	}
	template <class U, bool D = C, class = typename std::enable_if<D>::type>
	void destroy(U *p) noexcept {
		p->~U();
	}
	bool operator==(const Al &o) const {
		return &m.get() == &o.m.get();
	}
	bool operator!=(const Al &o) const {
		return !(*this == o);
	}
};
template <class V, class Fn>
double best(size_t ops, Fn fn) {
	double b = 1e18;
	for (int k = 0; k < 7; k++) {
		auto t = std::chrono::steady_clock::now();
		fn();
		double d = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t).count() / ops;
		if (d < b)
			b = d;
	}
	return b;
}
template <class V>
void run(const char *n) {
	static uint8_t src[8192];
	for (size_t i = 0; i < sizeof src; i++)
		src[i] = (uint8_t)i;
	const size_t CAP = 8 << 20;
	printf("%-26s", n);
	{
		V v;
		v.reserve(CAP);
		size_t o = CAP;
		printf(" push_back %.2f", best<V>(o, [&] {
				   v.clear();
				   for (size_t i = 0; i < o; i++)
					   v.push_back((uint8_t)i);
				   asm volatile("" ::"r"(v.data()) : "memory");
			   }));
	}
	for (size_t len : {8, 100, 4096}) {
		V v;
		v.reserve(CAP);
		size_t o = CAP / len;
		const uint8_t *s = src;
		asm volatile("" : "+r"(s));
		printf(" insert%zu %.1f", len, best<V>(o, [&] {
				   v.clear();
				   for (size_t i = 0; i < o; i++)
					   v.insert(v.end(), s, s + len);
				   asm volatile("" ::"r"(v.data()) : "memory");
			   }));
	}
	{
		V v;
		v.reserve(CAP);
		printf(" resize4MB %.0fus", best<V>(1000, [&] {
				   v.clear();
				   v.resize(4 << 20);
				   asm volatile("" ::"r"(v.data()) : "memory");
			   }));
	}
	{
		printf(" grow33MB %.0fus", best<V>(1000, [&] {
				   V v;
				   for (size_t i = 0; i < 33 * 256; i++)
					   v.insert(v.end(), src, src + 4096);
				   asm volatile("" ::"r"(v.data()) : "memory");
			   }));
	}
	puts("");
}
int main() {
	run<std::vector<uint8_t>>("std::allocator");
	run<std::vector<uint8_t, Al<uint8_t, true>>>("with construct (stl_alloc)");
	run<std::vector<uint8_t, Al<uint8_t, false>>>("without (hook)");
}
