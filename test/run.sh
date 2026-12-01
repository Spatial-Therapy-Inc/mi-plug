#!/usr/bin/env bash
# Host tests for home-switch's logic (no device, no ESP-IDF needed).
set -euo pipefail
cd "$(dirname "$0")"
OUT=$(mktemp -d)
cc -std=c11 -Wall -Wextra -Werror -O1 -o "$OUT/test_plug" test_plug.c ../main/mp_crypto.c ../main/miio_proto.c \
  ../main/mjson.c ../main/plug_logic.c
"$OUT/test_plug"
rm -rf "$OUT"

if command -v python3 >/dev/null && python3 -c 'import requests; from Crypto.Cipher import ARC4; from PIL import Image' >/dev/null 2>&1; then
  python3 test_mijia.py
  python3 test_mijia_service.py
else
  echo "Xiaomi pairing checks skipped: install tools/requirements-mijia.txt"
fi
