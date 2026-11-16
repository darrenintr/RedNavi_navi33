#!/usr/bin/env python3
"""Recompute the cache keys of the plug-in (RedNaviMTL/rn_air.c) and say what is in the cache.

The key is the FNV-1a hash of the translator library (its size and its time), the stage, the name of the
function, its bitcode and the function constants. This script parses a .metallib the way
RedNaviMTL/metallib.c does and prints, for every function, whether the cache holds its module.
"""
import os
import struct
import sys

FNV_OFFSET = 14695981039346656037
FNV_PRIME = 1099511628211
MASK = (1 << 64) - 1


def fnv(h, data):
    for b in data:
        h = ((h ^ b) * FNV_PRIME) & MASK
    return h


def read_file(path):
    with open(path, "rb") as f:
        return f.read()


def parse_metallib(d):
    """The reader of RedNaviMTL/metallib.c: returns the functions of a thin metallib."""
    if len(d) < 0x58 or d[:4] != b"MTLB":
        raise SystemExit("not a metallib")
    fl_off, fl_size = struct.unpack_from("<QQ", d, 0x18)
    bc_off, bc_size = struct.unpack_from("<QQ", d, 0x48)
    cnt = struct.unpack_from("<I", d, fl_off)[0]
    p = fl_off + 4
    out = []
    for _ in range(cnt):
        sz = struct.unpack_from("<I", d, p)[0]
        q, e = p + 4, p + sz
        name, ftype, offt, mdsz = None, None, None, None
        while e - q >= 4:
            tag = d[q:q + 4]
            if tag == b"ENDT":
                break
            ln = struct.unpack_from("<H", d, q + 4)[0]
            data = d[q + 6:q + 6 + ln]
            if tag == b"NAME":
                name = data.split(b"\0")[0].decode()
            elif tag == b"TYPE" and ln >= 1:
                ftype = data[0]
            elif tag == b"OFFT" and ln >= 24:
                offt = struct.unpack_from("<QQQ", data, 0)
            elif tag == b"MDSZ" and ln >= 8:
                mdsz = struct.unpack_from("<Q", data)[0]
            q += 6 + ln
        out.append({"name": name, "type": ftype, "off": bc_off + offt[2], "size": mdsz})
        p += sz
    return out


def fat_slice(d, index=0):
    if len(d) > 8 and d[:4] == b"\xca\xfe\xba\xbe":
        n = struct.unpack_from(">I", d, 4)[0]
        for i in range(min(n, 32)):
            off, sz = struct.unpack_from(">II", d, 8 + 20 * i + 8)
            if off + sz > len(d):
                continue
            try:
                parse_metallib(d[off:off + sz])
                return d[off:off + sz], i
            except SystemExit:
                continue
        raise SystemExit("no slice parses")
    return d, None


def lib_stamp(path):
    st = os.stat(path)
    return ((st.st_size << 20) ^ int(st.st_mtime)) & MASK


def key(stamp, stage, entry, bitcode, consts=()):
    h = fnv(FNV_OFFSET, struct.pack("<Q", stamp))
    h = fnv(h, struct.pack("<i", stage))
    h = fnv(h, entry.encode() + b"\0")
    h = fnv(h, bitcode)
    for index, name, value in consts:
        h = fnv(h, struct.pack("<i", index))
        if name is not None:
            h = fnv(h, name.encode() + b"\0")
        h = fnv(h, struct.pack("<I", len(value)))
        h = fnv(h, value)
    return h


def main():
    cache = sys.argv[1]
    dylib = sys.argv[2]
    stamp = lib_stamp(dylib)
    print("the translator: %s stamp %016x" % (dylib, stamp))
    for path in sys.argv[3:]:
        raw = read_file(path)
        blob, which = fat_slice(raw)
        funcs = parse_metallib(blob)
        print("\n%s: %d functions%s" % (path, len(funcs), " (slice %d)" % which if which is not None else ""))
        for f in funcs:
            stage = f["type"]           # 0 vertex, 1 fragment, 2 kernel
            bitcode = blob[f["off"]:f["off"] + f["size"]]
            k = key(stamp, stage, f["name"], bitcode)
            name = "%016x.spv" % k
            print("  %-40s stage %d %s" % (f["name"], stage, "in the cache" if os.path.exists(os.path.join(cache, name)) else "MISSING"))


main()