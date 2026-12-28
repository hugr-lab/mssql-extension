#!/usr/bin/env bash
# speed_bench.py's backups, made by speed.sql and speed_depth.sql on a throwaway SQL Server 2025 (CONTAINER, default
# mssql-backup-speed; its memory capped, a password of its own in this shell's environment only, never printed) and laid
# out under OUT (default ~/.cache/mssql-backup-speed; some 2.7 GB); the container is removed however the script ends. Not
# run by CI.
#
#   test/backup/bench/speed.sh [OUT]
#   test/backup/bench/speed.sh OUT scale      OUT/scale instead: initial_load.sql's 7 GB as one full in three containers
#                                             (15.5 GB), and sizes.csv, each table's rows and bytes on its pages
#
# OUT/full: the fulls; OUT/chain: a chain of five; OUT/logsNN: a full and its first NN log backups; OUT/diffs64: the 64
# with a differential after every 16th (hard links: a file is stored once).
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:-${HOME}/.cache/mssql-backup-speed}"
CONTAINER="${CONTAINER:-mssql-backup-speed}"
IMAGE="$(awk '$1 == "2025" { print $2 }' "${HERE}/../gen/images.txt")"
mkdir -p "${OUT}"
OUT="$(cd "${OUT}" && pwd)"
WHAT="${2:-}"
case "${WHAT}" in
"") DIRS=(full chain logs01 logs04 logs16 logs64 diffs64) ;;
scale) DIRS=(scale) ;;
*) echo "ERROR: '${WHAT}' is not scale" >&2; exit 1 ;;
esac
for d in "${DIRS[@]}"; do
	if [ -e "${OUT}/${d}" ]; then
		echo "ERROR: ${OUT} holds backups already (${d}); give another directory, or remove them" >&2
		exit 1
	fi
done
if docker ps -a --format '{{.Names}}' | grep -qx "${CONTAINER}"; then
	echo "ERROR: a container named ${CONTAINER} exists; remove it, or set CONTAINER" >&2
	exit 1
fi
SA_PASSWORD="Bk$(openssl rand -hex 16)!a1"
export MSSQL_SA_PASSWORD="${SA_PASSWORD}" SQLCMDPASSWORD="${SA_PASSWORD}" MSSQL_MEMORY_LIMIT_MB=5000
id="$(docker create --name "${CONTAINER}" --memory 6g -e ACCEPT_EULA=Y -e MSSQL_SA_PASSWORD -e MSSQL_MEMORY_LIMIT_MB \
	"${IMAGE}")"
# Laid out in a directory of its own and moved in place when whole: a run cut short leaves nothing to be taken for a set.
WORK="$(mktemp -d "${OUT}/making.XXXXXX")"
cleanup() {
	docker rm -fv "${id}" >/dev/null 2>&1 || true
	rm -rf "${WORK}"
}
trap cleanup EXIT
docker start "${id}" >/dev/null
docker exec -u 0 "${id}" sh -c 'mkdir -p /speed && chown mssql /speed'
sql() { docker exec -e SQLCMDPASSWORD "${id}" /opt/mssql-tools18/bin/sqlcmd -C -S localhost -U sa -b "$@"; }
ready=0
for _ in $(seq 1 120); do
	if sql -Q "SELECT 1" >/dev/null 2>&1; then
		ready=1
		break
	fi
	sleep 2
done
[ "${ready}" = 1 ] || { echo "ERROR: the server did not start" >&2; exit 1; }
# No ghost cleanup (661) and no tuple mover (634): when they run is chance, and what they log makes a step touch tables no
# statement changed -- a set made again would not measure the same.
sql -Q "DBCC TRACEON(661, 634, -1) WITH NO_INFOMSGS"
if [ "${WHAT}" = scale ]; then
	docker cp "${HERE}/initial_load.sql" "${id}:/tmp/initial_load.sql"
	sql -i /tmp/initial_load.sql >"${WORK}/sql.log" ||
		{ echo "ERROR: initial_load.sql failed:" >&2; tail -20 "${WORK}/sql.log" >&2; exit 1; }
	mkdir "${WORK}/scale"
	copy_out() {	# $1 = a backup's name, $2 = its file on the server: out, and off the server's disk
		docker cp "${id}:$2" "${WORK}/scale/$1.bak"
		docker exec -u 0 "${id}" rm "$2"
	}
	copy_out xpress /var/opt/mssql/data/initial_full.bak
	for form in "none NO_COMPRESSION" "zstd COMPRESSION(ALGORITHM=ZSTD)"; do
		sql -Q "BACKUP DATABASE bak_initial TO DISK = '/speed/${form%% *}.bak' WITH FORMAT, INIT, COPY_ONLY, ${form#* }" \
			>"${WORK}/sql.log" || { cat "${WORK}/sql.log" >&2; exit 1; }
		copy_out "${form%% *}" "/speed/${form%% *}.bak"
	done
	sql -d bak_initial -h -1 -W -s , -Q "SET NOCOUNT ON; SELECT t.name, SUM(p.row_count),
		SUM(p.used_page_count) * 8192 FROM sys.dm_db_partition_stats p JOIN sys.tables t ON t.object_id = p.object_id
		WHERE p.index_id < 2 GROUP BY t.name ORDER BY t.name" >"${WORK}/scale/sizes.csv" ||
		{ cat "${WORK}/scale/sizes.csv" >&2; exit 1; }
	mv "${WORK}/scale" "${OUT}/"
	du -sh "${OUT}/scale"
	exit 0
fi
for f in speed.sql speed_depth.sql; do
	docker cp "${HERE}/${f}" "${id}:/tmp/${f}"
	# sqlcmd says a server's error on its standard output.
	sql -i "/tmp/${f}" >"${WORK}/sql.log" || { echo "ERROR: ${f} failed:" >&2; tail -20 "${WORK}/sql.log" >&2; exit 1; }
done
mkdir "${WORK}/made" "${WORK}/full" "${WORK}/chain" "${WORK}/diffs64"
docker cp "${id}:/speed/." "${WORK}/made/"
cd "${WORK}/made"
ln sp_none.bak sp_zstd.bak sp_full.bak many.bak im.bak ../full/
ln sp_full.bak sp_log1.trn sp_diff.bak sp_log2.trn sp_log3.trn ../chain/
ln dp_* ../diffs64/
for n in 1 4 16 64; do
	d="../logs$(printf '%02d' "${n}")"
	mkdir "${d}"
	ln dp_full.bak "${d}/"
	for i in $(seq 1 "${n}"); do
		ln "dp_log$(printf '%02d' "${i}").trn" "${d}/"
	done
done
cd "${WORK}"
mv chain logs01 logs04 logs16 logs64 diffs64 "${OUT}/"
mv full "${OUT}/"  # last: what the Makefile takes for a set that is there
du -sh "${OUT}"
