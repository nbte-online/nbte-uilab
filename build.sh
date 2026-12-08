#!/usr/bin/env bash
# Build UiLab: the HMI plugin (libUiLab.so -> UiLab), check its imports against the firmware, stage the plugin folder.
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p build
source vendor/nbte/c/qnx-build.sh
qnx_plugin build/UiLab libUiLab.so src/uilab_app.cpp
PYTHONPATH=vendor python3 -m nbte.check_symbols --no-probe "$PWD/build/UiLab" | tail -n 2
OUT=${1:-../../packages/UiLab}
mkdir -p "$OUT"
cp build/UiLab res/UiLab.xml res/UiLab.manifest res/nbtapp.ini "$OUT/"
sed -n 's/^#define UILAB_VERSION "\(.*\)"/\1/p' src/uilab_app.cpp | tail -n 1 > "$OUT/version.txt"
chmod 755 "$OUT/UiLab"
echo "staged in $OUT"
