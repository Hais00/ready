#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the path formats read by the offline component installers."""
import json
from pathlib import Path
import tempfile
import unittest

from ready_runtime_document import load_runtime_document


class RuntimePaths(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.base = Path(work.name).resolve()
        self.contents = self.base / 'Moved Ready.app/Contents'
        self.engine = self.contents / 'Resources/Engine'
        self.owner = self.contents / 'MacOS/ReadyEngine'
        self.loader = self.contents / 'MacOS/ready-wine'
        self.server = self.engine / 'wine/bin/wineserver'
        self.ui = self.contents / 'Frameworks/libReadyLauncherUI.dylib'
        for file in (self.owner, self.server, self.ui):
            file.parent.mkdir(parents=True, exist_ok=True)
            file.touch(mode=0o700)
        self.loader.symlink_to(self.owner.name)
        self.manifest = self.engine / 'derivation-manifest.json'
        self.manifest.write_text('{"kind":"ready-resident-engine"}')
        self.config = self.engine / 'runtime.json'
        self.document = dict(pathFormat='ready-app-relative-v1', graphicsPolicy='ready-engine-v1',
                             wine='MacOS/ready-wine', wineServer='Resources/Engine/wine/bin/wineserver',
                             engineDLLs={'entry': 'Frameworks/libReadyLauncherUI.dylib'},
                             provenance={'wine': 'original-path'})
        self.config.write_text(json.dumps(self.document))

    def test_resident(self):
        resolved = load_runtime_document(self.config)
        self.assertEqual(resolved['wine'], str(self.owner))
        self.assertEqual(resolved['wineServer'], str(self.server))
        self.assertEqual(resolved['engineDLLs']['entry'], str(self.ui))
        self.assertEqual(resolved['provenance'], self.document['provenance'])
        self.assertEqual(json.loads(self.config.read_text()), self.document)

    def test_wrong_entry(self):
        for changes in (dict(wine='MacOS/ReadyEngine'), dict(wineServer='MacOS/ready-wine'),
                        dict(graphicsPolicy='other'), dict(engineDLLs={'entry': '../outside'}),
                        dict(pathFormat='future-version')):
            self.config.write_text(json.dumps({**self.document, **changes}))
            with self.assertRaises(ValueError):
                load_runtime_document(self.config)

    def test_wrong_bundle(self):
        copied = self.base / 'runtime.json'
        copied.write_bytes(self.config.read_bytes())
        with self.assertRaises(ValueError):
            load_runtime_document(copied)
        self.manifest.write_text('{"kind":"other-engine"}')
        with self.assertRaises(ValueError):
            load_runtime_document(self.config)

    def test_escaped_link(self):
        outside = self.base / 'outside'
        outside.touch(mode=0o700)
        self.loader.unlink()
        self.loader.symlink_to(outside)
        with self.assertRaises(ValueError):
            load_runtime_document(self.config)
        self.loader.unlink()
        self.loader.symlink_to(self.owner.name)
        self.server.unlink()
        self.server.symlink_to(outside)
        with self.assertRaises(ValueError):
            load_runtime_document(self.config)

    def test_nonresident(self):
        self.config.write_text(json.dumps({'wine': str(self.owner)}))
        self.assertEqual(load_runtime_document(self.config)['wine'], str(self.owner))
        self.config.write_text(json.dumps({'pathFormat': 'runtime-relative-v1', 'wineServer': 'wine/bin/wineserver'}))
        self.assertEqual(load_runtime_document(self.config)['wineServer'], str(self.server))
        self.config.write_text('{"wine":"unversioned/relative"}')
        with self.assertRaises(ValueError):
            load_runtime_document(self.config)


if __name__ == '__main__':
    unittest.main()
