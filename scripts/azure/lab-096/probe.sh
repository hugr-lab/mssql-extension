#!/usr/bin/env bash
# Spec 096's lab probe, run on a platform that has a managed or a workload identity (lab.sh run puts it there).
#
# It records what the platform gives a process -- the identity variables and the endpoint's answers, status, headers
# and body, the token's text never -- and then, given the extension and a DuckDB CLI, attaches to the lab's Azure SQL
# database with a token from that endpoint and asks the server who it is. The report goes to stdout and, when
# RESULT_URL is set (a blob SAS with create / write), to that blob.
#
# Environment:
#   PROBE_PLATFORM   the platform's name, for the report
#   RESULT_URL       where the report goes (optional)
#   SQL_SERVER       the lab's server, <name>.database.windows.net; SQL_DATABASE its database
#   UAMI_CLIENT_ID   the lab's user-assigned identity (optional): asked for beside the system-assigned one
#   UAMI_OBJECT_ID, UAMI_RESOURCE_ID  its other two names (optional), for the metadata service (M2)
#   EXT_URL, CLI_URL the extension and the DuckDB CLI to run (optional: without them, the endpoints alone)
#   SQL_URL          a SQL file to run instead of the token's ATTACH (optional: spec 096's own providers, once built)
#   PROBE_RESOURCE   the token's resource (default https://database.windows.net/)
set -uo pipefail

RESOURCE="${PROBE_RESOURCE:-https://database.windows.net/}"
WORK="$(mktemp -d)"
REPORT="${WORK}/report.txt"
TOKEN_FILE="${WORK}/token"
trap 'rm -rf "${WORK}"' EXIT

say() { printf '%s\n' "$*" | tee -a "${REPORT}"; }
secret_header() { # $1 = name, $2 = value: a file curl reads with -H @file
	local f
	f="$(mktemp "${WORK}/h.XXXXXX")"
	printf '%s: %s\n' "$1" "$2" >"${f}"
	echo "${f}"
}
section() { say ""; say "== $*"; }

urlencode() { python3 -c 'import sys, urllib.parse; print(urllib.parse.quote(sys.argv[1], safe=""))' "$1" 2>/dev/null ||
	printf '%s' "$1" | jq -sRr @uri; }

# A token answer with its secret parts removed: access_token / refresh_token / id_token replaced by their length, the
# JWT's claims (no signature) shown instead -- exp against expires_on is measurement M4.
redact() {
	python3 - "$1" <<'PY' 2>/dev/null || sed -E 's/"(access_token|refresh_token|id_token)"[[:space:]]*:[[:space:]]*"[^"]*"/"\1":"<redacted>"/g' "$1"
import base64, json, sys
raw = open(sys.argv[1], encoding="utf-8", errors="replace").read()
try:
    body = json.loads(raw)
except ValueError:
    print(raw[:2000]); sys.exit(0)
if isinstance(body, dict):
    token = body.get("access_token")
    for k in ("access_token", "refresh_token", "id_token"):
        if k in body:
            body[k] = "<redacted, %d characters>" % len(str(body[k]))
    if isinstance(token, str) and token.count(".") == 2:
        part = token.split(".")[1]
        part += "=" * (-len(part) % 4)
        try:
            claims = json.loads(base64.urlsafe_b64decode(part))
            body["_claims"] = {k: claims.get(k) for k in ("aud", "iss", "exp", "iat", "nbf", "oid", "appid", "azp",
                                                           "xms_mirid", "idtyp", "sub") if k in claims}
        except Exception:
            body["_claims"] = "not decoded"
print(json.dumps(body, indent=1, sort_keys=True))
PY
}

# One request: its status line, its headers and its body (redacted) into the report; the token, when there is one,
# into TOKEN_FILE (the first good one wins). Arguments: a label, then curl's own arguments. A secret header goes in a
# file (curl -H @file), never on the command line another local user can read.
ask() {
	local label="$1"
	shift
	local head="${WORK}/head" body="${WORK}/body"
	rm -f "${head}" "${body}"
	section "${label}"
	local started ended
	started=$(date +%s%N 2>/dev/null || date +%s)
	curl -sS -m 20 -D "${head}" -o "${body}" "$@" 2>>"${REPORT}"
	local rc=$?
	ended=$(date +%s%N 2>/dev/null || date +%s)
	say "curl exit ${rc}; elapsed $(((ended - started) / 1000000)) ms"
	[ -s "${head}" ] && sed -E 's/\r$//; s/^(Authorization|X-IDENTITY-HEADER|secret):.*/\1: <redacted>/I' "${head}" | tee -a "${REPORT}" >/dev/null
	[ -s "${body}" ] && redact "${body}" | tee -a "${REPORT}" >/dev/null
	local token
	token=$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1])).get("access_token", ""))' "${body}" 2>/dev/null ||
		jq -r '.access_token // empty' "${body}" 2>/dev/null)
	if [ -n "${token}" ]; then
		# The first token wins: the platform's own endpoint is asked before the instance metadata service, which on an
		# AKS node answers a pod with the node's identity.
		[ -s "${TOKEN_FILE}" ] || printf '%s' "${token}" >"${TOKEN_FILE}"
		say "-> a token (${#token} characters)"
	fi
	return 0
}

