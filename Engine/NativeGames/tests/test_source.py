#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Offline staging regression. Use --checkout with a local repository at the pinned revision."""
import argparse
import os
from pathlib import Path
import runpy
import tempfile


def check(checkout, work):
    os.environ["READY_METAL2VULKAN_SOURCE"] = str(checkout.resolve())
    builder = runpy.run_path(str(Path(__file__).resolve().parents[1] / "build.py"))
    stage = builder["stage_source"]
    digest = builder["staged_digest"]
    pin = builder["PIN"]
    work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=work) as private:
        cache = Path(private) / "build"
        source = stage(cache)
        tree = source.parent / "metal2vulkan"
        assert digest(tree) == pin["patchedExportSHA256"]
        wrapper = digest(source)
        library = source / "src/lib.rs"
        unchanged = library.stat()
        assert stage(cache) == source
        assert library.stat().st_mtime_ns == unchanged.st_mtime_ns

        # A stale export, removed module, or redirected file must disappear
        # without following the link or touching unrelated data.
        outside = Path(private) / "outside"
        outside.mkdir()
        sentinel = outside / "sentinel"
        sentinel.write_bytes(b"untouched")
        (tree / "crates/metal2vulkan-runtime/src/device.rs").write_bytes(b"changed")
        (source / "src/removed.rs").write_bytes(b"stale")
        library.unlink()
        library.symlink_to(sentinel)
        stage(cache)
        assert sentinel.read_bytes() == b"untouched"
        assert digest(tree) == pin["patchedExportSHA256"]
        assert digest(source) == wrapper

        source.rename(source.parent / "old-wrapper")
        source.symlink_to(outside, target_is_directory=True)
        stage(cache)
        assert digest(source) == wrapper and not source.is_symlink()
        assert list(outside.iterdir()) == [sentinel]

        # A bad pin must fail even with a matching upstream git tree.
        expected = pin["patchedExportSHA256"]
        pin["patchedExportSHA256"] = "0" * 64
        try:
            stage(cache)
        except ValueError as error:
            assert "export SHA256" in str(error)
        else:
            raise AssertionError("Mismatched export accepted")
        assert digest(tree) == expected
        print("Verified pinned export, clean reuse, cache repair, symlink isolation and bad digest rejection")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--checkout", type=Path, required=True)
    cli.add_argument("--work", type=Path, required=True)
    args = cli.parse_args()
    check(args.checkout, args.work)
