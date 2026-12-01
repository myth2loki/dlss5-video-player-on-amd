#!/usr/bin/env python3
"""Summarize the pre-registered multi-clip FG external-MV A/B.

Implements docs/FG-EXTERNAL-MV-AB-zh.md section 10. The two phases are
deliberately separate: section 10.3 requires the noise floor to be printed
in full BEFORE any control-vs-external verdict is produced.

    summarize_movie_ab.py --phase floor
    summarize_movie_ab.py --phase verdict

Run with the Python that has numpy (compare_fg_mv.py needs it).
"""
import argparse
import json
import math
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MAIN = os.path.join(HERE, "runs-movie")
REPEAT = os.path.join(HERE, "runs-movie-repeat")
RETRY = os.path.join(HERE, "runs-movie-retry")
COMPARE = os.path.join(HERE, "compare_fg_mv.py")
SEGS = ["rp01", "rp02", "rp03", "rp04", "rp05", "rp06"]
# Section 10.1: measured 24 fps adjacent-frame motion of each 12-frame window.
MOTION = {"rp01": 2.44, "rp02": 4.97, "rp03": 8.82,
          "rp04": 12.55, "rp05": 16.87, "rp06": 23.06}


def arm(root, seg, name):
    return os.path.join(root, seg, name)


def compare(a, b, display=None):
    cmd = [sys.executable, COMPARE, "--control", a, "--external", b]
    if display and os.path.isdir(display):
        cmd += ["--display", display]
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, errors="replace")
    out = p.stdout
    d = {"rc": p.returncode, "control": a, "external": b}
    for key, pat in [
        ("paired", r"paired frames=(\d+)"),
        ("live", r"valid moving frames=(\d+)"),
    ]:
        m = re.search(pat, out)
        d[key] = int(m.group(1)) if m else None
    for key, pat in [
        ("effect", r"EFFECT:\s+(\d+)/(\d+)"),
        ("gain", r"GAIN:\s+(\d+)/(\d+)"),
        ("flag", r"FLAG CONTROL:.*?(\d+)/(\d+)"),
    ]:
        m = re.search(pat, out)
        d[key] = [int(m.group(1)), int(m.group(2))] if m else None
    m = re.search(r"VERDICT:\s*(.+)", out)
    if m:
        d["verdict"] = m.group(1).strip()
    else:
        m = re.search(r"(INCONCLUSIVE:.*)", out)
        d["verdict"] = m.group(1).strip() if m else "ERROR: " + out.strip()[-160:]
    d["raw"] = out
    return d


def show(tag, seg, d):
    eff = "-" if not d["effect"] else "%d/%d" % tuple(d["effect"])
    gain = "-" if not d["gain"] else "%d/%d" % tuple(d["gain"])
    print("%-6s %-5s %-18s paired=%-4s live=%-4s EFFECT=%-7s GAIN=%-7s %s" % (
        seg, tag, d["rc"], d["paired"], d["live"], eff, gain, d["verdict"]))


def phase_floor():
    print("=== NOISE FLOOR (section 10.3: printed before any arm verdict) ===")
    print("Same configuration, two independent runs. >=1 frame above the EFFECT")
    print("threshold (1% of pixels differing by >6 code values) marks DIRTY.")
    result = {}
    for seg in SEGS:
        c = compare(arm(MAIN, seg, "control"), arm(REPEAT, seg, "control"))
        e = compare(arm(MAIN, seg, "external"), arm(REPEAT, seg, "external"))
        show("ctrl", seg, c)
        show("ext ", seg, e)
        dirty = any((d["effect"] and d["effect"][0] >= 1) or
                    d["verdict"].startswith(("INCONCLUSIVE", "ERROR"))
                    for d in (c, e))
        result[seg] = {"control": c, "external": e, "dirty": dirty}
        print("       -> %s" % ("DIRTY" if dirty else "clean"))
    path = os.path.join(MAIN, "movie-floor.json")
    with open(path, "w", encoding="utf-8") as f:
        json.dump(result, f, ensure_ascii=False, indent=1,
                  default=lambda o: o if isinstance(o, (str, int, float, bool, type(None))) else str(o))
    print("floor written:", path)


def phase_verdict():
    floor_path = os.path.join(MAIN, "movie-floor.json")
    if not os.path.isfile(floor_path):
        sys.exit("run --phase floor first (section 10.3 ordering)")
    with open(floor_path, encoding="utf-8") as f:
        floor = json.load(f)
    print("=== ARM VERDICTS (control vs external, section 4 thresholds unchanged) ===")
    result = {"segments": {}, "motion": MOTION}
    valid = []
    for seg in SEGS:
        disp = arm(MAIN, seg, "display")
        primary = compare(arm(MAIN, seg, "control"), arm(MAIN, seg, "external"),
                          disp if os.path.isdir(disp) else None)
        repro = compare(arm(REPEAT, seg, "control"), arm(REPEAT, seg, "external"))
        show("main", seg, primary)
        show("repr", seg, repro)
        if primary["verdict"].startswith(("INCONCLUSIVE", "ERROR")) or floor[seg]["dirty"]:
            level = "INCONCLUSIVE"
        else:
            level = primary["verdict"]
            valid.append(seg)
        flag = "-"
        if primary["flag"]:
            flag = "%d/%d" % tuple(primary["flag"])
        print("       -> segment verdict: %s   floor=%s   flag_control=%s" % (
            level, "DIRTY" if floor[seg]["dirty"] else "clean", flag))
        result["segments"][seg] = {
            "motion": MOTION[seg], "level": level,
            "primary": primary, "repro": repro,
            "floor_dirty": floor[seg]["dirty"],
        }

    n = len(valid)
    need = int(math.ceil(2.0 / 3.0 * n)) if n else 0
    neg = sum(1 for s in valid
              if result["segments"][s]["level"].startswith(
                  ("external field changed", "no measurable")))
    win = sum(1 for s in valid
              if result["segments"][s]["level"].startswith("measurable gain"))
    if n < 4:
        overall = "INCONCLUSIVE: only %d valid segments (<4)" % n
    elif win >= need:
        overall = ("POSITIVE: >=2/3 segments show measurable gain - real-clip "
                   "validation candidate, NOT a default change")
    elif win == 0 and neg >= need:
        overall = ("NEGATIVE CONFIRMED: >=2/3 segments show no ghosting gain and "
                   "no segment shows measurable gain - keep the default off")
    else:
        overall = "MIXED / INCONCLUSIVE: keep the default off, list segments for targeted re-test"
    result["summary"] = {"valid_segments": n, "need": need,
                         "negative_segments": neg, "gain_segments": win,
                         "overall": overall}
    print("\n=== MULTI-SEGMENT SUMMARY (section 10.4) ===")
    print("N_valid=%d  need=%d  negative=%d  gain=%d" % (n, need, neg, win))
    print("valid segments:", ", ".join(valid))
    print("OVERALL:", overall)
    path = os.path.join(MAIN, "movie-verdict.json")
    with open(path, "w", encoding="utf-8") as f:
        json.dump(result, f, ensure_ascii=False, indent=1,
                  default=lambda o: o if isinstance(o, (str, int, float, bool, type(None))) else str(o))
    print("verdict written:", path)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--phase", choices=["floor", "verdict"], required=True)
    args = ap.parse_args()
    if args.phase == "floor":
        phase_floor()
    else:
        phase_verdict()


if __name__ == "__main__":
    main()
