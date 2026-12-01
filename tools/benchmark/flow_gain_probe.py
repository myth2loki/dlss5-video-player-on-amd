#!/usr/bin/env python3
"""How much does a motion field actually change the neural render?

Compares rendered outputs two ways, both measured from the output frames
themselves rather than from a stored report:

  difference - PSNR between the two arms' outputs. This is the literal answer
               to "how different do the pictures look".
  gain       - each arm scored against the camera-original source; the delta
               between those two PSNRs is the quality claim. A field can change
               pixels a lot while making neither picture better.

The gate is the one docs/BENCHMARK-METRIC-VALIDITY-zh.md fixed for guide-field
changes: at least 2/3 of the segments agree in sign AND each segment moves more
than 0.05 dB. A whole-clip mean is not evidence; the spread lives between shots.
Segments are four equal ranges of the decoded frames, as analyze.py scores them.

Usage:
  python tools/benchmark/flow_gain_probe.py
  python tools/benchmark/flow_gain_probe.py --clips real-game-cuts --arms ab-vme ab-zero
"""

from __future__ import annotations

import argparse
import json
import math
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
FFMPEG = REPO / "external/ffmpeg/bin/ffmpeg.exe"
CORPUS = REPO / "build-upscaling/benchmark-corpus"
RUNS = REPO / "build-upscaling/benchmark-work/runs"
OUT = REPO / "build-upscaling/benchmark-work/flow-gain"

SEGMENTS = 4
SIGNIFICANT_DB = 0.05
AGREEMENT = 2 / 3


def frame_mse(a: Path, b: Path) -> list[float]:
    """Per-frame luma MSE of two rendered clips, in 8-bit grey levels."""
    if not a.is_file() or not b.is_file():
        raise FileNotFoundError(f"missing render: {a} or {b}")
    cmd = [
        str(FFMPEG), "-hide_banner", "-loglevel", "error",
        "-i", str(a), "-i", str(b),
        "-filter_complex", "[0:v][1:v]psnr=stats_file=-",
        "-f", "null", "-",
    ]
    done = subprocess.run(cmd, capture_output=True, text=True)
    if done.returncode != 0:
        raise RuntimeError(f"psnr failed ({done.returncode}): {done.stderr.strip()[:400]}")
    values: list[float] = []
    for line in done.stdout.splitlines():
        if not line.startswith("n:"):
            continue
        fields = {}
        for token in line.split():
            if ":" in token:
                key, value = token.split(":", 1)
                fields[key] = value
        if "mse_y" not in fields:
            continue
        values.append(float(fields["mse_y"]))
    if not values:
        raise RuntimeError(f"no psnr frames parsed from {a.name} vs {b.name}")
    return values


def pooled_psnr(mse: list[float]) -> float:
    """Pooled-MSE PSNR, the aggregation docs/BENCHMARK-METRIC-VALIDITY-zh.md uses."""
    mean = sum(mse) / len(mse)
    return math.inf if mean == 0 else 10.0 * math.log10(255.0 * 255.0 / mean)


def rms_levels(mse: list[float]) -> float:
    return math.sqrt(sum(mse) / len(mse))


def split(values: list[float], count: int) -> list[list[float]]:
    """Equal ranges, matching analyze.py's per-shot scoring granularity."""
    n = len(values)
    return [values[i * n // count:(i + 1) * n // count] for i in range(count)]


def render(clip: str, arm: str) -> Path:
    return RUNS / f"{clip}__{arm}__1" / "output.mkv"


def measure(clip: str, arms: list[str]) -> dict:
    source = CORPUS / f"{clip}.mkv"
    reference = render(clip, "ab-cpu")
    base_mse = frame_mse(source, reference)
    base_db = pooled_psnr(base_mse)
    result = {
        "clip": clip,
        "frames": len(base_mse),
        "reference": "ab-cpu (CPU analysis grid)",
        "reference_psnr_db": base_db,
        "arms": {},
    }
    for arm in arms:
        candidate = render(clip, arm)
        if not candidate.is_file():
            result["arms"][arm] = {"missing": str(candidate)}
            continue
        between = frame_mse(reference, candidate)
        to_source = frame_mse(source, candidate)
        if len(to_source) != len(base_mse):
            raise RuntimeError(f"{clip}/{arm}: {len(to_source)} frames vs {len(base_mse)}")
        # Skip frame 1: both arms start from a history reset, so it is identical
        # by construction and would dilute every segment with an infinite PSNR.
        a, b = base_mse[1:], to_source[1:]
        per_segment = []
        for sa, sb in zip(split(a, SEGMENTS), split(b, SEGMENTS)):
            per_segment.append(pooled_psnr(sb) - pooled_psnr(sa))
        signed = [d for d in per_segment if abs(d) > SIGNIFICANT_DB]
        positive = sum(1 for d in per_segment if d > 0)
        negative = sum(1 for d in per_segment if d < 0)
        agree = max(positive, negative) / len(per_segment) >= AGREEMENT
        all_significant = len(signed) == len(per_segment)
        verdict = "PASS" if agree and all_significant else "no measurable gain"
        result["arms"][arm] = {
            "difference_psnr_db": pooled_psnr(between),
            "difference_rms_luma_levels": rms_levels(between),
            "identical_frames": sum(1 for m in between if m == 0),
            "total_frames": len(between),
            "gain_db": pooled_psnr(to_source) - base_db,
            "gain_per_segment_db": per_segment,
            "segments_same_sign": f"{max(positive, negative)}/{len(per_segment)}",
            "segments_over_threshold": f"{len(signed)}/{len(per_segment)}",
            "verdict": verdict,
        }
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--clips", nargs="+", default=["real-game-cuts", "real-game-motion", "real-film-cuts"])
    parser.add_argument("--arms", nargs="+", default=["ab-vme", "ab-vme-med", "ab-zero", "ab-neg"])
    parser.add_argument("--json", action="store_true", help="print the full result as JSON")
    args = parser.parse_args()
    if not FFMPEG.is_file():
        print(f"ffmpeg not found: {FFMPEG}", file=sys.stderr)
        return 2
    OUT.mkdir(parents=True, exist_ok=True)
    all_results = [measure(clip, args.arms) for clip in args.clips]
    (OUT / "flow_gain.json").write_text(json.dumps(all_results, indent=2), encoding="utf-8")
    if args.json:
        print(json.dumps(all_results, indent=2))
        return 0
    for r in all_results:
        print(f"\n{r['clip']}  ({r['frames']} frames, ab-cpu vs source {r['reference_psnr_db']:.3f} dB)")
        print(f"{'arm':<16}{'A-vs-B dB':>12}{'rms luma':>11}{'gain dB':>10}{'segments':>22}  verdict")
        for arm, v in r["arms"].items():
            if "missing" in v:
                print(f"{arm:<16}  MISSING {v['missing']}")
                continue
            segs = ", ".join(f"{d:+.3f}" for d in v["gain_per_segment_db"])
            print(f"{arm:<16}{v['difference_psnr_db']:>12.2f}"
                  f"{v['difference_rms_luma_levels']:>11.3f}{v['gain_db']:>+10.3f}"
                  f"  [{segs}]  {v['verdict']}")
        print("  gate: >=2/3 segments same sign AND every segment moves >0.05 dB")
    print(f"\nwrote {OUT / 'flow_gain.json'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
