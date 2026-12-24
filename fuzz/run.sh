#!/usr/bin/env bash
# Local deep-discovery campaign with AFL++ (CmpLog/RedQueen + dictionary),
# N parallel cores, ASan + UBSan. Intended to run INSIDE fuzz/Dockerfile (Linux);
# do not run on the macOS host.
#
#   fuzz/run.sh <target> [seconds] [cores]
#     <target>  : browser_response | tds_tokens | utf16 | envchange_txn | login_response
#                 | code_page
#                 | backup_mtf | backup_container | backup_xpress | backup_page | backup_catalog
#                 | backup_record | backup_lob   (spec 085; built here through TARGETS)
#                 | backup_cd                    (spec 086 PR 1)
#                 | backup_cs_segment            (spec 088 task 2)
#                 | backup_cs_dictionary         (spec 088 task 4)
#                 | backup_cs_vld                (spec 088 task 5)
#                 | backup_cs_container          (spec 088 task 8)
#                 | backup_in_memory             (spec 101 part 2)
#                 | backup_deflate               (spec 101 part 3)
#                 | backup_log                   (spec 085 PR 5)
#                 | backup_recovery              (spec 090 PR 1)
#                 | backup_versions              (accelerated database recovery)
#                 | backup_page_ci               (spec 086 PR 2)
#                 | backup_pvk | backup_keyblob | backup_enc_chain   (spec 087)
#                 | variant_envelope              (spec 093 T1; likewise)
#                 | vector                        (spec 093 T3; likewise)
#                 | hierarchyid                   (spec 093 T4; likewise)
#                 | ssclrt                        (spec 093 T5; likewise)
#                 | ssclrt_write                  (spec 093 T6; likewise)
#                 | json_binary                   (spec 086 PR 6; likewise)
#                 | binxml                        (spec 086 PR 4; likewise)
#                 (default: browser_response)
#     seconds   : per-core wall-clock budget (default: 0 = run until Ctrl-C)
#     cores     : parallel instances (default: nproc, capped at 8)
#
# Findings persist under fuzz/findings/<target>/ (queue = corpus, crashes = bugs).
set -euo pipefail

TARGET="${1:-browser_response}"
DURATION="${2:-0}"
CORES="${3:-$(( $(nproc) < 8 ? $(nproc) : 8 ))}"

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
case "${TARGET}" in
	browser_response|tds_tokens|utf16|envchange_txn|login_response|code_page) ;;
	backup_mtf|backup_container|backup_xpress|backup_deflate|backup_page|backup_catalog|backup_record|backup_lob|backup_cd|backup_log|backup_recovery|backup_versions|backup_page_ci|backup_pvk|backup_keyblob|backup_enc_chain|backup_cs_segment|backup_cs_dictionary|backup_cs_vld|backup_cs_container|backup_in_memory|variant_envelope|vector|hierarchyid|ssclrt|ssclrt_write|json_binary|binxml)
		# Not in build.sh's default TARGETS (the per-PR budget is the TDS layer's): build this one.
		export TARGETS="${TARGET}" ;;
	*) echo "unknown target '${TARGET}' (browser_response|tds_tokens|utf16|envchange_txn|login_response|code_page|backup_*|variant_envelope|vector|hierarchyid|ssclrt|ssclrt_write|json_binary|binxml)"; exit 2 ;;
esac
BIN="fuzz_${TARGET}"
# AFL++'s compiler wrappers print their banners on stdout, which build.sh's compile_objs captures as
# object paths: keep them quiet.
export AFL_QUIET=1

# AFL++ driver: compile libFuzzer-style harnesses for afl-fuzz.
DRIVER="$(find / -name 'libAFLDriver.a' 2>/dev/null | head -1)"
[[ -n "${DRIVER}" ]] || { echo "ERROR: libAFLDriver.a not found (need the aflplusplus image)"; exit 1; }

echo "== Building ${BIN} (AFL++ instrumented + CmpLog), ASan+UBSan =="
# (1) Primary instrumented build.
CC=afl-clang-fast CXX=afl-clang-fast++ \
	LIB_FUZZING_ENGINE="${DRIVER}" \
	OUT="${HERE}/out" WORK="${HERE}/work" \
	bash "${HERE}/build.sh"

# (2) CmpLog/RedQueen build (auto-solves magic-byte and length guards).
AFL_LLVM_CMPLOG=1 CC=afl-clang-fast CXX=afl-clang-fast++ \
	LIB_FUZZING_ENGINE="${DRIVER}" \
	OUT="${HERE}/out/cmplog" WORK="${HERE}/work/cmplog" \
	bash "${HERE}/build.sh"

FIND="${HERE}/findings/${TARGET}"
SEED="${HERE}/corpus/${TARGET}"
mkdir -p "${FIND}"
[[ -d "${SEED}" && -n "$(ls -A "${SEED}" 2>/dev/null)" ]] || { mkdir -p "${SEED}"; printf '\x05\x00\x00' > "${SEED}/min"; }

DICT_ARG=()
# The TDS token dictionary means nothing to the browser datagram, to code-page bytes or to a backup.
[[ -f "${HERE}/tds.dict" && "${TARGET}" != "browser_response" && "${TARGET}" != "code_page" &&
	"${TARGET}" != backup_* ]] && DICT_ARG=(-x "${HERE}/tds.dict")
TMOUT_ARG=()
[[ "${DURATION}" != "0" ]] && TMOUT_ARG=(-V "${DURATION}")

echo "== Launching ${CORES} AFL++ instances on ${TARGET} (CmpLog, dict=${#DICT_ARG[@]} args) =="
common=(-i "${SEED}" -o "${FIND}" -c "${HERE}/out/cmplog/${BIN}" "${DICT_ARG[@]}" "${TMOUT_ARG[@]}")

# Main instance in the foreground; secondaries in the background.
for i in $(seq 2 "${CORES}"); do
	AFL_AUTORESUME=1 afl-fuzz "${common[@]}" -S "fuzzer${i}" -- "${HERE}/out/${BIN}" >/dev/null 2>&1 &
done
AFL_AUTORESUME=1 afl-fuzz "${common[@]}" -M fuzzer1 -- "${HERE}/out/${BIN}"

echo "== Done. Corpus: ${FIND}/fuzzer*/queue   Crashes: ${FIND}/fuzzer*/crashes =="
