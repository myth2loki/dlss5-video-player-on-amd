#!/usr/bin/env python3
"""Where the static flicker sits, by brightness.

`movie-bar` once scored a static flicker of 5.70 against 0.086 for `movie-room` - 66x -
and this script was written to find out where in the picture that came from. The answer
turned out to be "nowhere": paired to the right source frame, `movie-bar` reads 0.39
against a Lanczos reference of 0.43, and the 66x gap was the metric reacting to how much
of each clip moves. The brightness split is still worth running, because what is left of
the defect is tonal - `movie-car`'s bright sky reads 1.88x against the reference and its
dark end 1.07x - but the reference column is what makes that readable, so it is printed
beside every bucket.

Splitting the same metric `output_metrics.score()` computes into brightness
buckets taken from the reference makes the answer a share of the total rather than a
guess. No new metric is defined: `static` and `shake` are built exactly as in
`om.score`, with the same 4x4 pooling.

    python flicker_by_luma.py <dump-dir> <clip> [--count 12] [--dump-start 36]
                              [--frame-col N]

Pairing comes from the dump's own manifest.txt, which records each frame's source
frame number. Do not guess it from the dump index: on the film dumps the index is two
behind the source, the "+1" that was calibrated on the motion-field dump was applied
here as well, and every film number in BENCHMARK.md was consequently scored against the
wrong reference frame. A one-frame slip inflates static flicker by 7x on a moving clip
and 1.8x on a still one, because the still mask is taken from the reference and a slip
replaces it with cells that are actually moving - see the correction section in
BENCHMARK.md.

The reference is the source frame resampled 2x with Lanczos, the same stand-in the
film section of BENCHMARK.md uses; film has no ground truth. `--score` therefore passes
`reference="surrogate"`, which marks the psnr as agreement with that resampler rather than
quality and prints the plain-resampler family's span beside it - the reason 49.8 dB here
does not mean "good" is that bilinear scores 55.3 dB against the same reference.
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


def decode_all(clip: str) -> list[np.ndarray]:
    """Every frame of the clip, in decode order.

    Used instead of seeking: `set(CAP_PROP_POS_FRAMES, n)` is exact for this clip
    today, but it is not exact for every container this harness reads, and a silent
    one-frame slip is the exact failure this module exists to catch.
    """
    capture = cv2.VideoCapture(clip)
    if not capture.isOpened():
        raise SystemExit(f"cannot open {clip}")
    frames = []
    while True:
        ok, bgr = capture.read()
        if not ok:
            break
        frames.append(om.srgb8_to_float(bgr))
    capture.release()
    if not frames:
        raise SystemExit(f"{clip}: no frames decoded")
    return frames


# Pairing lives in output_metrics now: it is part of deciding whether a psnr means
# anything, and three copies of "which column is the frame number" is three places
# to get it wrong. Re-exported so existing callers keep their import.
frame_column = om.frame_column
manifest_frame_numbers = om.manifest_frame_numbers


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
    parser.add_argument("--score", action="store_true",
                        help="also print the full output_metrics.score() on the aligned pair")
    parser.add_argument("--frame-col", type=int, default=None,
                        help="override the detected manifest column holding the source frame")
    args = parser.parse_args()

    manifest = os.path.join(args.dump, "manifest.txt")
    with open(manifest, "r", encoding="ascii") as handle:
        first = handle.readline().split()
    width, height = int(first[1]), int(first[2])

    out = om.load_rgba16f(args.dump, width, height, args.count, start=args.dump_start)
    with open(manifest, "r", encoding="ascii") as handle:
        rows = [line.split() for line in handle if line.strip()]
    column = args.frame_col if args.frame_col is not None else frame_column(rows)
    frames = manifest_frame_numbers(args.dump, args.dump_start, args.count, column)
    if any(b - a != 1 for a, b in zip(frames, frames[1:])):
        raise SystemExit(f"{args.dump}: the manifest's frames are not consecutive "
                         f"({frames}); the pairing gate needs a contiguous run")

    # One decode; the reference and the gate both read from it. The gate is the
    # only thing standing between this script and a plausible table of nothing:
    # a one-frame slip is worth 28 dB here (49.79 against 21.64 on movie-bar).
    all_frames = decode_all(args.clip)
    source = np.stack([all_frames[n] for n in frames]).astype(np.float32)
    truth = reference(source, (width, height))
    begin = max(0, frames[0] - 1)
    window = np.stack([cv2.resize(f, (width, height), interpolation=cv2.INTER_LANCZOS4)
                       for f in all_frames[begin:frames[0] + args.count + 1]])
    oy = om.luma(out)
    gate = om.pairing_gate(oy, om.luma(window), frames[0] - begin, args.count)
    print(f"manifest pairing: dump {args.dump_start} = source frame {frames[0]} "
          f"(frame number is column {column} of {len(rows[0])}); lead over the next "
          f"best offset {gate['lead']:+.2f} dB"
          + (f" - {gate['note']}" if gate["note"] else ""))
    if gate["ambiguous"]:
        print("WARNING: this clip is too still for the gate to confirm the pairing; "
              "a slip would be invisible here.")

    ty = om.luma(truth)
    still = (np.maximum(np.abs(ty[2:] - ty[1:-1]),
                        np.abs(ty[1:-1] - ty[:-2])) < 1.0)
    shake = np.abs(oy[2:] - 2.0 * oy[1:-1] + oy[:-2])
    shake_ref = np.abs(ty[2:] - 2.0 * ty[1:-1] + ty[:-2])

    still_cells = om.pooled(still.astype(np.float32)) > 0.99
    shake_cells = om.pooled(shake)
    ref_cells = om.pooled(shake_ref)
    level_cells = om.pooled((ty[1:-1] + ty[:-2]) * 0.5)  # 8-bit sRGB luma

    total = float(shake_cells[still_cells].mean()) if still_cells.any() else 0.0
    ref_total = float(ref_cells[still_cells].mean()) if still_cells.any() else 0.0
    print(f"\nstill share of pixels: {still.mean():.3f}   "
          f"static flicker (all): {total:.4f}   "
          f"Lanczos reference: {ref_total:.4f}   "
          f"ratio {total / max(1e-9, ref_total):.2f}x   "
          f"headline psnr: {gate['scan'][0]:.4f}")

    # The whole verdict on the aligned pair, in the same units docs/BENCHMARK.md
    # reports, so one run answers "did the flicker drop and what did it cost".
    # The reference is a resample of the same input, so the psnr is marked
    # unusable and printed with the resampler family's span beside it: 49.8 dB
    # reads as excellent until "bilinear also scores 55.3" is on the same line.
    if args.score:
        result = om.score(truth, out, "surrogate", low_res=source)
        keys = ("psnr", "band_low", "band_mid", "band_high", "detail",
                "static_flicker", "ghost_leak")
        print("  " + "  ".join(f"{k}={result[k]:.4f}" for k in keys))
        print(f"  psnr_usable={result['psnr_usable']} "
              f"(reference={result['reference_kind']}), family "
              + "/".join(f"{k} {v:.2f}" for k, v in result["psnr_family"].items())
              + f" -> span {result['psnr_family_max'] - result['psnr_family_min']:.2f} dB, "
              f"this arm is {result['psnr_family_verdict']}")

    # The reference column is the point of the table: a bucket is only a defect if it
    # reads above what a plain Lanczos resample of the same frames does there.
    print("\n  luma bucket   static px   share   flicker   reference   ratio  "
          "share of total")
    for low, high in BUCKETS:
        inside = still_cells & (level_cells >= low) & (level_cells < high)
        count = int(inside.sum())
        if count == 0:
            continue
        mean = float(shake_cells[inside].mean())
        theirs = float(ref_cells[inside].mean())
        weight = count / max(1, int(still_cells.sum()))
        print(f"  {low:3d}-{high:3d}      {count:9d}   {weight:5.3f}   {mean:8.4f}   "
              f"{theirs:9.4f}   {mean / max(1e-9, theirs):5.2f}x   "
              f"{mean * weight / max(1e-9, total):9.3f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
