// test/cpp/test_vector_distance.cpp
// Unit tests for pushdown/mssql_vector_distance (spec 094 P1, D2): the guard's range and D2's a-priori bounds.
// No SQL Server needed.
//
// Covers:
//   - VectorGuardFor: the cosine range (2^-30 .. 2^30 / sqrt(n)), a constant outside it refused; the euclidean
//     and dot upper ends, narrowed by the constant, and their two-column form.
//   - VectorConstantFactsOf: NULL, a NULL element and a non-finite one refused; max |q| and |q|.
//   - The bounds against two float32 computations in different summation orders (DuckDB's sequential sum and
//     a pairwise one, as a server's SIMD kernel may sum), on random, near-duplicate, near-parallel and
//     guard-edge vectors of 4, 384 and 1536 dimensions: every difference within the bound.
//
// Build & run:
//   make test-cpp-run

#include "duckdb/common/types/value.hpp"
#include "pushdown/mssql_vector_distance.hpp"

#include <cmath>
#include <iostream>
#include <random>
#include <vector>

using duckdb::LogicalType;
using duckdb::Value;
using duckdb::mssql::CosineBound;
using duckdb::mssql::DotFactor;
using duckdb::mssql::SquaredEuclideanFactor;
using duckdb::mssql::UnderflowTerm;
using duckdb::mssql::VectorConstantFacts;
using duckdb::mssql::VectorConstantFactsOf;
using duckdb::mssql::VectorGuard;
using duckdb::mssql::VectorGuardFor;
using duckdb::mssql::VectorMetric;

