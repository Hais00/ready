# SPDX-License-Identifier: GPL-3.0-only
"""Ready save transactions around the pinned GPL Legendary Epic client."""
import ctypes
import hashlib
import json
import logging
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unicodedata
import uuid
import zlib
from datetime import datetime, timedelta, timezone
from urllib.parse import urlsplit


MAX_BYTES = 512 * 1024 * 1024
MAX_FILES = 4096
MAX_MANIFEST = 8 * 1024 * 1024
TIME_FORMAT = "%Y.%m.%d-%H.%M.%S"
MANIFEST_NAME = re.compile(r"[0-9]{4}(?:\.[0-9]{2}){2}-(?:[0-9]{2}\.){2}[0-9]{2}\.manifest")


class CloudFailure(Exception):
    pass


def fail(code):
    raise CloudFailure(code)


def execute(request):
    from backend import stop_child, supervised
    from bridge import BridgeError
    from install_lock import private_directory
    from runtime_paths import tools_root
    from state_paths import state_root

    options = request["options"]
    credentials = request.get("credentials", {})
    account = options.get("account")
    game = options.get("gameID")
    profile = str(uuid.UUID(request["profileID"]))
    if not isinstance(account, str) or not re.fullmatch(r"[a-fA-F0-9]{32}", account):
        raise BridgeError("cloud_account_changed", "Invalid Epic account")
    if credentials.get("account_id", credentials.get("accountId")) != account:
        raise BridgeError("cloud_account_changed", "Epic account changed")
    if not isinstance(game, str) or not re.fullmatch(r"[a-zA-Z0-9_-]{1,128}", game):
        raise BridgeError("invalid_game_id", "Invalid Epic title")
    if options.get("platform") not in {"windows", "macOS"}:
        raise BridgeError("invalid_platform", "Invalid Epic game edition")
    interpreter = tools_root() / "venv/bin/python"
    if not interpreter.is_file():
        raise BridgeError("backend_missing", "Install Legendary in the Ready store tools")
    base = state_root().resolve()
    backup = None
    if request["operation"] == "epic_cloud_apply":
        backup_root = base
        for component in ("Backups", "EpicCloud", profile, account.lower(), game):
            backup_root = private_directory(backup_root / component)
        backup = str(backup_root / str(uuid.uuid4()))
    with tempfile.TemporaryDirectory(prefix="ready-epic-cloud-", dir=os.getenv("READY_STORE_SECRET_PARENT")) as work:
        env = {key: value for key, value in os.environ.items()
               if not key.startswith(("DYLD_", "READY_", "LEGENDARY_", "PYTHON"))}
        env.update(HOME=work, XDG_CONFIG_HOME=work, XDG_CACHE_HOME=work, TMPDIR=work, PYTHONDONTWRITEBYTECODE="1")
        payload = dict(options=options, credentials=credentials, operation=request["operation"], work=work,
                       backup=backup, stateRoot=str(base))
        child = subprocess.Popen([str(interpreter), str(Path(__file__).resolve())], stdin=subprocess.PIPE,
                                 stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env, cwd=work,
                                 start_new_session=not supervised())
        try:
            output, _ = child.communicate(json.dumps(payload).encode(), timeout=180)
            result = json.loads(output)
            if child.returncode or not isinstance(result, dict):
                raise ValueError()
        except subprocess.TimeoutExpired:
            raise BridgeError("timeout", "Epic Cloud transfer timed out") from None
        except (OSError, ValueError):
            raise BridgeError("cloud_transfer_failed", "Epic Cloud helper did not finish") from None
        finally:
            stop_child(child)
    if "error" in result:
        raise BridgeError(result["error"], "Epic Cloud operation failed")
    return {"cloud": result}


def relative_name(name):
    if not isinstance(name, str) or not name or "\\" in name or ":" in name or any(ord(c) < 32 for c in name):
        fail("cloud_unsafe_path")
    if len(name.encode()) > 1024 or any(part in {"", ".", ".."} for part in name.split("/")):
        fail("cloud_unsafe_path")
    return name


def add_entry(entries, seen, name, size, digest):
    name = relative_name(name)
    if type(size) is not int or size < 0 or len(digest) != 20:
        fail("cloud_integrity")
    key = unicodedata.normalize("NFC", name).casefold()
    if key in seen or len(entries) >= MAX_FILES:
        fail("cloud_unsafe_path")
    seen.add(key)
    entries[name] = (size, digest.hex())


