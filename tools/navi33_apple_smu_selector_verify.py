#!/usr/bin/env python3
"""Execute one hash-pinned Apple SMU version selector in an isolated CPU process.

This checks hardware-version classification only. It does not initialize an
Apple SMU context, load a kext, access MMIO, or verify a firmware transaction.
Requires native x86_64 macOS and Capstone (for navi33_kc_trace.inspect).
"""
import argparse
import hashlib
import json
import mmap
from pathlib import Path
import platform
import subprocess
import sys

from navi33_kc_trace import inspect


BUNDLE = 'com.apple.kext.AMDRadeonX6800HWLibs'
IDENTITY = '07012A5E-6C6E-38F2-8B35-05ADDFD32F1F'
SYMBOL = '_smu_get_hw_version'
CODE_SIZE = 404  # Reviewed complete selector and its two relative jump tables.
CODE_SHA256 = 'a6f0a9d1dfe055752cc0d99e161c6737a23e16bd6f67c808bf44b4d2200a249f'

# The worker receives only the reviewed selector bytes, never a live address or
# any other kext function. It validates them again before making memory RX.
WORKER = r'''
import ctypes, hashlib, json, mmap, resource, sys
resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
request = json.load(sys.stdin)
code = bytes.fromhex(request['code'])
if len(code) != 404 or hashlib.sha256(code).hexdigest() != \
        'a6f0a9d1dfe055752cc0d99e161c6737a23e16bd6f67c808bf44b4d2200a249f':
    raise ValueError('worker rejected unreviewed selector bytes')
memory = mmap.mmap(-1, mmap.PAGESIZE, prot=mmap.PROT_READ | mmap.PROT_WRITE)
memory.write(code)
address = ctypes.addressof(ctypes.c_char.from_buffer(memory))
libc = ctypes.CDLL(None, use_errno=True)
libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
libc.mprotect.restype = ctypes.c_int
if libc.mprotect(address, mmap.PAGESIZE, mmap.PROT_READ | mmap.PROT_EXEC):
    raise OSError(ctypes.get_errno(), 'cannot protect selector memory RX')
selector = ctypes.CFUNCTYPE(ctypes.c_uint32, ctypes.c_uint64,
                           ctypes.c_uint32)(address)
results = []
for major, minor, revision in request['versions']:
    if any(type(v) is not int or not 0 <= v <= 255
           for v in (major, minor, revision)):
        raise ValueError('invalid version component')
    results.append({'version': f'{major}.{minor}.{revision}',
                    'hardware_enum': selector(major | (minor << 32), revision)})
print(json.dumps(results))
'''


def version(value):
    try:
        fields = tuple(int(part, 10) for part in value.split('.'))
    except ValueError:
        fields = ()
    if len(fields) != 3 or any(not 0 <= part <= 255 for part in fields):
        raise argparse.ArgumentTypeError('expected MAJOR.MINOR.REVISION, each 0..255')
    return fields


def extract_selector(collection):
    with collection.open('rb') as file, mmap.mmap(
            file.fileno(), 0, access=mmap.ACCESS_READ) as data:
        report = inspect(data, BUNDLE, '^' + SYMBOL + '$')
        if report['uuid'] != IDENTITY:
            raise ValueError('binary UUID does not match the reviewed X6800 binary')
        traces = report['traces']
        if len(traces) != 1 or traces[0]['code_sha256'] != CODE_SHA256:
            raise ValueError('selector span hash does not match the reviewed implementation')
        start = traces[0]['address']
        section = next(s for s in report['sections'] if s['name'] == '__text')
        if not section['address'] <= start <= section['address'] + section['size'] - CODE_SIZE:
            raise ValueError('selector outside the text section')
        offset = section['offset'] + start - section['address']
        code = bytes(data[offset:offset + CODE_SIZE])
        if len(code) != CODE_SIZE or hashlib.sha256(code).hexdigest() != CODE_SHA256:
            raise ValueError('extracted selector hash does not match the reviewed bytes')
    return code, start


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--collection', type=Path, required=True)
    parser.add_argument('--version', action='append', type=version, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--execute-selector', action='store_true',
                        help='explicitly execute the hash-pinned pure CPU selector')
    args = parser.parse_args()
    if not args.execute_selector:
        parser.error('--execute-selector is required; no code was executed')
    if platform.system() != 'Darwin' or platform.machine() != 'x86_64':
        parser.error('native x86_64 macOS is required')
    # Rosetta reports x86_64 as well; reject translated execution explicitly.
    translated = subprocess.run(['/usr/sbin/sysctl', '-in', 'sysctl.proc_translated'],
                                capture_output=True, text=True, check=False)
    if translated.returncode == 0 and translated.stdout.strip() == '1':
        parser.error('translated execution is not supported')
    if args.output.exists():
        parser.error('output already exists; choose a new file')
    try:
        code, address = extract_selector(args.collection)
        worker = subprocess.run(
            [sys.executable, '-c', WORKER],
            input=json.dumps({'code': code.hex(), 'versions': args.version}),
            text=True, capture_output=True, timeout=3, check=True)
        results = json.loads(worker.stdout)
        report = {
            'schema': 'rednavi-apple-smu-native-selector-v1',
            'bundle': BUNDLE, 'uuid': IDENTITY, 'symbol': SYMBOL,
            'unslid_address': hex(address), 'code_size': len(code),
            'code_sha256': hashlib.sha256(code).hexdigest(),
            'execution': 'native userspace child, RW then RX memory, core dumps disabled',
            'results': results,
            'scope': 'Exact Apple CPU version classification only; no SMU context, '
                     'kernel calls, MMIO, firmware access, or hardware-success claim.',
        }
        with args.output.open('x') as file:
            json.dump(report, file, indent=2)
            file.write('\n')
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    main()
