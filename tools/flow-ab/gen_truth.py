#!/usr/bin/env python3
"""Stage-2 truth material: a REAL 1920x1080 ground truth and its 2x input clip.

The player's SR switch upscales a local clip 2x (1280x520 -> 2560x1040 in the
stage-1 log), so a 960x540 input gives a 1920x1080 FSR 4 output. Every truth
frame is the high-resolution frame the corresponding input frame was made from;
no arm is used as another arm's reference.

Frames are numbered by SOURCE FRAME, 0-based. The player now writes that same
decoded frame number into output-dump manifest.txt, so truth_NNNNN.png pairs
with out_NNNNN.rgba16f by identity (see align.py) - no global integer offset
scan. 96 frames are generated so the dump can start at frame 60: the same-config
noise floor decayed monotonically with warm-up length (o_pan2 0.369 dB at
frame 36 -> 0.074 dB at frame 48), so the batch now waits for the FSR 4 temporal
history to settle before taking a frame.

The downsample is done in LINEAR light, matching the player: it decodes sRGB to
linear before FSR 4 sees the frame, and our dumped FP16 is linear too. Doing the
reduction in sRGB would bake a different low-frequency baseline into every arm.

Inputs are encoded lossless RGB (libx264rgb -qp 0), as in stage 1: codec noise
would be noise all three arms inherit, and it would differ per run.

That last decision also made the corpus unable to answer the question it is used
for. A 2-tap box downsample (INTER_AREA) is a weak prefilter - it is only -3 dB
at the input's own Nyquist - and -qp 0 adds nothing on top, so a clean shot
carries almost no content above 540p and no noise at all. For a band-limited,
noiseless input the MSE-optimal reconstruction IS a sinc-like kernel, so lanczos
beats a learned upscaler on psnr by construction, and the corpus can only rank
"who is closest to a resample". Real deliveries are neither: whatever scaled the
master to 540p usually had no proper prefilter (aliasing survives), and the
stream is 8-bit 4:2:0 H.264 at a real bitrate (codec noise on top of it).

The `a_`/`c_`/`ac_` shots below are that second corpus, built as a ladder over
the SAME truth. They hold the 1920x1080 original and the motion fixed and change
one property of the input at a time - `a_` aliasing only (no prefilter before the
2x decimation, still lossless), `c_` codec only (AREA downsample, H.264), `ac_`
both - so an arm's gain or loss is attributable to a named cause. They reuse the
clean shots' truth directories via `truth_source` instead of writing the same
PNGs under a second name: the experiment is "same original, worse input", and
two copies would only be two chances to drift apart.

The `n_*` shots are the third corpus and they exist because every shot above
shares one flaw: its plate is a UI screen recording. Bars, text and gradient
backgrounds are edges, not texture, and a 2x2 box of them is a mildly band-limited
signal the way a photograph never is. A `plate` shot takes a real photograph at
4K, cuts a 1:1 3840x2160 window and pans it 1 or 2 OUTPUT pixels per frame, then
box-downsamples each frame 2x to the truth. Two properties are worth naming:

  * the pan is an integer number of MASTER pixels (2 * out_step), so the truth
    frames are exact crops of the photograph - no resampling error is baked into
    the reference, which is the mistake that makes a synthetic pan unusable as
    truth;
  * at 1 output px/frame the INPUT moves exactly half an input pixel per frame.
    That is the classic sub-pixel regime: the four input frames in a 2x2 block
    sample the same texture at four phases, so the information really is there
    to reconstruct, and an upscaler with motion vectors has something to win.

Plates are not committed (18 MB of JPEG); `fetch_plates.py` restores them from
Wikimedia Commons by URL and sha256, and the manifest records the licence.

    python gen_truth.py --out <directory>

Outputs <out>/truth/<shot>/truth_NNNNN.png, <out>/clips/<shot>.mp4 and
<out>/truth.json. Override FFMPEG for another ffmpeg build.
"""
from __future__ import annotations

