#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Assemble the isolated MSE adapters without npm, a CDN or runtime imports."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent


def read(package, filename):
    with tarfile.open(package, 'r:gz') as archive:
        entry = archive.getmember('package/' + filename)
        if not entry.isfile() or not 0 < entry.size <= 2 << 20:
            raise ValueError(f'Unexpected file in {package}: {filename}')
        return archive.extractfile(entry).read().decode('utf-8')


def dependencies(output):
    pins = json.loads((HERE / 'source.json').read_text())
    archives = {}
    for name, spec in pins.items():
        url = spec['url']
        package = output / url.split('/')[-1]
        if not package.exists():
            with tempfile.TemporaryDirectory(dir=output) as temp:
                part = Path(temp) / 'archive'
                subprocess.run(['curl', '--fail', '--location', '--retry', '2', '--proto', '=https',
                                '--proto-redir', '=https', url, '-o', part], check=True)
                if hashlib.sha256(part.read_bytes()).hexdigest() != spec['sha256']:
                    raise ValueError(f'Unexpected download for {name}')
                part.replace(package)
        if hashlib.sha256(package.read_bytes()).hexdigest() != spec['sha256']:
            raise ValueError(f'Unexpected digest for {package}')
        archives[name] = package
    return archives


def notices(archives):
    blocks = []
    for name, path in archives.items():
        metadata = json.loads(read(path, 'package.json'))
        assert metadata['name'] == name
        blocks.extend([f"{name} {metadata['version']} ({metadata['license']})", read(path, 'LICENSE').strip('\n')])
    return '\n'.join(line.rstrip() for line in '\n\n'.join(blocks).splitlines()) + '\n'


def build(output):
    output.mkdir(parents=True, exist_ok=True)
    deps = dependencies(output)
    if notices(deps) != (HERE / 'notices.txt').read_text():
        raise ValueError('Check the remote media license notices')
    # Both libraries are loaded lazily inside an isolated WKContentWorld.
    # Preserve the CommonJS boundary between the two files in MP4Box.
    def code(name, filename):
        return '\n'.join(line for line in read(deps[name], 'dist/' + filename).splitlines()
                         if not line.startswith('//# sourceMappingURL='))
    js = ['// Ready remote video. See WebKit-Licenses/Remote.txt.', '(() => {',
          'if (globalThis.__readyRoute) { globalThis.__readyRoute(!!globalThis.__readyExternal); return; }',
          'let mp4, hls;',
          'function mp4Adapter() {',
          'const core = ((exports) => {', code('mp4box', 'styp-D7aw6jKG.cjs'), 'return exports; })({});',
          'const MP4Box = ((exports, require) => {', code('mp4box', 'mp4box.all.cjs'),
          'return exports; })({}, () => core);',
          (HERE / 'MP4.js').read_text(), 'return readyMP4; }',
          'function hlsAdapter() {', code('hls.js', 'hls.light.min.js'), ';',
          (HERE / 'HLS.js').read_text(), 'return readyHLS; }',
          (HERE / 'Route.js').read_text(), '})();']
    target = output / 'ReadyRemote.js'
    target.write_text('\n'.join(js) + '\n')
    return target


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    print(build(parser.parse_args().output.resolve()))
