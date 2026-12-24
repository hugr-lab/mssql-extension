#!/usr/bin/env bash
# Build the mssql-extension fuzz harnesses.
#
# Works in three environments via the OSS-Fuzz / ClusterFuzzLite contract — it
# honours $CC $CXX $CFLAGS $CXXFLAGS $LIB_FUZZING_ENGINE $OUT $SRC when set, and
# falls back to a self-contained clang + libFuzzer + ASan + UBSan build otherwise:
#
#   1. ClusterFuzzLite / OSS-Fuzz : the base-builder image sets all of the above.
#   2. Local libFuzzer (Dockerfile / run.sh --libfuzzer) : we set them ourselves.
#   3. Local AFL++ (run.sh)       : CC/CXX = afl-clang-fast(++),
#                                    LIB_FUZZING_ENGINE = AFL++ driver.
#
# Only the TDS-parsing layer is compiled — it has ZERO DuckDB dependencies (see
# fuzz/README.md), so harnesses link a minimal set of .cpp files plus simdutf.
set -euo pipefail

# --- locate the repo root (dir containing src/) ------------------------------
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="${SRC:-}"
if [[ -n "${REPO}" && -d "${REPO}/mssql-extension/src" ]]; then
	REPO="${REPO}/mssql-extension"           # ClusterFuzzLite checks out under $SRC/<repo>
elif [[ -d "${HERE}/../src" ]]; then
	REPO="$(cd "${HERE}/.." && pwd)"          # running from a normal checkout
fi
[[ -d "${REPO}/src" ]] || { echo "ERROR: cannot find repo src/ (REPO=${REPO})"; exit 1; }

OUT="${OUT:-${HERE}/out}"
WORK="${WORK:-${HERE}/work}"
mkdir -p "${OUT}" "${WORK}"

CXX="${CXX:-clang++}"
CC="${CC:-clang}"

# Default sanitizer/instrumentation when not driven by OSS-Fuzz/ClusterFuzzLite.
# ASan + UBSan are mandatory (the integer over/underflow shapes need UBSan), and
# we never let UBSan recover so a violation aborts the run.
DEFAULT_FLAGS="-g -O1 -fno-omit-frame-pointer -fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all"
# REPLAY=1 builds an ordinary executable that replays a corpus instead of a
# fuzzing target: fuzz/replay_main.cc supplies main(), no coverage
# instrumentation and no fuzzing engine. It is how the libduckdb-linked
# harnesses (row_stager, bcp_encode) run as a regression test rather than a
# campaign, and the only way to build any of them with Apple's toolchain, which
# ships no libFuzzer runtime. Sanitizers stay on — they are still the oracle.
if [[ "${REPLAY:-0}" == "1" ]]; then
	DEFAULT_FLAGS="-g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all"
	# SANITIZE=0 drops them, for a host whose ASan cannot start a process at all
	# (Darwin 25.5+ hangs at init; the Makefile carries the same escape hatch).
	[[ "${SANITIZE:-1}" == "0" ]] && DEFAULT_FLAGS="-g -O1 -fno-omit-frame-pointer"
fi
CXXFLAGS="${CXXFLAGS:-${DEFAULT_FLAGS}} -std=c++17"
# LIB_FUZZING_ENGINE: OSS-Fuzz sets this; standalone we link libFuzzer directly.
FUZZ_ENGINE="${LIB_FUZZING_ENGINE:--fsanitize=fuzzer}"
[[ "${REPLAY:-0}" == "1" ]] && FUZZ_ENGINE="${HERE}/replay_main.cc"

INC="-I${REPO}/src/include"

echo ">> repo:   ${REPO}"
echo ">> out:    ${OUT}"
echo ">> CXX:    ${CXX}"
echo ">> flags:  ${CXXFLAGS}"
echo ">> engine: ${FUZZ_ENGINE}"

# --- simdutf (only external dep; used by the TDS/utf16 decoders) -------------
# Fetched lazily as a pinned single-header amalgamation and compiled with the
# same sanitizer flags. The browser_response PoC does NOT need it, so a clean
# offline checkout can still build/run that harness.
SIMDUTF_VER="${SIMDUTF_VER:-5.6.0}"
SIMDUTF_DIR="${WORK}/simdutf-${SIMDUTF_VER}"
SIMDUTF_OBJ="${WORK}/simdutf.o"
SIMDUTF_INC=""
ensure_simdutf() {
	[[ -n "${SIMDUTF_INC}" ]] && return 0
	if [[ ! -f "${SIMDUTF_DIR}/simdutf.cpp" ]]; then
		mkdir -p "${SIMDUTF_DIR}"
		echo ">> fetching simdutf v${SIMDUTF_VER} singleheader"
		curl -fsSL "https://github.com/simdutf/simdutf/releases/download/v${SIMDUTF_VER}/singleheader.zip" \
			-o "${WORK}/simdutf.zip"
		unzip -o -j "${WORK}/simdutf.zip" 'simdutf.h' 'simdutf.cpp' -d "${SIMDUTF_DIR}" >/dev/null
	fi
	if [[ ! -f "${SIMDUTF_OBJ}" ]]; then
		echo ">> compiling simdutf"
		"${CXX}" ${CXXFLAGS} -I"${SIMDUTF_DIR}" -c "${SIMDUTF_DIR}/simdutf.cpp" -o "${SIMDUTF_OBJ}"
	fi
	SIMDUTF_INC="-I${SIMDUTF_DIR}"
}

