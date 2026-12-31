#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The runtime document says what the installed Wine can do, whatever this checkout contains."""
import json
from pathlib import Path
import tempfile
import unittest

import build_ready
from ready_runtime_document import load_runtime_document

BACKEND = b"\xcf\xfa\xed\xfe..shm:\0READY_INPUT_BUS\0.."
OLDER = b"\xcf\xfa\xed\xfe..SDL_INIT\0.."


class ControllerBus(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.engine = Path(work.name).resolve() / "Engine"

    def library(self, folder, contents):
        path = self.engine / folder / "lib/wine/aarch64-unix/winebus.so"
        path.parent.mkdir(parents=True)
        path.write_bytes(contents)

    def document(self):
        build_ready.write_engine_runtime(self.engine, "", "ready-in-process-engine", "ReadyEngine.app",
                                         controllers=build_ready.controller_bus(self.engine))
        return json.loads((self.engine / "runtime.json").read_text())

    def test_backend(self):
        self.library("wine", BACKEND)
        self.assertEqual(self.document()["controllerBus"], 1)
        self.assertEqual(load_runtime_document(self.engine / "runtime.json")["controllerBus"], 1)

    def test_older_engine(self):
        self.library("wine", OLDER)
        self.assertNotIn("controllerBus", self.document())

    def test_only_the_windows_side(self):
        # winebus.sys has the name of the variable too, but reads nothing by itself.
        path = self.engine / "wine/lib/wine/aarch64-windows/winebus.sys"
        path.parent.mkdir(parents=True)
        path.write_bytes(BACKEND)
        self.assertNotIn("controllerBus", self.document())

    def test_every_copy(self):
        self.library("wine", BACKEND)
        self.library("second/wine", BACKEND)
        self.assertEqual(build_ready.controller_bus(self.engine), 1)
        self.library("third/wine", OLDER)
        self.assertIsNone(build_ready.controller_bus(self.engine))

    def test_matches_the_protocol(self):
        header = (build_ready.ROOT / "Sources/ReadyInput/include/ready_input_protocol.h").read_text()
        self.assertIn(f"#define READY_INPUT_VERSION {build_ready.CONTROLLER_BUS_VERSION}u", header)


if __name__ == "__main__":
    unittest.main()
