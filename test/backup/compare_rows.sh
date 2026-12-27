#!/usr/bin/env bash
# Spec 085 PR 2d: every quiet full set of one version's oracle output restored on a throwaway server of
# that version, one at a time, and its tables compared with mssql_backup_scan (compare_rows.py).
#
#   VERSION=2022 DUCKDB=build/release/duckdb test/backup/compare_rows.sh /tmp/bak/2022
#
# DIR is generate.sh's OUT for that version (sets.txt, the backups, <set>.filelistonly.txt); in the lane
# it is downloaded from R2 first. The sets compared are the quiet full ones (QUIET below, those present):
# the load fixture's backups taken under its workload are fuzzy, and their tables differ from a RESTORE
# (which replays the tail) as copied -- only load_base, taken before the workload, is compared so; they are compared
# read with recovery := true (spec 090's restore mode, RECOVERY below), and checked for D11's status (FUZZY). The
# server's image is images.txt's for VERSION, by digest; its password is generated here and reaches
# docker and DuckDB by environment variable, never a command line.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
DIR="$(cd "${1:?usage: compare_rows.sh DIR}" && pwd)"
: "${VERSION:?set VERSION (2017, 2019, 2022 or 2025)}"
DUCKDB="${DUCKDB:-build/release/duckdb}"
# PARTS: what this run compares, any of rows (QUIET, OVERLAYS, FUZZY, RECOVERY and their overlays: the sets restored
# and their tables read), log (LOG_SETS: every set's log against fn_dump_dblog), chain (RECOVERY_CHAIN: every
# version of a history) and lake (LAKE_CHAIN: the same of the histories made for mssql_backup_apply); all by default. A part left out empties its lists, whatever they were set to -- the
# oracle lane runs each part as a job of its own, on a server of its own.
PARTS="${PARTS-rows log chain lake}"
[ -n "${PARTS//[[:space:]]/}" ] || { echo "ERROR: PARTS is empty: nothing to compare" >&2; exit 1; }
for part in ${PARTS}; do
	case "${part}" in rows | log | chain | lake) ;; *) { echo "ERROR: PARTS: '${part}' is not rows, log, chain or lake" >&2; exit 1; } ;; esac
done
case " ${PARTS} " in *" rows "*) ;; *)
	QUIET="" OVERLAYS="" FUZZY="" FUZZY_OVERLAYS="" RECOVERY="" RECOVERY_OVERLAYS="" ;;
esac
case " ${PARTS} " in *" log "*) ;; *) LOG_SETS="" ;; esac
case " ${PARTS} " in *" chain "*) ;; *) RECOVERY_CHAIN="" ;; esac
case " ${PARTS} " in *" lake "*) ;; *) LAKE_CHAIN="" ;; esac
# APPLY: whether the chains are applied to DuckLakes too (compare_apply.py, below): asked before a server is started.
APPLY="${APPLY-1}"
if [ -n "${RECOVERY_CHAIN-all}${LAKE_CHAIN-all}" ] && [ "${APPLY}" != 0 ] && ! "${DUCKDB}" -no-agent -bail -c "LOAD ducklake" >/dev/null 2>&1; then
	echo "ERROR: ${DUCKDB} has no DuckLake (make backup-oracle-build links it in), or set APPLY=0" >&2
	exit 1
