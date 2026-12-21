#!/usr/bin/env bash
# Spec 090 C3 speed-ups: big_chain.sql's backups made on a throwaway SQL Server 2022 (CONTAINER, default
# mssql-backup-big-chain; its memory capped, a password of its own in this shell's environment only, never printed) and
# copied to OUT (default /tmp/big_chain); the container is removed however the script ends. Not run by CI.
#
#   test/backup/bench/big_chain.sh [OUT]
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:-/tmp/big_chain}"
CONTAINER="${CONTAINER:-mssql-backup-big-chain}"
IMAGE="$(awk '$1 == "2022" { print $2 }' "${HERE}/../gen/images.txt")"
if docker ps -a --format '{{.Names}}' | grep -qx "${CONTAINER}"; then
	echo "ERROR: a container named ${CONTAINER} exists; remove it, or set CONTAINER" >&2
	exit 1
fi
SA_PASSWORD="Bk$(openssl rand -hex 16)!a1"
export MSSQL_SA_PASSWORD="${SA_PASSWORD}" SQLCMDPASSWORD="${SA_PASSWORD}" MSSQL_MEMORY_LIMIT_MB=3072
id="$(docker create --name "${CONTAINER}" --memory 4g -e ACCEPT_EULA=Y -e MSSQL_SA_PASSWORD -e MSSQL_MEMORY_LIMIT_MB \
	"${IMAGE}")"
cleanup() { docker rm -f "${id}" >/dev/null 2>&1 || true; }
trap cleanup EXIT
docker start "${id}" >/dev/null
SQLCMD=(/opt/mssql-tools18/bin/sqlcmd -C)
sql() { docker exec -e SQLCMDPASSWORD "${CONTAINER}" "${SQLCMD[@]}" -S localhost -U sa -b "$@"; }
ready=0
for _ in $(seq 1 120); do
	if sql -Q "SELECT 1" >/dev/null 2>&1; then
		ready=1
		break
	fi
	sleep 2
done
[ "${ready}" = 1 ] || { echo "ERROR: the server did not start" >&2; exit 1; }
docker cp "${HERE}/big_chain.sql" "${CONTAINER}:/tmp/big_chain.sql"
sql -i /tmp/big_chain.sql
mkdir -p "${OUT}"
for f in full.bak log1.trn log2.trn diff1.bak log3.trn log4.trn log5.trn; do
	docker cp "${CONTAINER}:/var/opt/mssql/data/big_chain_${f}" "${OUT}/big_chain_${f}"
done
ls -la "${OUT}"