# --- minimal source sets per harness -----------------------------------------
TDS="${REPO}/src/tds"
TDS_DECODE_SRCS=(
	"${TDS}/tds_token_parser.cpp"
	"${TDS}/tds_row_reader.cpp"
	"${TDS}/tds_column_metadata.cpp"
	"${TDS}/tds_types.cpp"
	"${TDS}/encoding/utf16.cpp"
)

compile_objs() {  # $1=tag, rest=sources ; echoes object paths
	local tag="$1"; shift
	local objs=()
	for s in "$@"; do
		local o
		o="${WORK}/${tag}_$(basename "${s%.cpp}").o"
		"${CXX}" ${CXXFLAGS} ${INC} ${SIMDUTF_INC} -c "${s}" -o "${o}"
		objs+=("${o}")
	done
	echo "${objs[@]}"
}

build_harness() {  # $1=name $2=harness.cc ; remaining = library objects
	local name="$1"; local hcc="$2"; shift 2
	local simd=()
	[[ -n "${SIMDUTF_INC}" ]] && simd=("${SIMDUTF_OBJ}")
	echo ">> linking ${name}"
	"${CXX}" ${CXXFLAGS} ${INC} ${SIMDUTF_INC} \
		"${HERE}/${hcc}" "$@" ${simd[@]+"${simd[@]}"} ${LINK_LIBS} ${FUZZ_ENGINE} -o "${OUT}/${name}"
}
LINK_LIBS=""

# --- OpenSSL (the backup reader's decryption, spec 087) ----------------------
# libcrypto, not instrumented (it is fuzzed upstream): OPENSSL_PREFIX (an install with include/ and
# lib/libcrypto.a -- the Makefile passes vcpkg's from a release build), else pkg-config's libcrypto (the CI
# images install libssl-dev). Asked for only by the backup harnesses, whose container reader decrypts.
ensure_openssl() {
	[[ -n "${OPENSSL_READY:-}" ]] && return 0
	if [[ -n "${OPENSSL_PREFIX:-}" ]]; then
		[[ -f "${OPENSSL_PREFIX}/lib/libcrypto.a" ]] || {
			echo "ERROR: OPENSSL_PREFIX=${OPENSSL_PREFIX} has no lib/libcrypto.a" >&2
			exit 1
		}
		INC="${INC} -I${OPENSSL_PREFIX}/include"
		LINK_LIBS="${LINK_LIBS} ${OPENSSL_PREFIX}/lib/libcrypto.a"
		# A static libcrypto needs the thread library on Linux.
		[[ "$(uname -s)" == "Linux" ]] && LINK_LIBS="${LINK_LIBS} -lpthread -ldl"
	elif pkg-config --exists libcrypto 2>/dev/null; then
		INC="${INC} $(pkg-config --cflags libcrypto)"
		LINK_LIBS="${LINK_LIBS} $(pkg-config --libs libcrypto)"
	else
		echo "ERROR: the backup harnesses need OpenSSL's libcrypto (spec 087): install libssl-dev, or set" >&2
		echo "       OPENSSL_PREFIX to an install holding include/ and lib/libcrypto.a." >&2
		exit 1
	fi
	OPENSSL_READY=1
}

# --- libdeflate (the QAT_DEFLATE blocks' decoder, spec 101 E9) ----------------
# Not instrumented (it is fuzzed upstream): the one of OPENSSL_PREFIX's install when it holds one (vcpkg's has both),
# else its decompressor compiled from the sources of the version vcpkg pins, checked by the SHA512 vcpkg has for it.
LIBDEFLATE_VER=1.25
LIBDEFLATE_SHA512=fa02fa0a6d241d3f71cf4238a3ac58968cbea0b66613c1647d6eea575379d60e93f4647f8b3921e8c31322e20521aa9953213d5465f7d10a27c57bdd7186d318
ensure_libdeflate() {
	if [[ -n "${OPENSSL_PREFIX:-}" && -f "${OPENSSL_PREFIX}/lib/libdeflate.a" ]]; then
		LIBDEFLATE_INC="-I${OPENSSL_PREFIX}/include"
		LIBDEFLATE_LIB="${OPENSSL_PREFIX}/lib/libdeflate.a"
		return 0
	fi
	local dir="${WORK}/libdeflate-${LIBDEFLATE_VER}" archive="${WORK}/libdeflate.tar.gz" sum s
	if [[ ! -f "${dir}/libdeflate.h" ]]; then
		echo ">> fetching libdeflate v${LIBDEFLATE_VER}"
		curl -fsSL "https://github.com/ebiggers/libdeflate/archive/refs/tags/v${LIBDEFLATE_VER}.tar.gz" -o "${archive}"
		sum="$( (sha512sum "${archive}" 2>/dev/null || shasum -a 512 "${archive}") | cut -d' ' -f1)"
		[[ "${sum}" == "${LIBDEFLATE_SHA512}" ]] || { echo "ERROR: libdeflate's archive has SHA512 ${sum}" >&2; exit 1; }
		tar -xzf "${archive}" -C "${WORK}"
	fi
	LIBDEFLATE_LIB=""
	for s in deflate_decompress gzip_decompress crc32 utils arm/cpu_features x86/cpu_features; do
		"${CC}" -O2 -I"${dir}" -c "${dir}/lib/${s}.c" -o "${WORK}/libdeflate_${s//\//_}.o"
		LIBDEFLATE_LIB="${LIBDEFLATE_LIB} ${WORK}/libdeflate_${s//\//_}.o"
	done
	LIBDEFLATE_INC="-I${dir}"
}

