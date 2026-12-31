#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Test hardware video decoding without a card.

The service (arm64/Video.cpp) plays the clips of test_video_stream.py
on SwiftShader:

- with the Mac's decoder, against the pictures of FFmpeg and libaom;
- with the card's decoder (arm64/VideoCard.cpp) on video/card_icd.cpp, a driver
  that checks every Vulkan Video call and draws a picture from the bytes of
  each frame. It proves the calls, the references, the copies and the choice
  of codecs, not that a real card decodes them well.

  test_video_decode.py --work DIR --headers VULKAN_SDK/include --driver libvk_swiftshader.dylib
"""
import argparse
import os
import struct
import subprocess
from pathlib import Path

from test_video_stream import SOURCE, clips, run

HERE = Path(__file__).resolve().parent
WINE = HERE.parent
FRAMEWORKS = [x for name in ("CoreFoundation", "CoreMedia", "CoreVideo", "VideoToolbox") for x in ("-framework", name)]


def build(work, headers):
    flags = ["-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers", "-Wno-parentheses",
             "-Wno-unused-parameter", "-I", headers]
    run("clang++", *flags, "-dynamiclib", "-fvisibility=hidden", HERE / "video/card_icd.cpp", "-o", work / "card_icd.dylib")
    sources = [WINE / "arm64" / name for name in ("Video.cpp", "VideoStream.cpp", "VideoCard.cpp", "VideoMac.cpp")]
    run("clang++", *flags, "-I", WINE / "bridge", HERE / "video/decode.cpp", *sources, *FRAMEWORKS,
        "-o", work / "decode")


def part_visible(source, target):
    """A VP9 file whose first frame shows 600x340 of its pixels: 32 more bits in the header."""
    data = source.read_bytes()
    size = struct.unpack_from("<I", data, 32)[0]
    frame, rest = data[44:44 + size], data[44 + size:]
    bits, after = int.from_bytes(frame, "big"), size * 8 - 69 # the bit before says that the size follows
    head, tail = bits >> after | 1, bits & (1 << after) - 1
    frame = ((head << 32 | 599 << 16 | 339) << after | tail).to_bytes(size + 4, "big")
    target.write_bytes(data[:32] + struct.pack("<I", size + 4) + data[36:44] + frame + rest)
    return target


def software(clip, raw):
    """FFmpeg's pictures as NV12, sizes rounded up to even ones."""
    width, height = struct.unpack_from("<HH", clip.read_bytes(), 12)
    data = subprocess.run(["ffmpeg", "-loglevel", "error", "-i", str(clip), "-f", "rawvideo", "-pix_fmt", "yuv420p", "-"],
                          check=True, capture_output=True).stdout
    across, down = (width + 1) // 2, (height + 1) // 2
    luma, chroma = width * height, across * down
    with raw.open("wb") as out:
        for start in range(0, len(data), luma + 2 * chroma):
            for row in range(2 * down):
                line = data[start + min(row, height - 1) * width:][:width]
                out.write(line + line[-1:] * (2 * across - width))
            pairs = bytearray(2 * chroma)
            pairs[::2] = data[start + luma:start + luma + chroma]
            pairs[1::2] = data[start + luma + chroma:start + luma + 2 * chroma]
            out.write(pairs)


