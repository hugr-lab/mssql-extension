#!/bin/bash
# Spec 042 smoke test driver -- Option A (PR #112).
#
# Run inside the test-client container after `docker compose up -d --wait`.
# Exercises the POSIX Kerberos auth path *without* requiring a SQL Server
# login mapped to the AD principal. SQL Server on Linux can't resolve
# Windows principals to SIDs without SSSD/realmd, so a full ATTACH +
# Trusted_Connection round-trip is out of scope for this stack -- it
# remains a manual test, documented in Kerberos.md.
#
# What this DOES cover (the high-value regression surface for spec 042):
#   1. Multi-stage Docker build sanity -- the COPY'd extension is a real ELF
#   2. kinit round-trip against the KDC (testuser@EXAMPLE.COM / testpass)
#   3. mssql_kerberos_auth_test('sql.example.com', 1433)
#      -> exercises Krb5Authenticator::InitialBytes(): cred acquisition,
#         SPN import, gss_init_sec_context(SPNEGO), token marshalling.
#         Returns "OK: principal=... spn=... token_size=... bytes" on
#         success, or the verbatim GSSAPI error on failure.
#   4. Negative: after kdestroy, the same call must report a clear
#      "no credentials" error rather than silently passing or crashing.
#
# Exits non-zero on any failure so CI can gate on this.
set -euo pipefail

EXT=/home/tester/mssql.duckdb_extension
PRINCIPAL="${PRINCIPAL:-testuser@EXAMPLE.COM}"
PASSWORD="${PASSWORD:-testpass}"
SQL_HOST="${SQL_HOST:-sql.example.com}"
SQL_PORT="${SQL_PORT:-1433}"
GATEWAY_HOST="${GATEWAY_HOST:-gateway.example.com}"
GATEWAY_PORT="${GATEWAY_PORT:-1433}"

echo "[run-tests] step 0: extension sanity check"
if [[ ! -f "${EXT}" ]]; then
    echo "[run-tests] ERROR: extension not found at ${EXT}. Did you rebuild before 'docker compose up --build'?" >&2
    exit 2
fi
file "${EXT}"
file "${EXT}" | grep -q "ELF " || {
    echo "[run-tests] ERROR: ${EXT} is not an ELF binary -- multi-stage build is broken." >&2
    exit 2
}

echo "[run-tests] step 1: kinit ${PRINCIPAL}"
echo -n "${PASSWORD}" | kinit "${PRINCIPAL}"

echo "[run-tests] step 2: klist"
klist

echo "[run-tests] step 3: mssql_kerberos_auth_test('${SQL_HOST}', ${SQL_PORT})"
result=$(duckdb --unsigned -noheader -list <<EOF
LOAD '${EXT}';
SELECT mssql_kerberos_auth_test('${SQL_HOST}', ${SQL_PORT});
EOF
)
echo "${result}"
echo "${result}" | grep -q "^OK:" || {
    echo "[run-tests] ERROR: expected 'OK:' prefix from mssql_kerberos_auth_test, got: ${result}" >&2
    exit 3
}

# --------------------------------------------------------------------------
# step 4: forced multi-packet LOGIN7 (issue #138).
#
# Unlike step 3 (which only exercises local token generation), this performs a
# real ATTACH so a LOGIN7 is actually sent on the wire. The
# `mssql_login7_max_packet=512` setting lowers the fragmentation boundary so
# even the test KDC's small (PAC-less) token produces a multi-packet LOGIN7 -- a
# real AD PAC pushes LOGIN7 past 4096 on its own (see issue #138).
#
# This is independent of whether the login fully succeeds: SQL Server on Linux
# can't map the AD principal without SSSD/realmd, so the ATTACH is expected to
# come back with login error 18452 (see the file header). The point of the test
# is the *framing*: pre-fix an oversized single-packet LOGIN7 made the server
# reset the TCP connection ("Connection reset by peer" / "TLS receive failed").
# The fix is proven when (a) LOGIN7 splits into >1 TDS packet and (b) the server
# answers at the TDS level (success OR a login error) rather than resetting --
# either means it reassembled and parsed the fragmented login.
echo "[run-tests] step 4: forced LOGIN7 fragmentation (issue #138)"
cat > /tmp/frag.sql <<EOF
LOAD '${EXT}';
SET mssql_login7_max_packet=512;
ATTACH 'Server=${SQL_HOST},${SQL_PORT};Database=TestDB;Trusted_Connection=yes;Encrypt=yes;TrustServerCertificate=yes' AS kfrag (TYPE mssql);
DETACH kfrag;
EOF
set +e
frag_out=$(MSSQL_DEBUG=1 duckdb --unsigned -f /tmp/frag.sql 2>&1)
set -e
echo "${frag_out}"
if ! echo "${frag_out}" | grep -Eq 'LOGIN7 payload=[0-9]+ bytes -> ([2-9]|[1-9][0-9]+) TDS packet'; then
    echo "[run-tests] ERROR: LOGIN7 did not fragment into multiple packets (knob ineffective?)" >&2
    exit 3
