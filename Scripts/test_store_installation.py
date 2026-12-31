#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Drive the durable install queue with inert Steam and Epic download engines."""
import contextlib
from datetime import datetime, timezone
import hashlib
import io
import json
import os
from pathlib import Path
import plistlib
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
import uuid


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'StoreBridge'))
TEST_ROOT = tempfile.TemporaryDirectory(prefix='ready-store-install-')
os.environ['READY_DATA_ROOT'] = str(Path(TEST_ROOT.name).resolve() / 'state')
import backend
from bridge import BridgeError, StoreAdapter
import ready_downloads as queue
from steam_install_plan import preflight
from size_plan import epic_plan
from epic_resume import verified_files
from ready_installation import file_digest
from types import SimpleNamespace


def variable(number):
    encoded = bytearray()
    while number >= 128:
        encoded.append((number & 127) | 128)
        number >>= 7
    encoded.append(number)
    return bytes(encoded)


def wire(field, value):
    if isinstance(value, bytes):
        return variable((field << 3) | 2) + variable(len(value)) + value
    return variable(field << 3) + variable(value)


def pe():
    return b'MZ' + bytes(58) + struct.pack('<I', 64) + b'PE\x00\x00' + struct.pack('<H', 0x8664)


def mac():
    return struct.pack('<IIIIIIII', 0xfeedfacf, 0x0100000c, 0, 2, 0, 0, 0, 0)


def steam_manifest(depot, manifest, content):
    files = b''.join(wire(1, wire(1, name.encode()) + wire(2, len(data)) + wire(5, hashlib.sha1(data).digest()))
                     for name, data in content.items())
    sections = [(0x71f617d0, files), (0x1f4812be, wire(1, depot) + wire(2, manifest)), (0x1b81b817, b'')]
    return b''.join(struct.pack('<II', magic, len(data)) + data for magic, data in sections) + struct.pack('<I', 0x32c415ab)


def storage(root, target, store, game, platform, profile, size):
    directory = Path(os.environ['READY_DATA_ROOT']) / 'Storage'
    directory.mkdir(exist_ok=True, mode=0o700)
    lock = directory / 'registry.lock'
    lock.touch(mode=0o600)
    library_id, installed_id, reservation = (str(uuid.uuid4()) for _ in range(3))
    mark = root.stat()
    queue.atomic(directory / 'libraries.json', {
        'schema': 1, 'kind': 'ready-game-storage-v1',
        'libraries': [{'id': library_id, 'rootPath': str(root), 'rootFileID': mark.st_ino,
                       'deviceID': mark.st_dev, 'isRemoved': False}],
        'installations': [{'id': installed_id, 'libraryID': library_id, 'relativePath': target.name,
                           'store': store, 'gameID': game, 'platform': platform}],
        'reservations': [{'id': reservation, 'installationID': installed_id, 'libraryID': library_id,
                          'ownerProfileID': profile, 'requestedBytes': size, 'remainingBytes': size}],
    })
    return reservation


def plan_for(store, game, platform, size):
    if store == 'epic':
        return {'store': store, 'gameID': game, 'platform': platform, 'source': 'legendary_manifest',
                'status': 'available', 'verified': True, 'installedBytes': size, 'downloadBytes': size}
    depots = [dict(DepotID=10, SourceAppID=int(game), ManifestID=22, DownloadBytes=size, InstalledBytes=size)]
    identity = dict(AppID=int(game), Platform=platform, Branch='public', Language='english', Architecture='64', depots=depots)
    digest = hashlib.sha256(json.dumps(identity, separators=(',', ':')).encode()).hexdigest()
    depots = [{key[0].lower()+key[1:]: value for key, value in depot.items()} for depot in depots]
    return dict(platform=platform, branch='public', language='english', architecture='64',
                verified=True, status='available', source='steam_pics', basis='selected_depot_payload_totals',
                installedBytes=size, downloadBytes=size, selectedDepotCount=1, selectedDepots=depots,
                fingerprint=digest, calculatedAt=datetime.now(timezone.utc).isoformat())