fi
QUIET="${QUIET-full init_over_full catalog_full partition_full files_full files_removed large_xpress load_base rows_full dbcs_full lob_full lob_xpress cd_full cd_xpress page_full page_xpress sparse_full names_full diffs_full clr_types_full variant_full datetime2_full xml_full undo_keys_base row_window_after page_window_after xml_window_after keys_full moves_full vardecimal_full in_memory_full in_memory_xpress in_memory_alter_full always_encrypted_full}"
# Spec 085 PR 4c: the full + differential pairs of overlays.txt (name|full set|differential set) compared
# too: the full restored WITH NORECOVERY, the differential WITH RECOVERY, against
# mssql_backup_scan(full, diff := differential).
# Spec 101 part 2: in_memory's and in_memory_alter's sets and pairs, memory-optimized tables beside disk-based ones.
OVERLAYS="${OVERLAYS-diffs_over init_over_over diffs_over_xpress page_over sparse_over clr_types_over variant_over datetime2_over xml_over keys_over moves_over vardecimal_over in_memory_over in_memory_alter_over table_kinds_over torn_over always_encrypted_over}"
# Sets and pairs of fixtures expected, a missing one a failure, as an overlay is (review of #712: a set that stopped
# being made would have gone uncompared): the columnstore ones (spec 088) on every version -- below 2022 their scripts
# rewritten by gen/before_2022.py (GENERATE_SERIES, a UTF-8 collation), task 8 --, vector (spec 093 T8d) and json
# (spec 086 PR 6) on 2025's. Not added to a QUIET='' / OVERLAYS='' (nothing compared).
QUIET_CS="${QUIET_CS-columnstore_full columnstore_more_full columnstore_rebuild_full}"
QUIET_GATED="${QUIET_GATED-columnstore_gated_full xml_compression_full}"  # 2022 and 2025: the version-gated columnstore cells (task 8), XML_COMPRESSION
QUIET_2025="${QUIET_2025-vector_full json_full sets_zstd_1}"
OVERLAYS_CS="${OVERLAYS_CS-columnstore_more_over columnstore_rebuild_over}"
OVERLAYS_GATED="${OVERLAYS_GATED-xml_compression_over}"	 # 2022 and 2025
OVERLAYS_2025="${OVERLAYS_2025-vector_over json_over sets_zstd_over}"
# Spec 101 part 1 on every version: files of several backup sets, each set restored WITH FILE = n (positions.txt) --
# a later full, another database's, and every pair of one file.
QUIET_SETS="${QUIET_SETS-sets_plain_1 sets_plain_4 sets_comp_1 sets_stripe_1}"
# Kinds of table no other fixture holds (table_kinds) on every version, its tables compared whole (WHOLE, WHOLE_2022), and
# pages under TORN_PAGE_DETECTION (torn_page), the whole backups beside the partial ones (partial).
QUIET_KINDS="${QUIET_KINDS-table_kinds_full torn_plain torn_full pa_full pa_full_2 pa_full_3 pp_whole_1 pp_whole_2 pp_whole_3}"
OVERLAYS_SETS="${OVERLAYS_SETS-sets_plain_over sets_comp_over sets_stripe_over}"
# Tables a quiet set must compare whole (set=schema.table,...): listed, not skipped, no column left out -- the
# version-gated cells a fixture exists for fail if they become unreadable, not pass with the rest (the review of #793).
# WHOLE_2022 adds 2022's and 2025's, WHOLE_2025 2025's. A queue is named as such (its messages compared with its view).
# An overlay pair's entries go by the pair's name.
WHOLE="${WHOLE-always_encrypted_full=dbo.src,dbo.ae_heap,dbo.ae_key,dbo.ae_det_key,dbo.ae_row,dbo.ae_page,dbo.ae_part,dbo.ae_cs,dbo.ae_alter always_encrypted_over=dbo.src,dbo.ae_heap,dbo.ae_key,dbo.ae_det_key,dbo.ae_row,dbo.ae_page,dbo.ae_part,dbo.ae_cs,dbo.ae_alter torn_plain=dbo.torn_before,dbo.torn_key,dbo.torn_heap,dbo.torn_page,dbo.torn_cs,dbo.torn_lob torn_full=dbo.torn_before,dbo.torn_key,dbo.torn_heap,dbo.torn_page,dbo.torn_cs,dbo.torn_lob torn_over=dbo.torn_before,dbo.torn_key,dbo.torn_heap,dbo.torn_page,dbo.torn_cs,dbo.torn_lob columnstore_gated_full=dbo.cs_ordered xml_compression_full=dbo.src,dbo.xc_heap,dbo.xc_key,dbo.xc_row,dbo.xc_page,dbo.xc_after,dbo.xc_off,dbo.xc_part vardecimal_full=dbo.vd_heap,dbo.vd_many,dbo.vd_dup,dbo.vd_key,dbo.vd_after,dbo.vd_none,dbo.vd_plain,dbo.vd_off,dbo.def_plain,dbo.def_cd table_kinds_full=dbo.ct_item,dbo.ct_before,dbo.ct_row,dbo.ct_page,dbo.cdc_item,cdc.dbo_cdc_item_CT,cdc.lsn_time_mapping,dbo.tk_target_q,dbo.g_person,dbo.g_friend,dbo.g_ends,dbo.g_new,dbo.g_row,dbo.g_page,dbo.g_cs table_kinds_over=dbo.ct_item,dbo.ct_before,dbo.ct_row,dbo.ct_page,dbo.cdc_item,cdc.dbo_cdc_item_CT,cdc.lsn_time_mapping,dbo.tk_target_q,dbo.g_person,dbo.g_friend,dbo.g_ends,dbo.g_new,dbo.g_row,dbo.g_page,dbo.g_cs in_memory_full=dbo.m_rows,dbo.m_hash,dbo.m_schema_only in_memory_alter_full=dbo.a_types,dbo.a_wide,dbo.a_key1,dbo.a_guid,dbo.a_text,dbo.a_long,dbo.a_steps in_memory_alter_over=dbo.a_types,dbo.a_wide,dbo.a_key1,dbo.a_guid,dbo.a_text,dbo.a_long,dbo.a_steps}"
WHOLE_2022="${WHOLE_2022-table_kinds_full=dbo.l_account,dbo.l_account_history,dbo.l_audit table_kinds_over=dbo.l_account,dbo.l_account_history,dbo.l_audit}"
WHOLE_2025="${WHOLE_2025-columnstore_gated_full=dbo.cs_json,dbo.cs_vector}"
of_set() {	# $1 = set, $2 = a list of set=tables entries: the set's tables
	printf '%s\n' $2 | awk -F= -v n="$1" '$1 == n { print $2 }'
}
whole_of() {	# $1 = a set or an overlay pair: its tables to compare whole on this version
	local lists="${WHOLE}"
	case "${VERSION}" in 2022 | 2025) lists="${lists} ${WHOLE_2022}" ;; esac
	[ "${VERSION}" != 2025 ] || lists="${lists} ${WHOLE_2025}"
	of_set "$1" "${lists}" | paste -sd, -
}
# Accelerated database recovery (adr) from 2019: every table whole, the rows of aborted transactions resolved.
QUIET_ADR="${QUIET_ADR-adr_full adr_versions_full adr_columnstore_full}"
OVERLAYS_ADR="${OVERLAYS_ADR-adr_over adr_columnstore_over}"
WHOLE_ADR="${WHOLE_ADR-adr_versions_full=dbo.f_heap,dbo.f_heap_row,dbo.f_heap_page,dbo.r_key,dbo.r_key_row,dbo.r_key_page,dbo.e_key,dbo.e_key_row,dbo.e_key_page adr_full=dbo.a_key,dbo.a_heap,dbo.a_heap_row,dbo.a_heap_page,dbo.a_key_page,dbo.a_lob,dbo.a_twice,dbo.a_save,dbo.d_add,dbo.d_drop,dbo.d_alter,dbo.d_gone,dbo.d_name,dbo.d_trunc,dbo.d_rebuild,dbo.m_heap,dbo.p_parts,dbo.w_key,dbo.w_heap,dbo.w_key_row,dbo.w_key_page,dbo.k_late,dbo.w_late adr_over=dbo.a_key,dbo.a_heap,dbo.a_heap_row,dbo.a_heap_page,dbo.a_key_page,dbo.a_lob,dbo.a_twice,dbo.a_save,dbo.d_add,dbo.d_drop,dbo.d_alter,dbo.d_gone,dbo.d_name,dbo.d_trunc,dbo.d_rebuild,dbo.m_heap,dbo.p_parts,dbo.w_key,dbo.w_heap,dbo.w_key_row,dbo.w_key_page,dbo.k_late,dbo.w_late adr_columnstore_full=dbo.c_del,dbo.c_arch,dbo.c_open,dbo.c_mixed,dbo.c_max,dbo.c_key,dbo.c_twice,dbo.c_save,dbo.c_part,dbo.c_part_out,dbo.d_trunc,dbo.d_rebuild,dbo.d_made,dbo.d_heap,dbo.d_add,dbo.d_bulk adr_columnstore_over=dbo.c_del,dbo.c_arch,dbo.c_open,dbo.c_mixed,dbo.c_max,dbo.c_key,dbo.c_twice,dbo.c_save,dbo.c_part,dbo.c_part_out,dbo.d_trunc,dbo.d_rebuild,dbo.d_made,dbo.d_heap,dbo.d_add,dbo.d_bulk}"
QUIET_REQUIRED=""
[ -z "${QUIET}" ] || {
	QUIET="${QUIET} ${QUIET_CS} ${QUIET_SETS} ${QUIET_KINDS}"
	QUIET_REQUIRED="${QUIET_CS} ${QUIET_SETS} ${QUIET_KINDS}"
}
[ -z "${OVERLAYS}" ] || OVERLAYS="${OVERLAYS} ${OVERLAYS_CS} ${OVERLAYS_SETS}"
if [ "${VERSION}" != 2017 ]; then
	[ -z "${QUIET}" ] || { QUIET="${QUIET} ${QUIET_ADR}"; QUIET_REQUIRED="${QUIET_REQUIRED} ${QUIET_ADR}"; }
	[ -z "${OVERLAYS}" ] || OVERLAYS="${OVERLAYS} ${OVERLAYS_ADR}"
	WHOLE="${WHOLE} ${WHOLE_ADR}"
fi
if [ "${VERSION}" = 2022 ] || [ "${VERSION}" = 2025 ]; then
	[ -z "${QUIET}" ] || { QUIET="${QUIET} ${QUIET_GATED}"; QUIET_REQUIRED="${QUIET_REQUIRED} ${QUIET_GATED}"; }
	[ -z "${OVERLAYS}" ] || OVERLAYS="${OVERLAYS} ${OVERLAYS_GATED}"
fi
if [ "${VERSION}" = 2025 ]; then
	[ -z "${QUIET}" ] || { QUIET="${QUIET} ${QUIET_2025}"; QUIET_REQUIRED="${QUIET_REQUIRED} ${QUIET_2025}"; }
	[ -z "${OVERLAYS}" ] || OVERLAYS="${OVERLAYS} ${OVERLAYS_2025}"
fi
# The quiet sets also compared with geometry_as 'native' on both sides (spec 093 T8).
GEOMETRY_NATIVE="${GEOMETRY_NATIVE-clr_types_full}"
# The quiet sets also compared with datetime2_7_as 'timestamp' on both sides (spec 093 T8c).
DATETIME2_TIMESTAMP="${DATETIME2_TIMESTAMP-datetime2_full}"
DATETIME2_TIMESTAMP_OVER="${DATETIME2_TIMESTAMP_OVER-datetime2_over}"  # and these pairs of overlays.txt
IMAGE="$(awk -v v="${VERSION}" '$1 == v { print $2 }' "${HERE}/gen/images.txt")"
[ -n "${IMAGE}" ] || { echo "ERROR: no image for VERSION=${VERSION} in images.txt" >&2; exit 1; }
CONTAINER="${CONTAINER:-mssql-bak-rows}"
PORT="${PORT:-14339}"
BAK=/var/opt/mssql/backup/rows