import argparse
import json
import math
import os
import subprocess

import cv2
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
BENCHMARK = os.path.normpath(os.path.join(HERE, "..", "benchmark"))
# Ship with the repo instead of pointing at a machine-specific rvc install: the
# old absolute default was missing on this host and made clip encoding fail with
# FileNotFoundError after truth PNGs had already been written. Override with the
# FFMPEG environment variable when testing another build.
FFMPEG = os.environ.get("FFMPEG", os.path.normpath(os.path.join(
    HERE, "..", "..", "external", "ffmpeg", "bin", "ffmpeg.exe")))

OUT_W, OUT_H = 1920, 1080
IN_W, IN_H = 960, 540
FRAMES = 96
FPS = 24
DUMP_FROM = 60      # after warm-up; earlier batches used 12 and 36
DUMP_COUNT = 12
# The film master these two windows are cut from. 1280x720 with 2.39:1 bars, so
# the input is 640x360 - both dims a multiple of 8, and the player's
# [Playback] UpscaleHeight has to be 720 for these shots (960x540 shots need
# 1080). `run_output_ab.sh` does not switch it; see docs/BENCHMARK.md.
FILM = os.path.join(HERE, "..", "..", "run-fg", "realclip-5min.mkv")

# Natural masters for `kind: "plate"` shots. Not committed; `fetch_plates.py`
# restores them from the URLs and sha256s pinned there.
PLATES = os.path.join(HERE, "plates")


PAD = 800  # >= max pan (8 px/frame) x (frames-1), so the window never runs off

