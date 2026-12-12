# Spec 098 R1-c: the certificates of the strict variant of the stack (docker-compose.strict.yml).
# One CA, and a certificate signed by it for each server a strict client connects to: the SQL Server
# and the routing gateway. Runs once and exits; the others mount the volume it wrote.
FROM alpine:3.21
RUN apk add --no-cache openssl
COPY make-certs.sh /make-certs.sh
RUN chmod +x /make-certs.sh
CMD ["/make-certs.sh"]
