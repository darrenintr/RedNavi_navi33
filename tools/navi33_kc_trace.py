#!/usr/bin/env python3
"""Read-only x86_64 kernel collection symbol and instruction tracing.

Requires capstone for disassembly. Never maps device memory or loads code.
Addresses are unslid collection addresses, not live kernel pointers.
"""
import argparse
import hashlib
import json
import mmap
from pathlib import Path
import re
import struct
import uuid


def commands(data, offset):
    magic, cpu, subtype, kind, count, size, flags, reserved = struct.unpack_from('<8I', data, offset)
    if magic != 0xfeedfacf or cpu != 0x1000007:
        raise ValueError('requires little-endian x86_64 Mach-O')
    pos, end = offset + 32, offset + 32 + size
    if end > len(data):
        raise ValueError('load commands outside file')
    for _ in range(count):
        cmd, length = struct.unpack_from('<II', data, pos)
        if length < 8 or pos + length > end:
            raise ValueError('invalid load command')
        yield cmd, pos, length
        pos += length


def inspect(data, bundle, pattern, callers_of=None):
    entry = None
    for cmd, pos, length in commands(data, 0):
        if cmd == 0x80000035:
            vm, off, stringoff, reserved = struct.unpack_from('<QQII', data, pos + 8)
            name = bytes(data[pos + stringoff:pos + length]).split(b'\0')[0].decode()
            if name == bundle:
                entry = off
    if entry is None:
        raise ValueError('bundle not found in collection')
    segments, sections, symtab, identity = [], [], None, None
    for cmd, pos, length in commands(data, entry):
        if cmd == 0x1b:
            identity = str(uuid.UUID(bytes=bytes(data[pos + 8:pos + 24]))).upper()
        elif cmd == 0x2:
            symtab = struct.unpack_from('<4I', data, pos + 8)
        elif cmd == 0x19:
            name, vm, size, off, filebytes, maxprot, prot, count, flags = struct.unpack_from('<16sQQQQIIII', data, pos + 8)
            segments.append((vm, size, off, filebytes))
            for i in range(count):
                sect, seg, addr, nbytes, soff = struct.unpack_from('<16s16sQQI', data, pos + 72 + i * 80)
                sections.append({'name': sect.rstrip(b'\0').decode(), 'address': addr, 'size': nbytes, 'offset': soff})
    if symtab is None:
        raise ValueError('no symbol table')
    off, count, strings, nstrings = symtab
    if off + count * 16 > len(data) or strings + nstrings > len(data):
        raise ValueError('symbol table outside collection')
    symbols = []
    for i in range(count):
        index, kind, section, desc, value = struct.unpack_from('<IBBHQ', data, off + i * 16)
        if index >= nstrings:
            raise ValueError('symbol string outside table')
        end = data.find(b'\0', strings + index, strings + nstrings)
        if end < 0:
            raise ValueError('unterminated symbol')
        name = bytes(data[strings + index:end]).decode(errors='replace')
        symbols.append({'name': name, 'address': value, 'type': kind, 'section': section})
    from capstone import Cs, CS_ARCH_X86, CS_MODE_64
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    text = next(s for s in sections if s['name'] == '__text')
    addresses = sorted({s['address'] for s in symbols if text['address'] <= s['address'] < text['address'] + text['size']})
    names = {s['address']: s['name'] for s in symbols if s['address']}
    traces = []
    incoming = []
    target_addresses = {s['address'] for s in symbols if s['name'] == callers_of}
    for symbol in symbols:
        start = symbol['address']
        selected = bool(re.search(pattern, symbol['name']))
        if (not selected and not target_addresses) or start not in addresses:
            continue
        following = next((a for a in addresses if a > start), text['address'] + text['size'])
        limit = min(following, start + 4096, text['address'] + text['size'])
        fileoff = text['offset'] + start - text['address']
        code = bytes(data[fileoff:fileoff + limit - start])
        instructions = []
        for insn in decoder.disasm(code, start):
            row = {'address': hex(insn.address), 'bytes': insn.bytes.hex(), 'mnemonic': insn.mnemonic, 'operands': insn.op_str}
            if insn.mnemonic in ('call', 'jmp') and insn.op_str.startswith('0x'):
                target = int(insn.op_str, 16)
                row['direct_target_symbol'] = names.get(target)
                if target in target_addresses:
                    incoming.append({'caller': symbol['name'], 'instruction': hex(insn.address),
                                     'target': names.get(target), 'kind': insn.mnemonic})
            instructions.append(row)
        if not selected:
            continue
        traces.append({**symbol, 'code_sha256': hashlib.sha256(code).hexdigest(),
                       'bounded_at_next_symbol_or_4096_bytes': True, 'instructions': instructions})
    return {'bundle': bundle, 'uuid': identity, 'entry_file_offset': entry,
            'sections': sections, 'matching_symbols': [s for s in symbols if re.search(pattern, s['name'])],
            'traces': traces, 'incoming_direct_edges': incoming, 'callers_of': callers_of,
            'requested_target_found': bool(target_addresses) if callers_of else None, 'limitations': ['Symbol boundaries are approximate; stripped functions and indirect calls require further analysis.',
                                           'Static instructions do not prove runtime execution or mailbox ownership.']}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--collection', type=Path, required=True)
    parser.add_argument('--bundle', default='com.apple.kext.AMDSupport')
    parser.add_argument('--callers-of', help='find bounded direct call/jump edges to this exact symbol')
    parser.add_argument('--expected-uuid', help='require this binary UUID before producing a report')
    parser.add_argument('--pattern', default='getSmuClockInfo|createSmuInfo')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    with args.collection.open('rb') as file, mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as data:
        report = inspect(data, args.bundle, args.pattern, args.callers_of)
        if args.expected_uuid and report['uuid'] != args.expected_uuid.upper():
            parser.error('binary UUID does not match requested identity')
    with args.output.open('x') as out:
        json.dump(report, out, indent=2)
        out.write('\n')


if __name__ == '__main__':
    main()