# Six shots, so the >=2/3-same-sign rule has something to work with. Four are
# synthetic pans at 1/2/4/8 OUTPUT pixels per frame - the range where stage 1
# measured the CPU estimator going silent while FFX still reports motion. Two
# were meant to be real film motion with no synthetic movement at all.
SHOTS = [
    {"name": "o_pan1", "kind": "pan", "step": 1, "source_frame": 200},
    {"name": "o_pan2", "kind": "pan", "step": 2, "source_frame": 200},
    {"name": "o_pan4", "kind": "pan", "step": 4, "source_frame": 200},
    {"name": "o_pan8", "kind": "pan", "step": 8, "source_frame": 200},
    # 96-frame real windows: a whole-fixture scan (6-frame-step luma delta)
    # found these two quiet, non-flat stretches. The old 300/470 anchors only
    # had a quiet 36-frame window - at 96 frames they straddle an unlabelled
    # cut (cost 32.6), which would reset FSR 4 history mid-dump.
    #
    # `stable_start` picks the QUIETEST window, and on this fixture the quietest
    # windows are frozen: measured frame-to-frame luma delta is 0.01 at frames
    # 60-71, i.e. a still image. Two of the four shots in the stage-2 corpus
    # therefore carried no motion at all, and "the three arms agree on
    # o_real_a/b" was a comparison of a still frame with itself. They are kept
    # because their truth directories are cited in docs/BENCHMARK.md, and marked
    # `allow_static` so the generator reports the problem instead of refusing to
    # run. Real motion lives in the f_/df_ shots below, which come from the film
    # clip rather than from this fixture.
    {"name": "o_real_a", "kind": "real", "start": 120, "allow_static": True},
    {"name": "o_real_b", "kind": "real", "start": 282, "allow_static": True},

    # --- the degradation ladder (see the module docstring) --------------------
    # Every entry reuses a clean shot's truth frame for frame: same original,
    # same motion, worse input. `prefilter` is what happens before the 2x
    # decimation ("area" = 2-tap box, "point" = no prefilter at all, i.e. the
    # naive scaler that leaves aliasing in), `crf` switches the encoder from
    # lossless RGB to delivered 8-bit 4:2:0 H.264.
    {"name": "a_pan2", "kind": "pan", "step": 2, "source_frame": 200,
     "truth_source": "o_pan2", "prefilter": "point",
     "note": "aliasing only: every other pixel, still lossless"},
    {"name": "c_pan2", "kind": "pan", "step": 2, "source_frame": 200,
     "truth_source": "o_pan2", "prefilter": "area", "crf": 20,
     "note": "codec only: band-limited downscale, then H.264 CRF 20"},
    {"name": "ac_pan2", "kind": "pan", "step": 2, "source_frame": 200,
     "truth_source": "o_pan2", "prefilter": "point", "crf": 20,
     "note": "aliasing and codec, the realistic delivery"},
    {"name": "ac_pan4", "kind": "pan", "step": 4, "source_frame": 200,
     "truth_source": "o_pan4", "prefilter": "point", "crf": 20,
     "note": "the same ladder at 4 output px/frame, where FSR 4 is under load"},
    {"name": "ac_low_pan2", "kind": "pan", "step": 2, "source_frame": 200,
     "truth_source": "o_pan2", "prefilter": "point", "crf": 30,
     "note": "a poor stream: blockier, coarser quantisation"},
    {"name": "ac_real_a", "kind": "real", "start": 120, "allow_static": True,
     "truth_source": "o_real_a", "prefilter": "point", "crf": 20,
     "note": "the frozen window, aliased and compressed: a still image, so it "
             "can only measure spatial metrics"},
    {"name": "ac_real_b", "kind": "real", "start": 282, "allow_static": True,
     "truth_source": "o_real_b", "prefilter": "point", "crf": 20,
     "note": "the second frozen window, aliased and compressed"},

    # --- natural plates: real photographic texture, real 4K above the truth ---
    # Same 2x pair (960x540 -> 1920x1080) as every other shot, so the player's
    # UpscaleHeight=1080 works unchanged. `plate_crop` is the 3840x2160 master
    # window taken at 1:1; the pan is in OUTPUT pixels per frame. Masters have to
    # be >= 4220 px wide for the 2 px/frame rung (3840 + 2*2*95), which is why
    # these are 6K photographs rather than the 4K ones that first looked adequate.
    #
    # n_rock1 pans 1 output px/frame, i.e. half an input pixel: the sub-pixel
    # regime, where the input frames of a 2x2 block sample four phases of the same
    # texture. n_rock2 pans 2 output px (one whole input pixel) over the same
    # window, so that pair differs only in whether the input motion is fractional.
    # n_feather1 pans horizontally across near-vertical barbules - the direction in
    # which the content actually changes, so a motion estimator has to work.
    {"name": "n_rock1", "kind": "plate", "plate": "rock.jpg",
     "plate_crop": (0, 840), "pan": (1.0, 0.0),
     "attribution": "Wikimedia Commons, File:Granite rocks on the coast of "
                    "Curieuse Island - Seychelles - 02.jpg, CC BY-SA 4.0, "
                    "author Jason Raiche",
     "note": "foliage over granite; 1 output px/frame = half an input px"},
    {"name": "n_rock2", "kind": "plate", "plate": "rock.jpg",
     "plate_crop": (0, 840), "pan": (2.0, 0.0),
     "attribution": "Wikimedia Commons, File:Granite rocks on the coast of "
                    "Curieuse Island - Seychelles - 02.jpg, CC BY-SA 4.0, "
                    "author Jason Raiche",
     "note": "same window as n_rock1 at one whole input px/frame"},
    {"name": "n_feather1", "kind": "plate", "plate": "feather.jpg",
     "plate_crop": (1000, 500), "pan": (1.0, 0.0),
     "attribution": "Wikimedia Commons, File:Close up of a feather.jpg, "
                    "CC BY-SA 4.0, author Webbinmaine",
     "note": "bright barbules over soil, half-input-px horizontal motion"},
    {"name": "ac_rock1", "kind": "plate", "plate": "rock.jpg",
     "plate_crop": (0, 840), "pan": (1.0, 0.0), "truth_source": "n_rock1",
     # CRF 26, not the 20 the UI ladder uses: aliased foliage at CRF 20 costs
     # 12.6 Mbit/s, which no 540p delivery carries - the rung would be measuring
     # an input better than the one it claims to model. 26 lands near 3 Mbit/s.
     "prefilter": "point", "crf": 26,
     "attribution": "Wikimedia Commons, File:Granite rocks on the coast of "
                    "Curieuse Island - Seychelles - 02.jpg, CC BY-SA 4.0, "
                    "author Jason Raiche",
     "note": "the n_rock1 pair delivered the way a stream delivers it"},

    # A film rung from a real movie is still not here: kUpscaleRungHeights is
    # {1080,1440,2160} with a 3.0x ceiling, so a 3840-wide film needs a 1920-wide
    # input to pair at 2x - i.e. the master must be 4K, and the only film in the
    # tree is 720p. The photographs above fill that hole; `kind: "film"` stays for
    # the day a 4K film master shows up.
]

