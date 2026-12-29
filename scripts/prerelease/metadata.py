#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Record the actual bundle versions, UUIDs, Git pins and pre-signing hashes."""
import hashlib
import json
import os
from pathlib import Path
import plistlib
import subprocess
import sys


def revision(path):
    return subprocess.check_output(['git', '-C', path, 'rev-parse', 'HEAD'], text=True).strip()


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


package, candidate = map(Path, sys.argv[1:])
metadata = package / 'metadata'
driver = revision('.')
adapter = revision(os.environ['RN_M2V_DIR'])
upstream = revision(os.environ['UPSTREAM'])
flags = ('RN_FW_ASIC', 'NAVI33_NATIVE_DCN', 'NAVI33_RLC_AUTOLOAD_UNSAFE', 'RN_M2V_DCN_TARGETS',
         'RN_M2V_INTEGRATED_FX', 'RN_M2V_PORTABLE', 'RN_M2V_SIMULATOR', 'RN_M2V_USER_ICONS')
inputs = sorted((candidate / 'RedNaviMTLDriver.bundle').rglob('*.dylib'))
meta = dict(driver=driver, adapter=adapter, metal2vulkan=upstream,
            mesa='bd830ce2eead03d775486234902fe22215e334b8',
            vulkan_headers=revision(os.environ['RN_VULKAN_HEADERS']),
            fidelityfx=revision(os.environ['FSR314_SDK']),
            kernel_sdk=revision(os.environ['RN_KERNEL_SDK']), ffmpeg='8.1.3',
            build_flags={key: os.environ[key] for key in flags},
            source_manifest_sha256=digest(metadata / 'source-manifest.json'),
            dylib_inputs_before_signing={f.name: digest(f) for f in inputs}, components={})
rows = [package.name, 'Intel macOS Tahoe 26.x / RX 7600 (1002:7480)',
        'Ad hoc archive signatures. Live Metal installation requires local AMFIAnchor signing.', '']
values = {'@DRIVER_SHA@': driver, '@ADAPTER_SHA@': adapter}
labels = {'RedNaviNavi33P4': '@P4@', 'RedNaviFB': '@FB@',
          'RedNaviAccel2': '@ACCEL@', 'RedNaviMTLDriver': '@METAL@'}
for item in sorted([*package.glob('kexts/*'), *package.glob('bundles/*')]):
    info = plistlib.loads((item / 'Contents/Info.plist').read_bytes())
    if item.suffix == '.bundle':
        if (not all(info.get(k) for k in ('RNMetalDCNTargets', 'RNFXExperimental', 'RNVideoDecoder'))
                or any('UID' in key for key in info)
                or info.get('RNMetal2VulkanRevision') != upstream
                or info.get('RNMetalSourceSHA256') != meta['source_manifest_sha256']):
            raise SystemExit('Unexpected portable Metal build profile or stale sources')
    executable = item / 'Contents/MacOS' / info['CFBundleExecutable']
    uid = subprocess.check_output(['dwarfdump', '--uuid', executable], text=True).split()[1]
    version = info['CFBundleVersion']
    values[labels.pop(item.stem)] = version
    rows.append(f'{item.name}   {version}   {uid}')
    meta['components'][item.name] = dict(version=version, uuid=uid)
if labels:
    raise SystemExit(f'Missing components {labels}')
rows += ['', *[f'{k}  {v}' for k, v in meta.items() if isinstance(v, str)], '',
         *[f'{k}={v}' for k, v in meta['build_flags'].items()]]
(package / 'VERSION.txt').write_text('\n'.join(rows) + '\n')
(metadata / 'build.json').write_text(json.dumps(meta, indent=2) + '\n')
for path in [package / 'README.md', package / 'licenses/THIRD_PARTY_SOURCES.md']:
    text = path.read_text()
    for key, value in values.items():
        text = text.replace(key, value)
    path.write_text(text)
