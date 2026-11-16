#!/usr/bin/env python3
"""What a metallib of the system holds: the slices of the fat file and the kind of bytecode in each of them.

The plug-in reads the AIR (LLVM bitcode) of a metallib with RedNaviMTL/metallib.c. The question this tool answers is whether a metallib of the system holds something
else that could be used without the AIR to SPIR-V translator: a SPIR-V slice or a GLSL slice. The answer for the default.metallib of QuartzCore (the one the compositor of the
window server asks for) is no: one slice with AIR for x86_64 and twelve slices with the Mach-O binaries of the Apple GPUs.

Usage: python3 tools/rn_metallib_slices.py /System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib
"""

import struct, sys, collections

path = sys.argv[1]
d = open(path, 'rb').read()

def u32(b, o): return struct.unpack_from('<I', b, o)[0]
def u64(b, o): return struct.unpack_from('<Q', b, o)[0]

slices = []
if d[:4] == b'\xca\xfe\xba\xbe':
    n = struct.unpack_from('>I', d, 4)[0]
    for i in range(n):
        o = 8 + i * 20
        cputype, cpusub, off, size, align = struct.unpack_from('>iiIII', d, o)
        slices.append((cputype, cpusub, off, size))
else:
    slices.append((0, 0, 0, len(d)))

def parse_mtlb(b):
    # returns list of (name, bitcode_off, bitcode_size) or None
    if len(b) < 0x58 or b[:4] != b'MTLB': return None
    fl_off = u64(b, 0x18); fl_size = u64(b, 0x20); bc_off = u64(b, 0x48)
    if fl_off > len(b) or fl_size > len(b) - fl_off or fl_size < 1: return None
    cnt = u32(b, fl_off)
    p = fl_off + 4
    out = []
    for _ in range(cnt):
        if p + 4 > len(b): break
        sz = u32(b, p)
        if sz < 8 or p + sz > len(b): break
        q = p + 4; e = p + sz
        name = None; offt = (0,0,0); size = 0
        while e - q >= 4:
            if b[q:q+4] == b'ENDT': break
            if e - q < 6: break
            ln = struct.unpack_from('<H', b, q + 4)[0]
            data = q + 6
            tag = b[q:q+4]
            if tag == b'NAME' and ln: name = b[data:data+ln].split(b'\x00')[0].decode('utf-8','replace')
            elif tag == b'OFFT' and ln >= 24: offt = struct.unpack_from('<QQQ', b, data)
            elif tag == b'MDSZ' and ln >= 8: size = u64(b, data)
            q = data + ln
        if name is not None:
            out.append((name, bc_off + offt[2], size))
        p += sz
    return out

kinds = collections.Counter()
per_slice = []
for cputype, cpusub, off, size in slices:
    b = d[off:off+size]
    fns = parse_mtlb(b)
    if fns is None:
        per_slice.append((cputype, cpusub, 'not-mtlb', b[:4]))
        kinds['not-mtlb'] += 1
        continue
    magics = collections.Counter()
    for name, boff, bsz in fns:
        if boff + 4 <= len(b):
            m = b[boff:boff+4]
            if m == b'BC\xc0\xde': magics['llvm-bc'] += 1
            elif m == b'\xde\xc0\x17\x0b': magics['llvm-bc-wrapped'] += 1
            elif m == b'\x03\x02\x23\x07': magics['spir-v'] += 1
            elif m[:3] == b'\x0b\x17\x0b': magics['other'] += 1
            else: magics['text:' + repr(m[:4])] += 1
        else:
            magics['out-of-range'] += 1
    key = '+'.join(sorted(magics))
    kinds[key] += 1
    per_slice.append((cputype, cpusub, len(fns), key))

print('slices:', len(slices))
print('kinds:')
for k, v in kinds.most_common():
    print('   %-40s %d' % (k, v))
print('per slice (cputype, cpusubtype, functions, kinds):')
for row in per_slice[:40]:
    print('   ', row)