# TARGETS selects which harnesses to build (default: all). Lets CI / run.sh /
# verification build a subset; e.g. TARGETS=browser_response builds offline.
# Every default target is built for the per-PR ClusterFuzzLite job, whose ONE
# fuzz-seconds budget (cflite-pr.yml) is split between the targets it runs:
# code_page (spec 091) shares it with the TDS harnesses, so each default target
# costs the others time.
TARGETS="${TARGETS:-browser_response tds_tokens utf16 envchange_txn login_response code_page}"
# TARGETS_EXTRA adds harnesses beside TARGETS without restating it: the weekly ClusterFuzzLite run
# (cflite-pr.yml's ubsan-weekly, through .clusterfuzzlite/extra_targets) adds the backup reader's,
# which the per-PR budget leaves out.
# Newlines, tabs and commas separate names as spaces do (a file of one name per line, a list
# written with commas), and a name no harness answers to fails the build by name: want() matches
# whole space-separated words, so a stray separator or a typo would otherwise build fewer harnesses
# than asked, green.
TARGETS="$(printf '%s %s' "${TARGETS}" "${TARGETS_EXTRA:-}" | tr ',\n\r\t' '    ')"
KNOWN_TARGETS=" browser_response tds_tokens utf16 envchange_txn login_response code_page bcp_encode row_stager backup_mtf backup_container backup_xpress backup_deflate backup_page backup_catalog backup_record backup_lob backup_cd backup_log backup_recovery backup_page_ci backup_versions backup_pvk backup_keyblob backup_enc_chain backup_cs_segment backup_cs_dictionary backup_cs_vld backup_cs_container backup_in_memory variant_envelope vector hierarchyid ssclrt ssclrt_write json_binary binxml "
for t in ${TARGETS}; do
	if [[ "${KNOWN_TARGETS}" != *" ${t} "* ]]; then
		echo "ERROR: unknown fuzz target '${t}' in TARGETS / TARGETS_EXTRA (known:${KNOWN_TARGETS})" >&2
		exit 1
	fi
done
want() { [[ " ${TARGETS} " == *" $1 "* ]]; }

# 1. SQL Browser response parser — standalone: no simdutf, no TDS sources, no
#    network needed to build (the offline-friendly PoC).
if want browser_response; then
	BR_OBJ="$(compile_objs br "${REPO}/src/connection/instance_resolver.cpp")"
	build_harness fuzz_browser_response fuzz_browser_response.cc ${BR_OBJ}
fi

# 2 & 3 decode server strings via simdutf-backed Utf16LEDecode.
if want tds_tokens || want utf16 || want envchange_txn; then
	ensure_simdutf
	TDS_OBJS="$(compile_objs tds "${TDS_DECODE_SRCS[@]}")"
	# 2. TDS token-stream decoder (COLMETADATA / ROW / type+length).
	want tds_tokens && build_harness fuzz_tds_tokens fuzz_tds_tokens.cc ${TDS_OBJS}
	# 3. UTF-16LE decoders (reuses the utf16.o compiled above).
	want utf16 && build_harness fuzz_utf16 fuzz_utf16.cc "${WORK}/tds_utf16.o"
	# 4. ENVCHANGE transaction-descriptor scan (FindBeginTxnDescriptor).
	want envchange_txn && build_harness fuzz_envchange_txn fuzz_envchange_txn.cc ${TDS_OBJS}
fi

# 5. LOGIN7 response parser (ParseLoginResponse) — pre-auth token stream; distinct
#    from tds_tokens' post-auth TokenParser. Needs tds_protocol/tds_packet, which
#    the decode set above does not compile, so build its own object set.
if want login_response; then
	ensure_simdutf
	LOGIN_OBJS="$(compile_objs login \
		"${TDS}/tds_protocol.cpp" "${TDS}/tds_packet.cpp" "${TDS}/tds_types.cpp" "${TDS}/encoding/utf16.cpp")"
	build_harness fuzz_login_response fuzz_login_response.cc ${LOGIN_OBJS}
fi

# 5b. SQL Server code-page decode kernels (spec 091): standalone, like utf16 — the module
#     has no DuckDB include; simdutf only for the harness's UTF-8 validity and UTF-16 checks.
if want code_page; then
	ensure_simdutf
	CP_OBJS="$(compile_objs cp "${REPO}/src/codec/code_page/code_page.cpp" "${REPO}/src/codec/code_page/code_page_avx2.cpp" \
		"${REPO}/src/codec/code_page/code_page_avx512.cpp" \
		"${REPO}/src/codec/code_page/code_page_tables.cpp")"
	build_harness fuzz_code_page fuzz_code_page.cc ${CP_OBJS}
