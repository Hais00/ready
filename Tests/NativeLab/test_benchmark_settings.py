# SPDX-License-Identifier: GPL-3.0-only
import json
from pathlib import Path
import tempfile
import unittest

import benchmark_settings as bs


def option(name, value, **metadata):
    return dict(name=name, value=value, **metadata)


def fixture():
    groups = {
        bs.DISPLAY: [option('Resolution', '1920x1080', index=8, is_dynamic=True)],
        bs.PRESETS: [option('QuickPresets', 'Custom', index=3),
                     option('TextureQuality', 'Medium', values=['Low', 'Medium', 'High'])],
        bs.ADVANCED: [option('ScreenSpaceReflectionsQuality', 'Medium',
                             values=['Off', 'Low', 'Medium', 'High', 'Ultra', 'Insane'])],
        bs.BASIC: [option('FilmGrain', True)],
        bs.PERFORMANCE: [option('CrowdDensity', 'Medium', values=['Low', 'Medium', 'High'])],
    }
    for group, values in bs.OFF.items():
        groups.setdefault(group, []).extend(option(name, value) for name, value in values.items())
    return {'data': [dict(group_name=group, options=items) for group, items in groups.items()]}


class Profiles(unittest.TestCase):
    def profile(self, live=None, **overrides):
        return bs.Profile(dict(resolution='2560x1440', preset='Low', **overrides), fixture(), live)

    def test_dynamic_index_and_custom_verification(self):
        profile = self.profile(resolution_index=11)
        settings = profile.captured
        groups = bs.options(settings)
        self.assertEqual(groups[bs.DISPLAY]['Resolution']['index'], 11)
        self.assertEqual(groups[bs.PRESETS]['QuickPresets']['index'], 3)
        groups[bs.PRESETS]['QuickPresets']['value'] = 'Custom'
        summary = dict(bs.SUMMARY_OFF, renderWidth=2560, renderHeight=1440, presetName='Custom')
        self.assertEqual(profile.verify(summary, settings), 'custom verified fields')
        groups[bs.BASIC]['FilmGrain']['value'] = False
        with self.assertRaisesRegex(RuntimeError, 'FilmGrain'):
            profile.verify(summary, settings)

    def test_mandatory_summary_fields(self):
        profile = self.profile()
        summary = dict(bs.SUMMARY_OFF, renderWidth=2560, renderHeight=1440, presetName='Low')
        settings = profile.captured
        self.assertEqual(profile.verify(summary, settings), 'Low reported preset')
        for field in ('renderWidth', 'rayTracingEnabled', 'upscalingType', 'frameGenerationType'):
            with self.subTest(field=field):
                missing = summary.copy()
                del missing[field]
                with self.assertRaisesRegex(RuntimeError, field):
                    profile.verify(missing, settings)

    def test_snapshot_is_source_of_quality_and_preserves_unrelated_values(self):
        profile = self.profile()
        settings = {'data': [dict(group_name='/gameplay', options=[option('Difficulty', 'Hard')]),
                             dict(group_name=bs.DISPLAY, options=[option('KeepMe', True)])]}
        bs.overlay(settings, profile.captured)
        groups = bs.options(settings)
        self.assertEqual(groups[bs.ADVANCED]['ScreenSpaceReflectionsQuality']['value'], 'Medium')
        self.assertEqual(groups['/gameplay']['Difficulty']['value'], 'Hard')
        self.assertTrue(groups[bs.DISPLAY]['KeepMe']['value'])
        self.assertEqual(groups[bs.DISPLAY]['Resolution']['value'], '2560x1440')

    def test_rejects_snapshot_with_frame_generation_enabled(self):
        captured = fixture()
        bs.options(captured)[bs.PRESETS]['FSR3_FrameGeneration']['value'] = True
        with self.assertRaisesRegex(ValueError, 'FSR3_FrameGeneration'):
            bs.Profile(dict(preset='Low'), captured, None)

    def test_restore_exact_bytes_after_launch_failure(self):
        with tempfile.TemporaryDirectory() as folder:
            run = Path(folder)
            live = run/'UserSettings.json'
            original = b'{ "data" : [] }\n'
            live.write_bytes(original)
            profile = self.profile(live)
            game_after = b'{"data":[]}'
            with self.assertRaisesRegex(RuntimeError, 'launch'):
                with profile.applied(run, lambda: self.assertEqual(live.read_bytes(), game_after)):
                    self.assertNotEqual(live.read_bytes(), original)
                    live.write_bytes(game_after)
                    raise RuntimeError('launch failed')
            self.assertEqual(live.read_bytes(), original)
            self.assertEqual((run/'settings-before.json').read_bytes(), original)
            self.assertEqual((run/'settings-after.json').read_bytes(), game_after)

    def test_undrained_session_keeps_backup_and_leaves_settings_alone(self):
        with tempfile.TemporaryDirectory() as folder:
            run = Path(folder)
            live = run/'UserSettings.json'
            original = b'{"data":[]}'
            live.write_bytes(original)
            profile = self.profile(live)

            def drain():
                raise RuntimeError('busy')

            with self.assertRaisesRegex(RuntimeError, 'Session not drained'):
                with profile.applied(run, drain):
                    pass
            self.assertEqual(bs.options(json.loads(live.read_bytes()))[bs.DISPLAY]['Resolution']['value'], '2560x1440')
            self.assertEqual((run/'settings-before.json').read_bytes(), original)

    def test_detects_ray_tracing_enabled_after_run(self):
        profile = self.profile()
        summary = dict(bs.SUMMARY_OFF, renderWidth=2560, renderHeight=1440, presetName='Custom')
        bs.options(profile.captured)[bs.RAY]['RayTracing']['value'] = True
        with self.assertRaisesRegex(RuntimeError, 'RayTracing'):
            profile.verify(summary, profile.captured)


if __name__ == '__main__':
    unittest.main()
