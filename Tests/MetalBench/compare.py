#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Compare Probe's unmodified BGRA8 files in code values (0..255)."""
import argparse
import json
import math
from pathlib import Path

WIDTH, HEIGHT = 1280, 720
PIXELS = WIDTH * HEIGHT


def load(path):
    if path.stat().st_size != PIXELS * 4:
        raise ValueError(f"{path}: expected a tightly packed 1280x720 BGRA8 frame")
    return path.read_bytes()


def blocks(channels, side):
    # Compare each block's mean RGB before taking the absolute difference.
    # This separates spatial or color shifts from high-frequency sample noise.
    errors = []
    for y in range(0, HEIGHT, side):
        for x in range(0, WIDTH, side):
            sums = [0, 0, 0]
            for row in range(y, y + side):
                i = row * WIDTH + x
                for c, (a, b) in enumerate(channels):
                    sums[c] += sum(a[i:i + side]) - sum(b[i:i + side])
            errors.append(sum(map(abs, sums)) / (side * side * 3))
    errors.sort()
    return dict(mae=round(sum(errors) / len(errors), 6),
                p95=round(errors[math.ceil(0.95 * len(errors)) - 1], 6),
                maximum=round(errors[-1], 6))


def compare(a, b):
    channels = [(a[c::4], b[c::4]) for c in (2, 1, 0)]
    total = squares = maximum = 0
    per_channel = {}
    for name, (left, right) in zip("RGB", channels):
        histogram = [0] * 256
        for x, y in zip(left, right):
            histogram[abs(x - y)] += 1
        absolute = sum(d * n for d, n in enumerate(histogram))
        per_channel[name] = round(absolute / PIXELS, 6)
        total += absolute
        squares += sum(d * d * n for d, n in enumerate(histogram))
        maximum = max(maximum, max(d for d, n in enumerate(histogram) if n))
    alpha_a, alpha_b = a[3::4], b[3::4]
    return dict(exact=a == b, rgb_mae=round(total / (3 * PIXELS), 6),
                rgb_rmse=round(math.sqrt(squares / (3 * PIXELS)), 6),
                rgb_max=maximum, channel_mae=per_channel,
                blocks_16=blocks(channels, 16), blocks_80=blocks(channels, 80),
                alpha_mismatches=sum(x != y for x, y in zip(alpha_a, alpha_b)),
                nonopaque=[PIXELS - data.count(255) for data in (alpha_a, alpha_b)])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path)
    parser.add_argument("candidate", type=Path)
    args = parser.parse_args()
    try:
        results = {name: compare(load(args.reference / (name + ".bgra")),
                                 load(args.candidate / (name + ".bgra")))
                   for name in ("Glass", "Forest")}
    except (ValueError, OSError) as exc:
        parser.error(str(exc))
    print(json.dumps(results, indent=2))
    # RGB is diagnostic. Divergent floating-point paths have no universal cutoff.
    return 1 if any(any(row["nonopaque"]) for row in results.values()) else 0


if __name__ == "__main__":
    raise SystemExit(main())