fi

# 5b'. A sql_variant value's TDS envelope as a DuckDB VARIANT payload (spec 093 T1): standalone like
#      code_page, whose decoders it calls for a code-page string. Not a default target (the per-PR
#      budget is the TDS layer's); the weekly run fuzzes it through .clusterfuzzlite/extra_targets.
if want variant_envelope; then
	ensure_simdutf
	VE_OBJS="$(compile_objs ve "${REPO}/src/codec/variant/variant_envelope.cpp" "${REPO}/src/codec/code_page/code_page.cpp" \
		"${REPO}/src/codec/code_page/code_page_avx2.cpp" "${REPO}/src/codec/code_page/code_page_avx512.cpp" \
		"${REPO}/src/codec/code_page/code_page_tables.cpp")"
	build_harness fuzz_variant_envelope fuzz_variant_envelope.cc ${VE_OBJS}
fi

if want backup_cs_segment; then
	# Spec 088 task 2: a columnstore segment's RLE and bit-pack kernels (DuckDB-free).
	CS_SEGMENT_OBJS="$(compile_objs backup_cs_segment "${REPO}/src/backup/columnstore/cs_segment.cpp" "${REPO}/src/backup/backup_bytes.cpp")"
	build_harness fuzz_backup_cs_segment fuzz_backup_cs_segment.cc ${CS_SEGMENT_OBJS}
fi
if want backup_cs_dictionary; then
	# Spec 088 task 4: a columnstore's string dictionaries -- plain and Huffman pages (DuckDB-free).
	CS_DICTIONARY_OBJS="$(compile_objs backup_cs_dictionary "${REPO}/src/backup/columnstore/cs_dictionary.cpp" "${REPO}/src/backup/backup_bytes.cpp")"
	build_harness fuzz_backup_cs_dictionary fuzz_backup_cs_dictionary.cc ${CS_DICTIONARY_OBJS}
fi
if want backup_cs_vld; then
	# Spec 088 task 5: a columnstore segment of encoding 5 -- VLD pages, canonical ones (DuckDB-free).
	CS_VLD_OBJS="$(compile_objs backup_cs_vld "${REPO}/src/backup/columnstore/cs_vld.cpp" "${REPO}/src/backup/columnstore/cs_values.cpp" "${REPO}/src/backup/backup_xpress.cpp" "${REPO}/src/backup/backup_bytes.cpp")"
	build_harness fuzz_backup_cs_vld fuzz_backup_cs_vld.cc ${CS_VLD_OBJS}
fi
# 5b''. A geometry / geography value's MS-SSCLRT bytes as ISO WKB (spec 093 T5, D6): one source,
#       DuckDB-free. Not a default target either; the weekly run fuzzes it through
#       .clusterfuzzlite/extra_targets.
if want ssclrt; then
	SSCLRT_OBJS="$(compile_objs ssclrt "${REPO}/src/codec/clr/ssclrt_wkb.cpp")"
	build_harness fuzz_ssclrt fuzz_ssclrt.cc ${SSCLRT_OBJS}
fi
if want ssclrt_write; then
	# Spec 093 T6: the write kernel, checked against the read kernel it must feed.
	SSCLRT_WRITE_OBJS="$(compile_objs ssclrt_write "${REPO}/src/codec/clr/ssclrt_write.cpp" "${REPO}/src/codec/clr/ssclrt_wkb.cpp")"
	build_harness fuzz_ssclrt_write fuzz_ssclrt_write.cc ${SSCLRT_WRITE_OBJS}
fi
# 5b'''. A hierarchyid's bit string as its ToString() text (spec 093 T4, D5): one source, DuckDB-free.
#       Not a default target either; the weekly run fuzzes it through .clusterfuzzlite/extra_targets.
if want hierarchyid; then
	HID_OBJS="$(compile_objs hid "${REPO}/src/codec/clr/hierarchyid.cpp")"
	build_harness fuzz_hierarchyid fuzz_hierarchyid.cc ${HID_OBJS}
fi

# 5b''''''. An xml value's stored MS-BINXML form as its server text (spec 086 PR 4): one source, DuckDB-free.
if want binxml; then
	BINXML_OBJS="$(compile_objs binxml "${REPO}/src/codec/xml/binxml.cpp" "${REPO}/src/codec/xml/xml_compressed.cpp" "${REPO}/src/backup/backup_xpress.cpp" "${REPO}/src/backup/backup_bytes.cpp")"
	build_harness fuzz_binxml fuzz_binxml.cc ${BINXML_OBJS}
fi

# 5b'''''. SQL Server 2025's stored json value as its server text (spec 086 PR 6): one source, DuckDB-free.
if want json_binary; then
	JSON_OBJS="$(compile_objs json "${REPO}/src/codec/json/json_binary.cpp")"
	build_harness fuzz_json_binary fuzz_json_binary.cc ${JSON_OBJS}