def srgb_to_linear(x: np.ndarray) -> np.ndarray:
    return np.where(x <= 0.04045, x / 12.92,
                    np.power(np.maximum((x + 0.055) / 1.055, 0.0), 2.4))


def linear_to_srgb(x: np.ndarray) -> np.ndarray:
    x = np.clip(x, 0.0, 1.0)
    return np.where(x <= 0.0031308, x * 12.92,
                    1.055 * np.power(x, 1.0 / 2.4) - 0.055)


def read_frame(cap: cv2.VideoCapture, index: int,
               size: tuple[int, int] = (OUT_W, OUT_H)) -> np.ndarray:
    cap.set(cv2.CAP_PROP_POS_FRAMES, index)
    ok, frame = cap.read()
    if not ok or frame is None:
        raise SystemExit(f"cannot read fixture frame {index}")
    if frame.shape[:2] != (size[1], size[0]):
        frame = cv2.resize(frame, size, interpolation=cv2.INTER_LANCZOS4)
    return frame


def pan_frame(plate: np.ndarray, step: int, t: int) -> np.ndarray:
    """Crop a shifted window out of a reflect-padded plate (no black borders).

    Integer output-pixel shifts keep the truth sharp; the sub-pixel information
    lives in the 2x downsample that produces the input instead.
    """
    ext = cv2.copyMakeBorder(plate, PAD, PAD, PAD, PAD, cv2.BORDER_REFLECT)
    dx = step * t
    return ext[PAD:PAD + OUT_H, PAD + dx:PAD + dx + OUT_W].copy()


def linear_downsample(bgr: np.ndarray, size: tuple[int, int]) -> np.ndarray:
    """Box-downsample in LINEAR light, returning 8-bit sRGB.

    The same transfer `to_input` applies, used for the truth instead of for it: a
    box average of a photograph should be taken where the samples are
    proportional to light, not where the sRGB encoding squeezes the highlights.
    """
    rgb = cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB).astype(np.float32) / 255.0
    low = cv2.resize(srgb_to_linear(rgb), size, interpolation=cv2.INTER_AREA)
    srgb = np.clip(linear_to_srgb(low) * 255.0 + 0.5, 0, 255).astype(np.uint8)
    return cv2.cvtColor(srgb, cv2.COLOR_RGB2BGR)


def plate_frame(master: np.ndarray, origin: tuple[int, int],
                size: tuple[int, int], pan: tuple[float, float],
                t: int) -> np.ndarray:
    """Frame `t` of a pan across a 1:1 window of a photographic master.

    The shift is applied at MASTER resolution (2x the output) and only then
    downsampled. For any whole output-pixel step the master shift is an even
    number of master pixels, so the truth frame is an exact crop of the
    photograph: no interpolation error in the reference, which is the one place
    in this corpus that must not carry the error being measured. Resampling at
    output resolution instead would put a half-pixel blur into every truth frame.
    """
    x = origin[0] + pan[0] * t * 2.0
    y = origin[1] + pan[1] * t * 2.0
    w, h = size[0] * 2, size[1] * 2
    if x == int(x) and y == int(y):
        window = master[int(y):int(y) + h, int(x):int(x) + w]
        if window.shape[:2] != (h, w):
            raise SystemExit(f"plate window runs off the master at frame {t} "
                             f"(needs {w}x{h} at {int(x)},{int(y)})")
    else:
        window = cv2.warpAffine(
            master, np.array([[1, 0, x], [0, 1, y]], np.float64), (w, h),
            flags=cv2.INTER_CUBIC, borderMode=cv2.BORDER_REPLICATE)
    return linear_downsample(window, size)