last_token() { # the last answer's token, or nothing
	python3 -c 'import json, sys; print(json.load(open(sys.argv[1])).get("access_token", ""))' "${WORK}/body" 2>/dev/null || true
}

section "platform: ${PROBE_PLATFORM:-unknown}; $(date -u +%Y-%m-%dT%H:%M:%SZ); $(uname -srm)"
section "identity variables"
for v in IDENTITY_ENDPOINT IDENTITY_HEADER IDENTITY_SERVER_THUMBPRINT IDENTITY_API_VERSION IMDS_ENDPOINT MSI_ENDPOINT \
	MSI_SECRET AZURE_CLIENT_ID AZURE_TENANT_ID AZURE_FEDERATED_TOKEN_FILE AZURE_AUTHORITY_HOST AZURE_POD_IDENTITY_AUTHORITY_HOST \
	ACC_CLOUD ACC_TERM_ID APPSETTING_WEBSITE_SITE_NAME WEBSITE_SITE_NAME CONTAINER_APP_NAME MLFLOW_TRACKING_URI \
	AZUREML_RUN_ID Fabric_ApplicationName; do
	val="${!v-}"
	case "${v}" in
	IDENTITY_HEADER | MSI_SECRET) [ -n "${val}" ] && val="<set, ${#val} characters>" ;;
	esac
	[ -n "${val}" ] && say "${v}=${val}"
done
# An Arc-enabled server's agent sets its variables for services (systemd's DefaultEnvironment), not for every shell.
ARC_CONF=/lib/systemd/system.conf.d/azcmagent.conf
if [ -z "${IDENTITY_ENDPOINT-}" ] && [ -r "${ARC_CONF}" ]; then
	say "(none in this process; ${ARC_CONF} says:)"
	grep -o '[A-Z_]*=[^" ]*' "${ARC_CONF}" | tee -a "${REPORT}"
	eval "$(grep -o '[A-Z_]*=[^" ]*' "${ARC_CONF}" | sed 's/^/export /')"
fi

q="resource=$(urlencode "${RESOURCE}")"
uami=""
[ -n "${UAMI_CLIENT_ID-}" ] && uami="&client_id=${UAMI_CLIENT_ID}"

if [ -n "${AZURE_FEDERATED_TOKEN_FILE-}" ] && [ -r "${AZURE_FEDERATED_TOKEN_FILE}" ]; then
	# Workload identity (spec 096 D5): the federated token exchanged as a client assertion.
	section "federated token file"
	ls -l "${AZURE_FEDERATED_TOKEN_FILE}" | tee -a "${REPORT}"
	python3 - "${AZURE_FEDERATED_TOKEN_FILE}" <<'PY' 2>/dev/null | tee -a "${REPORT}"
import base64, json, sys
t = open(sys.argv[1]).read().strip().split(".")[1]
t += "=" * (-len(t) % 4)
c = json.loads(base64.urlsafe_b64decode(t))
print(json.dumps({k: c.get(k) for k in ("aud", "iss", "sub", "exp", "iat")}, sort_keys=True))
PY
	authority="${AZURE_AUTHORITY_HOST:-https://login.microsoftonline.com/}"
	ask "workload identity exchange (${authority})" -X POST "${authority%/}/${AZURE_TENANT_ID}/oauth2/v2.0/token" \
		--data-urlencode "client_id=${AZURE_CLIENT_ID}" \
		--data-urlencode "scope=${RESOURCE%/}/.default" \
		--data-urlencode "grant_type=client_credentials" \
		--data-urlencode "client_assertion_type=urn:ietf:params:oauth:client-assertion-type:jwt-bearer" \
		--data-urlencode "client_assertion@${AZURE_FEDERATED_TOKEN_FILE}"
fi