class Player:
    def __init__(self, work, driver):
        self.work, self.driver, self.count = work, driver, 0

    def play(self, clip, pictures="drawn", matrix="convert", allow=1, card=True, **settings):
        """The result line, the lines of both logs."""
        env = {**os.environ, "MOCK_VIDEO_ICD": str(self.driver), "MOCK_VIDEO_TRACE": "1", "READY_ARM_VIDEO_ONLY": "card" if card else "mac"}
        env.update({k: str(v) for k, v in settings.items()})
        if settings.get("READY_ARM_VIDEO_ONLY") == "":
            del env["READY_ARM_VIDEO_ONLY"]
        result = subprocess.run([self.work / "decode", self.work / "card_icd.dylib" if card else self.driver, clip, pictures, matrix, str(allow)],
                                env=env, capture_output=True, text=True, errors="replace", timeout=300)
        self.count += 1
        out, log = result.stdout.splitlines(), result.stderr.splitlines()
        context = "\n".join([str(clip), str(settings), *[l for l in out if not l.startswith(("DECODE", "WANTED"))], *log[-20:]])
        assert result.returncode in (0, 1, 3), f"rc {result.returncode}\n{context}"
        assert not [l for l in log if "MOCK_ERROR" in l], context
        self.context = context
        if card and result.returncode == 0:
            # The frames and the pictures that they refer to, as the driver and as the stream have them.
            calls = [[l.split(" ", 1)[1] for l in out if l.startswith(name)] for name in ("DECODE", "WANTED")]
            if "READY_ARM_VIDEO_ONLY" in env:
                assert calls[0] == calls[1], context
        return next((l for l in out if l.startswith(("RESULT", "NOT"))), ""), out, log

    def good(self, clip, by, **settings):
        result, _, log = self.play(clip, **settings)
        assert result.startswith("RESULT") and "different=0" in result and "decoded=0" not in result, self.context
        assert any(f"decoder={by}" in l for l in log) and not any("failed" in l for l in log), self.context
        return int(result.split("decoded=")[1].split()[0])

    def refused(self, clip, **settings):
        result, out, _ = self.play(clip, **settings)
        assert "decoded=0" in result and any(l.startswith("ERROR") for l in out), self.context


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--headers", type=Path, required=True)
    parser.add_argument("--driver", type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    build(args.work, args.headers)
    files = {path.stem: path for path in clips(args.work)}
    player = Player(args.work, args.driver)

    # Left to the caller at the first frame: deeper than 8 bit, one plane, superres
    # (its AV1 parser would refuse it later), only partly visible.
    away = {name for name in files if name.endswith(("-deep", "-mono", "-superres"))}
    part = part_visible(files["vp9-segments"], args.work / "part.ivf")
    # AV1 frames that shrink have their own test.
    shrinks = {name for name in files if name.endswith("-resize")}
    plain = {name: path for name, path in files.items() if name not in away | shrinks}
    matrix = lambda path: "convert" if struct.unpack_from("<H", path.read_bytes(), 12)[0] % 4 == 0 else "keep" # see Copies::run

    frames = 0
    for name, path in plain.items():
        for dpb in ("both", "coincide", "distinct"):
            if dpb == "coincide" and name.endswith("-grain"):
                continue # needs a second picture
            frames += player.good(path, "card", matrix=matrix(path), MOCK_VIDEO_DPB=dpb, MOCK_VIDEO_ALIGN=1 if dpb == "distinct" else 256)
    for name in away:
        player.refused(files[name])
        player.refused(files[name], card=False)
    player.refused(part)
    for name in shrinks:
        result, out, _ = player.play(files[name])
        assert "decoded=1 " in result and any(l.startswith("ERROR") for l in out), player.context
    print(f"card: {frames} frames, every call as Vulkan Video wants it")

    # Codecs and sizes are the driver's answer.
    vp9, av1 = files["vp9-hidden"], files.get("av1-plain")
    offers = lambda out: [l.split()[1] for l in out if l.startswith("OFFER")]
    for codecs, wanted in (("vp9", ["1"]), ("av1", ["2"]), ("vp9,av1", ["1", "2"]), ("h264", []), ("none", [])):
        for clip, profile in ((vp9, "1"), (av1, "2")):
            result, out, _ = player.play(clip, MOCK_VIDEO_CODECS=codecs) if clip else ("", [], [])
            assert not clip or (offers(out) == wanted and result.startswith("RESULT" if profile in wanted else "NOT")), player.context
    player.refused(vp9, MOCK_VIDEO_WIDTH=512)
    if av1:
        grain = files["av1-grain"]
        player.refused(grain, MOCK_VIDEO_DPB="coincide")
        player.refused(grain, MOCK_VIDEO_CODECS="vp9,av1")

    # A card that fails: the last picture stays until the next key frame, then
    # the Mac decodes. No request fails.
    keys = args.work / "keys.ivf"
    if not keys.exists():
        run("ffmpeg", "-loglevel", "error", "-y", *[s.format("yuv420p") for s in SOURCE], "-c:v", "libvpx-vp9", "-deadline", "realtime",
            "-cpu-used", "8", "-g", "12", keys)
    result, out, log = player.play(keys, MOCK_VIDEO_FAIL=15, READY_ARM_VIDEO_ONLY="")
    order = [l.split("video ")[1] for l in log if "decoder=" in l]
    assert not any(l.startswith("ERROR") for l in out) and "decoded=42" in result, player.context
    assert order == ["VP9 640x360 decoder=card", "decoder=card failed", "VP9 640x360 decoder=mac"], player.context
    # With no other decoder the request fails, for the caller to report.
    result, out, _ = player.play(keys, MOCK_VIDEO_FAIL=15)
    assert any(l.startswith("ERROR") for l in out), player.context
    print("fallback: codec, size, film grain, failed decode")

    frames = 0
    for name, path in plain.items():
        raw = args.work / f"{name}.nv12"
        if not raw.exists():
            software(path, raw)
        frames += player.good(path, "mac", card=False, pictures=raw, matrix=matrix(path))
    print(f"Mac: {frames} frames within 1 of FFmpeg's, in the BT.601 matrix")
    print(f"PASS: {player.count} runs")


if __name__ == "__main__":
    main()
