#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Select native Discord Krisp on supported Intel Macs and protect AMD Macs from MKL exits."""

import argparse
import hashlib
import os
from pathlib import Path
import platform
import stat
import subprocess
import tempfile


DISCORD = Path.home() / 'Library/Application Support/discord'
VOICE = Path('discord_voice-1/discord_voice')
KRISP = Path('discord_krisp-1/discord_krisp')
ENTRY = VOICE / 'index.js'
# Discord 0.0.429. Only install against the wrapper and native APIs tested together.
ORIGINAL = '1fcc8d88ee817a56d47ef5f0965bad4b93bdb1dc0fb37fa8a76053a851c51fc4'
NATIVE = {
    VOICE / 'discord_voice.node': '8ec286760eafb18e407da9d719e7fe4819b5ca6252d4636ba026eca30878cdb2',
    KRISP / 'discord_krisp.node': '902f6b25d6ff92913f9633eb0ba040803cf0e8fbf50fe547c984af7845be9076',
}
# Keep the first release byte-for-byte as the explicit fallback and upgrade path.
FALLBACK = b'\n' + Path(__file__).with_suffix('.js').read_bytes()
SELECTOR = Path(__file__).with_name('rn_discord_krisp_native.js').read_bytes()
SUFFIX = (b'\n;(() => {\n' + SELECTOR + b'\nif (supportsNativeKrisp()) return;\n' +
          FALLBACK + b'})();\n')


def check_host():
    if platform.system() != 'Darwin' or platform.machine() != 'x86_64':
        raise ValueError('Installation is limited to x86_64 macOS')


def module_dir():
    versions = []
    for folder in DISCORD.glob('app-*'):
        parts = folder.name[4:].split('.')
        if len(parts) == 3 and all(part.isdecimal() for part in parts):
            versions.append((tuple(map(int, parts)), folder))
    if not versions:
        raise ValueError('No versioned Discord installation found')
    return max(versions)[1] / 'modules'


def replace_entry(path, before, after):
    mode = stat.S_IMODE(path.stat().st_mode)
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as tmp:
        staged = Path(tmp.name)
        try:
            tmp.write(after)
            tmp.flush()
            os.fchmod(tmp.fileno(), mode)
            os.fsync(tmp.fileno())
            if path.is_symlink() or path.read_bytes() != before:
                raise ValueError('Voice wrapper changed during update')
            os.replace(staged, path)
        finally:
            staged.unlink(missing_ok=True)


def apply(modules, action):
    entry = modules / ENTRY
    if entry.resolve() != entry or not entry.is_file():
        raise ValueError(f'Expected a regular Discord voice wrapper at {entry}')
    current = entry.read_bytes()
    modes = {'install': SUFFIX, 'fallback': FALLBACK, 'remove': b''}
    mode = next(name for name, suffix in modes.items() if current.endswith(suffix))
    original = current.removesuffix(modes[mode])
    # The unmodified prefix is also the rollback copy. Never replace a newer
    # wrapper or discard edits when removing the compatibility layer.
    if hashlib.sha256(original).hexdigest() != ORIGINAL:
        raise ValueError('Unrecognized or modified Discord voice wrapper. No changes made')
    if action != 'remove':
        for relative, expected in NATIVE.items():
            path = modules / relative
            if path.resolve() != path or hashlib.sha256(path.read_bytes()).hexdigest() != expected:
                raise ValueError(f'Unverified {path.name} version. No changes made')
    if action != 'status' and action != mode:
        if action != 'remove':
            check_host()
        replace_entry(entry, current, original + modes[action])
        mode = action
    return {
        'install': 'Automatic selection installed (Intel SSE4.1 + AVX2 → native, otherwise WebRTC)',
        'fallback': 'WebRTC fallback forced',
        'remove': 'Original Discord voice wrapper',
    }[mode]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=('status', 'install', 'fallback', 'remove'),
                        nargs='?', default='status', help='install enables automatic CPU selection')
    args = parser.parse_args()
    try:
        modules = module_dir()
        print(f'{modules.parent.name} — {apply(modules, args.action)}')
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'{error}\n')


if __name__ == '__main__':
    main()
