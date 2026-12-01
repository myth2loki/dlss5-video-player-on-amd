#!/usr/bin/env python3
"""Where the static flicker sits, by brightness.

docs/BENCHMARK.md records that `movie-bar` scores a static flicker of 5.70 against
0.086 for `movie-room` - 66x - while the field arms move it by less than 0.03. That
rules the motion field out as the cause but not much else in. The next question is
where in the picture the shimmer is: over the dark parts of a defocused interior, or
evenly across the frame.

This splits the same metric `output_metrics.score()` computes into brightness
buckets taken from the reference, so the answer is a share of the total rather than
a guess. No new metric is defined: `static` and `shake` are built exactly as in
`om.score`, with the same 4x4 pooling.

    python flicker_by_luma.py <dump-dir> <clip> [--source-start N]
                              [--count 12] [--dump-start 36]

The reference is the source frame resampled 2x with Lanczos, the same stand-in the
film section of BENCHMARK.md uses; film has no ground truth.
"""
from __future__ import annotations

import argparse
import os
import sys

import cv2
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import output_metrics as om  # noqa: E402

BUCKETS = [(0, 24), (24, 48), (48, 72), (72, 96), (96, 128), (128, 160),
           (160, 200), (200, 256)]


def read_source(clip: str, start: int, count: int) -> np.ndarray:
    """Decoded frames [start, start+count) as 8-bit sRGB RGB float, source size."""
    capture = cv2.VideoCapture(clip)
    if not capture.isOpened():
        raise SystemExit(f"cannot open {clip}")
    capture.set(cv2.CAP_PROP_POS_FRAMES, start)
    frames = []
    for index in range(count):
        ok, bgr = capture.read()
        if not ok:
            raise SystemExit(f"{clip}: frame {start + index} did not decode")
        frames.append(om.srgb8_to_float(bgr))
    capture.release()
    return np.stack(frames).astype(np.float32)


def reference(source: np.ndarray, size: tuple[int, int]) -> np.ndarray:
    """The film reference: source resampled 2x with Lanczos, per frame."""
    out = np.empty((source.shape[0], size[1], size[0], 3), dtype=np.float32)
    for index in range(source.shape[0]):
        out[index] = cv2.resize(source[index], size, interpolation=cv2.INTER_LANCZOS4)
    return out


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("dump")
    parser.add_argument("clip")
    parser.add_argument("--count", type=int, default=12)
    parser.add_argument("--dump-start", type=int, default=36)
    parser.add_argument("--source-start", type=int, default=37)
    parser.add_argument("--score", action="store_true",
                        help="also print the full output_metrics.score() on the aligned pair")
    args = parser.parse_args()

    manifest = os.path.join(args.dump, "manifest.txt")
    with open(manifest, "r", encoding="ascii") as handle:
        first = handle.readline().split()
    width, height = int(first[1]), int(first[2])

    out = om.load_rgba16f(args.dump, width, height, args.count, start=args.dump_start)
    source = read_source(args.clip, args.source_start, args.count)
    truth = reference(source, (width, height))

    # Alignment gate: a wrong pairing makes every bucket below meaningless, and the
    # film run's headline psnr is the cheapest way to see it (19.66 on movie-bar).
    offsets = {}
    for offset in (-1, 0, 1):
        if offset < 0:
            pair_t, pair_o = truth[1:], out[:-1]
        elif offset == 0:
            pair_t, pair_o = truth, out
        else:
            pair_t, pair_o = truth[:-1], out[1:]
        offsets[offset] = om.psnr(om.luma(pair_o) - om.luma(pair_t))
    best = max(offsets, key=offsets.get)
    print("pairing offsets (psnr):", {k: round(v, 3) for k, v in offsets.items()})

    ty, oy = om.luma(truth), om.luma(out)
    still = (np.maximum(np.abs(ty[2:] - ty[1:-1]),
                        np.abs(ty[1:-1] - ty[:-2])) < 1.0)
    shake = np.abs(oy[2:] - 2.0 * oy[1:-1] + oy[:-2])

    still_cells = om.pooled(still.astype(np.float32)) > 0.99
    shake_cells = om.pooled(shake)
    level_cells = om.pooled((ty[1:-1] + ty[:-2]) * 0.5)  # 8-bit sRGB luma

    total = float(shake_cells[still_cells].mean())
    print(f"\nstill share of pixels: {still.mean():.3f}   "
          f"static flicker (all): {total:.4f}   headline psnr: {offsets[best]:.4f}")

    # The whole verdict on the aligned pair, in the same units docs/BENCHMARK.md
    # reports, so one run answers "did the flicker drop and what did it cost".
    if args.score:
        if best < 0:
            score_t, score_o = truth[1:], out[:-1]
        elif best == 0:
            score_t, score_o = truth, out
        else:
            score_t, score_o = truth[:-1], out[1:]
        result = om.score(score_t, score_o)
        keys = ("psnr", "band_low", "band_mid", "band_high", "detail",
                "static_flicker", "ghost_leak")
        print("  " + "  ".join(f"{k}={result[k]:.4f}" if k in result else ""
                               for k in keys))

    print("\n  luma bucket   static px   share   flicker   share of total")
    for low, high in BUCKETS:
        inside = still_cells & (level_cells >= low) & (level_cells < high)
        count = int(inside.sum())
        if count == 0:
            continue
        mean = float(shake_cells[inside].mean())
        weight = count / max(1, int(still_cells.sum()))
        print(f"  {low:3d}-{high:3d}      {count:9d}   {weight:5.3f}   {mean:8.4f}   "
              f"{mean * weight / max(1e-9, total):9.3f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