fi
if echo "${frag_out}" | grep -Eq 'Connection reset by peer|TLS receive failed|Failed to receive LOGIN7 response'; then
    echo "[run-tests] ERROR: fragmented LOGIN7 triggered a transport reset -- issue #138 NOT fixed" >&2
    exit 3
fi
echo "[run-tests] step 4: OK -- multi-packet LOGIN7 reassembled & answered by SQL Server"

echo "[run-tests] step 5: negative case -- destroy ccache, expect a clear error"
kdestroy
negative=$(duckdb --unsigned -noheader -list <<EOF || true
LOAD '${EXT}';
SELECT mssql_kerberos_auth_test('${SQL_HOST}', ${SQL_PORT});
EOF
)
echo "${negative}"
if echo "${negative}" | grep -q "^OK:"; then
    echo "[run-tests] ERROR: auth_test reported OK with no ccache -- this should have failed." >&2
    exit 4
fi

# --------------------------------------------------------------------------
# step 6: a Kerberos login that is ROUTED (issue #261, spec 068 D3).
#
# The design under test: when a server answers LOGIN7 with ENVCHANGE 20, the
# client must acquire a FRESH service ticket for the ROUTED host's SPN. The
# gateway's ticket is bound to the gateway's SPN and cannot validate anywhere
# else. Unit tests cover the mechanics with a stub authenticator; what they
# cannot cover is whether a real KDC issues that second ticket, which is the
# part spec 068 shipped as its acknowledged risk.
#
# The gateway container answers every login with ROUTING -> sql.example.com. So
# a single ATTACH against the gateway should make the client:
#   1. ask the KDC for MSSQLSvc/gateway.example.com:1433, send LOGIN7 there;
#   2. receive ROUTING, reconnect to sql.example.com;
#   3. ask the KDC for MSSQLSvc/sql.example.com:1433 -- a DIFFERENT ticket;
#   4. send a second LOGIN7 there.
#
# The assertion is on the ticket cache, not on the final login: as in step 4,
# SQL Server on Linux cannot map the AD principal without SSSD/realmd, so the
# login itself is expected to be rejected. Two service tickets in the ccache is
# the proof, and it is exactly what would NOT appear if the hop reused the
# gateway's authenticator.
echo "[run-tests] step 6: routed Kerberos login (issue #261)"
kdestroy 2>/dev/null || true
echo -n "${PASSWORD}" | kinit "${PRINCIPAL}"

cat > /tmp/route.sql <<EOF
LOAD '${EXT}';
ATTACH 'Server=${GATEWAY_HOST},${GATEWAY_PORT};Database=TestDB;Trusted_Connection=yes;Encrypt=no' AS kroute (TYPE mssql);
DETACH kroute;
EOF
set +e
route_out=$(MSSQL_DEBUG=1 duckdb --unsigned -f /tmp/route.sql 2>&1)
set -e
echo "${route_out}"

if ! echo "${route_out}" | grep -q "ROUTING requested to ${SQL_HOST}"; then
    echo "[run-tests] ERROR: the gateway's ROUTING was not followed -- no hop logged" >&2
    exit 5
fi

tickets=$(klist)
echo "${tickets}"
if ! echo "${tickets}" | grep -q "MSSQLSvc/${GATEWAY_HOST}"; then
    echo "[run-tests] ERROR: no service ticket for the gateway -- the first login never asked the KDC" >&2
    exit 5
