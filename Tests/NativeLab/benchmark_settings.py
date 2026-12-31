# SPDX-License-Identifier: GPL-3.0-only
"""Optional game-menu snapshots for the isolated NativeLab benchmark."""
import contextlib
import json
import os
from pathlib import Path
import re
import stat

PRESETS = '/graphics/presets'
DISPLAY = '/video/display'
ADVANCED = '/graphics/advanced'
BASIC = '/graphics/basic'
PERFORMANCE = '/graphics/performance'
RAY = '/graphics/raytracing'
OFF = {
    PRESETS: dict(ResolutionScaling='Off', FrameGeneration='Off',
                  FSR3_FrameGeneration=False, MetalFX_FrameGeneration=False,
                  DynamicResolutionScaling=False),
    RAY: dict(RayTracing=False, RayTracedReflections=False,
              RayTracedSunShadows=False, RayTracedLocalShadows=False,
              RayTracedPathTracing=False, RayTracedPathTracingForPhotoMode=False,
              RayTracedLighting='Off'),
}
SUMMARY_OFF = dict.fromkeys((
    'DLAAEnabled', 'DLSSEnabled', 'DLSSDEnabled', 'DLSSFrameGenEnabled',
    'DLSSMultiFrameGenEnabled', 'FSR2Enabled', 'FSR3Enabled',
    'FSR3FrameGenEnabled', 'FSR4Enabled', 'XeSSEnabled', 'XeSSFrameGenEnabled',
    'MFXEnabled', 'MFXFrameGenEnabled', 'DRSEnabled', 'FSREnabled',
    'rayTracingEnabled', 'rayTracedReflections', 'rayTracedSunShadows',
    'rayTracedLocalShadows', 'rayTracedPathTracingEnabled',
), False)
SUMMARY_OFF.update(upscalingType=0, frameGenerationType=0, rayTracedLightingQuality=0)


def options(settings):
    return {group['group_name']: {o['name']: o for o in group['options']}
            for group in settings['data']}


def same(value, expected):
    return type(value) is type(expected) and value == expected


def set_option(option, value, index=None):
    if type(value) is not type(option['value']):
        raise ValueError(f"{option['name']} has the wrong override type")
    if index is not None and (type(index) is not int or index < 0):
        raise ValueError(f"{option['name']} requires a nonnegative integer index")
    choices = option.get('values')
    if choices is not None:
        matches = [i for i, choice in enumerate(choices) if same(choice, value)]
        if len(matches) != 1 or (index is not None and index != matches[0]):
            raise ValueError(f"{option['name']} has an unsupported value or index")
        index = matches[0]
    elif index is not None and 'index' not in option:
        raise ValueError(f"{option['name']} does not accept that dynamic index")
    option['value'] = value
    if index is not None:
        option['index'] = index


def profile_option(group, name):
    return (group == '/graphics' or group.startswith('/graphics/')
            or group == '/video' or group.startswith('/video/')
            or (group in ('/gameplay', '/gameplay/performance') and name == 'CrowdDensity'))


def overlay(settings, captured):
    target = {group['group_name']: group for group in settings['data']}
    for group in captured['data']:
        name = group['group_name']
        replacements = {o['name']: o for o in group['options'] if profile_option(name, o['name'])}
        if not replacements:
            continue
        if name not in target:
            settings['data'].append(dict(group, options=list(replacements.values())))
            continue
        existing = target[name]['options']
        for index, option in enumerate(existing):
            if option['name'] in replacements:
                existing[index] = replacements.pop(option['name'])
        existing.extend(replacements.values())


