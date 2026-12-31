#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Query a trusted native Vulkan implementation from the provisioned 4 KiB layout."""

import argparse
from pathlib import Path
import subprocess
import tempfile

from test_host import OFFLINE_PROFILE
from test_owner import build_fixture


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('profile', 'vulkan', 'library'):
        parser.add_argument('--' + name, required=True, type=lambda s: Path(s).resolve(strict=True))
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='ready-caps-') as tmp:
        work = Path(tmp).resolve()
        binary = build_fixture(work, args.profile, fixture='vulkan_capabilities.c',
                               flags=('-isystem', args.vulkan / 'include'))
        env = dict(PATH='/usr/bin:/bin', TMPDIR=str(work) + '/', HOME=str(work))
        subprocess.run(['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, binary, args.library],
                       env=env, cwd=work, stdin=subprocess.DEVNULL, check=True, start_new_session=True)


if __name__ == '__main__':
    main()
