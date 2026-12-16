#!/usr/bin/env bash
#
# Generates the TEST-ONLY MQTT/TLS material (CA, server and client key pairs)
# into cert/. The files are gitignored: nothing generated here is ever
# committed, and the keys protect nothing. Other scripts (and the cmd_demo
# ESP example) call this script when cert/ is empty.
#
# Usage: scripts/generate_mqtt_test_certs.sh [--force]
#   Without --force an existing complete set is kept (exit 0, no output
#   change), so callers can invoke it unconditionally.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"
CERT_DIR="$PROJECT_DIR/cert"

FORCE=0
case "${1:-}" in
  "") ;;
  --force) FORCE=1 ;;
  *) echo "usage: $0 [--force]" >&2; exit 2 ;;
esac

if ! command -v openssl >/dev/null 2>&1; then
  echo "generate_mqtt_test_certs.sh: openssl is required" >&2
  exit 1
fi

mkdir -p "$CERT_DIR"
cd "$CERT_DIR"

if [ "$FORCE" -eq 0 ] && [ -f ca.crt ] && [ -f ca.key ] && [ -f server.crt ] && \
   [ -f server.key ] && [ -f client.crt ] && [ -f client.key ]; then
  echo "MQTT test certificates already present in $CERT_DIR (use --force to regenerate)"
  exit 0
fi

openssl genrsa -out ca.key 4096
openssl req -x509 -new -nodes -key ca.key -sha256 -days 3650 \
  -subj "/C=PL/ST=Mazowieckie/L=Warsaw/O=HQ Platform/OU=QA/CN=hq-mqtt-test-ca" \
  -out ca.crt

openssl genrsa -out server.key 2048
openssl req -new -key server.key \
  -subj "/C=PL/ST=Mazowieckie/L=Warsaw/O=HQ Platform/OU=QA/CN=localhost" \
  -out server.csr
cat > server.ext <<'EOF'
subjectAltName=DNS:localhost,IP:127.0.0.1
extendedKeyUsage=serverAuth
keyUsage=digitalSignature,keyEncipherment
EOF
openssl x509 -req -in server.csr -CA ca.crt -CAkey ca.key -CAcreateserial \
  -out server.crt -days 825 -sha256 -extfile server.ext

openssl genrsa -out client.key 2048
openssl req -new -key client.key \
  -subj "/C=PL/ST=Mazowieckie/L=Warsaw/O=HQ Platform/OU=QA/CN=hq-mqtt-client" \
  -out client.csr
cat > client.ext <<'EOF'
extendedKeyUsage=clientAuth
keyUsage=digitalSignature,keyEncipherment
EOF
openssl x509 -req -in client.csr -CA ca.crt -CAkey ca.key -CAcreateserial \
  -out client.crt -days 825 -sha256 -extfile client.ext

chmod 600 *.key
rm -f server.csr client.csr server.ext client.ext ca.srl

echo "Generated MQTT test certificates in $CERT_DIR"
