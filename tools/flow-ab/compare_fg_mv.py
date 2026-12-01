#!/usr/bin/env python3
"""Score the external-motion-field A/B on RAW generated island frames.

Pairs dumps BY DECODED FRAME NUMBER (manifest column 10, written by the
player), never by file order: a dropped source frame or a failed island frame
must not turn into a fake delta. Reset frames are excluded - they present no
interpolated midpoint - and a historyGeneration that changes inside the run
forces INCONCLUSIVE rather than a number.

The rules below were written BEFORE any run, in docs/FG-EXTERNAL-MV-AB-zh.md:

  EFFECT  >= 2/3 of paired frames show > 1% of pixels differing by > 6 code
          values between control and external. If not, the arm did nothing
          measurable (the create flag may not be the switch we thought).
  GAIN    >= 2/3 of paired frames have the external arm's overshoot fraction
          at least 0.05 percentage points BELOW control's. Overshoot = a
          generated pixel outside [min(cur,prev)-6, max(cur,prev)+6] on any
          B/G/R channel. This is the ghosting the envelope clamp would hide.
  VALIDITY  A frame whose two sources barely differ is excluded before scoring:
          on a still picture every estimator returns the same image, so that
          frame cannot distinguish success from failure. Only B/G/R count -
          BGRA8 alpha is 0 in the island output and 255 in both sources.

  Only EFFECT+GAIN is a positive result, and even then it is a candidate for
  real-clip validation, NOT a change of the default.

"No difference" and "cannot be determined" are different verdicts.
"""
from __future__ import annotations

import argparse
import json
import math
import os
import sys

try:
    import numpy as np
except ImportError:
    sys.exit("numpy is required (same as tools/flow-ab/align.py and analyze.py). "
             "Point FG_PYTHON at a numpy-capable interpreter, e.g. "
             "/c/Users/Administrator/AppData/Local/Python/bin/python")

TOL = 6                     # code values; below this is encode/dither noise
EFFECT_PCT = 0.01           # 1% of pixels
GAIN_FRACTION = 0.0005      # 0.05 percentage points
MIN_SHARE = 2.0 / 3.0
# VALIDITY PREMISE, not a verdict threshold. If the two source frames are the
# same picture there is no interpolation to judge: every estimator - the
# runtime's own, an external field, or a repeat - returns that same picture.
# A static window therefore cannot distinguish success from failure. Added
# 2026-11-15 after the first harness run landed on frames 120-128 of
# demo-capture-20260912.mp4 (mean |cur-prev| = 0.017) and produced a
# meaningless "no difference". EFFECT/GAIN thresholds are unchanged.
STATIC_MEAN_ABS = 1.0       # code values, mean over B,G,R and all pixels


def load_manifest(directory):
    path = os.path.join(directory, "manifest.txt")
    rows = {}
    with open(path, "r", encoding="ascii", errors="replace") as f:
        for line in f:
            p = line.split()
            if len(p) < 13:
                continue
            row = {
                "index": int(p[0]), "w": int(p[1]), "h": int(p[2]),
                "rowPitch": int(p[3]), "frameId": int(p[4]),
                "intervalMs": float(p[5]), "fgReset": int(p[6]),
                "hasPrev": int(p[7]), "arm": int(p[8]),
                "decoded": int(p[9]), "pts": int(p[10]),
                "historyGeneration": int(p[11]), "srcReset": int(p[12]),
            }
            rows[row["index"]] = row
    # A playback session that never set FrameIdentity reports decoded=0 for
    # every row. Falling back to the dump index is honest only if we say so.
    if rows and all(r["decoded"] == 0 for r in rows.values()):
        return rows, "index (decoded frame numbers were all zero)"
    by_decoded = {}
    for r in rows.values():
        by_decoded[r["decoded"]] = r
    if len(by_decoded) != len(rows):
        return {}, "duplicate decoded frame numbers"
    return by_decoded, "decoded frame number"


