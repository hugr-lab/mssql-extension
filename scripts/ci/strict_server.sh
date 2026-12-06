#!/bin/bash
# strict_server.sh - make a running SQL Server 2025 container the strict lane's server (spec 098).
#
# Usage: strict_server.sh <step> <container> [ca_out] [server_out]
#   certificate  Make a CA and a server certificate for `localhost` inside the container, configure them
#                (network.tlscert / network.tlskey) and restart. The CA's certificate is written to
#                <ca_out> on the host: the client names it in SSL_CERT_FILE. With <server_out>, the
#                server's own certificate is written there too: what ServerCertificate pins
#                (MSSQL_TEST_SERVER_CERT, attach_server_certificate_live.test).
#   force        Turn Force Strict Encryption on (network.forcestrict = 1) and restart. After this the
#                server closes every TDS 7.x connection at its PRELOGIN, so a test that passes has
#                connected with Encrypt=Strict: that is the lane's proof, per file.
#
# Seed the databases between the two steps: sqlcmd in the container reaches the server with -C until
# `force`, and not after (it would need -Ns and the CA in the container's trust store).
#
# Why not the service container's own certificate: SQL Server refuses a strict connection on the
# certificate it generates at startup (errorlog 17821), and Encrypt=Strict always verifies.
#
# CONTAINER_CLI (default docker) names the CLI; Apple's `container` takes the same subcommands used here.
# SQL Server 2022 has no network.forcestrict and took no strict connection in E2: this is for 2025 on.

set -euo pipefail

STEP="${1:-}"
NAME="${2:-}"
CA_OUT="${3:-}"
SERVER_OUT="${4:-}"
CLI="${CONTAINER_CLI:-docker}"
SA_PASSWORD="${MSSQL_TEST_PASS:-TestPassword1}"
CONF=/opt/mssql/bin/mssql-conf

if [[ -z "$STEP" ]] || [[ -z "$NAME" ]]; then
    echo "Usage: $0 <certificate|force> <container> [ca_out] [server_out]" >&2
    exit 1
fi

# The two probes of restart_and_wait, as functions: the password and the names reach their commands as
# single arguments. (They were strings run through eval, which parses its text a second time: a password
# holding a `$` was expanded there. CodeRabbit's review of the stack.)
probe_login() {
    "$CLI" exec "$NAME" /opt/mssql-tools18/bin/sqlcmd -S localhost -U sa -P "$SA_PASSWORD" -C -Q 'SELECT 1'
}

# A TLS-first handshake from inside the container that COMPLETED and verified against the lane's CA (see `force`).
probe_strict() {
    "$CLI" exec "$NAME" sh -c 'out=$(echo | openssl s_client -connect localhost:1433 -alpn tds/8.0 -CAfile /var/opt/mssql/ca.pem -verify_return_error 2>&1); echo "$out" | grep -q "ALPN protocol: tds/8.0" && echo "$out" | grep -q "Verify return code: 0 (ok)"'
}

# The server is back when a login works again, counted from the restart: the port alone answers earlier.
restart_and_wait() {
    local probe="$1"
    "$CLI" stop "$NAME" > /dev/null
    "$CLI" start "$NAME" > /dev/null
    for _ in $(seq 1 60); do
        if "$probe" > /dev/null 2>&1; then
            return 0
        fi
        sleep 3
    done
    echo "ERROR: SQL Server in $NAME did not come back after the restart" >&2
    "$CLI" logs "$NAME" 2>&1 | tail -20 >&2
    exit 1
}