class Profile:
    def __init__(self, spec, captured, live):
        self.live = live
        self.preset = spec['preset']
        self.captured = captured
        self.resolution = spec.get('resolution', options(captured)[DISPLAY]['Resolution']['value'])
        if not re.fullmatch(r'[1-9][0-9]{0,4}x[1-9][0-9]{0,4}', self.resolution):
            raise ValueError('Profile resolution must be WIDTHxHEIGHT')
        if self.preset not in ('Low', 'Ultra'):
            raise ValueError('Profile preset must be Low or Ultra')
        groups = options(captured)
        if groups[PRESETS]['QuickPresets']['value'] not in (self.preset, 'Custom'):
            raise ValueError('Menu snapshot reported an unexpected preset')
        for group, values in OFF.items():
            for name, value in values.items():
                if not same(groups[group][name]['value'], value):
                    raise ValueError(f'Menu snapshot must have {group}/{name} disabled')
        resolution = groups[DISPLAY]['Resolution']
        index = spec.get('resolution_index')
        if resolution.get('is_dynamic') and index is None and self.resolution not in resolution.get('values', ()):
            if not isinstance(resolution['value'], str):
                raise ValueError('Menu snapshot resolution must be a string')
            resolution['value'] = self.resolution
        else:
            set_option(resolution, self.resolution, index)
        for group in (ADVANCED, BASIC):
            if not groups.get(group):
                raise ValueError(f'Menu snapshot is missing quality group {group}')
        crowd = [(group, 'CrowdDensity') for group in (PERFORMANCE, '/gameplay', '/gameplay/performance')
                 if 'CrowdDensity' in groups.get(group, {})]
        if not crowd:
            raise ValueError('Menu snapshot is missing CrowdDensity')
        self.expected = {(group, name): groups[group][name]['value']
                         for group in (ADVANCED, BASIC, PERFORMANCE)
                         for name in groups.get(group, {})}
        self.expected.update({key: groups[key[0]][key[1]]['value'] for key in crowd})
        self.expected[PRESETS, 'TextureQuality'] = groups[PRESETS]['TextureQuality']['value']
        self.expected[DISPLAY, 'Resolution'] = self.resolution
        self.expected.update({(group, name): value for group, values in OFF.items()
                              for name, value in values.items()})

    def verify(self, summary, after):
        width, height = map(int, self.resolution.split('x'))
        required = dict(SUMMARY_OFF, renderWidth=width, renderHeight=height)
        mismatches = [name for name, value in required.items()
                      if not same(summary.get(name), value)]
        if mismatches:
            raise RuntimeError('Benchmark summary differs in ' + ', '.join(mismatches))
        measured = summary.get('presetName')
        if measured not in (self.preset, 'Custom'):
            raise RuntimeError('Benchmark summary reported an unexpected preset')
        groups = options(after)
        for (group, name), value in self.expected.items():
            if not same(groups.get(group, {}).get(name, {}).get('value'), value):
                mismatches.append(f'{group}/{name}')
        if mismatches:
            raise RuntimeError('Benchmark settings-after differ in ' + ', '.join(mismatches))
        return ('custom verified fields' if measured == 'Custom' else f'{measured} reported preset')

    @contextlib.contextmanager
    def applied(self, run, drain):
        with settings_file(self.live) as stream:
            original = stream.read()
            settings = json.loads(original)
            overlay(settings, self.captured)
            encoded = (json.dumps(settings, indent=4) + "\n").encode()
            backup = run/'settings-before.json'
            fd = os.open(backup, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
            with os.fdopen(fd, 'wb') as saved:
                saved.write(original)
                saved.flush()
                os.fsync(saved.fileno())
            try:
                write_settings(stream, encoded)
                yield
            finally:
                try:
                    drain()
                except BaseException as error:
                    raise RuntimeError(f'Session not drained; original settings retained at {backup}') from error
                with settings_file(self.live) as final:
                    try:
                        (run/'settings-after.json').write_bytes(final.read())
                    finally:
                        try:
                            write_settings(final, original)
                        except OSError as error:
                            raise RuntimeError(f'Could not restore settings; original retained at {backup}') from error


@contextlib.contextmanager
def settings_file(path):
    fd = os.open(path, os.O_RDWR | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, 'r+b') as stream:
        metadata = os.fstat(stream.fileno())
        if not stat.S_ISREG(metadata.st_mode) or metadata.st_uid != os.getuid() or metadata.st_nlink != 1:
            raise RuntimeError('Settings must be a regular, user-owned file with a single link')
        yield stream


def write_settings(stream, data):
    stream.seek(0)
    stream.write(data)
    stream.truncate()
    stream.flush()
    os.fsync(stream.fileno())


def load(root, cfg, card, changed):
    path = root/'benchmark-profiles.json'
    if not path.exists():
        return None
    profiles = json.loads(path.read_bytes())
    if profiles['schema'] != 1:
        raise ValueError('Unsupported benchmark profiles schema')
    if changed:
        raise ValueError('Capture menu settings in the snapshot instead of using --setting with benchmark profiles')
    spec = profiles['cards'][card]
    if set(spec) - {'snapshot', 'preset', 'resolution', 'resolution_index'}:
        raise ValueError('Profile accepts only snapshot, preset, resolution and resolution_index')
    snapshot = Path(spec['snapshot'])
    if snapshot.is_absolute():
        raise ValueError('Menu snapshot must be relative to the LAB root')
    source = (root/snapshot).resolve(strict=True)
    if not source.is_relative_to(root.resolve(strict=True)) or not source.is_file():
        raise ValueError('Menu snapshot must be a file inside LAB')
    live = Path(cfg['cp_user']).resolve(strict=True)/'UserSettings.json'
    if source.samefile(live):
        raise ValueError('The menu snapshot and live settings must be separate files')
    return Profile(spec, json.loads(source.read_bytes()), live)
