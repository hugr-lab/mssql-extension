#!/usr/bin/env bash
# Spec 090 C3 speed-ups: a latency lab for the backup functions over httpfs -- an S3 server of its own, RustFS on TLS
# as compare_remote.sh starts it, behind proxies that delay every chunk a fixed time each way with no cap on throughput
# (a link a cloud region's latency bounds, as spec 097's lab was). Not run by CI.
#
#   test/backup/bench/latency_lab.sh up DIR...   the server (CONTAINER, default mssql-backup-lab, on 127.0.0.1:PORT,
#                                                default 19443), each DIR's .bak / .trn into s3://lab/<its name>/, the
#                                                proxies on PORT+1 (+0 ms), PORT+2 (+20 ms), PORT+3 (+100 ms each way)
#   test/backup/bench/latency_lab.sh down        the proxies stopped, the container removed (by its id), the lab's
#                                                files removed
#
# The lab's files are kept in LAB (default ~/.cache/mssql-backup-lab, made mode 700: no other user reads the
# certificate's key): the certificate, the container's id, the proxies' pids, and `env` (mode 600) with the credentials
# generated here -- KEY_ID, SECRET, CA, never printed -- which changes_bench.py reads (LAB_ENV=$LAB/env, LAB_PORT one
# of the proxies'). Needs docker, openssl, curl, the aws CLI.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LAB="${LAB:-${HOME}/.cache/mssql-backup-lab}"
PORT="${PORT:-19443}"
CONTAINER="${CONTAINER:-mssql-backup-lab}"
# RustFS 1.0.4, as compare_remote.sh pins it.
IMAGE="rustfs/rustfs@sha256:ed9210d6411d77ffceb70d94b964a3cb7d225983368bc25bebe01e995293dcc2"
cmd="${1:-}"
shift || true
if [ "${cmd}" = down ]; then
	if [ -f "${LAB}/proxies.pid" ]; then
		while read -r p; do kill "${p}" 2>/dev/null || true; done <"${LAB}/proxies.pid"
	fi
	if [ -f "${LAB}/container.id" ]; then
		docker rm -fv "$(cat "${LAB}/container.id")" >/dev/null 2>&1 || true
	fi
	rm -rf "${LAB}/certs" "${LAB}/env" "${LAB}/proxies.pid" "${LAB}/container.id" "${LAB}/aws_config"
	exit 0
fi
[ "${cmd}" = up ] || { echo "usage: latency_lab.sh up DIR... | down" >&2; exit 1; }
if docker container inspect "${CONTAINER}" >/dev/null 2>&1; then
	echo "ERROR: a container named ${CONTAINER} exists; remove it, or set CONTAINER" >&2
	exit 1
fi
unset AWS_PROFILE AWS_DEFAULT_PROFILE AWS_SESSION_TOKEN AWS_SECURITY_TOKEN
# The lab's directory private (no other user reads the key through it); its certs/ one the container mounts, which a
# container user other than its owner (a Linux host) must enter: 755 under the private parent (review of #849).
(umask 077 && mkdir -p "${LAB}/certs")
chmod 700 "${LAB}"
chmod 755 "${LAB}/certs"
openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj /CN=localhost \
	-addext "subjectAltName=DNS:localhost,IP:127.0.0.1" \
	-keyout "${LAB}/certs/rustfs_key.pem" -out "${LAB}/certs/rustfs_cert.pem" 2>/dev/null
chmod 644 "${LAB}/certs/rustfs_key.pem"
CERT="${LAB}/certs/rustfs_cert.pem"
access_key="$(openssl rand -hex 12)"
secret_key="$(openssl rand -hex 24)"
(umask 077 && printf 'KEY_ID=%s\nSECRET=%s\nCA=%s\n' "${access_key}" "${secret_key}" "${CERT}" >"${LAB}/env")
# Created, then started: the id is known before a start can fail, so `down` removes a container that never ran too.
id="$(RUSTFS_ACCESS_KEY="${access_key}" RUSTFS_SECRET_KEY="${secret_key}" docker create --name "${CONTAINER}" \
	--memory 2g -p "127.0.0.1:${PORT}:9000" -e RUSTFS_ACCESS_KEY -e RUSTFS_SECRET_KEY -e RUSTFS_TLS_PATH=/tls \
	-e RUSTFS_ADDRESS=0.0.0.0:9000 -v "${LAB}/certs:/tls:ro" --entrypoint rustfs "${IMAGE}" server /data)"
echo "${id}" >"${LAB}/container.id"
docker start "${id}" >/dev/null
up() { [ "$(curl -s -o /dev/null -w '%{http_code}' --cacert "${CERT}" "https://localhost:${PORT}/")" != 000 ]; }
for _ in $(seq 1 60); do
	up && break
	sleep 1
done
if ! up; then
	log="$(docker logs "${id}" 2>&1 | tail -20)"
	log="${log//"${secret_key}"/***}"
	log="${log//"${access_key}"/***}"
	echo "ERROR: the S3 server did not start; its log (run 'latency_lab.sh down' to clean up):" >&2
	printf '%s\n' "${log}" >&2
	exit 1
fi
printf '[default]\ns3 =\n  preferred_transfer_client = classic\n' >"${LAB}/aws_config"
s3() {
	AWS_CONFIG_FILE="${LAB}/aws_config" AWS_SHARED_CREDENTIALS_FILE=/dev/null \
		AWS_ACCESS_KEY_ID="${access_key}" AWS_SECRET_ACCESS_KEY="${secret_key}" \
		AWS_DEFAULT_REGION=us-east-1 AWS_CA_BUNDLE="${CERT}" \
		AWS_REQUEST_CHECKSUM_CALCULATION=when_required AWS_RESPONSE_CHECKSUM_VALIDATION=when_required \
		aws --endpoint-url "https://localhost:${PORT}" "$@"
}
s3 s3 mb s3://lab >/dev/null
for d in "$@"; do
	s3 s3 cp --recursive --only-show-errors "${d}" "s3://lab/$(basename "${d}")" --exclude '*' \
		--include '*.bak' --include '*.trn'
done
: >"${LAB}/proxies.pid"
for delay in 0 20 100; do
	case "${delay}" in 0) p=$((PORT + 1)) ;; 20) p=$((PORT + 2)) ;; *) p=$((PORT + 3)) ;; esac
	nohup python3 -I "${HERE}/delay_proxy.py" "${p}" "${PORT}" "${delay}" >/dev/null 2>&1 &
	echo $! >>"${LAB}/proxies.pid"
done
# A proxy that did not start (its port another lab's) would leave this lab behind the other one's.
sleep 1
while read -r p; do
	kill -0 "${p}" 2>/dev/null || { echo "ERROR: a proxy did not start: are ports $((PORT + 1))-$((PORT + 3)) free? (set PORT; then 'latency_lab.sh down')" >&2; exit 1; }
done <"${LAB}/proxies.pid"
echo "lab up: s3://lab/ through localhost:$((PORT + 1)) (+0 ms), :$((PORT + 2)) (+20 ms), :$((PORT + 3)) (+100 ms each way)"
