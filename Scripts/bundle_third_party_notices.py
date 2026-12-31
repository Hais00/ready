#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Record the third-party native libraries a Ready app bundle ships, with their
licenses and exact corresponding sources.

The Direct Display build deploys Qt and its transitive libraries from Homebrew
into Contents/Frameworks and Contents/PlugIns. For every Mach-O there that is not
Ready's own, this matches its Mach-O UUIDs to the Homebrew keg, reads the keg's SBOM
(version, declared license, source archive URL and SHA-256), copies the keg's
license files into Contents/Resources/LICENSES/third-party/<keg>/ and writes
Contents/Resources/ReadySupport/THIRD_PARTY_BINARIES.md.
usage: bundle_third_party_notices.py APP [--homebrew PREFIX]
"""
import argparse, json, re, shutil, subprocess, sys
from pathlib import Path

READY_PREFIXES = ('Ready', 'libReady', 'libpyrowave', 'libvulkan')
LICENSE_NAMES = ('LICENSE', 'LICENCE', 'COPYING', 'COPYRIGHT', 'NOTICE')


def is_macho(path):
    with path.open('rb') as stream:
        return stream.read(4) in (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf')


def macho_files(contents):
    for root in (contents / 'Frameworks', contents / 'PlugIns'):
        if not root.exists():
            continue
        for path in sorted(root.rglob('*')):
            if path.is_symlink() or not path.is_file():
                continue
            if is_macho(path):
                yield path


def keg_index(cellar, names):
    """Keep all installed versions that can supply a deployed file name."""
    index = {}
    for keg in sorted(cellar.iterdir()):
        for version in sorted(keg.iterdir()):
            for sub in ('lib', 'share/qt/plugins', 'share/qt/qml', 'Frameworks'):
                base = version / sub
                if not base.exists():
                    continue
                for path in base.rglob('*'):
                    if path.name in names and path.is_file() and is_macho(path):
                        source = path.resolve()
                        if version in source.parents:
                            index.setdefault(path.name, set()).add((keg.name, version, source))
    return index


def image_uuids(paths):
    """Install name changes and signing preserve each Mach-O slice's linker UUID."""
    identifiers = {p: set() for p in paths}
    files = sorted(identifiers)
    for start in range(0, len(files), 128):
        output = subprocess.check_output(['dwarfdump', '--uuid', *files[start:start + 128]], text=True)
        for line in output.splitlines():
            match = re.fullmatch(r'UUID: ([0-9A-Fa-f-]{36}) \(([^)]+)\) (.+)', line)
            if match:
                uuid, arch, path = match.groups()
                identifiers[Path(path)].add((arch, uuid.lower()))
    return identifiers


def deployed_libraries(contents, cellar):
    names = {}
    for path in macho_files(contents):
        if path.name.startswith(READY_PREFIXES):
            continue
        names[path] = {path.name}
        names[path].update(p.stem for p in path.parents if p.suffix == '.framework')
    index = keg_index(cellar, set().union(*names.values()))
    uuids = image_uuids(set(names) | {source for rows in index.values() for _, _, source in rows})
    shipped, unknown = {}, []
    for path, aliases in names.items():
        # A universal keg may supply a single architecture in the signed bundle.
        matches = {(keg, version) for alias in aliases for keg, version, original in index.get(alias, ())
                   if uuids[path] and uuids[path] <= uuids[original]}
        relative = str(path.relative_to(contents))
        if len(matches) != 1:
            unknown.append(relative)
            continue
        shipped.setdefault(matches.pop(), []).append(relative)
    if unknown:
        raise SystemExit('Missing or ambiguous Mach-O origin for: ' + ', '.join(unknown))
    return shipped


def sbom(version_dir, keg):
    data = json.loads((version_dir / 'sbom.spdx.json').read_text())
    # The binary bottle can have the same name and version as the source archive.
    sources = [p for p in data['packages'] if p.get('name') == keg and
               re.fullmatch(r'SPDXRef-Archive-.+-src', p.get('SPDXID', ''))]
    if len(sources) != 1:
        raise ValueError(f'No unique source archive for {version_dir}')
    package = sources[0]
    checksum = next((c['checksumValue'] for c in package.get('checksums', []) if c.get('algorithm') == 'SHA256'), '')
    source = package.get('downloadLocation', '')
    if not source.startswith(('https://', 'http://')) or not re.fullmatch('[a-fA-F0-9]{64}', checksum):
        raise ValueError(f'Incomplete source archive record for {version_dir}')
    return package.get('versionInfo', version_dir.name), source, checksum


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('app', type=Path)
    parser.add_argument('--homebrew', type=Path, default=Path('/opt/homebrew'))
    args = parser.parse_args()
    contents = args.app.resolve() / 'Contents'
    cellar = (args.homebrew / 'Cellar').resolve()
    shipped = deployed_libraries(contents, cellar)
    formulae = {f['name']: f.get('license') for f in json.loads(
        subprocess.check_output(['brew', 'info', '--json=v2', '--installed'], text=True))['formulae']}
    licenses = contents / 'Resources/LICENSES/third-party'
    if licenses.exists():
        shutil.rmtree(licenses)
    lines = ['# Third-party native libraries in this app', '',
             'Deployed from Homebrew with Qt for the Direct Display library. Each entry names the exact',
             'upstream source archive (from the keg SBOM) and its SHA-256. License texts are in',
             '`Contents/Resources/LICENSES/third-party/<package>/`. Qt is used under GPL-3.0-only terms,',
             'compatible with Ready (`Docs/LICENSES.md`); LGPL-3.0 is included for the modules that offer it.', '']
    for (keg, version_dir), files in sorted(shipped.items()):
        version, source, checksum = sbom(version_dir, keg)
        target = licenses / keg
        target.mkdir(parents=True, exist_ok=True)
        copied = 0
        for candidate in sorted(version_dir.iterdir()):
            if candidate.is_file() and candidate.name.upper().startswith(LICENSE_NAMES):
                shutil.copy2(candidate, target / candidate.name)
                copied += 1
        if not copied:
            # Kegs without license files (Qt, GLib): the texts the SPDX expression names, from the repository.
            repo = Path(__file__).resolve().parents[1]
            texts = {'GPL-3.0': repo / 'LICENSE', 'LGPL-3.0': repo / 'LICENSES/LGPL-3.0-only.txt',
                     'LGPL-2.1': repo / 'LICENSES/LGPL-2.1.txt', 'GPL-2.0': repo / 'LICENSES/GPL-2.0-only.txt'}
            for spdx, text in texts.items():
                if spdx in (formulae.get(keg) or '') and text.exists():
                    shutil.copy2(text, target / f'{spdx}.txt')
                    copied += 1
        lines += [f'## {keg} {version}', f'- License: {formulae.get(keg) or "see license files"}',
                  f'- Source: {source}', f'- SHA-256: {checksum}', f'- License files copied: {copied}',
                  '- Files: ' + ', '.join(f'`{f}`' for f in files), '']
    (contents / 'Resources/ReadySupport/THIRD_PARTY_BINARIES.md').write_text('\n'.join(lines))
    print(f'{len(shipped)} packages, {sum(len(v) for v in shipped.values())} files')


if __name__ == '__main__':
    sys.exit(main())