if docker ps -a --format '{{.Names}}' | grep -qx "${CONTAINER}"; then
	echo "ERROR: a container named ${CONTAINER} exists; remove it or set CONTAINER." >&2
	exit 1
fi
SA_PASSWORD="Bk$(openssl rand -hex 16)!a1"
export MSSQL_SA_PASSWORD="${SA_PASSWORD}" SQLCMDPASSWORD="${SA_PASSWORD}"
export MSSQL_ROWS_PASSWORD="${SA_PASSWORD}" MSSQL_ROWS_PORT="${PORT}" MSSQL_ROWS_DATABASE=cmp

echo ">> starting ${IMAGE} as ${CONTAINER} on port ${PORT}"
# MSSQL_MEMORY_LIMIT_MB, when set, caps the server's memory, as gen/generate.sh's (a host whose Docker memory other
# containers hold); unset, as in CI, the server's default.
memory=()
[ -z "${MSSQL_MEMORY_LIMIT_MB:-}" ] || memory=(-e MSSQL_MEMORY_LIMIT_MB)
id="$(docker create --name "${CONTAINER}" -e ACCEPT_EULA=Y -e MSSQL_SA_PASSWORD ${memory[@]+"${memory[@]}"} \
	-p "127.0.0.1:${PORT}:1433" "${IMAGE}")"
cleanup() { docker rm -f "${id}" >/dev/null 2>&1 || true; [ -z "${lakes:-}" ] || rm -rf "${lakes}"; }
trap cleanup EXIT
docker start "${id}" >/dev/null
if docker exec "${CONTAINER}" test -x /opt/mssql-tools18/bin/sqlcmd; then
	SQLCMD=(/opt/mssql-tools18/bin/sqlcmd -C)
else
	SQLCMD=(/opt/mssql-tools/bin/sqlcmd)
fi
sql() { docker exec -e SQLCMDPASSWORD "${CONTAINER}" "${SQLCMD[@]}" -S localhost -U sa -b "$@"; }
# The MOVE clauses restoring set $1's files into the container's data directory: FILELISTONLY's logical names, rows
# after its header and dashes, separated by |. Spec 101 part 2: a set with a memory-optimized filegroup's container
# (Type S) moves the container into a directory of its own -- a RESTORE into the container directory an In-Memory cmp
# dropped before had used failed its recovery now and then (3414, on 2019 and 2022) -- and drops cmp first, should a
# failed RESTORE have left one.
moves_of() {
	local own=""
	if awk -F'|' 'NR > 2 && NF > 3 && $3 == "S" { found = 1 } END { exit !found }' "${DIR}/$1.filelistonly.txt"; then
		sql -Q "IF DB_ID('cmp') IS NOT NULL BEGIN ALTER DATABASE cmp SET SINGLE_USER WITH ROLLBACK IMMEDIATE; DROP DATABASE cmp; END" \
			>/dev/null 2>&1 || true
		own="$1_$(date +%s)_"
	fi
	awk -F'|' -v own="${own}" 'NR > 2 && NF > 3 {
		path = ($3 == "S" && own != "") ? "cmp_" own NR ".f" : "cmp_" NR ".f"
		printf ", MOVE N'\''%s'\'' TO N'\''/var/opt/mssql/data/%s'\''", $1, path }' "${DIR}/$1.filelistonly.txt"
}
# The same for the containers set $1 lists and none of the sets $2... does: one that came after the first backup of a
# chain (added_mem), in the RESTORE of the differential or log backup it came with, the only one that takes its MOVE.
moves_of_new_containers() {
	local set="$1" known=() m
	shift
	for m in "$@"; do known+=("${DIR}/${m}.filelistonly.txt"); done
	awk -F'|' -v own="${set}_$(date +%s)_" -v last="${DIR}/${set}.filelistonly.txt" 'FNR > 2 && NF > 3 && $3 == "S" {
		if (FILENAME != last) known[$1] = 1
		else if (!($1 in known)) printf ", MOVE N'\''%s'\'' TO N'\''/var/opt/mssql/data/cmp_%s%d.f'\''", $1, own, FNR }' \
		${known[@]+"${known[@]}"} "${DIR}/${set}.filelistonly.txt"
}
# Whether $1, what a failed RESTORE's sqlcmd said, is the server's own failure that restore_cmp tries once more.
could_not_compile() {
	grep -q "Msg 3414," <<<"$1" &&
		docker exec -u 0 "${CONTAINER}" tail -n 30 /var/opt/mssql/log/errorlog 2>/dev/null | grep -a "Msg 41311," >/dev/null
}
# RESTORE statement(s) $1 of cmp. One failure is the server's own and is tried once more, said so: an In-Memory set whose
# recovery stopped (3414) as the server could not write a table's C code (41311 in its log, "error code was 13", access
# denied; seen on 2017, 2019 and 2022 right after another In-Memory cmp was dropped). The second try drops cmp and moves
# the container into another directory. Any other failure, and a second one, stands. The chains' loop has the same.
restore_cmp() {
	local out own
	if out="$(sql -Q "$1" 2>&1)"; then
		echo "${out}"
		return 0
	fi
	own="$(grep -oE "cmp_[A-Za-z0-9_]+_[0-9]{10}_" <<<"$1" | head -1)" || true
	if [ -n "${own}" ] && could_not_compile "${out}"; then
		echo "   the server could not compile an In-Memory table (41311): RESTORE tried once more" >&2
		server_log
		sql -Q "IF DB_ID('cmp') IS NOT NULL DROP DATABASE cmp" >/dev/null 2>&1 || true
		sql -Q "${1//${own}/${own}again_}" 2>&1
		return
	fi
	echo "${out}"
	return 1
}
# The server's error log's last lines, after a RESTORE that failed: why its recovery stopped.
server_log() {
	docker exec -u 0 "${CONTAINER}" sh -c "tail -n 30 /var/opt/mssql/log/errorlog" 2>/dev/null | sed 's/^/  log: /' >&2 || true
}
ready=0
for _ in $(seq 1 90); do
	if sql -Q "SELECT 1" >/dev/null 2>&1; then
		ready=1
		break
	fi
	sleep 2
done
[ "${ready}" = 1 ] || { echo "ERROR: the server in ${IMAGE} did not start" >&2; docker logs "${CONTAINER}" 2>&1 | tail -20 >&2; exit 1; }
docker exec -u 0 "${CONTAINER}" mkdir -p "${BAK}"
docker exec -u 0 "${CONTAINER}" sh -c "if id mssql >/dev/null 2>&1; then chown mssql '${BAK}'; fi"