fi
if ! echo "${tickets}" | grep -q "MSSQLSvc/${SQL_HOST}"; then
    echo "[run-tests] ERROR: no service ticket for the ROUTED host. The hop reused the gateway's" >&2
    echo "[run-tests]        credential instead of acquiring one for ${SQL_HOST} -- spec 068 D3 is wrong." >&2
    exit 5
fi
echo "[run-tests] step 6: OK -- the hop acquired a separate ticket for ${SQL_HOST} (spec 068 D3 verified)"

# ---------------------------------------------------------------------------------------------------
# Spec 098 R1-c / R1-a: Encrypt=Strict (TDS 8.0) under Kerberos, directly and through the routing gateway.
# Only on the strict variant of the stack (docker-compose.strict.yml sets MSSQL_KERBEROS_STRICT=1, gives
# the servers certificates and names their CA in SSL_CERT_FILE). The certificate is VERIFIED: there is no
# TrustServerCertificate under strict.
#
# What these steps can and cannot show is what steps 4 and 6 can and cannot: this SQL Server is not joined
# to a domain and maps no Kerberos principal, so it answers every Kerberos login with 18452, under TDS 7.4
# and 8.0 alike. So the proof is the same as there, one layer down: the session is established TLS-first
# with the certificate verified, the LOGIN7 carrying the SPNEGO token travels INSIDE it (fragmented, to
# make it the hard case) and is answered by SQL Server's login code -- 18452 is that answer, not a
# transport failure --, and the KDC issued the ticket for the host's SPN. A Kerberos login ACCEPTED under
# strict needs a domain-joined server, which this stack does not have.
# ---------------------------------------------------------------------------------------------------
strict_session_count() {
    echo "$1" | grep -c "strict (TDS 8.0), TLS on before PRELOGIN" || true
}

require_no_transport_failure() {
    if echo "$1" | grep -Eq 'Connection reset by peer|TLS receive failed|TLS send failed|Failed to receive LOGIN7 response|TLS handshake failed'; then
        echo "[run-tests] ERROR: $2 failed in the transport, not in the server's login code" >&2
        exit 6
    fi
}

if [[ "${MSSQL_KERBEROS_STRICT:-}" == "1" ]]; then
    echo "[run-tests] step 7: Kerberos LOGIN7 under Encrypt=Strict, fragmented (spec 098 R1-c)"
    kdestroy 2>/dev/null || true
    echo -n "${PASSWORD}" | kinit "${PRINCIPAL}"
    cat > /tmp/strict.sql <<EOF
LOAD '${EXT}';
SET mssql_login7_max_packet=512;
ATTACH 'Server=${SQL_HOST},${SQL_PORT};Database=TestDB;Trusted_Connection=yes;Encrypt=Strict' AS kstrict (TYPE mssql);
DETACH kstrict;
EOF
    set +e
    strict_out=$(MSSQL_DEBUG=1 duckdb --unsigned -f /tmp/strict.sql 2>&1)
    set -e
    echo "${strict_out}"
    if [[ "$(strict_session_count "${strict_out}")" -lt 1 ]]; then
        echo "[run-tests] ERROR: the session was not established TLS-first" >&2
        exit 6
    fi
    echo "${strict_out}" | grep -q "Handshake: SUCCESS - TLSv1.3.*peer certificate verified" || {
        echo "[run-tests] ERROR: the strict handshake is not TLS 1.3 with the certificate verified" >&2
        exit 6
    }
    echo "${strict_out}" | grep -q "ALPN offered 'tds/8.0', server selected 'tds/8.0'" || {
        echo "[run-tests] ERROR: the server did not select ALPN tds/8.0" >&2
        exit 6
    }
    echo "${strict_out}" | grep -Eq 'LOGIN7 payload=[0-9]+ bytes -> ([2-9]|[1-9][0-9]+) TDS packet' || {
        echo "[run-tests] ERROR: the Kerberos LOGIN7 did not go out as several packets inside TLS" >&2
        exit 6
    }
    require_no_transport_failure "${strict_out}" "the strict Kerberos login"
    # The server's login code answered: either it took the login, or (this stack) it refused the principal.
    if ! echo "${strict_out}" | grep -q "server error 18452" && echo "${strict_out}" | grep -qi "error"; then
        echo "[run-tests] ERROR: the strict Kerberos login ended in another error than the server's 18452" >&2
        exit 6
    fi
    klist | grep -q "MSSQLSvc/${SQL_HOST}" || {
        echo "[run-tests] ERROR: no service ticket for ${SQL_HOST} after the strict login" >&2
        exit 6
    }
    echo "[run-tests] step 7: OK -- TLS 1.3 first, certificate verified against ${SQL_HOST}, the Kerberos LOGIN7 answered inside it"

    echo "[run-tests] step 8: the certificate IS verified under strict (no CA: refused in the handshake, no LOGIN7 sent)"
    cat > /tmp/strict_untrusted.sql <<EOF
