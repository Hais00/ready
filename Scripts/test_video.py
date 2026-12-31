#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Vulkan Video probe (Engine/Backend/tests/video): build, offline checks, and the card run.

Offline, the default. No GPU: the probe runs against a mock driver, in a sandbox
that denies network and IOKit.

    python3 -B Scripts/test_video.py --work NEW_DIR --engine-build ENGINE_BUILD

  * the generator's unit checks (video-gen selftest);
  * the decode test stream (I_PCM and P_Skip macroblocks) decoded by the host's
    ffmpeg, byte for byte equal to the pictures the generator wrote;
  * the probe built with the flags of a client program (as cuda-probe) and with
    sanitizers; both run through the real Khronos loader in direct-driver mode
    against video_mock_icd.c: two output modes, distinct only (as RADV), no
    encoder (as RADV on UVD), encoder DPB slots reused, and a wrong reference on
    purpose, which the byte comparison must catch;
  * the encoded stream of each run decoded again by ffmpeg: frames, PSNR against
    the source, and byte equality with what the driver decoded.

Card run, for the lead only (announced to the user first; never by an agent).
One owner, one client program, the same checks before and after as
test_nvidia_lkl.py --cuda. Prepare WORK with test_nvidia_lkl.py first. Run it in
the background until it ends; never interrupt it.

    python3 -B Scripts/test_video.py --hardware --work "$WORK" --engine-build "$ENGINE_BUILD" \\
        --query "$QUERY" --dma-results "$DMA"
    # AMD (decode only on Vega/Polaris): add
    #   --vendor amd --profile LINUX_GPU_PROFILE_CONF --amd-icd RADV_WITH_CODECS.so

It writes WORK/video-N/ (probe output, encoded stream), WORK/private-video-N.log
and WORK/video-N.json, then checks the stream with ffmpeg. Again, offline, on an
existing output directory:

    python3 -B Scripts/test_video.py --verify WORK/video-N --work NEW_DIR --engine-build ENGINE_BUILD
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
VIDEO = ROOT / 'Engine/Backend/tests/video'
DIRECT = ROOT / 'Engine/Host/DirectVulkan'
POLICY = '(version 1) (allow default) (deny network-outbound (remote ip)) (deny network-inbound (local ip))'
OFFLINE = POLICY + ' (deny iokit-open) (deny file-read* file-write* (subpath "/Users"))'
CFLAGS = ['-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-missing-field-initializers']
SANITIZE = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
SDK11 = ['-Wl,-platform_version,macos,11.0,11.0', '-Wl,-no_fixup_chains']  # as cuda-probe, a client program
PCM = dict(width=256, height=128, frames=6)
ENCODE = dict(width=256, height=128, frames=8)
PSNR_MIN = 30.0
REFUSED = ('RK_MISSING ', 'RK_SHAPE_DENIED ', 'RK_SHAPE_REFUSED ', 'RK_NAME_DENIED ', 'RK_BIND_DENIED ', 'RK_REGISTERS_DENIED ',
           'RK_REFUSED_IOCTL ', 'RK_UVM_REFUSED ')


def require(condition, reason):
    if not condition:
        raise RuntimeError(reason)


def tool(name):
    found = shutil.which(name) or shutil.which(name, path='/opt/homebrew/bin:/usr/local/bin')
    require(found, f'{name} not found (offline verification needs the host ffmpeg)')
    return found


def frame_bytes(width, height):
    return width * height * 3 // 2


def compile_c(output, sources, flags, vulkan):
    command = ['nice', 'clang', *CFLAGS, *flags, '-isystem', str(vulkan / 'include'), f'-I{DIRECT}', f'-I{VIDEO}',
               *map(str, sources), '-o', str(output)]
    subprocess.run(command, check=True)
    return output


