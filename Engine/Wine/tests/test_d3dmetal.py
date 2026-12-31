#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Ready's side of Apple's D3DMetal, without any of Apple's files: the window table, the suspended threads and the
errors in macOS code (patches 0018, 0019 and 0021), and how the launcher switches a prefix to a toolkit and back
(patch 0020).

Draws in a window of its own on the Mac's GPU; never starts an external one."""

import argparse
import filecmp
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
REPLACED = ["d3d11", "d3d12", "dxgi"]


def compile_tests(tools, work):
    source, toolkit = HERE / "d3dmetal-toolkit.c", work / "toolkit"
    windows, unix = toolkit / "wine/aarch64-windows", toolkit / "wine/aarch64-unix"
    for folder in (windows, unix, toolkit / "external"):
        folder.mkdir(parents=True)

    def pe(triple, *arguments):
        subprocess.run([tools / f"{triple}-w64-mingw32-clang", "-O2", *arguments], check=True)

    def dylib(source, output, *arguments):
        subprocess.run(["clang", "-O2", "-dynamiclib", *arguments, source, "-o", output], check=True)

    pe("arm64ec", HERE / "d3dmetal.c", "-o", work / "d3dmetal.exe", "-luser32")
    dylib(HERE / "d3dmetal.c", work / "d3dmetal.so", "-x", "objective-c", "-fobjc-arc", "-undefined", "dynamic_lookup",
          "-framework", "AppKit", "-framework", "Metal", "-framework", "QuartzCore")
    for triple in ("x86_64", "i686"):
        pe(triple, source, "-o", work / f"{triple}.exe")
    dylib(source, toolkit / "external/libd3dshared.dylib")
    # nvidia's name and one of Wine's own: the first must stay out, the second must come back afterwards.
    for name in [*REPLACED, "nvngx", "d3d10"]:
        dll = windows / f"{name}.dll"
        pe("arm64ec", "-shared", "-DTOOLKIT_LIBRARY", source, "-o", dll)
        with dll.open("r+b") as file:   # as winebuild --builtin
            file.seek(64)
            file.write(b"Wine builtin DLL\0".ljust(32, b"\0"))
        (unix / f"{name}.so").symlink_to("../../external/libd3dshared.dylib")
    return toolkit


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", type=Path, required=True, help="ReadyEngine.app")
    parser.add_argument("--prefix", type=Path, required=True, help="a Wine prefix of the test's own, already created")
    parser.add_argument("--tools", type=Path, required=True, help="llvm-mingw's bin folder")
    args = parser.parse_args()
    contents, system = args.app / "Contents", args.prefix / "drive_c/windows/system32"
    engine = contents / "Resources/Engine"
    base = {name: os.environ[name] for name in ("PATH", "HOME", "USER", "TMPDIR") if name in os.environ}
    base.update(WINEPREFIX=str(args.prefix), WINEDEBUG="-all", READY_WINE_GPU="0", READY_WINE_SCREEN="off", READY_WINE_BACKGROUND="1")

    with tempfile.TemporaryDirectory(prefix="ready-d3dmetal-") as folder:
        work = Path(folder)
        toolkit = compile_tests(args.tools, work)

        def run(program, *arguments, **environment):
            # Files, not pipes: Wine's services keep them open after the program has ended.
            with (work / "output").open("w+") as output, (work / "errors").open("w+", errors="replace") as errors:
                status = subprocess.run([contents / "MacOS/ReadyEngine", "--wine", program, *arguments], env=base | environment,
                                        stdin=subprocess.DEVNULL, stdout=output, stderr=errors, timeout=30).returncode
                output.seek(0)
                errors.seek(0)
                return status, output.read(), errors.read()

        def libraries(program, **environment):
            _, output, errors = run(work / program, "d3d12", "dxgi", "d3d11", "d3d9", "d3d10core", **environment)
            found = dict(line.split(" ", 2)[1:] for line in output.splitlines() if line.startswith("LIBRARY"))
            assert len(found) == 5, output + errors[-2000:]
            return found

        def restored():
            assert not (args.prefix / "ready-d3dmetal.txt").exists()
            for name in [*REPLACED, "d3d10core"]:
                project = "vkd3d-proton" if name == "d3d12" else "dxvk"
                assert filecmp.cmp(engine / f"windows/{project}/arm64ec/{name}.dll", system / f"{name}.dll", False), name
            assert filecmp.cmp(engine / "wine/lib/wine/aarch64-windows/d3d10.dll", system / "d3d10.dll", False)

        selected = {"READY_D3DMETAL_DIR": str(toolkit)}
        try:
            # One Unix library behind the three: it counts 1, 2, 3.
            found = libraries("x86_64.exe", **selected)
            assert found == {"d3d12": "toolkit 1", "dxgi": "toolkit 2", "d3d11": "toolkit 3", "d3d9": "other", "d3d10core": "wine"}, found
            assert "nvngx.dll" not in (args.prefix / "ready-d3dmetal.txt").read_text()
            assert set(libraries("i686.exe", **selected).values()) == {"other"}
            # DXVK's Direct3D 10 core belongs to DXVK's Direct3D 11: only 32-bit programs have both.
            print("toolkit: 64-bit Direct3D 11 and 12 from it, 32-bit and Direct3D 9 not", flush=True)
            assert set(libraries("x86_64.exe").values()) == {"other"}
            restored()
            assert set(libraries("x86_64.exe", READY_D3DMETAL_DIR=str(work / "missing")).values()) == {"other"}
            restored()
            print("other renderer, or a toolkit that is not there: the prefix is as before", flush=True)
            # A list that cannot be written, first with no toolkit in the prefix and then with one.
            blocked = args.prefix / "ready-d3dmetal.txt.new"
            for earlier in (False, True):
                if earlier:
                    libraries("x86_64.exe", **selected)
                blocked.mkdir()
                try:
                    assert set(libraries("x86_64.exe", **selected).values()) == {"other"}
                    restored()
                finally:
                    blocked.rmdir()
            print("no list, no toolkit: the prefix is as before", flush=True)
            status, output, errors = run(work / "d3dmetal.exe", work / "d3dmetal.so", "120")
            print(output.strip())
            assert status == 0 and "RESULT PASSED" in output, output + errors.replace("\0", "")[-2000:]
            for kind in ("fault", "abort"):
                status, _, errors = run(work / "d3dmetal.exe", work / "d3dmetal.so", kind)   # or the time limit
                assert status not in (0, 2), (kind, status, errors.replace("\0", "")[-2000:])
                print(f"{kind} in macOS code: the program ends, status {status & 0xffffffff:#x}", flush=True)
        finally:
            subprocess.run([engine / "wine/bin/wineserver", "-k"], env=base, timeout=30, capture_output=True)
    print("d3dmetal: ok")


if __name__ == "__main__":
    main()
