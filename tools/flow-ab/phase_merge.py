"""How much of the truth can frame stacking recover, given known sub-pixel motion?

The natural-plate corpus (see gen_truth.py) pans a photograph past a fixed output
grid at 1 or 2 OUTPUT pixels per frame. At 960x540 in / 1920x1080 out that is 0.5
or 1.0 INPUT pixels per frame, so the 2x2 box that makes the input samples the
same texture at a different phase every frame. Sub-pixel motion is therefore
present in the input, and in principle a temporal accumulator can use it. The
question this script answers is whether anything downstream of it does.

It does that by constructing the *best case* - iterative back-projection with the
motion known exactly, i.e. the deconvolution an ideal accumulator would have to
perform - and scoring it against the truth the same way the arms are scored:

  * lanczos            one frame, no memory: the stateless baseline
  * merge N frames     back-projection over the last N frames: stacking's ceiling
  * FSR <arm>          what the pipeline actually produced at the same frame

If the merge climbs with N and FSR does not, the detail is in the input and the
accumulator is not extracting it. If the merge also stalls, the input does not
carry the detail at any phase, and no amount of history can help.

Why an iteration sweep instead of one number: a 2-tap box is rank-deficient (it
has a null at the input's Nyquist), so back-projection can drive its data residual
to zero while leaving that null band unconstrained - extra iterations do not add
information, they add plausible invention. N=1 and N=8 have exactly the same free
directions, so scoring them at the *same* iteration counts and taking the same
best-over-schedule keeps the comparison honest: the difference is the constraint
the extra frames add, not the freedom they all share.

Two controls are built in. `n_rock2` pans a whole INPUT pixel per frame, so every
frame samples the same phase; anything the merge gains there is averaging, not
phase diversity. And the x-dir / y-dir columns split edge energy by axis: the pan
is horizontal, so only x can be fed by new phases, and a stacker that "recovers"
detail in both axes is inventing some of it.

    python phase_merge.py --shot n_rock1 --targets 69-71 --frames "1 2 4 8"
"""

import argparse
import json
import os
import sys
import warnings

import cv2
import numpy as np

import output_metrics as om
from flicker_by_luma import decode_all, manifest_frame_numbers

HERE = os.path.dirname(os.path.abspath(__file__))


# sRGB transfer, for the linear-light work. The box that made the input is a
# linear-light average (to_input() in gen_truth.py), so deconvolving the same box
# has to happen where the samples are proportional to light: in sRGB the two-tap
# box is not the operator that was applied.
def srgb_to_linear(x: np.ndarray) -> np.ndarray:
    value = x.astype(np.float32) / 255.0
    return np.where(value <= 0.04045, value / 12.92,
                    np.power(np.maximum((value + 0.055) / 1.055, 0.0), 2.4))


def linear_to_srgb8(linear: np.ndarray) -> np.ndarray:
    value = np.clip(linear, 0.0, 1.0)
    return (np.where(value <= 0.0031308, 12.92 * value,
                     1.055 * np.power(value, 1.0 / 2.4) - 0.055) * 255.0).astype(np.float32)


def scored(truth: np.ndarray, out: np.ndarray, low_res: np.ndarray) -> dict:
    """score() on a single frame.

    A one-frame batch has no consecutive neighbour, so the truth-derived static
    mask is empty and `static_share` is NaN by construction. That is a property of
    the batch size, not of the arm, so the warning is noise here.
    """
    with warnings.catch_warnings():
        warnings.simplefilter("ignore", RuntimeWarning)
        return om.score(truth, out[None], "truth",
                        low_res=low_res[None] if low_res.ndim == 3 else low_res)


def shot_meta(name: str, out_root: str) -> dict:
    with open(os.path.join(out_root, "truth.json"), "r", encoding="utf-8") as handle:
        for shot in json.load(handle)["shots"]:
            if shot["name"] == name:
                return shot
    raise SystemExit(f"{name} is not in {out_root}/truth.json")


def direction_energy(plane: np.ndarray) -> tuple[float, float]:
    """Edge energy along x and along y as two separately comparable numbers.

    A horizontal-only pan feeds phases along x only, so if stacking recovers
    detail the two directions must move differently. The isotropic Laplacian that
    `detail` is built from cannot show that.
    """
    plane = plane.astype(np.float32)
    ex = cv2.Sobel(plane, cv2.CV_32F, 1, 0, ksize=3)
    ey = cv2.Sobel(plane, cv2.CV_32F, 0, 1, ksize=3)
    return float(np.mean(ex * ex)), float(np.mean(ey * ey))


