#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Offline content checks. Never contacts a store or launches a program."""
from pathlib import Path
import hashlib
import sys
import tempfile
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'StoreBridge'))
from bridge import BridgeError
from epic_import import audit, verify_launcher, verify_build


def entry(name, content):
    return SimpleNamespace(filename=name, file_size=len(content), sha_hash=hashlib.sha1(content).digest(),
                           symlink_target='')


class ExternalEpic(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.exe = self.root / 'Launcher.exe'
        self.exe.write_bytes(b'boot')
        self.rows = [entry('Launcher.exe', b'boot'), entry('content.bin', b'data')]
        self.manifest = SimpleNamespace(file_manifest_list=SimpleNamespace(elements=self.rows))

    def test_manifest_build_label(self):
        asset = SimpleNamespace(app_name='StoreName', build_version='v2')
        self.manifest.meta = SimpleNamespace(app_name='BuildPipeline', build_id='id', build_version='v2')
        verify_build(asset, self.manifest)
        for key, value in [('app_name', ''), ('build_id', ''), ('build_version', 'v1')]:
            before = getattr(self.manifest.meta, key)
            setattr(self.manifest.meta, key, value)
            with self.assertRaises(BridgeError):
                verify_build(asset, self.manifest)
            setattr(self.manifest.meta, key, before)

    def test_partial_and_changed(self):
        for content in [None, b'fail', b'a']:
            if content:
                (self.root / 'content.bin').write_bytes(content)
            data = audit(self.root, self.manifest)
            self.assertEqual((data['missingFiles'], data['missingBytes'], data['verifiedBytes']), (1, 4, 4))
            self.assertEqual(data['missingPaths'], ['content.bin'])
        (self.root / 'content.bin').write_bytes(b'data')
        self.assertEqual(audit(self.root, self.manifest)['verifiedBytes'], 8)
        selected = dict(architecture='x86_64', executable=str(self.exe))
        self.assertEqual(verify_launcher(self.root, self.manifest, selected), hashlib.sha256(b'boot').hexdigest())
        self.exe.write_bytes(b'swap')
        with self.assertRaises(BridgeError):
            verify_launcher(self.root, self.manifest, selected)

    def test_alias_escape_and_collision(self):
        (self.root / 'content.bin').symlink_to(self.exe)
        self.assertEqual(audit(self.root, self.manifest)['missingFiles'], 1)
        for name in ['../Launcher.exe', '/Launcher.exe', 'LAUNCHER.EXE']:
            self.rows[1] = entry(name, b'boot')
            with self.assertRaises(BridgeError):
                audit(self.root, self.manifest)


if __name__ == '__main__':
    unittest.main()
