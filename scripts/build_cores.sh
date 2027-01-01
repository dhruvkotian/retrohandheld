#!/usr/bin/env bash
#
# Build loadable Retro Station OS cores from core_sdk/cores/* into
# docs/cores/<id>.core.zip and regenerate docs/cores/registry.json.
#
# Requirements:
#   - ESP-IDF v5.4.4 (or compatible) exported into this shell so that
#     xtensa-esp32s3-elf-gcc is on PATH.
#
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="$ROOT/docs/cores"
BUILD_DIR="$ROOT/build-cores"
SDK="$ROOT/core_sdk"

if ! command -v xtensa-esp32s3-elf-gcc >/dev/null 2>&1; then
    echo "error: xtensa-esp32s3-elf-gcc not found. Export ESP-IDF first." >&2
    exit 1
fi

mkdir -p "$OUT_DIR" "$BUILD_DIR"

CFLAGS=(
    -Os -ffreestanding -fno-builtin -fno-stack-protector
    -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-exceptions
    -fPIE -mlongcalls -mtext-section-literals
    -ffunction-sections -fdata-sections
    -I"$SDK/include"
)
CXXFLAGS=(
    -Os -ffreestanding -fno-builtin -fno-stack-protector
    -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-exceptions -fno-rtti
    -fPIE -mlongcalls -mtext-section-literals
    -ffunction-sections -fdata-sections
    -include assert.h
    -I"$SDK/include"
)
LDFLAGS=(
    -nostdlib -pie -Wl,-z,notext -Wl,--gc-sections
    -Wl,-T,"$SDK/core.ld"
)

