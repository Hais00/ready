#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The rules of Docs/NVIDIA_DRIVER.md on an invented payload: no NVIDIA file is needed."""
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock

import build_engine

nvidia = build_engine.distribution


class Distribution(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        root = Path(work.name).resolve()
        self.engine, self.driver = root / "Engine", root / "Engine/linux/nvidia"
        names = ("LICENSE", "lib/libEGL_nvidia.so.1.0", "firmware/nvidia/1.0/gsp.bin", "share/nvidia/profiles")
        for path in [self.driver / name for name in names] + [self.engine / "windows/ngx/nvngx.dll"]:
            self.write(path, path.name)
        for name in ("nvidia-1.0.ko", "nvidia-1.0-prop.ko"):
            self.write(self.driver / "modules" / name, name)
        for name in ("libdrm.so.2", "libdrm-LICENSE", *nvidia.STUBS):
            self.write(self.driver / "lib" / name, name)
        self.profile = self.engine / "linux-gpu-profile.conf"
        self.profile.write_text("nvidia.module=@/a.ko\nnvidia.proprietary.module=@/a-prop.ko\nnvidia.icd=@/b\n")
        # The hard link that a payload shares with the build.
        self.built = root / "built.conf"
        os.link(self.profile, self.built)
        lock = {"shipped": {name: nvidia.digest(self.driver / name) for name in names},
                "ngx": {"files": {"nvngx.dll": nvidia.digest(self.engine / "windows/ngx/nvngx.dll")}}}
        self.write(root / "NVIDIA/source.json", json.dumps(lock))
        patch = mock.patch.object(nvidia, "HERE", root / "NVIDIA")
        patch.start()
        self.addCleanup(patch.stop)

    @staticmethod
    def write(path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def test_prepare(self):
        with self.assertRaises(ValueError):
            nvidia.check(self.engine)
        built = self.built.read_text()
        for _ in range(2):
            nvidia.prepare(self.engine)
            nvidia.check(self.engine)
        self.assertEqual(self.profile.read_text(), "nvidia.module=@/a.ko\nnvidia.icd=@/b\n")
        self.assertEqual(self.built.read_text(), built)
        self.assertEqual([p.name for p in (self.driver / "modules").glob("*.ko")], ["nvidia-1.0.ko"])
        self.assertEqual((self.engine / "windows/ngx/LICENSE").read_text(), "LICENSE")

    def test_refusals(self):
        nvidia.prepare(self.engine)
        library, licence = self.driver / "lib/libEGL_nvidia.so.1.0", self.driver / "LICENSE"
        for change, reason in (
                (lambda: library.write_text("changed"), "not as NVIDIA published it"),
                (lambda: library.unlink(), "missing: "),
                (lambda: self.write(self.driver / "lib/libnvoptix.so.1", "x"), "not in source.json"),
                (lambda: self.write(self.driver / "modules/x-prop.ko", "x"), "may not be passed on"),
                (lambda: (self.engine / "windows/ngx/LICENSE").unlink(), "missing notice"),
                (lambda: licence.unlink(), "missing: linux/nvidia/LICENSE")):
            with self.subTest(reason):
                change()
                self.assertTrue(any(reason in line for line in nvidia.problems(self.engine)))

    def test_profile(self):
        self.assertNotIn("proprietary", build_engine.profile_text())


if __name__ == "__main__":
    unittest.main()
