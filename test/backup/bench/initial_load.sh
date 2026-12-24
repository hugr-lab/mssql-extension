#!/usr/bin/env bash
# Spec 089 task 13: initial_load.sql's backup made on a throwaway SQL Server 2022 (CONTAINER, default
# mssql-backup-initial-load; its memory capped, a password of its own in this shell's environment only, never printed) and
# copied to OUT (default /tmp/initial_load); the container is removed however the script ends. Not run by CI.
#
#   test/backup/bench/initial_load.sh [OUT]
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:-/tmp/initial_load}"
CONTAINER="${CONTAINER:-mssql-backup-initial-load}"
IMAGE="$(awk '$1 == "2022" { print $2 }' "${HERE}/../gen/images.txt")"
if docker ps -a --format '{{.Names}}' | grep -qx "${CONTAINER}"; then
	echo "ERROR: a container named ${CONTAINER} exists; remove it, or set CONTAINER" >&2
	exit 1
fi
SA_PASSWORD="Bk$(openssl rand -hex 16)!a1"
export MSSQL_SA_PASSWORD="${SA_PASSWORD}" SQLCMDPASSWORD="${SA_PASSWORD}" MSSQL_MEMORY_LIMIT_MB=6144
id="$(docker create --name "${CONTAINER}" --memory 8g -e ACCEPT_EULA=Y -e MSSQL_SA_PASSWORD -e MSSQL_MEMORY_LIMIT_MB \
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
docker cp "${HERE}/initial_load.sql" "${CONTAINER}:/tmp/initial_load.sql"
sql -i /tmp/initial_load.sql
mkdir -p "${OUT}"
docker cp "${CONTAINER}:/var/opt/mssql/data/initial_full.bak" "${OUT}/initial_full.bak"
ls -la "${OUT}"
