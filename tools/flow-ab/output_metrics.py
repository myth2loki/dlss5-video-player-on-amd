"""Output-frame metrics for the motion-guide A/B (stage 2).

docs/MOTION-GUIDE-AB-zh.md leaves one question open: a better motion field need
not produce a better FSR 4 output, because FSR 4 has its own reprojection and
clamping. Answering it needs the *output frames*, not the field, and a metric
that can tell success from failure.

This module deliberately does NOT use a single head-line PSNR as the verdict.
docs/BENCHMARK-METRIC-VALIDITY-zh.md records why: on this footage the low band
holds 97-99% of the residual, so a real 2 dB mid-band win lands as +0.02 dB in
the head-line, and "smoother" wins flicker/SSIM/dE in every case.

There is a second and worse way for a PSNR to mislead, and `score()` now refuses
to let it happen silently: **a PSNR is only a quality number when the reference is
independent of the arm.** Most material in this tree has no independent reference.
The film clips are real footage at native resolution, upscaled 2x, so the only
thing available to compare against is a resample of the same input. Twelve frames
of `movie-bar`, every reference in the family being a plain resampler of the same
1280x536 input:

    FSR 4 output   vs Lanczos reference   49.79 dB
    bilinear       vs Lanczos reference   55.34 dB
    bicubic        vs Lanczos reference   62.60 dB
    nearest        vs Lanczos reference   47.11 dB

Bilinear agrees with the reference better than the upscaler under test does. The
number is arithmetically right and is being read as the wrong thing: it ranks how
closely each arm imitates Lanczos, and a plain interpolation imitates Lanczos
better by construction. Nothing in 49.79 says the picture is good, and nothing in
21.6 says it is bad - 21.6 is a one-frame pairing slip, below every member of the
family, where no legitimate value exists.

So the reference must be declared, and declaring it is not enough: a directory
called `truth/` can hold a resample too. `runs-reactive-sad/truth/rp01` reads
47.31 dB against `lanczos2x` of the clip it claims to be the truth *for*, with
1.004x its edge energy - it is a construction, and the 36.67 dB it produced was
still agreement with a resampler. `reference="truth"` therefore also needs
`low_res=`, so `reference_authenticity` can check that the reference carries
detail the arm was never given (the fixture corpus reads 29-31 dB / 5.7-6.5x).
`reference="surrogate"` means a resample of the same input: the psnr is then
reported with the family spread beside it and flagged `psnr_usable=False`, because
its absolute value carries no quality signal. Four axes are reported together:

    band.mid / band.high   correctness against a REAL high-resolution ground
                           truth (the frames the player's input was made from)
    detail                 RMS high band of output / truth; guards against
                           winning a temporal metric by blurring
    static_flicker         second temporal difference on regions the truth says
                           are static; the shimmer a viewer sees
    ghost_leak             projection of the output error onto the previous
                           frame's direction, on regions the truth says changed;
                           ~0.2 means 20% of the old frame is still in the new one

`--selftest` is the gate. It injects degradations of known strength into a real
film still and asserts that the metrics respond monotonically, that a blurred
shimmer arm is caught by `detail`, and that an unchanged arm is exactly inert.
Do not use these numbers on real dumps until that gate passes.

Dump format written by the player: out_NNNNN.rgba16f, tightly packed
R16G16B16A16_FLOAT linear light at m_outputW x m_outputH, plus manifest.txt.
Truth frames are 8-bit sRGB PNGs at the same size. Both are converted to a
common 8-bit sRGB luma scale before scoring.
"""
from __future__ import annotations

import argparse
import math
import os
import subprocess
import sys
import tempfile

import cv2
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
BENCHMARK = os.path.normpath(os.path.join(HERE, "..", "benchmark"))
if BENCHMARK not in sys.path:
    sys.path.insert(0, BENCHMARK)
import bands  # noqa: E402  - same three-band split the benchmark uses


# ---------------------------------------------------------------------------
# colour / bands
# ---------------------------------------------------------------------------

def luma(rgb: np.ndarray) -> np.ndarray:
    """Rec.709 luma on an 8-bit sRGB-like RGB float plane (N,H,W,3) -> (N,H,W)."""
    return (rgb[..., 0] * 0.2126 + rgb[..., 1] * 0.7152
            + rgb[..., 2] * 0.0722).astype(np.float32)


def linear_to_srgb8(linear: np.ndarray) -> np.ndarray:
    """FP16 linear light -> 8-bit sRGB scale (not rounded: metrics want float)."""
    x = np.clip(linear, 0.0, 1.0)
    return np.where(x <= 0.0031308, 12.92 * x,
                    1.055 * np.power(x, 1.0 / 2.4) - 0.055) * 255.0


def srgb8_to_float(bgr: np.ndarray) -> np.ndarray:
    return bgr[..., ::-1].astype(np.float32)


def psnr(residual: np.ndarray) -> float:
    mse = float(np.mean(np.square(residual, dtype=np.float32), dtype=np.float64))
    return math.inf if mse <= 1e-12 else 10.0 * math.log10(255.0 * 255.0 / mse)