def build(folder, vulkan):
    """The generator, the probe (client flags and sanitized) and the mock driver (plain and sanitized)."""
    folder.mkdir(mode=0o700, exist_ok=True)
    lib = VIDEO / 'h264_pcm.c'
    return dict(
        gen=compile_c(folder / 'video-gen', [VIDEO / 'video_gen.c', lib], SANITIZE, vulkan),
        probe=compile_c(folder / 'video-probe', [VIDEO / 'video_probe.c', lib], SDK11, vulkan),
        probe_asan=compile_c(folder / 'video-probe-asan', [VIDEO / 'video_probe.c', lib], SANITIZE, vulkan),
        mock=compile_c(folder / 'libvideo_mock_icd.dylib', [VIDEO / 'video_mock_icd.c', lib],
                       ['-dynamiclib', '-fvisibility=hidden'], vulkan),
        mock_asan=compile_c(folder / 'libvideo_mock_icd_asan.dylib', [VIDEO / 'video_mock_icd.c', lib],
                            ['-dynamiclib', '-fvisibility=hidden', *SANITIZE], vulkan))


def sandboxed(command, cwd, env=None, timeout=300):
    base = dict(PATH='/usr/bin:/bin', HOME=str(cwd), TMPDIR=str(cwd) + '/', ASAN_OPTIONS='detect_leaks=0',
                VK_LOADER_LAYERS_DISABLE='~all~')
    base.update(env or {})
    return subprocess.run(['/usr/bin/sandbox-exec', '-p', OFFLINE, *map(str, command)], cwd=cwd, env=base, text=True,
                          capture_output=True, errors='replace', timeout=timeout)


def fields(line):
    return dict(part.split('=', 1) for part in line.split()[1:] if '=' in part)


def lines(text, tag):
    return [line for line in text.splitlines() if line.startswith(tag + ' ')]


def psnr(a, b):
    total = sum((x - y) * (x - y) for x, y in zip(a, b))
    return 999.0 if not total else 10 * math.log10(255 * 255 * len(a) / total)


def ffmpeg_decode(stream, output):
    subprocess.run([tool('ffmpeg'), '-hide_banner', '-loglevel', 'error', '-y', '-f', 'h264', '-i', str(stream),
                    '-f', 'rawvideo', '-pix_fmt', 'nv12', str(output)], check=True)
    return output.read_bytes()


def ffprobe_frames(stream):
    out = subprocess.run([tool('ffprobe'), '-hide_banner', '-loglevel', 'error', '-show_entries',
                          'frame=pict_type,width,height:stream=profile,level,width,height', '-of', 'json', str(stream)],
                         check=True, capture_output=True, text=True).stdout
    data = json.loads(out)
    return data.get('streams', [{}])[0], [f.get('pict_type', '?') for f in data.get('frames', [])]


def trace_pictures(stream):
    """Pictures as ffmpeg's own header parser (trace_headers) sees them."""
    text = subprocess.run([tool('ffmpeg'), '-hide_banner', '-loglevel', 'trace', '-i', str(stream), '-c', 'copy', '-bsf:v',
                           'trace_headers', '-f', 'null', '-'], capture_output=True, text=True, errors='replace').stderr
    pictures, nal_type = [], None
    for line in text.splitlines():
        m = re.search(r'\]\s+\d+\s+(\w+)\s+[01]+\s+=\s+(-?\d+)\s*$', line)
        if not m:
            continue
        name, value = m.group(1), int(m.group(2))
        if name == 'nal_unit_type':
            nal_type = value
        elif name == 'first_mb_in_slice':
            if value == 0:
                pictures.append(dict(nal_unit_type=nal_type, slices=0))
            if pictures:
                pictures[-1]['slices'] += 1
        elif pictures and pictures[-1]['slices'] == 1 and name in ('slice_type', 'frame_num', 'idr_pic_id', 'pic_order_cnt_lsb'):
            pictures[-1].setdefault(name, value)
    return pictures


