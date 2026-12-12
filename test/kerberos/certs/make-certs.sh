#!/bin/sh
# Writes into /certs: ca.pem, and for sql.example.com and gateway.example.com a <name>.pem / <name>.key.
# Idempotent: a volume that already holds them is left alone, so the servers keep the certificates the
# client's CA file matches across a `compose up` of an existing stack.
set -eu
OUT=/certs
if [ -f "$OUT/ca.pem" ] && [ -f "$OUT/sql.pem" ] && [ -f "$OUT/gateway.pem" ]; then
    echo "[certs] already made"
    exit 0
fi
cd "$OUT"
openssl req -x509 -nodes -newkey rsa:2048 -subj "/CN=mssql-extension kerberos stack CA" \
    -keyout ca.key -out ca.pem -days 7 \
    -addext "basicConstraints=critical,CA:TRUE" -addext "keyUsage=critical,keyCertSign,cRLSign" 2> /dev/null
for name in sql gateway; do
    host="$name.example.com"
    openssl req -nodes -newkey rsa:2048 -subj "/CN=$host" -keyout "$name.key" -out "$name.csr" 2> /dev/null
    printf 'subjectAltName=DNS:%s\nbasicConstraints=CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\n' "$host" > "$name.ext"
    openssl x509 -req -in "$name.csr" -CA ca.pem -CAkey ca.key -CAcreateserial -out "$name.pem" -days 7 \
        -extfile "$name.ext" 2> /dev/null
    rm -f "$name.csr" "$name.ext"
done
rm -f ca.key ca.srl
# A throwaway test volume read by containers running as other users (SQL Server is uid 10001, and copies
# its key to a file of its own with mode 400): the keys are world-readable here on purpose.
chmod 644 ./*.pem ./*.key
echo "[certs] made: $(ls "$OUT" | tr '\n' ' ')"
