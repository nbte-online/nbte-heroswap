#!/usr/bin/env bash
# Build HeroSwap (helper + HMI plugin) and stage the plugin folder. Note: macOS file systems are case-insensitive,
# so the helper is heroswap-qnx, never "heroswap" next to the "HeroSwap" library.
set -euo pipefail
cd "$(dirname "$0")"
source vendor/nbte/c/qnx-build.sh
mkdir -p build
qnx_exe build/heroswap-qnx src/heroswap.c
qnx_plugin build/HeroSwap libHeroSwap.so src/heroswap_app.cpp
OUT=${1:-../../packages/HeroSwap}
mkdir -p "$OUT"
cp build/HeroSwap build/heroswap-qnx res/HeroSwap.xml res/HeroSwap.manifest res/nbtapp.ini "$OUT/"
sed -n 's/^#define HS_VERSION *"\(.*\)"/\1/p' src/heroswap.c > "$OUT/version.txt"
chmod 755 "$OUT/HeroSwap" "$OUT/heroswap-qnx"
echo "staged in $OUT"
