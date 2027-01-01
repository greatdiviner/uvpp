#!/bin/sh
# 给 compose 里的 uvppd 节点生成自签证书（仅本地/联调；生产用真实证书）。
#   sh deploy/compose/gen-certs.sh            # 生成到 deploy/compose/certs/
set -eu

here=$(cd "$(dirname "$0")" && pwd)
out="$here/certs"
mkdir -p "$out"

if [ -f "$out/cert.pem" ] && [ -f "$out/key.pem" ]; then
  echo "certs already exist in $out (delete them to regenerate)"
  exit 0
fi

openssl req -x509 -newkey rsa:2048 -nodes -days 7 \
  -keyout "$out/key.pem" -out "$out/cert.pem" \
  -subj "/CN=localhost" \
  -addext "subjectAltName=DNS:localhost,IP:127.0.0.1"

chmod 600 "$out/key.pem"
echo "wrote $out/cert.pem and $out/key.pem"
