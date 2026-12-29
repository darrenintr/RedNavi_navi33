#!/usr/bin/python3
# SPDX-License-Identifier: BSD-3-Clause
"""Check Accel2, its formal AuxKC and first-operation H.264 in fresh clients."""
import datetime
import os
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import time

ACC = 'org.rednavi.RedNaviAccel2'
VA = Path('/Library/GPUBundles/RedNaviVADriver.bundle')
KEXT = Path('/Library/Extensions/RedNaviAccel2.kext')
KC = '/Library/KernelCollections/AuxiliaryKernelExtensions.kc'


def command(*args):
    return subprocess.check_output(args, timeout=35, stderr=subprocess.STDOUT).decode()


def verify_driver():
    rows = plistlib.loads(subprocess.check_output(
        ['/usr/sbin/ioreg', '-a', '-l', '-r', '-c', 'RedNaviAccel2', '-d1'], timeout=10))
    if len(rows) != 1:
        raise RuntimeError('Expected exactly one RedNavi accelerator')
    accel = rows[0]
    loaded = command('/usr/bin/kmutil', 'showloaded', '--list-only')
    collection = command('/usr/bin/kmutil', 'inspect', '-V', 'release', '--no-variant-extension',
                         '-A', KC, '--show-kext-uuids')
    uuid = command('/usr/bin/dwarfdump', '--uuid', KEXT / 'Contents/MacOS/RedNaviAccel2').split()[1]
    version = plistlib.loads((KEXT / 'Contents/Info.plist').read_bytes())['CFBundleVersion']
    print('磁碟上的 Accel2', version, uuid)
    matched = True
    for name, report in [('正式 AuxKC', collection), ('目前核心', loaded)]:
        lines = [line.strip() for line in report.splitlines() if ACC in line]
        print(name, *lines)
        matched &= len(lines) == 1 and uuid in lines[0] and version in lines[0]
    fields = ('IORegistryEntryID', 'IOGVACodec', 'IOVARendererID', 'IODVDBundleName',
              'IOGVAH264EncodeCapabilities')
    for key in fields:
        print(key, accel.get(key))
    if not matched or version != '0.0.25':
        raise RuntimeError('磁碟、正式 AuxKC 和已載入的 Accel2 未全部符合 0.0.25 測試版')
    if (accel.get('IODVDBundleName') != 'RedNaviVADriver' or accel.get('IOGVACodec') != 'AMDVCN4'
            or accel.get('IOVARendererID') != 0x01020000 or not accel.get('IOGVAH264EncodeCapabilities')):
        raise RuntimeError('找不到 RX 7600 的完整 AppleGVA 登記')
    for path in (KEXT, VA, VA / 'Contents/Resources/vk/libvulkan_radeon.dylib'):
        command('/usr/bin/codesign', '--verify', '--strict', path)


def main():
    client = Path(sys.argv[1] if len(sys.argv) == 2 else 'build/rn_vt_gva_first').resolve()
    if os.geteuid() == 0:
        raise RuntimeError('請以一般登入帳戶執行')
    verify_driver()
    imports = command('/usr/bin/nm', '-uj', client)
    if re.search(r'^_(?:MTLCreateSystemDefaultDevice|MTLCopyAllDevices|VTCopyVideoEncoderList|VTRegister)', imports, re.M):
        raise RuntimeError('驗收程式包含預先列舉或登記介面')
    start = datetime.datetime.now().strftime('%Y-%m-%d %H:%M:%S')
    checks = {}
    for mode in ['nv12', 'low-latency', 'bgra']:
        print('首次要求 H.264 硬件編碼', mode, flush=True)
        with subprocess.Popen([client, 'h264', mode]) as task:
            checks[task.pid] = (mode, task.wait() == 0)
    time.sleep(2)
    logs = command('/usr/bin/log', 'show', '--start', start, '--style', 'compact', '--predicate',
                   'process == "VTEncoderXPCService" AND (eventMessage CONTAINS "videoencoder.peer[" '
                   'OR eventMessage CONTAINS "RedNavi VA")')
    peers = {}
    packets = set()
    for line in logs.splitlines():
        process = re.search(r'VTEncoderXPCService\[(\d+):', line)
        if not process:
            continue
        pid = int(process.group(1))
        peer = re.search(r'videoencoder\.peer\[(\d+)\]', line)
        if peer:
            peers.setdefault(int(peer.group(1)), set()).add(pid)
        if 'RedNavi VA VCN first H.264 packet' in line and 'RX 7600' in line and 'NAVI33' in line:
            print(line)
            packets.add(pid)
    passed = True
    for client_pid, (mode, decoded) in checks.items():
        linked = peers.get(client_pid, set()) & packets
        print(mode, 'client', client_pid, '編碼及解碼', decoded, 'RX 7600 服務 PID', sorted(linked))
        passed &= decoded and bool(linked)
    if not passed:
        raise RuntimeError('部分測試失敗或缺少該程式對應的 RX 7600 首幀記錄')
    print('PASS AppleGVA H.264，三個新進程均完成實機編碼及像素核對')


if __name__ == '__main__':
    try:
        main()
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit(str(exc))