failed=0
compared=0
# Spec 101: a set read by its position in files of several (positions.txt, name|n), 1 for any other.
position_of() {
	local n=""
	[ ! -f "${DIR}/positions.txt" ] || n="$(awk -F'|' -v n="$1" '$1 == n { print $2 }' "${DIR}/positions.txt")"
	echo "${n:-1}"
}
while IFS='|' read -r name files; do
	case " ${QUIET} " in *" ${name} "*) ;; *) continue ;; esac
	echo ">> ${name}"
	from=""
	local_files=""
	IFS=, read -r -a parts <<<"${files}"
	for f in "${parts[@]}"; do
		docker cp -L "${DIR}/${f}" "${CONTAINER}:${BAK}/${f}"
		docker exec -u 0 "${CONTAINER}" sh -c "if id mssql >/dev/null 2>&1; then chown mssql '${BAK}/${f}'; fi"
		from="${from:+${from}, }DISK = '${BAK}/${f}'"
		local_files="${local_files:+${local_files},}${DIR}/${f}"
	done
	# Every file of the set moved into the container's data directory: FILELISTONLY's logical names,
	# rows after its header and dashes, separated by |.
	moves="$(moves_of "${name}")"
	position="$(position_of "${name}")"
	# KEEP_CDC: a RESTORE drops change data capture's tables otherwise (table_kinds); nothing where there are none. The
	# overlays' RESTORE takes it too; the other paths' restore no database with CDC: a fixture that does adds it there
	# (compare_rows.py lists cdc's).
	if ! restored="$(restore_cmp "RESTORE DATABASE cmp FROM ${from} WITH FILE = ${position}, REPLACE, RECOVERY, KEEP_CDC${moves}")"; then
		echo "ERROR: RESTORE of ${name} failed:" >&2
		echo "${restored}" | tail -5 >&2
		server_log
		failed=$((failed + 1))
		docker exec -u 0 "${CONTAINER}" sh -c "rm -f '${BAK}'/*"
		continue
	fi
	whole="$(whole_of "${name}")"
	if python3 -I "${HERE}/compare_rows.py" --duckdb "${DUCKDB}" --position "${position}" --whole "${whole}" \
		"${local_files}"; then
		compared=$((compared + 1))
	else
		failed=$((failed + 1))
	fi
	# Spec 093 T8 (review of #621): the spatial columns compared again as their stored bytes on both sides, so
	# a curve's or FullGlobe's bytes -- NULL on both under the default -- are the server's own, not only what
	# the shared kernel makes of them.
	case " ${GEOMETRY_NATIVE} " in
	*" ${name} "*)
		echo ">> ${name} (geometry_as 'native')"
		if python3 -I "${HERE}/compare_rows.py" --duckdb "${DUCKDB}" --geometry-as native "${local_files}"; then
			compared=$((compared + 1))
		else
			failed=$((failed + 1))
		fi
		;;
	esac
	# Spec 093 T8c: datetime2(7) compared again as TIMESTAMP on both sides, so the values TIMESTAMP_NS cannot
	# hold -- NULL on both under the default -- are the server's own.
	case " ${DATETIME2_TIMESTAMP} " in
	*" ${name} "*)
		echo ">> ${name} (datetime2_7_as 'timestamp')"
		if python3 -I "${HERE}/compare_rows.py" --duckdb "${DUCKDB}" --datetime2-7-as timestamp "${local_files}"; then
			compared=$((compared + 1))
		else
			failed=$((failed + 1))
		fi
		;;
	esac
	sql -Q "ALTER DATABASE cmp SET SINGLE_USER WITH ROLLBACK IMMEDIATE; DROP DATABASE cmp" >/dev/null
	docker exec -u 0 "${CONTAINER}" sh -c "rm -f '${BAK}'/*"
done <"${DIR}/sets.txt"

# A set's files, as sets.txt lists them (comma-separated).
set_files() {
	awk -F'|' -v n="$1" '$1 == n { print $2 }' "${DIR}/sets.txt"
}
# Copies a set's files into the container: its RESTORE's FROM clause into `from`, its local paths into
# `local_files`.
stage_set() {
	from=""
	local_files=""
	IFS=, read -r -a parts <<<"$(set_files "$1")"
	for f in "${parts[@]}"; do
		docker cp -L "${DIR}/${f}" "${CONTAINER}:${BAK}/${f}"
		docker exec -u 0 "${CONTAINER}" sh -c "if id mssql >/dev/null 2>&1; then chown mssql '${BAK}/${f}'; fi"
		from="${from:+${from}, }DISK = '${BAK}/${f}'"
		local_files="${local_files:+${local_files},}${DIR}/${f}"
	done
}
# A set stage_set copied: its RESTORE's FROM clause and its position (WITH FILE = n).
staged_from() {
	local clause="" f
	IFS=, read -r -a parts <<<"$(set_files "$1")"
	for f in "${parts[@]}"; do
		clause="${clause:+${clause}, }DISK = '${BAK}/${f}'"
	done
	echo "${clause} WITH FILE = $(position_of "$1")"
}
# Every set QUIET_CS / QUIET_GATED / QUIET_2025 add must be there, as every pair: a fixture that failed to generate is a failure.
for want in ${QUIET_REQUIRED}; do
	if ! awk -F'|' -v n="${want}" '$1 == n { found = 1 } END { exit !found }' "${DIR}/sets.txt"; then
		echo "ERROR: ${want} is not in ${DIR}/sets.txt (QUIET_CS / QUIET_GATED / QUIET_2025 expect it on ${VERSION})" >&2
		failed=$((failed + 1))
	fi
done
# Every pair asked for must be there: a diffs fixture that failed to generate is a failure, not a skip.
for want in ${OVERLAYS}; do
	if [ ! -f "${DIR}/overlays.txt" ] || ! awk -F'|' -v n="${want}" '$1 == n { found = 1 } END { exit !found }' "${DIR}/overlays.txt"; then
		echo "ERROR: ${want} is not in ${DIR}/overlays.txt (OVERLAYS='' compares no pair)" >&2
		failed=$((failed + 1))
	fi
done
if [ -f "${DIR}/overlays.txt" ]; then
	while IFS='|' read -r name full diff; do
		case " ${OVERLAYS} " in *" ${name} "*) ;; *) continue ;; esac
		echo ">> ${name} (${full} + ${diff})"
		if [ -z "$(set_files "${full}")" ] || [ -z "$(set_files "${diff}")" ]; then
			echo "ERROR: ${name}: ${full} or ${diff} is not in sets.txt" >&2
			failed=$((failed + 1))
			continue
		fi
		stage_set "${full}"
		full_from="${from}"
		full_files="${local_files}"
		stage_set "${diff}"
		diff_from="${from}"
		diff_files="${local_files}"
		moves="$(moves_of "${full}")"
		full_position="$(position_of "${full}")"
		diff_position="$(position_of "${diff}")"
		positions=(--position "${full_position}" --diff-position "${diff_position}")
		if ! restored="$(restore_cmp "RESTORE DATABASE cmp FROM ${full_from} WITH FILE = ${full_position}, REPLACE, NORECOVERY${moves}; RESTORE DATABASE cmp FROM ${diff_from} WITH FILE = ${diff_position}, RECOVERY, KEEP_CDC")"; then
			echo "ERROR: RESTORE of ${name} failed:" >&2
			echo "${restored}" | tail -5 >&2
			server_log
			failed=$((failed + 1))
			docker exec -u 0 "${CONTAINER}" sh -c "rm -f '${BAK}'/*"
			continue
		fi
		# Spec 088 acceptance 8 on every version (task 8's leftover): a pair with an events/<name>.events file gives those
		# schema events between its two backups, besides its rows. Not under gen/, whose files key the lane's stored
		# backups: a golden changed alone regenerates nothing.
		events=()
		[ ! -f "${HERE}/events/${name}.events" ] || events=(--events "${HERE}/events/${name}.events")
		if python3 -I "${HERE}/compare_rows.py" --duckdb "${DUCKDB}" ${events[@]+"${events[@]}"} "${positions[@]}" \
			--whole "$(whole_of "${name}")" --diff "${diff_files}" "${full_files}"; then
			compared=$((compared + 1))
		else
			failed=$((failed + 1))
		fi
		case " ${DATETIME2_TIMESTAMP_OVER} " in
		*" ${name} "*)
			echo ">> ${name} (datetime2_7_as 'timestamp')"
			if python3 -I "${HERE}/compare_rows.py" --duckdb "${DUCKDB}" --datetime2-7-as timestamp "${positions[@]}" \
				--diff "${diff_files}" "${full_files}"; then
				compared=$((compared + 1))
			else
				failed=$((failed + 1))
			fi
			;;
		esac
		sql -Q "ALTER DATABASE cmp SET SINGLE_USER WITH ROLLBACK IMMEDIATE; DROP DATABASE cmp" >/dev/null
		docker exec -u 0 "${CONTAINER}" sh -c "rm -f '${BAK}'/*"
	done <"${DIR}/overlays.txt"
