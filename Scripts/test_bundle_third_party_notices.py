#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Verify release inventory selection without a real Homebrew installation."""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

from bundle_third_party_notices import deployed_libraries, sbom


class NoticeTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='Ready receipts ')
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()

    def test_selects_source_not_bottle(self):
        url = 'https://example.org/source.tar.gz'
        source = dict(name='example', SPDXID='SPDXRef-Archive-example-src',
                      versionInfo='1.0', downloadLocation=url,
                      checksums=[dict(algorithm='SHA256', checksumValue='a' * 64)])
        bottle = dict(source, SPDXID='SPDXRef-Bottle-example', downloadLocation='https://example.org/bottle')
        metadata = self.root / 'sbom.spdx.json'
        metadata.write_text(json.dumps(dict(packages=[bottle, source])))
        self.assertEqual(sbom(self.root, 'example'), ('1.0', url, 'a' * 64))
        for invalid in ([bottle], [source, source], [dict(source, checksums=[])]):
            metadata.write_text(json.dumps(dict(packages=invalid)))
            with self.assertRaises(ValueError):
                sbom(self.root, 'example')

    @unittest.skipUnless(sys.platform == 'darwin', 'requires Mach-O tools')
    def test_two_installed_versions(self):
        cellar = self.root / 'Cellar'
        contents = self.root / 'Ready.app' / 'Contents'
        bundle = contents / 'Frameworks' / 'libexample.dylib'
        bundle.parent.mkdir(parents=True)
        libraries = []
        for version in ('1', '2'):
            directory = cellar / 'example' / version / 'lib'
            directory.mkdir(parents=True)
            image = directory / ('libexample.' + version + '.dylib')
            subprocess.run(['clang', '-dynamiclib', '-x', 'c', '-', '-o', image],
                           input=f'int value(void) {{ return {version}; }}', text=True, check=True)
            (directory / bundle.name).symlink_to(image.name)
            # Frameworks can also contain a text header with the library name.
            (directory / 'Headers').mkdir()
            (directory / 'Headers' / bundle.name).write_text('header')
            libraries.append(image)
        for image in reversed(libraries):
            shutil.copyfile(image, bundle)
            subprocess.run(['codesign', '--force', '--sign', '-', bundle], check=True)
            self.assertEqual(deployed_libraries(contents, cellar),
                             {('example', image.parent.parent): ['Frameworks/libexample.dylib']})
        shutil.copyfile(libraries[0], libraries[1])
        with self.assertRaises(SystemExit):
            deployed_libraries(contents, cellar)
        for image in libraries:
            image.unlink()
        with self.assertRaises(SystemExit):
            deployed_libraries(contents, cellar)


if __name__ == '__main__':
    unittest.main()
