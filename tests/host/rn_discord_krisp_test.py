# SPDX-License-Identifier: BSD-3-Clause
"""Exercise automatic routing and rollback without Discord, hardware or an account."""

import hashlib
import importlib.util
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location('krisp', ROOT / 'tools/rn_discord_krisp.py')
krisp = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(krisp)


class InstallerTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.modules = self.root / 'app-0.0.429/modules'
        self.entry = self.modules / krisp.ENTRY
        self.original = b'// fixture\n'
        self.entry.parent.mkdir(parents=True)
        self.entry.write_bytes(self.original)
        self.entry.chmod(0o640)
        native = {}
        for path in krisp.NATIVE:
            target = self.modules / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(path.name.encode())
            native[path] = hashlib.sha256(target.read_bytes()).hexdigest()
        patches = patch.multiple(krisp, DISCORD=self.root, NATIVE=native,
                                 ORIGINAL=hashlib.sha256(self.original).hexdigest())
        patches.start()
        self.addCleanup(patches.stop)
        host = patch.object(krisp, 'check_host')
        self.host = host.start()
        self.addCleanup(host.stop)

    def test_round_trip_and_repeat(self):
        (self.root / 'app-0.0.99').mkdir()
        self.assertEqual(krisp.module_dir(), self.modules)
        for action in ('install', 'install', 'status'):
            krisp.apply(self.modules, action)
            self.assertEqual(self.entry.read_bytes(), self.original + krisp.SUFFIX)
        for action in ('remove', 'remove'):
            krisp.apply(self.modules, action)
            self.assertEqual(self.entry.read_bytes(), self.original)
        self.assertEqual(self.entry.stat().st_mode & 0o777, 0o640)

    def test_upgrade_and_force_previous_fallback(self):
        self.assertEqual(hashlib.sha256(krisp.FALLBACK).hexdigest(),
                         '2cf5375e98a8791db4eec2b20e61b1ecb35ca68d2f69b7254d6b8f4370ef070b')
        self.entry.write_bytes(self.original + krisp.FALLBACK)
        self.assertIn('forced', krisp.apply(self.modules, 'status'))
        self.assertIn('Automatic', krisp.apply(self.modules, 'install'))
        self.assertEqual(self.entry.read_bytes(), self.original + krisp.SUFFIX)
        for _ in range(2):
            self.assertIn('forced', krisp.apply(self.modules, 'fallback'))
            self.assertEqual(self.entry.read_bytes(), self.original + krisp.FALLBACK)
        krisp.apply(self.modules, 'remove')
        self.assertEqual(self.entry.read_bytes(), self.original)

    def test_unsupported_host_or_updated_module(self):
        self.host.side_effect = ValueError('unsupported CPU')
        with self.assertRaisesRegex(ValueError, 'CPU'):
            krisp.apply(self.modules, 'install')
        self.host.side_effect = None
        (self.modules / krisp.KRISP / 'discord_krisp.node').write_bytes(b'changed')
        with self.assertRaisesRegex(ValueError, 'Unverified'):
            krisp.apply(self.modules, 'install')
        self.assertEqual(self.entry.read_bytes(), self.original)

    def test_never_overwrite_edits_or_follow_symlinks(self):
        krisp.apply(self.modules, 'install')
        edited = self.entry.read_bytes() + b'// change\n'
        self.entry.write_bytes(edited)
        for action in ('remove', 'install'):
            with self.assertRaises(ValueError):
                krisp.apply(self.modules, action)
            self.assertEqual(self.entry.read_bytes(), edited)
        other = self.root / 'other.js'
        self.entry.rename(other)
        other.write_bytes(self.original)
        self.entry.symlink_to(other)
        with self.assertRaises(ValueError):
            krisp.apply(self.modules, 'install')
        self.assertEqual(other.read_bytes(), self.original)


class TransportTest(unittest.TestCase):
    def test_voice_settings(self):
        if shutil.which('node'):
            command = ['node', '-']
        elif Path('/usr/bin/osascript').exists():
            command = ['/usr/bin/osascript', '-l', 'JavaScript', '-']
        else:
            self.skipTest('requires Node or macOS JavaScriptCore')
        fixture = Path(__file__).with_suffix('.js').read_text()
        program = fixture.replace('/* install fallback */', krisp.SUFFIX.decode())
        run = subprocess.run(command, text=True, input=program, capture_output=True, timeout=10)
        self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == '__main__':
    unittest.main()