fi

# Spec 085 PR 5 (D11, task 27): the backups taken under load (FUZZY), and the full + differential pairs of
# overlays.txt among them (FUZZY_OVERLAYS), restored -- RESTORE recovers them: the tail redone, its open
# transactions undone -- and compared with --fuzzy: each table's fuzzy_status against whether it differs.
# Every one asked for must be there.
# tail_window (changes made while its backup copies, review of #591) among them, checked the same way: what
# the copy caught is the server's timing, so no table is required to differ (its scenarios are checked on the
# committed test/data/backup/tail_window). Per set (set=schema.table,...): FUZZY_FLAGGED_EQUAL the tables that
# may read stale while equal (an index rebuilt in the tail).
FUZZY="${FUZZY-fuzzy_full fuzzy_xpress load_full load_xpress tail_window_full undo_window_full undo_window_whole}"
FUZZY_OVERLAYS="${FUZZY_OVERLAYS-fuzzy_over}"
FUZZY_FLAGGED_EQUAL="${FUZZY_FLAGGED_EQUAL-tail_window_full=dbo.rebuilt}"
fuzzy_compare() {	# $1 = what, then compare_rows.py's arguments
	local what="$1"
	shift
	if python3 -I "${HERE}/compare_rows.py" --duckdb "${DUCKDB}" --fuzzy \
		--flagged-equal "$(of_set "${what}" "${FUZZY_FLAGGED_EQUAL}")" "$@"; then
		compared=$((compared + 1))
	else
		echo "ERROR: ${what}: a fuzzy_status disagrees with the RESTORE" >&2
		failed=$((failed + 1))
	fi
	sql -Q "ALTER DATABASE cmp SET SINGLE_USER WITH ROLLBACK IMMEDIATE; DROP DATABASE cmp" >/dev/null
	docker exec -u 0 "${CONTAINER}" sh -c "rm -f '${BAK}'/*"
}
for name in ${FUZZY}; do
	if [ -z "$(set_files "${name}")" ]; then
		echo "ERROR: ${name} is not in ${DIR}/sets.txt (FUZZY='' compares none)" >&2
		failed=$((failed + 1))
		continue
	fi
	echo ">> ${name} (fuzzy)"
	stage_set "${name}"
	moves="$(moves_of "${name}")"
	if ! restored="$(restore_cmp "RESTORE DATABASE cmp FROM ${from} WITH REPLACE, RECOVERY${moves}")"; then
		echo "ERROR: RESTORE of ${name} failed:" >&2
		echo "${restored}" | tail -5 >&2
		server_log
		failed=$((failed + 1))
		docker exec -u 0 "${CONTAINER}" sh -c "rm -f '${BAK}'/*"
		continue
	fi
	fuzzy_compare "${name}" "${local_files}"
done
# Spec 090 restore mode: the sets read with recovery := true, each table recovered equal to the RESTOREd one row for
# row, _mssql_rid included (a table recovery names unrecoverable is said, not compared): the backups taken under
# writes that every version's run generates, and ddl_window's DDL in the tail (spec 090 PR 2: every table in its final
# schema, the set of tables the RESTORE's; not among FUZZY -- the copy's catalog is not the RESTORE's) (measured equal
# on 2019, 2022 and 2025; 2017 is the lane's, its image does not start under emulation), and undo_keys' transaction
# open on tables of every key form (spec 090 PR 4a: undo by key), and row_window's ROW-compressed tables changed in the
# tail and by a transaction open at its end (spec 090 PR 4b: CD records redone, undone by their CD keys), and
# page_window's PAGE-compressed ones (spec 090 PR 4c: the records held in ROW form, the pages rendered against their CIs,
# a COMPRESSION_INFO and a split's PAGE-form moves among the tail's records).
# open_tail_full (not generated by default) too when given.
# RECOVERY_UNRECOVERABLE (set=schema.table,...): the tables a set's restore mode names unrecoverable, pinned -- any
# other, or one of them recovered, fails the set (review of #724: no green lane comparing less). Since PR 2
# tail_window's six DDL tables are recovered, as are ddl_window's; since PR 4 its PAGE-compressed page_altered too (a
# column added in the tail, no row changed: its pages exact as copied, read in its final schema), and since PR 4c
# page_rows_altered and page_rows_renamed2, whose rows the tail changed beside a column added and a rename (their PAGE
# records redone; pinned unrecoverable before, review of #767). Spec 090 PR 4: columnstore_window's clustered
# columnstore tables are recovered, cs_bitmap too, whose delete bitmap (PAGE-compressed, keyed by (rowgroup, tuple))
# the tail changed (pinned unrecoverable until the PAGE redo), on every version: 2017's columnstore catalog
# (syscsrowgroups, itself compressed) is recovered by pass 1 since the ROW / PAGE redo (2019 on until then). Spec 089
# PR 1a: chain_c00_full, the chain fixture's base, taken while T0's TABLOCK load and inserts were open. Spec 101 part
# 4: stripe_tail and stripe_tail_x, a tail the families of a striped set split (plain over two files, compressed over
# three), a transaction open across them. Issue #813: xml_window_full, a primary XML index REBUILT in the tail (its
# LOP_ROOT_CHANGEs on sysallocunits of fields 6-8), its user tables recovered beside the nodes read as copied.
# Spec 101 part 2: in_memory_full and in_memory_alter_full, LOP_HK in their tails.
RECOVERY="${RECOVERY-fuzzy_full fuzzy_xpress load_full load_xpress tail_window_full ddl_window_full undo_window_full undo_window_whole undo_keys_full row_window_full page_window_full xml_window_full columnstore_window_full chain_c00_full stripe_tail stripe_tail_x in_memory_full in_memory_alter_full}"
RECOVERY_UNRECOVERABLE="${RECOVERY_UNRECOVERABLE-}"
for name in ${RECOVERY}; do
	if [ -z "$(set_files "${name}")" ]; then
		echo "ERROR: ${name} is not in ${DIR}/sets.txt" >&2
		failed=$((failed + 1))
		continue
	fi
	echo ">> ${name} (recovery)"
	stage_set "${name}"
	moves="$(moves_of "${name}")"
	if ! restored="$(restore_cmp "RESTORE DATABASE cmp FROM ${from} WITH REPLACE, RECOVERY${moves}")"; then
		echo "ERROR: RESTORE of ${name} failed:" >&2
		echo "${restored}" | tail -5 >&2
		server_log
		failed=$((failed + 1))
		docker exec -u 0 "${CONTAINER}" sh -c "rm -f '${BAK}'/*"
		continue
	fi
	if python3 -I "${HERE}/compare_rows.py" --duckdb "${DUCKDB}" --recovery \
		--unrecoverable "$(of_set "${name}" "${RECOVERY_UNRECOVERABLE}")" "${local_files}"; then
		compared=$((compared + 1))
	else
		failed=$((failed + 1))
	fi
	sql -Q "ALTER DATABASE cmp SET SINGLE_USER WITH ROLLBACK IMMEDIATE; DROP DATABASE cmp" >/dev/null
	docker exec -u 0 "${CONTAINER}" sh -c "rm -f '${BAK}'/*"
