#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Take the debug information out of an app's Linux and Windows files.

Only data for debuggers goes. Function names stay, so a crash can still be read. Each result is compared with its
original: whatever a loader maps must be the same, byte for byte, at the same place, or the original stays.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

# Where the app keeps files that are not for macOS.
FOLDERS = ("Contents/Resources/Engine", "Contents/Resources/ReadySupport/LinuxWine")
# NVIDIA allows only unmodified files (Docs/NVIDIA_DRIVER.md).
UNMODIFIED = ("Contents/Resources/Engine/linux/nvidia", "Contents/Resources/Engine/windows/ngx")
SMALLEST = 16 * 1024
ALLOCATED, NO_BITS, LOADED = 2, 8, 1


def file_digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def strip_tool():
    places = [os.environ.get("READY_LLVM"), "/opt/homebrew/opt/llvm/bin", "/opt/homebrew/opt/llvm@19/bin"]
    for tool in [*(Path(p) / "llvm-strip" for p in places if p), shutil.which("llvm-strip")]:
        if tool and Path(tool).is_file():
            return str(tool)
    raise FileNotFoundError("llvm-strip reduces the size of the app. Run brew install llvm, or pass --development "
                            "to keep the debug information.")


class Image:
    """The parts of an ELF or PE file that matter here."""

    def __init__(self, path):
        self.file = path.open("rb")
        self.size = path.stat().st_size
        self.debug = 0       # bytes that only a debugger reads
        self.header = None   # what must not change besides the mapped bytes
        self.mapped = []     # (offset, size) of what a loader maps
        head = self.read(0, 64)
        if head[:7] == b"\x7fELF\x02\x01\x01":
            self.elf(head)
        elif head[:2] == b"MZ" and len(head) == 64:
            self.pe(struct.unpack_from("<I", head, 60)[0])

    def read(self, offset, size):
        self.file.seek(offset)
        return self.file.read(size)

    def elf(self, head):
        programs, sections = struct.unpack_from("<QQ", head, 32)
        entry, count, width, number = struct.unpack_from("<HHHH", head, 54)
        # The table of sections moves: its place and length are not mapped content.
        self.header = head[:40] + head[48:58], self.read(programs, entry * count)
        self.moves = (40, 48), (58, 64)
        for at in range(0, entry * count, entry):
            kind, _, offset, _, _, size = struct.unpack_from("<IIQQQQ", self.header[1], at)
            if kind == LOADED:
                self.mapped.append((offset, size))
        table = self.read(sections, width * number) if sections else b""
        names = [struct.unpack_from("<IIQQQQ", table, at) for at in range(0, len(table), width)]
        if not names:
            return
        index = struct.unpack_from("<H", head, 62)[0]
        strings = self.read(names[index][4], names[index][5])
        for name, kind, flags, _, _, size in names:
            if kind != NO_BITS and not flags & ALLOCATED and strings[name:].startswith((b".debug", b".zdebug")):
                self.debug += size

    def pe(self, start):
        head = self.read(start, 24)
        if len(head) != 24 or head[:4] != b"PE\0\0":
            return
        count = struct.unpack_from("<H", head, 6)[0]
        symbols, number, optional = struct.unpack_from("<IIH", head, 12)
        fields = bytearray(self.read(start + 24, optional))
        fields[56:60] = fields[64:68] = bytes(4)    # SizeOfImage and CheckSum
        fields[8:12] = bytes(4)                     # SizeOfInitializedData counts the debug sections
        table = self.read(start + 24 + optional, 40 * count)
        strings = symbols + 18 * number
        kept = []
        for at in range(0, len(table), 40):
            name = table[at:at + 8].rstrip(b"\0")
            size, offset = struct.unpack_from("<II", table, at + 16)
            if symbols and name[:1] == b"/" and name[1:].isdigit():
                name = self.read(strings + int(name[1:]), 32).split(b"\0")[0]
            if name.startswith(b".debug"):
                self.debug += size
            else:
                kept.append((name, table[at + 8:at + 24], table[at + 36:at + 40]))
                self.mapped.append((offset, size))
        # The first bytes hold the mark by which Wine knows its own libraries.
        self.header = self.read(0, start), head[4:6] + head[20:24], bytes(fields), kept
        self.moves = ()

    def same(self, other):
        if self.header is None or self.header != other.header or self.mapped != other.mapped:
            return False
        for offset, size in self.mapped:
            for at in range(offset, offset + size, 1 << 24):
                length = min(1 << 24, offset + size - at)
                parts = [bytearray(image.read(at, length)) for image in (self, other)]
                if at == 0:
                    for part in parts:
                        for first, last in self.moves:
                            part[first:last] = bytes(last - first)
                if parts[0] != parts[1] or len(parts[0]) != length:
                    return False
        return True

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.file.close()


def digests(app):
    """Files that a receipt names by digest are checked at startup and stay as they are."""
    found = set()
    for path in app.rglob("*.json"):
        if path.is_file() and not path.is_symlink() and path.stat().st_size < 1 << 24:
            found.update(re.findall(rb"\b[0-9a-f]{64}\b", path.read_bytes()))
    return {value.decode() for value in found}


def strip_file(tool, path, named, work):
    """The bytes saved, or None when the original has to stay."""
    with Image(path) as original:
        if original.debug < SMALLEST:
            return 0
        if file_digest(path) in named:
            return None
        with tempfile.TemporaryDirectory(dir=work) as temporary:
            result = Path(temporary) / path.name
            if subprocess.run([tool, "--strip-debug", "-o", result, path], capture_output=True).returncode:
                return None
            with Image(result) as stripped:
                if stripped.debug or not original.same(stripped):
                    return None
            saved = original.size - result.stat().st_size
            shutil.copystat(path, result)
            os.replace(result, path)
            return saved


def lighten(app):
    """Strip an unsigned app in place. Returns the bytes saved and the files left as they were."""
    tool = strip_tool()
    files = []
    for folder in FOLDERS:
        for path in sorted((app / folder).rglob("*")):
            if path.is_file() and not path.is_symlink() and not any(path.is_relative_to(app / item) for item in UNMODIFIED):
                files.append(path)
    named = digests(app)
    with ThreadPoolExecutor(max(2, (os.cpu_count() or 4) - 2)) as pool:
        results = list(pool.map(lambda path: strip_file(tool, path, named, app.parent), files))
    kept = [path.relative_to(app).as_posix() for path, saved in zip(files, results) if saved is None]
    return sum(saved or 0 for saved in results), kept


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("app", type=Path, help="an app that is not signed yet, or that you sign again")
    saved, kept = lighten(parser.parse_args().app.resolve(strict=True))
    print(json.dumps({"savedMB": round(saved / 1048576), "kept": kept}, indent=2))


if __name__ == "__main__":
    main()
