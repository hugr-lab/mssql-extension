#!/usr/bin/env bash
# speed_bench.py's backups, made by speed.sql and speed_depth.sql on a throwaway SQL Server 2025 (CONTAINER, default
# mssql-backup-speed; its memory capped, a password of its own in this shell's environment only, never printed) and laid
# out under OUT (default ~/.cache/mssql-backup-speed; some 2.7 GB); the container is removed however the script ends. Not
# run by CI.
#
#   test/backup/bench/speed.sh [OUT]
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
for d in full chain logs01 logs04 logs16 logs64 diffs64; do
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
