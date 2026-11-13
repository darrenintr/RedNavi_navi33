#!/usr/bin/env python3
"""Inventory Apple AMD HWLibs symbols in an on-disk x86_64 collection.

Reads the actual binaries, not symbol patterns copied from another OS build.
No kext loading, device opening, register access or internal function calls.
"""
import argparse
import json
import mmap
from pathlib import Path
import re
import struct
import uuid
from navi33_kc_trace import commands


def inventory(data):
    result = []
    for cmd, pos, length in commands(data, 0):
        if cmd != 0x80000035:
            continue
        vm, off, stringoff, reserved = struct.unpack_from('<QQII', data, pos + 8)
        name = bytes(data[pos + stringoff:pos + length]).split(b'\0')[0].decode()
        if not ('AMD' in name and ('HWLib' in name or 'HWService' in name)):
            continue
        symbols, identity = [], None
        for kind, at, size in commands(data, off):
            if kind == 0x1b:
                identity = str(uuid.UUID(bytes=bytes(data[at + 8:at + 24]))).upper()
            elif kind == 2:
                sy, count, strings, nstrings = struct.unpack_from('<4I', data, at + 8)
                if sy + count * 16 > len(data) or strings + nstrings > len(data):
                    raise ValueError('symbol table outside file')
                for i in range(count):
                    ix, stype, section, desc, address = struct.unpack_from('<IBBHQ', data, sy + i * 16)
                    if ix >= nstrings:
                        raise ValueError('symbol string index outside table')
                    end = data.find(b'\0', strings + ix, strings + nstrings)
                    if end < 0:
                        raise ValueError('unterminated symbol')
                    symbol = bytes(data[strings + ix:end]).decode(errors='replace')
                    if re.search(r'smu|smum|smc_send|navi3', symbol, re.I):
                        symbols.append({'name': symbol, 'address': address, 'type': stype,
                                        'defined_in_section': (stype & 0xe) == 0xe})
        # SMUIO revision names are deliberately not treated as SMU transport versions.
        versions = sorted({v for s in symbols if s['defined_in_section']
                           for v in re.findall(r'(?<![a-z])smu_(\d+_\d+(?:_\d+)?)', s['name'], re.I)})
        result.append({'bundle': name, 'uuid': identity, 'named_smu_versions': versions,
                       'symbols': symbols})
    return {'schema': 'rednavi-apple-hwlibs-symbols-v1', 'bundles': result,
            'named_smu13_definitions': [s for b in result for s in b['symbols']
                                       if s['defined_in_section'] and re.search(r'_smu_13_', s['name'], re.I)],
            'limitations': ['Names do not prove ABI or ASIC compatibility.',
                           'Missing symbols do not exclude stripped or indirectly selected implementations.',
                           'On-disk presence does not prove a loaded module or a live SMU context.',
                           'SMUIO revision is not the SMU mailbox transport revision.']}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--collection', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    with args.collection.open('rb') as file, mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as data:
        report = inventory(data)
    with args.output.open('x') as out:
        json.dump(report, out, indent=2)
        out.write('\n')


if __name__ == '__main__':
    main()