namespace {

int failures = 0;

#define CHECK(cond)                                               \
	do {                                                          \
		if (!(cond)) {                                            \
			++failures;                                           \
			std::cerr << "FAIL [" << __LINE__ << "] " #cond "\n"; \
		}                                                         \
	} while (0)

Value FloatArray(const std::vector<float> &elements) {
	duckdb::vector<Value> values;
	for (auto e : elements) {
		values.push_back(Value::FLOAT(e));
	}
	return Value::ARRAY(LogicalType::FLOAT, std::move(values));
}

void TestGuard() {
	VectorGuard guard;
	// Cosine: scale-free, the same range for a column and a constant.
	CHECK(VectorGuardFor(VectorMetric::Cosine, 4, nullptr, guard));
	CHECK(guard.lo == std::ldexp(1.0, -30));
	CHECK(guard.hi == std::ldexp(1.0, 30) / 2);
	VectorConstantFacts q;
	q.max_abs = 1;
	q.norm2 = 2;
	CHECK(VectorGuardFor(VectorMetric::Cosine, 4, &q, guard));
	q.max_abs = 1e-12;	// below 2^-30
	CHECK(!VectorGuardFor(VectorMetric::Cosine, 4, &q, guard));
	q.max_abs = 1e30;
	CHECK(!VectorGuardFor(VectorMetric::Cosine, 4, &q, guard));
	// Euclidean: no lower end; the constant's magnitude comes off the upper one.
	q.max_abs = 1;
	CHECK(VectorGuardFor(VectorMetric::Euclidean, 1536, &q, guard));
	CHECK(guard.lo == 0);
	CHECK(guard.hi == std::ldexp(1.0, 60) / std::sqrt(1536.0) - 1);
	CHECK(VectorGuardFor(VectorMetric::Euclidean, 1536, nullptr, guard));
	CHECK(guard.hi == std::ldexp(1.0, 59) / std::sqrt(1536.0));
	q.max_abs = 1e30;
	CHECK(!VectorGuardFor(VectorMetric::Euclidean, 1536, &q, guard));
	// Dot: both ends at 2^60 / sqrt(n), so n |v|inf |q|inf <= 2^120.
	q.max_abs = std::ldexp(1.0, 50);
	CHECK(VectorGuardFor(VectorMetric::Dot, 1024, &q, guard));
	CHECK(guard.hi == std::ldexp(1.0, 60) / 32);
	q.max_abs = std::ldexp(1.0, 56);  // past 2^55
	CHECK(!VectorGuardFor(VectorMetric::Dot, 1024, &q, guard));
	q.max_abs = 0;	// a zero q: every product is 0
	CHECK(VectorGuardFor(VectorMetric::Dot, 1024, &q, guard));
}

void TestConstantFacts() {
	VectorConstantFacts facts;
	CHECK(VectorConstantFactsOf(FloatArray({3, -4}), facts));
	CHECK(facts.max_abs == 4 && facts.norm2 == 5);
	CHECK(!VectorConstantFactsOf(Value(FloatArray({1}).type()), facts));
	CHECK(!VectorConstantFactsOf(FloatArray({1, std::nanf("")}), facts));
	CHECK(!VectorConstantFactsOf(FloatArray({1, INFINITY}), facts));
	duckdb::vector<Value> with_null{Value::FLOAT(1), Value(LogicalType::FLOAT)};
	CHECK(!VectorConstantFactsOf(Value::ARRAY(LogicalType::FLOAT, std::move(with_null)), facts));
}

// Two float32 computations of one formula, in two summation orders.
float SumSequential(const std::vector<float> &terms) {
	float s = 0;
	for (auto t : terms) {
		s += t;
	}
	return s;
}

float SumPairwise(std::vector<float> terms) {
	while (terms.size() > 1) {
		std::vector<float> next;
		for (size_t i = 0; i + 1 < terms.size(); i += 2) {
			next.push_back(terms[i] + terms[i + 1]);
		}
		if (terms.size() % 2) {
			next.push_back(terms.back());
		}
		terms.swap(next);
	}
	return terms.empty() ? 0 : terms[0];
}

struct Distances {
	float cosine, dot, squared;
};

Distances Compute(const std::vector<float> &v, const std::vector<float> &q, bool pairwise) {
	std::vector<float> products, vv, qq, diffs;
	for (size_t i = 0; i < v.size(); i++) {
		products.push_back(v[i] * q[i]);
		vv.push_back(v[i] * v[i]);
		qq.push_back(q[i] * q[i]);
		const float d = v[i] - q[i];
		diffs.push_back(d * d);
	}
	auto sum = [&](const std::vector<float> &t) { return pairwise ? SumPairwise(t) : SumSequential(t); };
	const float dot = sum(products);
	const float norm_product = sum(vv) * sum(qq);
	float similarity = dot / std::sqrt(norm_product);
	similarity = std::max(-1.0f, std::min(similarity, 1.0f));
	return {1.0f - similarity, -dot, sum(diffs)};
}

double Norm(const std::vector<float> &v) {
	double s = 0;
	for (auto e : v) {
		s += static_cast<double>(e) * e;
	}
	return std::sqrt(s);
}

void CheckPair(const std::vector<float> &v, const std::vector<float> &q) {
	const auto n = v.size();
	const auto a = Compute(v, q, false);
	const auto b = Compute(v, q, true);
	const double nv = Norm(v);
	const double nq = Norm(q);
	CHECK(std::fabs(static_cast<double>(a.cosine) - b.cosine) <= CosineBound(n));
	CHECK(std::fabs(static_cast<double>(a.dot) - b.dot) <= DotFactor(n) * nv * nq + UnderflowTerm(n));
	CHECK(std::fabs(static_cast<double>(a.squared) - b.squared) <=
		  SquaredEuclideanFactor(n) * (nv + nq) * (nv + nq) + UnderflowTerm(n));
}

void TestBoundsHold() {
	std::mt19937 rng(94);
	std::uniform_real_distribution<float> unit(-1, 1);
	for (size_t n : {4, 384, 1536}) {
		std::vector<float> q(n);
		for (auto &e : q) {
			e = unit(rng);
		}
		for (int row = 0; row < 200; row++) {
			std::vector<float> v(n);
			for (size_t i = 0; i < n; i++) {
				switch (row % 4) {
				case 0:	 // random
					v[i] = unit(rng);
					break;
				case 1:	 // near-duplicate
					v[i] = q[i] + 1e-6f * unit(rng);
					break;
				case 2:	 // near-parallel, scaled
					v[i] = 1000.0f * q[i] * (1 + 1e-6f * unit(rng));
					break;
				default:  // at the cosine guard's low end: components just below 2^-30
					v[i] = std::ldexp(unit(rng), -30);
					break;
				}
			}
			CheckPair(v, q);
		}
	}
}

}  // namespace

int main() {
	TestGuard();
	TestConstantFacts();
	TestBoundsHold();
	if (failures) {
		std::cerr << failures << " failure(s)\n";
		return 1;
	}
	std::cout << "test_vector_distance: all checks passed\n";
	return 0;
}
