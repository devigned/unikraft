#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Print private paired-link evidence. Usage: ptboot-link.py ELF ELF.dbg"""
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import sys


def require(ok, message):
    if not ok:
        raise SystemExit(message)


def elf(path):
    data = path.read_bytes()
    require(data[:7] == b"\x7fELF\x02\x01\x01", "not ELF64 LE")
    typ, mach, _, entry, phoff = struct.unpack_from("<HHIQQ", data, 16)
    entsz, num = struct.unpack_from("<HH", data, 54)
    require((typ, mach, entsz) == (2, 62, 56), "not native x86-64 ET_EXEC")
    segs = []
    for n in range(num):
        kind, flags, off, va, _, filesz, memsz, _ = struct.unpack_from(
            "<II6Q", data, phoff + entsz * n)
        require(kind not in (2, 3), "dynamic image")
        if kind == 1 and memsz:
            require(filesz <= memsz and off + filesz <= len(data), "bad LOAD")
            segs.append((va, memsz, flags, data[off:off + filesz]))
    shoff, = struct.unpack_from("<Q", data, 40)
    shsize, shnum = struct.unpack_from("<HH", data, 58)
    locator = (max(v + n for v, n, _, _ in segs) + 4095) & ~4095
    require(shsize == 64 and shnum, "missing section table")
    for i in range(shnum):
        flags, va, _, size = struct.unpack_from("<4Q", data, shoff + shsize*i + 8)
        if flags & 2 and size:
            require(va >= locator + 4096 or va + size <= locator,
                    "allocated section overlaps locator page")
    return data, entry, segs


def symbols(path):
    nm = os.environ.get("NM") or "nm"
    out = subprocess.check_output([nm, "-S", "--defined-only", path], text=True)
    syms = {}
    for line in out.splitlines():
        fields = line.split()
        if len(fields) in (3, 4):
            addr = int(fields[0], 16)
            size = int(fields[1], 16) if len(fields) == 4 else 0
            syms[fields[-1]] = addr, size
    return syms


def main(image, debug):
    raw, entry, segs = elf(image)
    _, debug_entry, dsegs = elf(debug)
    s = symbols(debug)
    require(entry == debug_entry, "entry mismatch")
    require([(v, n, f, len(b)) for v, n, f, b in segs] ==
            [(v, n, f, len(b)) for v, n, f, b in dsegs], "LOAD layout differs")
    base = min(va for va, _, _, _ in segs)
    end = max(va + size for va, size, _, _ in segs)
    locator = s["hl_ptboot_locator"][0]
    require(locator == (end + 4095) & ~4095, "locator != rounded PT_LOAD mem end")
    rx = [(v, b) for v, _, f, b in segs if f == 5]
    require(rx == [(v, b) for v, _, f, b in dsegs if f == 5], "RX differs")
    readelf = os.environ.get("READELF") or "readelf"
    relocs = subprocess.check_output([readelf, "-rW", image], text=True)
    require("There are no relocations" in relocs, "unexpected relocations")
    for legacy in ("_cow_asm_pf_handler", "hyperlight_cow_fresh",
                   "hyperlight_cow_pf_handler", "hyperlight_dispatch_prefault",
                   "hyperlight_dispatch_function", "_hyperlight_entry"):
        require(legacy not in s, f"legacy symbol linked: {legacy}")
    require(entry == s["hl_ptboot_bsp"][0], "wrong BSP entry")
    print(f"elf_sha256={hashlib.sha256(raw).hexdigest()} bytes={len(raw)}")
    print(f"base={base:#x} load_mem_end={end:#x} locator_rva={locator-base:#x}")
    for name in ("hl_ptboot_bsp", "hl_ptboot_dispatch",
                 "hl_ptboot_ap_start", "hl_ptboot_ap_return"):
        va, length = s[name]
        code, = [b[va-v:va-v+length] for v, b in rx
                 if v <= va and 0 < length <= v + len(b) - va]
        # LEA disp32(%rip),%rdi. Check the final instruction boundary
        # with objdump rather than accepting an embedded byte sequence.
        lines = subprocess.check_output(
            [os.environ.get("OBJDUMP") or "objdump", "-dw", f"--start-address={va}",
             f"--stop-address={va+length}", debug], text=True).splitlines()
        hits = [int(line.split(":")[0], 16) for line in lines
                if "lea" in line and "(%rip),%rdi" in line and
                f"# {locator:x} " in line]
        require(len(hits) == 1, f"{name}: locator reference not unique")
        i = hits[0] - va
        require(code[i:i+3] == b"\x48\x8d\x3d", "unexpected LEA")
        disp, = struct.unpack_from("<i", code, i+3)
        require(va + i + 7 + disp == locator, "bad signed RIP displacement")
        print(f"{name} rva={va-base:#x} bytes={length:#x} locator_disp={disp:+d}")
    stack, size = s["ap_boot_stack"]
    stride = s["hl_ptboot_ap_stack_stride"][0]
    require(stride and size % stride == 0 and not (stack | stride) & 4095,
            "invalid AP stack geometry")
    require(any(f == 6 and v <= stack and stack + size <= v+n
                for v, n, f, _ in segs), "stack not inside RW LOAD")
    print(f"ap_stack_array_rva={stack-base:#x} bytes={size:#x} stride={stride:#x}")
    for cpu in range(1, size // stride):
        lo = stack - base + cpu * stride
        print(f"ap{cpu} stack_rva={lo:#x} incoming_rsp_rva={lo+stride:#x}")


if __name__ == "__main__":
    main(*(Path(p) for p in sys.argv[1:]))
