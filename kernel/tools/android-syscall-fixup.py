#!/usr/bin/env python3
"""
Make a static glibc binary safe under Android's app seccomp policy.

glibc calls rseq and set_robust_list at startup and in fork(); Android's app
filter blocks both with SIGSYS, killing the process before main().  Both are
optional features with fallbacks when the call fails, so replace each such
SVC with "mov x0, #-ENOSYS".  Usage: android-syscall-fixup.py <elf> [objdump]
"""
import re, struct, subprocess, sys

BLOCKED = {99: "set_robust_list", 293: "rseq"}
SVC = 0xd4000001
MOV_X0_ENOSYS = 0x928004a0  # movn x0, #37  ->  x0 = -38

elf = sys.argv[1]
objdump = sys.argv[2] if len(sys.argv) > 2 else "aarch64-linux-gnu-objdump"

# vaddr -> file offset via program headers
segs = []
out = subprocess.run(["aarch64-linux-gnu-readelf", "-lW", elf], capture_output=True, text=True).stdout
for line in out.splitlines():
    f = line.split()
    if f and f[0] == "LOAD":
        off, va, filesz = int(f[1], 16), int(f[2], 16), int(f[4], 16)
        segs.append((va, va + filesz, off))

def file_off(va):
    for lo, hi, off in segs:
        if lo <= va < hi:
            return off + va - lo
    raise SystemExit(f"address {va:x} not in a LOAD segment")

dis = subprocess.run([objdump, "-d", elf], capture_output=True, text=True).stdout
insns = []
for line in dis.splitlines():
    m = re.match(r"\s*([0-9a-f]+):\s+([0-9a-f]{8})\s+(\S+)\s*(.*)", line)
    if m:
        insns.append((int(m.group(1), 16), int(m.group(2), 16), m.group(3), m.group(4)))

patches = []
for i, (va, word, op, args) in enumerate(insns):
    if word != SVC:
        continue
    for back in range(1, 8):
        if i - back < 0:
            break
        pva, pw, pop, pargs = insns[i - back]
        if pop.startswith("b") or pop in ("ret", "cbz", "cbnz", "tbz", "tbnz"):
            break
        m = re.match(r"[wx]8, #0x([0-9a-f]+)$", pargs.split("//")[0].strip()) if pop == "mov" else None
        if m:
            nr = int(m.group(1), 16)
            if nr in BLOCKED:
                patches.append((va, BLOCKED[nr]))
            break
        if re.match(r"[wx]8\b", pargs):
            break  # x8 set some other way; leave alone

data = bytearray(open(elf, "rb").read())
for va, name in patches:
    o = file_off(va)
    assert struct.unpack_from("<I", data, o)[0] == SVC
    struct.pack_into("<I", data, o, MOV_X0_ENOSYS)
    print(f"  patched {name} at {va:#x}")
open(elf, "wb").write(data)
if not patches:
    sys.exit("no blocked syscalls found (unexpected for static glibc)")
print(f"{len(patches)} Android-blocked syscall sites neutralised")
