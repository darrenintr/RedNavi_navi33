#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Pack synthetic AIR as a dynamic library or a client linked by install name."""

import hashlib
from pathlib import Path
import struct
import sys


def tag(name, data):
    return name + struct.pack("<H", len(data)) + data


def build(bitcode, install_name, dependencies):
    air = bitcode
    if bitcode.startswith(b"BC\xc0\xde"):
        air = struct.pack("<5I", 0x0B17C0DE, 0, 20, len(bitcode), 0xFFFFFFFF) + bitcode
    executable = bool(dependencies)
    function = b"".join((
        tag(b"NAME", b"dynamic_client\0" if executable else b"dyl_scale\0"),
        tag(b"TYPE", b"\x02" if executable else b"\x03"),
        tag(b"HASH", hashlib.sha256(air).digest()),
        tag(b"MDSZ", struct.pack("<Q", len(air))),
        tag(b"OFFT", bytes(24)),
        tag(b"VERS", struct.pack("<4H", 2, 8, 3, 1)),
        b"ENDT",
    ))
    functions = struct.pack("<2I", 1, 4 + len(function)) + function
    metadata = struct.pack("<I", 4) + b"ENDT"
    linkage = tag(b"NAME", install_name.encode("utf-8") + b"\0")
    linkage += b"".join(tag(b"DYNL", name.encode("utf-8") + b"\0") for name in dependencies) + b"ENDT"
    public_offset = 0x58 + len(functions) + 26  # HDYN region reference and ENDT
    private_offset = public_offset + len(metadata)
    air_offset = private_offset + len(metadata)
    linkage_offset = air_offset + len(air)
    header = struct.pack("<4s3H2B2H9Q", b"MTLB", 0x8001, 2, 9, 0 if executable else 2, 0x81, 15, 0,
                         linkage_offset + len(linkage), 0x58, len(functions) - 4,
                         public_offset, len(metadata), private_offset, len(metadata), air_offset, len(air))
    extended = tag(b"HDYN", struct.pack("<2Q", linkage_offset, len(linkage))) + b"ENDT"
    return header + functions + extended + metadata + metadata + air + linkage


if __name__ == "__main__":
    source, destination, install_name, *dependencies = sys.argv[1:]
    universal = "--universal" in dependencies
    dependencies = [name for name in dependencies if name != "--universal"]
    metallib = build(Path(source).read_bytes(), install_name, dependencies)
    if universal:
        metallib = struct.pack(">7I", 0xCBFEBABE, 1, 0x01000017, 0, 28, len(metallib), 0) + metallib
    Path(destination).write_bytes(metallib)
