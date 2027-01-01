#!/usr/bin/env bash
# speed_bench.py's backups, made by speed.sql and speed_depth.sql on a throwaway SQL Server 2025 (CONTAINER, default
# mssql-backup-speed; its memory capped, a password of its own in this shell's environment only, never printed) and laid
# out under OUT (default ~/.cache/mssql-backup-speed; some 2.7 GB); the container is removed however the script ends. Not
# run by CI.
#
#   test/backup/bench/speed.sh [OUT]
#   test/backup/bench/speed.sh OUT scale      OUT/scale instead: initial_load.sql's 7 GB as one full in three containers
#                                             (15.5 GB), and sizes.csv, each table's rows and bytes on its pages
#   test/backup/bench/speed.sh OUT encrypted  OUT/encrypted: OUT/scale's database restored and backed up in the same three
#                                             containers, encrypted (enc_*), then under TDE (tde_*); 31 GB more. By the
#                                             committed test-only certificates (test/data/backup/encryption)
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
encrypted)
	DIRS=(encrypted)
	[ -e "${OUT}/scale/none.bak" ] || { echo "ERROR: ${OUT}/scale is not there; make it first (speed.sh OUT scale)" >&2; exit 1; }
	;;
*) echo "ERROR: '${WHAT}' is neither scale nor encrypted" >&2; exit 1 ;;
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
copy_out() {	# $1 = a backup's name, $2 = its file on the server: into WORK's set, and off the server's disk
	docker cp "${id}:$2" "${WORK}/${WHAT}/$1.bak"
	docker exec -u 0 "${id}" rm "$2"
}
backup() {	# $1 = a backup's name, the rest = its options
	sql -Q "BACKUP DATABASE bak_initial TO DISK = '/speed/$1.bak' WITH FORMAT, INIT, COPY_ONLY, ${*:2}" >"${WORK}/sql.log" ||
		{ cat "${WORK}/sql.log" >&2; exit 1; }
	copy_out "$1" "/speed/$1.bak"
}
FORMS=("none NO_COMPRESSION" "xpress COMPRESSION(ALGORITHM=MS_XPRESS)" "zstd COMPRESSION(ALGORITHM=ZSTD)")
if [ "${WHAT}" = encrypted ]; then
	KEYS="${HERE}/../../data/backup/encryption"
	mkdir "${WORK}/encrypted"
	docker cp "${OUT}/scale/none.bak" "${id}:/speed/restore.bak"
	for f in sample_enc_cert.cer sample_enc_cert.pvk sample_tde_cert.cer sample_tde_cert.pvk; do
		docker cp "${KEYS}/${f}" "${id}:/speed/${f}"
	done
	docker exec -u 0 "${id}" sh -c 'chown mssql /speed/*'
	{
		echo "RESTORE DATABASE bak_initial FROM DISK = '/speed/restore.bak' WITH REPLACE;"
		echo "CREATE MASTER KEY ENCRYPTION BY PASSWORD = '${SA_PASSWORD}';"
		for c in sample_enc_cert sample_tde_cert; do
			echo "CREATE CERTIFICATE ${c} FROM FILE = '/speed/${c}.cer' WITH PRIVATE KEY (FILE = '/speed/${c}.pvk',"
			echo "	DECRYPTION BY PASSWORD = '$(cat "${KEYS}/pvk_password")');"
		done
	} | docker exec -i -e SQLCMDPASSWORD "${id}" /opt/mssql-tools18/bin/sqlcmd -C -S localhost -U sa -b >"${WORK}/sql.log" ||
		{ echo "ERROR: the restore or the certificates failed:" >&2; tail -5 "${WORK}/sql.log" >&2; exit 1; }
	docker exec -u 0 "${id}" rm /speed/restore.bak
	for form in "${FORMS[@]}"; do
		backup "enc_${form%% *}" "${form#* }, ENCRYPTION (ALGORITHM = AES_256, SERVER CERTIFICATE = sample_enc_cert)"
	done
	sql -d bak_initial -Q "CREATE DATABASE ENCRYPTION KEY WITH ALGORITHM = AES_256 ENCRYPTION BY SERVER CERTIFICATE sample_tde_cert;
		ALTER DATABASE bak_initial SET ENCRYPTION ON"
	state=""
	for _ in $(seq 1 600); do
		state="$(sql -h -1 -W -Q "SET NOCOUNT ON; SELECT encryption_state FROM sys.dm_database_encryption_keys
			WHERE database_id = DB_ID('bak_initial')")"
		[ "${state}" = 3 ] && break
		sleep 2
	done
	[ "${state}" = 3 ] || { echo "ERROR: the database is not encrypted yet (state ${state})" >&2; exit 1; }
	for form in "${FORMS[@]}"; do
		backup "tde_${form%% *}" "${form#* }, MAXTRANSFERSIZE = 1048576"  # over 64 KB: TDE's pages are compressed at all
	done
	mv "${WORK}/encrypted" "${OUT}/"
	du -sh "${OUT}/encrypted"
	exit 0
fi
if [ "${WHAT}" = scale ]; then
	docker cp "${HERE}/initial_load.sql" "${id}:/tmp/initial_load.sql"
	sql -i /tmp/initial_load.sql >"${WORK}/sql.log" ||
		{ echo "ERROR: initial_load.sql failed:" >&2; tail -20 "${WORK}/sql.log" >&2; exit 1; }
	mkdir "${WORK}/scale"
	copy_out xpress /var/opt/mssql/data/initial_full.bak
	backup none NO_COMPRESSION
	backup zstd "COMPRESSION(ALGORITHM=ZSTD)"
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