def offsets(count: int, dx: int, dy: int) -> list[tuple[int, int]]:
    """Where each frame's window sits inside the union canvas."""
    base_x = 0 if dx >= 0 else abs(dx) * (count - 1)
    base_y = 0 if dy >= 0 else abs(dy) * (count - 1)
    return [(base_x + i * dx, base_y + i * dy) for i in range(count)]


def merge(frames: list[np.ndarray], size: tuple[int, int], pan: tuple[int, int],
          checkpoints: list[int], step: float | None, trace: bool):
    """IBP over frames whose relative offsets are known exactly.

    The model is the one that produced them: input_t = box2(truth_t) in linear
    light, and truth_{t+1} is truth_t shifted by `pan`. Back-projection alternates
    (a) rendering each frame's predicted input from the current canvas with
    (b) adding the transpose of its residual back, the classical IBP update.
    """
    out_w, out_h = size
    n = len(frames)
    dx, dy = pan
    canvas_w = out_w + abs(dx) * (n - 1)
    canvas_h = out_h + abs(dy) * (n - 1)
    places = offsets(n, dx, dy)

    lin = [srgb_to_linear(f) for f in frames]
    in_w, in_h = frames[0].shape[1], frames[0].shape[0]

    # Seed with every frame upscaled where it belongs, averaged where they overlap.
    # One frame alone would leave the motion margins unobserved, and no
    # deconvolution can reconstruct what nothing sampled.
    canvas = np.zeros((canvas_h, canvas_w, 3), dtype=np.float32)
    weight = np.zeros((canvas_h, canvas_w, 1), dtype=np.float32)
    for frame, (ox, oy) in zip(frames, places):
        canvas[oy:oy + out_h, ox:ox + out_w] += cv2.resize(
            srgb_to_linear(frame), (out_w, out_h), interpolation=cv2.INTER_LANCZOS4)
        weight[oy:oy + out_h, ox:ox + out_w] += 1.0
    canvas /= np.maximum(weight, 1.0)

    if step is None:
        step = 1.6 / n
    wanted = sorted(checkpoints)
    shots: dict[int, tuple[np.ndarray, float]] = {}
    residual = []
    for iteration in range(1, max(wanted) + 1):
        total = 0.0
        for frame, (ox, oy) in zip(lin, places):
            crop = canvas[oy:oy + out_h, ox:ox + out_w]
            predicted = cv2.resize(crop, (in_w, in_h), interpolation=cv2.INTER_AREA)
            err = frame - predicted
            total += float(np.mean(err * err))
            # transpose of the box: each input pixel's residual lands on the 2x2
            # block it came from
            canvas[oy:oy + out_h, ox:ox + out_w] += step * cv2.resize(
                err, (out_w, out_h), interpolation=cv2.INTER_NEAREST)
        np.clip(canvas, 0.0, 1.0, out=canvas)
        residual.append(total / n)
        if iteration in wanted:
            ox, oy = places[-1]
            shots[iteration] = (linear_to_srgb8(canvas[oy:oy + out_h, ox:ox + out_w]),
                                residual[-1])
            if trace:
                print(f"      iter {iteration:3d}  input residual "
                      f"{-10.0 * np.log10(max(1e-12, residual[-1])):6.2f} dB")
    return shots, residual


def dump_frames(directory: str) -> tuple[np.ndarray, int]:
    """Every frame of a dump, plus the index of the first one.

    Dumps are written with the player's frame number in the filename and
    `--dump-from` decides where they start (`out_00060.rgba16f` here), so the
    start has to come from the files rather than be assumed to be zero.
    """
    names = [n for n in os.listdir(directory)
             if n.startswith("out_") and n.endswith(".rgba16f")]
    if not names:
        raise SystemExit(f"{directory}: no out_*.rgba16f")
    first = min(int(n[4:9]) for n in names)
    width, height = size_of(directory)
    return om.load_rgba16f(directory, width, height, len(names), start=first), first