def fingerprint(entries):
    if not entries:
        return None
    return hashlib.sha256(json.dumps(sorted(entries.items()), separators=(",", ":"), ensure_ascii=True).encode()).hexdigest()


def manifest_entries(manifest, eligible):
    entries, seen = {}, set()
    for item in manifest.file_manifest_list.elements:
        if item.symlink_target:
            fail("cloud_unsafe_path")
        name = relative_name(item.filename.replace("\\", "/"))
        if eligible(name):
            add_entry(entries, seen, name, item.file_size, item.hash)
    if sum(item[0] for item in entries.values()) > MAX_BYTES:
        fail("cloud_file_too_large")
    return entries


def signature(info):
    return (info.st_dev, info.st_ino, info.st_mode, info.st_uid, info.st_size, info.st_mtime_ns, info.st_ctime_ns)


def file_metadata(path, target=None, *, max_size=MAX_BYTES):
    if path.parent.resolve() != path.parent:
        fail("cloud_unsafe_path")
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    with os.fdopen(fd, "rb") as stream:
        start = os.fstat(stream.fileno())
        if not stat.S_ISREG(start.st_mode) or start.st_uid != os.getuid() or start.st_size > max_size:
            fail("cloud_unsafe_path")
        h = hashlib.sha1()
        count = 0
        result = target.open("xb") if target else None
        try:
            while block := stream.read(128 * 1024):
                count += len(block)
                if count > start.st_size:
                    fail("cloud_version_changed")
                h.update(block)
                if result:
                    result.write(block)
        finally:
            if result:
                result.close()
        if (count != start.st_size or signature(start) != signature(os.fstat(stream.fileno()))
                or signature(start) != signature(path.lstat())):
            fail("cloud_version_changed")
        if target:
            target.chmod(start.st_mode & 0o777)
        return count, h.digest(), signature(start)


def scan(root, eligible, *, clone=None):
    root_info = root.lstat()
    if not stat.S_ISDIR(root_info.st_mode) or root_info.st_uid != os.getuid() or root.resolve() != root:
        fail("cloud_unsafe_path")
    entries, stamps, seen = {}, {}, set()
    total = walked = 0
    def rejected(error):
        raise error
    for folder, dirs, names in os.walk(root, followlinks=False, onerror=rejected):
        folder = Path(folder)
        for name in dirs + names:
            walked += 1
            if walked > MAX_FILES:
                fail("cloud_file_too_large")
            source = folder / name
            relative = relative_name(source.relative_to(root).as_posix())
            info = source.lstat()
            if stat.S_ISDIR(info.st_mode):
                if info.st_uid != os.getuid():
                    fail("cloud_unsafe_path")
                stamps[relative] = signature(info)
                if clone:
                    (clone / relative).mkdir()
                continue
            if not stat.S_ISREG(info.st_mode):
                fail("cloud_unsafe_path")
            selected = eligible(relative)
            if not selected and not clone:
                continue
            if info.st_size + total > MAX_BYTES:
                fail("cloud_file_too_large")
            size, digest, mark = file_metadata(source, clone / relative if clone else None, max_size=MAX_BYTES-total)
            stamps[relative] = mark
            total += size
            if selected:
                add_entry(entries, seen, relative, size, digest)
    if signature(root_info) != signature(root.lstat()):
        fail("cloud_version_changed")
    return entries, stamps, signature(root_info)


def exchange(left, right):
    # macOS renamex_np(RENAME_SWAP) publishes the verified directory as one
    # transaction. Both names survive until Ready verifies the displaced tree.
    swap = ctypes.CDLL(None, use_errno=True).renamex_np
    swap.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint]
    swap.restype = ctypes.c_int
    if swap(os.fsencode(left), os.fsencode(right), 2) != 0:
        fail("cloud_local_file")


