#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Package only staged files and preserve script permissions and SHA-256 manifests."""
from datetime import datetime, timezone
import hashlib
from io import BytesIO
from pathlib import Path
import re
import stat
import subprocess
import sys
import tarfile
import zipfile

package, sources, out = map(Path, sys.argv[1:])
timestamp = int(subprocess.check_output(['git', 'show', '-s', '--format=%ct', 'HEAD']))
date = datetime.fromtimestamp(timestamp, timezone.utc).timetuple()[:6]
private_key = re.compile(rb'-----BEGIN (?:[A-Z0-9]+ )*PRIVATE KEY-----')
home = str(Path.home()).encode() + b'/'
deny = {'.pem', '.key', '.cer', '.pfx', '.p12', '.mobileprovision', '.kc', '.keychain-db'}


def checksum(data, name):
    return hashlib.sha256(data).hexdigest() + '  ' + name + '\n'


def entries(root):
    lines = []
    for path in sorted(root.rglob('*')):
        relative = path.relative_to(root).as_posix()
        if (path.is_symlink() or path.name in {'.git', '.DS_Store', 'config.plist'}
                or path.name.startswith('._') or path.suffix.lower() in deny
                or any(c in relative for c in '\n\r\\')):
            raise ValueError(f'Forbidden archive member {path}')
        if path.is_dir():
            continue
        if not path.is_file() or relative == 'SHA256SUMS':
            raise ValueError(f'Unexpected file {path}')
        data = path.read_bytes()
        if (home in data or b'/private/var/folders/' in data or private_key.search(data)
                or b'@ADAPTER_SHA@' in data or b'@DRIVER_SHA@' in data):
            raise ValueError(f'Private data or unrendered template in {path}')
        lines.append(checksum(data, relative))
        mode = 0o755 if path.stat().st_mode & 0o111 else 0o644
        yield root.name + '/' + relative, mode, data
    manifest = ''.join(lines).encode()
    (root / 'SHA256SUMS').write_bytes(manifest)
    yield root.name + '/SHA256SUMS', 0o644, manifest


binary = out / (package.name + '.zip')
source = out / (sources.name + '.tar.gz')
with zipfile.ZipFile(binary, 'x') as archive:
    for name, mode, data in entries(package):
        member = zipfile.ZipInfo(name, date)
        member.create_system = 3
        member.external_attr = (stat.S_IFREG | mode) << 16
        archive.writestr(member, data, compress_type=zipfile.ZIP_DEFLATED, compresslevel=7)
with tarfile.open(source, 'x:gz', compresslevel=6, format=tarfile.PAX_FORMAT) as archive:
    for name, mode, data in entries(sources):
        member = tarfile.TarInfo(name)
        member.mtime = timestamp
        member.mode = mode
        member.size = len(data)
        archive.addfile(member, BytesIO(data))
(out / 'SHA256SUMS').write_text(''.join(checksum(f.read_bytes(), f.name) for f in (binary, source)))
