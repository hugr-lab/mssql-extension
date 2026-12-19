// Spec 094 X6 (d): does PrefixRangeFilter::LookupRange ever answer FILTER_ALWAYS_FALSE for a range that holds a
// build key? Built as the hash join builds it (Initialize with the build's min / max and its bit budget, keys
// inserted through a build state, merged), for every supported integer key type, dense and sparse builds, a fine
// bitmap (a bit per value) and a coarse one (a bit per bucket of values), keys at the type's extremes. P0 would
// binary-search the bounds with LookupRange, so a false answer for a range holding a key would drop a match.
#include "duckdb.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"

#include <algorithm>
#include <iostream>
#include <limits>
#include <random>
#include <set>
#include <vector>

using namespace duckdb;

static int64_t g_checks = 0, g_failures = 0;

template <class T>
static Value MakeValue(T v);
template <>
Value MakeValue<int8_t>(int8_t v) {
	return Value::TINYINT(v);
}
template <>
Value MakeValue<int16_t>(int16_t v) {
	return Value::SMALLINT(v);
}
template <>
Value MakeValue<int32_t>(int32_t v) {
	return Value::INTEGER(v);
}
template <>
Value MakeValue<int64_t>(int64_t v) {
	return Value::BIGINT(v);
}
template <>
Value MakeValue<uint32_t>(uint32_t v) {
	return Value::UINTEGER(v);
}

template <class T>
static void Probe(ClientContext &context, const LogicalType &type, const std::vector<T> &keys_in, idx_t max_bits,
                  std::mt19937_64 &rng, const char *label) {
	std::vector<T> keys(keys_in);
	std::sort(keys.begin(), keys.end());
	keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
	const T kmin = keys.front(), kmax = keys.back();
	auto filter = PrefixRangeFilter::CreatePrefixRangeFilter(type);
	filter->Initialize(context, keys.size(), MakeValue<T>(kmin), MakeValue<T>(kmax), max_bits);
	auto state = filter->InitializeBuildState(context);
	Vector vec(type, keys.size());
	{
		auto writer = FlatVector::Writer<T>(vec, keys.size());
		for (auto k : keys) {
			writer.WriteValue(k);
		}
	}
	filter->InsertKeys(vec, *state);
	filter->MergeBuildState(*state);

	std::set<T> key_set(keys.begin(), keys.end());
	auto check = [&](T lo, T hi) {
		if (lo > hi) {
			std::swap(lo, hi);
		}
		auto it = key_set.lower_bound(lo);
		const bool holds = it != key_set.end() && *it <= hi;
		const auto answer = filter->LookupRange(MakeValue<T>(lo), MakeValue<T>(hi));
		g_checks++;
		if (holds && answer == FilterPropagateResult::FILTER_ALWAYS_FALSE) {
			g_failures++;
			if (g_failures <= 10) {
				std::cout << "  FAIL " << label << ": [" << (int64_t)lo << ", " << (int64_t)hi
				          << "] holds a key, LookupRange answered ALWAYS_FALSE" << std::endl;
			}
		}
	};
	const T tmin = std::numeric_limits<T>::min(), tmax = std::numeric_limits<T>::max();
	// every key alone, each key with its neighbours, the whole type, the bounds a binary search visits
	for (auto k : keys) {
		check(k, k);
		check(k, k == tmax ? k : static_cast<T>(k + 1));
		check(k == tmin ? k : static_cast<T>(k - 1), k);
		check(tmin, k);
		check(k, tmax);
	}
	check(tmin, tmax);
	check(kmin, kmax);
	// binary search for the lowest key, as P0 would: the lower bound is the first x with [tmin, x] holding a key
	std::uniform_int_distribution<int64_t> dist((int64_t)tmin, (int64_t)tmax);
	for (int i = 0; i < 2000; i++) {
		T a = static_cast<T>(dist(rng)), b = static_cast<T>(dist(rng));
		check(a, b);
		// near the keys
		T k = keys[static_cast<size_t>(rng() % keys.size())];
		int64_t d1 = (int64_t)(rng() % 1000), d2 = (int64_t)(rng() % 1000);
		int64_t lo = std::max<int64_t>((int64_t)tmin, (int64_t)k - d1);
		int64_t hi = std::min<int64_t>((int64_t)tmax, (int64_t)k + d2);
		check(static_cast<T>(lo), static_cast<T>(hi));
	}
}