done
# Spec 090 PR 3: restore mode over a full and its differential, against RESTORE of the pair (the full WITH
# NORECOVERY, the differential WITH RECOVERY): the differentials taken under writes (fuzzy_over, load_over), one over
# a full taken under them too (load_live_over: the full's own tail is not redone, its pages the differential's), the
# one with a transaction open (open_tail_over, not generated by default) when given. RECOVERY_UNRECOVERABLE pins a pair's
# tables as it pins a set's. Spec 089 PR 1a: the chain fixture's differentials over its base, two of them taken with a
# transaction open (c03: T1, committed after; c09: T2, rolled back after) -- each state the change feed's check compares;
# c14's over the columnstore cases of spec 090's chain mode (097: T3's bitmap deletes committed, cci_bulk's BULK_LOGGED
# load).
RECOVERY_OVERLAYS="${RECOVERY_OVERLAYS-fuzzy_over load_over load_live_over chain_c03_over chain_c06_over chain_c09_over chain_c10_over chain_c14_over}"
for want in ${RECOVERY_OVERLAYS}; do
	pair="$(awk -F'|' -v n="${want}" '$1 == n { print $2 "|" $3 }' "${DIR}/overlays.txt" 2>/dev/null || true)"
	full="${pair%%|*}"
	diff="${pair#*|}"
	if [ -z "${pair}" ] || [ -z "$(set_files "${full}")" ] || [ -z "$(set_files "${diff}")" ]; then
		echo "ERROR: ${want} is not a pair of ${DIR}/overlays.txt with both sets in sets.txt" >&2
		failed=$((failed + 1))
		continue
	fi
	echo ">> ${want} (${full} + ${diff}, recovery)"
	stage_set "${full}"
	full_from="${from}"
	full_files="${local_files}"
	stage_set "${diff}"
	moves="$(moves_of "${full}")"
	if ! restored="$(restore_cmp "RESTORE DATABASE cmp FROM ${full_from} WITH REPLACE, NORECOVERY${moves}; RESTORE DATABASE cmp FROM ${from} WITH RECOVERY")"; then
		echo "ERROR: RESTORE of ${want} failed:" >&2
		echo "${restored}" | tail -5 >&2
		server_log
		failed=$((failed + 1))
		docker exec -u 0 "${CONTAINER}" sh -c "rm -f '${BAK}'/*"
		continue
	fi
	if python3 -I "${HERE}/compare_rows.py" --duckdb "${DUCKDB}" --recovery \
		--unrecoverable "$(of_set "${want}" "${RECOVERY_UNRECOVERABLE}")" --diff "${local_files}" "${full_files}"; then
		compared=$((compared + 1))
	else
		failed=$((failed + 1))
	fi
	sql -Q "ALTER DATABASE cmp SET SINGLE_USER WITH ROLLBACK IMMEDIATE; DROP DATABASE cmp" >/dev/null
	docker exec -u 0 "${CONTAINER}" sh -c "rm -f '${BAK}'/*"
done
# Spec 090 C4: a history's versions against RESTORE -- chains.txt's (name|set,set,...: every set of one history), each
# version restored along the path the reader gives it (compare_chain.py paths: mssql_backup_snapshots' full, differential
# and log backups by position), WITH NORECOVERY then RECOVERY, and read with recovery := true over every file of the
# history, version := k (compare_rows.py); then every version read again in order in one DuckDB, a log version over the
# stage of the one before it on its path (compare_chain.py warm: the same tables and rows as each read alone). The first
# log backup after a differential, when its log ends where the differential does, is one RESTORE refuses as too early
# (4326): it adds nothing, and is passed over (counted); anywhere else 4326 fails the version. boot_change: ALTER DATABASE's changes of the boot page's fields between its log backups, each version's
# boot page redone and checked against its own trailer; chain: 089's points c00 - c10, logs, differentials and
# transactions open across them; bulk_logged: a BULK_LOGGED window's log backups, a copy-only one beside the path;
# chain_open_ddl: a transaction that REBUILDs and TRUNCATEs open across a log backup and committed in the next (spec 090
# row counts); chain_tombstones: columnstores' rowgroups merged, their tombstones dropped a log backup later (spec 090 row
# counts); bulk_rows: loads whose rows a LOP_HOBT_DELTA counts, rolled back, failed, open across a log backup (spec
# 090 row counts); chain_fulls: a log chain across two fulls, a transaction open across the second (spec 090 C3), its
# versions after cf_full2 restored from cf_full2; chain_shapes: a copy-only log backup, a full in the middle and its
# differential, a RESTORE starting a new recovery fork (the log backup across its fork point is no version, so no member
# of chains.txt's line), the new fork's full and log backup, a tail-log backup (spec 090 C4b); chain_damaged: a tail-log
# backup WITH NO_TRUNCATE of a database whose data file is gone (HasIncompleteMetaData; C4b-2).
# chain_savepoint: TRUNCATEs rolled back whole, and to a savepoint by a transaction open across a log backup.
# versioned_chain: a chain under row versioning, REORGANIZE and SHRINKFILE. iam_moves: SHRINKFILE of two data files, their
# tables' IAM pages moved.
# Spec 089 task 13: each chain is also applied to DuckLakes (compare_apply.py apply: every step, the latest version alone,
# accumulate with histories, compared with each other), and the lake's snapshot of each version compared with the same
# RESTOREd database (compare_apply.py version); APPLY=0 leaves both out (a DuckDB with no DuckLake linked in).
# LAKE_CHAIN: the chains of fixtures an applier needs, compared as RECOVERY_CHAIN's are, a part of their own (the lane's
# time): load (under a workload), columnstore_rebuild, schema_changes, history_break, lob_changes, switch_in, lake_*.
# in_memory_chain: memory-optimized tables along log backups, a differential and a second full (spec 101 part 2, B-3).
# RECOVERY_UNRECOVERABLE pins a version's tables as <chain>_<k>=schema.table,...
RECOVERY_CHAIN_DEFAULT="${RECOVERY_CHAIN-1}"
[ "${RECOVERY_CHAIN_DEFAULT}" = 1 ] || RECOVERY_CHAIN_DEFAULT=""	# given by the caller, or emptied by PARTS
RECOVERY_CHAIN="${RECOVERY_CHAIN-boot_change added_files added_mem grown_file chain bulk_logged chain_open_ddl chain_tombstones bulk_rows chain_fulls chain_bulk chain_shapes chain_damaged vardecimal_chain torn_page versioned_chain iam_moves chain_savepoint in_memory_chain}"
# Accelerated database recovery (2019 on): adr_chain, aborted transactions whose rows stay on the pages, two transactions
# open across a log backup and a differential, the version cleaner; adr_on, it turned on and off between log backups;
# adr_columnstore_chain and _bulk, clustered columnstores along a chain; adr_forget, a full between an aborted transaction
# and the version cleaner; adr_counts, the row counts right after the cleaner.
RECOVERY_CHAIN_ADR="${RECOVERY_CHAIN_ADR-adr_chain adr_on adr_columnstore_chain adr_columnstore_bulk adr_forget adr_counts}"
[ -z "${RECOVERY_CHAIN}" ] || [ "${VERSION}" -lt 2019 ] || RECOVERY_CHAIN="${RECOVERY_CHAIN} ${RECOVERY_CHAIN_ADR}"
LAKE_CHAIN="${LAKE_CHAIN-load columnstore_rebuild schema_changes history_break lob_changes switch_in lake_identity lake_ddl lake_partitions lake_modes lake_history lake_keys lake_changes}"
RECOVERY_CHAIN="${RECOVERY_CHAIN}${LAKE_CHAIN:+ ${LAKE_CHAIN}}"
lakes=""
if [ -n "${RECOVERY_CHAIN}" ] && [ "${APPLY}" != 0 ]; then
	lakes="$(mktemp -d "${TMPDIR:-/tmp}/compare_apply.XXXXXX")"