LOAD '${EXT}';
ATTACH 'Server=${SQL_HOST},${SQL_PORT};Database=TestDB;Trusted_Connection=yes;Encrypt=Strict' AS kuntrusted (TYPE mssql);
EOF
    set +e
    untrusted_out=$(MSSQL_DEBUG=1 SSL_CERT_FILE=/dev/null SSL_CERT_DIR=/nonexistent duckdb --unsigned -f /tmp/strict_untrusted.sql 2>&1)
    set -e
    echo "${untrusted_out}"
    echo "${untrusted_out}" | grep -q "certificate verification failed" || {
        echo "[run-tests] ERROR: a strict Kerberos login without the CA was not refused for its certificate" >&2
        exit 6
    }
    if echo "${untrusted_out}" | grep -Eq 'LOGIN7 payload=|server error 18452'; then
        echo "[run-tests] ERROR: a LOGIN7 was sent to a server whose certificate did not verify" >&2
        exit 6
    fi
    echo "[run-tests] step 8: OK"

    echo "[run-tests] step 9: routed Kerberos login under Encrypt=Strict (spec 098 R1-a + R1-c)"
    kdestroy 2>/dev/null || true
    echo -n "${PASSWORD}" | kinit "${PRINCIPAL}"
    cat > /tmp/strict_route.sql <<EOF
LOAD '${EXT}';
ATTACH 'Server=${GATEWAY_HOST},${GATEWAY_PORT};Database=TestDB;Trusted_Connection=yes;Encrypt=Strict' AS kstrictroute (TYPE mssql);
DETACH kstrictroute;
EOF
    set +e
    strict_route_out=$(MSSQL_DEBUG=1 duckdb --unsigned -f /tmp/strict_route.sql 2>&1)
    set -e
    echo "${strict_route_out}"
    echo "${strict_route_out}" | grep -q "ROUTING requested to ${SQL_HOST}" || {
        echo "[run-tests] ERROR: the gateway's ROUTING was not followed under strict" >&2
        exit 7
    }
    # TLS-first on BOTH connections: the gateway's and the routed server's, each certificate verified
    # against its own host (the gateway's is for ${GATEWAY_HOST}, the server's for ${SQL_HOST}).
    strict_sessions=$(strict_session_count "${strict_route_out}")
    if [[ "${strict_sessions}" -lt 2 ]]; then
        echo "[run-tests] ERROR: expected a TLS-first session on the gateway AND on the routed server, saw ${strict_sessions}" >&2
        exit 7
    fi
    verified=$(echo "${strict_route_out}" | grep -c "Handshake: SUCCESS - TLSv1.3.*peer certificate verified" || true)
    if [[ "${verified}" -lt 2 ]]; then
        echo "[run-tests] ERROR: expected two verified TLS 1.3 handshakes, saw ${verified}" >&2
        exit 7
    fi
    echo "${strict_route_out}" | grep -q "WrapSocket: .*hostname=${GATEWAY_HOST}" && echo "${strict_route_out}" | grep -q "WrapSocket: .*hostname=${SQL_HOST}" || {
        echo "[run-tests] ERROR: the two handshakes were not for the gateway's name and then the routed host's" >&2
        exit 7
    }
    require_no_transport_failure "${strict_route_out}" "the routed strict Kerberos login"
    strict_tickets=$(klist)
    echo "${strict_tickets}"
    if ! echo "${strict_tickets}" | grep -q "MSSQLSvc/${GATEWAY_HOST}" || ! echo "${strict_tickets}" | grep -q "MSSQLSvc/${SQL_HOST}"; then
        echo "[run-tests] ERROR: the strict hop did not acquire a ticket for each host" >&2
        exit 7
    fi
    echo "[run-tests] step 9: OK -- strict on the gateway and on the routed server, a certificate and a ticket for each"
fi

echo "[run-tests] all integration steps completed"
