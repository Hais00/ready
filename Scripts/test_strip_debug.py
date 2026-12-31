#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Scripts/strip_debug.py on files compiled here. Needs clang and lld from Homebrew."""
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest import mock

import strip_debug

CLANG = "/opt/homebrew/opt/llvm/bin/clang"
SOURCE = "".join(f"struct s{i} {{ int a, b[{i + 1}]; }} v{i} = {{ {i} }}; int ready_{i}(struct s{i} *p) {{ return p->b[{i}] * v{i}.a; }}\n"
                 for i in range(400))


class Strip(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(folder.cleanup)
        cls.inputs = Path(folder.name)
        source = cls.inputs / "a.c"
        source.write_text(SOURCE)
        for name, target, options in (("a.so", "aarch64-linux-gnu", ["-shared", "-fPIC"]),
                                      ("a.dll", "x86_64-w64-mingw32", ["-shared", "-Wl,--file-alignment=4096", "-Wl,--entry=ready_0"])):
            subprocess.run([CLANG, "--target=" + target, "-g", "-gdwarf-4", "-O1", "-nostdlib", "-fuse-ld=lld", *options,
                            source, "-o", cls.inputs / name], check=True)

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.app = Path(folder.name).resolve() / "Ready.app"

    def add(self, folder, name):
        path = self.app / folder / name
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(self.inputs / name, path)
        path.chmod(0o755)
        return path

    def test_only_debug_information_goes(self):
        paths = [self.add(strip_debug.FOLDERS[1], name) for name in ("a.so", "a.dll")]
        link = paths[0].with_name("link.so")
        link.symlink_to("a.so")
        saved, kept = strip_debug.lighten(self.app)
        self.assertEqual(kept, [])
        self.assertEqual(saved, sum((self.inputs / p.name).stat().st_size - p.stat().st_size for p in paths))
        self.assertTrue(link.is_symlink())
        for path in paths:
            with strip_debug.Image(self.inputs / path.name) as before, strip_debug.Image(path) as after:
                self.assertGreater(before.debug, strip_debug.SMALLEST)
                self.assertEqual(after.debug, 0)
                self.assertTrue(before.same(after))
            self.assertIn(b"ready_399", path.read_bytes())
            self.assertEqual(path.stat().st_mode & 0o777, 0o755)
        self.assertEqual(strip_debug.lighten(self.app), (0, []))

    def test_files_that_must_not_change(self):
        named = self.add(strip_debug.FOLDERS[1], "a.dll")
        nvidia = self.add(strip_debug.UNMODIFIED[0] + "/lib", "a.so")
        (self.app / "receipt.json").write_text(json.dumps({"sha256": strip_debug.file_digest(named)}))
        self.assertEqual(strip_debug.lighten(self.app), (0, [named.relative_to(self.app).as_posix()]))
        for path in (named, nvidia):
            self.assertEqual(path.read_bytes(), (self.inputs / path.name).read_bytes())

    def test_a_changed_program_is_refused(self):
        for name in ("a.so", "a.dll"):
            path = self.add(strip_debug.FOLDERS[0], name)
            with strip_debug.Image(path) as image:
                places = [offset + size // 2 for offset, size in image.mapped if size]
            for place in places:
                shutil.copy2(self.inputs / name, path)
                with path.open("r+b") as file:
                    file.seek(place)
                    byte = file.read(1)[0]
                    file.seek(place)
                    file.write(bytes([byte ^ 1]))
                with strip_debug.Image(self.inputs / name) as before, strip_debug.Image(path) as after:
                    self.assertFalse(before.same(after), (name, place))

    def test_a_tool_that_changes_the_program_leaves_the_original(self):
        path = self.add(strip_debug.FOLDERS[0], "a.so")
        with mock.patch.object(strip_debug.Image, "same", return_value=False):
            self.assertEqual(strip_debug.lighten(self.app), (0, [path.relative_to(self.app).as_posix()]))
        self.assertEqual(path.read_bytes(), (self.inputs / "a.so").read_bytes())


if __name__ == "__main__":
    unittest.main()
