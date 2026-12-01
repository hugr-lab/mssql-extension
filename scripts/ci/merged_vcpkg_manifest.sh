#!/usr/bin/env bash
# The vcpkg manifest of every extension the given extension configs load, merged with this repository's -- what
# extension-ci-tools' USE_MERGED_VCPKG_MANIFEST writes for `make` (its build/extension_configuration step: DuckDB
# configured with EXTENSION_CONFIG_BUILD, which fetches the extensions and runs scripts/merge_vcpkg_deps.py), for the
# workflows that configure DuckDB with cmake directly. extension_config.cmake loads spatial (spec 093 T6), whose GDAL /
# PROJ / GEOS come only this way.
#
#   scripts/ci/merged_vcpkg_manifest.sh OUT_DIR "CONFIG[;CONFIG...]" [-DVAR=VALUE ...]
#
# Writes OUT_DIR/vcpkg.json; pass OUT_DIR as -DVCPKG_MANIFEST_DIR, and the same -D options to the build (what the
# configs load can depend on them: -DMSSQL_TEST_SPATIAL=ON).
set -euo pipefail

out="${1:?usage: merged_vcpkg_manifest.sh OUT_DIR CONFIGS}"
configs="${2:?usage: merged_vcpkg_manifest.sh OUT_DIR CONFIGS}"
shift 2
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
work="${root}/build/extension_configuration"

# duckdb's merge_vcpkg_deps.py writes into this directory and does not create it (extension-ci-tools' Makefile does).
mkdir -p "${root}/duckdb/build/extension_configuration"
cmake -DEXTENSION_CONFIG_BUILD=TRUE -DVCPKG_BUILD=1 -DDUCKDB_EXTENSION_CONFIGS="${configs}" "$@" \
	-DCMAKE_BUILD_TYPE=Debug -S "${root}/duckdb" -B "${work}"
cmake --build "${work}"
mkdir -p "${out}"
cp "${root}/duckdb/build/extension_configuration/vcpkg.json" "${out}/vcpkg.json"
echo "merged vcpkg manifest: ${out}/vcpkg.json"
