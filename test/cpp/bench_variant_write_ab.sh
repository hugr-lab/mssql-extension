#!/usr/bin/env bash
# A/B of the VARIANT writer (review of #628): bench_variant_write built against BASE's variant_write.cpp and against
# the tree's, run PAIRS times interleaved with the order alternating; the medians per type, and how many pairs the
# tree's version was slower. Needs a release build (make).
#
#   test/cpp/bench_variant_write_ab.sh [BASE=origin/main] [PAIRS=6] [VALUES=2000000]
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"
BASE="${1:-origin/main}"
PAIRS="${2:-6}"
VALUES="${3:-2000000}"
WORK="$(mktemp -d)"
trap 'rm -rf "${WORK}"' EXIT
git show "${BASE}:src/codec/variant/variant_write.cpp" >"${WORK}/variant_write_base.cpp"
# The base's file includes by path from src/include like the tree's, so it compiles in place of it.
make --no-print-directory bench-variant-write VARIANT_WRITE_SRC="${WORK}/variant_write_base.cpp" \
	BENCH_VW_OUT=build/test/bench_variant_write_base >/dev/null
make --no-print-directory bench-variant-write BENCH_VW_OUT=build/test/bench_variant_write_tree >/dev/null
for i in $(seq 1 "${PAIRS}"); do
	if [ $((i % 2)) -eq 1 ]; then order="base tree"; else order="tree base"; fi
	for which in ${order}; do
		build/test/bench_variant_write_${which} "${VALUES}" 5 | sed "1d; s/^/${which}|${i}|/" >>"${WORK}/runs.txt"
	done
done
python3 - "${WORK}/runs.txt" "${BASE}" <<'PY'
import collections, statistics, sys
runs = collections.defaultdict(lambda: collections.defaultdict(dict))
for line in open(sys.argv[1]):
    which, pair, name, ns = line.strip().split("|")
    runs[name][which][pair] = float(ns)
print(f"type|{sys.argv[2]} ns|tree ns|change|pairs tree slower")
for name, by in runs.items():
    b, t = statistics.median(by["base"].values()), statistics.median(by["tree"].values())
    slower = sum(1 for p in by["base"] if by["tree"][p] > by["base"][p])
    print(f"{name}|{b:.2f}|{t:.2f}|{(t / b - 1) * 100:+.0f}%|{slower}/{len(by['base'])}")
PY
