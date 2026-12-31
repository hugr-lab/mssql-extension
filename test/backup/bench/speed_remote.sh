#!/usr/bin/env bash
# speed_bench.py over the latency lab (latency_lab.sh): the lab brought up with DIR's backups, a run for each delay of
# DELAYS (each way, ms: 0, 20 or 100; default 20), the lab taken down however the script ends. DUCKDB is a build with
# httpfs (make backup-oracle-build). Not run by CI (`make bench-backup-remote`).
#
#   test/backup/bench/speed_remote.sh DIR [speed_bench.py's arguments]
#
# The results: DIR/remote_<delay>ms_<when>.json. --repeats is 1 unless given.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DIR="$(cd "$1" && pwd)"
shift
DUCKDB="${DUCKDB:-build/release/duckdb}"
PORT="${PORT:-24443}"
export LAB="${LAB:-${DIR}/lab}" PORT CONTAINER="${CONTAINER:-mssql-backup-speed-lab}"
for delay in ${DELAYS:=20}; do
	case "${delay}" in 0 | 20 | 100) ;; *) echo "ERROR: DELAYS: 0, 20 or 100, not ${delay}" >&2; exit 1 ;; esac
done
if [ -e "${LAB}/container.id" ]; then
	echo "ERROR: a lab is up in ${LAB}; take it down (latency_lab.sh down), or set LAB" >&2
	exit 1
fi
trap '"${HERE}/latency_lab.sh" down' EXIT
case " $* " in
*" --suite scale "* | *" --suite=scale "*)
	"${HERE}/latency_lab.sh" up "${DIR}/scale"
	set -- "$@" --sizes "${DIR}/scale/sizes.csv"
	;;
*" --suite encrypted "* | *" --suite=encrypted "*)
	"${HERE}/latency_lab.sh" up "${DIR}"/{scale,encrypted}
	set -- "$@" --sizes "${DIR}/scale/sizes.csv"
	;;
*) "${HERE}/latency_lab.sh" up "${DIR}"/{full,chain,logs01,logs04,logs16,logs64,diffs64} ;;
esac
status=0
when="$(date +%Y%m%d_%H%M%S)"
for delay in ${DELAYS}; do
	case "${delay}" in 0) port=$((PORT + 1)) ;; 20) port=$((PORT + 2)) ;; *) port=$((PORT + 3)) ;; esac
	echo "== +${delay} ms each way"
	# The arguments before DUCKDB: a build named there is the older of the two, as in `make bench-backup`.
	LAB_ENV="${LAB}/env" LAB_PORT="${port}" LAB_DELAY="${delay}" python3 -I "${HERE}/speed_bench.py" --root s3://lab \
		--repeats 1 --timeout 1800 "$@" --duckdb "${DUCKDB}" --out "${DIR}/remote_${delay}ms_${when}.json" || status=1
done
exit "${status}"
