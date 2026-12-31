#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise offline selector replacement and Finder's interpreter selection."""
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
import uuid

import store_steam_tools as tools

ROOT = Path(__file__).resolve().parents[1]
SWIFT = r'''
import Foundation
import LauncherCore
let root = URL(fileURLWithPath: CommandLine.arguments[1])
let project = URL(fileURLWithPath: CommandLine.arguments[2])
let selected = try StoreToolsLocation.resolve(stateRoot: root, runtimeRoot: root, environment: [:])
let cmd = try StoreToolsLocation.supervisorCommand(tools: selected, project: project)
print(cmd[0])
'''


class StoreToolsTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.state = Path(work.name).resolve()
        self.parent = self.state / 'Components/StoreBridge'
        self.parent.parent.mkdir(mode=0o700)
        self.parent.mkdir(mode=0o700)
        self.selector = self.parent / 'selected.json'
        self.version = self.state / 'local tools'
        self.version.mkdir(mode=0o700)
        python = self.version / 'venv/bin/python'
        python.parent.mkdir(parents=True)
        python.write_bytes(b'fixture')
        python.chmod(0o700)
        files = tools.inventory(self.version)
        tools.write_new(self.version / 'manifest.json', {
            'kind': 'ready-local-steam-tools-v1', 'schema': 1, 'files': files,
            'payloadFingerprintSHA256': tools.identity(files), 'localOnly': True,
            'binaryDistributionApproved': False, 'externalReadOnlyDependencies': {},
        })
        self.previous = {'schema': 1, 'kind': 'ready-store-tools-location-v1',
                         'toolsRoot': '/Volumes/' + uuid.uuid4().hex + '/tools', 'manifestSHA256': '0' * 64}
        tools.write_new(self.selector, self.previous)

    def test_explicit_recovery_preserves_offline_pointer(self):
        with self.assertRaises(FileNotFoundError):
            tools.select_user(self.version, self.state)
        record = tools.select_user(self.version, self.state, replace_offline_volume=True)
        self.assertEqual(json.loads(Path(record['historyRecord']).read_text())['previousSelector'], self.previous)
        self.assertEqual(tools.user_layout(self.state)[-1]['toolsRoot'], str(self.version))
        with self.assertRaises(FileNotFoundError):
            tools.rollback_user(Path(record['historyRecord']), self.state)
        self.assertEqual(tools.user_layout(self.state)[-1], record['selected'])

    def test_tampered_destination_rejected(self):
        (self.version / 'venv/bin/python').write_bytes(b'changed')
        with self.assertRaises(ValueError):
            tools.select_user(self.version, self.state, replace_offline_volume=True)
        self.assertEqual(json.loads(self.selector.read_text()), self.previous)

    def test_missing_local_directory_is_not_an_offline_volume(self):
        self.previous['toolsRoot'] = str(self.state / 'gone')
        tools.atomic_private_record(self.selector, self.previous)
        with self.assertRaises(FileNotFoundError):
            tools.select_user(self.version, self.state, replace_offline_volume=True)

    def test_swift_command_uses_selected_interpreter(self):
        tools.select_user(self.version, self.state, replace_offline_volume=True)
        subprocess.run(['swift', 'build', '--product', 'LauncherCore'], cwd=ROOT, check=True)
        output = Path(subprocess.check_output(['swift', 'build', '--show-bin-path'], cwd=ROOT, text=True).strip())
        modules = output if (output / 'LauncherCore.swiftmodule').exists() else output / 'Modules'
        source = self.state / 'check.swift'
        source.write_text(SWIFT)
        binary = self.state / 'check'
        subprocess.run(['swiftc', '-I', modules, source, output / 'libLauncherCore.a',
                        '-framework', 'IOKit', '-framework', 'Security', '-o', binary], check=True)
        result = subprocess.check_output([binary, self.state, ROOT], text=True, env={'PATH': '/usr/bin:/bin'})
        self.assertEqual(result.strip(), str(self.version / 'venv/bin/python'))


if __name__ == '__main__':
    unittest.main()
