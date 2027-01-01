#!/usr/bin/env python3
"""Validate that a core ELF fits the loader's PIE/relocation constraints."""
import struct
import sys

MAX_IMAGE = 2 * 1024 * 1024
R_XTENSA_RELATIVE = 5


def fail(msg):
    print(f"error: {sys.argv[1]}: {msg}", file=sys.stderr)
    sys.exit(1)


def main():
    if len(sys.argv) != 2:
        fail("usage: check_core_elf.py <core.bin>")
    data = open(sys.argv[1], "rb").read()
    if len(data) < 52 or data[:4] != b"\x7fELF":
        fail("not an ELF file")
    if data[4] != 1 or data[5] != 1:
        fail("not a 32-bit little-endian ELF")
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    if e_type != 3 or e_machine != 94:
        fail(f"expected ET_DYN/Xtensa, got type={e_type} machine={e_machine}")
    phoff = struct.unpack_from("<I", data, 28)[0]
    phentsize, phnum = struct.unpack_from("<HH", data, 42)
    loads = []
    load_details = []
    dyn = None
    for i in range(phnum):
        off = phoff + i * phentsize
        p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = \
            struct.unpack_from("<8I", data, off)
        if p_type == 1:
            loads.append((p_vaddr, p_memsz, p_flags))
            load_details.append((p_offset, p_vaddr, p_filesz, p_flags))
            if p_vaddr + p_memsz > MAX_IMAGE:
                fail(f"load segment exceeds {MAX_IMAGE} byte image limit "
                     f"({p_vaddr:#x}+{p_memsz:#x})")
        elif p_type == 2:
            dyn = (p_offset, p_filesz)
    if not loads:
        fail("no PT_LOAD segments")
    if dyn is None:
        fail("missing PT_DYNAMIC segment")

    def vaddr_to_off(addr):
        for p_off, p_vaddr, p_filesz, _p_flags in load_details:
            if p_vaddr <= addr < p_vaddr + p_filesz:
                return p_off + (addr - p_vaddr)
        fail(f"virtual address {addr:#x} not in a load segment")
    d_off, d_sz = dyn
    tags = {}
    for j in range(d_off, d_off + d_sz, 8):
        tag, val = struct.unpack_from("<iI", data, j)
        if tag == 0:
            break
        if tag in (7, 8, 17, 18):
            tags[tag] = val
    if 17 in tags and 18 in tags:
        rel_off, rel_sz, rela = tags[17], tags[18], False
    elif 7 in tags and 8 in tags:
        rel_off, rel_sz, rela = tags[7], tags[8], True
    else:
        return
    entsize = 12 if rela else 8
    rel_file = vaddr_to_off(rel_off)
    for j in range(rel_file, rel_file + rel_sz, entsize):
        r_info = struct.unpack_from("<I", data, j + 4)[0]
        r_type = r_info & 0xFF
        if r_type != R_XTENSA_RELATIVE:
            fail(f"unsupported relocation type {r_type}")
    print(f"    ELF ok: {len(loads)} segments, reloc types ok, "
          f"max vaddr 0x{max(v + m for v, m, _ in loads):x}")


if __name__ == "__main__":
    main()
