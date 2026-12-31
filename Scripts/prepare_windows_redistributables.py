#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Cache the Microsoft installers verified for Ready's compatibility tests."""

import argparse
import json
from pathlib import Path

from wine_addons import download_locked_asset

LOCK = Path(__file__).with_name("windows_redistributables.lock.json")


def main():
    packages = json.loads(LOCK.read_text())["packages"]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cache", type=Path, required=True, help="directory outside the application bundle")
    parser.add_argument("packages", nargs="*", metavar="PACKAGE", help=", ".join(packages))
    args = parser.parse_args()
    unknown = set(args.packages) - packages.keys()
    if unknown:
        parser.error("Unknown package: " + ", ".join(sorted(unknown)))
    for package in args.packages or packages:
        path = download_locked_asset(packages[package], args.cache, f"{package}.exe")
        print(path)


if __name__ == "__main__":
    main()