fi
# Spec 090 C5: chains read at times inside their log backups too (chain:times), against RESTORE ... WITH STOPAT: the times
# compare_chain.py times takes from the logs, each restored along the path it names -- every log backup WITH RECOVERY,
# STOPAT until the database is online (one with bulk-logged changes that ends before the time takes no STOPAT, 4341: it is
# restored whole) -- and read as_of := the time. A time RESTORE refuses must be refused here for the
# same: 4341, a log backup with bulk-logged changes -- no rows are compared then: all of bulk_logged's times, and any of
# chain's in its BULK_LOGGED window. Any other refusal fails, 4335 too: a time before the
# end of the path's data backup, which compare_chain.py leaves out. A chain with fewer times checked than asked for
# fails, and so does one named here and not compared, unless RECOVERY_CHAIN was given.
STOPAT_CHAIN="${STOPAT_CHAIN-chain:3 chain_fulls:3 chain_shapes:3 bulk_rows:3 versioned_chain:3 bulk_logged:3 chain_savepoint:6}"
if [ -n "${RECOVERY_CHAIN_DEFAULT}" ]; then
	for at in ${STOPAT_CHAIN}; do
		case " ${RECOVERY_CHAIN} " in *" ${at%:*} "*) ;; *)
			echo "ERROR: STOPAT_CHAIN: ${at%:*} is not a chain of RECOVERY_CHAIN" >&2
			failed=$((failed + 1))
			;;
		esac
	done
fi
drop_cmp() {
	sql -Q "IF DB_ID('cmp') IS NOT NULL BEGIN ALTER DATABASE cmp SET SINGLE_USER WITH ROLLBACK IMMEDIATE; DROP DATABASE cmp END" \
		>/dev/null 2>&1 || sql -Q "IF DB_ID('cmp') IS NOT NULL DROP DATABASE cmp" >/dev/null 2>&1 || true
}
# Whether the reader refuses ${want} at time $1 as a stop inside a log backup with bulk-logged changes; its answer in listed.
stopat_refused_here() {
	! listed="$("${DUCKDB}" -no-agent -bail -c "SELECT count(*) FROM mssql_backup_tables(string_split('${chain_files}', ','), as_of := TIMESTAMP '$1', recovery := true)" 2>&1)" &&
		grep -q "holds bulk-logged changes" <<<"${listed}"
}
# The chain ${want} (its files staged, chain, chain_files and moves set) at $1 times.
compare_stopat() {
	local at k path step previous restored refused listed online points=0 refusals=0 times
	local -a steps
	if ! times="$(python3 -I "${HERE}/compare_chain.py" times --duckdb "${DUCKDB}" --dir "${DIR}" --members "${chain}" --count "$1")"; then
		echo "ERROR: ${want}: its times (above)" >&2
		failed=$((failed + 1))
		return
	fi
	while IFS='|' read -r at k path; do
		echo ">> ${want} at ${at} (in version ${k}: ${path}, STOPAT)"
		IFS=, read -r -a steps <<<"${path}"
		refused=""
		online=""
		previous=""
		for step in "${steps[@]}"; do
			case "${step##*:}" in
			full) restored="RESTORE DATABASE cmp FROM $(staged_from "${step%:*}"), REPLACE, NORECOVERY${moves}" ;;
			diff) restored="RESTORE DATABASE cmp FROM $(staged_from "${step%:*}"), NORECOVERY" ;;
			*) restored="RESTORE LOG cmp FROM $(staged_from "${step%:*}"), RECOVERY, STOPAT = '${at/ /T}'" ;;
			esac
			if ! restored="$(sql -Q "${restored}" 2>&1)"; then
				# Too early to apply after the differential: nothing in it, as in the versions' own RESTOREs.
				if [ "${previous}" = diff ] && grep -q "Msg 4326," <<<"${restored}"; then
					previous=log
					continue
				fi
				# A log backup with bulk-logged changes takes no STOPAT, one past its end either (4341, measured on 2019 and
				# 2025): restored whole when the stop is in a later one of the path, as the reader says.
				if [ "${step}" != "${path##*,}" ] && grep -q "Msg 4341," <<<"${restored}" && ! stopat_refused_here "${at}" &&
					restored="$(sql -Q "RESTORE LOG cmp FROM $(staged_from "${step%:*}"), NORECOVERY" 2>&1)"; then
					echo "   ${step%:*}, with bulk-logged changes, restored whole: mssql_backup_tables does not refuse the time for it"
					previous=log
					continue
				fi
				refused="$(grep -oE "Msg [0-9]+," <<<"${restored}" | head -1 | tr -dc 0-9)" || true
				refused="${refused:-no message of the server}"
				break
			fi
			previous="${step##*:}"
			online="$(sql -h -1 -W -Q "SET NOCOUNT ON; SELECT DATABASEPROPERTYEX('cmp', 'Status')" 2>&1 | tr -d '[:space:]')" || true
			[ "${online}" != ONLINE ] || break
		done
		if [ "${refused}" = 4335 ]; then
			points=$((points + 1))
			echo "ERROR: ${want} at ${at}: before the end of the path's data backup (4335), a time compare_chain.py times must not pick" >&2
			failed=$((failed + 1))
		elif [ "${refused}" = 4341 ]; then
			points=$((points + 1))
			if ! stopat_refused_here "${at}"; then
				echo "ERROR: ${want} at ${at}: RESTORE refuses it (4341), mssql_backup_tables does not for that:" >&2
				echo "${listed}" | tail -5 >&2
				failed=$((failed + 1))
			else
				echo "   refused by both: bulk-logged changes (4341)"
				refusals=$((refusals + 1))
				compared=$((compared + 1))
			fi
		elif [ -n "${refused}" ] || [ "${online}" != ONLINE ]; then
			points=$((points + 1))
			echo "ERROR: RESTORE of ${want} WITH STOPAT = ${at} failed at ${step} (${refused:-the log backups end before it}):" >&2
			echo "${restored}" | tail -5 >&2
			failed=$((failed + 1))
		else
			points=$((points + 1))
			if python3 -I "${HERE}/compare_rows.py" --duckdb "${DUCKDB}" --recovery --as-of "${at}" "${chain_files}"; then
				compared=$((compared + 1))
			else
				failed=$((failed + 1))
			fi
		fi
		drop_cmp
	done <<<"${times}"
	echo ">> ${want}: ${points} times checked WITH STOPAT, ${refusals} of them refused by both"
	if [ "${points}" -lt "$1" ]; then
		echo "ERROR: ${want}: ${points} times checked, not the $1 of STOPAT_CHAIN" >&2
		failed=$((failed + 1))
	fi
}
for want in ${RECOVERY_CHAIN}; do
	chain="$(awk -F'|' -v n="${want}" '$1 == n { print $2 }' "${DIR}/chains.txt" 2>/dev/null || true)"
	if [ -z "${chain}" ]; then
		echo "ERROR: ${want} is not a chain of ${DIR}/chains.txt" >&2
		failed=$((failed + 1))
		continue
	fi
	if ! paths="$(python3 -I "${HERE}/compare_chain.py" paths --duckdb "${DUCKDB}" --dir "${DIR}" --members "${chain}")"; then
		echo "ERROR: ${want}: its history's paths (above)" >&2
		failed=$((failed + 1))
		continue
	fi
	IFS=, read -r -a members <<<"${chain}"
	chain_files=""
	for m in "${members[@]}"; do
		stage_set "${m}"
		# Each file once (a file of several sets holds several members; the history reads them all).
		IFS=, read -r -a parts <<<"${local_files}"
		for f in "${parts[@]}"; do
			case ",${chain_files}," in *",${f},"*) ;; *) chain_files="${chain_files:+${chain_files},}${f}" ;; esac
		done
	done
	versions=0
	too_early=0
	approximate=""
	case " ${RECOVERY_CHAIN_ADR} " in *" ${want} "*) approximate="--row-counts-approximate" ;; esac
	applied=""
	if [ "${APPLY}" != 0 ]; then
		echo ">> ${want} (applied to DuckLake)"
		if python3 -I "${HERE}/compare_apply.py" apply --duckdb "${DUCKDB}" --lake "${lakes}/${want}" --name "${want}" \
			--versions "$(wc -l <<<"${paths}" | tr -d ' ')" "${chain_files}"; then
			compared=$((compared + 1))
		else
			failed=$((failed + 1))
		fi
		# Written once every version is applied: a lake whose own checks failed is still compared with RESTORE.
		[ ! -f "${lakes}/${want}/snapshots.json" ] || applied=1
	fi
	while IFS='|' read -r k kind path; do
		versions=$((versions + 1))
		echo ">> ${want} version ${k} (${kind}: ${path}, recovery)"
		for try in 1 2; do	# the second only for the server's own failure, below
			moves="$(moves_of "${members[0]}")"	# an In-Memory container into a directory of its own, each version's
			early=0
			IFS=, read -r -a steps <<<"${path}"	# set:full, set:diff, set:log
			ok=1
			previous=""
			before=()
			in_memory=0	# whether a step moved a container into a directory of its own
			[[ "${moves}" != *"/cmp_${members[0]}_"* ]] || in_memory=1
			for ((i = 0; i < ${#steps[@]}; i++)); do
				step="${steps[i]%:*}"
				new=""
				if [ "${i}" -gt 0 ]; then
					new="$(moves_of_new_containers "${step}" "${before[@]}")"
					[ -z "${new}" ] || in_memory=1
				fi
				case "${steps[i]##*:}" in
				full) restore="RESTORE DATABASE cmp FROM $(staged_from "${step}"), REPLACE, NORECOVERY${moves}" ;;
				diff) restore="RESTORE DATABASE cmp FROM $(staged_from "${step}"), NORECOVERY${new}" ;;
				*) restore="RESTORE LOG cmp FROM $(staged_from "${step}"), NORECOVERY${new}" ;;
				esac
				if ! restored="$(sql -Q "${restore}" 2>&1)"; then
					if [ "${steps[i]##*:}" = log ] && [ "${previous}" = diff ] && grep -q "Msg 4326," <<<"${restored}"; then
						echo "   ${step}: too early to apply after the differential (4326), passed over"
						early=$((early + 1))
						previous=log
						continue
					fi
					echo "ERROR: RESTORE of ${want} version ${k} failed at ${step}:" >&2
					echo "${restored}" | tail -5 >&2
					ok=0
					break
				fi
				previous="${steps[i]##*:}"
				before+=("${step}")
			done
			if [ "${ok}" = 1 ] && ! restored="$(sql -Q "RESTORE DATABASE cmp WITH RECOVERY" 2>&1)"; then
				# restore_cmp's one retry, the whole path again, the container in another directory.
				if [ "${try}" = 1 ] && [ "${in_memory}" = 1 ] && could_not_compile "${restored}"; then
					echo "   the server could not compile an In-Memory table (41311): the path restored once more" >&2
					server_log
					sql -Q "IF DB_ID('cmp') IS NOT NULL DROP DATABASE cmp" >/dev/null 2>&1 || true
					continue
				fi
				echo "ERROR: RESTORE of ${want} version ${k} failed WITH RECOVERY:" >&2
				echo "${restored}" | tail -5 >&2
				server_log
				ok=0
			fi
			break
		done
		too_early=$((too_early + early))
		if [ "${ok}" = 1 ] && python3 -I "${HERE}/compare_rows.py" --duckdb "${DUCKDB}" --recovery --version "${k}" \
			${approximate} --unrecoverable "$(of_set "${want}_${k}" "${RECOVERY_UNRECOVERABLE}")" "${chain_files}"; then
			compared=$((compared + 1))
		else
			failed=$((failed + 1))
		fi
		if [ "${ok}" = 1 ] && [ -n "${applied}" ]; then
			if python3 -I "${HERE}/compare_apply.py" version --duckdb "${DUCKDB}" --lake "${lakes}/${want}" --version "${k}"; then
				compared=$((compared + 1))
			else
				failed=$((failed + 1))
			fi
		fi
		drop_cmp
	done <<<"${paths}"
	echo ">> ${want}: ${versions} versions (${too_early} log backups too early after a differential), read again in order (warm)"
	if python3 -I "${HERE}/compare_chain.py" warm --duckdb "${DUCKDB}" --versions "${versions}" "${chain_files}"; then
		compared=$((compared + 1))
	else
		failed=$((failed + 1))
	fi
	for at in ${STOPAT_CHAIN}; do
		[ "${at%:*}" != "${want}" ] || compare_stopat "${at##*:}"
	done
	docker exec -u 0 "${CONTAINER}" sh -c "rm -f '${BAK}'/*"
	[ "${APPLY}" = 0 ] || rm -rf "${lakes:?}/${want}"