case "$STEP" in
certificate)
    if [[ -z "$CA_OUT" ]]; then
        echo "ERROR: certificate needs <ca_out>, the host path for the CA's certificate" >&2
        exit 1
    fi
    # Generated in the container, as the mssql user: the key is then its own, mode 400, as SQL Server wants.
    "$CLI" exec "$NAME" sh -c '
        set -e
        cd /var/opt/mssql
        openssl req -x509 -nodes -newkey rsa:2048 -subj "/CN=mssql-extension strict lane CA" \
            -keyout ca.key -out ca.pem -days 7 \
            -addext "basicConstraints=critical,CA:TRUE" -addext "keyUsage=critical,keyCertSign,cRLSign" 2> /dev/null
        openssl req -nodes -newkey rsa:2048 -subj "/CN=localhost" -keyout strict.key -out strict.csr 2> /dev/null
        printf "subjectAltName=DNS:localhost,IP:127.0.0.1\nbasicConstraints=CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\n" > strict.ext
        openssl x509 -req -in strict.csr -CA ca.pem -CAkey ca.key -CAcreateserial -out strict.pem -days 7 \
            -extfile strict.ext 2> /dev/null
        chmod 400 strict.key
        rm -f ca.key strict.csr strict.ext'
    "$CLI" exec "$NAME" "$CONF" set network.tlscert /var/opt/mssql/strict.pem > /dev/null
    "$CLI" exec "$NAME" "$CONF" set network.tlskey /var/opt/mssql/strict.key > /dev/null
    "$CLI" exec "$NAME" cat /var/opt/mssql/ca.pem > "$CA_OUT"
    if ! grep -q "BEGIN CERTIFICATE" "$CA_OUT"; then
        echo "ERROR: no CA certificate came out of $NAME" >&2
        exit 1
    fi
    if [[ -n "$SERVER_OUT" ]]; then
        "$CLI" exec "$NAME" cat /var/opt/mssql/strict.pem > "$SERVER_OUT"
        if ! grep -q "BEGIN CERTIFICATE" "$SERVER_OUT"; then
            echo "ERROR: no server certificate came out of $NAME" >&2
            exit 1
        fi
    fi
    restart_and_wait probe_login
    # Into a variable first: under pipefail `logs | grep -q` fails when grep leaves before logs has finished.
    server_log=$("$CLI" logs "$NAME" 2>&1 || true)
    if ! grep -q "strict.pem.*was successfully loaded for encryption" <<< "$server_log"; then
        echo "ERROR: SQL Server did not load the lane's certificate" >&2
        "$CLI" logs "$NAME" 2>&1 | grep -i certificate | tail -5 >&2
        exit 1
    fi
    echo "Certificate configured; CA written to $CA_OUT."
    ;;
force)
    if ! "$CLI" exec "$NAME" "$CONF" set network.forcestrict 1 > /dev/null; then
        echo "ERROR: this server has no network.forcestrict (SQL Server 2025 or later is needed)" >&2
        exit 1
    fi
    # sqlcmd -C cannot get in any more, so the probe is a TLS-first handshake from inside the container. It
    # counts only when the handshake COMPLETED and verified against the lane's CA: the server selected ALPN
    # tds/8.0 and the chain checked out. "Verify return code: 0" alone is not that -- s_client prints it for
    # a peer that closed before sending any certificate (measured on a 2025 server refusing strict: the
    # first form of this probe passed there; review 2815).
    # (Not the log's "ready" line counted across the restart either: docker keeps a container's log over a
    # restart and Apple's `container` starts it again.)
    restart_and_wait probe_strict
    sleep 5
    # The lane's proof is that this server takes no TDS 7.x connection, and SQL Server 2025 completes the
    # handshake above with the setting OFF too. So assert the refusal itself: the login that seeded the
    # database a moment ago (sqlcmd -C, TDS 7.4) must fail now. If it still gets in, the setting did not
    # take, and a green lane would prove nothing.
    if "$CLI" exec "$NAME" /opt/mssql-tools18/bin/sqlcmd -S localhost -U sa -P "$SA_PASSWORD" -C -l 10 -Q 'SELECT 1' > /dev/null 2>&1; then
        echo "ERROR: a TDS 7.4 login still succeeds: Force Strict Encryption is NOT in effect on $NAME" >&2
        exit 1
    fi
    echo "Force Strict Encryption is on."
    ;;
*)
    echo "ERROR: unknown step '$STEP'" >&2
    exit 1
    ;;
esac