if [ -n "${IDENTITY_ENDPOINT-}" ] && [ -n "${IDENTITY_HEADER-}" ] && [ -z "${IDENTITY_SERVER_THUMBPRINT-}" ]; then
	# App Service, Functions, Container Apps (2019-08-01, X-IDENTITY-HEADER).
	ask "App Service form, system-assigned" -H @"$(secret_header X-IDENTITY-HEADER "${IDENTITY_HEADER}")" "${IDENTITY_ENDPOINT}?api-version=2019-08-01&${q}"
	[ -n "${uami}" ] && ask "App Service form, user-assigned" -H @"$(secret_header X-IDENTITY-HEADER "${IDENTITY_HEADER}")" \
		"${IDENTITY_ENDPOINT}?api-version=2019-08-01&${q}${uami}"
	ask "App Service form, an id not assigned" -H @"$(secret_header X-IDENTITY-HEADER "${IDENTITY_HEADER}")" \
		"${IDENTITY_ENDPOINT}?api-version=2019-08-01&${q}&client_id=00000000-0000-0000-0000-000000000001"
elif [ -n "${IDENTITY_ENDPOINT-}" ] && [ -n "${IMDS_ENDPOINT-}" ]; then
	# Azure Arc (spec 096 PR 6): a 401 naming a key file, then the request with the file's content.
	ask "Arc, the challenge" -H "Metadata: true" "${IDENTITY_ENDPOINT}?api-version=2020-06-01&${q}"
	keyfile=$(grep -i '^WWW-Authenticate:' "${WORK}/head" | sed -E 's/.*realm=([^[:space:]]+).*/\1/I' | tr -d '\r"')
	if [ -n "${keyfile}" ]; then
		section "Arc key file"
		ls -l "${keyfile}" "$(dirname "${keyfile}")" 2>&1 | tee -a "${REPORT}"
		say "size $(wc -c <"${keyfile}" 2>/dev/null) bytes"
		ask "Arc, with the key" -H "Metadata: true" -H @"$(secret_header Authorization "Basic $(cat "${keyfile}" 2>/dev/null)")" \
			"${IDENTITY_ENDPOINT}?api-version=2020-06-01&${q}"
	fi
elif [ -n "${MSI_ENDPOINT-}" ] && [ -n "${MSI_SECRET-}" ]; then
	# Azure ML compute (spec 096 rule 5a: the 2017-09-01 form, header secret, clientid).
	ask "Azure ML form, system-assigned" -H @"$(secret_header secret "${MSI_SECRET}")" "${MSI_ENDPOINT}?api-version=2017-09-01&${q}"
	[ -n "${UAMI_CLIENT_ID-}" ] && ask "Azure ML form, user-assigned (clientid)" -H @"$(secret_header secret "${MSI_SECRET}")" \
		"${MSI_ENDPOINT}?api-version=2017-09-01&${q}&clientid=${UAMI_CLIENT_ID}"
elif [ -n "${MSI_ENDPOINT-}" ]; then
	# Cloud Shell (spec 096 rule 5b): believed a POST with a form body and Metadata: true.
	ask "Cloud Shell form (POST)" -X POST -H "Metadata: true" --data-urlencode "resource=${RESOURCE}" "${MSI_ENDPOINT}"
	ask "Cloud Shell form (GET)" -H "Metadata: true" "${MSI_ENDPOINT}?${q}"
fi

# The instance metadata service: a VM's, an AKS node's -- and its answer where it is not the platform's (M3, M7).
ask "IMDS, no id named" -H "Metadata: true" --connect-timeout 3 \
	"http://169.254.169.254/metadata/identity/oauth2/token?api-version=2018-02-01&${q}"
imds_token="$(last_token)" # the first answer's, against the second's below
[ -n "${uami}" ] && ask "IMDS, user-assigned" -H "Metadata: true" --connect-timeout 3 \
	"http://169.254.169.254/metadata/identity/oauth2/token?api-version=2018-02-01&${q}${uami}"