def read_bgra(path, w, h, pitch):
    if pitch % 4:
        raise ValueError("row pitch is not a whole number of BGRA pixels")
    data = np.fromfile(path, dtype=np.uint8)
    need = pitch * h
    if data.size < need:
        raise ValueError(f"short file: {data.size} < {need}")
    # B,G,R only. BGRA8's alpha is not colour here: the island writes its
    # midpoint with alpha 0 while both converted sources carry 255. Including
    # that channel made every pixel "outside the envelope" (100% overshoot) on
    # a static clip, i.e. an metric that could not distinguish anything.
    return data[:need].reshape(h, pitch // 4, 4)[:, :w, :3].astype(np.int16)


def frame_metrics(row, directory):
    w, h, pitch = row["w"], row["h"], row["rowPitch"]
    gen = read_bgra(os.path.join(directory, f"gen_{row['index']:05d}.bgra8"), w, h, pitch)
    cur = read_bgra(os.path.join(directory, f"cur_{row['index']:05d}.bgra8"), w, h, pitch)
    out = {"gen": gen, "overshoot": None, "hasPrev": bool(row["hasPrev"]),
           "sourceMotion": None}
    if row["hasPrev"]:
        prev = read_bgra(os.path.join(directory, f"prev_{row['index']:05d}.bgra8"), w, h, pitch)
        out["sourceMotion"] = float(np.abs(cur - prev).mean())
        lo = np.minimum(cur, prev)
        hi = np.maximum(cur, prev)
        outside = ((gen < lo - TOL) | (gen > hi + TOL)).any(axis=2)
        out["overshoot"] = float(outside.mean())
    return out


def required(n):
    return int(math.ceil(MIN_SHARE * n))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--control", required=True, help="arm directory, shipped behaviour")
    ap.add_argument("--external", required=True, help="arm directory, DLSS5_FG_EXTERNAL_MV=1")
    ap.add_argument("--display", help="optional third arm, DLSS5_FG_EXTERNAL_MV=display")
    ap.add_argument("--json", help="write the full per-frame table here")
    args = ap.parse_args()

    ctrl, ctrl_key = load_manifest(args.control)
    ext, ext_key = load_manifest(args.external)
    if not ctrl or not ext or ctrl_key.startswith("duplicate") or ext_key.startswith("duplicate"):
        print("INCONCLUSIVE: a manifest is missing, empty or has duplicate identity")
        return 2
    keys = sorted(set(ctrl) & set(ext))
    usable = []
    for k in keys:
        a, b = ctrl[k], ext[k]
        if a["fgReset"] or b["fgReset"] or a["srcReset"] or b["srcReset"]:
            continue
        if a["w"] != b["w"] or a["h"] != b["h"] or a["rowPitch"] != b["rowPitch"]:
            continue
        usable.append(k)
    generations = {ctrl[k]["historyGeneration"] for k in usable} | \
                  {ext[k]["historyGeneration"] for k in usable}
    if len(generations) > 1:
        print(f"INCONCLUSIVE: historyGeneration changed inside the run {sorted(generations)}; "
              "the island reset and the temporal metrics are not comparable")
        return 2
    if not usable:
        print("INCONCLUSIVE: no paired, non-reset frames")
        return 2

    table = []
    disp, _ = load_manifest(args.display) if args.display else ({}, "")
    for k in usable:
        a, b = ctrl[k], ext[k]
        ma = frame_metrics(a, args.control)
        mb = frame_metrics(b, args.external)
        diff = np.abs(ma["gen"] - mb["gen"])
        diff_pct = float((diff.max(axis=2) > TOL).mean())
        row = {
            "key": k, "decoded": a["decoded"],
            "diff_pct": diff_pct, "mean_abs": float(diff.mean()),
            "control_overshoot": ma["overshoot"], "external_overshoot": mb["overshoot"],
            "sourceMotion": ma["sourceMotion"],
            "intervalMs": a["intervalMs"], "pairing": ctrl_key,
        }
        if args.display and k in disp:
            md = frame_metrics(disp[k], args.display)
            row["display_vs_external_diff_pct"] = float(
                (np.abs(md["gen"] - mb["gen"]).max(axis=2) > TOL).mean())
        table.append(row)

    # A frame whose two sources are the same picture carries no information
    # about interpolation. Exclude it BEFORE scoring, and say so, rather than
    # letting a static window produce a confident-looking "no difference".
    live = [r for r in table
            if r["sourceMotion"] is not None and r["sourceMotion"] >= STATIC_MEAN_ABS]
    effect_n = sum(r["diff_pct"] > EFFECT_PCT for r in live)
    gain_pairs = [r for r in live
                  if r["control_overshoot"] is not None and r["external_overshoot"] is not None]
    gain_n = sum(r["control_overshoot"] - r["external_overshoot"] > GAIN_FRACTION
                 for r in gain_pairs)
    print(f"paired frames={len(table)} (of {len(keys)}), pairing by {ctrl_key}, "
          f"excluded resets/geometry mismatches={len(keys) - len(table)}")
    print(f"valid moving frames={len(live)}, static frames excluded="
          f"{len(table) - len(live)} (mean|cur-prev| < {STATIC_MEAN_ABS})")
    print(f"noise floor: not measured - run one arm twice with the same configuration "
          f"before treating a small delta as a signal")
    print(f"{'frame':>8} {'srcMot':>8} {'diff%':>9} {'mean|d|':>9} "
          f"{'ctrl over%':>11} {'ext over%':>11}")
    for r in table:
        co = "-" if r["control_overshoot"] is None else f"{100 * r['control_overshoot']:.3f}"
        eo = "-" if r["external_overshoot"] is None else f"{100 * r['external_overshoot']:.3f}"
        sm = "-" if r["sourceMotion"] is None else f"{r['sourceMotion']:.3f}"
        flag = "" if r in live else "  STATIC"
        print(f"{r['decoded']:>8} {sm:>8} {100 * r['diff_pct']:>9.3f} {r['mean_abs']:>9.3f} "
              f"{co:>11} {eo:>11}{flag}")
    print(f"EFFECT: {effect_n}/{len(live)} frames above {100 * EFFECT_PCT:.1f}% changed, "
          f"need {required(len(live))}")
    print(f"GAIN:   {gain_n}/{len(gain_pairs)} frames improve overshoot by more than "
          f"{100 * GAIN_FRACTION:.3f} pp, need {required(len(gain_pairs)) if gain_pairs else 0}")
    if args.display:
        matches = sum(r.get("display_vs_external_diff_pct", 1.0) <= EFFECT_PCT for r in live)
        print(f"FLAG CONTROL: display arm matches external on "
              f"{matches}/{len(live)} moving frames")

    if not live:
        verdict = "INCONCLUSIVE: every paired frame is static - this clip window cannot distinguish the arms"
    elif not gain_pairs:
        verdict = "INCONCLUSIVE: no prev_ frames, overshoot cannot be measured"
    elif effect_n < required(len(live)):
        verdict = "no measurable output-frame difference (the field or the create flag had no effect)"
    elif gain_n < required(len(gain_pairs)):
        verdict = "external field changed the output but did not reduce ghosting"
    else:
        verdict = "measurable gain - real-clip validation candidate, NOT a default change"
    print("VERDICT: " + verdict)

    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump({"verdict": verdict, "pairing": ctrl_key, "frames": table,
                       "effect_frames": effect_n, "gain_frames": gain_n}, f, indent=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())