shopt -s nullglob
core_dirs=("$ROOT"/core_sdk/cores/*)
if [ ${#core_dirs[@]} -eq 0 ]; then
    echo "error: no cores found under core_sdk/cores" >&2
    exit 1
fi

built_ids=()
for dir in "${core_dirs[@]}"; do
    [ -f "$dir/manifest.json" ] || continue
    id="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["id"])' \
        "$dir/manifest.json")"
    out="$BUILD_DIR/$id"
    rm -rf "$out"
    mkdir -p "$out/obj"

    heap=524288
    if [ -f "$dir/heap.txt" ]; then
        heap="$(tr -d '[:space:]' < "$dir/heap.txt")"
    fi
    xtensa-esp32s3-elf-gcc "${CFLAGS[@]}" -DCORE_HEAP_SIZE="${heap}u" \
        -c "$SDK/core_stubs.c" -o "$out/core_stubs.o"

    if [ -f "$dir/sources.txt" ]; then
        mapfile -t sources < <(grep -v '^[[:space:]]*$' "$dir/sources.txt")
    else
        sources=("core_main.c")
    fi
    extra_cflags=()
    if [ -f "$dir/cflags.txt" ]; then
        mapfile -t extra_cflags < <(grep -v '^[[:space:]]*$' "$dir/cflags.txt")
    fi

    echo "==> Building core $id (${#sources[@]} source file(s), heap $heap)"
    objects=()
    for src in "${sources[@]}"; do
        full="$dir/$src"
        if [ ! -f "$full" ]; then
            echo "error: missing source $full" >&2
            exit 1
        fi
        obj="$out/obj/$(echo "$src" | tr '/.' '__').o"
        case "$src" in
            *.cpp|*.cc)
                xtensa-esp32s3-elf-g++ "${CXXFLAGS[@]}" "${extra_cflags[@]}" \
                    -I"$dir" -I"$dir/emucore" -I"$dir/common" -I"$dir/gui" \
                    -c "$full" -o "$obj"
                ;;
            *)
                xtensa-esp32s3-elf-gcc "${CFLAGS[@]}" "${extra_cflags[@]}" \
                    -I"$dir" -I"$dir/emucore" -I"$dir/common" -I"$dir/gui" \
                    -c "$full" -o "$obj"
                ;;
        esac
        objects+=("$obj")
    done
    has_cpp=0
    for src in "${sources[@]}"; do
        case "$src" in
            *.cpp|*.cc) has_cpp=1 ;;
        esac
    done
    extra_objs=()
    if [ "$has_cpp" -eq 1 ]; then
        xtensa-esp32s3-elf-g++ "${CXXFLAGS[@]}" "${extra_cflags[@]}" \
            -c "$SDK/core_cpp_stubs.cpp" -o "$out/core_cpp_stubs.o"
        extra_objs+=("$out/core_cpp_stubs.o")
    fi
    xtensa-esp32s3-elf-gcc "${LDFLAGS[@]}" \
        "${objects[@]}" "$out/core_stubs.o" "${extra_objs[@]}" -lgcc -o "$out/core.bin"
    undef="$(xtensa-esp32s3-elf-nm -u "$out/core.bin" || true)"
    if [ -n "$undef" ]; then
        echo "error: core $id has unresolved symbols:" >&2
        echo "$undef" >&2
        exit 1
    fi
    python3 "$ROOT/scripts/check_core_elf.py" "$out/core.bin"
    size="$(stat -c '%s' "$out/core.bin")"
    echo "    core.bin: $size bytes"
    built_ids+=("$id")
done

CORE_DIRS_STR="$(IFS=:; echo "${core_dirs[*]}")" \
ROOT="$ROOT" BUILD_DIR="$BUILD_DIR" OUT_DIR="$OUT_DIR" python3 - <<'PY'
import hashlib
import json
import os
import zipfile

root = os.environ["ROOT"]
out_dir = os.environ["OUT_DIR"]
build_dir = os.environ["BUILD_DIR"]
dirs = [d for d in os.environ["CORE_DIRS_STR"].split(":") if d]

cores = []
for cdir in dirs:
    mpath = os.path.join(cdir, "manifest.json")
    if not os.path.exists(mpath):
        continue
    with open(mpath, "r", encoding="utf-8") as f:
        manifest = json.load(f)
    cid = manifest["id"]
    core_bin = os.path.join(build_dir, cid, "core.bin")
    with open(core_bin, "rb") as f:
        core_bytes = f.read()
    zip_path = os.path.join(out_dir, cid + ".core.zip")
    tmp_path = zip_path + ".tmp"
    with zipfile.ZipFile(tmp_path, "w", zipfile.ZIP_DEFLATED) as zf:
        def add_bytes(name, data):
            info = zipfile.ZipInfo(name, date_time=(2026, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            zf.writestr(info, data)
        with open(mpath, "rb") as f:
            add_bytes("manifest.json", f.read())
        add_bytes("core.bin", core_bytes)
        lic = os.path.join(cdir, "LICENSE")
        if not os.path.exists(lic):
            lic = os.path.join(cdir, "COPYING")
        if os.path.exists(lic):
            with open(lic, "rb") as f:
                add_bytes("LICENSE", f.read())
        icon = os.path.join(cdir, "icon.png")
        if os.path.exists(icon):
            with open(icon, "rb") as f:
                add_bytes("icon.png", f.read())
    os.replace(tmp_path, zip_path)

    h = hashlib.sha256()
    with open(zip_path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 16), b""):
            h.update(chunk)
    entry = dict(manifest)
    entry.pop("schema", None)
    entry["url"] = cid + ".core.zip"
    entry["sha256"] = h.hexdigest()
    entry["size"] = os.path.getsize(zip_path)
    cores.append(entry)
    print(f"    packaged {cid}: {entry['size']} bytes sha256={entry['sha256'][:16]}...")

cores.sort(key=lambda e: e["id"])
registry = {"schema": 1, "cores": cores}
with open(os.path.join(out_dir, "registry.json"), "w", encoding="utf-8") as f:
    json.dump(registry, f, indent=2)
    f.write("\n")
print(f"wrote {os.path.join(out_dir, 'registry.json')} ({len(cores)} core(s))")
PY

echo
echo "Core packages staged in $OUT_DIR"
