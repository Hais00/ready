#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""When a ReadySteam component counts as built from the sources at hand. Compiles nothing."""
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import stage_ready_steam  # noqa: E402

recipe = stage_ready_steam.recipe()
SOURCES = recipe.HERE


class ReadySteamBuild(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.root)
        self.sources = self.root / "sources"
        for name in recipe.SOURCES:
            place = self.sources / name
            real = SOURCES / name
            if real.is_dir():
                place.mkdir(parents=True)
                (place / "first.cpp").write_text(name)
            else:
                place.parent.mkdir(parents=True, exist_ok=True)
                place.write_text(name)
        for patch in (mock.patch.object(recipe, "HERE", self.sources), mock.patch.object(stage_ready_steam, "recipe", lambda: recipe)):
            patch.start()
            self.addCleanup(patch.stop)
        self.built, self.folder = self.root / "work", self.root / "product"
        (self.built / "ReadySteam.framework/Versions/A").mkdir(parents=True)
        (self.built / "ReadySteam.framework/Versions/A/ReadySteam").write_text("one")
        (self.built / "ReadySteam.framework/ReadySteam").symlink_to("Versions/A/ReadySteam")
        (self.built / "ReadySteamHost").write_text("host")

    def publish(self):
        recipe.publish(self.built, self.folder, "darwin-arm64", recipe.digest())

    def current(self):
        return recipe.is_current(self.folder)

    def test_every_source_counts_and_nothing_else(self):
        self.assertTrue(all((SOURCES / name).exists() for name in recipe.SOURCES))
        self.publish()
        self.assertTrue(self.current())
        for name in recipe.SOURCES:
            place = self.sources / name
            file = place / "first.cpp" if place.is_dir() else place
            before = file.read_text()
            file.write_text("changed")
            self.assertFalse(self.current(), name)
            file.write_text(before)
            self.assertTrue(self.current(), name)
        added = self.sources / "src/deep/added.hpp"
        added.parent.mkdir()
        added.write_text("")
        self.assertFalse(self.current(), "a new file")
        added.rename(added.with_name("renamed.hpp"))
        renamed = recipe.digest()
        added.with_name("renamed.hpp").rename(added)
        self.assertNotEqual(recipe.digest(), renamed, "a name")
        added.unlink()
        for name in ("Tests/Unit/new.cpp", "Docs/new.md", "Bindings/Swift/new.swift", "Tools/__pycache__/x.pyc", "src/.DS_Store"):
            (self.sources / name).parent.mkdir(parents=True, exist_ok=True)
            (self.sources / name).write_text("no product is made of this")
        self.assertTrue(self.current())

    def test_a_product_without_a_receipt_or_a_part_is_not_current(self):
        self.assertFalse(self.current(), "nothing there")
        self.publish()
        (self.folder / "ReadySteamHost").unlink()
        self.assertFalse(self.current())
        self.publish()
        (self.folder / recipe.RECEIPT).write_text("{")
        self.assertFalse(self.current())
        (self.folder / recipe.RECEIPT).unlink()
        self.assertFalse(self.current(), "a build from before the receipts")

    def test_publish_replaces_the_product_and_keeps_its_links(self):
        self.publish()
        (self.built / "ReadySteam.framework/Versions/A/ReadySteam").write_text("two")
        self.publish()
        binary = self.folder / "ReadySteam.framework/ReadySteam"
        self.assertTrue(binary.is_symlink())
        self.assertEqual(binary.read_text(), "two")
        self.assertEqual(sorted(path.name for path in self.folder.iterdir()), ["ReadySteam.framework", "ReadySteamHost", recipe.RECEIPT])
        # An interrupted copy leaves no receipt behind.
        (self.built / "ReadySteamHost").unlink()
        with self.assertRaises(FileNotFoundError):
            self.publish()
        self.assertFalse(self.current())

    def test_an_app_gets_no_component_of_other_sources(self):
        worker = self.root / "windows/ReadySteamHost.exe"
        worker.parent.mkdir()
        worker.write_bytes(b"MZ")
        (self.folder / "ReadySteam.framework").mkdir(parents=True)
        (self.folder / "ReadySteam.framework/ReadySteam").write_text("framework")
        with mock.patch.object(stage_ready_steam, "FRAMEWORK", self.folder / "ReadySteam.framework"), \
                mock.patch.dict(os.environ, READY_STEAM_WINDOWS_HOST=str(worker.resolve())):
            with self.assertRaisesRegex(ValueError, "not a build of these ReadySteam sources.*windows-x64"):
                stage_ready_steam.windows_worker()
            receipt = worker.parent / recipe.RECEIPT
            receipt.write_text(json.dumps(dict(preset="windows-x64", sources=recipe.digest())))
            self.assertEqual(stage_ready_steam.windows_worker(), worker.resolve())
            receipt.write_text(json.dumps(dict(preset="windows-x64", sources="0" * 64)))
            with self.assertRaises(ValueError):
                stage_ready_steam.windows_worker()

    def test_the_build_runs_only_for_changed_sources(self):
        with mock.patch.object(stage_ready_steam.subprocess, "run") as run, mock.patch.object(stage_ready_steam, "STEAM_DIR", self.folder):
            stage_ready_steam.prepare_ready_steam()
            self.assertEqual(run.call_args.args[0], [sys.executable, stage_ready_steam.RECIPE])
            run.reset_mock()
            recipe.publish(self.built, self.folder, "darwin-arm64", recipe.digest())
            stage_ready_steam.prepare_ready_steam()
            run.assert_not_called()


if __name__ == "__main__":
    unittest.main()