def durable_tree(root):
    for folder, _, names in os.walk(root, topdown=False):
        paths = [Path(folder) / name for name in names]
        paths.append(Path(folder))
        for path in paths:
            fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
            try:
                os.fsync(fd)
            finally:
                os.close(fd)
    fd = os.open(root.parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def install_local(root, destination, expected_local, cloud, eligible, backup, verify_remote):
    stage = Path(tempfile.mkdtemp(prefix=".ready-epic-cloud-", dir=root.parent))
    swapped = False
    try:
        local, stamps, root_signature = scan(root, eligible, clone=stage)
        if fingerprint(local) != expected_local:
            fail("cloud_version_changed")
        if local:
            backup.mkdir()
            for name in local:
                item = backup / name
                item.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(stage / name, item)
            durable_tree(backup)
        for name in local:
            (stage / name).unlink()
        for name in cloud:
            item = stage / name
            item.parent.mkdir(parents=True, exist_ok=True)
            with item.open("xb") as target, (destination / name).open("rb") as source:
                shutil.copyfileobj(source, target)
        final, _, _ = scan(stage, eligible)
        if final != cloud:
            fail("cloud_integrity")
        stage.chmod(root.lstat().st_mode & 0o777)
        durable_tree(stage)
        _, published_stamps, published_root = scan(stage, lambda _: True)
        verify_remote()
        if scan(root, lambda _: True)[1:] != (stamps, root_signature):
            fail("cloud_version_changed")
        exchange(stage, root)
        swapped = True
        try:
            _, displaced_stamps, displaced_root = scan(stage, lambda _: True)
            original_unchanged = displaced_stamps == stamps and displaced_root[:-1] == root_signature[:-1]
        except (OSError, CloudFailure):
            original_unchanged = False
        if not original_unchanged:
            # Swap back when the published tree is still ours. Otherwise the
            # displaced directory must survive alongside the new live tree.
            _, active_stamps, active_root = scan(root, lambda _: True)
            if active_stamps == published_stamps and active_root[:-1] == published_root[:-1]:
                exchange(stage, root)
                swapped = False
            fail("cloud_version_changed")
        shutil.rmtree(stage)
    finally:
        if not swapped:
            shutil.rmtree(stage, ignore_errors=True)


def read_link(session, url, limit, data=None):
    parsed = urlsplit(url)
    if (parsed.scheme != "https" or not parsed.hostname or "." not in parsed.hostname
            or parsed.port not in {None, 443} or parsed.username or parsed.password or parsed.fragment):
        fail("cloud_invalid_response")
    method = "GET" if data is None else "PUT"
    with session.request(method, url, data=data, timeout=15, allow_redirects=False, stream=True) as response:
        if response.status_code not in ({200} if data is None else {200, 201, 204}):
            fail("cloud_transfer_failed")
        result = bytearray()
        if data is None:
            for chunk in response.iter_content(64 * 1024):
                result.extend(chunk)
                if len(result) > limit:
                    fail("cloud_file_too_large")
        return bytes(result)


class EpicCloud:
    def __init__(self, api, app, account, folders, eligible):
        self.api = api
        self.app = app
        self.account = account
        self.folders = folders
        self.eligible = eligible

    def scoped_names(self, files):
        names = {}
        for key in files:
            parts = key.split("/", 3)
            if len(parts) == 4 and parts[1:3] == [self.account, self.app]:
                if parts[-1] in names:
                    fail("cloud_invalid_response")
                names[parts[-1]] = key
        return names

    def latest(self):
        from legendary.models.manifest import Manifest
        files = self.api.get_user_cloud_saves(self.app, manifests=True)["files"]
        candidates = {name: key for name, key in self.scoped_names(files).items()
                      if name.startswith("manifests/") and MANIFEST_NAME.fullmatch(name.removeprefix("manifests/"))}
        if not candidates:
            if files:
                fail("cloud_invalid_response")
            return None, None, {}
        def revision_order(name):
            item = files[candidates[name]]
            timestamp = item.get("lastModified")
            if timestamp:
                date = datetime.fromisoformat(timestamp.replace("Z", "+00:00"))
                if date.tzinfo is None:
                    date = date.replace(tzinfo=timezone.utc)
            else:
                date = datetime.strptime(PurePosixPath(name).stem, TIME_FORMAT).replace(tzinfo=timezone.utc)
            return date, name
        key = candidates[max(candidates, key=revision_order)]
        data = read_link(self.api.unauth_session, files[key]["readLink"], MAX_MANIFEST)
        if len(data) < 41:
            fail("cloud_integrity")
        magic, header, length, packed_size, digest, stored = struct.unpack_from("<IIII20sB", data)
        if (magic != Manifest.header_magic or not 41 <= header <= len(data) or length > MAX_MANIFEST
                or packed_size != len(data) - header or stored & ~1):
            fail("cloud_integrity")
        if stored:
            z = zlib.decompressobj()
            payload = z.decompress(data[header:], MAX_MANIFEST + 1)
            if not z.eof or z.unused_data or len(payload) > MAX_MANIFEST:
                fail("cloud_integrity")
        else:
            payload = data[header:]
        if length != len(payload) or hashlib.sha1(payload).digest() != digest:
            fail("cloud_integrity")
        manifest = Manifest.read_all(data)
        return (key, hashlib.sha256(data).hexdigest()), manifest, manifest_entries(manifest, self.eligible)

    def download(self, manifest, entries, destination, work):
        from legendary.models.chunk import Chunk
        if manifest is None or not entries:
            return
        selected = [item for item in manifest.file_manifest_list.elements if item.filename.replace("\\", "/") in entries]
        used = {part.guid_num for item in selected for part in item.chunk_parts}
        infos = {item.guid_num: item for item in manifest.chunk_data_list.elements if item.guid_num in used}
        if used != infos.keys() or sum(item.window_size for item in infos.values()) > MAX_BYTES * 2:
            fail("cloud_integrity")
        chunks = work / ("chunks-" + uuid.uuid4().hex)
        chunks.mkdir()
        metadata = list(infos.values())
        for index in range(0, len(metadata), 64):
            group = metadata[index:index + 64]
            files = self.api.get_user_cloud_saves(self.app, filenames=[ci.path for ci in group])["files"]
            names = self.scoped_names(files)
            for ci in group:
                data = read_link(self.api.unauth_session, files[names.get(ci.path, ci.path)]["readLink"], 8 * 1024 * 1024)
                item = Chunk.read_buffer(data)
                packed = data[item.header_size:]
                if item.encrypted or item.guid_num != ci.guid_num or item.uncompressed_size > 8 * 1024 * 1024:
                    fail("cloud_integrity")
                if item.compressed:
                    z = zlib.decompressobj()
                    unpacked = z.decompress(packed, item.uncompressed_size + 1)
                    if not z.eof or z.unused_data:
                        fail("cloud_integrity")
                else:
                    unpacked = packed
                if len(unpacked) != item.uncompressed_size or hashlib.sha1(unpacked).digest() != ci.sha_hash:
                    fail("cloud_integrity")
                (chunks / str(ci.guid_num)).write_bytes(unpacked)
        destination.mkdir()
        for item in selected:
            name = item.filename.replace("\\", "/")
            path = destination / name
            path.parent.mkdir(parents=True, exist_ok=True)
            with path.open("xb") as output:
                for part in item.chunk_parts:
                    chunk_size = (chunks / str(part.guid_num)).stat().st_size
                    if part.offset > chunk_size or part.size > chunk_size - part.offset:
                        fail("cloud_integrity")
                    with (chunks / str(part.guid_num)).open("rb") as source:
                        source.seek(part.offset)
                        block = source.read(part.size)
                    if len(block) != part.size:
                        fail("cloud_integrity")
                    output.write(block)
            size, digest, _ = file_metadata(path)
            if entries[name] != (size, digest.hex()):
                fail("cloud_integrity")
        shutil.rmtree(chunks)

    def upload(self, snapshot, expected_revision):
        from legendary.utils.savegame_helper import SaveGameHelper
        now = datetime.now(timezone.utc).replace(microsecond=0)
        if expected_revision:
            name = PurePosixPath(expected_revision[0]).stem
            recent = datetime.strptime(name, TIME_FORMAT).replace(tzinfo=timezone.utc)
            if recent > now + timedelta(minutes=5):
                fail("cloud_version_changed")
            now = max(now, recent + timedelta(seconds=1))
        files = SaveGameHelper().package_savegame(str(snapshot), self.app, self.account, *self.folders, manifest_dt=now)
        try:
            manifests = [name for name in files if name.startswith("manifests/")]
            if len(manifests) != 1:
                fail("cloud_integrity")
            for batch in (list(name for name in files if name not in manifests), manifests):
                for index in range(0, len(batch), 64):
                    if batch is manifests and self.latest()[0] != expected_revision:
                        fail("cloud_version_changed")
                    names = batch[index:index + 64]
                    urls = self.api.create_game_cloud_saves(self.app, names)["files"]
                    scoped = self.scoped_names(urls)
                    for name in names:
                        read_link(self.api.unauth_session, urls[scoped.get(name, name)]["writeLink"], 0, data=files[name].read())
        finally:
            for stream in files.values():
                stream.close()


def sync(data, service, root, eligible):
    options = data["options"]
    revision, manifest, cloud = service.latest()
    local, _, _ = scan(root, eligible)
    snapshot = {"local": fingerprint(local), "remote": fingerprint(cloud), "revision": list(revision) if revision else None}
    if data["operation"] == "epic_cloud_check":
        return {"status": "ready", **snapshot}
    if options.get("snapshot") != snapshot:
        fail("cloud_version_changed")
    action = options.get("action")
    work = Path(data["work"])
    backup = Path(data["backup"])
    def verify_remote():
        if service.latest()[0] != revision:
            fail("cloud_version_changed")
    if action == "download" and cloud:
        download = work / "download"
        service.download(manifest, cloud, download, work)
        install_local(root, download, snapshot["local"], cloud, eligible, backup, verify_remote)
        return {"status": "synced", "digest": snapshot["remote"]}
    if action == "upload" and local:
        source = work / "upload"
        source.mkdir()
        for name, metadata in local.items():
            target = source / name
            target.parent.mkdir(parents=True, exist_ok=True)
            size, digest, _ = file_metadata(root / name, target, max_size=metadata[0])
            if metadata != (size, digest.hex()):
                fail("cloud_version_changed")
        if manifest:
            previous = manifest_entries(manifest, lambda _: True)
            if previous:
                service.download(manifest, previous, backup, work)
                durable_tree(backup)
        verify_remote()
        if scan(root, eligible)[0] != local:
            fail("cloud_version_changed")
        service.upload(source, revision)
        if service.latest()[2] != local:
            fail("cloud_upload_unconfirmed")
        return {"status": "synced", "digest": snapshot["local"]}
    fail("cloud_invalid_response")


def worker(data):
    from legendary.api.egs import EPCAPI
    from legendary.utils.savegame_helper import _filename_matches
    options = data["options"]
    app, account = options["gameID"], options["account"]
    root = Path(options["directory"])
    home = Path(data["stateRoot"])
    if not root.is_absolute() or root == root.parent or root.resolve(strict=True) != root or root in home.parents or root == home:
        fail("cloud_unsafe_path")
    api = EPCAPI(timeout=15)
    api.session.trust_env = False
    api.unauth_session.trust_env = False
    auth = api.resume_session({"access_token": data["credentials"]["access_token"]})
    if auth.get("account_id", auth.get("accountId")) != account:
        fail("cloud_account_changed")
    platform = "Mac" if options["platform"] == "macOS" else "Windows"
    asset = next((entry for entry in api.get_game_assets(platform=platform) if entry["appName"] == app), None)
    if asset is None:
        return {"status": "unsupported"}
    meta = api.get_game_info(asset["namespace"], asset["catalogItemId"]) or {}
    attrs = meta.get("customAttributes", {})
    attribute = lambda key: attrs.get(key, {}).get("value", "")
    folders = (attribute("CloudSaveFolder"), attribute("CloudSaveFolder_MAC"))
    if not folders[platform == "Mac"]:
        return {"status": "unsupported"}
    patterns = lambda key: [part.strip().replace("\\", "/") for part in attribute(key).split(",") if part.strip()]
    includes, excludes = patterns("CloudIncludeList"), patterns("CloudExcludeList")
    def eligible(name):
        leaf = name.rsplit("/", 1)[-1]
        return (leaf != ".DS_Store" and not leaf.startswith("._")
                and (not includes or _filename_matches(name, includes)) and not _filename_matches(name, excludes))
    return sync(data, EpicCloud(api, app, account, folders, eligible), root, eligible)


if __name__ == "__main__":
    os.umask(0o077)
    logging.disable(logging.CRITICAL)
    try:
        payload = sys.stdin.buffer.read(65_537)
        if len(payload) > 65_536:
            fail("invalid_request")
        result = worker(json.loads(payload))
    except CloudFailure as error:
        result = {"error": str(error)}
    except Exception:
        result = {"error": "cloud_transfer_failed"}
    print(json.dumps(result, separators=(",", ":")))
