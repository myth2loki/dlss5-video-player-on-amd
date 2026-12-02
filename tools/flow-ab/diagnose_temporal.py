#!/usr/bin/env python3
"""Locate where a temporal arm loses dB against an independent truth.

"Overshoot" is a specific claim, not a synonym for "detail went up". This
script separates the mechanisms that can produce a low psnr with a *high*
high-frequency energy ratio:

  high-band slope    regression of output high band on truth high band.
                     >1 = amplitude overshoot, <1 = low-pass.
  high-band corr     phase/structure agreement. Energy ratio ~1 with a low
                     correlation means the detail is in the wrong place, not
                     that it is too strong.
  band psnr          which spatial scale actually carries the loss. A loss in
                     band_low is drift/smear, not sharpening.
  shift search       subpixel scan: rules out a systematic registration error.
  low-frequency err  mean and std of the error after a wide Gaussian. A
                     nonzero mean is brightness drift; a large std with a
                     smooth spatial shape is large-scale smear.
  error autocorr     peaks at a nonzero lag are periodic beating (the feather's
                     barbules are quasi-periodic, so a half-pixel残影 shows up
                     as a low-frequency envelope).

Usage:
    python diagnose_temporal.py <shot> <arm-dir> [<arm-dir> ...]
                                [--dump-start 60] [--count 12] [--name ...]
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
import output_metrics as om  # noqa: E402  - also puts ../benchmark on sys.path
import bands  # noqa: E402
import score_runs as sr  # noqa: E402


def load_arm(dump: str, start: int, count: int, truth_dir: str):
    """Return (output luma, truth luma) paired by the dump's own manifest."""
    width, height = sr.size_of(dump)
    numbers = om.manifest_frame_numbers(dump, start, count)
    if any(b - a != 1 for a, b in zip(numbers, numbers[1:])):
        raise SystemExit(f"{dump}: non-consecutive frames {numbers}")
    out = om.luma(om.load_rgba16f(dump, width, height, count, start=start))
    wide, lead = sr.load_wide(truth_dir, int(numbers[0]), count)
    truth = om.luma(wide[lead:lead + count])
    if truth.shape != out.shape:
        raise SystemExit(f"{dump}: {out.shape} against truth {truth.shape}")
    return out, truth, numbers


def high_band_stats(truth: np.ndarray, out: np.ndarray) -> tuple[float, float, float]:
    """Slope, correlation, energy ratio of the output high band vs truth's."""
    slopes, cors, ratios = [], [], []
    for t in range(truth.shape[0]):
        a = bands.split(truth[t])["high"].ravel().astype(np.float64)
        b = bands.split(out[t])["high"].ravel().astype(np.float64)
        cov = np.cov(a, b, bias=True)[0, 1]
        slopes.append(cov / np.var(a))
        cors.append(cov / (a.std() * b.std()))
        ratios.append(b.std() / a.std())
    return float(np.mean(slopes)), float(np.mean(cors)), float(np.mean(ratios))


def shift_search(truth: np.ndarray, out: np.ndarray, span: float = 1.0,
                 step: float = 0.25) -> tuple[float, float, float]:
    """Best horizontal shift on a centre crop; returns (dx, best, at zero)."""
    n, h, w = truth.shape
    y0, y1 = (h - 512) // 2, (h + 512) // 2
    x0, x1 = (w - 512) // 2, (w + 512) // 2
    t = truth[0, y0:y1, x0:x1]
    o = out[0, y0:y1, x0:x1]
    at_zero = om.psnr(o - t)
    best = (0.0, at_zero)
    for dx in np.arange(-span, span + step / 2, step):
        if abs(dx) < step / 4:
            continue
        matrix = np.float32([[1, 0, float(dx)], [0, 1, 0]])
        shifted = cv2.warpAffine(o, matrix, (o.shape[1], o.shape[0]),
                                 flags=cv2.INTER_CUBIC,
                                 borderMode=cv2.BORDER_REFLECT)
        score = om.psnr(shifted - t)
        if score > best[1]:
            best = (float(dx), score)
    return best[0], best[1], at_zero


