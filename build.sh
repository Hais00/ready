#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
exec "${READY_BUILD_PYTHON:-python3}" "$root/Scripts/build_ready.py" "$@"
