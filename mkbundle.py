#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""
Pack kernels, an optional RAM disk and optional boot-args into a pieboot
bundle, the initrd that pieboot loads.

usage: mkbundle.py -o OUT -k KERNEL [-k ...] [-z] [--default NAME] [-r RAMDISK] [-a "boot-args"]

A kernel is either a plain path (a bundle with one kernel, version 1) or
NAME=PATH[:COMPAT:COMPAT...][+FEATURE,FEATURE...]: one of several kernels,
for the boards whose device tree has one of those root compatibles and
whose CPU has those features (16k: the 16K translation granule; lse: LSE
atomics; pan: PAN). pieboot picks the first kernel that fits, else the
default (--default, or the first kernel without compatibles, or the
first), unless the boot-arg pieboot-kernel=NAME names one. pieboot takes 16
kernels at most.

-z compresses the kernels and the RAM disk with LZ4 and adds checksums. That
is version 3, which pieboot 0.1.7 and later read. It has a default kernel
only with --default: on a board that no kernel names, pieboot stops. -z needs
the library liblz4.so.1.

  mkbundle.py -o xnu.bundle \\
      -k bcm2712=kernel.development.bcm2712:brcm,bcm2712+16k,lse,pan \\
      -k bcm2711=kernel.development.bcm2711 -r root.hfs

Layout (little-endian), as parsed by main.c:
  char magic[8] = "PIEBUNDL"; u32 version; u32 count;
  count x { char name[16]; u64 offset; u64 size; }
  payloads, each 16 KB-aligned from the start of the bundle.
Version 1 has one entry "kernel". Version 2 has "kernel.NAME" entries and
"kernels", a text table of one line per kernel in matching order:
  NAME FEATURES COMPAT...       (FEATURES "-" when none)
and a last line "default NAME".
Version 3 is as version 2, with a longer header and longer entries:
  magic, version, count, u32 crc; u32 zero;
  count x { char name[16]; u64 offset; u64 stored; u64 size; u32 method; u32 crc; }
