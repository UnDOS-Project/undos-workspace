#!/usr/bin/env python3
"""Check MBI.BIN written by `UNDOS.COM /DUMP` (Boot/DosLoader).

Layout (Boot/DosLoader/stage32.c uds_params): 11 little-endian u32
(magic 'UNDS', stage base, kernel phys/size, HAL phys/size, EMB phys/size,
kernel-args linear, cmdline linear, map count) followed by `count` 20-byte
E820-style entries (base u64, length u64, type u32).
"""
import struct
import sys

HEADER = struct.Struct("<11I")
ENTRY = struct.Struct("<QQI")
MAGIC = 0x53444E55


def check(data):
    errors = []
    if len(data) < HEADER.size:
        return ["file shorter than the header"]
    (magic, base, kphys, ksize, hphys, hsize, emb, emb_size,
     kargs, cmdline, count) = HEADER.unpack_from(data)
    if magic != MAGIC:
        errors.append("bad magic 0x%08x" % magic)
    if not 0 < count <= 64:
        errors.append("map count %d out of range" % count)
    if len(data) != HEADER.size + count * ENTRY.size:
        errors.append("size %d does not match %d entries" % (len(data), count))
    if base >= 0xA0000 or base & 0xF:
        errors.append("stage base 0x%x not a paragraph below 640 KB" % base)
    for linear, name in ((kargs, "kernel args"), (cmdline, "cmdline")):
        if linear >= 0xA0000:
            errors.append("%s address 0x%x above 640 KB" % (name, linear))
    emb_end = emb + emb_size
    for phys, size, name in ((kphys, ksize, "kernel"), (hphys, hsize, "HAL")):
        if size == 0:
            errors.append("%s size is 0" % name)
        if phys & 0xFFF:
            errors.append("%s at 0x%x is not 4 KB aligned" % (name, phys))
        if phys < emb or phys + size > emb_end:
            errors.append("%s outside the EMB" % name)
    available = 0
    for i in range(min(count, 64)):
        off = HEADER.size + i * ENTRY.size
        if off + ENTRY.size > len(data):
            break
        b, length, kind = ENTRY.unpack_from(data, off)
        if kind == 1:
            available += length
    if available == 0:
        errors.append("memory map has no available memory")
    return errors


def main(argv):
    if len(argv) != 2:
        print("usage: check_dosboot.py MBI.BIN", file=sys.stderr)
        return 2
    with open(argv[1], "rb") as handle:
        errors = check(handle.read())
    for error in errors:
        print("MBI.BIN:", error)
    if not errors:
        print("MBI.BIN: OK")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
