# SPDX-License-Identifier: MIT
"""The one way the engine's recipes download an archive. The caller checks its sha256."""
import subprocess


def download(url, path):
    """Write URL to PATH, complete or not at all. Waits when a server asks for it, and gives up on a stalled one."""
    path.parent.mkdir(parents=True, exist_ok=True)
    partial = path.with_name(path.name + '.partial')
    print(f'downloading {url}', flush=True)
    result = subprocess.run(['curl', '--fail', '--location', '--silent', '--show-error', '--connect-timeout', '30',
                             '--speed-limit', '1000', '--speed-time', '60', '--retry', '6', '--output', partial, url])
    if result.returncode:
        partial.unlink(missing_ok=True)
        raise SystemExit(f'Could not download {url}. Try again later, or put the file at {path}')
    partial.replace(path)
