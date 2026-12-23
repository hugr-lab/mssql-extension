# Spec 042 test-client.
#
# Multi-stage: build the extension INSIDE a Linux container so the test stack
# works regardless of host OS. The earlier single-stage Dockerfile COPY'd the
# host-built .duckdb_extension verbatim; on macOS that produced a Mach-O dylib
# that Linux DuckDB cannot LOAD (the magic bytes don't match ELF).
#
# Build context = repo root (set via docker-compose.yml `build.context: ../..`).
#
# Caching:
#   * apt + simdutf layers above the `COPY . /src/` line are deterministic and
#     get reused across CI runs via buildx + GHA cache (see kerberos.yml).
#   * The compile step uses a BuildKit cache mount for /ccache so an
#     incremental rebuild after a small source change reuses object files.
#     The mount is local to the runner and not persisted across CI runs by
#     default; locally it survives between `docker compose build` invocations.

# ----------------------------------------------------------------------------
# Stage 1: build the extension. Linux/glibc, matches the runtime stage's libc.
# ----------------------------------------------------------------------------
FROM ubuntu:24.04 AS builder

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential cmake ninja-build git pkg-config \
        libssl-dev libkrb5-dev \
        ca-certificates curl ccache \
    && rm -rf /var/lib/apt/lists/*

# Build simdutf from source. Spec 044 made find_package(simdutf CONFIG REQUIRED)
# unconditional in CMakeLists.txt; the main CI build gets it via vcpkg, but
# this Dockerfile uses plain apt + cmake (faster than spinning up vcpkg). Ubuntu
# 24.04 doesn't ship libsimdutf-dev, so we build a pinned tag from upstream and
# install into /usr/local where the next find_package call will pick it up.
# Static + tests/benchmarks off keeps the install tiny (just a .a + headers +
# the CMake config) and avoids a runtime libsimdutf.so dependency.
ARG SIMDUTF_VERSION=v8.2.0
RUN git clone --depth 1 --branch "${SIMDUTF_VERSION}" https://github.com/simdutf/simdutf.git /tmp/simdutf \
    && cmake -S /tmp/simdutf -B /tmp/simdutf/build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DSIMDUTF_TESTS=OFF \
        -DSIMDUTF_BENCHMARKS=OFF \
        -DSIMDUTF_TOOLS=OFF \
        -DBUILD_SHARED_LIBS=OFF \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    && cmake --build /tmp/simdutf/build --target install \
    && rm -rf /tmp/simdutf

# zstd the same way, for the same reason: spec 085 made find_package(zstd CONFIG
# REQUIRED) unconditional (the ZSTD blocks of compressed backups), and Ubuntu's
# libzstd-dev is built without CMake, so it ships no zstdConfig.cmake. The tag
# is the one vcpkg.json pins. Static only, so the extension links no libzstd.so.
ARG ZSTD_VERSION=v1.5.7
RUN git clone --depth 1 --branch "${ZSTD_VERSION}" https://github.com/facebook/zstd.git /tmp/zstd \
    && cmake -S /tmp/zstd/build/cmake -B /tmp/zstd/out -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DZSTD_BUILD_STATIC=ON \
        -DZSTD_BUILD_SHARED=OFF \
        -DZSTD_BUILD_PROGRAMS=OFF \
        -DZSTD_BUILD_TESTS=OFF \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    && cmake --build /tmp/zstd/out --target install \
    && rm -rf /tmp/zstd

# libdeflate the same way: spec 101 E9 made find_package(libdeflate CONFIG REQUIRED) unconditional (the
# QAT_DEFLATE blocks of compressed backups). The tag is the one vcpkg.json pins. Static only.
ARG LIBDEFLATE_VERSION=v1.25
RUN git clone --depth 1 --branch "${LIBDEFLATE_VERSION}" https://github.com/ebiggers/libdeflate.git /tmp/libdeflate \
    && cmake -S /tmp/libdeflate -B /tmp/libdeflate/out -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DLIBDEFLATE_BUILD_STATIC_LIB=ON \
        -DLIBDEFLATE_BUILD_SHARED_LIB=OFF \
        -DLIBDEFLATE_BUILD_GZIP=OFF \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    && cmake --build /tmp/libdeflate/out --target install \
    && rm -rf /tmp/libdeflate

WORKDIR /src

# Copy the whole repo (build context = repo root). The .git directory is
# included on purpose because CMakeLists.txt runs `git rev-parse` against the
# duckdb submodule for version tracking.
COPY . /src/

# Build the extension. ENABLE_KRB5=ON is the default; we set it explicitly so
# the test stack always exercises the Kerberos path.
#
# CMAKE_BUILD_PARALLEL_LEVEL=2 caps ninja parallelism so we don't OOM on
# hosts with low Docker memory limits (DuckDB's compile is heap-heavy --
# 4-way parallel needs ~8GB; 2-way fits in ~4GB).
#
# ccache is wired through CMake's *_COMPILER_LAUNCHER hooks. The cache dir
# lives in a BuildKit cache mount so it survives between layer rebuilds.
ENV CMAKE_BUILD_PARALLEL_LEVEL=2 \
    CCACHE_DIR=/ccache \
    CCACHE_MAXSIZE=1G
RUN --mount=type=cache,target=/ccache \
    GEN=ninja make CMAKE_ARGS="-DENABLE_KRB5=ON -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache" \
    && ccache --show-stats

# ----------------------------------------------------------------------------
# Stage 2: runtime test-client. krb5-user for kinit, libgssapi for runtime,
# DuckDB CLI is the one we built in stage 1 (see version-stamp note below).
# ----------------------------------------------------------------------------
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
        krb5-user libgssapi-krb5-2 libssl3 \
        ca-certificates \
        file \
    && rm -rf /var/lib/apt/lists/*

# Copy the DuckDB CLI built alongside the extension in the builder stage.
# Using the official release tarball would mismatch the extension's stamped
# DuckDB version: `git describe --tags --long` inside the shallow-cloned
# `duckdb/` submodule has no reachable tag and falls back to the dummy
# `v0.0.1`, which then refuses to LOAD into a CLI that reports `v1.4.x`.
# The DuckDB build emits `build/release/duckdb` next to the extension, so
# the two are guaranteed to come from the same source tree.
COPY --from=builder /src/build/release/duckdb /usr/local/bin/duckdb
RUN chmod +x /usr/local/bin/duckdb

# Copy the extension from the Linux build stage. Sanity-check it's an ELF so
# any future Dockerfile change that breaks the multi-stage chain fails loudly
# at image-build time instead of at LOAD time.
COPY --from=builder /src/build/release/extension/mssql/mssql.duckdb_extension /home/tester/mssql.duckdb_extension
RUN file /home/tester/mssql.duckdb_extension | grep -qE 'ELF.*(shared object|dynamically linked)' \
    || (echo "ERROR: extension is not a Linux ELF shared object; multi-stage build is broken" >&2; \
        file /home/tester/mssql.duckdb_extension >&2; exit 1)

RUN useradd -m -s /bin/bash tester
WORKDIR /home/tester