fi
# 5b''''. A SQL Server vector(n) value (spec 093 T3): its bytes and its JSON text, standalone like
#       variant_envelope. The text parse is DuckDB's fast_float (namespace duckdb_fast_float), header-only:
#       the submodule's when it is checked out, else that file fetched at the submodule's commit (the
#       ClusterFuzzLite checkout has no submodules), as simdutf is fetched. Not a default target.
FAST_FLOAT_INC=""
ensure_fast_float() {
	[[ -n "${FAST_FLOAT_INC}" ]] && return 0
	local in_tree="${REPO}/duckdb/third_party/fast_float"
	if [[ -f "${in_tree}/fast_float/fast_float.h" ]]; then
		FAST_FLOAT_INC="-I${in_tree}"
		return 0
	fi
	local sha
	sha="$(git -C "${REPO}" ls-tree HEAD duckdb 2>/dev/null | awk '{print $3}')"
	[[ -n "${sha}" ]] || sha="v2.0.0"
	mkdir -p "${WORK}/fast_float/fast_float"
	echo ">> fetching DuckDB's fast_float.h at ${sha}"
	curl -fsSL "https://raw.githubusercontent.com/duckdb/duckdb/${sha}/third_party/fast_float/fast_float/fast_float.h" \
		-o "${WORK}/fast_float/fast_float/fast_float.h"
	FAST_FLOAT_INC="-I${WORK}/fast_float"
}
if want vector; then
	ensure_fast_float
	INC="${INC} ${FAST_FLOAT_INC}"
	VEC_OBJS="$(compile_objs vec "${REPO}/src/codec/sql_vector/vector_bytes.cpp")"
	build_harness fuzz_vector fuzz_vector.cc ${VEC_OBJS}
fi

# 5c. The backup reader (spec 085): the MTF walk and header fields, the MSSQLBAK container (chain,
#     tail, media label, data set, resync search), the MS_XPRESS decoder, and the page index with the
#     allocation map, and the pages (backup_page: the index notes a log backup's carried pages by their headers,
#     spec 090 C2b). DuckDB-free like the TDS layer (D15), and without zstd (fuzzed upstream: the
#     container harness hands ZSTD blocks to a copying decoder). Not in the default TARGETS, so the
#     per-PR fuzzing budget stays the TDS layer's: `make fuzz-backup-replay` replays their corpora,
#     scripts/ci/leak_check.sh runs them in the Linux leak-check lane, and the weekly UBSan
#     ClusterFuzzLite run fuzzes them (TARGETS_EXTRA, from .clusterfuzzlite/extra_targets).
BACKUP="${REPO}/src/backup"
BACKUP_SRCS=(
	"${BACKUP}/backup_bytes.cpp"
	"${BACKUP}/backup_mtf.cpp"
	"${BACKUP}/backup_filestream.cpp"
	"${BACKUP}/backup_set.cpp"
	"${BACKUP}/backup_container.cpp"
	"${BACKUP}/backup_crypto.cpp"
	"${BACKUP}/backup_xpress.cpp"
	"${BACKUP}/backup_page_index.cpp"
	"${BACKUP}/backup_page.cpp"
	"${BACKUP}/backup_pass_search.cpp"
	"${BACKUP}/backup_allocation.cpp"
	"${BACKUP}/backup_record.cpp"
)
# The catalog reader (PR 2b): records, IAM chains, the boot page (its collation lookup takes
# spec 091's generated tables), the system base tables, sql_variant, LOB trees, the model; and the CD
# records (spec 086), which the system-table reader takes as the scan does (a compressed system table); and a
# clustered columnstore's catalog (spec 088), which the model describes a CCI's rowgroups by.
BACKUP_CATALOG_SRCS=(
	"${BACKUP}/backup_cd_record.cpp"
	"${BACKUP}/backup_cd_writer.cpp"
	"${BACKUP}/backup_boot.cpp"
	"${BACKUP}/backup_collation.cpp"
	"${REPO}/src/codec/code_page/code_page_tables.cpp"
	"${BACKUP}/backup_iam.cpp"
	"${BACKUP}/backup_system_tables.cpp"
	"${BACKUP}/backup_versions.cpp"
	"${BACKUP}/backup_sql_variant.cpp"
	"${BACKUP}/backup_lob.cpp"
	"${BACKUP}/backup_catalog_model.cpp"
	"${BACKUP}/backup_graph.cpp"
	"${BACKUP}/columnstore/cs_catalog.cpp"
)
# Values stored off row (PR 3): the walker above and the `_mssql_lob` map.
BACKUP_LOB_SRCS=("${BACKUP}/backup_lob_map.cpp")
# The log tail (spec 085 PR 5): its blocks and records, and D11's summary of them.
BACKUP_LOG_SRCS=("${BACKUP}/backup_log_tail.cpp" "${BACKUP}/backup_log_map.cpp" "${BACKUP}/backup_fuzzy.cpp"
	"${BACKUP}/backup_aborted.cpp")
BACKUP_OBJS=""
if want backup_mtf || want backup_container || want backup_xpress || want backup_page || want backup_catalog ||
	want backup_record || want backup_lob || want backup_cd || want backup_log || want backup_recovery ||
	want backup_page_ci || want backup_versions || want backup_pvk || want backup_keyblob || want backup_enc_chain || want backup_cs_container ||
	want backup_in_memory; then
	ensure_openssl
	BACKUP_OBJS="$(compile_objs backup "${BACKUP_SRCS[@]}")"