def low_freq_stats(truth: np.ndarray, out: np.ndarray) -> dict:
    err = out - truth
    blurred = np.stack([cv2.GaussianBlur(e, (0, 0), 8.0) for e in err])
    flat = blurred.ravel()
    mean, std = float(flat.mean()), float(flat.std())
    # Autocorrelation of the low-frequency error, averaged over lags.
    a = blurred[0] - blurred[0].mean()
    norm = float(np.mean(a * a))
    lags = {}
    for lag in (2, 4, 8, 16, 32, 64):
        lags[lag] = float(np.mean(a[:, :-lag] * a[:, lag:]) / norm) if norm else 0.0
    # Per-frame brightness drift.
    drift = [float(e.mean()) for e in err]
    return {"mean": mean, "std": std, "lags": lags, "drift": drift}


def tone_stats(truth: np.ndarray, out: np.ndarray):
    """Fit out = gain*truth + offset globally and per 128-px tile.

    A single global gain means tone/contrast was changed; a wide spread of
    per-tile gains means the structure itself was scrambled - no single
    tone curve can undo it. Also report the psnr after the global fix.
    """
    a = truth.ravel().astype(np.float64)
    b = out.ravel().astype(np.float64)
    gain, offset = np.polyfit(a, b, 1)
    fixed = om.psnr((out - (gain * truth + offset)).astype(np.float32))
    tile_gains = []
    for y in range(0, truth.shape[1], 128):
        for x in range(0, truth.shape[2], 128):
            ta = truth[0, y:y + 128, x:x + 128].ravel().astype(np.float64)
            tb = out[0, y:y + 128, x:x + 128].ravel().astype(np.float64)
            if ta.std() > 3.0:
                tile_gains.append(np.polyfit(ta, tb, 1)[0])
    return gain, offset, fixed, np.array(tile_gains)


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("shot")
    p.add_argument("dumps", nargs="+")
    p.add_argument("--dump-start", type=int, default=60)
    p.add_argument("--count", type=int, default=12)
    p.add_argument("--name", nargs="*", default=None)
    args = p.parse_args()

    truth_dir = os.path.join("outputs", "truth", args.shot)
    names = args.name or [os.path.normpath(d).split(os.sep)[-2] for d in args.dumps]
    for name, dump in zip(names, args.dumps):
        out, truth, numbers = load_arm(dump, args.dump_start, args.count, truth_dir)
        slope, corr, ratio = high_band_stats(truth, out)
        dx, best, at_zero = shift_search(truth, out)
        low = low_freq_stats(truth, out)
        tb = om.split_batch(truth)
        ob = om.split_batch(out)
        bands_psnr = {k: om.psnr(ob[k] - tb[k]) for k in bands.BANDS}
        per = [om.psnr(out[t] - truth[t]) for t in range(args.count)]
        gain, offset, fixed, tiles = tone_stats(truth, out)

        print(f"=== {name}  ({args.shot}, source frames {numbers[0]}..{numbers[-1]}) ===")
        print("  psnr/frame   " + " ".join(f"{x:.2f}" for x in per))
        print("  band psnr    " + "  ".join(f"{k} {v:.2f}" for k, v in bands_psnr.items()))
        print(f"  high slope {slope:.3f}  corr {corr:.3f}  ratio {ratio:.3f}"
              f"   (slope>1 overshoot; low corr + ratio~1 = misplaced detail)")
        print(f"  shift best dx {dx:+.2f} px: {best:.3f} (dx0 {at_zero:.3f}, "
              f"gain {best - at_zero:+.3f} dB)")
        print(f"  low-freq err mean {low['mean']:+.3f}  std {low['std']:.3f}  "
              f"frame drift {min(low['drift']):+.2f}..{max(low['drift']):+.2f}")
        print("  low-freq autocorr " + "  ".join(
            f"lag{k} {v:+.3f}" for k, v in low["lags"].items()))
        print(f"  tone fit out={gain:.3f}*truth{offset:+.2f}: "
              f"psnr after fix {fixed:.2f} (gain {fixed - per[0]:+.2f} dB); "
              f"tile gains p10/p50/p90 "
              f"{np.percentile(tiles, 10):.2f}/{np.median(tiles):.2f}/"
              f"{np.percentile(tiles, 90):.2f}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