# ---------------------------------------------------------------------------
# is this PSNR measuring anything?
# ---------------------------------------------------------------------------

REFERENCE_KINDS = ("truth", "surrogate")

# The family a surrogate reference is drawn from: plain resamplers of the same
# low-resolution input. Fixed and small, so the spread means the same thing from
# run to run and can be quoted in a table.
FAMILY = (("nearest", cv2.INTER_NEAREST),
          ("linear", cv2.INTER_LINEAR),
          ("cubic", cv2.INTER_CUBIC))


def family_spread(low_res: np.ndarray, size: tuple[int, int],
                  reference_luma: np.ndarray) -> dict[str, float]:
    """psnr of each plain resampler against the reference, same frames.

    A surrogate reference is itself a member of this family, which is why its
    PSNR has no absolute meaning: the members disagree with each other by as much
    as an arm differs from the reference. On `movie-bar` the family spans
    47.11-62.60 dB, and the FSR 4 output at 49.79 sits inside that span - so the
    number cannot separate it from a bilinear upscale.

    Returns {name: psnr}. `min` of the values is the floor below which no
    correctly-paired arm can land, which makes a one-frame slip arithmetically
    obvious rather than a judgement call.
    """
    spread = {}
    for name, flag in FAMILY:
        up = np.stack([cv2.resize(frame, size, interpolation=flag)
                       for frame in low_res])
        spread[name] = float(psnr(luma(up) - reference_luma))
    return spread


def family_verdict(value: float, spread: dict[str, float]) -> str:
    """What a PSNR against a surrogate can and cannot tell you."""
    low, high = min(spread.values()), max(spread.values())
    if value < low:
        return "below-family"
    if value > high:
        return "above-family"
    return "inside-family"


AUTHENTIC = "independent"
CONSTRUCTED = "construction"

# Where a genuine 2x original lands, against a resample of the input it was
# reduced to. The benchmark fixture reads 31.0 dB / 5.7x; a resample construction
# reads 46-48 dB / 1.00x. The two are an order of magnitude apart on both axes,
# so the thresholds are not a judgement call.
AUTHENTIC_MAX_ROUNDTRIP_PSNR = 40.0
AUTHENTIC_MIN_HF_RATIO = 1.5


def hf_energy(plane: np.ndarray) -> float:
    """Mean Laplacian variance over a batch of luma frames: edge energy."""
    total = 0.0
    for t in range(plane.shape[0]):
        total += float(cv2.Laplacian(plane[t].astype(np.float32), cv2.CV_32F).var())
    return total / max(1, plane.shape[0])


def reference_authenticity(truth: np.ndarray, low_res: np.ndarray,
                           size: tuple[int, int] | None = None) -> dict:
    """Does `truth` hold detail the low-resolution input never had?

    A directory named `truth/` is not evidence. The only thing that makes a
    reference a reference is detail the arm was never given: reduce a genuine
    2560x1440 original to a 1280x720 input and no resample of that input can
    recover it. So compare `truth` against `lanczos2x(low_res)` on two axes:

    * roundtrip psnr - how much truth disagrees with the best plain resample of
      its own input. Real detail costs 10-20 dB here (fixture: 31.0).
    * high-frequency ratio - Laplacian variance, truth over roundtrip. Real
      detail carries 5-6x the edge energy (fixture: 5.67).

    `runs-reactive-sad/truth/rp01` is named truth and fails both: 47.31 dB and
    1.004x, i.e. it is a resample of the same lattice as the clip. Scoring an
    upscaler against it is the surrogate experiment wearing a truth label, and
    the 34 dB it reports is agreement with a resampler, not quality.
    """
    size = size or (truth.shape[2], truth.shape[1])
    roundtrip = np.stack([cv2.resize(frame, size, interpolation=cv2.INTER_LANCZOS4)
                          for frame in low_res])
    roundtrip_psnr = float(psnr(luma(truth) - luma(roundtrip)))
    detail_energy = hf_energy(luma(truth))
    base_energy = hf_energy(luma(roundtrip))
    ratio = detail_energy / max(1e-9, base_energy)
    independent = (roundtrip_psnr <= AUTHENTIC_MAX_ROUNDTRIP_PSNR
                   and ratio >= AUTHENTIC_MIN_HF_RATIO)
    return {"verdict": AUTHENTIC if independent else CONSTRUCTED,
            "roundtrip_psnr": roundtrip_psnr,
            "hf_ratio": ratio,
            "max_roundtrip_psnr": AUTHENTIC_MAX_ROUNDTRIP_PSNR,
            "min_hf_ratio": AUTHENTIC_MIN_HF_RATIO}


