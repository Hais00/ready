#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the Epic transaction with real Legendary codecs and inert storage."""
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
from urllib.parse import quote, unquote, urlsplit
from types import SimpleNamespace


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "StoreBridge"))
import epic_cloud as cloud


ACCOUNT = "0123456789abcdef0123456789abcdef"
GAME = "Synthetic"


class Response:
    def __init__(self, value=None, status=200):
        self.value = value
        self.status_code = status

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False

    def iter_content(self, size):
        for offset in range(0, len(self.value), size):
            yield self.value[offset:offset + size]


class Storage:
    prefix = f"saves/{ACCOUNT}/{GAME}/"

    def __init__(self):
        self.files = {}
        self.writes = []
        self.timestamps = {}
        self.unauth_session = self
        self.corrupt_chunks = False

    def request(self, method, url, *, data, timeout, allow_redirects, stream):
        assert not allow_redirects and timeout and stream
        name = unquote(urlsplit(url).path.lstrip("/"))
        if method == "PUT":
            self.writes.append(name)
            self.files[name] = data
            self.timestamps[name] = f"2026-01-01T10:{len(self.writes):02}:00Z"
            return Response(status=200)
        if name not in self.files:
            return Response(status=404)
        data = self.files[name]
        if self.corrupt_chunks and not name.startswith("manifests/"):
            data = data[:-1] + bytes([data[-1] ^ 16])
        return Response(value=data)

    def get_user_cloud_saves(self, app, *, manifests=False, filenames=None):
        assert app == GAME
        names = [name for name in self.files if name.startswith("manifests/")] if manifests else filenames
        return {"files": {self.prefix + name: {"readLink": "https://cdn.example.com/" + quote(name),
                                              "lastModified": self.timestamps[name]} for name in names}}

    def create_game_cloud_saves(self, app, names):
        assert app == GAME
        return {"files": {name: {"writeLink": "https://cdn.example.com/" + quote(name)} for name in names}}


def managed(name):
    return name.endswith(".sav")


class EpicSyncTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="ready-epic-cloud-test-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.live = self.root / "game"
        self.live.mkdir()
        self.storage = Storage()
        self.epic = cloud.EpicCloud(self.storage, GAME, ACCOUNT, ("{appdata}/Game", ""), managed)

    def inspect(self):
        result = cloud.sync({"operation": "epic_cloud_check", "options": {}}, self.epic, self.live, managed)
        self.assertEqual(result.pop("status"), "ready")
        return result

    def apply(self, action, snapshot, label):
        work = self.root / ("work-" + label)
        work.mkdir()
        return cloud.sync({"operation": "epic_cloud_apply", "options": {"snapshot": snapshot, "action": action},
                           "work": str(work), "backup": str(self.root / label)}, self.epic, self.live, managed)

    def publish(self, payload):
        with tempfile.TemporaryDirectory(dir=self.root) as directory:
            source = Path(directory)
            for name, value in payload.items():
                dest = source / name
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes(value)
            self.epic.upload(source, self.epic.latest()[0])

    def test_roundtrip_and_backups(self):
        save = self.live / "player.sav"
        save.write_bytes(b"first local progress")
        (self.live / "settings.txt").write_bytes(b"exclude from cloud")
        first = self.inspect()
        self.assertIsNone(first["remote"])
        self.assertEqual(self.apply("upload", first, "first")["digest"], first["local"])
        self.assertTrue(self.storage.writes[-1].startswith("manifests/"))
        self.assertEqual(set(self.epic.latest()[2]), {"player.sav"})

        self.publish({"slots/world.sav": b"cloud progress"})
        conflict = self.inspect()
        self.assertEqual(self.apply("download", conflict, "local-backup")["digest"], conflict["remote"])
        self.assertEqual((self.root / "local-backup/player.sav").read_bytes(), b"first local progress")
        self.assertFalse(save.exists())
        self.assertEqual((self.live / "slots/world.sav").read_bytes(), b"cloud progress")
        self.assertEqual((self.live / "settings.txt").read_bytes(), b"exclude from cloud")

        (self.live / "slots/world.sav").write_bytes(b"new local progress")
        advanced = self.inspect()
        self.assertEqual(self.apply("upload", advanced, "cloud-backup")["digest"], advanced["local"])
        self.assertEqual((self.root / "cloud-backup/slots/world.sav").read_bytes(), b"cloud progress")
        self.assertEqual(self.inspect()["local"], self.inspect()["remote"])

    def test_stale_selection_and_corrupt_download(self):
        save = self.live / "player.sav"
        save.write_bytes(b"local")
        self.publish({"player.sav": b"remote"})
        outdated = self.inspect()
        self.publish({"player.sav": b"other device"})
        writes = len(self.storage.writes)
        with self.assertRaisesRegex(cloud.CloudFailure, "cloud_version_changed"):
            self.apply("upload", outdated, "stale")
        self.assertEqual(len(self.storage.writes), writes)

        self.storage.corrupt_chunks = True
        current = self.inspect()
        with self.assertRaises((cloud.CloudFailure, cloud.zlib.error)):
            self.apply("download", current, "corrupt")
        self.assertEqual(save.read_bytes(), b"local")
        self.assertFalse((self.root / "corrupt").exists())

    def test_concurrent_local_write_rolls_back_swap(self):
        save = self.live / "player.sav"
        save.write_bytes(b"local")
        self.publish({"player.sav": b"remote"})
        current = self.inspect()
        original_exchange = cloud.exchange
        exchanges = 0

        def race(left, right):
            nonlocal exchanges
            exchanges += 1
            if exchanges == 1:
                save.write_bytes(b"concurrent edit")
            return original_exchange(left, right)

        with patch.object(cloud, "exchange", race):
            with self.assertRaisesRegex(cloud.CloudFailure, "cloud_version_changed"):
                self.apply("download", current, "raced")
        self.assertEqual(exchanges, 2)
        self.assertEqual(save.read_bytes(), b"concurrent edit")
        self.assertEqual((self.root / "raced/player.sav").read_bytes(), b"local")

    def test_unsafe_local_names_are_rejected(self):
        (self.live / "copy.sav").symlink_to(self.root / "outside")
        with self.assertRaisesRegex(cloud.CloudFailure, "cloud_unsafe_path"):
            self.inspect()
        for name in ("../escape.sav", "/absolute.sav", "C:/file.sav", "a//b.sav"):
            with self.subTest(name=name), self.assertRaisesRegex(cloud.CloudFailure, "cloud_unsafe_path"):
                cloud.relative_name(name)

    def test_worker_selects_the_authorized_account_and_edition(self):
        sessions = SimpleNamespace(trust_env=True)
        client = SimpleNamespace(
            session=sessions, unauth_session=sessions,
            resume_session=lambda token: {"account_id": ACCOUNT},
            get_game_assets=lambda **kw: [{"appName": GAME, "namespace": "demo", "catalogItemId": "demo"}],
            get_game_info=lambda *args: {"customAttributes": {"CloudSaveFolder": {"value": "{userdir}/Game"}}},
            get_user_cloud_saves=self.storage.get_user_cloud_saves,
        )
        data = {"options": {"gameID": GAME, "account": ACCOUNT, "directory": str(self.live), "platform": "macOS"},
                "credentials": {"access_token": "fixture"}, "stateRoot": str(self.root / "ready"),
                "operation": "epic_cloud_check"}
        with patch("legendary.api.egs.EPCAPI", return_value=client):
            self.assertEqual(cloud.worker(data), {"status": "unsupported"})
            data["options"]["platform"] = "windows"
            self.assertEqual(cloud.worker(data), {"status": "ready", "local": None, "remote": None, "revision": None})
            data["options"]["account"] = "0" * 32
            with self.assertRaisesRegex(cloud.CloudFailure, "cloud_account_changed"):
                cloud.worker(data)


if __name__ == "__main__":
    unittest.main()