class StoreInstallationTests(unittest.TestCase):
    def test_remount_requires_matching_volume_and_directory(self):
        target = Path(TEST_ROOT.name).resolve() / str(uuid.uuid4())
        target.mkdir()
        volume = str(uuid.uuid4())
        st = target.stat()
        job = {'installationIdentity': [st.st_dev + 1, st.st_ino], 'installationVolumeUUID': volume}
        with patch.object(queue, 'volume_uuid_for_fd', return_value=volume):
            queue.verify_job_directory(job, target)
            with self.assertRaises(BridgeError):
                queue.verify_job_directory(dict(job, installationIdentity=[st.st_dev, st.st_ino + 1]), target)
        with patch.object(queue, 'volume_uuid_for_fd', return_value=str(uuid.uuid4())):
            with self.assertRaises(BridgeError):
                queue.verify_job_directory(job, target)
        with self.assertRaises(BridgeError):
            queue.verify_job_directory({'installationIdentity': job['installationIdentity']}, target)

    def test_steam_none_launch_type_is_an_unspecified_entry(self):
        from launch_resolver import resolve_installed_launch
        root = Path(TEST_ROOT.name).resolve() / str(uuid.uuid4())
        root.mkdir()
        (root / 'Launcher.exe').write_bytes(pe())
        options = dict(gameID='123', platform='windows', metadata={'launch': [
            dict(type='tool', executable='Unsupported.exe'), dict(type='none', executable='Launcher.exe')]})
        result = resolve_installed_launch(dict(store='steam', options=options), root, root, root)
        self.assertEqual(result['installedVariant']['executable'], str(root / 'Launcher.exe'))

    def test_digest_boundaries(self):
        data = bytes(range(251)) * 13000
        for algorithm in ("sha1", "sha256"):
            for size in (0, 1, 1048575, 1048576, 1048577, 3145739):
                with self.subTest(algorithm=algorithm, size=size):
                    contents = data[:size]
                    self.assertEqual(file_digest(io.BytesIO(contents), algorithm).digest(),
                                     hashlib.new(algorithm, contents).digest())

    def test_epic_launch_rejects_an_account_change_before_authorization(self):
        # A mismatch must fail before requesting either store entitlement.
        with self.assertRaisesRegex(BridgeError, 'Epic account changed'):
            StoreAdapter(None, 'epic').launch_info(
                {'account_id': 'a' * 32}, {'gameID': 'Demo', 'platform': 'windows', 'expectedAccount': 'b' * 32})

    def install(self, store, platform, *, ledger=True):
        root = Path(TEST_ROOT.name).resolve() / str(uuid.uuid4())
        root.mkdir()
        target = root / 'selected-installation'
        target.mkdir()
        profile = str(uuid.uuid4())
        game = '123' if store == 'steam' else 'EpicTitle'
        is_mac = platform == 'macOS'
        if is_mac:
            data = {'ReadyFixture.app/Contents/Info.plist': plistlib.dumps({
                'CFBundlePackageType': 'APPL', 'CFBundleExecutable': 'ReadyFixture'}),
                'ReadyFixture.app/Contents/MacOS/ReadyFixture': mac()}
            executable = 'ReadyFixture.app/Contents/MacOS/ReadyFixture'
            declared = '/ReadyFixture.app'
            # Steam fixture omits PICS launch entries and executable flags.
            launches = []
        else:
            data = {'Win64/Game.exe': pe(), 'Win64/Option.exe': pe(),
                    'Win64/easyanticheat_x64.dll': b'fixture', 'Win64/easyanticheat_x64.so': b'fixture'}
            executable = 'Win64/Game.exe'
            declared = '\\Win64\\Game.exe'
            launches = [{'executable': 'OnlyMac.app', 'oslist': 'macos', 'type': 'default'},
                        {'executable': 'Absent.exe', 'type': 'default'},
                        {'executable': 'Win64/Option.exe', 'type': 'option'},
                        {'executable': 'Win64/game.exe', 'type': 'default', 'oslist': 'windows',
                         'osarch': '64', 'workingdir': 'Win64', 'arguments': '-windowed'},
                        {'executable': 'Win64/Option.exe', 'type': 'tool'}]
        size = sum(map(len, data.values()))
        reservation = storage(root, target, store, game, platform, profile, size)
        plan = plan_for(store, game, platform, size)
        options = dict(gameID=game, platform=platform, variantID=f'{platform}-chosen', installDir=str(target),
                       expectedInstallPlan=plan, storageReservationID=reservation, metadata={'launch': launches})
        request = {'store': store, 'profileID': profile, 'options': options,
                   'credentials': {'username': 'fixture', 'refresh_token': 'fixture', 'account_id': 'fixture'}}
        prepared = queue.prepare(request)['job']
        self.assertEqual(prepared['state'], 'queued')
        self.assertEqual(prepared['variantID'], f'{platform}-chosen')
        self.assertEqual(prepared['plannedInstalledBytes'], size)
        self.assertEqual(queue.list_jobs(request)['jobs'][0]['state'], 'queued')

        def fake_engine(run, config, scratch):
            commands = ['from pathlib import Path', 'import json, zlib, hashlib, sys']
            for name, contents in data.items():
                path = target / name
                commands += [f'Path({str(path.parent)!r}).mkdir(parents=True, exist_ok=True)',
                             f'Path({str(path)!r}).write_bytes({contents!r})']
            if store == 'steam':
                manifest = steam_manifest(10, 22, data)
                cache = target / '.DepotDownloader'
                binary = cache / '10_22.manifest'
                map_data = wire(1, wire(1, 10) + wire(2, 22))
                commands += [f'Path({str(binary)!r}).write_bytes({manifest!r})',
                             f'Path({str(binary) + ".sha"!r}).write_bytes(hashlib.sha1({manifest!r}).digest())',
                             'enc=zlib.compressobj(wbits=-15)',
                             f'Path({str(cache / "depot.config")!r}).write_bytes(enc.compress({map_data!r})+enc.flush())']
                event = dict(kind='completed', totalBytes=size, completedBytes=size,
                             networkBytesReceived=size, manifests={'10': '22'})
                commands.append(f'print({("READY_DOWNLOAD_V1 " + json.dumps(event))!r})')
            elif ledger:
                path = scratch / 'legendary-config' / 'installed.json'
                item = {'app_name': game, 'install_path': str(target), 'platform': 'Mac' if is_mac else 'Windows',
                        'needs_verification': False, 'executable': declared, 'launch_parameters': '-from-manifest'}
                account_file = path.parent / 'user.json'
                refreshed = {'account_id': 'fixture', 'access_token': 'fixture-refresh', 'refresh_token': 'fixture'}
                commands += [f'Path({str(path.parent)!r}).mkdir()', f'Path({str(path)!r}).write_text({json.dumps({game:item})!r})',
                             f'Path({str(account_file)!r}).write_text({json.dumps(refreshed)!r})',
                             f'Path({str(account_file)!r}).chmod(0o600)']
                if is_mac:
                    commands.append(f'Path({str(target/executable)!r}).chmod(0o700)')
                commands.append('print(" - Downloaded: 0.01 MiB, Written: 0.01 MiB", file=sys.stderr)')
            return [sys.executable, '-c', '\n'.join(commands)], dict(os.environ), None, target

        run = {**request, 'options': {'jobID': prepared['jobID']}}
        with contextlib.redirect_stdout(io.StringIO()):
            completed = queue.run_job(run, engine_factory=fake_engine)['job']
        if not ledger:
            self.assertEqual(completed['state'], 'failed')
            self.assertEqual(completed['errorCode'], 'download_incomplete')
            return
        self.assertEqual(completed['state'], 'completed')
        self.assertFalse(completed['launchSelectionRequired'])
        self.assertTrue(Path(completed['installedVariant']['executable']).samefile(target / executable))
        self.assertEqual(completed['installedVariant']['platform'], platform)
        if not is_mac or store == 'epic':
            expected = '-windowed' if store == 'steam' else '-from-manifest'
            self.assertEqual(completed['installedVariant']['arguments'], [expected])
        if is_mac:
            self.assertTrue(os.access(target / executable, os.X_OK))
            self.assertNotIn('antiCheat', completed['installedVariant'])
        else:
            evidence = completed['installedVariant']['antiCheat']
            self.assertEqual(evidence['providers'], ['easyAntiCheat'])
            self.assertEqual(evidence['linuxX64Launcher'], executable)
            self.assertEqual(evidence['linuxX64LauncherSHA256'], hashlib.sha256(data[executable]).hexdigest())
        self.assertEqual(queue.status(run)['job']['installedVariant'], completed['installedVariant'])
        if store == 'epic':
            self.assertGreater(completed['networkBytesReceived'], 0)
            with self.assertRaisesRegex(BridgeError, 'registry binding'):
                preflight({**queue.load(profile, prepared['jobID'], store), 'platform': 'windows' if is_mac else 'macOS',
                           'expectedInstallPlan': None})

    def test_four_store_editions(self):
        for store in ('steam', 'epic'):
            for platform in ('windows', 'macOS'):
                with self.subTest(store=store, platform=platform):
                    self.install(store, platform)

    def test_epic_manifest_internal_name_can_differ_from_entitled_artifact(self):
        context = dict(store="epic", gameID="Sugar", platform="windows", variantKey="windows", language="en")
        payload = {
            "selection": {"appName": "Sugar", "platform": "windows", "source": "entitled_epic_artifact"},
            "manifest": {"app_name": "PublisherInternalBuild", "disk_size": 1024, "download_size": 512},
        }
        plan = epic_plan(payload, context)
        self.assertTrue(plan["verified"])
        self.assertEqual(plan["installedBytes"], 1024)
        for selection in ({"platform": "macOS"}, {"appName": "Unrelated"}, {"source": "unverified"}):
            with self.subTest(selection=selection):
                altered = {**payload, "selection": {**payload["selection"], **selection}}
                self.assertFalse(epic_plan(altered, context)["verified"])

    def test_epic_resume_credits_only_verified_original_files(self):
        target = Path(TEST_ROOT.name).resolve() / str(uuid.uuid4())
        target.mkdir()
        (target / "correct.bin").write_bytes(b"right")
        (target / "wrong.bin").write_bytes(b"other")
        (target / "alias.bin").symlink_to(target / "correct.bin")
        digest = hashlib.sha1(b"right").digest()
        entries = [SimpleNamespace(filename=name, sha_hash=digest, symlink_target="", file_size=5)
                   for name in ("correct.bin", "wrong.bin", "alias.bin", "../escape.bin")]
        verified, size = verified_files(target, entries)
        self.assertEqual(verified, [digest.hex() + ":correct.bin\n"])
        self.assertEqual(size, 5)

    def test_epic_exit_without_completed_ledger(self):
        self.install('epic', 'windows', ledger=False)

    def test_epic_launch_requests_ownership_before_exchange(self):
        facts = []
        class FakeHTTP:
            def bytes(self, url, method, headers, form, limit):
                facts.append('ownership')
                self.assert_token = method == 'POST' and limit == 65536 and form == {'nsCatalogItemId': 'ns:item'}
                return b'test-owner-token'

            def json(self, url, **kwargs):
                facts.append('exchange')
                return {'code': 'test-exchange'}

        http = FakeHTTP()
        args = StoreAdapter(http, 'epic').launch_info(
            {'account_id': 'account', 'access_token': 'fixture', 'displayName': 'Player'},
            {'gameID': 'Demo', 'platform': 'windows', 'metadata': {
                'namespace': 'ns', 'catalogItemId': 'item', 'requiresOwnershipToken': True}})
        self.assertTrue(http.assert_token)
        self.assertEqual(facts, ['ownership', 'exchange'])
        self.assertIn('-epicsandboxid=ns', args['arguments'])
        self.assertIn('-epicusername=Player', args['arguments'])
        self.assertIsNotNone(args['ownershipToken'])


if __name__ == '__main__':
    unittest.main()