done
for want in ${FUZZY_OVERLAYS}; do
	pair="$(awk -F'|' -v n="${want}" '$1 == n { print $2 "|" $3 }' "${DIR}/overlays.txt" 2>/dev/null || true)"
	full="${pair%%|*}"
	diff="${pair#*|}"
	if [ -z "${pair}" ] || [ -z "$(set_files "${full}")" ] || [ -z "$(set_files "${diff}")" ]; then
		echo "ERROR: ${want} is not a pair of ${DIR}/overlays.txt with both sets in sets.txt" >&2
		failed=$((failed + 1))
		continue
	fi
	echo ">> ${want} (${full} + ${diff}, fuzzy)"
	stage_set "${full}"
	full_from="${from}"
	full_files="${local_files}"
	stage_set "${diff}"
	moves="$(moves_of "${full}")"
	if ! restored="$(restore_cmp "RESTORE DATABASE cmp FROM ${full_from} WITH REPLACE, NORECOVERY${moves}; RESTORE DATABASE cmp FROM ${from} WITH RECOVERY")"; then
		echo "ERROR: RESTORE of ${want} failed:" >&2
		echo "${restored}" | tail -5 >&2
		server_log
		failed=$((failed + 1))
		docker exec -u 0 "${CONTAINER}" sh -c "rm -f '${BAK}'/*"
		continue
	fi
	fuzzy_compare "${want}" --diff "${local_files}" "${full_files}"
done

# Spec 085 task 27: every set's log -- a data backup's tail, a log backup's whole log -- as
# mssql_backup_transaction_records reads it, against fn_dump_dblog over the same files on this server
# (compare_rows.py --log). LOG_SETS: the sets compared, "all" (default) for every set of sets.txt.
LOG_SETS="${LOG_SETS-all}"
while IFS='|' read -r name files; do
	if [ "${LOG_SETS}" != all ]; then
		case " ${LOG_SETS} " in *" ${name} "*) ;; *) continue ;; esac
	fi
	echo ">> ${name} (log)"
	stage_set "${name}"
	server_files=""
	IFS=, read -r -a parts <<<"${files}"
	for f in "${parts[@]}"; do
		server_files="${server_files:+${server_files},}${BAK}/${f}"
	done
	# No database is restored for it: the session attaches master.
	if MSSQL_ROWS_DATABASE=master python3 -I "${HERE}/compare_rows.py" --duckdb "${DUCKDB}" --log "${server_files}" \
		--position "$(position_of "${name}")" "${local_files}"; then
		compared=$((compared + 1))
	else
		echo "ERROR: ${name}: its log differs from fn_dump_dblog's" >&2
		failed=$((failed + 1))
	fi
	docker exec -u 0 "${CONTAINER}" sh -c "rm -f '${BAK}'/*"
done <"${DIR}/sets.txt"

echo ">> compare_rows: ${compared} sets equal, ${failed} with differences"
[ "${failed}" = 0 ] && [ "${compared}" -gt 0 ]