def frame_column(rows: list[list[str]]) -> int:
    """Which manifest column holds the source frame number.

    Position is not stable. The player writes `... flowDumpIndex frameNumber pts
    ...` and the layouts in this tree insert columns around that triple, so the
    frame number sits at column 5 in a nine-column dump and at column 9 in a
    thirteen-column one, where column 5 is a per-frame duration instead.

    "The integer column that advances by one per row" is NOT a valid test, and
    that is the whole reason this function exists in this shape: the flow dump
    index advances by one on every row *including the rows where a frame was
    dropped*, so it passes the test exactly when the true frame column fails it.
    On `runs-reactive-sad/rp01/on` the frames are 14..21, 23, 24, 26, 27: the
    flow index is a clean 13..24, the frame numbers are not, and the old rule
    silently paired every dump with the flow index - one frame early, again.

    What *is* stable is the relation `pts ~= frameNumber * 1e7 / fps`, because the
    pts is in 100 ns ticks on a fixed-rate clip. So look for an adjacent integer
    pair whose ratio is constant across the rows and lands in a sane frame rate.
    The flow index has no such partner; the frame number has its pts beside it.
    """
    if len(rows) < 3:
        raise SystemExit("manifest has too few rows to identify the frame column; "
                         "pass --frame-col")
    for column in range(1, len(rows[0]) - 1):
        try:
            frames = [int(row[column]) for row in rows]
            ticks = [int(row[column + 1]) for row in rows]
        except (ValueError, IndexError):
            continue
        pairs = [(f, t) for f, t in zip(frames, ticks) if f > 0 and t > 0]
        if len(pairs) < 2:
            continue
        ratios = [t / f for f, t in pairs]
        low, high = min(ratios), max(ratios)
        if low <= 0 or high / low > 1.01:
            continue
        fps = 1e7 / (sum(ratios) / len(ratios))
        if 5.0 < fps < 241.0:
            return column
    raise SystemExit("no manifest column pair satisfies pts ~= frame * (1e7/fps); "
                     "this dump may carry no frame-number identity - pass --frame-col")


def manifest_frame_numbers(dump: str, dump_start: int, count: int,
                           column: int | None = None) -> list[int]:
    """The source frame number of each dumped frame, straight from the dump.

    This is the only acceptable way to pair a dump with its reference. The dump
    index is not the frame number: on the film dumps it trails by two, and a
    "+1" calibrated on the *motion-field* dump was applied to the *output* dump,
    which is how every film number in docs/BENCHMARK.md came to be scored against
    the wrong reference frame. One frame of slip is worth 11 dB against real
    truth and 28 dB against a surrogate.
    """
    path = os.path.join(dump, "manifest.txt")
    if not os.path.isfile(path):
        raise SystemExit(f"{path} missing: cannot pair without the dump's own "
                         f"frame numbers")
    with open(path, "r", encoding="ascii") as handle:
        rows = [line.split() for line in handle if line.strip()]
    column = frame_column(rows) if column is None else column
    if column >= len(rows[0]):
        raise SystemExit(f"{path}: column {column} does not exist")
    by_index = {int(row[0]): int(row[column]) for row in rows}
    wanted = range(dump_start, dump_start + count)
    missing = [index for index in wanted if index not in by_index]
    if missing:
        raise SystemExit(f"{path}: no row for dump index {missing[:3]}")
    return [by_index[index] for index in wanted]


def pairing_gate(out_luma: np.ndarray, reference_luma: np.ndarray, start: int,
                 count: int | None = None, margin: float = 3.0) -> dict:
    """Refuse to score unless the dump's first frame is the reference's `start`.

    A slip of one frame costs 5.3-7.0 dB against real truth (the fixture corpus:
    `o_pan2` 29.75 at 0 against 24.46 at -1, `o_pan4` 30.68 against 23.65) and
    28.2 dB against a surrogate (movie-bar: 49.79 against 21.64). The slip is
    smaller against truth only because an arm already sits 30 dB from it, and both
    are far wider than any arm delta in this tree. The two are the same failure -
    the reference is simply a different picture - and neither is subtle, so a wrong
    argmax is a hard error rather than a warning somebody has to notice.

    `margin` is the lead offset 0 must have over the runner-up. Below it the check
    has not decided anything, and that is reported rather than fatal - either
    because the material is too still for a slip to change what is measured, or
    because the output sits so far from the reference that a neighbouring frame
    fits as well as its own.

    That second case is not hypothetical: on the natural-plate corpus the rock
    shot's output lands 21.1 dB from its own frame and 21.2 dB from the one
    before it, because a 1 px pan over foliage moves almost every pixel and the
    optimum is flat to within 0.1 dB - so the argmax goes to the neighbour while
    nothing is wrong. Refusing that would make the gate fire on the corpus it was
    built for. Hence only a *decisive* win for a neighbour (lead >= margin) is
    fatal; below the margin the gate says so and the caller scores the frame the
    manifest names.
    """
    count = count if count is not None else out_luma.shape[0]
    scan: dict[int, float] = {}
    for offset in (-1, 0, 1):
        begin = start + offset
        if begin < 0 or begin + count > reference_luma.shape[0]:
            continue
        scan[offset] = float(np.mean([
            psnr(out_luma[i] - reference_luma[begin + i]) for i in range(count)]))
    if 0 not in scan:
        raise SystemExit(f"pairing gate: reference has no frames at {start}"
                         f"..{start + count - 1}")
    ranked = sorted(scan.items(), key=lambda item: item[1], reverse=True)
    best = ranked[0][0]
    lead = ranked[0][1] - ranked[1][1] if len(ranked) > 1 else float("inf")
    if best != 0 and lead >= margin:
        raise SystemExit(
            f"pairing gate: the dump's frame {start} matches reference frame "
            f"{start + best} better ({scan[best]:.2f} dB) than the frame its own "
            f"manifest names ({scan[0]:.2f} dB). The dump and the reference are "
            f"not the same frames; scoring either would produce a plausible "
            f"table of nothing. Scan: "
            f"{ {k: round(v, 2) for k, v in sorted(scan.items())} }")
    if best == 0:
        note = ("" if lead >= margin else
                f"the runner-up is within {lead:.2f} dB: too still to confirm a slip")
    else:
        note = (f"reference frame {start + best} fits {scan[best] - scan[0]:+.2f} dB "
                f"of the manifest's, which is inside the {margin:.0f} dB the gate "
                f"needs to call a slip; the output is too far from the reference for "
                f"this check to resolve a frame. Scoring the manifest's frame")
    return {"scan": scan, "best": best, "lead": lead,
            "ambiguous": lead < margin, "decisive": best == 0 and lead >= margin,
            "note": note}


