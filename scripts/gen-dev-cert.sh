#!/usr/bin/env bash
# Generate a self-signed TLS certificate for LOCAL DEVELOPMENT ONLY.
#
#   scripts/gen-dev-cert.sh [output-dir] [--force]
#
# Writes cert.pem and key.pem (ECDSA P-256, valid 30 days, SAN localhost/127.0.0.1/::1).
# Both files are git-ignored. Browsers will warn because the certificate is self-signed.
set -euo pipefail

out_dir="."
force=0
for arg in "$@"; do
    case "$arg" in
        --force) force=1 ;;
        -h|--help) sed -n '2,8p' "$0"; exit 0 ;;
        *) out_dir="$arg" ;;
    esac
done

cert="$out_dir/cert.pem"
key="$out_dir/key.pem"

if [[ $force -eq 0 && ( -e "$cert" || -e "$key" ) ]]; then
    echo "error: $cert or $key already exists (use --force to overwrite)" >&2
    exit 1
fi

mkdir -p "$out_dir"
umask 077  # the private key must not be world-readable

openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
    -days 30 -subj "/CN=localhost" \
    -addext "subjectAltName=DNS:localhost,IP:127.0.0.1,IP:::1" \
    -keyout "$key" -out "$cert" 2>/dev/null

chmod 600 "$key"
chmod 644 "$cert"
echo "wrote $cert and $key (expires in 30 days)"
