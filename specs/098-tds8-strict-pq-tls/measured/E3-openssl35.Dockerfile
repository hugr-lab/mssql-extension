# Throwaway: SQL Server 2025 on Linux with the distro's OpenSSL 3.0 replaced by 3.5 (ML-KEM), to see
# whether sqlservr then agrees on X25519MLKEM768. Not a supported configuration.
FROM --platform=linux/amd64 ubuntu:24.04 AS build
RUN apt-get update -qq && apt-get install -y -qq build-essential perl curl ca-certificates >/dev/null
RUN curl -fsSL https://github.com/openssl/openssl/releases/download/openssl-3.5.4/openssl-3.5.4.tar.gz | tar xz
RUN cd openssl-3.5.4 && ./Configure linux-x86_64 shared no-tests --prefix=/usr --libdir=lib/x86_64-linux-gnu --openssldir=/usr/lib/ssl >/dev/null && make -j8 build_libs >/dev/null 2>&1
FROM --platform=linux/amd64 mcr.microsoft.com/mssql/server:2025-latest
USER root
COPY --from=build /openssl-3.5.4/libssl.so.3 /openssl-3.5.4/libcrypto.so.3 /usr/lib/x86_64-linux-gnu/
USER mssql