def index_agrees(gen, stream, folder):
    """The probe's view of a stream (h264_index, via video-gen parse) against ffmpeg's trace."""
    result = sandboxed([gen, 'parse', stream], folder)
    head = [fields(l) for l in lines(result.stdout, 'VIDEO_GEN_PARSE')]
    mine = [fields(l) for l in lines(result.stdout, 'VIDEO_GEN_PICTURE')]
    theirs = trace_pictures(stream)
    require(result.returncode == 0 and head and head[0]['ok'] == '1', f'h264_index refuses {stream.name}: {result.stdout}')
    require(len(mine) == len(theirs), f'{stream.name}: {len(mine)} pictures, ffmpeg traced {len(theirs)}')
    for a, b in zip(mine, theirs):
        kind = 'IDR' if b['nal_unit_type'] == 5 else {0: 'P', 2: 'I'}.get(b['slice_type'] % 5, '?')
        same = (a['type'] == kind and int(a['frame_num']) == b['frame_num'] and int(a['slices']) == b['slices'] and
                (kind != 'IDR' or int(a['idr_pic_id']) == b.get('idr_pic_id')) and
                ('pic_order_cnt_lsb' not in b or int(a['poc']) == b['pic_order_cnt_lsb']))
        require(same, f'{stream.name}: picture {a} differs from the trace {b}')
    return head[0], ''.join(p['type'][0] for p in mine)


def generator_checks(gen, folder):
    result = sandboxed([gen, 'selftest'], folder)
    print(result.stdout, end='')
    require(result.returncode == 0 and 'VIDEO_GEN_SELFTEST failures=0' in result.stdout, 'generator unit checks failed')
    print('ok generator unit checks:', len(lines(result.stdout, 'VIDEO_GEN_TEST')), 'passed', flush=True)
    stream, expected = folder / 'pcm.h264', folder / 'pcm_expected.nv12'
    result = sandboxed([gen, 'pcm', stream, expected], folder)
    require(result.returncode == 0, 'generator failed: ' + result.stdout + result.stderr)
    decoded = ffmpeg_decode(stream, folder / 'pcm_ffmpeg.nv12')
    want = expected.read_bytes()
    one = frame_bytes(PCM['width'], PCM['height'])
    wrong = sum(x != y for x, y in zip(decoded, want)) + abs(len(decoded) - len(want))
    info, types = ffprobe_frames(stream)
    print(f"ffprobe pcm.h264 profile={info.get('profile')} level={info.get('level')} size={info.get('width')}x{info.get('height')} "
          f"pict_types={''.join(types)}", flush=True)
    require(len(want) == PCM['frames'] * one and not wrong and ''.join(types) == 'IPPIPP',
            f'ffmpeg does not decode the I_PCM stream to the expected pictures: {wrong} bytes differ')
    print(f"ok ffmpeg decodes the I_PCM stream byte-exact: {PCM['frames']} frames, {len(want)} bytes, mismatched_bytes=0",
          flush=True)
    source = folder / 'encode_source.nv12'
    result = sandboxed([gen, 'source', source, ENCODE['width'], ENCODE['height'], ENCODE['frames']], folder)
    require(result.returncode == 0, 'source generation failed')
    return dict(stream=stream, expected=want, source=source.read_bytes(),
                sha256=hashlib.sha256(stream.read_bytes()).hexdigest())


