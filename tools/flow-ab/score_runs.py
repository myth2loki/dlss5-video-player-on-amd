#!/usr/bin/env python3
"""Score several dump directories against the same clip, one row each.

`flicker_by_luma.py --score` answers that for one arm and re-decodes the clip every
time. A ladder is eight to twelve arms, so this decodes once and then walks the
runs. The pairing is taken from each dump's own manifest, exactly as in
`flicker_by_luma.manifest_frame_numbers`, and `output_metrics.pairing_gate` then
refuses the run outright if the manifest's frame is not the best match - a
one-frame slip is worth 28 dB against a surrogate and 5-7 dB against real truth,
both far wider than any arm delta here, so it is an error, not a caveat.

`--truth <dir>` switches the reference from a resample of the clip to a real
original, and then the psnr is quality rather than agreement. The same `low_res`
that the authenticity check needs is the clip itself, so the two are always
available together; a corpus that turns out to be a resample is refused by
`output_metrics.reference_authenticity` instead of being scored.

Without `--truth` the reference is Lanczos 2x of the same low-resolution input, because
film has no ground truth. `score()` is then called with `reference="surrogate"`, and the
psnr column is **agreement with that resampler, not quality**: the plain-resampler
family spans more than ten dB against the same reference, so no absolute value in
that span ranks an arm. Deltas between arms still read; the header prints the span
so nobody mistakes the absolute number for a grade.

    python score_runs.py <clip> <dump-dir> [<dump-dir> ...] [--label a b c]
                         [--dump-start 36] [--count 12] [--first-row] [--frame-col N]
                         [--truth <truth-dir>]

`--first-row` scores a single frame pair instead of the twelve, for arms that only
dumped one frame; it is not comparable with the twelve-frame rows, so the header
says which it printed.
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
from flicker_by_luma import (decode_all, manifest_frame_numbers,  # noqa: E402
                             reference)

KEYS = ("psnr", "band_low", "band_mid", "band_high", "detail",
        "static_flicker", "ghost_leak")


def size_of(dump: str) -> tuple[int, int]:
    with open(os.path.join(dump, "manifest.txt"), "r", encoding="ascii") as handle:
        first = handle.readline().split()
    return int(first[1]), int(first[2])


def load_wide(directory: str, base: int, count: int) -> tuple[np.ndarray, int]:
    """`count` truth frames plus one either side, so the gate can see a slip.

    The tail frame may not exist at the end of a corpus; drop it rather than
    refuse, because a slip towards a frame that is not there cannot be scored
    either way.
    """
    lead = 1 if base > 0 else 0
    for tail in (1, 0):
        try:
            return om.load_truth_pngs(directory, lead + count + tail,
                                      start=base - lead), lead
        except SystemExit:
            if tail == 0:
                raise
    raise AssertionError("unreachable")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("clip")
    parser.add_argument("dumps", nargs="+")
    parser.add_argument("--label", nargs="*", default=None)
    parser.add_argument("--dump-start", type=int, default=36)
    parser.add_argument("--count", type=int, default=12)
    parser.add_argument("--frame-col", type=int, default=None)
    parser.add_argument("--truth", default=None,
                        help="directory of truth_NNNNN.png; switches the reference "
                             "from a resample of the clip to a real original")
    parser.add_argument("--first-row", action="store_true",
                        help="score one frame pair only (arms that dumped a single frame)")
    args = parser.parse_args()

    count = 1 if args.first_row else args.count
    labels = args.label or [os.path.basename(os.path.dirname(d)) if
                            os.path.basename(d) == "ffx" else os.path.basename(d)
                            for d in args.dumps]
    if len(labels) != len(args.dumps):
        raise SystemExit(f"{len(labels)} labels for {len(args.dumps)} dumps")

    width, height = size_of(args.dumps[0])
    for dump in args.dumps[1:]:
        if size_of(dump) != (width, height):
            raise SystemExit(f"{dump}: {size_of(dump)} against {width}x{height}")

    # One decode of the clip. The low-resolution frames are kept, not their
    # upsampled copies: a 12-frame window is resampled per arm, which is four
    # times cheaper than holding 72 Lanczos frames for the whole clip.
    frames = decode_all(args.clip)

    print(f"{args.clip} -> {width}x{height}, {count} frame pair"
          f"{'' if count == 1 else 's'}, dump index starts at {args.dump_start}")
    if args.truth:
        print(f"reference: {args.truth} (an independent high-resolution original; "
              f"psnr is quality, and the\n           authenticity check below proves "
              f"it holds detail the input never had)\n")
    else:
        print("reference: Lanczos 2x of the same input - psnr here is agreement with "
              "a resampler,\n           not quality; the family span printed below is "
              "the range in which it ranks nothing.\n")

    header = f"{'arm':<18}" + "".join(f"{k:>15}" for k in KEYS)
    print(header)
    print("-" * len(header))
    reported = False
    family = None
    for label, dump in zip(labels, args.dumps):
        numbers = manifest_frame_numbers(dump, args.dump_start, count, args.frame_col)
        if any(b - a != 1 for a, b in zip(numbers, numbers[1:])):
            raise SystemExit(
                f"{dump}: the manifest's frames are not consecutive ({numbers}); the "
                f"pairing gate and the temporal metrics both assume a contiguous run")
        out = om.load_rgba16f(dump, width, height, count, start=args.dump_start)
        oy = om.luma(out)
        low = np.stack([frames[n] for n in numbers])
        if args.truth:
            wide, lead = load_wide(args.truth, numbers[0], count)
            if wide.shape[1:3] != (height, width):
                raise SystemExit(f"{args.truth}: {wide.shape[2]}x{wide.shape[1]} truth "
                                 f"against a {width}x{height} dump")
            gate = om.pairing_gate(oy, om.luma(wide), lead, count)
            truth = wide[lead:lead + count]
            result = om.score(truth, out, "truth", low_res=low)
        else:
            truth = reference(low, (width, height))
            result = om.score(truth, out, "surrogate", low_res=low, family=family)
            family = result["psnr_family"]
        line = f"{label:<18}" + "".join(f"{result.get(k, float('nan')):>15.4f}"
                                        for k in KEYS)
        print(line)

        if not reported:
            if args.truth:
                print(f"\npairing: dump {args.dump_start} = source frame {numbers[0]}; "
                      f"lead {gate['lead']:+.2f} dB"
                      + (f" - {gate['note']}" if gate["note"] else ""))
                print(f"reference authenticity: {result['reference_roundtrip_psnr']:.2f} dB "
                      f"from a plain resample of the input, "
                      f"{result['reference_hf_ratio']:.2f}x its edge energy -> "
                      f"{result['reference_verdict']}")
                print(f"psnr_usable = {result['psnr_usable']} "
                      f"(reference kind: {result['reference_kind']})")
                # A truth reference makes psnr a quality number, but still not a
                # comparable one until something says what a plain resampler
                # scores on the same frames. This is that scale: on the clean
                # fixture corpus lanczos lands ~1 dB ABOVE FSR 4, because an
                # AREA-downsampled lossless input is band-limited and a sinc-like
                # kernel is then the MSE optimum. Reading an arm's row without
                # this line is how "29.75 dB" got called good.
                baseline = om.family_spread(low, (width, height), om.luma(truth))
                print("plain resamplers against that same truth (the scale, not "
                      "arms): " + ", ".join(f"{k} {v:.2f}" for k, v in baseline.items())
                      + "\n")
            else:
                # One gate and one family print for the whole table: every row
                # shares the same clip, and a second gate would only re-measure
                # the decode.
                begin = max(0, numbers[0] - 1)
                window = np.stack([cv2.resize(f, (width, height),
                                              interpolation=cv2.INTER_LANCZOS4)
                                   for f in frames[begin:numbers[0] + count + 1]])
                gate = om.pairing_gate(oy, om.luma(window), numbers[0] - begin, count)
                print(f"\npairing: dump {args.dump_start} = source frame {numbers[0]}; "
                      f"lead {gate['lead']:+.2f} dB"
                      + (f" - {gate['note']}" if gate["note"] else ""))
                spread = result["psnr_family"]
                print("plain-resampler family against that same reference: "
                      + ", ".join(f"{k} {v:.2f}" for k, v in spread.items())
                      + f"  ->  span {result['psnr_family_max'] - result['psnr_family_min']:.2f} dB")
                print(f"psnr_usable = {result['psnr_usable']} "
                      f"(reference kind: {result['reference_kind']}); "
                      f"this arm reads {result['psnr']:.2f} dB = {result['psnr_family_verdict']}\n")
            reported = True
        del out, truth, low
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
