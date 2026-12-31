#!/usr/bin/env bash
#
# Flash prebuilt ESP32-S3 Retro Handheld firmware over USB serial with esptool.
#
# Usage:
#   ./scripts/flash.sh [st7735|st7796s] [port] [--merged]
#
# Examples:
#   ./scripts/flash.sh st7796s /dev/ttyACM0
#   ./scripts/flash.sh st7735
#   ./scripts/flash.sh st7796s /dev/ttyUSB0 --merged
#
# Requirements:
#   pip install esptool        (or use the Python from an exported ESP-IDF)
#
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FW_ROOT="$ROOT/docs/firmware"
PROFILE="st7735"
PORT="${ESP_PORT:-}"
MERGED=0

usage() {
    sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        st7735|st7796s)
            PROFILE="$1"
            shift
            ;;
        -p|--profile)
            PROFILE="${2:-}"
            shift 2
            ;;
        -P|--port)
            PORT="${2:-}"
            shift 2
            ;;
        --merged)
            MERGED=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        -*)
            echo "error: unknown option: $1" >&2
            usage >&2
            exit 1
            ;;
        *)
            if [[ -z "$PORT" ]]; then
                PORT="$1"
            else
                echo "error: unexpected argument: $1" >&2
                exit 1
            fi
            shift
            ;;
    esac
done

if [[ "$PROFILE" != "st7735" && "$PROFILE" != "st7796s" ]]; then
    echo "error: profile must be 'st7735' or 'st7796s' (got '$PROFILE')" >&2
    exit 1
fi

FW_DIR="$FW_ROOT/$PROFILE"
if [[ ! -f "$FW_DIR/retrohandheld.bin" ]]; then
    echo "error: missing prebuilt firmware in $FW_DIR" >&2
    echo "Run scripts/build_release.sh first (needs ESP-IDF)." >&2
    exit 1
fi

if [[ -z "$PORT" ]]; then
    shopt -s nullglob
    ports=(/dev/ttyUSB* /dev/ttyACM*)
    shopt -u nullglob
    if [[ ${#ports[@]} -eq 1 ]]; then
        PORT="${ports[0]}"
    elif [[ ${#ports[@]} -eq 0 ]]; then
        echo "error: no serial port found. Connect the board and pass the port explicitly." >&2
        exit 1
    else
        echo "Multiple serial ports found:" >&2
        printf '  %s\n' "${ports[@]}" >&2
        echo "Pick one with: $0 $PROFILE /dev/ttyACM0" >&2
        exit 1
    fi
fi

if command -v esptool.py >/dev/null 2>&1; then
    ESPTOOL=(esptool.py)
elif command -v esptool >/dev/null 2>&1; then
    ESPTOOL=(esptool)
elif command -v python3 >/dev/null 2>&1 && python3 -c 'import esptool' >/dev/null 2>&1; then
    ESPTOOL=(python3 -m esptool)
elif command -v python >/dev/null 2>&1 && python -c 'import esptool' >/dev/null 2>&1; then
    ESPTOOL=(python -m esptool)
else
    echo "error: esptool not found. Install with: pip install esptool" >&2
    exit 1
fi

common=(
    --chip esp32s3
    --port "$PORT"
    --baud 460800
    --before default_reset
    --after hard_reset
)

if [[ "$MERGED" -eq 1 ]]; then
    echo "Flashing $PROFILE merged image to $PORT ..."
    "${ESPTOOL[@]}" "${common[@]}" write_flash \
        --flash_mode dio --flash_freq 80m --flash_size 16MB \
        0x0 "$FW_DIR/merged.bin"
else
    echo "Flashing $PROFILE (bootloader + partition table + app) to $PORT ..."
    "${ESPTOOL[@]}" "${common[@]}" write_flash \
        --flash_mode dio --flash_freq 80m --flash_size 16MB \
        0x0 "$FW_DIR/bootloader.bin" \
        0x8000 "$FW_DIR/partition-table.bin" \
        0x10000 "$FW_DIR/retrohandheld.bin"
fi

echo "Done. If the board does not reset automatically, press RESET once."