template <class T>
static void Suite(ClientContext &context, const LogicalType &type, const char *name, std::mt19937_64 &rng) {
	const T tmin = std::numeric_limits<T>::min(), tmax = std::numeric_limits<T>::max();
	const int64_t lo_limit = std::max<int64_t>((int64_t)tmin, -1000000), hi_limit = std::min<int64_t>((int64_t)tmax, 1000000);
	std::uniform_int_distribution<int64_t> dist(lo_limit, hi_limit);
	for (idx_t max_bits : {idx_t(1) << 26, idx_t(256), idx_t(64)}) {
		std::vector<T> dense, sparse, negative, extremes;
		for (int i = 0; i < 40; i++) {
			dense.push_back(static_cast<T>(10 + i));
		}
		for (int i = 0; i < 40; i++) {
			sparse.push_back(static_cast<T>(dist(rng)));
		}
		for (int i = 0; i < 40; i++) {
			negative.push_back(static_cast<T>(-(int64_t)(rng() % 100) - 1));
		}
		extremes = {tmin, static_cast<T>(tmin + 1), 0, static_cast<T>(tmax - 1), tmax};
		std::string label = std::string(name) + " bits=" + std::to_string(max_bits);
		Probe<T>(context, type, dense, max_bits, rng, (label + " dense").c_str());
		Probe<T>(context, type, sparse, max_bits, rng, (label + " sparse").c_str());
		if (std::numeric_limits<T>::is_signed) {
			Probe<T>(context, type, negative, max_bits, rng, (label + " negative").c_str());
		}
		Probe<T>(context, type, extremes, max_bits, rng, (label + " extremes").c_str());
	}
}

int main() {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	std::mt19937_64 rng(20261209);
	std::cout << "PrefixRangeFilter supports: TINYINT " << PrefixRangeFilter::SupportedType(LogicalType::TINYINT)
	          << ", SMALLINT " << PrefixRangeFilter::SupportedType(LogicalType::SMALLINT) << ", INTEGER "
	          << PrefixRangeFilter::SupportedType(LogicalType::INTEGER) << ", BIGINT "
	          << PrefixRangeFilter::SupportedType(LogicalType::BIGINT) << ", UINTEGER "
	          << PrefixRangeFilter::SupportedType(LogicalType::UINTEGER) << ", VARCHAR "
	          << PrefixRangeFilter::SupportedType(LogicalType::VARCHAR) << std::endl;
	con.BeginTransaction();
	if (PrefixRangeFilter::SupportedType(LogicalType::TINYINT)) {
		Suite<int8_t>(context, LogicalType::TINYINT, "TINYINT", rng);
	}
	if (PrefixRangeFilter::SupportedType(LogicalType::SMALLINT)) {
		Suite<int16_t>(context, LogicalType::SMALLINT, "SMALLINT", rng);
	}
	Suite<int32_t>(context, LogicalType::INTEGER, "INTEGER", rng);
	Suite<int64_t>(context, LogicalType::BIGINT, "BIGINT", rng);
	if (PrefixRangeFilter::SupportedType(LogicalType::UINTEGER)) {
		Suite<uint32_t>(context, LogicalType::UINTEGER, "UINTEGER", rng);
	}
	con.Rollback();
	std::cout << "checks: " << g_checks << ", ranges holding a key answered ALWAYS_FALSE: " << g_failures << std::endl;
	return g_failures == 0 ? 0 : 1;
}
