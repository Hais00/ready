#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check the VP9 and AV1 header parsers of the browser's decoder against FFmpeg.

Builds small clips that use the coding tools which change a frame header,
reads them with arm64/VideoStream.cpp and with FFmpeg's trace_headers filter,
and compares the fields. Then damages the same clips: the parser runs with
the address and undefined-behaviour sanitizers and must only refuse.

  test_video_stream.py --work DIR --headers VULKAN_SDK/include
"""
import argparse
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE = ["-f", "lavfi", "-i", "testsrc2=s=640x360:r=30:d=2", "-f", "lavfi", "-i", "mandelbrot=s=640x360:r=30",
          "-filter_complex", "[0][1]blend=all_mode=average,rotate=0.02*t,format={}", "-t", "1.4"]
GOOD = ["-deadline", "good", "-cpu-used", "5"]
VP9 = {
    "hidden": [*GOOD, "-b:v", "400k", "-auto-alt-ref", "1", "-lag-in-frames", "16"],
    "segments": ["-deadline", "realtime", "-cpu-used", "6", "-b:v", "300k", "-aq-mode", "3"],
    "complexity": [*GOOD, "-b:v", "300k", "-aq-mode", "2"],
    "tiles": [*GOOD, "-b:v", "400k", "-tile-rows", "2", "-tile-columns", "2", "-frame-parallel", "1"],
    "resilient": ["-deadline", "realtime", "-cpu-used", "6", "-b:v", "400k", "-error-resilient", "1"],
    "lossless": [*GOOD, "-lossless", "1", "-frames:v", "6"],
    "deep": [*GOOD, "-pix_fmt", "yuv420p10le", "-profile:v", "2", "-b:v", "400k"],
    "odd": [*GOOD, "-s", "321x181", "-b:v", "100k"],
}
AV1 = {
    "plain": [], "segments": ["--aq-mode=1", "--deltaq-mode=0"], "delta": ["--deltaq-mode=1", "--aq-mode=0"],
    "superres": ["--superres-mode=1", "--superres-denominator=13"], "tiles": ["--tile-columns=2", "--tile-rows=1", "--sb-size=64"],
    "grain": ["--film-grain-test=3"], "resilient": ["--error-resilient=1"], "matrices": ["--enable-qm=1"],
    "screen": ["--tune-content=screen", "--sb-size=128"], "deep": ["--bit-depth=10"], "lossless": ["--lossless=1", "--limit=6"],
    "resize": ["--resize-mode=1", "--resize-denominator=12"], "realtime": ["--rt", "--cpu-used=9", "--aq-mode=3"],
    "mono": ["--monochrome"],
}


# One picture that turns by 0.01 radians a frame: the motion of the whole frame is known.
TURN = ["-f", "lavfi", "-i", "mandelbrot=s=1280x720:r=30", "-vf",
        r"select=eq(n\,0),loop=30:1:0,setpts=N/30/TB,rotate=0.01*n:ow=640:oh=360,format=yuv420p", "-frames:v", "20"]


def run(*command, **options):
    return subprocess.run([str(c) for c in command], check=True, capture_output=True, text=True, **options).stdout


def clips(work):
    for name, options in VP9.items():
        path = work / f"vp9-{name}.ivf"
        if not path.exists():
            run("ffmpeg", "-loglevel", "error", "-y", *[s.format("yuv420p") for s in SOURCE], "-c:v", "libvpx-vp9", *options, path)
        yield path
    aom = shutil.which("aomenc")
    for name, options in AV1.items() if aom else ():
        path = work / f"av1-{name}.ivf"
        if not path.exists():
            deep = name == "deep"
            raw = work / f"source-{int(deep)}.y4m"
            if not raw.exists():
                run("ffmpeg", "-loglevel", "error", "-y", *[s.format("yuv420p10le" if deep else "yuv420p") for s in SOURCE],
                    "-strict", "-1", raw)
            run(aom, "--quiet", "--ivf", "--cpu-used=6", "--limit=40", "--target-bitrate=300", *options, "-o", path, raw)
        yield path
    path = work / "av1-global.ivf"
    if aom and not path.exists():
        run("ffmpeg", "-loglevel", "error", "-y", *TURN, work / "turn.y4m")
        run(aom, "--quiet", "--ivf", "--cpu-used=3", "--limit=20", "--target-bitrate=400", "-o", path, work / "turn.y4m")
    if aom:
        yield path


def check_motion(frames):
    """FFmpeg shows only the coded differences, so compare the matrices with the rotation itself."""
    hints, seen = {}, 0
    for frame in frames:
        for name in range(1, 8):
            if frame["motion"][name]:
                distance = frame["order_hint"] - hints[frame["ref_frame_idx"][name - 1]]
                cosine, sine = (v / 65536 for v in frame["parameters"][6 * name + 2:6 * name + 4])
                if abs(sine / distance - 0.01) > 0.0003 or abs(cosine * cosine + sine * sine - 1) > 0.002:
                    sys.exit(f"global motion {cosine} {sine} over {distance} frames")
                seen += 1
        hints.update((slot, frame["order_hint"]) for slot in range(8) if frame["refresh_frame_flags"] >> slot & 1)
    if seen < 10:
        sys.exit("the global motion clip has no global motion")


def trace(path):
    """One dictionary per frame header: element -> value, and the bit after the last one."""
    text = subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "trace", "-i", str(path), "-map", "0:v", "-c", "copy",
                           "-bsf:v", "trace_headers", "-f", "null", "-"], check=True, capture_output=True, text=True).stderr
    frame = None
    for line in text.splitlines():
        line = re.sub(r"^\[trace_headers @ [^]]*\] ?", "", line) if line.startswith("[trace_headers") else None
        if line is None:
            continue
        match = re.match(r"(\d+)\s+(\S+)\s+([01]*) = (-?\d+)$", line)
        if not match:
            if re.match(r"(Frame|Frame Header|Sequence Header|OBU header|Superframe Index|Tile Group|Temporal Delimiter)$", line):
                if frame:
                    yield frame
                frame = {} if line in ("Frame", "Frame Header") else None
            continue
        if frame is not None and match[2] not in ("zero_bit", "trailing_zero_bit", "trailing_one_bit"):
            frame[match[2]] = int(match[4])
            frame["end"] = max(frame.get("end", 0), int(match[1]) + len(match[3]))
    if frame:
        yield frame


def expected_vp9(t, state):
    fresh = t["frame_type"] == 0 or t.get("intra_only") or t["error_resilient_mode"]
    if fresh:
        state.update(deltas=[1, 0, -1, -1], features=[0] * 8, values=[0] * 32)
    for i in range(4):
        if t.get(f"update_ref_delta[{i}]"):
            value = t[f"loop_filter_ref_deltas[{i}]"]
            state["deltas"][i] = value
    if t.get("segmentation_update_data"):
        state["features"] = [sum(t.get(f"feature_enabled[{i}][{j}]", 0) << j for j in range(4)) for i in range(8)]
        state["values"] = [t.get(f"feature_value[{i}][{j}]", 0) * (-1 if t.get(f"feature_sign[{i}][{j}]") else 1)
                           for i in range(8) for j in range(4)]
    intra = t["frame_type"] == 0 or t.get("intra_only")
    out = {key: t[key] for key in ("frame_type", "show_frame", "error_resilient_mode", "base_q_idx", "tile_cols_log2",
                                   "tile_rows_log2", "loop_filter_level", "loop_filter_sharpness", "segmentation_enabled",
                                   "header_size_in_bytes")}
    out.update(end=(t["end"] + 7) // 8 * 8, refresh_frame_flags=t.get("refresh_frame_flags", 255),
               allow_high_precision_mv=t.get("allow_high_precision_mv", 0),
               refresh_frame_context=t.get("refresh_frame_context", 0),
               frame_parallel_decoding_mode=t.get("frame_parallel_decoding_mode", 1),
               ref_frame_idx=[] if intra else [t[f"ref_frame_idx[{i}]"] for i in range(3)],
               sign=0 if intra else sum(t[f"ref_frame_sign_bias[{i}]"] << i for i in range(1, 4)),
               filter=0 if intra else 4 if t["is_filter_switchable"] else [1, 0, 2, 3][t["raw_interpolation_filter_type"]],
               ref_deltas=state["deltas"][:], features=state["features"], values=state["values"],
               tree=[t.get(f"segmentation_tree_probs[{i}].prob", 255) for i in range(7)])
    size = (t["frame_width_minus_1"] + 1, t["frame_height_minus_1"] + 1) if "frame_width_minus_1" in t else state["size"]
    out["previous_mvs"] = int(bool(not t["error_resilient_mode"] and not intra and state.get("shown") and
                                   not state.get("intra") and state.get("size") == size))
    state.update(size=size, shown=t["show_frame"], intra=t.get("intra_only", 0))
    out.update(width=size[0], height=size[1])
    return out


def expected_av1(t, state):
    kind = t.get("frame_type", 0)
    intra = kind in (0, 2)
    out = {key: t.get(key, 0) for key in
           ("frame_type", "show_frame", "order_hint", "base_q_idx", "using_qmatrix", "qm_y", "segmentation_enabled",
            "delta_q_present", "delta_q_res", "delta_lf_present", "allow_screen_content_tools", "allow_intrabc", "cdef_bits",
            "cdef_damping_minus_3", "reference_select", "skip_mode_present", "allow_warped_motion", "reduced_tx_set",
            "apply_grain", "grain_seed", "num_y_points", "coded_denom")}
    if t.get("tile_cols_log2", 0) + t.get("tile_rows_log2", 0) == 0:
        out["tile"] = (t["end"] + 7) // 8
    out["superres"] = t.get("use_superres", 0)
    out["sharpness"] = t.get("loop_filter_sharpness", 0)
    out["dy"] = t.get("delta_q_y_dc.delta_q", 0)
    out["primary_ref_frame"] = t.get("primary_ref_frame", 7)
    out["refresh_frame_flags"] = t.get("refresh_frame_flags", 255)
    out["loop_filter_level"] = [t.get(f"loop_filter_level[{i}]", 0) for i in range(4)]
    out["ref_frame_idx"] = [] if intra else [t[f"ref_frame_idx[{i}]"] for i in range(7)] if "ref_frame_idx[0]" in t else None
    strengths = range(1 << out["cdef_bits"])
    out["cdef_y_pri"] = [t.get(f"cdef_y_pri_strength[{i}]", 0) for i in strengths]
    out["cdef_uv_sec"] = [t.get(f"cdef_uv_sec_strength[{i}]", 0) for i in strengths]
    out["lr"] = [[0, 3, 1, 2][t.get(f"lr_type[{i}]", 0)] for i in range(3)]
    out["filter"] = t["interpolation_filter"] if "interpolation_filter" in t else 0 if intra else 4
    out["motion"] = [0] + [0 if intra or not t[f"is_global[{i}]"] else 2 if t[f"is_rot_zoom[{i}]"] else
                           1 if t[f"is_translation[{i}]"] else 3 for i in range(1, 8)]
    out["tx_mode"] = t.get("tx_mode", 0)
    if t.get("segmentation_enabled") and t.get("segmentation_update_data", 1):
        out["features"] = [sum(t.get(f"feature_enabled[{i}][{j}]", 0) << j for j in range(8)) for i in range(8)]
        out["values"] = [t.get(f"feature_value[{i}][{j}]", 0) for i in range(8) for j in range(8)]
    return {k: v for k, v in out.items() if v is not None}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--headers", type=Path, required=True)
    options = parser.parse_args()
    options.work.mkdir(parents=True, exist_ok=True)
    sdk = run("xcrun", "--sdk", "macosx", "--show-sdk-path").strip()
    tool = options.work / "video-stream"
    run("xcrun", "clang++", "-isysroot", sdk, "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-Wno-missing-field-initializers", "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-isystem",
        options.headers, HERE / "video_stream.cpp", HERE.parent / "arm64/VideoStream.cpp", "-o", tool)
    frames = fields = failures = 0
    for path in clips(options.work):
        got = [json.loads(line) for line in run(tool, path).splitlines()]
        state = {}
        make = expected_vp9 if path.name.startswith("vp9") else expected_av1
        want = [make(t, state) for t in trace(path) if not t.get("show_existing_frame")]
        if len(got) != len(want):
            sys.exit(f"{path.name}: {len(got)} frames read, FFmpeg sees {len(want)}")
        for number, (mine, theirs) in enumerate(zip(got, want)):
            if mine.get("separate"):  # the tiles have their own OBU, not right after the header
                del theirs["tile"]
            for key, value in theirs.items():
                fields += 1
                if mine[key] != value:
                    failures += 1
                    if failures < 20:
                        print(f"{path.name} frame {number} {key}: {mine[key]}, FFmpeg {value}")
        frames += len(got)
        if path.name == "av1-global.ivf":
            check_motion(got)
        for seed in range(1, 40):
            result = subprocess.run([tool, path, str(seed)], capture_output=True, text=True)
            if result.returncode:
                sys.exit(f"{path.name} damaged with {seed}: {result.stderr[:2000]}")
    if failures:
        sys.exit(f"{failures} differences")
    print(f"{frames} frames, {fields} fields equal to FFmpeg; damaged streams refused without errors")


if __name__ == "__main__":
    main()