# On a VM alone (nothing above gave a platform): the other names of an identity, one not assigned, and the service's
# own cache (M2, M4).
if [ -z "${IDENTITY_ENDPOINT-}${MSI_ENDPOINT-}${AZURE_FEDERATED_TOKEN_FILE-}" ]; then
	imds="http://169.254.169.254/metadata/identity/oauth2/token?api-version=2018-02-01&${q}"
	[ -n "${UAMI_OBJECT_ID-}" ] && ask "IMDS, user-assigned by object_id" -H "Metadata: true" --connect-timeout 3 \
		"${imds}&object_id=${UAMI_OBJECT_ID}"
	[ -n "${UAMI_RESOURCE_ID-}" ] && ask "IMDS, user-assigned by msi_res_id" -H "Metadata: true" --connect-timeout 3 \
		"${imds}&msi_res_id=$(urlencode "${UAMI_RESOURCE_ID}")"
	ask "IMDS, an id not assigned" -H "Metadata: true" --connect-timeout 3 "${imds}&client_id=00000000-0000-0000-0000-000000000001"
	if [ -n "${imds_token}" ]; then
		ask "IMDS, no id named, again" -H "Metadata: true" --connect-timeout 3 "${imds}"
		if [ "$(last_token)" = "${imds_token}" ]; then say "-> the same token as the first time"; else say "-> another token than the first time"; fi
	fi
fi

# A SQL file of your own runs with no token too: its secret asks the platform itself.
if { [ -s "${TOKEN_FILE}" ] || [ -n "${SQL_URL-}" ]; } && [ -n "${EXT_URL-}" ] && [ -n "${CLI_URL-}" ] && [ -n "${SQL_SERVER-}" ]; then
	section "DuckDB with the extension, $([ -n "${SQL_URL-}" ] && echo "your SQL file" || echo "attached with the token")"
	curl -fsS -m 300 -o "${WORK}/mssql.duckdb_extension" "${EXT_URL}" && curl -fsS -m 300 -o "${WORK}/duckdb" "${CLI_URL}" ||
		say "could not download the extension or the CLI"
	chmod +x "${WORK}/duckdb" 2>/dev/null
	if [ -n "${SQL_URL-}" ]; then
		curl -fsS -m 60 -o "${WORK}/probe.sql" "${SQL_URL}" || say "could not download the SQL file"
		sed -i.bak "s#{EXTENSION}#${WORK}/mssql.duckdb_extension#g; s#{SQL_SERVER}#${SQL_SERVER}#g; s#{SQL_DATABASE}#${SQL_DATABASE}#g" "${WORK}/probe.sql"
	else
		{
			echo "LOAD '${WORK}/mssql.duckdb_extension';"
			echo "ATTACH 'Server=${SQL_SERVER};Database=${SQL_DATABASE}' AS lab (TYPE mssql, ACCESS_TOKEN '$(cat "${TOKEN_FILE}")');"
			echo "SELECT * FROM mssql_scan('lab', 'SELECT SUSER_SNAME() AS login_name, DB_NAME() AS database_name');"
		} >"${WORK}/probe.sql"
	fi
	chmod 600 "${WORK}/probe.sql"
	export HOME="${HOME:-${WORK}}" # DuckDB installs an extension under it; run-command may give none
	"${WORK}/duckdb" -unsigned -no-agent -csv -bail -c ".read ${WORK}/probe.sql" >"${WORK}/sql.out" 2>&1
	say "duckdb exit $?"
	sed -E 's/eyJ[A-Za-z0-9._-]{20,}/<token>/g' "${WORK}/sql.out" | tee -a "${REPORT}"
	# The extension's trust store on Linux is OpenSSL's OPENSSLDIR (/etc/ssl): a distribution that keeps its bundle
	# elsewhere (the RHEL family: Azure Linux, Fedora) fails the server's certificate. Said, then run again with the
	# bundle the distribution has, so the identity is still checked.
	if grep -q 'certificate verification failed\|not trusted' "${WORK}/sql.out" && [ -z "${SSL_CERT_FILE-}" ]; then
		for bundle in /etc/ssl/certs/ca-certificates.crt /etc/pki/tls/certs/ca-bundle.crt /etc/ssl/ca-bundle.pem \
			/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem /etc/ssl/cert.pem; do
			[ -s "${bundle}" ] || continue
			section "again with SSL_CERT_FILE=${bundle} (the extension did not find this distribution's CA bundle)"
			SSL_CERT_FILE="${bundle}" "${WORK}/duckdb" -unsigned -no-agent -csv -bail -c ".read ${WORK}/probe.sql" >"${WORK}/sql.out" 2>&1
			say "duckdb exit $?"
			sed -E 's/eyJ[A-Za-z0-9._-]{20,}/<token>/g' "${WORK}/sql.out" | tee -a "${REPORT}"
			break
		done
	fi
fi

if [ -n "${RESULT_URL-}" ]; then
	curl -sS -m 60 -X PUT -H "x-ms-blob-type: BlockBlob" -H "Content-Type: text/plain; charset=utf-8" \
		--data-binary @"${REPORT}" "${RESULT_URL}" >/dev/null && echo "(report uploaded)"
fi