def to_input(truth_bgr: np.ndarray, prefilter: str = "area",
             size: tuple[int, int] = (IN_W, IN_H)) -> np.ndarray:
    """2x downsample the truth into what the upscaler is handed.

    `area` is the clean corpus: a 2-tap box in linear light. It is *a* low-pass,
    not a good one (-3 dB at the input's Nyquist, so a little aliasing survives
    even here), but it does keep the input's spectrum below its own Nyquist as
    far as the box allows, which is why a sinc-like resampler is near-optimal on
    it. `point` is what a scaler with no prefilter does - take every other pixel
    - and leaves everything above 540p folded back into the baseband. That is the
    case a resampler cannot undo and a content-aware one might.
    """
    rgb = cv2.cvtColor(truth_bgr, cv2.COLOR_BGR2RGB).astype(np.float32) / 255.0
    linear = srgb_to_linear(rgb)
    if prefilter == "area":
        low = cv2.resize(linear, size, interpolation=cv2.INTER_AREA)
    elif prefilter == "point":
        if linear.shape[0] != size[1] * 2 or linear.shape[1] != size[0] * 2:
            raise SystemExit(f"point decimation needs an exact 2x truth, got "
                             f"{linear.shape[1]}x{linear.shape[0]} for {size}")
        low = linear[::2, ::2]
    else:
        raise SystemExit(f"unknown prefilter {prefilter!r}")
    srgb = np.clip(linear_to_srgb(low) * 255.0 + 0.5, 0, 255).astype(np.uint8)
    return cv2.cvtColor(srgb, cv2.COLOR_RGB2BGR)


