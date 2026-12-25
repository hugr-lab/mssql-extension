#!/usr/bin/env bash
# A directory kept between CI runs as one object of an R2 bucket, for caches too large for the
# repository's 10 GB of Actions cache.
#
#   r2_cache.sh restore <name> <dir>   the object into <dir>
#   r2_cache.sh save <name> <dir>      <dir> over the object
#
# One object a name (<name>.tar): a save replaces it whole, so nothing piles up. Who may save is the
# workflow's to say (main only: every pull request reads the object).
#
# A cache is never what fails a job: without credentials (a pull request from a fork), with no object
# yet, or when R2 answers with an error, it warns or says so and exits 0 -- the build is cold.
#
# Environment: MSSQL_R2_ACCESS_KEY, MSSQL_R2_ACCESS_SECRET_KEY, MSSQL_R2_URL, R2_CACHE_BUCKET.
set -euo pipefail

if [ $# != 3 ] || { [ "$1" != restore ] && [ "$1" != save ]; }; then
	echo "usage: $0 restore|save <name> <dir>" >&2
	exit 2
fi
action="$1" name="$2" dir="$3"

for var in MSSQL_R2_ACCESS_KEY MSSQL_R2_ACCESS_SECRET_KEY MSSQL_R2_URL R2_CACHE_BUCKET; do
	if [ -z "${!var:-}" ]; then
		echo "::notice::R2 cache: ${var} is not set (a pull request from a fork?): ${name} is not ${action}d"
		exit 0
	fi
done
# The checksums: R2 refuses the CLI's default ones on a multipart upload (backup-oracle.yml).
export AWS_ACCESS_KEY_ID="${MSSQL_R2_ACCESS_KEY}" AWS_SECRET_ACCESS_KEY="${MSSQL_R2_ACCESS_SECRET_KEY}" \
	AWS_DEFAULT_REGION=auto AWS_ENDPOINT_URL="${MSSQL_R2_URL%/}" \
	AWS_REQUEST_CHECKSUM_CALCULATION=when_required AWS_RESPONSE_CHECKSUM_VALIDATION=when_required
object="s3://${R2_CACHE_BUCKET}/${name}.tar"
# Beside <dir>, on its disk.
mkdir -p "${dir}"
work="$(mktemp -d "${dir%/}.r2.XXXXXX")"
trap 'rm -rf "${work}"' EXIT

copy() { # $1 = from, $2 = to: three tries
	local attempt
	for attempt in 1 2 3; do
		if aws s3 cp --only-show-errors "$1" "$2"; then
			return 0
		fi
		[ "${attempt}" = 3 ] || sleep $((attempt * 5))
	done
	return 1
}

if [ "${action}" = restore ]; then
	if ! found="$(aws s3 ls "${object}" 2>&1)"; then
		# `ls` exits 1 with no output when there is no such object.
		if [ -z "${found}" ]; then
			echo "R2 cache: no ${name} stored yet"
		else
			echo "::warning::R2 cache: looking up ${name} failed: ${found}"
		fi
		exit 0
	fi
	# Unpacked aside first: a file cut short leaves <dir> as it was.
	mkdir "${work}/unpacked"
	if copy "${object}" "${work}/cache.tar" && tar -xf "${work}/cache.tar" -C "${work}/unpacked"; then
		rm -rf "${dir}"
		mv "${work}/unpacked" "${dir}"
		echo "R2 cache: ${name} restored, $(du -sh "${dir}" | cut -f1)"
	else
		echo "::warning::R2 cache: ${name} was not restored"
	fi
	exit 0
fi

# No compression: ccache compresses its own files.
if [ -z "$(ls -A "${dir}")" ]; then
	echo "::warning::R2 cache: ${dir} is empty: ${name} is left as it is"
elif tar -cf "${work}/cache.tar" -C "${dir}" . && copy "${work}/cache.tar" "${object}"; then
	echo "R2 cache: ${name} saved, $(du -sh "${work}/cache.tar" | cut -f1)"
else
	echo "::warning::R2 cache: ${name} was not saved"
fi
