#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Builds Sensors.c and a fake GPU owner; no card, driver or Ready process is touched."""
import csv
import os
from pathlib import Path
import shutil
import signal
import stat
import subprocess
import tempfile
import time
import unittest

LAB = Path(__file__).resolve().parent


def telemetry_sources():
    override = os.environ.get("READY_TELEMETRY_SOURCES")
    candidates = (Path(override),) if override else (
        LAB / "Sources/ReadyTelemetry",
        LAB.parents[1] / "Sources/ReadyTelemetry",
    )
    for directory in candidates:
        if (directory / "ReadyTelemetry.c").is_file() and (directory / "include/ReadyTelemetry.h").is_file():
            return directory.resolve()
    raise FileNotFoundError("ReadyTelemetry sources missing. Check the lab or repository tree, or set READY_TELEMETRY_SOURCES.")

SENSORS = [
    "busy_pct", "memory_controller_pct", "core_mhz", "memory_mhz", "power_w", "power_instant_w",
    "power_limit_w", "temperature_c", "hotspot_c", "memory_c", "vram_used_mib", "vram_total_mib",
    "visible_vram_used_mib", "visible_vram_total_mib", "gtt_used_mib", "gtt_total_mib", "pcie_gen",
    "pcie_width", "pcie_host_to_gpu_mib_s", "pcie_gpu_to_host_mib_s",
]
COLUMNS = [
    "publish_uptime_ns", "previous_publish_uptime_ns", "read_uptime_ns", "read_wall_unix_ns", "device",
    "queries", "request_tagged", "supported", "valid", "retry",
] + SENSORS
PCIE = SENSORS[-2:]

# Publishes like ready_sensors_publish: everything before `request`, under the sequence lock.
OWNER = r'''
#include "ReadyTelemetry.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
int main(int argc, char **argv) {
    if (argc != 4) return 64;
    ReadyTelemetryShared *t = ready_telemetry_writer_open(argv[1]);
    if (!t) return 1;
    const unsigned vendor = (unsigned)strtoul(argv[2], NULL, 0);
    const int samples = atoi(argv[3]);
    for (int i = 0; i <= samples; ++i) {   /* 0: the capability scan, queries == 0 */
        const uint64_t mask = __atomic_load_n(&t->gpu_block.request, __ATOMIC_ACQUIRE) & READY_GPU_ALL;
        ReadyTelemetryGPUBlock b;
        memset(&b, 0, sizeof(b));
        b.schema = READY_GPU_CATALOG_V1;
        for (unsigned k = 0; k < READY_GPU_SENSOR_COUNT; ++k) b.values[k] = 7;
        b.values[READY_GPU_LOAD_PERCENT] = i % 101;
        b.values[READY_GPU_CORE_CLOCK_MHZ] = 1000 + i;
        b.values[READY_GPU_POWER_W] = 0;
        b.queries = (uint64_t)i;
        b.supported = b.valid = mask;
        ready_telemetry_gpu_begin(t);
        t->gpu_vendor = vendor;
        t->gpu_device = 0x687f;
        memcpy(&t->gpu_block, &b, offsetof(ReadyTelemetryGPUBlock, request));
        ready_telemetry_gpu_end(t, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        usleep(50000);
    }
    return 0;
}
'''


class SensorsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        telemetry = telemetry_sources()
        (LAB / "tmp/sensors-agent").mkdir(parents=True, exist_ok=True)
        cls.root = Path(tempfile.mkdtemp(dir=LAB / "tmp/sensors-agent")).resolve()
        cls.environment = dict(os.environ, TMPDIR=str(cls.root) + "/",
                               CLANG_MODULE_CACHE_PATH=str(cls.root / "modules"))
        (cls.root / "owner.c").write_text(OWNER)
        for source, name in ((LAB / "Sensors.c", "sensors"), (cls.root / "owner.c", "owner")):
            subprocess.run(["xcrun", "clang", "-O2", "-Wall", "-Wextra", "-Werror", "-I", telemetry / "include",
                            source, telemetry / "ReadyTelemetry.c", "-o", cls.root / name],
                           check=True, env=cls.environment, timeout=120)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.root)

    def folder(self, mode=0o700):
        path = Path(tempfile.mkdtemp(dir=self.root))
        path.chmod(mode)
        return path

    def sensors(self, *arguments):
        return subprocess.run([self.root / "sensors", *arguments], capture_output=True, text=True, timeout=30)

    def watch(self, path, *options, vendor="0x1002", samples=None):
        watcher = subprocess.Popen([self.root / "sensors", "watch", path, *options],
                                   stderr=subprocess.PIPE, text=True)
        self.addCleanup(lambda: (watcher.poll() is None and watcher.kill(), watcher.wait(), watcher.stderr.close()))
        self.assertIn("watching", watcher.stderr.readline())
        if samples is not None:
            subprocess.run([self.root / "owner", path / "owner.bin", vendor, str(samples)], check=True, timeout=60)
            time.sleep(0.1)
        if watcher.poll() is None:
            watcher.send_signal(signal.SIGTERM)
        return watcher.wait(timeout=10)

    def rows(self, path):
        with open(path / "amd.csv", newline="") as file:
            reader = csv.DictReader(file)
            rows = list(reader)
        self.assertEqual(reader.fieldnames, COLUMNS)
        return rows

    def check(self, options, empty):
        path = self.folder()
        self.assertEqual(self.sensors("init", path, *options).returncode, 0)
        self.assertEqual(self.watch(path, *options, samples=30), 0)
        for name in ("owner.bin", "amd.csv"):
            self.assertEqual(stat.S_IMODE((path / name).lstat().st_mode), 0o600)
        rows = self.rows(path)
        self.assertGreaterEqual(len(rows), 27)
        self.assertLessEqual(len(rows), 30)
        for column in ("publish_uptime_ns", "read_uptime_ns", "queries"):
            values = [int(row[column]) for row in rows]
            self.assertEqual(values, sorted(set(values)), column)
        for before, row in zip(rows, rows[1:]):
            # The previous block the watcher saw, not necessarily the previous one published.
            self.assertEqual(row["previous_publish_uptime_ns"], before["publish_uptime_ns"])
        for row in rows:
            query = int(row["queries"])
            self.assertGreater(query, 0)
            self.assertEqual(row["device"], "0x687f")
            self.assertEqual(float(row["busy_pct"]), query % 101)
            self.assertEqual(float(row["core_mhz"]), 1000 + query)
            self.assertEqual(row["power_w"], "0.000000")
            for name in SENSORS:
                self.assertEqual(row[name] == "", name in empty, name)

    def test_samples(self):
        self.check([], [])

    def test_without_pcie(self):
        self.check(["--no-pcie"], PCIE)

    def test_no_samples(self):
        path = self.folder()
        self.assertEqual(self.sensors("init", path).returncode, 0)
        self.assertEqual(self.watch(path), 2)
        self.assertEqual(self.rows(path), [])
        # The CSV of a run is never overwritten.
        self.assertEqual(self.sensors("watch", path).returncode, 1)

    def test_capability_scan_alone_is_no_sample(self):
        path = self.folder()
        self.assertEqual(self.sensors("init", path).returncode, 0)
        self.assertEqual(self.watch(path, samples=0), 2)

    def test_nvidia_samples(self):
        path = self.folder()
        self.assertEqual(self.sensors("init", path).returncode, 0)
        self.assertEqual(self.watch(path, vendor="0x10de", samples=5), 0)
        self.assertGreaterEqual(len(self.rows(path)), 3)

    def test_wrong_vendor_or_selection(self):
        for owner_options, options, vendor in (([], [], "0x8086"), ([], ["--no-pcie"], "0x1002")):
            path = self.folder()
            self.assertEqual(self.sensors("init", path, *owner_options).returncode, 0)
            self.assertEqual(self.watch(path, *options, vendor=vendor, samples=5), 1)
            self.assertEqual(self.rows(path), [])

    def test_directory_must_be_private(self):
        for mode in (0o750, 0o701, 0o755):
            path = self.folder(mode)
            self.assertEqual(self.sensors("init", path).returncode, 1)
            self.assertEqual(self.sensors("watch", path).returncode, 1)
            self.assertEqual(list(path.iterdir()), [])
        path = self.folder()
        link = self.root / "link"
        link.symlink_to(path)
        self.assertEqual(self.sensors("init", link).returncode, 1)
        self.assertEqual(self.sensors("init", self.root / "absent").returncode, 1)
        self.assertEqual(list(path.iterdir()), [])

    def test_never_overwrites_or_follows(self):
        path = self.folder()
        self.assertEqual(self.sensors("init", path).returncode, 0)
        before = (path / "owner.bin").stat()
        self.assertEqual(self.sensors("init", path).returncode, 1)
        self.assertEqual((path / "owner.bin").stat().st_mtime_ns, before.st_mtime_ns)
        other = self.folder()
        (other / "owner.bin").symlink_to(path / "target")
        self.assertEqual(self.sensors("init", other).returncode, 1)
        self.assertFalse((path / "target").exists())
        (path / "amd.csv").symlink_to(path / "target")
        self.assertEqual(self.sensors("watch", path).returncode, 1)
        self.assertFalse((path / "target").exists())

    def test_usage(self):
        for arguments in ((), ("init",), ("other", "/"), ("init", "/", "--pcie")):
            self.assertEqual(self.sensors(*arguments).returncode, 1, arguments)


if __name__ == "__main__":
    unittest.main()
