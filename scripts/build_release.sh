#!/usr/bin/env bash
#
# Build both supported board profiles from clean, public sdkconfig defaults
# and stage the flashable images + ESP Web Tools manifests in docs/firmware/.
#
# Requirements:
#   - ESP-IDF v5.4.4 (or compatible) exported into this shell:
#       . "$IDF_PATH/export.sh"
#   - esptool available in that Python environment (included with ESP-IDF)
#
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_ROOT="$ROOT/docs/firmware"
VERSION="${VERSION:-$(tr -d '[:space:]' < "$ROOT/version.txt")}"

if ! command -v idf.py >/dev/null 2>&1; then
    echo "error: idf.py not found. Export ESP-IDF first: . \"\$IDF_PATH/export.sh\"" >&2
    exit 1
fi

if command -v python >/dev/null 2>&1 && python -c 'import esptool' >/dev/null 2>&1; then
    PYTHON=python
    ESPTOOL=(python -m esptool)
elif command -v python3 >/dev/null 2>&1 && python3 -c 'import esptool' >/dev/null 2>&1; then
    PYTHON=python3
    ESPTOOL=(python3 -m esptool)
elif command -v esptool.py >/dev/null 2>&1; then
    PYTHON=python3
    ESPTOOL=(esptool.py)
else
    echo "error: esptool not found. Install with: pip install esptool" >&2
    exit 1
fi

build_profile() {
    local profile="$1"
    local label="$2"
    local build_dir="$ROOT/build_release/$profile"
    local sdkconfig="$build_dir/sdkconfig"
    local out_dir="$OUT_ROOT/$profile"

    echo
    echo "==> Building $profile: $label (v$VERSION)"
    rm -rf "$build_dir" "$out_dir"
    mkdir -p "$build_dir" "$out_dir"

    (
        cd "$ROOT"
        idf.py \
            -B "$build_dir" \
            -D "SDKCONFIG=$sdkconfig" \
            -D "SDKCONFIG_DEFAULTS=$ROOT/sdkconfig.defaults;$ROOT/sdkconfig.$profile" \
            build
    )

    cp "$build_dir/bootloader/bootloader.bin" "$out_dir/bootloader.bin"
    cp "$build_dir/partition_table/partition-table.bin" "$out_dir/partition-table.bin"
    cp "$build_dir/retrohandheld.bin" "$out_dir/retrohandheld.bin"

    "${ESPTOOL[@]}" --chip esp32s3 merge_bin \
        -o "$out_dir/merged.bin" \
        --flash_mode dio --flash_freq 80m --flash_size 16MB \
        0x0 "$out_dir/bootloader.bin" \
        0x8000 "$out_dir/partition-table.bin" \
        0x10000 "$out_dir/retrohandheld.bin" \
        >/dev/null

    VERSION="$VERSION" LABEL="$label" "$PYTHON" - "$out_dir" <<'PY'
import hashlib
import json
import os
import sys

out_dir = sys.argv[1]
manifest = {
    "name": os.environ["LABEL"],
    "version": os.environ["VERSION"],
    "builds": [
        {
            "chipFamily": "ESP32-S3",
            "parts": [
                {"path": "bootloader.bin", "offset": 0},
                {"path": "partition-table.bin", "offset": 32768},
                {"path": "retrohandheld.bin", "offset": 65536},
            ],
        }
    ],
}
with open(os.path.join(out_dir, "manifest.json"), "w") as f:
    json.dump(manifest, f, indent=2)
    f.write("\n")

files = ["bootloader.bin", "partition-table.bin", "retrohandheld.bin", "merged.bin"]
lines = []
for name in files:
    h = hashlib.sha256()
    with open(os.path.join(out_dir, name), "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    lines.append(f"{h.hexdigest()}  {name}")
with open(os.path.join(out_dir, "SHA256SUMS"), "w") as f:
    f.write("\n".join(lines) + "\n")
PY

    local app_size
    app_size=$(stat -c '%s' "$out_dir/retrohandheld.bin")
    echo "    app: $app_size bytes"
    echo "    staged: $out_dir"
}

# Rebuild loadable cores and the static core catalog alongside firmware.
"$ROOT/scripts/build_cores.sh"

mkdir -p "$OUT_ROOT"
build_profile "st7735" 'ESP32-S3 Retro Handheld (1.8" ST7735 160x128)'
build_profile "st7796s" 'ESP32-S3 Retro Handheld (4.0" ST7796S 480x320 Touch)'

echo
echo "Release firmware staged in $OUT_ROOT (v$VERSION)"
