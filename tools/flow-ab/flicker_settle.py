#!/usr/bin/env python3
"""Is the static flicker a steady defect, or a settle after motion stops?

`flicker_by_luma.py` splits the flicker by brightness and reports one number per
bucket. That number averages two very different populations, because its `still`
mask is evaluated per frame pair: a cell that happened to be still in pair *t* but
was moving in pair *t-1* counts as "static", one instance per pair. Those cells are
mid-settle, and they dominate the average.

This script separates the two, and then buckets the flicker mass by how many
consecutive pairs a cell has been still for. If the shimmer is a steady property of
flat dark regions, every bucket looks alike. If it is history settling after motion
stops, the mass piles onto run == 1 and decays from there. Mass share alone cannot
say this - a run length that simply holds most of the instances would hold most of
the mass too - so the run table prints its population share beside the mass share.

    python flicker_settle.py <dump-dir> <clip> [--count 12] [--dump-start 36]
                             [--frame-col N]

Same reference and same metric definitions as `flicker_by_luma.py` (which reuses
`output_metrics.score()` verbatim): Lanczos 2x of the source, 4x4 pooled second
temporal difference, 8-bit sRGB luma.

Read the ratio column, not the flicker column. On `movie-bar` the reference itself
sits at 0.40-0.46 in every bucket, so a bucket reading 0.43 is not a defect.
"""
from __future__ import annotations

import argparse
import os
import sys

import numpy as np
import cv2

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import output_metrics as om  # noqa: E402
from flicker_by_luma import (decode_all, frame_column,  # noqa: E402
                             manifest_frame_numbers, reference)

DARK_LUMA = 24.0  # same threshold the brightness split uses for its first bucket


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("dump")
    parser.add_argument("clip")
    parser.add_argument("--count", type=int, default=12)
    parser.add_argument("--dump-start", type=int, default=36)
    parser.add_argument("--frame-col", type=int, default=None)
    args = parser.parse_args()

    manifest = os.path.join(args.dump, "manifest.txt")
    with open(manifest, "r", encoding="ascii") as handle:
        rows = [line.split() for line in handle if line.strip()]
    width, height = int(rows[0][1]), int(rows[0][2])
    column = args.frame_col if args.frame_col is not None else frame_column(rows)

    out = om.load_rgba16f(args.dump, width, height, args.count, start=args.dump_start)
    frames = manifest_frame_numbers(args.dump, args.dump_start, args.count, column)
    if any(b - a != 1 for a, b in zip(frames, frames[1:])):
        raise SystemExit(f"{args.dump}: the manifest's frames are not consecutive "
                         f"({frames}); the run-length axis needs a contiguous run")

    # Gate, same as flicker_by_luma, and now the same implementation: the
    # manifest's pairing must also be the best one, or the dump and the clip
    # disagree about their frame numbers and every bucket below is fiction.
    all_frames = decode_all(args.clip)
    truth = reference(np.stack([all_frames[n] for n in frames]).astype(np.float32),
                      (width, height))
    begin = max(0, frames[0] - 1)
    window = np.stack([cv2.resize(f, (width, height), interpolation=cv2.INTER_LANCZOS4)
                       for f in all_frames[begin:frames[0] + args.count + 1]])
    oy = om.luma(out)
    gate = om.pairing_gate(oy, om.luma(window), frames[0] - begin, args.count)
    print(f"manifest pairing: dump {args.dump_start} = source frame {frames[0]} "
          f"(frame number is column {column} of {len(rows[0])}); lead {gate['lead']:.2f} dB")
    if gate["ambiguous"]:
        print("WARNING: this clip is too still for the gate to confirm the pairing; "
              "a slip would be invisible here.")

    ty, oy = om.luma(truth), om.luma(out)
    still = (np.maximum(np.abs(ty[2:] - ty[1:-1]),
                        np.abs(ty[1:-1] - ty[:-2])) < 1.0)
    dark_cells = ((om.pooled(still.astype(np.float32)) > 0.99)
                  & (om.pooled((ty[1:-1] + ty[:-2]) * 0.5) < DARK_LUMA))
    d2 = om.pooled(np.abs(oy[2:] - 2.0 * oy[1:-1] + oy[:-2]))
    d2_ref = om.pooled(np.abs(ty[2:] - 2.0 * ty[1:-1] + ty[:-2]))
    error = om.pooled(np.abs(oy[1:-1] - ty[1:-1]))

    steady_cell = dark_cells.all(axis=0)
    transitional_cell = dark_cells.any(axis=0) & ~steady_cell

    print("\npopulation split (a cell is a 4x4 patch; an instance is one cell in one pair)")
    print(f"  {'population':<32}{'cells':>8}{'instances':>11}{'flicker':>9}"
          f"{'reference':>11}{'ratio':>7}")
    for label, cells in (("still in every pair", steady_cell),
                         ("still here, moving elsewhere", transitional_cell)):
        mask = cells[None, :, :] & dark_cells
        if not mask.any():
            continue
        mine, theirs = d2[mask].mean(), d2_ref[mask].mean()
        print(f"  {label:<32}{int(cells.sum()):>8}{int(mask.sum()):>11}"
              f"{mine:>9.3f}{theirs:>11.3f}{mine / max(1e-6, theirs):>6.2f}x")
    print("  (the per-pair-instance average that reads as one number is "
          f"{d2[dark_cells].mean():.3f} over {int(dark_cells.sum())} instances)")

    # Consecutive-still run length, per cell and pair.
    frames = dark_cells.shape[0]
    run = np.zeros(dark_cells.shape, dtype=np.int32)
    streak = np.zeros(dark_cells.shape[1:], dtype=np.int32)
    for t in range(frames):
        streak = np.where(dark_cells[t], streak + 1, 0)
        run[t] = streak

    total_instances = max(1, int(dark_cells.sum()))
    mass = float((d2 * dark_cells).sum())
    print(f"\n{'consecutive still pairs':<24}{'instances':>10}{'pop':>7}"
          f"{'mass':>8}{'flicker':>9}{'reference':>11}{'|out-src|':>11}")
    for r in list(range(1, 7)) + [None]:
        if r is None:
            mask, label = dark_cells & (run >= 7), ">=7 (settled)"
        else:
            mask, label = dark_cells & (run == r), str(r)
        if not mask.any():
            continue
        print(f"  {label:<22}{int(mask.sum()):>10}"
              f"{100.0 * mask.sum() / total_instances:>6.1f}%"
              f"{100.0 * (d2 * mask).sum() / max(1e-9, mass):>7.1f}%"
              f"{d2[mask].mean():>9.3f}{d2_ref[mask].mean():>11.3f}"
              f"{error[mask].mean():>11.3f}")

    print("\nA steady defect spreads across runs; a settle piles onto run 1 and "
          "decays.\nPopulation share is the control: a bucket whose mass share only "
          "matches its\npopulation share explains nothing. The |out-src| column is "
          "the distance from the\nreference and should stay flat if the output is "
          "moving while it settles rather\nthan jumping.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
