#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Offline coverage of the PE receipt and the signed frontend inventory."""
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import unittest

from build_steam_wine_host import native_worker, native_worker_record


def pe(machine=0x8664, flags=0x22, magic=0x20B):
    # A minimal, non-executable header used solely for input validation.
    raw = bytearray(256)
    raw[:2] = b'MZ'
    struct.pack_into('<I', raw, 60, 128)
    struct.pack_into('<4sH', raw, 128, b'PE\0\0', machine)
    struct.pack_into('<HH', raw, 150, flags, magic)
    return bytes(raw)


class SteamWorkerTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()
        self.worker = self.root / 'Build/ReadySteamWineHost'
        self.image = self.worker / 'native/x86_64/ReadySteamHost.exe'
        self.receipt = self.image.with_name('worker.json')
        self.image.parent.mkdir(parents=True)
        self.image.write_bytes(pe())
        self.entry = native_worker_record(self.image)
        self.receipt.write_text(json.dumps(self.entry))
        self.inventory = self.root / 'frontend-package.json'
        self.rows = [{'path': file.relative_to(self.root).as_posix(), 'size': file.stat().st_size,
                      'sha256': hashlib.sha256(file.read_bytes()).hexdigest()} for file in (self.image, self.receipt)]
        self.inventory.write_text(json.dumps({'files': self.rows}))

    def test_complete_pair_and_classic_selection(self):
        self.assertEqual(native_worker(self.worker, 'x86_64'), self.image)
        self.assertIsNone(native_worker(self.worker, 'x86'))
        self.assertIsNone(native_worker(self.root / 'Classic', 'x86_64'))

    def test_wrong_abi_dll_and_truncation(self):
        for body in (pe(0x14C), pe(flags=0x2022), pe(magic=0x10B), b'MZ', pe()[:130], bytes(256)):
            self.image.write_bytes(body)
            with self.assertRaises(ValueError):
                native_worker_record(self.image)

    def test_image_receipt_and_inventory_are_independent_pins(self):
        self.image.write_bytes(pe() + b'modified')
        with self.assertRaises(ValueError):
            native_worker(self.worker, 'x86_64')
        self.receipt.write_text(json.dumps(native_worker_record(self.image)))
        with self.assertRaises(ValueError):
            native_worker(self.worker, 'x86_64')
        self.image.write_bytes(pe())
        self.receipt.write_text(json.dumps(self.entry))
        for rows in ([self.rows[0]], self.rows + [self.rows[1]], self.rows + [self.rows[0]]):
            self.inventory.write_text(json.dumps({'files': rows}))
            with self.assertRaises(ValueError):
                native_worker(self.worker, 'x86_64')

    def test_no_aliases_or_foreign_targets(self):
        for file in (self.image, self.receipt, self.inventory):
            target = self.root / 'outside'
            file.rename(target)
            file.symlink_to(target)
            with self.assertRaises(ValueError):
                native_worker(self.worker, 'x86_64')
            file.unlink()
            target.rename(file)
        for key, value in (('architecture', 'arm64'), ('protocol', 2), ('path', '../host/ReadySteamHost.dll')):
            self.receipt.write_text(json.dumps({**self.entry, key: value}))
            with self.assertRaises(ValueError):
                native_worker(self.worker, 'x86_64')


if __name__ == '__main__':
    unittest.main()
