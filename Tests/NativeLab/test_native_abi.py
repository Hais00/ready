# SPDX-License-Identifier: GPL-3.0-only
"""Isolated launch identity and transport receipts. No installed apps or GPUs."""
import contextlib
import io
import json
import os
from pathlib import Path
import runpy
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE / 'Scripts' if (HERE / 'Scripts').exists() else HERE.parents[1] / 'Scripts'))
runner = runpy.run_path(str(HERE/'lab'))


class NativeLabABI(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()

    def test_private_benchmark_rejects_competing_activity(self):
        image = self.root / 'Ready.app/Contents/MacOS/ReadyEngine'
        image.parent.mkdir(parents=True)
        image.touch()
        private = self.root / 'isolated'
        private.mkdir()
        swap = patch.dict(runner['runtime'].__globals__, ROOT=private)
        swap.start()
        self.addCleanup(swap.stop)
        app = runner['runtime']()
        check = runner['check_idle']
        def processes(args, **kwargs):
            if 'pid=,comm=' in args:
                return f'42 {image}\n'
            if 'args=' in args:
                return command
            return listing
        listing = str(image)
        command = listing
        with patch.object(runner['sp'], 'check_output', side_effect=processes):
            check(app)
            command += ' --data-root /alternative'
            with self.assertRaises(RuntimeError):
                check(app)
            command = str(image)
            for conflict in ['ReadySessionHost', 'ReadyGPUOwner', 'ReadyNativeGPU',
                             'Cyberpunk2077', 'rustc', 'swift-frontend']:
                listing = str(image) + '\n' + conflict
                with self.assertRaises(RuntimeError):
                    check(app)
            listing = str(app / 'Contents/MacOS/ReadyEngine')
            with self.assertRaises(RuntimeError):
                check(app)

    def test_only_embedded_signature_can_vary(self):
        image = self.root / 'Contents/MacOS/ReadyEngine'
        image.parent.mkdir(parents=True)
        words = [0xfeedfacf, 0x100000c, 0, 2, 1, 16, 0, 0, 0x1d, 16, 64, 16]
        data = bytearray(struct.pack('<12I', *words) + bytes(32))
        image.write_bytes(data)
        code = runner['launcher_code']
        expected = code(self.root)
        data[-1] = 17
        image.write_bytes(data)
        self.assertEqual(expected, code(self.root))
        data[60] = 5
        image.write_bytes(data)
        self.assertNotEqual(expected, code(self.root))
        for index, value in [(4, 2), (5, 32), (8, 15), (9, 20), (10, 32), (11, 8)]:
            malformed = words.copy()
            malformed[index] = value
            image.write_bytes(struct.pack('<12I', *malformed) + bytes(32))
            with self.assertRaises(RuntimeError):
                code(self.root)

    def test_transport_requires_matching_guest_and_valid_negotiation(self):
        def row(name, pid, kind, fields):
            (self.root / f'{name}-{pid}.rnp').write_bytes(
                struct.pack('<8Q', kind, 100, 100, *fields, 9))

        evidence = runner['benchmark_route_evidence']
        row('lab', 10, 50, [2, 1, 1, 16384])
        row('transport', 11, 22, [1, 1, 1, 0])
        with self.assertRaises(RuntimeError):
            evidence(self.root, 10)
        (self.root/'transport-11.rnp').unlink()
        row('transport', 10, 22, [0, 1, 1, 0])
        with self.assertRaises(RuntimeError):
            evidence(self.root, 10)
        row('transport', 10, 22, [1, 1, 1, 0])
        for stamp, wanted in [([1, 0, 0, 0], 'unknown'), ([2, 1, 1, 16384], 'regular'),
                              ([2, 2, 1, 16384], 'preserved')]:
            row('lab', 10, 50, stamp)
            with contextlib.redirect_stdout(io.StringIO()) as text:
                evidence(self.root, 10)
            self.assertIn(wanted, text.getvalue())
            self.assertIn('shared ring', text.getvalue())


    def test_wire_benchmark_requires_distinct_renderer_and_matching_v3_pid(self):
        def row(kind, a, b, c, d):
            return struct.pack('<8Q', kind, 100, 100, a, b, c, d, 9)
        (self.root/'lab-10.rnp').write_bytes(row(50, 3, 1, 1, 16384) + row(92, 10, 8, 0, 0))
        (self.root/'transport-10.rnp').write_bytes(row(22, 1, 1, 1, 0))
        verify = runner['benchmark_route_evidence']
        with self.assertRaises(RuntimeError):
            verify(self.root, 10, require_renderer=True)
        same = self.root/'renderer-10.rnp'
        same.touch()
        with self.assertRaises(RuntimeError):
            verify(self.root, 10, require_renderer=True)
        same.rename(self.root/'renderer-11.rnp')
        with contextlib.redirect_stdout(io.StringIO()):
            verify(self.root, 10, require_renderer=True)
        with self.assertRaises(RuntimeError):
            verify(self.root, 10, 'READY_NATIVE_ROUTE v=1 phase=open', require_renderer=True)
        (self.root/'lab-10.rnp').write_bytes(row(50, 3, 1, 1, 16384) + row(92, 12, 8, 0, 0))
        with self.assertRaises(RuntimeError):
            verify(self.root, 10, require_renderer=True)

    def test_timer_must_identify_exactly_one_distinct_guest(self):
        verify = runner['timed_guest_pid']
        launch = 'game 10 host 9 ready 8 start 123\n'
        self.assertEqual(verify(launch), 10)
        for bad in (launch + launch, launch.replace('host 9','host 10'), ''):
            with self.assertRaises(RuntimeError):
                verify(bad)

    def saved_benchmarks(self, inside):
        """The last saved benchmark of each card on one route."""
        runs = []
        for vendor in ('amd', 'nvidia'):
            card = runner['card_id'](vendor)
            matches = []
            for run in sorted((HERE/'Results').glob('*-benchmark-*')):
                if not (run/'benchmark.json').is_file() or not (run/'run.json').is_file():
                    continue
                metadata = json.loads((run/'run.json').read_text())
                if (metadata.get('card') == card and metadata.get('mode') == 'benchmark'
                        and (metadata.get('route') == 'in-process') == inside
                        and any((run/'raw').glob('renderer-*.rnp'))):
                    matches.append(run)
            if not matches:
                self.skipTest('archived physical AMD and NVIDIA benchmarks of this route are unavailable')
            runs.append(matches[-1])
        return runs

    def test_witnessed_wire_benchmarks_never_pass_hosted_in_process_validation(self):
        verify = runner['verify_benchmark_route']
        for run in self.saved_benchmarks(inside=False):
            with self.subTest(run=run.name):
                with contextlib.redirect_stdout(io.StringIO()) as text:
                    verify(run)
                self.assertIn('renderer-process',' '.join(text.getvalue().splitlines()))
                with self.assertRaises(RuntimeError):
                    verify(run,True)

    def test_witnessed_in_process_benchmarks_never_pass_for_a_separate_renderer(self):
        verify = runner['verify_benchmark_route']
        for run in self.saved_benchmarks(inside=True):
            with self.subTest(run=run.name):
                with contextlib.redirect_stdout(io.StringIO()) as text:
                    verify(run,True)
                self.assertIn('Verified in-process route',text.getvalue())
                with self.assertRaises(RuntimeError):
                    verify(run)

    def test_wire_and_in_process_setups_never_pass_for_each_other(self):
        def row(kind, *fields):
            return struct.pack('<8Q', kind, 100, 100, *fields, 9)
        (self.root/'transport-10.rnp').write_bytes(row(22, 2, 1, 1, 0))
        with self.assertRaisesRegex(RuntimeError, 'Invalid benchmark transport setup'):
            runner['wire_route'](self.root, 10)

    def test_separate_renderer_is_the_process_that_was_seen(self):
        (self.root/'raw').mkdir()
        (self.root/'processes').mkdir()
        (self.root/'raw/renderer-11.rnp').touch()
        check = runner['separate_processes']
        listed = self.root/'processes/processes.csv'
        def seen(*renderers):
            listed.write_text('pid,role\n'+''.join(f'{pid},renderer\n' for pid in renderers)+'10,title\n')
        seen(11)
        check(self.root, 10)
        for wrong in ((), (12, ), (11, 12)):
            seen(*wrong)
            with self.assertRaises(RuntimeError):
                check(self.root, 10)
        (self.root/'raw/renderer-11.rnp').rename(self.root/'raw/renderer-10.rnp')
        seen(10)
        with self.assertRaises(RuntimeError):
            check(self.root, 10)

    def test_the_session_of_this_run_is_the_one_collected(self):
        library, run = self.root/'library', self.root/'run'
        run.mkdir()
        for name, text in (('AAAA-1', 'old'), ('BBBB-2', 'new')):
            (library/'Sessions'/name).mkdir(parents=True)
            (library/'Logs').mkdir(exist_ok=True)
            (library/f'Logs/session-{name}.log').write_text(text)
        collect = runner['collect_session']
        with self.assertRaisesRegex(RuntimeError, 'found 0'):
            collect(library, 0, run)
        (library/'Sessions/AAAA-1/session-result.json').write_text('{}')
        since = (library/'Sessions/AAAA-1/session-result.json').stat().st_mtime_ns
        (library/'Sessions/BBBB-2/session-result.json').write_text('{"schema":1}')
        os.utime(library/'Sessions/BBBB-2/session-result.json', ns=(since+1000, since+1000))
        collect(library, since, run)
        self.assertEqual(((run/'game.log').read_text(), (run/'session-result.json').read_text()), ('new', '{"schema":1}'))
        with self.assertRaisesRegex(RuntimeError, 'found 2'):
            collect(library, 0, run)

    def test_in_process_benchmark_says_everything_that_is_missing_and_starts_nothing(self):
        main = runner['main']
        with patch.object(runner['sp'], 'Popen') as launch, contextlib.redirect_stderr(io.StringIO()) as stderr:
            with patch.dict(main.__globals__, inprocess_benchmark_preflight=lambda card: [f'no driver for {card}', 'no launcher']):
                with patch.object(sys, 'argv', ['lab', 'benchmark', '--card', 'nvidia', '--in-process']), self.assertRaises(SystemExit) as refused:
                    main()
            self.assertEqual(refused.exception.code, 2)
            self.assertIn('no driver for nvidia', stderr.getvalue())
            self.assertIn('no launcher', stderr.getvalue())
            with patch.object(sys, 'argv', ['lab', 'benchmark', '--local-renderer', '--in-process']), self.assertRaises(SystemExit):
                main()
            self.assertIn('--local-renderer is for the separate renderer', stderr.getvalue())
            launch.assert_not_called()

    def test_a_suite_in_which_no_test_ran_is_not_passed(self):
        import suites
        (self.root/'logs').mkdir()
        cargo = 'running {0} tests\n\ntest result: ok. {0} passed; 0 failed; {1} ignored; 0 measured\n'
        swift = "Test Suite 'Selected tests' passed at 1.\n\t Executed {0} tests, with 0 failures (0 unexpected)\n"
        for text, status in ((cargo.format(3, 1), 'passed'), (cargo.format(0, 0), 'not run'), (cargo.format(0, 4), 'not run'),
                             (swift.format(22), 'passed'), (swift.format(0), 'not run'), ('all checks passed\n', 'passed')):
            suite = suites.Suite('group', 'name', ['/bin/echo', text])
            result = suites.run(suite, self.root, dict(os.environ))
            self.assertEqual(result['status'], status, text)

    def test_sync_takes_what_changed_and_leaves_the_rest_alone(self):
        repo = self.root/'repo'
        lab = self.root/'lab'
        with patch.dict(runner['sync'].__globals__, LAB_FILES=('lab', 'gone.py'), LAB_TREES=('NativeEmbedding', ), LAB_SOURCES=()):
            for name, text in (('Tests/NativeLab/lab', 'program'), ('Tests/NativeLab/gone.py', 'x'), ('NativeEmbedding/a.m', 'a'), ('NativeEmbedding/b.m', 'b'),
                               ('NativeEmbedding/Build/c.o', 'object')):
                (repo/name).parent.mkdir(parents=True, exist_ok=True)
                (repo/name).write_text(text)
            lab.mkdir()
            sync = runner['sync']
            with contextlib.redirect_stdout(io.StringIO()) as text:
                sync(repo, lab)
                before = (lab/'NativeEmbedding/a.m').stat()
                (repo/'NativeEmbedding/b.m').write_text('B')
                (lab/'NativeEmbedding/b.m').write_text('edited in the lab')
                (lab/'NativeEmbedding/old.m').write_text('removed from the checkout')
                os.utime(repo/'NativeEmbedding/a.m')
                sync(repo, lab)
            self.assertIn('1 changed, 1 removed, 3 the same', text.getvalue())
            self.assertEqual((lab/'NativeEmbedding/b.m').read_text(), 'B')
            now = (lab/'NativeEmbedding/a.m').stat()
            self.assertEqual((before.st_ino, before.st_mtime_ns), (now.st_ino, now.st_mtime_ns))
            self.assertFalse((lab/'NativeEmbedding/old.m').exists())
            # The lab is where the client is worked on: what was only here is kept.
            kept = {str(p.relative_to(lab/'tmp')).split('/', 1)[1]: p.read_text() for p in (lab/'tmp').rglob('*') if p.is_file()}
            self.assertEqual(kept, {'NativeEmbedding/b.m': 'edited in the lab', 'NativeEmbedding/old.m': 'removed from the checkout'})
            self.assertFalse((lab/'NativeEmbedding/Build').exists())
            with self.assertRaisesRegex(RuntimeError, 'not part of a checkout'):
                sync(repo, repo/'Tests/NativeLab')


if __name__ == '__main__':
    unittest.main()