def verify_outputs(outdir, reference, text, gen=None):
    """ffmpeg's view of what the probe wrote. Returns a summary; raises when something is wrong."""
    summary = dict(decode={}, encode=None)
    one = frame_bytes(PCM['width'], PCM['height'])
    for dump in sorted(outdir.glob('h264_pcm_gpu_decode_*.nv12')):
        seen = dump.read_bytes()  # the pictures that came back; a failed run leaves fewer
        wrong = sum(x != y for x, y in zip(seen, reference['expected']))
        mode = dump.stem.rsplit('_', 1)[-1]
        summary['decode'][mode] = dict(frames=len(seen) // one, mismatched_bytes=wrong)
        print(f"verify decode mode={mode} frames={len(seen) // one} of {PCM['frames']} mismatched_bytes={wrong}", flush=True)
        require(not wrong, f'the GPU decode ({mode}) differs from the generator in {wrong} bytes')
        require(len(seen) == len(reference['expected']), f"the GPU decoded {len(seen) // one} of {PCM['frames']} pictures ({mode})")
    stream = outdir / 'h264_encode.h264'
    if not stream.exists():
        return summary
    source = (outdir / 'h264_encode_source.nv12').read_bytes()
    one = frame_bytes(ENCODE['width'], ENCODE['height'])
    require(source == reference['source'], 'the probe encoded other source pictures than video-gen writes')
    decoded = ffmpeg_decode(stream, outdir / 'h264_encode_ffmpeg.nv12')
    info, types = ffprobe_frames(stream)
    if gen:  # what the probe told the GPU decoder, against ffmpeg's own parse
        head, kinds = index_agrees(gen, stream, outdir)
        print(f"verify encode index profile={head['profile']} cabac={head['cabac']} poc_type={head['poc_type']} pictures={kinds} "
              "agrees with ffmpeg trace_headers", flush=True)
    frames = len(decoded) // one
    values = []
    for k in range(min(frames, ENCODE['frames'])):
        a, b = source[k * one:(k + 1) * one], decoded[k * one:(k + 1) * one]
        luma = ENCODE['width'] * ENCODE['height']
        values.append((psnr(a[:luma], b[:luma]), psnr(a, b)))
    worst = min(v[0] for v in values) if values else 0.0
    summary['encode'] = dict(frames=frames, pict_types=''.join(types), profile=info.get('profile'), level=info.get('level'),
                             bytes=stream.stat().st_size, psnr_y=[round(v[0], 2) for v in values],
                             psnr=[round(v[1], 2) for v in values], psnr_y_min=round(worst, 2))
    print(f"verify encode ffmpeg frames={frames} pict_types={''.join(types)} profile={info.get('profile')} "
          f"level={info.get('level')} bytes={stream.stat().st_size} psnr_y_min={worst:.2f} "
          f"psnr_y={','.join(f'{v[0]:.2f}' for v in values)}", flush=True)
    require(frames == ENCODE['frames'] and len(decoded) == len(source), f'ffmpeg decoded {frames} frames')
    require(worst >= PSNR_MIN, f'PSNR {worst:.2f} dB below {PSNR_MIN}')
    back = outdir / 'h264_encode_gpu_decode.nv12'
    if back.exists():
        gpu = back.read_bytes()
        wrong = sum(x != y for x, y in zip(gpu, decoded)) + abs(len(gpu) - len(decoded))
        summary['encode']['gpu_vs_ffmpeg_mismatched_bytes'] = wrong
        # H.264 decoding is exact: two conforming decoders give the same bytes.
        print(f'verify decode_back gpu_vs_ffmpeg mismatched_bytes={wrong}', flush=True)
        require(not wrong, f'the GPU decode of the encoded stream differs from ffmpeg in {wrong} bytes')
    gpu_line = [l for l in lines(text, 'VIDEO_DECODE_BACK') if 'psnr_y_min=' in l]
    if gpu_line:
        summary['encode']['gpu_psnr_y_min'] = float(fields(gpu_line[0])['psnr_y_min'])
    return summary


OFFLINE_CASES = [
    # name, environment, expected exit, expected decode modes, expected encode result
    ('both output modes', {}, 0, ['coincide', 'distinct'], 'pass'),
    ('distinct output only, as RADV', {'MOCK_VIDEO_DPB': 'distinct'}, 0, ['distinct'], 'pass'),
    ('coincide output only, as NVIDIA', {'MOCK_VIDEO_DPB': 'coincide'}, 0, ['coincide'], 'pass'),
    ('no encoder, as RADV on UVD', {'MOCK_VIDEO_NO_ENCODE': '1'}, 0, ['coincide', 'distinct'], 'unsupported'),
    ('two encode DPB slots', {'MOCK_VIDEO_ENCODE_SLOTS': '2'}, 0, ['coincide', 'distinct'], 'pass'),
    # Mistakes on purpose: each must be caught.
    ('wrong reference on purpose', {'VIDEO_PROBE_FAULT': 'reference'}, 1, [], 'mismatch'),
    ('a new slot per picture, as the first version (refused by NVIDIA)', {'VIDEO_PROBE_FAULT': 'fresh_slots', 'MOCK_VIDEO_DPB': 'coincide'},
     1, [], 'refused'),
]


def offline_probe(binaries, vulkan, folder, reference):
    loader = vulkan / 'lib/libvulkan.1.dylib'
    require(loader.exists(), f'no Khronos loader at {loader}')
    results = {}
    runs = [(name, env, code, modes, encode, binaries['probe_asan'], binaries['mock_asan']) for name, env, code, modes, encode in OFFLINE_CASES]
    runs.append(('client build of the probe', {}, 0, ['coincide', 'distinct'], 'pass', binaries['probe'], binaries['mock']))
    for n, (name, env, code, modes, encode, probe, mock) in enumerate(runs):
        place = folder / f'run{n}'
        place.mkdir(mode=0o700)
        result = sandboxed([probe, '--icd', mock, loader, place], place, env)
        (place / 'probe.log').write_text(result.stdout + result.stderr)
        text = result.stdout
        mock_errors = [int(fields(l)['errors']) for l in lines(text, 'MOCK_SUMMARY')]
        decodes = [fields(l) for l in lines(text, 'VIDEO_DECODE') if 'test=pcm' in l and 'mismatched_bytes=' in l]
        final = fields(lines(text, 'VIDEO_PROBE')[-1]) if lines(text, 'VIDEO_PROBE') else {}
        bad = [l for l in text.splitlines() if l.startswith(('MOCK_ERROR', 'VIDEO_FAIL', 'VIDEO_TIMEOUT'))]
        # The capability report asks for combinations a driver may refuse; everything else must succeed.
        bad += [l for l in lines(text, 'VIDEO_VK') if 'result=0(' not in l and 'ctx=caps ' not in l]
        if 'Sanitizer' in result.stderr or 'runtime error' in result.stderr:
            bad.append(result.stderr[-2000:])
        detail = f'{name}: exit {result.returncode}, see {place / "probe.log"}\n' + '\n'.join(bad[:20])
        require(result.returncode == code and len(mock_errors) == 1 and (mock_errors == [0]) == (code == 0), detail)
        if code == 0:
            require(not bad and [d['mode'] for d in decodes] == modes and all(d['result'] == 'pass' and d['mismatched_bytes'] == '0'
                    for d in decodes) and final.get('result') == 'pass' and final.get('encode_h264') == encode, detail)
            summary = verify_outputs(place, reference, text, binaries['gen'])
            print(f"ok probe offline, {name}: decode {'+'.join(modes)} mismatched_bytes=0, encode {encode}"
                  + (f", ffmpeg psnr_y_min={summary['encode']['psnr_y_min']}" if summary['encode'] else ''), flush=True)
        elif encode == 'mismatch':  # the byte comparison sees it, whatever the driver says
            require(decodes and all(d['result'] == 'fail' and int(d['mismatched_bytes']) > 0 for d in decodes) and
                    final.get('result') == 'fail', detail)
            summary = dict(caught=[d['mismatched_bytes'] for d in decodes], mock_errors=mock_errors[0])
            print(f"ok probe offline, {name}: caught, mismatched_bytes={','.join(summary['caught'])}, "
                  f"mock errors {mock_errors[0]}, exit 1", flush=True)
        else:  # the driver refuses a picture: the pictures decoded before it are still judged
            refused = [l for l in text.splitlines() if l.startswith('MOCK_ERROR active DPB slots')]
            require(refused and decodes and all(d['result'] == 'fail' and d['reason'] == 'gpu' and d['mismatched_bytes'] == '0' and
                    0 < int(d['completed']) < PCM['frames'] for d in decodes) and final.get('result') == 'fail', detail)
            summary = dict(refused=refused[0], completed=[d['completed'] for d in decodes])
            print(f"ok probe offline, {name}: caught ({refused[0][11:]}), pictures before it compared: "
                  f"completed={','.join(summary['completed'])} mismatched_bytes=0, exit 1", flush=True)
        results[name] = dict(exit=result.returncode, decode=decodes, final=final, verify=summary)
    return results


def real_encoder_checks(gen, folder, reference):
    """A real encoder's lossy stream through the same parser and the same verification as the probe's output."""
    source = folder / 'x264_source.nv12'
    source.write_bytes(reference['source'])
    common = 'keyint=8:min-keyint=8:scenecut=0:bframes=0:ref=1:weightp=0'
    for name, profile, extra in (('x264_main', 'main', ''), ('x264_high', 'high', ':slices=2')):
        stream = folder / f'{name}.h264'
        subprocess.run([tool('ffmpeg'), '-hide_banner', '-loglevel', 'error', '-y', '-f', 'rawvideo', '-pix_fmt', 'nv12', '-s',
                        f"{ENCODE['width']}x{ENCODE['height']}", '-r', '30', '-i', str(source), '-c:v', 'libx264',
                        '-profile:v', profile, '-qp', '24', '-x264-params', common + extra, '-f', 'h264', str(stream)], check=True)
        head, types = index_agrees(gen, stream, folder)
        place = folder / name
        place.mkdir(mode=0o700)
        shutil.copy(stream, place / 'h264_encode.h264')
        (place / 'h264_encode_source.nv12').write_bytes(reference['source'])
        summary = verify_outputs(place, reference, '', gen)
        print(f"ok libx264 {profile} (cabac={head['cabac']} vui={head['vui']} transform_8x8={head['transform_8x8']} "
              f"poc_type={head['poc_type']} {types}): index agrees with ffmpeg's trace, psnr_y_min="
              f"{summary['encode']['psnr_y_min']} >= {PSNR_MIN}", flush=True)


def next_slot(work):
    n = 1
    while (work / f'video-{n}').exists() or (work / f'private-video-{n}.log').exists():
        n += 1
    return n


def amd_geometry(nv):
    """The tunnelled AMD display function offered by OpenPCI: test_nvidia_lkl.geometry() with another vendor."""
    names = subprocess.check_output(['/usr/sbin/ioreg', '-p', 'IOService', '-w0'], text=True)
    roots = set(re.findall(r'\bdart-(apciec[0-9]+)\b', names))
    matches = []
    for root in sorted(roots):
        for tree in nv.registry(root):
            for d in nv.descendants(tree):
                if d.get('IOObjectClass') != 'IOPCIDevice' or d.get('IOPCITunnelled') is not True:
                    continue
                if nv.le(d, 'vendor-id', 4) != 0x1002 or nv.le(d, 'class-code', 4) >> 16 != 3:
                    continue
                endpoints = [p for p in nv.children(d) if p.get('IOObjectClass') == 'IOUserService'
                             and p.get('IORegistryEntryName') == 'VFIOUserPCIDriver']
                if len(endpoints) == 1:
                    matches.append(d)
    require(len(matches) == 1, 'Expected one external AMD display function offered by OpenPCI')
    gpu = matches[0]
    return gpu['IORegistryEntryID'], dict(page=gpu.get('IOPCIDeviceMapperPageSize'), device=nv.le(gpu, 'device-id', 4),
                                          vendor=0x1002, max_charge=nv.LOCAL, measured_dart_usage=False)


def availability(query, vendor, device):
    """Same as test_nvidia_lkl.availability, for either vendor."""
    prefix = f'nvidia 10de:{device:04x} ' if vendor == 'nvidia' else f'amd 1002:{device:04x} '
    output = subprocess.check_output([query], text=True, env={'PATH': '/usr/bin:/bin'})
    rows = [s for s in output.splitlines() if s.startswith(prefix)]
    require(len(rows) == 1, f'The selected endpoint ({prefix.strip()}) is absent or ambiguous')
    words = rows[0].split()
    require('quarantined=0' in words, 'Quarantined endpoint. Do not retry.')
    require('open=0' in words, 'The endpoint is owned')
    generation = re.search(r'\bgeneration=([0-9]+)\b', rows[0])
    require(generation and int(generation.group(1)), 'No OpenPCI generation')
    return int(generation.group(1))


def hardware(args, vulkan):
    """One owner, one client: the probe. Started only by the lead, in the background, never interrupted."""
    sys.path.insert(0, str(ROOT / 'Scripts'))
    import test_nvidia_lkl as nv
    work, out = args.work, args.engine_build
    files = nv.inputs(work, out)
    require(nv.check(work, files, out) == json.loads((work / 'receipt.json').read_text()), 'The prepared artifacts have changed')
    endpoint, info = nv.geometry() if args.vendor == 'nvidia' else amd_geometry(nv)
    nv.validate_dma(args.dma_results, info)
    folder = work / 'video-bin'
    # Built from the tree every time: a probe left from an earlier run would test old code.
    folder.mkdir(mode=0o700, exist_ok=True)
    compile_c(folder / 'video-probe', [VIDEO / 'video_probe.c', VIDEO / 'h264_pcm.c'], SDK11, vulkan)
    probe = folder / 'video-probe'
    n = next_slot(work)
    outdir = work / f'video-{n}'
    outdir.mkdir(mode=0o700)
    env = nv.environment(work, files, out)
    # No implicit layer between the probe and the driver; drivers come only from the direct list anyway.
    env.update(READY_LINUX_GPU_PCI_ID=str(endpoint), READY_LINUX_GPU_VENDOR=args.vendor, VK_LOADER_LAYERS_DISABLE='~all~')
    if args.vendor == 'amd':
        env.update(READY_LINUX_GPU_PROFILE=str(args.profile), READY_AMD_ICD=str(args.amd_icd))
    before = availability(args.query, args.vendor, info['device'])
    command = ['/usr/bin/sandbox-exec', '-p', nv.NO_NETWORK, files['owner'], '--program', files['loader'], files['backend'],
               probe, work / 'client/ReadyGPU.dylib', files['loader'], outdir]
    log = work / f'private-video-{n}.log'
    print('video start', hex(info['vendor']), hex(info['device']), 'output', outdir, flush=True)
    with log.open('xb') as f:  # one-shot log; no retry, timeout or kill
        status = subprocess.Popen([str(c) for c in command], cwd=work, env=env, stdin=subprocess.DEVNULL, stdout=f,
                                  stderr=subprocess.STDOUT, start_new_session=True).wait()
    text = log.read_text(errors='replace')
    after = availability(args.query, args.vendor, info['device'])
    keep = ('VIDEO_GPU', 'VIDEO_EXTENSIONS', 'VIDEO_QUEUE', 'VIDEO_FAMILIES', 'VIDEO_CAPS', 'VIDEO_FORMATS', 'VIDEO_DECODE',
            'VIDEO_ENCODE', 'VIDEO_FAIL', 'VIDEO_TIMEOUT', 'VIDEO_PROBE', 'VIDEO_NOTE', 'READY_SHARED_CLIENT')
    steps = [l for l in text.splitlines() if l.startswith(keep) or (l.startswith('VIDEO_VK ') and 'result=0(' not in l)]
    refused = sorted({l for l in text.splitlines() if l.startswith(REFUSED) or ('admitted=0' in l and l.startswith('RK_RM_'))})
    controls = [fields(l) for l in lines(text, 'RK_CONTROL')]
    final = fields(lines(text, 'VIDEO_PROBE')[-1]) if lines(text, 'VIDEO_PROBE') else {}
    result = dict(schema=1, gpu=info, exit=status, program_exit=[c.get('exit') for c in controls], steps=steps,
                  refused=refused, released=text.count('READY_LINUX_GPU openpci_released=1'),
                  halt=text.count('READY_LINUX_GPU lkl_halt=0'), generation_changed=before != after, probe=final)
    for line in steps:
        print(line)
    for line in refused:
        print('refused', line)
    try:
        folder_ref = work / f'video-{n}-reference'
        folder_ref.mkdir(mode=0o700)
        gen = compile_c(folder_ref / 'video-gen', [VIDEO / 'video_gen.c', VIDEO / 'h264_pcm.c'], [], vulkan)
        result['verify'] = verify_outputs(outdir, generator_checks(gen, folder_ref), text, gen)
    except (RuntimeError, subprocess.CalledProcessError) as error:
        result['verify'] = dict(error=str(error))
    (work / f'video-{n}.json').write_text(json.dumps(result, indent=2, sort_keys=True) + '\n')
    print('owner exit', status, 'program exit', result['program_exit'], 'released', result['released'], 'halt', result['halt'],
          'generation changed', result['generation_changed'], 'probe', final.get('result'), flush=True)
    require(not status and result['released'] == 1 and result['halt'] == 1 and before != after,
            f'Owner lifecycle incomplete, see {log}')
    print('video decode', final.get('decode_h264'), '| encode', final.get('encode_h264'), flush=True)
    verified = final.get('result') == 'pass' and result['program_exit'] == ['0']
    require(verified and 'error' not in result['verify'],
            f"Video probe did not pass ({final.get('result')}, {result['verify'].get('error', '')}), see {log}")
    print('ok video on the card:', final, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--work', type=Path, required=True,
                        help='offline: a new directory outside /Users; --hardware: the prepared test_nvidia_lkl.py directory')
    parser.add_argument('--engine-build', type=Path, required=True, help='engine build with vulkan/include and the loader')
    actions = parser.add_mutually_exclusive_group()
    actions.add_argument('--hardware', action='store_true', help='the card run (lead only, announced, in the background)')
    actions.add_argument('--verify', type=Path, help='ffmpeg checks on an existing probe output directory')
    parser.add_argument('--query', type=Path, help='existing read-only query_openpci_gpus tool (--hardware)')
    parser.add_argument('--dma-results', type=Path, help='results.json of test_multiprocess.py --only dma --sanitize (--hardware)')
    parser.add_argument('--vendor', choices=('nvidia', 'amd'), default='nvidia')
    parser.add_argument('--profile', type=Path, help='linux-gpu-profile.conf with amd.firmware and amd.cmdline (--vendor amd)')
    parser.add_argument('--amd-icd', type=Path, help='libvulkan_radeon.so built with the video codecs (--vendor amd)')
    args = parser.parse_args()
    require(sys.platform == 'darwin' and os.uname().machine == 'arm64', 'Native Apple Silicon only')
    os.umask(0o077)
    args.work = args.work.resolve()
    require(not args.work.is_relative_to('/Users'), 'The sandbox denies user data: use a directory outside /Users')
    args.engine_build = args.engine_build.resolve(strict=True)
    vulkan = args.engine_build / 'vulkan'
    require((vulkan / 'include/vulkan/vulkan_core.h').exists(), f'no Vulkan headers in {vulkan}')
    if args.hardware:
        if not args.query or not args.dma_results:
            parser.error('--hardware needs --query and --dma-results')
        if args.vendor == 'amd' and (not args.profile or not args.amd_icd):
            parser.error('--vendor amd needs --profile and --amd-icd')
        require(args.work.stat().st_uid == os.geteuid() and not args.work.stat().st_mode & 0o077,
                'Use the private output of test_nvidia_lkl.py preparation')
        args.query = args.query.resolve(strict=True)
        hardware(args, vulkan)
        return
    args.work.mkdir(mode=0o700)
    binaries = build(args.work / 'bin', vulkan)
    print('ok built video-gen, video-probe (client flags and sanitized), mock driver', flush=True)
    for name in ('probe', 'gen'):
        print(f'  {name} sha256 {hashlib.sha256(binaries[name].read_bytes()).hexdigest()}', flush=True)
    reference = generator_checks(binaries['gen'], args.work)
    if args.verify:
        outdir = args.verify.resolve(strict=True)
        logs = sorted(outdir.parent.glob(f'private-{outdir.name}.log'))
        verify_outputs(outdir, reference, logs[0].read_text(errors='replace') if logs else '', binaries['gen'])
        print('ok verified', outdir, flush=True)
        return
    real_encoder_checks(binaries['gen'], args.work, reference)
    results = offline_probe(binaries, vulkan, args.work, reference)
    (args.work / 'offline.json').write_text(json.dumps(dict(schema=1, pcm_sha256=reference['sha256'], runs=results),
                                                       indent=2, sort_keys=True) + '\n')
    print('ok offline video checks: no GPU, no network, IOKit denied', flush=True)


if __name__ == '__main__':
    main()