def split_batch(plane: np.ndarray) -> dict[str, np.ndarray]:
    """bands.split works on one 2-D luma plane; run it per frame so a whole clip
    cannot be mistaken by cv2 for a many-channel image."""
    return {name: np.stack([bands.split(plane[t])[name] for t in range(plane.shape[0])])
            for name in bands.BANDS}


def pooled(plane: np.ndarray, factor: int = 4) -> np.ndarray:
    """Mean-pool spatially, keeping time: a 2-pixel shimmy is not visible wobble."""
    n, h, w = plane.shape
    h -= h % factor
    w -= w % factor
    return plane[:, :h, :w].reshape(n, h // factor, factor, w // factor, factor).mean(axis=(2, 4))


# ---------------------------------------------------------------------------
# the four axes
# ---------------------------------------------------------------------------

def score(truth: np.ndarray, out: np.ndarray, reference: str | None = None,
          *, low_res: np.ndarray | None = None,
          family: dict[str, float] | None = None) -> dict:
    """truth, out: (N,H,W,3) float32 RGB on an 8-bit sRGB scale.

    `reference` must say what `truth` is, because the answer decides whether the
    psnr column means anything:

    * "truth"     - an independent high-resolution original. psnr is quality,
                    but only once `low_res` proves it: the reference must hold
                    detail the input never had (`reference_authenticity`). A
                    directory called truth/ that is really a resample is refused.
    * "surrogate" - a resample of the same low-resolution input, which is all the
                    film clips can offer. psnr is *agreement with that resampler*
                    and is marked `psnr_usable=False`; `low_res` is then required
                    so the resampler family can be measured and printed beside it.

    There is no default. Every film number in docs/BENCHMARK.md was computed
    without this distinction, which is how 49.79 dB came to be read as "good" and
    21.6 dB as "bad" when the first is agreement with an arbitrary resampler and
    the second is a one-frame pairing slip.
    """
    if reference not in REFERENCE_KINDS:
        raise SystemExit(
            "score() needs reference='truth' (an independent high-resolution "
            "original) or reference='surrogate' (a resample of the same "
            "low-resolution input). Do not guess: the same number means quality "
            "in the first case and agreement-with-a-resampler in the second.")
    if reference == "surrogate" and low_res is None and family is None:
        raise SystemExit(
            "a surrogate reference needs low_res= (the frames the arm was fed) so "
            "the resampler family can be measured, or family= a spread already "
            "measured once for this reference; without either the psnr has no scale "
            "and cannot be reported honestly")

    ty, oy = luma(truth), luma(out)
    tb, ob = split_batch(ty), split_batch(oy)

    result = {"psnr": psnr(oy - ty),
              "psnr_rgb": psnr(out - truth),
              "reference_kind": reference,
              "psnr_usable": False,
              "reference_verified": False}
    if reference == "truth":
        if low_res is None:
            # Usable only after somebody shows the reference is independent, and
            # "it is in a directory called truth" is not that. Left False rather
            # than True-by-default so a forgotten argument cannot upgrade a
            # resample comparison into a quality claim.
            print("WARNING: reference='truth' without low_res= is unverified; "
                  "psnr_usable stays False. Pass the frames the arm was fed.",
                  file=sys.stderr)
        else:
            auth = reference_authenticity(truth, low_res)
            result.update({"reference_verified": True,
                           "reference_verdict": auth["verdict"],
                           "reference_roundtrip_psnr": auth["roundtrip_psnr"],
                           "reference_hf_ratio": auth["hf_ratio"]})
            if auth["verdict"] != AUTHENTIC:
                raise SystemExit(
                    f"the reference is a {auth['verdict']}, not an independent "
                    f"original: it sits {auth['roundtrip_psnr']:.2f} dB from a "
                    f"plain resample of the input (needs "
                    f"<={AUTHENTIC_MAX_ROUNDTRIP_PSNR:.0f} dB) and carries "
                    f"{auth['hf_ratio']:.2f}x its edge energy (needs "
                    f">={AUTHENTIC_MIN_HF_RATIO:.1f}x). Scoring against it "
                    f"measures agreement with a resampler, which is what "
                    f"reference='surrogate' reports honestly.")
            result["psnr_usable"] = True
    if reference == "surrogate":
        # The family depends on the reference alone, not on the arm, so a ladder of
        # arms can measure it once and pass it back in.
        spread = family if family is not None else family_spread(
            low_res, (ty.shape[2], ty.shape[1]), ty)
        result["psnr_family_min"] = min(spread.values())
        result["psnr_family_max"] = max(spread.values())
        result["psnr_family_verdict"] = family_verdict(result["psnr"], spread)
        result["psnr_family"] = spread
    for name in bands.BANDS:
        result["band_" + name] = psnr(ob[name] - tb[name])
    result["detail"] = float(
        np.sqrt(np.mean(np.square(ob["high"], dtype=np.float32), dtype=np.float64))
        / max(1e-6, np.sqrt(np.mean(np.square(tb["high"], dtype=np.float32), dtype=np.float64))))

    # Static mask from the TRUTH, never from the arm: an arm that smears a moving
    # object into a flat plate must not be able to declare itself "static".
    still = (np.maximum(np.abs(ty[2:] - ty[1:-1]),
                        np.abs(ty[1:-1] - ty[:-2])) < 1.0)
    shake = np.abs(oy[2:] - 2.0 * oy[1:-1] + oy[:-2])
    static_cells = pooled(still.astype(np.float32)) > 0.99
    shake_cells = pooled(shake)
    result["static_flicker"] = (float(shake_cells[static_cells].mean())
                               if static_cells.any() else float("nan"))
    result["static_share"] = float(still.mean())

    # Ghost leak. d is what a leftover *previous* frame would add (old - new);
    # e is what the output actually got wrong. Their normalised projection is
    # the fraction of the old frame still present. The sign matters: using
    # (new - old) here made every injected trail read as a NEGATIVE leak, and
    # the first selftest caught it. The common spatial SR error gives a nonzero
    # baseline even on a clean arm; it is arm-independent and cancels when arms
    # are compared, so report deltas against a control arm, not the raw value.
    d = ty[:-1] - ty[1:]
    e = oy[1:] - ty[1:]
    changed = np.abs(d) > 8.0
    if changed.any():
        frac = np.clip((e * d) / (d * d + 1e-3), -1.0, 1.0)
        result["ghost_leak"] = float(frac[changed].mean())
        result["change_share"] = float(changed.mean())
    else:
        result["ghost_leak"] = float("nan")
        result["change_share"] = 0.0
    return result


# ---------------------------------------------------------------------------
# loaders
# ---------------------------------------------------------------------------

def load_rgba16f(directory: str, width: int, height: int, count: int,
                 prefix: str = "out_", stride: int | None = None,
                 start: int = 0) -> np.ndarray:
    """Read out_NNNNN.rgba16f and convert linear FP16 -> 8-bit sRGB RGB float."""
    if stride is None:
        desc = os.path.join(directory, "manifest.txt")
        if os.path.isfile(desc):
            with open(desc, "r", encoding="ascii") as handle:
                lines = [line.split() for line in handle if line.strip()]
            stride = int(lines[0][3]) if lines else width * 8
        else:
            stride = width * 8
    frames = np.empty((count, height, width, 3), dtype=np.float32)
    for index in range(count):
        path = os.path.join(directory, f"{prefix}{index + start:05d}.rgba16f")
        raw = np.fromfile(path, dtype=np.float16)
        expected = stride // 2 * height
        if raw.size != expected:
            raise SystemExit(f"{path}: {raw.size} halves, expected {expected}")
        linear = raw.reshape(height, stride // 2)[:, :width * 4].reshape(height, width, 4)[..., :3]
        frames[index] = linear_to_srgb8(linear.astype(np.float32))
    return frames


def load_truth_pngs(directory: str, count: int, start: int = 0) -> np.ndarray:
    frames = []
    for index in range(count):
        path = os.path.join(directory, f"truth_{index + start:05d}.png")
        image = cv2.imread(path, cv2.IMREAD_COLOR)
        if image is None:
            raise SystemExit(f"missing truth frame: {path}")
        frames.append(srgb8_to_float(image))
    return np.stack(frames).astype(np.float32)


# ---------------------------------------------------------------------------
# self-test: can these numbers tell success from failure?
# ---------------------------------------------------------------------------

def film_still(fixture: str, ffmpeg: str) -> np.ndarray:
    """One real 1920x1080 frame. Never a synthetic periodic test pattern:
    a translated periodic pattern matches itself at zero motion and makes every
    estimator look right (docs/MOTION-GUIDE-AB-zh.md)."""
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "still.png")
        subprocess.run([ffmpeg, "-hide_banner", "-loglevel", "error", "-y",
                        "-i", fixture, "-vf", "select=eq(n\\,300)", "-frames:v", "1", path],
                       check=True)
        image = cv2.imread(path, cv2.IMREAD_COLOR)
    if image is None:
        raise SystemExit("could not extract a still from the fixture")
    return srgb8_to_float(image)


def make_sequence(still: np.ndarray, count: int = 24, pan: int = 2,
                  static_fraction: float = 0.25) -> np.ndarray:
    """Truth: a real film frame panned by `pan` px/frame, with a genuinely static
    left strip. The pan is what makes history reprojection matter; the strip is
    where shimmer is unambiguously a defect."""
    h, w, _ = still.shape
    cut = int(w * static_fraction)
    seq = np.empty((count, h, w, 3), dtype=np.float32)
    for t in range(count):
        shifted = np.roll(still, -pan * t, axis=1)
        shifted[:, :cut] = still[:, :cut]
        seq[t] = shifted
    return seq


def spatial_only(truth: np.ndarray, scale: int = 2) -> np.ndarray:
    """An arm-independent 'clean' stand-in for an SR output: down and back up.
    Real FSR 4 output will differ, but all arms share this fixed error, so the
    *differences* between arms are what the metrics read."""
    h, w = truth.shape[1:3]
    out = np.empty_like(truth)
    for t in range(truth.shape[0]):
        small = cv2.resize(truth[t], (w // scale, h // scale), interpolation=cv2.INTER_AREA)
        out[t] = cv2.resize(small, (w, h), interpolation=cv2.INTER_LANCZOS4)
    return out


def degrade(clean: np.ndarray, kind: str, strength: float) -> np.ndarray:
    out = clean.copy()
    n = out.shape[0]
    if kind == "ghost":
        for t in range(1, n):
            out[t] = (1.0 - strength) * clean[t] + strength * clean[t - 1]
    elif kind == "shimmer":
        # Spatially structured, zero-mean, alternating in time: a plain DC
        # offset survives Gaussian blur, so it cannot demonstrate the "a blurrier
        # arm wins flicker" trap. 4x4 blocks align with the 4x temporal pooling
        # below, so the wobble a viewer sees is preserved by pooling but removed
        # by a sigma=1 blur. Second difference is 4*strength per block.
        h, w = out.shape[1:3]
        yy, xx = np.indices((h, w))
        block = np.where(((yy // 4) + (xx // 4)) % 2 == 0, 1.0, -1.0).astype(np.float32)
        for t in range(n):
            out[t] += (1.0 if t % 2 else -1.0) * strength * block[..., None]
    elif kind == "blur":
        for t in range(n):
            out[t] = cv2.GaussianBlur(out[t], (0, 0), strength)
    elif kind == "shimmer_blur":
        out = degrade(out, "shimmer", strength)
        out = degrade(out, "blur", 1.0)
    elif kind != "clean":
        raise SystemExit("unknown degradation: " + kind)
    return out


def selftest(fixture: str, ffmpeg: str, size: tuple[int, int]) -> int:
    still = film_still(fixture, ffmpeg)
    if size:
        still = cv2.resize(still, size, interpolation=cv2.INTER_AREA)
    truth = make_sequence(still)
    clean = spatial_only(truth)

    arms = [("clean (control)", clean), ("identical (noise floor)", clean.copy())]
    for a in (0.10, 0.20, 0.30):
        arms.append((f"ghost {int(a*100)}%", degrade(clean, "ghost", a)))
    for s in (1.0, 2.0, 4.0):
        arms.append((f"shimmer {s:g}", degrade(clean, "shimmer", s)))
    for s in (0.5, 1.0, 2.0):
        arms.append((f"blur s={s:g}", degrade(clean, "blur", s)))
    arms.append(("shimmer 4 + blur s=1 (trap)", degrade(clean, "shimmer_blur", 4.0)))

    height, width = truth.shape[1:3]
    low = np.stack([cv2.resize(truth[t], (width // 2, height // 2),
                               interpolation=cv2.INTER_AREA)
                    for t in range(truth.shape[0])])
    rows = [(name, score(truth, frames, "truth", low_res=low))
            for name, frames in arms]
    columns = [("psnr", "psnr"), ("band_mid", "mid"), ("band_high", "high"),
               ("detail", "detail"), ("static_flicker", "flicker"),
               ("ghost_leak", "ghost")]
    width = max(len(name) for name, _ in rows) + 2
    print("".ljust(width) + "".join(c[1].rjust(11) for c in columns))
    for name, row in rows:
        print(name.ljust(width) + "".join(f"{row[k]:11.4f}" for k, _ in columns))
    by = dict(rows)
    print(f"\nstatic share {by['clean (control)']['static_share']:.3f}, "
          f"changed share {by['clean (control)']['change_share']:.3f}")

    failures = []

    def check(condition: bool, message: str) -> None:
        if not condition:
            failures.append(message)
        print(("  OK   " if condition else "  FAIL ") + message)

    print("\ndiscrimination checks")
    base = by["clean (control)"]["ghost_leak"]
    ghosts = [by[f"ghost {int(a*100)}%"] for a in (0.10, 0.20, 0.30)]
    check(all(ghosts[i]["ghost_leak"] < ghosts[i + 1]["ghost_leak"] for i in (0, 1)),
          "ghost_leak rises monotonically with injected trail strength")
    check(all(ghosts[i]["psnr"] > ghosts[i + 1]["psnr"] for i in (0, 1)),
          "head-line PSNR falls monotonically with injected trail strength")
    deltas = [g["ghost_leak"] - base for g in ghosts]
    check(all(0.5 * a < d < 1.1 * a for a, d in zip((0.10, 0.20, 0.30), deltas)),
          "ghost_leak delta over control reads the injected fraction (calibration)")
    shimmers = [by[f"shimmer {s:g}"] for s in (1.0, 2.0, 4.0)]
    check(all(shimmers[i]["static_flicker"] < shimmers[i + 1]["static_flicker"]
              for i in (0, 1)),
          "static_flicker rises monotonically with injected shimmer")
    blur = by["blur s=1"]
    check(blur["detail"] < 0.80, "blur is caught by detail (not mistaken for a win)")
    trap = by["shimmer 4 + blur s=1 (trap)"]
    check(trap["static_flicker"] < by["shimmer 4"]["static_flicker"]
          and trap["detail"] < 0.80,
          "blurring a shimmering arm lowers flicker BUT the detail guard catches it")
    same = by["identical (noise floor)"]
    check(all(abs(same[k] - by["clean (control)"][k]) < 1e-9
              for k, _ in columns), "unchanged arm is exactly inert")

    # The reference-validity layer, which is the thing that decides whether any
    # psnr in this file means anything.
    print("\nreference validity")
    check(by["clean (control)"]["psnr_usable"] is True,
          "an independent reference marks its psnr usable")
    check(by["clean (control)"]["reference_verdict"] == AUTHENTIC,
          f"a real original is recognised as such "
          f"({by['clean (control)']['reference_roundtrip_psnr']:.1f} dB, "
          f"{by['clean (control)']['reference_hf_ratio']:.2f}x edge energy)")
    surrogate = score(clean, degrade(clean, "blur", 1.0), "surrogate", low_res=low)
    check(surrogate["psnr_usable"] is False,
          "a resampled reference marks its psnr unusable")
    spread = surrogate["psnr_family"]
    check(spread["nearest"] < spread["linear"] < spread["cubic"],
          "the resampler family is ordered by kernel support (nearest < linear < cubic)")
    span = surrogate["psnr_family_max"] - surrogate["psnr_family_min"]
    check(span > 6.0,
          f"the family span ({span:.1f} dB) dwarfs any arm delta, so no psnr "
          f"inside it can rank an arm")
    # The hole that produced the rp01 mistake: a directory named truth/ whose
    # contents are a resample of the same input. spatial_only() IS that resample.
    try:
        score(spatial_only(truth), clean, "truth", low_res=low)
        refused = False
    except SystemExit:
        refused = True
    check(refused, "a resample passed off as truth is refused, not scored")
    check(score(truth, clean, "truth")["psnr_usable"] is False,
          "truth without low_res is unverified, so psnr_usable stays False")
    try:
        pairing_gate(luma(clean), luma(truth), start=1, count=8)
        slipped = False
    except SystemExit:
        slipped = True
    check(slipped, "pairing_gate rejects a one-frame slip")
    check(pairing_gate(luma(clean), luma(truth), 0, 8)["best"] == 0,
          "pairing_gate accepts the frame its manifest names")
    # An output that sits between two reference frames and slightly closer to the
    # previous one: 0.45 of the next frame is mixed in, which is worth 1.7 dB - under
    # the 3 dB the gate needs to call a slip. Reported, not raised. This is what a
    # natural-plate dump looks like once its distance to the truth (21 dB) exceeds
    # the distance between consecutive frames (20 dB): the argmax wanders onto a
    # neighbour while nothing is wrong.
    ahead = np.concatenate([truth[1:], truth[-1:]], axis=0)
    lagged = 0.55 * truth + 0.45 * ahead
    gate = pairing_gate(luma(lagged), luma(truth), 1, 5)
    check(gate["decisive"] is False and gate["best"] == -1,
          "pairing_gate reports a sub-margin neighbour as undecided, not as a slip "
          f"(lead {gate['lead']:+.2f} dB, argmax at {gate['best']:+d})")

    print("\n" + ("SELFTEST PASS" if not failures else "SELFTEST FAIL: " + "; ".join(failures)))
    return 0 if not failures else 1


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--selftest", action="store_true",
                    help="validate the metrics on injected degradations and exit")
    ap.add_argument("--fixture", default=os.path.join(BENCHMARK, "fixtures", "demo-capture-20260912.mp4"))
    ap.add_argument("--ffmpeg", default=os.environ.get("FFMPEG", os.path.normpath(
        os.path.join(HERE, "..", "..", "external", "ffmpeg", "bin", "ffmpeg.exe"))),
        help="ffmpeg binary; the old F:\\rvc absolute default does not exist on every host")
    ap.add_argument("--size", default="", help="WxH for the selftest still (default: fixture native)")
    ap.add_argument("--truth", help="directory of truth_NNNNN.png")
    ap.add_argument("--arm", help="directory of out_NNNNN.rgba16f")
    ap.add_argument("--clip", help="the clip the arm was fed; without it the "
                                   "reference cannot be shown independent and "
                                   "psnr_usable stays False")
    ap.add_argument("--width", type=int)
    ap.add_argument("--height", type=int)
    ap.add_argument("--count", type=int, default=12)
    ap.add_argument("--start", type=int, default=12,
                    help="source frame index of the first dumped frame (DLSS5_*_DUMP_FROM)")
    ap.add_argument("--offset", type=int, default=0,
                    help="global truth-vs-dump frame shift, from --calibrate")
    ap.add_argument("--calibrate", action="store_true",
                    help="scan offsets -3..3 and report the best luma alignment, then exit")
    args = ap.parse_args()

    if args.selftest:
        size = tuple(int(x) for x in args.size.lower().split("x")) if args.size else ()
        return selftest(args.fixture, args.ffmpeg, size)
    if not (args.truth and args.arm and args.width and args.height):
        raise SystemExit("need --truth --arm --width --height, or --selftest")
    out = load_rgba16f(args.arm, args.width, args.height, args.count, start=args.start)
    # Stage 1 found the player's render-frame counter is not the decoder's frame
    # number (real60 needed -1). Never assume they agree: measure the global
    # integer shift against the truth before scoring any arm.
    if args.calibrate:
        print(f"{'offset':>8} {'luma_mse':>12} {'head_psnr':>12}")
        best = (float("inf"), 0)
        for off in range(-3, 4):
            try:
                trial = load_truth_pngs(args.truth, args.count, start=args.start + off)
            except SystemExit:
                continue
            residual = luma(trial) - luma(out)
            mse = float(np.mean(np.square(residual, dtype=np.float32), dtype=np.float64))
            head = math.inf if mse <= 1e-12 else 10.0 * math.log10(255.0 * 255.0 / mse)
            print(f"{off:8d} {mse:12.3f} {head:12.4f}")
            if mse < best[0]:
                best = (mse, off)
        print(f"best offset = {best[1]} (luma MSE {best[0]:.3f})")
        return 0

    # Pair from the dump's own frame numbers when it carries them. The global
    # offset scan this replaces chose a different value per player process and
    # could flip the sign of an arm delta; --offset survives only as an override
    # for dumps that predate the identity stamp.
    try:
        numbers = manifest_frame_numbers(args.arm, args.start, args.count)
    except SystemExit:
        numbers = None
    if numbers is not None and any(b - a != 1 for a, b in zip(numbers, numbers[1:])):
        raise SystemExit(f"{args.arm}: the manifest's frames are not consecutive "
                         f"({numbers}); the pairing gate needs a contiguous run")
    if numbers is not None:
        base = numbers[0] + args.offset
    else:
        base = args.start + args.offset
        print("note: this dump carries no frame-number identity; pairing falls back "
              "to --start/--offset, and the gate below is the only thing validating it")

    # Load one frame either side so the gate can actually see a slip. The first
    # version of this block loaded exactly `count` truth frames and then asked the
    # gate for offsets -1/0/+1: only 0 was in range, so the gate could never fail.
    lead = 1 if base > 0 else 0
    wide = None
    for tail in (1, 0):
        try:
            wide = load_truth_pngs(args.truth, lead + args.count + tail, start=base - lead)
            break
        except SystemExit:
            if tail == 0:
                raise
    gate = pairing_gate(luma(out), luma(wide), lead, args.count)
    print(f"pairing: dump {args.start} = source frame {base}; lead over the next best "
          f"offset {gate['lead']:.2f} dB"
          f"{' (ambiguous: too still to decide)' if gate['ambiguous'] else ''}")
    truth = wide[lead:lead + args.count]
    if truth.shape != out.shape:
        raise SystemExit(f"shape mismatch: truth {truth.shape}, arm {out.shape}")
    # Without the input the arm was fed there is no way to tell an original from
    # a resample wearing the name, so --clip is what makes psnr_usable=True.
    low = None
    if args.clip:
        cap = cv2.VideoCapture(args.clip)
        if not cap.isOpened():
            raise SystemExit(f"cannot open --clip {args.clip}")
        picked = {}
        for number in range(base, base + args.count):
            cap.set(cv2.CAP_PROP_POS_FRAMES, number)
            ok, frame = cap.read()
            if not ok:
                raise SystemExit(f"{args.clip}: cannot read frame {number}")
            picked[number] = srgb8_to_float(frame)
        cap.release()
        low = np.stack([picked[n] for n in range(base, base + args.count)])
    row = score(truth, out, "truth", low_res=low)
    for key, value in row.items():
        if isinstance(value, float) and not isinstance(value, bool):
            print(f"{key:20s} {value:12.5f}")
        else:
            print(f"{key:20s} {value!s:>12s}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