fi
want backup_mtf && build_harness fuzz_backup_mtf fuzz_backup_mtf.cc ${BACKUP_OBJS}
want backup_container && build_harness fuzz_backup_container fuzz_backup_container.cc ${BACKUP_OBJS}
want backup_xpress && build_harness fuzz_backup_xpress fuzz_backup_xpress.cc ${BACKUP_OBJS}
# Spec 101 E9: a QAT_DEFLATE block's gzip members, over libdeflate itself.
if want backup_deflate; then
	ensure_libdeflate
	(
		INC="${INC} ${LIBDEFLATE_INC}"
		DEFLATE_OBJS="$(compile_objs backup_deflate "${BACKUP}/backup_deflate.cpp" "${BACKUP}/backup_bytes.cpp")"
		build_harness fuzz_backup_deflate fuzz_backup_deflate.cc ${DEFLATE_OBJS} ${LIBDEFLATE_LIB}
	)
fi
want backup_page && build_harness fuzz_backup_page fuzz_backup_page.cc ${BACKUP_OBJS}
# Spec 087 (task 8): a PVK private key, a PLAINTEXTKEYBLOB, an encrypted container (backup encryption, a TDE
# database's compressed backup).
want backup_pvk && build_harness fuzz_backup_pvk fuzz_backup_pvk.cc ${BACKUP_OBJS}
want backup_keyblob && build_harness fuzz_backup_keyblob fuzz_backup_keyblob.cc ${BACKUP_OBJS}
want backup_enc_chain && build_harness fuzz_backup_enc_chain fuzz_backup_enc_chain.cc ${BACKUP_OBJS}
if want backup_catalog || want backup_record || want backup_lob || want backup_cd || want backup_log || want backup_page_ci || want backup_versions ||
	want backup_cs_container || want backup_recovery || want backup_in_memory; then
	BACKUP_CATALOG_OBJS="$(compile_objs backup_catalog "${BACKUP_CATALOG_SRCS[@]}")"
fi
want backup_catalog && build_harness fuzz_backup_catalog fuzz_backup_catalog.cc ${BACKUP_OBJS} ${BACKUP_CATALOG_OBJS}
# The records of user tables (PR 2d): ReadRecord, RowVarCount, ForwardedFrom, LocateValue, DecodeRecord.
want backup_record && build_harness fuzz_backup_record fuzz_backup_record.cc ${BACKUP_OBJS} ${BACKUP_CATALOG_OBJS}
# Values stored off row (PR 3): ParseOffRowPointer, WalkLob in both modes, AppendLobMap / ParseLobMap.
if want backup_lob; then
	BACKUP_LOB_OBJS="$(compile_objs backup_lob "${BACKUP_LOB_SRCS[@]}")"
	build_harness fuzz_backup_lob fuzz_backup_lob.cc ${BACKUP_OBJS} ${BACKUP_CATALOG_OBJS} ${BACKUP_LOB_OBJS}
fi
# A columnstore blob's container (spec 088, the review of #705's B4): UnwrapBlob -- its frame table, MS-XCA or raw
# frames -- and a segment's head read through a blob (ReadSegmentHead, the review of #750). cs_container.cpp's other
# functions read pages and LOB trees: linked with the catalog's objects, and the segment's and VLD's for the head.
if want backup_cs_container; then
	CS_CONTAINER_OBJS="$(compile_objs backup_cs_container "${REPO}/src/backup/columnstore/cs_container.cpp" \
		"${REPO}/src/backup/columnstore/cs_segment.cpp" "${REPO}/src/backup/columnstore/cs_vld.cpp" \
		"${REPO}/src/backup/columnstore/cs_values.cpp")"
	build_harness fuzz_backup_cs_container fuzz_backup_cs_container.cc ${BACKUP_OBJS} ${BACKUP_CATALOG_OBJS} ${CS_CONTAINER_OBJS}
fi
# A memory-optimized table's bytes (spec 101 part 2): the log's LOP_HK operations, a checkpoint file's rows and pieces, a
# table's description, a value converted between types.
if want backup_in_memory; then
	IN_MEMORY_OBJS="$(compile_objs backup_in_memory "${BACKUP}/backup_checkpoint.cpp" "${BACKUP}/backup_in_memory.cpp" \
		"${BACKUP}/backup_in_memory_value.cpp" "${REPO}/src/codec/code_page/code_page.cpp" \
		"${REPO}/src/codec/code_page/code_page_avx2.cpp" "${REPO}/src/codec/code_page/code_page_avx512.cpp")"
	build_harness fuzz_backup_in_memory fuzz_backup_in_memory.cc ${BACKUP_OBJS} ${BACKUP_CATALOG_OBJS} ${IN_MEMORY_OBJS}
fi
# ROW-compressed records (spec 086 PR 1): ReadCdRecord, CdRow::Read, DecodeCompressedUnicode, DecodeVardecimal.
# (backup_cd_record.cpp is among the catalog's sources: the system-table reader takes CD records too.)
want backup_cd && build_harness fuzz_backup_cd fuzz_backup_cd.cc ${BACKUP_OBJS} ${BACKUP_CATALOG_OBJS}
# The log tail (spec 085 PR 5): ParseLogBlock, RestoreSectorParity, RowLogElements, LogTailCursor,
# SummarizeLogTail.
if want backup_log || want backup_recovery; then
	BACKUP_LOG_OBJS="$(compile_objs backup_log "${BACKUP_LOG_SRCS[@]}")"
