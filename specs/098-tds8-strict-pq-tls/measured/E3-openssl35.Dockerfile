# Throwaway: SQL Server 2025 on Linux with the distro's OpenSSL 3.0 replaced by 3.5 (ML-KEM), to see
# whether sqlservr then agrees on X25519MLKEM768. Not a supported configuration.
FROM --platform=linux/amd64 ubuntu:24.04 AS build
RUN apt-get update -qq && apt-get install -y -qq build-essential perl curl ca-certificates >/dev/null
# The tarball is checked against the SHA-256 it had when this was measured (review of #726: it was piped
# into tar unchecked).
RUN curl -fsSL -o openssl-3.5.4.tar.gz https://github.com/openssl/openssl/releases/download/openssl-3.5.4/openssl-3.5.4.tar.gz \
    && echo "967311f84955316969bdb1d8d4b983718ef42338639c621ec4c34fddef355e99  openssl-3.5.4.tar.gz" | sha256sum -c - \
    && tar xzf openssl-3.5.4.tar.gz
RUN cd openssl-3.5.4 && ./Configure linux-x86_64 shared no-tests --prefix=/usr --libdir=lib/x86_64-linux-gnu --openssldir=/usr/lib/ssl >/dev/null && make -j8 build_libs >/dev/null 2>&1
FROM --platform=linux/amd64 mcr.microsoft.com/mssql/server:2025-latest
USER root
COPY --from=build /openssl-3.5.4/libssl.so.3 /openssl-3.5.4/libcrypto.so.3 /usr/lib/x86_64-linux-gnu/
USER mssql