def source_frames(directory: str, first: int, count: int) -> list[int]:
    """Source frame number for each dump file, read the way the rest of the harness
    reads it.

    The filename index is NOT the source frame. On this build `out_00060` holds the
    output for source frame 62 - on every plate and pan shot alike, at 1 and at 2
    output pixels per frame, so it is a fixed counter offset in the write path, not
    a spatial shift the motion could explain. `manifest_frame_numbers` derives the
    real number from the pts column; using the filename instead silently scores
    every arm against a frame two positions away, which costs ~3 dB and would look
    like an algorithm result.
    """
    numbers = manifest_frame_numbers(directory, first, count, None)
    if any(b - a != 1 for a, b in zip(numbers, numbers[1:])):
        raise SystemExit(f"{directory}: manifest frames are not consecutive: {numbers}")
    return numbers


def size_of(directory: str) -> tuple[int, int]:
    with open(os.path.join(directory, "manifest.txt"), "r", encoding="ascii") as handle:
        for line in handle:
            if line.strip():
                return int(line.split()[1]), int(line.split()[2])
    raise SystemExit(f"{directory}/manifest.txt has no header")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--shot", required=True)
    parser.add_argument("--clip", default=None,
                        help="override the clip (to stack a re-encode of the same "
                             "shot, e.g. one with codec noise)")
    parser.add_argument("--targets", default="69-71",
                        help="frames to score, as 'first-last'; each needs N-1 "
                             "frames of history behind it")
    parser.add_argument("--frames", default="1 2 4 8",
                        help="history lengths to try, space separated")
    parser.add_argument("--checkpoints", default="5 10 20 40",
                        help="iteration counts at which each fusion is scored")
    parser.add_argument("--step", type=float, default=None)
    parser.add_argument("--out-root", default=os.path.join(HERE, "outputs"))
    parser.add_argument("--arm-root", default=os.path.join(HERE, "runs-degrade"))
    parser.add_argument("--arms", default="plain select sub",
                        help="FSR arms to compare against; empty for none")
    parser.add_argument("--trace", action="store_true")
    parser.add_argument("--dump-dir", default=None,
                        help="write a 1:1 crop comparison PNG here")
    args = parser.parse_args()

    meta = shot_meta(args.shot, args.out_root)
    clip = args.clip or os.path.join(args.out_root, "clips", args.shot + ".mp4")
    truth_dir = os.path.join(args.out_root, "truth", meta.get("truth_dir", args.shot))
    pan = meta.get("pan", (1.0, 0.0))
    if pan[1] != 0 or pan[0] != int(pan[0]):
        raise SystemExit(f"this script needs a whole-pixel horizontal pan, got {pan}")
    dx = int(pan[0])
    first_target, last_target = (int(x) for x in args.targets.split("-"))
    targets = list(range(first_target, last_target + 1))
    lengths = [int(x) for x in args.frames.split()]
    checkpoints = [int(x) for x in args.checkpoints.split()]

    inputs = decode_all(clip)
    out_h, out_w = inputs[0].shape[0] * 2, inputs[0].shape[1] * 2
    print(f"== {args.shot}  pan {dx} output px/frame = {dx / 2:.2f} input px/frame"
          f"  targets {targets[0]}..{targets[-1]}")
    print(f"   input {meta['degrade']['codec']} {meta['degrade']['kbps']} kbit/s, "
          f"truth {out_w}x{out_h} from {meta.get('truth_dir', args.shot)}")

    def evaluate(builder) -> dict:
        """Mean of each metric over the target frames, same frames for every row."""
        acc = {"psnr": [], "detail": [], "band_mid": [], "x": [], "y": []}
        last_image = None
        for target in targets:
            truth = om.load_truth_pngs(truth_dir, 1, start=target)
            image, low = builder(target)
            r = scored(truth, image, low)
            acc["psnr"].append(r["psnr"])
            acc["detail"].append(r["detail"])
            acc["band_mid"].append(r["band_mid"])
            tx, ty = direction_energy(om.luma(truth)[0])
            ex, ey = direction_energy(om.luma(image[None])[0])
            acc["x"].append(ex / tx)
            acc["y"].append(ey / ty)
            if target == targets[-1]:
                last_image = image
        summary = {key: float(np.mean(value)) for key, value in acc.items()}
        summary["image"] = last_image
        return summary

    rows: list[tuple[str, dict]] = []

    def lanczos_at(target):
        frame = inputs[target]
        return cv2.resize(frame, (out_w, out_h), interpolation=cv2.INTER_LANCZOS4), frame

    rows.append(("lanczos 1f", evaluate(lanczos_at)))

    for n in lengths:
        if targets[0] - n + 1 < 0:
            raise SystemExit(f"{n} frames before target {targets[0]} does not exist")
        for steps in checkpoints:
            def builder(target, n=n, steps=steps):
                frames = inputs[target - n + 1:target + 1]
                shots, _ = merge(frames, (out_w, out_h), (dx, 0), [steps],
                                 args.step, args.trace)
                return shots[steps][0], np.stack(frames)
            rows.append((f"merge {n}f @{steps}", evaluate(builder)))

    for arm in args.arms.split() if args.arms.strip() else []:
        dump = os.path.join(args.arm_root, arm, args.shot, "ffx")
        if not os.path.isdir(dump):
            print(f"   {arm}: no dump at {dump}")
            continue
        frames, first_dump = dump_frames(dump)
        if (frames.shape[2], frames.shape[1]) != (out_w, out_h):
            print(f"   {arm}: dump is {frames.shape[2]}x{frames.shape[1]}, "
                  f"not {out_w}x{out_h}")
            continue
        numbers = source_frames(dump, first_dump, len(frames))
        missing = [t for t in targets if t not in numbers]
        if missing:
            print(f"   {arm}: dump covers source frames {numbers[0]}..{numbers[-1]}, "
                  f"missing {missing}")
            continue
        where = {number: index for index, number in enumerate(numbers)}

        def arm_at(target, frames=frames, where=where):
            return frames[where[target]], inputs[target]

        rows.append((f"FSR {arm}", evaluate(arm_at)))

    print(f"\n   {'arm':<15}{'psnr':>8}{'detail':>8}{'band_mid':>10}"
          f"{'x-dir':>8}{'y-dir':>8}")
    for label, r in rows:
        print(f"   {label:<15}{r['psnr']:8.2f}{r['detail']:8.3f}{r['band_mid']:10.2f}"
              f"{r['x']:8.3f}{r['y']:8.3f}")
    print("   x-dir / y-dir = Sobel edge energy relative to the truth; the pan is "
          "along x, so only x")
    print(f"   can be fed by new phases. Each row is a mean over frames "
          f"{targets[0]}..{targets[-1]}.")

    if args.dump_dir:
        os.makedirs(args.dump_dir, exist_ok=True)
        target = targets[-1]
        truth = om.load_truth_pngs(truth_dir, 1, start=target)
        merges = [(label, r) for label, r in rows if label.startswith("merge")]
        best = max(merges, key=lambda row: row[1]["psnr"]) if merges else None
        tiles = [("truth", truth[0])]
        if best is not None:
            tiles.append((best[0], best[1]["image"]))
        tiles += [(label, r["image"]) for label, r in rows
                  if not label.startswith("merge")]
        g = om.luma(truth)[0]
        edge = cv2.blur(np.abs(cv2.Laplacian(g, cv2.CV_32F)), (64, 64))
        cy, cx = np.unravel_index(int(np.argmax(edge)), edge.shape)
        cy = int(np.clip(cy, 90, out_h - 90))
        cx = int(np.clip(cx, 160, out_w - 160))
        strip = []
        for label, image in tiles:
            tile = image[cy - 90:cy + 90, cx - 160:cx + 160]
            tile = np.clip(tile[..., ::-1], 0, 255).astype(np.uint8)
            tile = cv2.resize(tile, (640, 360), interpolation=cv2.INTER_NEAREST)
            for colour, thick in (((0, 0, 0), 3), ((255, 255, 255), 1)):
                cv2.putText(tile, label, (8, 24), cv2.FONT_HERSHEY_SIMPLEX, 0.6,
                            colour, thick, cv2.LINE_AA)
            strip.append(tile)
        while len(strip) % 2:
            strip.append(np.zeros_like(strip[0]))
        grid = np.vstack([np.hstack(strip[i:i + 2]) for i in range(0, len(strip), 2)])
        path = os.path.join(args.dump_dir, f"{args.shot}_crop.png")
        cv2.imwrite(path, grid)
        print(f"   crop comparison -> {path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