fi
want backup_log && build_harness fuzz_backup_log fuzz_backup_log.cc ${BACKUP_OBJS} ${BACKUP_CATALOG_OBJS} ${BACKUP_LOG_OBJS}
# Spec 090's restore mode: RecoveredPage (FromCopy, Render, StoredRecordLength) and one row record redone or undone
# over it (RedoRowRecord, UndoRowRecord).
if want backup_recovery; then
	BACKUP_RECOVERY_OBJS="$(compile_objs backup_recovery "${BACKUP}/backup_recovery.cpp")"
	build_harness fuzz_backup_recovery fuzz_backup_recovery.cc ${BACKUP_OBJS} ${BACKUP_CATALOG_OBJS} ${BACKUP_LOG_OBJS} \
		${BACKUP_RECOVERY_OBJS}
fi

# PAGE compression (spec 086 PR 2): ReadPageCompression, and CdRow::Read with a page's compression information.
want backup_page_ci && build_harness fuzz_backup_page_ci fuzz_backup_page_ci.cc ${BACKUP_OBJS} ${BACKUP_CATALOG_OBJS}
# A row's versions under accelerated database recovery: VersionResolver::Resolve and PageHolds.
want backup_versions && build_harness fuzz_backup_versions fuzz_backup_versions.cc ${BACKUP_OBJS} ${BACKUP_CATALOG_OBJS}

# 6. The STAGED read path (spec 059 D4): parser in raw-row mode feeding
#    codec::staging::RowStager. Deliberately NOT in the default TARGETS — it is
#    the only harness here that links libduckdb, because the stager writes into
#    duckdb::Vector, and a sanitizer build of DuckDB is far too heavy for the
#    per-PR ClusterFuzzLite run. Build it where a libduckdb already exists:
#
#      MSSQL_DUCKDB_INC=duckdb/src/include MSSQL_DUCKDB_LIB=build/release/src \
#      TARGETS=row_stager fuzz/build.sh
#
#    Then run it like any other libFuzzer target; see fuzz/README.md.
# The two libduckdb-linked harnesses share this setup. Appends the DuckDB
# include paths to INC exactly once, so asking for both targets in one
# invocation does not duplicate them.
DUCKDB_INC_READY=""
ensure_duckdb_inc() {  # $1 = target name, for the error message
	[[ -n "${DUCKDB_INC_READY}" ]] && return 0
	if [[ -z "${MSSQL_DUCKDB_INC:-}" || -z "${MSSQL_DUCKDB_LIB:-}" ]]; then
		echo "ERROR: $1 needs MSSQL_DUCKDB_INC and MSSQL_DUCKDB_LIB (a built libduckdb)." >&2
		exit 1
	fi
	# DuckDB 2.0's function.hpp includes "fmt/core.h", which lives outside
	# src/include. Every standalone compile recipe carries the same extra -I;
	# derive it from MSSQL_DUCKDB_INC (<duckdb>/src/include) so the documented
	# invocation keeps working, and allow an override for unusual layouts.
	MSSQL_DUCKDB_FMT_INC="${MSSQL_DUCKDB_FMT_INC:-${MSSQL_DUCKDB_INC}/../../third_party/fmt/include}"
	if [[ ! -f "${MSSQL_DUCKDB_FMT_INC}/fmt/core.h" ]]; then
		echo "ERROR: cannot find fmt/core.h under ${MSSQL_DUCKDB_FMT_INC}." >&2
		echo "       Set MSSQL_DUCKDB_FMT_INC to <duckdb>/third_party/fmt/include." >&2
		exit 1
	fi
	INC="${INC} -I${MSSQL_DUCKDB_INC} -I${MSSQL_DUCKDB_FMT_INC}"
	DUCKDB_INC_READY=1
}