def encode_clip(path: str, frames: list[np.ndarray], crf: int | None = None,
                size: tuple[int, int] = (IN_W, IN_H)) -> float:
    """Encode the input clip; returns the bitrate the player will actually read.

    `crf=None` is the lossless RGB path the clean shots use. A number switches to
    the format a real 540p delivery uses - 8-bit 4:2:0 H.264 - which is where
    chroma subsampling, DCT ringing and quantisation noise enter the input. Those
    are absent from the truth by definition, so on a `crf` shot an arm can win
    psnr by suppressing them; that is a real quality axis, but the ladder keeps
    the aliasing-only shot separate so the two can be told apart.
    """
    if crf is None:
        codec = ["-c:v", "libx264rgb", "-qp", "0"]
    else:
        codec = ["-c:v", "libx264", "-preset", "medium", "-crf", str(crf),
                 "-pix_fmt", "yuv420p", "-profile:v", "high", "-g", "48"]
    proc = subprocess.Popen(
        [FFMPEG, "-y", "-hide_banner", "-loglevel", "error",
         "-f", "rawvideo", "-pix_fmt", "bgr24", "-s", f"{size[0]}x{size[1]}",
         "-r", str(FPS), "-i", "-"] + codec + [path],
        stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    assert proc.stdin is not None
    for frame in frames:
        proc.stdin.write(np.ascontiguousarray(frame, dtype=np.uint8).tobytes())
    proc.stdin.close()
    err = proc.stderr.read().decode("utf-8", "replace") if proc.stderr else ""
    if proc.wait() != 0:
        raise SystemExit(f"ffmpeg failed for {path}: {err[-400:]}")
    return os.path.getsize(path) * 8.0 / (len(frames) / FPS) / 1000.0


def motion_stats(frames: list[np.ndarray]) -> dict[str, float]:
    """Frame-to-frame luma delta of a shot, on a 240x135 thumbnail.

    `mean` is what tells a motion shot from a still image: the fixture's quiet
    windows read 0.01, its scroll events 20-40, film runs 4-9. Measured rather
    than assumed because `stable_start` maximises stillness, which is how two
    "real motion" shots ended up frozen with nobody noticing.
    """
    small = [cv2.cvtColor(cv2.resize(frame, (240, 135)),
                          cv2.COLOR_BGR2GRAY).astype(np.float32) for frame in frames]
    deltas = [float(np.mean(np.abs(small[i] - small[i - 1])))
              for i in range(1, len(small))]
    return {"mean": round(float(np.mean(deltas)), 2),
            "max": round(float(np.max(deltas)), 2)}


def alias_distance(point_bgr: np.ndarray, area_bgr: np.ndarray) -> float:
    """Luma psnr between the two downsamples of one truth frame.

    A high number means the prefilter changed little and the shot is not really
    aliased; a low one is the aliasing the ladder is meant to introduce. It is
    the only generator-side check that the `a_`/`ac_` shots differ from the clean
    ones at all, so it gets printed rather than assumed.
    """
    a = cv2.cvtColor(point_bgr, cv2.COLOR_BGR2GRAY).astype(np.float32)
    b = cv2.cvtColor(area_bgr, cv2.COLOR_BGR2GRAY).astype(np.float32)
    mse = float(np.mean((a - b) ** 2))
    return 10.0 * math.log10(255.0 ** 2 / mse) if mse > 0 else float("inf")


def stable_start(cap: cv2.VideoCapture, wanted: int, frames: int) -> int:
    """Pick the quietest `frames`-frame window near `wanted` (avoid cuts)."""
    best, best_cost = wanted, float("inf")
    for start in range(max(0, wanted - 60), min(600, wanted + 61), 12):
        cost = 0.0
        prev = None
        for i in range(start, start + frames, 6):
            frame = cv2.resize(read_frame(cap, i), (240, 135))
            small = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY).astype(np.float32)
            if prev is not None:
                cost = max(cost, float(np.mean(np.abs(small - prev))))
            prev = small
        if cost < best_cost:
            best, best_cost = start, cost
    if best_cost > 12.0:
        raise SystemExit(f"no quiet {frames}-frame window near {wanted} (cost {best_cost:.1f})")
    return best


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", default=os.environ.get("FLOWAB_OUTPUTS",
                                                    os.path.join(HERE, "outputs")))
    ap.add_argument("--fixture", default=os.path.join(
        BENCHMARK, "fixtures", "demo-capture-20260912.mp4"))
    ap.add_argument("--frames", type=int, default=FRAMES)
    ap.add_argument("--shots", default="",
                    help="space-separated subset of the shot names (default: all). "
                         "Regenerating one shot is enough to extend a corpus, and a "
                         "full run writes ~1.7 GB of 1920x1080 PNGs - the ladder "
                         "shots write no PNGs at all, they borrow a clean shot's.")
    args = ap.parse_args()
    wanted = args.shots.split()
    unknown = [name for name in wanted if name not in {s["name"] for s in SHOTS}]
    if unknown:
        raise SystemExit(f"unknown shot(s) {unknown}; known: "
                         f"{[s['name'] for s in SHOTS]}")

    truth_root = os.path.join(args.out, "truth")
    clip_root = os.path.join(args.out, "clips")
    os.makedirs(truth_root, exist_ok=True)
    os.makedirs(clip_root, exist_ok=True)

    # One capture per source file, opened on demand: the film shots read another
    # master than the pan shots, and reopening it per shot would re-seek anyway.
    caps: dict[str, cv2.VideoCapture] = {}

    def capture(path: str) -> cv2.VideoCapture:
        if path not in caps:
            opened = cv2.VideoCapture(path)
            if not opened.isOpened():
                raise SystemExit(f"cannot open source: {path}")
            caps[path] = opened
        return caps[path]

    plates: dict[str, np.ndarray] = {}

    def plate_image(shot: dict) -> np.ndarray:
        path = os.path.join(PLATES, shot["plate"])
        if path not in plates:
            image = cv2.imread(path, cv2.IMREAD_COLOR)
            if image is None:
                raise SystemExit(f"cannot read plate {path} - run fetch_plates.py")
            plates[path] = image
        return plates[path]

    frames = args.frames
    manifest = {"size": [OUT_W, OUT_H], "input_size": [IN_W, IN_H],
                "frames": frames, "fps": FPS, "dump_from": DUMP_FROM,
                "dump_count": DUMP_COUNT, "shots": []}
    # A subset run must not erase the shots it did not regenerate: summarize and
    # run_output_ab read the shot list from this file. It is read before the loop
    # because a `truth_source` shot has to take its source window from the shot it
    # borrows its truth from - `stable_start` may have moved that window, and a
    # degradation ladder whose input comes from a different 96 frames than its
    # truth is not a ladder.
    previous = os.path.join(args.out, "truth.json")
    old = {}
    kept = []
    if os.path.isfile(previous):
        with open(previous, "r", encoding="utf-8") as handle:
            old = {s["name"]: s for s in json.load(handle).get("shots", [])}
        if wanted:
            kept = [s for s in old.values()
                    if s["name"] not in wanted
                    # a shot whose PNGs were deleted must not be advertised: the
                    # batch runner iterates this list
                    and os.path.isdir(os.path.join(
                        truth_root, s.get("truth_dir", s["name"])))]
    # Shots generated in THIS run, so a ladder rung can borrow the window of a
    # clean shot that is being built in the same invocation (otherwise a rung
    # would only work if its clean shot had been generated in an earlier run).
    fresh: dict[str, dict] = {}

    def adopted_start(source: str, shot_name: str) -> int:
        """The window the borrowed truth actually came from.

        Not `shot["start"]`: `stable_start` may have moved it, and a ladder whose
        input comes from a different 96 frames than its truth is not a ladder.
        """
        origin = fresh.get(source) or old.get(source)
        if not origin or "start" not in origin:
            raise SystemExit(f"{shot_name} borrows truth from {source}, but neither "
                             f"this run nor {previous} has a start for it")
        return origin["start"]

    for shot in SHOTS:
        if wanted and shot["name"] not in wanted:
            continue
        source = shot.get("truth_source")
        prefilter = shot.get("prefilter", "area")
        crf = shot.get("crf")
        size = tuple(shot.get("out_size", (OUT_W, OUT_H)))
        in_size = (size[0] // 2, size[1] // 2)
        cap = None if shot["kind"] == "plate" else capture(
            shot.get("source", args.fixture))
        if shot["kind"] == "pan":
            plate = read_frame(cap, shot["source_frame"], size)
            truth = [pan_frame(plate, shot["step"], t) for t in range(frames)]
            meta = dict(shot, motion=f"pan {shot['step']} output px/frame")
        elif shot["kind"] == "plate":
            master = plate_image(shot)
            origin = tuple(shot["plate_crop"])
            pan = tuple(shot["pan"])
            # Check the whole pan up front: a window that runs off the master
            # halfway through leaves a half-written truth directory that the next
            # scoring run would happily average over.
            need_w = size[0] * 2 + abs(pan[0]) * 2 * (frames - 1)
            need_h = size[1] * 2 + abs(pan[1]) * 2 * (frames - 1)
            if origin[0] + need_w > master.shape[1] or \
                    origin[1] + need_h > master.shape[0]:
                raise SystemExit(
                    f"{shot['name']}: a {int(need_w)}x{int(need_h)} master window at "
                    f"{origin} does not fit the {master.shape[1]}x{master.shape[0]} "
                    f"plate {shot['plate']}")
            truth = [plate_frame(master, origin, size, pan, t)
                     for t in range(frames)]
            meta = dict(shot, motion=f"plate pan {pan[0]}x{pan[1]} output px/frame, "
                                     f"{master.shape[1]}x{master.shape[0]} master")
        elif shot["kind"] == "film":
            start = adopted_start(source, shot["name"]) if source else shot["start"]
            truth = [read_frame(cap, start + t, size) for t in range(frames)]
            meta = dict(shot, start=start,
                        motion=f"film, {os.path.basename(shot.get('source', FILM))}"
                               f" frame {start}")
        else:
            start = shot["start"]
            if source:
                start = adopted_start(source, shot["name"])
            else:
                start = stable_start(cap, start, frames)
            truth = [read_frame(cap, start + t, size) for t in range(frames)]
            meta = dict(shot, start=start, motion="real film motion (no cut)")
        # A shot that is supposed to carry motion and does not is a still image
        # with a misleading name: that is how two of the four stage-2 shots came
        # to be frozen and nobody noticed. Measured here, stored in the manifest,
        # and fatal unless the shot says it knows.
        meta["motion_stats"] = motion_stats(truth)
        if meta["kind"] not in ("pan", "plate") and meta["motion_stats"]["mean"] < 0.3:
            message = (f"{shot['name']}: frame-to-frame luma delta is "
                       f"{meta['motion_stats']['mean']:.2f} - this window is a still "
                       f"image and cannot measure anything temporal")
            if not shot.get("allow_static"):
                raise SystemExit(message + "; pick another window or set allow_static")
            print("WARNING: " + message)
        meta["truth_dir"] = source or shot["name"]
        meta["degrade"] = {"prefilter": prefilter,
                           "codec": "lossless rgb" if crf is None else f"h264 crf{crf} 4:2:0"}
        if source:
            # The ladder reuses the clean shot's PNGs; only the input differs.
            if not os.path.isdir(os.path.join(truth_root, source)):
                raise SystemExit(f"{shot['name']} borrows truth from {source}, which "
                                 f"is not on disk under {truth_root}")
        else:
            shot_dir = os.path.join(truth_root, shot["name"])
            os.makedirs(shot_dir, exist_ok=True)
            for t, frame in enumerate(truth):
                cv2.imwrite(os.path.join(shot_dir, f"truth_{t:05d}.png"), frame)
        inputs = [to_input(frame, prefilter, in_size) for frame in truth]
        kbps = encode_clip(os.path.join(clip_root, shot["name"] + ".mp4"),
                           inputs, crf, in_size)
        meta["degrade"]["kbps"] = round(kbps)
        if prefilter == "point":
            # How far the no-prefilter input is from the band-limited one, on the
            # first frame. Printed, not stored: it is a sanity check on the shot,
            # not a property any scorer reads.
            area = to_input(truth[0], "area", in_size)
            meta["degrade"]["alias_psnr"] = round(alias_distance(inputs[0], area), 2)
        manifest["shots"].append(meta)
        fresh[shot["name"]] = meta
        alias = (f"aliased {meta['degrade']['alias_psnr']:.1f} dB from the box "
                 f"downsample" if "alias_psnr" in meta["degrade"]
                 else "band-limited input")
        print(f"{shot['name']:<12} {size[0]}x{size[1]}->{in_size[0]}x{in_size[1]} "
              f"{meta['motion_stats']['mean']:>5.2f} d/f  {meta['degrade']['codec']:<18}"
              f" {meta['degrade']['kbps']:>5} kbit/s  {alias}")
    for opened in caps.values():
        opened.release()
    merged = kept + manifest["shots"]
    order = {s["name"]: i for i, s in enumerate(SHOTS)}
    merged.sort(key=lambda s: order.get(s["name"], 99))
    manifest["shots"] = merged
    with open(os.path.join(args.out, "truth.json"), "w", encoding="utf-8") as handle:
        json.dump(manifest, handle, indent=2)
    print(f"wrote {len(manifest['shots'])} shots to {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