stored is the size in the file, and size the unpacked one. Method 0 is stored
as it is, method 1 one LZ4 block. crc is the CRC-32 (as zlib's) of the stored
bytes. The header's is that of the header, with 0 in its place, and the
entries. "kernels" and "bootargs" are never compressed.
"""
import argparse
import ctypes
import re
import struct
import zlib

MAGIC = b"PIEBUNDL"
ALIGN = 0x4000
FEATURES = {"16k", "lse", "pan"}
MAX_KERNELS = 16
MAX_TOKENS = 48
LZ4_LEVEL = 12


def align(n):
    return (n + ALIGN - 1) & ~(ALIGN - 1)


def parse_kernel(spec):
    """NAME=PATH[:COMPAT:...][+FEATURE,...] -> (name, path, compats, features)."""
    m = re.fullmatch(r"([A-Za-z0-9_-]+)=([^:+]+)(?::([^+]*))?(?:\+(.*))?", spec)
    if not m:
        raise SystemExit("mkbundle: bad kernel %r (NAME=PATH[:COMPAT:...][+FEATURE,...])" % spec)
    name, path, compats, feats = m.groups()
    if len(name) > 16 - len("kernel."):
        raise SystemExit("mkbundle: kernel name %r longer than 9 characters" % name)
    compats = [c for c in (compats or "").split(":") if c]
    feats = [f for f in (feats or "").split(",") if f]
    for f in feats:
        if f not in FEATURES:
            raise SystemExit("mkbundle: unknown CPU feature %r (known: %s)" % (f, ", ".join(sorted(FEATURES))))
    return name, path, compats, feats


def lz4_block(data):
    """data as one LZ4 block."""
    lib = ctypes.CDLL("liblz4.so.1")
    room = lib.LZ4_compressBound(len(data))
    if room <= 0:
        raise SystemExit("mkbundle: a part of %d bytes is too large for LZ4" % len(data))
    out = ctypes.create_string_buffer(room)
    n = lib.LZ4_compress_HC(data, out, len(data), room, LZ4_LEVEL)
    if n <= 0:
        raise SystemExit("mkbundle: LZ4 failed")
    return out.raw[:n]


def lay_out_plain(version, entries):
    offset = align(16 + 32 * len(entries))
    header = MAGIC + struct.pack("<II", version, len(entries))
    placed = []
    for name, data in entries:
        header += struct.pack("<16sQQ", name.encode(), offset, len(data))
        placed.append((offset, data))
        offset = align(offset + len(data))
    return header, placed, offset


def lay_out_packed(entries):
    offset = align(24 + 48 * len(entries))
    table = b""
    placed = []
    for name, data in entries:
        method, stored = 0, data
        if name not in ("kernels", "bootargs"):
            packed = lz4_block(data)
            if len(packed) < len(data):
                method, stored = 1, packed
        table += struct.pack("<16sQQQII", name.encode(), offset, len(stored), len(data), method, zlib.crc32(stored))
        placed.append((offset, stored))
        offset = align(offset + len(stored))
    start = MAGIC + struct.pack("<II", 3, len(entries))
    crc = zlib.crc32(start + bytes(8) + table)
    return start + struct.pack("<II", crc, 0) + table, placed, offset


def main():
    ap = argparse.ArgumentParser(description=__doc__.strip().splitlines()[0])
    ap.add_argument("-o", "--output", required=True)
    ap.add_argument("-k", "--kernel", action="append", required=True,
                    help="Mach-O kernel, or NAME=PATH[:COMPAT:...][+FEATURE,...] (repeatable)")
    ap.add_argument("--default", help="the kernel for boards no other kernel matches")
    ap.add_argument("-r", "--ramdisk", help="RAM disk image (becomes md0)")
    ap.add_argument("-a", "--bootargs", help="appended to the FDT bootargs")
    ap.add_argument("-z", "--compress", action="store_true", help="version 3: compressed, with checksums")
    args = ap.parse_args()

    entries = []
    if len(args.kernel) == 1 and "=" not in args.kernel[0]:
        version = 1
        with open(args.kernel[0], "rb") as f:
            entries.append(("kernel", f.read()))
    else:
        version = 2
        kernels = [parse_kernel(k) for k in args.kernel]
        names = [k[0] for k in kernels]
        if len(set(names)) != len(names):
            raise SystemExit("mkbundle: kernel names repeat")
        if len(names) > MAX_KERNELS:
            raise SystemExit("mkbundle: more than %d kernels" % MAX_KERNELS)
        if any(len(k[2]) > MAX_TOKENS - 2 for k in kernels):
            raise SystemExit("mkbundle: more than %d compatibles for a kernel" % (MAX_TOKENS - 2))
        default = args.default
        if not default and not args.compress:
            default = next((k[0] for k in kernels if not k[2]), names[0])
        if args.compress and any(not k[2] and k[0] != default for k in kernels):
            raise SystemExit("mkbundle: with -z a kernel without compatibles must be the --default")
        if default and default not in names:
            raise SystemExit("mkbundle: no kernel named %r" % default)
        table = ""
        for name, path, compats, feats in kernels:
            with open(path, "rb") as f:
                entries.append(("kernel." + name, f.read()))
            table += "%s %s %s\n" % (name, ",".join(feats) or "-", " ".join(compats))
        if default:
            table += "default %s\n" % default
        entries.append(("kernels", table.encode() + b"\0"))
    if args.ramdisk:
        with open(args.ramdisk, "rb") as f:
            entries.append(("ramdisk", f.read()))
    if args.bootargs:
        entries.append(("bootargs", args.bootargs.encode() + b"\0"))

    header, placed, end = lay_out_packed(entries) if args.compress else lay_out_plain(version, entries)
    with open(args.output, "wb") as out:
        out.write(header)
        for offset, data in placed:
            out.seek(offset)
            out.write(data)
        out.truncate(end)


if __name__ == "__main__":
    main()