if want row_stager; then
	ensure_duckdb_inc row_stager
	ensure_simdutf
	STAGER_SRCS=(
		"${REPO}/src/codec/staging/row_stager.cpp"
		"${REPO}/src/codec/staging/column_staging.cpp"
		"${REPO}/src/codec/staging/column_ops.cpp"
		"${TDS}/tds_token_parser.cpp"
		"${TDS}/tds_row_reader.cpp"
		"${TDS}/tds_column_metadata.cpp"
		"${TDS}/tds_types.cpp"
		"${TDS}/encoding/utf16.cpp"
		"${TDS}/encoding/datetime_encoding.cpp"
		"${TDS}/encoding/decimal_encoding.cpp"
		"${TDS}/encoding/guid_encoding.cpp"
		"${TDS}/encoding/bcp_row_encoder.cpp"
		"${TDS}/encoding/type_converter.cpp"
		"${REPO}/src/dml/insert/mssql_value_serializer.cpp"
	)
	# The family codecs supply the finalize kernels, the code-page module one of them.
	for f in "${REPO}"/src/codec/*.cpp "${REPO}"/src/codec/code_page/*.cpp "${REPO}"/src/codec/variant/*.cpp \
		"${REPO}"/src/codec/sql_vector/*.cpp; do
		STAGER_SRCS+=("${f}")
	done
	ensure_fast_float  # src/codec/sql_vector (spec 093 T3)
	INC="${INC} ${FAST_FLOAT_INC}"
	STAGER_OBJS="$(compile_objs stager "${STAGER_SRCS[@]}")"
	echo ">> linking fuzz_row_stager"
	"${CXX}" ${CXXFLAGS} ${INC} ${SIMDUTF_INC} \
		"${HERE}/fuzz_row_stager.cc" ${STAGER_OBJS} "${SIMDUTF_OBJ}" \
		-L"${MSSQL_DUCKDB_LIB}" -lduckdb ${FUZZ_ENGINE} -o "${OUT}/fuzz_row_stager"
fi

# 7. The BCP/PLP WRITE path — the first harness here pointed outbound. Drives
#    codec::string::PlanColumn + ScatterVarBlock (the columnar path COPY / CTAS /
#    INSERT-via-BCP take) against the per-row EncodeToBcp / EncodeToBcpUtf8, with
#    three oracles of its own: the frame must account for itself, the two paths
#    must agree byte for byte, and the payload must decode back to a prefix of
#    the source. See the header of fuzz_bcp_encode.cc for why ASan alone is not
#    an oracle on this side.
#
#    Links libduckdb for the same reason row_stager does (the encoders read
#    duckdb::Vector), so it is likewise NOT in the default TARGETS:
#
#      MSSQL_DUCKDB_INC=duckdb/src/include MSSQL_DUCKDB_LIB=build/release/src \
#      TARGETS=bcp_encode fuzz/build.sh
if want bcp_encode; then
	ensure_duckdb_inc bcp_encode
	ensure_simdutf
	ENCODE_SRCS=(
		"${TDS}/encoding/utf16.cpp"
		"${TDS}/encoding/datetime_encoding.cpp"
		"${TDS}/encoding/decimal_encoding.cpp"
		"${TDS}/encoding/guid_encoding.cpp"
		"${TDS}/encoding/bcp_row_encoder.cpp"
		"${TDS}/encoding/type_converter.cpp"
		"${TDS}/tds_types.cpp"
		"${TDS}/tds_column_metadata.cpp"
		"${REPO}/src/codec/staging/column_staging.cpp"
		"${REPO}/src/codec/staging/column_ops.cpp"
		"${REPO}/src/dml/insert/mssql_value_serializer.cpp"
	)
	# The family codecs: string_codec.cpp is the target, and the dispatchers
	# beside it (literal_format, type_family) are what it links against, and it
	# calls the code-page module.
	for f in "${REPO}"/src/codec/*.cpp "${REPO}"/src/codec/code_page/*.cpp "${REPO}"/src/codec/variant/*.cpp \
		"${REPO}"/src/codec/sql_vector/*.cpp; do
		ENCODE_SRCS+=("${f}")
	done
	ensure_fast_float  # src/codec/sql_vector (spec 093 T3)
	INC="${INC} ${FAST_FLOAT_INC}"
	ENCODE_OBJS="$(compile_objs encode "${ENCODE_SRCS[@]}")"
	echo ">> linking fuzz_bcp_encode"
	"${CXX}" ${CXXFLAGS} ${INC} ${SIMDUTF_INC} \
		"${HERE}/fuzz_bcp_encode.cc" ${ENCODE_OBJS} "${SIMDUTF_OBJ}" \
		-L"${MSSQL_DUCKDB_LIB}" -lduckdb ${FUZZ_ENGINE} -o "${OUT}/fuzz_bcp_encode"
fi

# --- seed corpora + dictionary (OSS-Fuzz packages these next to the binary) ---
for t in browser_response tds_tokens utf16 envchange_txn login_response code_page bcp_encode \
	backup_mtf backup_container backup_xpress backup_deflate backup_page backup_catalog backup_record backup_lob backup_cd backup_log backup_recovery backup_page_ci backup_versions \
	backup_pvk backup_keyblob backup_enc_chain backup_cs_segment backup_cs_dictionary backup_cs_vld backup_cs_container backup_in_memory variant_envelope vector hierarchyid ssclrt ssclrt_write json_binary binxml; do
	# Only the corpora of the targets this build makes: OSS-Fuzz pairs a zip with its binary.
	want "${t}" || continue
	if [[ -d "${HERE}/corpus/${t}" ]]; then
		( cd "${HERE}/corpus/${t}" && zip -qr "${OUT}/fuzz_${t}_seed_corpus.zip" . ) || true
	fi
done
# tds.dict guides every TDS token-stream harness. Mirror fuzz/run.sh, which
# applies it to all non-browser_response targets, so CFLite fuzzers get the same
# guidance as the local AFL++ campaign.
for t in tds_tokens utf16 envchange_txn login_response row_stager; do
	cp -f "${HERE}/tds.dict" "${OUT}/fuzz_${t}.dict" 2>/dev/null || true
done

echo ">> done. fuzzers in ${OUT}:"
ls -1 "${OUT}" | sed 's/^/   /'
