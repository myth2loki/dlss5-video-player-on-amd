# Neural quality benchmark

_Version stamp retired (old: 0.28.0 / 4f3150a / 2026-10-02). Current version and scope: see the repository README.md._

The benchmark exists to give quality claims a repeatable test set: measured
neural time / FPS / VRAM / flicker / OCR / face consistency / colour shift /
determinism, blind one-pass versus two-pass comparison, and an ablation of
every guide and control. The scripts under
[`tools/benchmark/`](../tools/benchmark/README.md) implement that against the
isolated `NeuralWorker.exe`. This page is what they found; how to run them -
requirements, commands, flags, profiles, metric definitions, output layout and
caveats - is in [`tools/benchmark/README.md`](../tools/benchmark/README.md).

Every measurement on this page was taken against RenoDX 4.70 and DLSS-NR
310.8.0, except the settings table at the end, which was re-measured on the pinned
RenoDX 6.5.3 on 2026-09-24. The rest are the last known state rather than the
current one; the pages below say per section which of them a rerun would be
expected to move.

## The corpus, and where it stops being synthetic

`corpus.py` carries three kinds of builder, and `manifest.json` - not this page -
is the count that is true for a given checkout. Synthetic clips (seeded FFmpeg
sources, pinned colours, no camera) carry `"synthetic": true` and build
everywhere. Camera-original clips are downloaded by video id through
`fetch_camera_original.ps1`, and each skips itself with a warning when its
source is absent, as `faces` - which needs an external fixture - always has.
The `"category": "real"`, `"synthetic": false` clips are cut from this
repository's own demo capture,
[`tools/benchmark/fixtures/demo-capture-20260912.mp4`](../tools/benchmark/fixtures/README.md)
(1920×1080, 30 fps, h264, 22.6 s, tracked in git). They exist so that no quality
conclusion rests on fractal zooms and cellular automata alone, and because they need
no fixture to fetch and add nothing to redistribute that the tree does not already
carry.

| clip | frames | labelled | what it is |
|---|---:|---|---|
| `real-film-cuts` | 102 | cuts 20, 47, 70, 87 | four trailer shots — hands over a bedspread, a car on a road, a man in a crowd, a revolver firing — with grain, motion blur and a two-frame muzzle flash inside one shot, then a **static paused player frame** from local 87 on. The cut at 87 is the demo composition's scene boundary, not a film edit |
| `real-game-cuts` | 68 | cut 32 | a race exterior hard-cut to a store interior, both with the game's own static HUD over fast camera motion |
| `real-game-motion` | 76 | none | one continuous shot: a character runs off a rooftop and falls, so the camera translates while the subject occludes and disoccludes background throughout |
| `real-dissolve` | 66 | soft cut 15–37 | the two shots above cross-faded over 0.7 s, held 0.5 s before and 1.0 s after |

The demo is a screen capture of the player, so only half of each frame is footage.
The clips are cropped to the player's video surface — `crop=1362:766:502:126`,
measured as the only region whose temporal standard deviation is nonzero while the
capture plays video — and upscaled to 1920×1080 with lanczos so the corpus stays one
resolution. The crop is not cosmetic: the static chrome is half the frame, and left
in it would dominate the residual the cut test reads while inflating the static-cell
denominator false motion is divided by. The upscale is one concession — grain and
h264 texture survive it softened, not sharpened — and it is why these clips are
never called pristine footage.

**These are NR-processed captures, not real footage, and the difference is
load-bearing.** Every frame of the capture was taken with neural rendering enabled -
the toggle reads `Neural Rendering · On` and the status bar `Neural rendered · Source
2560×1440` - so the video surface is the player's own DLSS-NR output on an RTX 5090.
The full chain a `real` clip's pixels have been through is: source video → DLSS-NR →
the player's 1442×932 window → `gdigrab` screen capture → an x264 re-encode at crf 17
(by the since-replaced `prepare-inputs.ps1`) → Remotion's own h264 encode → `crop` →
lanczos upscale to 1920×1080 → FFV1 → **and then the neural pass again** when the
benchmark renders it. That is two h264 generations before the corpus encode, not one.
Re-rendering therefore measures the pass on pixels it has already touched, at a
different resolution and on different silicon, with the grain being post-pass grain
softened twice by resampling.

For an A/B where both trees see byte-identical input this is sound, and it is what
the gate and depth comparisons rest on. What it does not support is the phrase "real
footage": say **NR-processed captures**. In particular the `intensity-0` control
measures the carrier against a source that already carries NR relighting, so the
"share attributable to the neural pass" it computes is a share of a second pass over
a first one. The nine `orig-*` clips close that gap: they are cut straight from the
publishers' releases, fetched by `tools/benchmark/fetch_camera_original.ps1`, so
nothing in them has been through the player (see the
[corpus reference](../tools/benchmark/README.md#corpus)).

**One clip is 37 % motionless, for two separate reasons.** `real-film-cuts` ends
where the capture pauses before its magnify/wipe demonstration: source frames
102-116, local 87-101, are a single still frame repeated (consecutive mean |ΔY| ≤
0.02 against 67.5 at the cut into it), so its last 15 frames are a static image. The
labelled cut at local 87 is therefore the demo composition's scene boundary rather
than a film edit, and the fifth "shot" is a paused player frame. On top of that the
Godfather source is a 23.976 fps trailer captured at 30 fps, so roughly one frame in
five is a capture duplicate. Measured over the clip's 101 consecutive pairs, **37 %
carry no motion at all** (<0.10 mean |ΔY|): 14 from the frozen tail and about 23 from
frame-rate duplication. Both feed the static-cell population that false motion is
divided by, which makes this clip's false-motion figures the least comparable of the
four - it affects both trees identically, so the A/B stays valid, but the *level* is
not comparable across clips.

No split-screen, divider or UI chrome is inside any measured clip, and that was
settled from the composition rather than inferred: the capture's composition
(`tools/demo-video/src/index.tsx` at `0f00ac0`; the file has since been rewritten
for the current video) puts uninterrupted playback in frames 0-101 and 438-581 and
the paused compare scenes in 102-269 and 270-437, at 30 fps. `real-film-cuts` stops at 116, one frame
before the magnification (116→117 jumps by 25.0); both game ranges sit wholly inside
the second playback scene, checked by eye at frames 450 and 540. The overlay chips,
headings and progress bar all fall outside `crop=1362:766:502:126`.

**Every cut index was verified, not proposed.** FFmpeg scene detection on the cropped
surface proposed the boundaries; each one was then confirmed by extracting every frame
of the clip and inspecting it, and each `notes` field records how. The four
`real-film-cuts` indices scored 0.72/0.66/0.52/0.53 and are the only pairs in 102
frames where the shot changes; the eight smaller detector flags inside that clip
(0.032–0.076) are hand motion, a pan or the muzzle flash, and are deliberately not
labelled. A wrong ground-truth index silently corrupts every cut precision/recall
number computed afterwards, which is why "the detector said so" is not accepted here.

**The capture contains no dissolve.** All 678 frames were differenced: every
transition in it is a single-frame jump. `real-dissolve` therefore has real material
and a synthesised transition, and says so in its `notes` — the fade is in `soft_cuts`,
never in `cuts`, because no single frame of a dissolve is the one where history stops
being valid. The real cross-dissolve is `orig-dissolve`, and `orig-film-fade` is a real
fade to black.

## What is measured

Every run is scored for speed, memory, determinism, temporal stability (added
flicker, per-pixel temporal σ, false-motion rate, cell flip rate), cut
precision/recall, colour, fidelity, OCR and face similarity. The definitions are in
the harness README's [metrics table](../tools/benchmark/README.md#metrics-analyzepy),
and what each number cannot tell you is under its
[caveats](../tools/benchmark/README.md#caveats). The temporal metrics and the cut test
mirror `src/TemporalGuides.cpp` - the same analysis grid, cell luma, thresholds and
0.3 s weak-arm debounce - so a threshold swept here transfers to the runtime
unchanged. Ablation profiles (`run.py --ablation`) change one factor each, and every
profile uses the same corpus, worker priming and runtime files, so a difference
attributes to the changed factor.

**`baseline` is not the shipped configuration, and art-knob ablations must be read
against the shipped one.** `baseline` writes only the managed keys every profile
carries (`EnableHooks`, `NeuralUplift`, `NRFollowInputRes`, `NRResolutionScale`,
`ConfigVersion`) and none of the art keys, so the add-on applies its own defaults -
and its automatic mask defaults OFF, while the player writes `NRAutoMask=1` on every
render (`NeuralAddonOverridesFor` in `src/NeuralSettings.cpp`, from `NeuralSettings{}`).
Measured 2026-09-14 on four clips, both repeats, bit-identical by output digest:
writing all eight keys the player wrote then, with the mask off, reproduces
`baseline` exactly, and writing the single key `NRAutoMask=1` reproduces the shipped
state exactly. So the
`automask-off` ablation row is a no-op against `baseline`, and every absolute
`baseline` number in this document - including the reference run below - describes
a configuration the player never ships. Relative guide comparisons are structurally
unaffected, because both sides carry the same mask state - and on the real clips
that was checked rather than assumed: the whole gate A/B re-rendered at
`NRAutoMask=1` reproduces every conclusion it reached at mask-off, with false
motion shifting by at most 0.00108 between the two states.

The sign can invert on the difference: `structure-0` improves delta-E by 2.46 on
`cuts-similar` measured against `baseline` and worsens it by 2.94 measured against
the shipped state. Run art-knob ablations from the shipped state:
`tools/benchmark/knobs.py` holds it (`SHIPPED`, the eleven keys the player writes
today, including `NRNormGovernor=1`) and varies one key per row;
`docs/measurements/art-defaults-20260914/shipped-state.profile.json` is the eight-key
state that 2026-09-14 measurement used. On it `NRAutoMask` was the only key whose
explicit write changed a pixel; the other seven at shipped values were bit-identical
to writing nothing, which proves only that the add-on agrees with us about them.

**Synthetic clips inflate an effect's magnitude, and can point the wrong way on its
direction.** Three independent measurements on 2026-09-14 converged on the magnitude
half. `NRLocalTone`'s full range moves delta-E by 0.77 on the NR-processed capture
and 4.02-8.11 on fractals, 5-11x. The automatic mask shifts false motion by at most
0.00108 on the real clips against ±0.0093 synthetic, one to two orders. And cut
precision/recall goes 0.571/0.571 synthetic to 1.000/1.000 real, the same bias from
the other end, because those synthetic clips were built adversarial on purpose. Part
of it is the carrier: 1.26 delta-E of a shipped 2.48 is the NVENC floor before the
model contributes anything, so effects shrink toward that floor on footage.

Direction survived in the art-knob and mask cases - same sign, smaller size. It did
**not** survive for the round-trip gate, which is the exception that sets the rule's
strength: synthetic clips said the gate raises false motion on three of four, the
captures said it lowers it on four of four. So a synthetic result is evidence about
direction, not proof of it, and it is never evidence about size.

The practical consequence is how to read this document. Synthetic patterns are sound
for regression-gating a change and for forming a hypothesis about direction; they are
unsound for **sizing** an effect, and unsound for tuning a threshold on pooled
numbers. That is why the synthetic and real cut tables here are never pooled, and it
is the argument against retuning the 0.30 / 0.10 / 0.85 criterion on a pooled set.

The depth A/B at the shipped state is in
[`docs/measurements/depth-ab-20260914/REPORT.md`](measurements/depth-ab-20260914/REPORT.md);
the profiles that run it are in the harness README.

## Reference run (2026-09-08, RTX 5090, driver 32.0.16.1664 / 616.64, ReShade 6.8.0.2155, RenoDX 4.7, DLSS-NR 310.8.0, worker 0.14.1 protocol v2)

Guide ablation on `text-subtitles` and `cuts-motion` (one repeat each, the three
guide profiles plus the since-removed `mask-off`), plus `faces`/`baseline` and the text clip through
`two-pass`. `resets` is the worker's `historyResets` (first frame plus every
detected cut); `digest` is the first 8 hex characters of the output framemd5
sequence so byte-identical outputs are visible directly.

| clip | profile | resets | digest | wall s | e2e fps | proc fps | neural GPU ms p50 / p95 | guide ms | capture ms | local VRAM MiB | flicker+ | ΔE | PSNR | SSIM |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| cuts-motion | baseline | 6 | 902a7347 | 13.8 | 16.32 | 32.02 | 3.27 / 3.80 | 6.4 | 6.7 | 1041 | −2.074 | 11.15 | 22.61 | 0.8153 |
| cuts-motion | mv-off | 6 | 65821a03 | 13.8 | 16.33 | 31.71 | 3.27 / 3.80 | 6.4 | 6.7 | 1041 | −2.969 | 11.14 | 22.91 | 0.8335 |
| cuts-motion | depth-off | 6 | e26be8e1 | 13.8 | 16.31 | 31.66 | 3.27 / 3.80 | 6.4 | 6.7 | 1041 | −2.091 | 11.12 | 22.63 | 0.8162 |
| cuts-motion | mask-off | 6 | 902a7347 | 13.8 | 16.33 | 31.59 | 3.27 / 3.80 | 6.4 | 6.7 | 1041 | −2.074 | 11.15 | 22.61 | 0.8153 |
| faces | baseline | 0 | fca59b4d | 14.7 | 16.34 | 31.41 | – | – | – | – | −0.702 | 3.01 | 31.94 | 0.9594 |
| text-subtitles | baseline | 1 | 4d412db9 | 13.3 | 15.82 | 31.33 | 3.26 / 3.80 | 6.4 | 6.7 | 1041 | +0.078 | 2.44 | 29.49 | 0.9875 |
| text-subtitles | mv-off | 1 | df999e3a | 13.2 | 15.93 | 31.63 | 3.26 / 3.80 | 6.4 | 6.7 | 1041 | +0.009 | 2.49 | 29.59 | 0.9880 |
| text-subtitles | depth-off | 1 | 55c6e660 | 13.3 | 15.80 | 31.35 | 3.26 / 3.80 | 6.4 | 6.7 | 1041 | +0.079 | 2.44 | 29.48 | 0.9875 |
| text-subtitles | mask-off | 1 | 4d412db9 | 13.4 | 15.69 | 31.24 | 3.26 / 3.80 | 6.4 | 6.7 | 1041 | +0.078 | 2.44 | 29.49 | 0.9875 |
| text-subtitles | two-pass | 0 | 8b82158f | 27.4 | 15.35 | 31.37 | – | – | – | – | +0.172 | 3.07 | 26.73 | 0.9772 |

**This run is historical.** It predates hardware optical flow, the rewritten flow
estimator and every temporal metric on this page, so rerun it before quoting a rate or
the `mv-off` comparison from it. It stays for two reasons: it is the evidence for the
decisions below, and its neural GPU time (3.26-3.27 ms p50 at 1080p) is the lowest
healthy median that `src/NeuralRenderTypes.h` sets its DLAA-only floor against.

- Rerenders are bit-identical across repeats (framemd5 sequence digests match).
  On RenoDX 6.5.3 that holds only with `NRNormGovernor` 0 or 1: the add-on's
  default governor (2, stable) makes repeats differ wherever it moves (see the
  settings table below and `docs/measurements/governor-20260924/REPORT.md`, after
  which the player pins 1).
- The mask guide is gone, and the `mask-off` rows are why. `mask-off` was
  byte-identical to `baseline` on both clips, and the mask was not missing: the
  generator produced a mask with 5–24 % of cells non-zero on `cuts-motion` (0 %
  on the static text clip, which is correct), reaching NGX as the R8 texture
  bound to `DLSS_Input_Bias_Current_Color_Mask`, `DLSS_DisocclusionMask` and
  `DLSS_ResponsivityMask`. Three later experiments closed the question: forcing
  the mask to **all ones** is also pixel-identical; **render preset Default
  versus preset K** is pixel-identical too, so the preset hints are inert for
  this feature as well; and on the **DLSS-SR upscaling path** — a different NGX
  feature — mask on versus off is 0 differing bytes over 24 frames at 1440p
  while motion vectors on versus off differ in 5.9 % of bytes (RTX 4080 SUPER,
  12 frames at 1440p). Two of the three parameter names were never SuperSampling
  inputs at all: they belong to Ray Reconstruction. The guide was deleted.
- The second pass at `NRIntensity=0.75` adds flicker (+0.094), ΔE (+0.63)
  and costs 2.8 dB PSNR and 11 OCR points on small text; face crops keep a
  0.952 mean cosine to the source with frame-to-frame drift equal to the
  source's own (0.137 vs 0.133). Two-pass is not a default candidate.

## FSR 4 reactive mask A/B (2026-11-29, RX 9070 XT)

A default-off A/B path was added for the FSR Upscaling 4.1.1 signed runtime
(`amd_fidelityfx_upscaler_dx12.dll`): the guide grid's A channel carries
reprojection SAD, a render-size `R8_UNORM` texture expands it, and the FSR
dispatch receives it as `dispatch.reactive`. The machine was an **AMD Radeon
RX 9070 XT**; every arm forced `DLSS5_UPSCALE_ENGINE=1` and
`DLSS_VIDEO_MOTION_FLOW=ffx`, and the dumps were frames 60–71 at 2560×1440
after a full warm-up.

The runtime's own query is the first result:

```text
FSR 4 upscaler resource requirements: required=0xf optional=0x0 reactive=0 transparencyComposition=0.
FSR 4 dispatch reactive resource: resource=... state=0x4 type=2 format=25 size=1280x720 mips=1 flags=0x0 usage=0x0.
```

`ffxQuery` and `ffxConfigure` are both exported, and the format/state/size are
what the FSR API documents, so this is not a resource-description problem:
**the runtime does not advertise the reactive-mask input at all.** The two
development knobs documented for reactive bring-up
(`fReactivenessScale=100`, `fAccumulationAddedPerFrame=0`) were applied to both
arms   through `DLSS5_FSR4_REACTIVENESS_SCALE` and
  `DLSS5_FSR4_ACCUMULATION_ADDED`.

Note: a first full-1 vs full-0 pair did show 6/12 differing frames and small
metric deltas, but a second pair was byte-identical. The deeper comparison
below resolves this: differing frames are always the ones around a
scene-cut reset whose timing moved between processes, never a mask response.

The decisive test held everything fixed except the expanded mask value:

| arm | mapping | masked cells | output |
|---|---|---:|---|
| `FLOWAB_REACTIVE_MAX=1` | threshold 0, scale 0.001 | ~72.5 % non-zero | 12 dumped frames |
| `FLOWAB_REACTIVE_MAX=0` | threshold 0, scale 0.001 | 0 % non-zero | **byte-identical** to the first arm |

All twelve `out_NNNNN.rgba16f` files match byte-for-byte, and every metric is
identical (PSNR 19.06522, static flicker 1.20830, ghost leak −0.08676).
Earlier off/on runs showed small PSNR/flicker deltas, but repeated off/off and
on/on arms differed in 4–6 of the same 12 frames by the same amount: those
deltas are frame-timing noise, not evidence of a reactive effect.

**Conclusion.** With this signed FSR4 runtime on RX 9070 XT, the reactive mask
is a no-op. The A/B implementation is kept **default off**
(`DLSS5_FSR4_REACTIVE=1` to enable) as a diagnostic and for any future runtime
that advertises the input; it must not be counted as a shipped quality path.
The `DXGI_FORMAT_R8_UNORM -> FFX_API_SURFACE_FORMAT_R8_UNORM` mapping and the
query/configure logging are harmless on their own and are worth keeping.
Reverting the experiment means removing the reactive expansion pass in
`D3D12Renderer.cpp`, the `reactiveGuide` argument in `FsrUpscaleBackend.*`, and
the A-channel SAD in `TemporalGuides.*`; no output-quality regression is
expected because the shipped arm already passes no mask.

### Deeper comparison (same day, three additional layers)

The first A/B left one question open: was the no-op a property of the FSR
upscale API, of this signed binary, or of the provider that RX 9070 XT happens
to select? Three further comparisons answered it.

**1. Provider/version layer.** `ffxQuery` with
`FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION` reports the active provider as
`4.1.2 *` (id `17700776142811697154`), even though the DLL's file version is
`4.1.1.2740` and the context was created with `FFX_UPSCALER_VERSION = 4.1.1`.
Enumerating the versions with a `NULL` context and asking each one through
`ffxQueryDescUpscaleGetResourceRequirements` + `ffxOverrideVersion` gives:

| version | query | `optional_resources` | reactive advertised |
|---|---|---:|---|
| 4.1.2 (active) | 4 | — | — |
| 4.1.1 | 4 | — | — |
| 3.1.5 | 0 | `0x30` | yes |
| 2.3.4 | 0 | `0x30` | yes |

`0x30` is `REACTIVEMASK | TRANSPARENCYCOMPOSITION`. The SDK source's
`ffxProvider_FSR3Upscale::Query` returns exactly that, so the SDK reference
implementation does declare the input. The same signed DLL contains FSR3,
FSR4 and FSR4-Int8 providers (the strings `FFX_EFFECT_FSR3UPSCALER`,
`FFX_EFFECT_FSR4UPSCALER`, `ffxProvider_FSR4_Int8`, `r_reactive_mask` are all
present), but query codes 4 for the two FSR4 versions mean the capability
query is not even answered there. The active context therefore never learns
about a reactive input.

**2. Response-curve layer.** With everything frozen, `FLOWAB_REACTIVE_MAX`
was swept over 0 / 0.25 / 0.5 / 0.75 / 1 on `rp01`. A naive byte comparison
looks noisy (0 or 4 differing frames per pair), but the dump manifest shows
why: the scene-cut reset lands on a different source frame in different
player processes. Restricting to frames 60–67, where all five arms share the
same `historyGeneration/reset`, the output is **byte-identical across all
five mask strengths**. The apparent PSNR/flicker deltas (19.065 → 19.325)
sit entirely on the frames whose reset timing moved.

**3. Cross-clip layer.** Repeating the forced full-1 vs full-0 test on
`rp02` gives the same pattern: frames 60–65 (identical history state) match
byte-for-byte; frames 66–71 differ only where the two processes placed their
scene-cut reset (m1 at 69, m0 at 66 and 68). Across the stable prefix there is
no mask-dependent pixel.

**No version drift to blame.** SHA-256 of `amd_fidelityfx_upscaler_dx12.dll`
is `d0dcccc74a43c44ba435b7a369b456e0970d8a4464e4bd683119b374f2c9fb46` in
the SDK `signedbin`, `build-ninja`, `dist`, and `run-fg` copies — one binary,
one behaviour. The project's FSR1 EASU tier is a standalone pixel shader with
no reactive input at all, so FSR4 is the only tier where this could ever have
mattered.

**Root-cause conclusion.** The mask generation, format conversion, GPU
transition and dispatch binding are all correct; the signed FSR4 provider
simply does not consume `dispatch.reactive` and does not advertise it through
`ffxQuery`. This is a runtime/provider limitation, not a caller bug and not a
measurement artefact. Keeping the A/B arm default-off is the right state;
any future attempt should start with a signed binary whose query reports
`reactive=1` for the active context version, and only then re-run the sweep.

**Comparison with `OptiCaptureHost` (same day).** It is tempting to say the
capture project "gets away with" a reactive mask and this project cannot. It
does not, and the difference is worth recording precisely:

- Both projects load the **same signed binary**. `OptiCaptureHost` tries
  `amd_fidelityfx_dx12.dll` then `amd_fidelityfx_loader_dx12.dll`; the loader
  (SHA-256 `e2d85aa0…`) resolves `amd_fidelityfx_upscaler_dx12.dll`
  (SHA-256 `d0dcccc7…`), which is byte-identical to the DLL this project loads
  directly. There is no privileged "older runtime" in the capture tree.
- Both request **FSR 4.1.1**: the capture host hard-codes
  `versionDesc.version = (4<<22)|(1<<12)|1` and the player uses
  `FFX_UPSCALER_VERSION = 4.1.1`. Both would select the same `4.1.2 *` provider
  that does not advertise the reactive input. The capture host's own
  `ffxDispatchDescUpscale` layout matches this project's ABI field-for-field,
  including `reactive` in the same slot.
- The capture host simply **never A/B-tests the mask**. It writes
  `d.reactive = ffxApiGetResourceDX12(fsrReact_, ...)` and its shader comment
  says the upscaler "is told to lean on this frame", but there is no
  on/off dump or metric anywhere in its history. With the same provider as
  this project, its mask is very likely a no-op too. "It binds the input" is
  not evidence that the input changes the picture.
- Its apparent advantage is a **self-consistent SDK 2.x stack**, not a better
  mask: `third_party/ffx/include/ffx_api/ffx_upscale.h` with
  `FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE`, a `4.1.1` version descriptor,
  and a display-encoded (not FP16 linear) input. Trying to mix stacks by
  requesting `3.1.5` (the provider that *does* advertise `optional=0x30`)
  while keeping this project's 4.1.1 descriptors fails at
  `ffxCreateContext` with return code 6 and falls back to FSR1 EASU. So the
  reactive-capable provider cannot be reached by a version flip alone; it
  needs the matching create flags, resource formats and colour-space contract.

Practical reading: the capture project is a useful reference for *generating*
a reactive signal and for its INI/status IPC and degradation chain, but it
does not show a working FSR4 reactive path. For this project the honest
options remain the default-off diagnostic arm, or a deliberate FSR3-port
with the matching SDK 2.x descriptor/colour-space stack if reactive becomes
a hard requirement — which would give up FSR4's ML upscale and is therefore
a product decision, not a bug fix.

## The scene-cut criterion, measured (2026-09-14, CPU only)

`cutlab.py` scores the criterion itself rather than a render: no GPU, no worker, no
neural pass. It replays `cutmirror` — the shared Python mirror of
`src/TemporalGuides.cpp` that `analyze.py` also uses — over the corpus's cell grids
and matches every accepted history reset against the manifest.

The labelled set grew for this: five clips exist only to be got right. `cuts-similar`
hard-cuts between four mirrorings of one fractal still, so the shots share a luma
histogram by construction and only correspondence can see the cut; `pan-fast` travels
6.1 analysis cells per frame and `zoom-fast` goes 1.0× → 2.2× in 1.5 s, neither of
which is a cut; `dissolve` cross-fades over 0.7 s, where one reset is right and two
are not; `flash-exposure` has a four-frame flash and a sustained exposure step, and
the scene never changes.

**What the shipped 0.30 / 0.10 / 0.85 criterion does** (the nine synthetic clips, 1212
consecutive pairs, 7 labelled hard cuts at the shipped 0.3 s window — the real clips
are scored separately below):

| clip | truth | accepted resets | missed | false positives |
|---|---|---|---:|---|
| cuts-motion | 45, 90, 135, 180 | 45, 90, **91**, 135, 180 | 0 | 91 |
| cuts-similar | 30, 60, 90 | none | 3 | – |
| flash-exposure | none | 30, 60 (34 suppressed) | 0 | 30, 60 |
| text-subtitles, fine-detail, highlights-gradients, pan-fast, zoom-fast, dissolve | none | none | 0 | – |

Pooled precision 0.571, recall 0.571, F1 0.571. Three findings:

- **The frame-91 over-reset is real.** Frame 90 cuts into the `life` automaton, and
  frame 91 is that automaton's first generation step: residual 0.3739, overlap 0.1282.
  The strong arm fires and, by design, is never debounced, so DLSS gets `Reset=1` twice
  in two frames. It is the sixth reset the reference table reports.
- **A cut between similar shots is invisible.** All three `cuts-similar` cuts land at
  residual 0.185–0.213 with overlap 0.88–0.98: under the 0.30 strong arm and over the
  0.85 histogram gate, so neither arm fires.
- **A flash is indistinguishable from a cut.** Residual 0.25 with overlap 0.44 is
  exactly the weak arm's shape. The debounce catches the frame that ends the
  flash (34) but not the one that starts it (30), nor the exposure step at 60.

**Roadmap survey item 3, the scale-free candidate.** A cell's match failed when its
winning displacement cost exceeds `ratio` × its standing-still cost — the
no-prediction baseline `EstimateFlow` computes and discards — among cells whose
standing-still cost clears `floor`; the decision is the *fraction* of failed cells
(x265 `scenecut-bias`, mvtools `thSCD2`) rather than a mean residual. It is
implemented in `cutmirror.FailedFractionCriterion` and `cutlab.py --sweep` ranks it
beside the residual family.

**Swept 2026-09-14, the answer is that the criterion stays.** Over twenty clips - the
nine synthetic, the four NR-processed captures and seven camera-original clips
carrying 17 frame-verified hard cuts - at the shipped window, the aggregate favours
the candidate - F1 0.931 against 0.897 - and split by provenance it inverts:

| criterion | camera-original (7 clips, 17 cuts) | NR-capture (4 clips, 5 cuts) | synthetic (9 clips, 7 cuts) |
|---|---|---|---|
| shipped residual | 17/17, no miss, no false positive, no over-reset | 5/5, clean | 4/7, 3 missed, 3 false positives, 1 over-reset |
| failed fraction | 15/17, two missed on `orig-film-cuts-a` | 5/5, clean | 7/7, no miss, 2 false positives |

On all 22 real labelled cuts the shipped criterion is perfect and the candidate
misses two of them; the candidate's aggregate advantage comes entirely from the
synthetic half. That is this document's own rule about pooled numbers, arriving as
a worked example on the very question that produced it, so nothing in `src/` uses
the candidate. With no missed cut and no over-reset the residual family reaches
exactly one operating point (5 false positives; best F1 anywhere 0.949) and the
failed-fraction family reaches ten (fewest 2 false positives; best F1 anywhere
0.967) - it is the better family on the pooled set and the worse one on real
footage. Full tables:
[camera-original report](measurements/camera-original-20260914/REPORT.md).

The shipped thresholds were left alone for the same reason. The residual sweep's best
point is `residual > 0.40`, or `> 0.13` with **no** histogram gate — and the gate is
what protects the corpus's own fast pan, which reaches residual 0.1252 on
`cuts-motion` frame 39, a 3.8 % margin under that 0.13. Raising the strong arm to 0.40
would also demote all four `cuts-motion` cuts (0.242–0.397) to the debounced weak arm,
trading one documented over-reset for an unmeasured missed-cut risk on fast-cut
footage. Seven labelled cuts over nine synthetic clips is not enough evidence to do
either.

### The same criterion on real footage (2026-09-14, CPU only)

The four `real` clips, five labelled hard cuts over 312 frames, at the shipped 0.3 s
window: `real-film-cuts` takes all four - 20 residual 0.3363, 47 residual 0.3114, 70
histogram 0.2504, 87 histogram 0.2711 - and `real-game-cuts` takes its cut at 32;
`real-game-motion` and `real-dissolve` (soft cut 15–37) reset nowhere. That is
**P 1.000 / R 1.000 / F1 1.000**, five of five with no false positive. At the 0.6 s
window that shipped before, frame 87 was suppressed and recall was 0.800; residual and
overlap are bit-identical between the two runs and only frame 87's verdict changed, so
the attribution is exact. The synthetic nine are **unchanged at 0.571/0.571/0.571**,
so the shorter window costs the synthetic set nothing and buys the one real cut.
`flash-exposure` keeps its frame-34 suppression (4 frames after 30, inside 9 as it was
inside 18) and its two false positives at 30 and 60; `cuts-motion` is unchanged
because frame 91 fires the strong arm, which is never debounced at any window length.

Two findings the synthetic set could not produce:

- **The debounce, not a threshold, lost that cut.** Local 87 fires the weak arm at
  residual 0.2711 with overlap 0.5294 — a clear detection — and was suppressed for
  being 17 frames after the accepted cut at 70, inside the old 0.6 s (18-frame)
  window. The shortest synthetic segment here is 1.0 s, so no synthetic clip can
  exercise a gap that short. Note what the 17 frames actually are: the span runs
  from the cut at 70 to the cut at 87, and 87 is where the capture's own scene
  changes into the paused frame - so it is bounded above by the demo composition,
  not by a trailer edit. It is therefore evidence that a reset must follow a
  discontinuity 17 frames after its predecessor, and not evidence about how fast
  film is cut. The labelled corpus brackets the replacement from both sides:
  `flash-exposure`'s transient returns 4 frames after the cut that opened it, so the
  window must exceed 4, and that labelled span is 17 frames, so the window must not
  exceed 17 — suppression is `since_cut < min_frames`, so a 17-frame window still
  accepts a cut 17 frames out. The usable range is 5–17 frames inclusive and the
  shipped 9 sits in it, asymmetrically: 5.7x of margin at the flash end against
  1.9x at the other, so the next clip with a shorter labelled span is what would
  squeeze it. A label audit found no two labelled cuts anywhere in
  the corpus closer than 9 frames (tightest gaps 17, then 23) and both soft spans 22
  frames wide, so the new window discards no labelled cut.
  **The lower bound is corpus-bound, not physical.** It rests on one synthetic
  4-frame transient; the corpus contains no 6–15-frame transient, and a lightning
  strike, a camera-flash bloom or a short exposure ramp at 30 fps is typically that
  long. The old 18-frame window protected those cases and the shipped 9 would
  double-reset on them. That is an accepted trade, not a measured safe margin, and a
  `flash-exposure` variant with an 8–12-frame transient is what would close it.
  Note also what raising the strong arm to the
  sweep's "best" 0.40 would do to this set: `real-game-cuts` fires at 0.2174 and every
  `real-film-cuts` cut at 0.2504–0.3363, so all five would move to the debounced weak
  arm and the miss would get worse, not better.
- **Precision is 1.000 on real material, dissolve included.** Grain, motion blur, a
  muzzle flash inside a shot, a HUD over fast motion and a 0.7 s cross-fade produced
  no false positive at all — including zero resets inside the fade, which is inside
  the "at most one" tolerance. The two false positives in the synthetic table are both
  `flash-exposure`, a deliberately adversarial clip.

What is still missing is a shot-boundary set much larger than the 29 labelled hard
cuts a three-parameter grid search is fitted to here. The gate A/B these clips
were built for is in
[`docs/measurements/gate-real-footage-20260914/REPORT.md`](measurements/gate-real-footage-20260914/REPORT.md).

### The two failures the shipped criterion could not reach, closed (2026-11-30, CPU only)

The section above ends with three findings and no fix: the frame-91 over-reset, the
`cuts-similar` misses and the `flash-exposure` false positives. Each is an evidence
problem rather than a threshold problem - the residual family has no way to say "the
distribution moved but the picture did not" (flash) or "the distribution did not move but
the picture did" (similar shots) - so the fix is two new pieces of evidence, both derived
from the correspondence the generator already computes, and both in `src/SceneCut.h`:

* **Structure correlation.** Normalised cross-correlation of the two analysis grids after
  the global shift, in [-1,1]. It is invariant to gain and offset, so a flash or an
  exposure step - which move the luma distribution and the residual but keep the picture -
  read high, and a cut reads low. A weak-arm fire above `kStructureSamePicture = 0.90` is
  vetoed, reported as `suppressed`, and the history continues.
* **The similar-shot arm.** A pair the histogram gate rejects as "same scene" is a cut
  between two shots that look alike when it is decorrelated on *both* scales: globally
  (structure below 0) and locally (more than `kSimilarCutFailedFraction = 0.45` of the
  cells that had something to explain failed to match). The local half is the fraction of
  failed cells, counted over active cells - `EstimateFlow` already computes both costs and
  used to throw the standing-still one away, so it costs a counter and no arithmetic.
* **One frame of strong-arm clearance.** `kStrongCutRefractoryFrames = 2` withholds a
  Residual-strength fire on the single frame after an accepted reset, where the history is
  one frame of the shot that cut just opened and a second wipe buys one frame of
  convergence. This is the same risk the weak-arm debounce already takes for nine frames,
  bounded at one; a shot one frame long does not exist.

`cutlab.py --similar` scores the whole criterion against the labelled corpus. Two runs,
both with the shipped 0.3 s window:

| clip set | shipped criterion | with the two arms and the refractory |
|---|---|---|
| nine synthetic clips, 7 labelled cuts | P 0.571 / R 0.571 / F1 0.571, 3 missed, 3 FP, 1 over-reset | **P 1.000 / R 1.000 / F1 1.000, 0 missed, 0 FP, 0 over-reset** |
| three real clips in this checkout, 5 labelled cuts | P 1.000 / R 1.000 | **P 1.000 / R 1.000, unchanged** |

Per clip: `cuts-motion` 45/90/135/180 with 91 now suppressed instead of a second reset;
`cuts-similar` 30/60/90 now all taken, at failed 0.77-0.81 and structure -0.31..-0.49;
`flash-exposure` fires nothing (structure +0.950/+0.956/+0.962 at frames 30/34/60, against
-0.16..+0.23 for every real cut in the corpus); text, fine detail, highlights, both pans,
the zoom and the dissolve are untouched.

The margins are the point, not the F1. Every pair in the corpus that reaches the weak
residual floor reads overlap 0.53-0.71 on real footage - so the similar arm, which is gated
on overlap >= 0.85, is unreachable there by construction. Its only eligible non-cuts are
fourteen frames of `cuts-motion` (pans inside and just after its shots), which read
structure +0.686 against -0.31 for the cuts: a whole correlation point of separation, with
the failed fraction as the second, deliberately loose condition for the scale/rotation case
the corpus contains no instance of.

Verified end to end as well as in the mirror: playing each clip through the player with
`DLSS_VIDEO_MOTION_FLOW=ffx` prints the same numbers the mirror predicts
(`cuts-similar` 0.800/0.811/0.771 failed, -0.290/-0.504/-0.456 structure; `cuts-motion`
frame 91 suppressed; `flash-exposure` silent). `FrameIdentityTests` carries the three cases
as unit assertions, with `cutlab.py`'s measured values in them.

**Not fixed, and why.** The strong arm still cannot be withheld for being inside the
weak-arm window: at frame 91 the picture is +0.144 correlated with frame 90, inside the
range real cuts occupy (-0.16..+0.23), so no threshold separates "the automaton stepped"
from "the shot changed". The one-frame refractory is the only rule the evidence supports.

### The motion guides the shipped path does not read (2026-11-30, RX 9070 XT)

The guide generator's compact grid is expanded to render resolution by
`PSExpandGuides`, one bilinear fetch, with 10-12 source pixels per cell - so it looked
like the place where a moving object's motion boundary gets smeared into the background.
It is not, on the path the player runs.

With `DLSS_VIDEO_MOTION_FLOW=ffx` the FidelityFX compute pass writes the R16G16 field
itself. Dumping that field (`DLSS5_FLOW_DUMP`) with an edge-aware expansion compiled in
and switched on, versus the shipped bilinear one, gives **byte-identical frames for all
twelve dumped** - the expansion pass is overwritten before the upscaler sees it. An A/B on
the upscaled output (`rp01`, frames 60-71) differs on 5 of 12 frames, which is the same
count and the same magnitude as off-versus-off repeats, i.e. timing noise, not the arm.

Consequences:

* **Edge-aware expansion of the CPU grid** was implemented, measured and reverted. It
  would only matter on the CPU-estimator path (export, fallback), where this checkout has
  no usable layered material at SR magnification. Shipping it default-off would be
  binding an input and calling it an improvement, which is the mistake this document
  already records twice.
* **The confidence that is computed and discarded** (`TemporalGuides.cpp`'s per-cell SAD
  peakiness) feeds only `MedianFlow`, which is the same CPU path. Putting it in the guide
  grid's A channel would reach FSR 4 only through the reactive mask, which the signed
  runtime ignores - see the reactive section above. It stays a CPU-path idea.

What that experiment did *not* cover is the pass that actually writes the field the
upscaler reads. On the FFX arm that is `PSNvofMotion` in `NvofResolveShader.h`, which
expands the estimator's 8x8 field with a `Flow.Load` - a nearest, staircase fetch. It runs
every frame and FSR 4 consumes it directly (`dispatch.motionVectors`, scale 1,1). The next
section measures that pass.

### The resolve pass the upscaler does read (2026-11-30, RX 9070 XT)

`DLSS5_NVOF_RESOLVE_EDGE=1` replaces the NEAREST fetch with a four-cell tent weighted by
the decoded frame's luma, so two cells on different surfaces do not blend. The colour is
bound at t3 through a dedicated three-descriptor table; NVOFA keeps its alternating input
pair because the cost and round-trip gates read both. Both arms keep
`DLSS_VIDEO_MOTION_FLOW=ffx`, so the estimator is fixed and only the expansion changes.
`tools/flow-ab/run_resolve_edge_ab.sh` drives the four arms.

The switch is genuinely live: on `layers` (frames 36-47) the two repeated plain dumps are
byte-identical, the two repeated edge dumps are byte-identical, and plain versus edge
differs in **338,530 bytes across 12 of 12 fields**. This is not the earlier no-op.

It is also **not a win**, so it stays default-off:

| measurement | plain (NEAREST) | edge (joint bilateral) |
|---|---|---|
| `analyze.py --clip layers`, whole-frame epe | 0.082 | 0.081 |
| coverage / within-0.5 | 0.053 / 0.984 | 0.056 / 0.981 |
| moving-patch epe / p95 | 0.2369 / 1.333 | 0.2277 / 1.594 |
| patch-boundary epe | 3.101 | 3.178 |
| motion outside the patch | 0.0144 | 0.0162 |
| `rp01-warm` output, frames 60-64 (same identity, no reset) | | |
| psnr / band_high / band_mid | 18.729 / 37.549 / 43.222 | 18.724 / 37.582 / 43.008 |
| detail / static_flicker / ghost_leak | 1.613 / 1.753 / -0.1053 | 1.596 / 1.771 / -0.1054 |

The moving patch improves by 0.4% while its p95, its boundary and the static background
all get worse; the real-footage output loses 0.21 dB in the mid band and about 1% of high
band detail for no ghost reduction. The full 12-frame output comparison is confounded by
dropped frames moving the reset point (frame 68 for plain-1, frame 65 for both edge runs),
which is why the table uses only the five frames whose identity and history generation
agree across arms.

Two failure modes of the test material are worth recording so nobody repeats them. A flat
white block and a white-noise block over a textured plate both make FidelityFX report
**zero motion inside the patch** (moving epe 5.96 for a 6 px move): no trackable structure,
so they cannot judge an expansion filter. The rebuilt `layers` plate has structure but
almost no colour contrast (luma 0.212 on both sides of a boundary), so a colour-guided
weight cannot discriminate there either. Sweeping the colour tolerance over 0.03 / 0.12 /
0.30 / 0.60 on the tinted, structured clip produced byte-identical fields: the four cell
centres around a boundary pixel carry the same colour at that grid pitch, so normalisation
cancels the weight. A temporary probe confirmed the decoded frame *is* sampled at t3
(luma 0.212 on the plate, 0.052 in the patch) - the guidance is live, it simply has nothing
to separate at the cell scale.

The field profile explains the remaining gap. Inside the moving patch the FidelityFX
SINT field itself steps **-2, -4, -6** across 8-16 pixel runs; that quantisation is in the
estimator's output, not in our NEAREST expansion. No resampling of that field can recover
detail the estimator never produced. Finer boundaries need a different estimator or an
estimator-side refinement, not a different fetch in the resolve pass.

So of the four-guide review: scene-cut had three real fixes, now landed with numbers;
depth was already measured as no visible gain; jitter is correctly zero; and motion has
two measured no-ops (the CPU-grid expansion and this resolve expansion) with the reason
for each recorded above.

### Selecting a vector instead of blending it (2026-12-01, RX 9070 XT)

The expansion above blends. OptiCaptureHost's own capture-side estimator does the
opposite in its second pass: it hands the pixel four neighbouring block vectors, their
bilinear blend and "nothing moved", scores each by the 3x3 residual it leaves against the
previous frame, and keeps the winner outright. That difference matters exactly where the
colour-weighted arm failed - two cells inside one surface share their colour, so the
weights cancel and the boundary dissolves into an average, while a residual test asks
which candidate actually explains the pair.

Implemented as `PSNvofMotion`'s third arm (`DLSS5_NVOF_RESOLVE_SELECT`), reusing the
pair the zero-motion test needed: the renderer now keeps a copy of the previous decoded
frame and binds it at t4, so the FidelityFX arm finally has the inputs its own estimator
was given. Nothing else in the pipeline changed - same estimator, same grid, same scale.

**The length bias decides the arm, not the corpus.** The first version carried the same
`0.015 * |mv|` preference OptiCaptureHost's pass uses, and it lost to standing still
almost everywhere on video texture: shifting a smoothly shaded patch by six pixels changes
its luma by about 0.01, which over nine taps is the same size as the preference term. A
sweep on the structured clip, moving epe / interior epe / boundary epe:

| bias | moving | interior | boundary | false motion |
|---|---|---|---|---|
| NEAREST, no selection | 0.4163 | 0.1944 | 1.8617 | 0.0049 |
| 0.0 | **0.3441** | **0.1548** | **1.6861** | **0.0034** |
| 0.001 | 1.7300 | 1.5659 | 2.1363 | 0.0021 |
| 0.003 | 2.9601 | 2.9307 | 2.3382 | 0.0020 |

At zero the selection wins all four; at 0.001 it has already collapsed. The tie the bias
was meant to break is decided deterministically anyway - the candidate list is fixed and
the comparison is strict, so equal scores keep the first candidate and cannot alternate
between frames. The default is therefore 0, and the knob stays only so another corpus can
repeat the sweep without a rebuild.

With that, on two clips with known motion, NEAREST against selection:

| clip | arm | moving epe | interior | boundary | false motion |
|---|---|---|---|---|---|
| edgeblock4 | NEAREST | 0.4163 | 0.1944 | 1.8617 | 0.0049 |
| edgeblock4 | select | 0.3441 | 0.1548 | 1.6861 | 0.0034 |
| layers | NEAREST | 0.5339 | 0.1724 | 1.6758 | 0.0037 |
| layers | select | 0.4552 | 0.1537 | 1.4388 | 0.0026 |

The field is better in every respect - from a seventh to a sixth off the moving error, a
tenth to a sixth off the boundary error, a third off the stray vectors in still background. It does not survive to the
output. Two windows of `rp01` with ground truth, seven frames each after aligning source
frame and history generation:

| window | arm | psnr | band_high | band_mid | detail | static_flicker | ghost_leak |
|---|---|---|---|---|---|---|---|
| 60-66 | NEAREST | 18.94555 | 37.54723 | 43.12007 | 1.60520 | 1.48069 | -0.11976 |
| 60-66 | select | 18.94547 | 37.52598 | 43.13796 | 1.61545 | **1.46269** | -0.11951 |
| 12-18 | NEAREST | 22.10585 | 37.89974 | 44.79990 | 1.58260 | 0.47637 | -0.07026 |
| 12-18 | select | 22.10592 | 37.89765 | 44.84256 | **1.58492** | **0.46892** | -0.07016 |

Both arms are bit-reproducible (a repeated arm reproduces the first exactly), and about
half of the half-float words in the output differ between them - the change is real, and
the upscaler absorbs it. Detail and flicker move in the right direction in both windows,
high-band psnr in the wrong one, and none of it by more than a hundredth. At 1280x720 to
2560x1440 the pass costs about 0.1 ms of present time and one 3.7 MB copy per frame.

**The zero-motion test does not apply to this estimator.** NVOFA was measured returning up
to 0.35 px on identical frames, and the test exists to delete that field. FidelityFX
returns exactly zero: 72 identical frames produced `max|v| = 0.000` on every pixel, with
the test on and off alike. So the copy is taken only when the selection arm asks for it,
and the test stays reachable (`DLSS5_NVOF_ZERO_MOTION`) without being enabled on this arm.

Verdict: the only arm so far that improves the field measurably, and still not enough to
change the default - the output deltas are inside what these metrics can resolve, and the
arm costs a copy plus sixty-three texture fetches per pixel. It ships as a switch with the
numbers above attached, which is what the edge-aware arm should have had before it was
tried.

### The same question on film instead of fixtures (2026-12-01, RX 9070 XT)

Every synthetic clip above moves by a whole number of pixels per frame, which is exactly
the case a whole-pixel estimator cannot get wrong. Real footage is not: a camera pan or a
walking actor moves by a fraction of one. So the arms were measured on `run-fg/realclip-5min.mkv`,
the 301-second film every render job in `run-fg` plays, cropped to its picture area
(1280x536, the 2.39:1 frame inside the letterbox) so that the static bars cannot flatter a
field that does nothing.

Three 72-frame segments, chosen by their measured frame-to-frame luma change and then
checked for cuts - a window whose peak change is within 1.7x its mean has none:

| clip | frame | motion (mean abs luma delta) | content |
|---|---|---|---|
| `movie-room` | 6432 | 0.91 | three people in a dark interior, 81 % of pixels still |
| `movie-car` | 3012 | 5.16 | car on a mountain road, strong occlusion against a textured hillside |
| `movie-bar` | 240 | 9.93 | crowded bar, shallow depth of field, heavy defocus and shadow |

No ground truth exists for film, so the field is scored by warp consistency
(`tools/flow-ab/warp.py`): the frame warped by the field should land on the previous
frame, and a zero field has to explain the same pair by itself. The offset between dumped
field index and source frame was calibrated per clip (the player drops a frame while the
window comes up); at +1 the residual is 1.503 against 4.784 for no motion, and the
neighbouring offsets are worse.

**The field.** Three arms, `res` is mean absolute luma error of the warped frame against
the previous one, with the zero-motion baseline in brackets. Both repeated arms reproduce
their first run exactly, so these numbers carry no noise term.

| clip | NEAREST | selection | selection + sub-pixel |
|---|---|---|---|
| `movie-room` | 0.519 (-50.1 %) | **0.446 (-57.1 %)** | 0.461 (-55.7 %) |
| `movie-car` | 1.503 (-68.6 %) | 1.390 (-70.9 %) | **1.211 (-74.7 %)** |
| `movie-bar` | **3.721 (-66.7 %)** | 3.774 (-66.2 %) | 3.783 (-66.1 %) |

On film the estimator's field is whole pixels in both axes - `max |v - round(v)|` is
0.00000 over these clips - so the winning candidate is off by up to half a pixel per axis
wherever the picture moves by a fraction. That is what the third arm adds: after the
selection picks a winner, a parabola is fitted to the residual through the winner and its
two integer neighbours along x and along y, and the vertex is taken, clamped to +/-0.5 px.
Three taps per axis, no search.

Two things had to be got right, and both were found by measurement:

* **A pixel the selection left standing still must not be refined.** On `movie-room` the
  first version fitted a vertex to three samples that differ only by sensor noise, which
  fabricated a fraction of a pixel of motion across the still parts of the frame:
  coverage rose from 0.113 to 0.199 and the residual got *worse* than no motion at all in
  the still regions. Gating on `|v| > 0.5` restores 0.461, and zero stays exactly zero.
* **`movie-bar` is where selection loses to NEAREST, and it is the defocused clip.**
  Coverage drops from 0.968 to 0.909: over bokeh and deep shadow the 3x3 residual cannot
  separate the candidates, and the test prefers standing still. That is a property of the
  evidence, not of the criterion - there is nothing there to measure.

**The output.** No film ground truth exists either, so both arms are scored against the
same reference: the source frame resampled 2x with Lanczos, the construction
`truth/rp01-warm` already uses (it correlates with a bicubic upscale at 0.9998 and carries
9 % more high-band energy, so it is a sharper reference, not an original). Frame identity
and history generation match on all twelve frames of all three clips.

| clip | arm | psnr | band_high | band_mid | detail | flicker | ghost |
|---|---|---|---|---|---|---|---|
| `movie-car` | NEAREST | **26.9999** | 40.5196 | **32.5737** | **1.3780** | **0.4580** | 0.2188 |
| `movie-car` | selection | 26.9204 | 40.7317 | 32.4199 | 1.3274 | 0.4875 | 0.2167 |
| `movie-car` | + sub-pixel | 26.8046 | **41.0234** | 32.2105 | 1.2591 | 0.5142 | **0.2150** |
| `movie-bar` | NEAREST | **19.6612** | 48.5345 | **36.9035** | 1.2740 | **5.6994** | 0.1663 |
| `movie-bar` | selection | 19.6583 | 48.4646 | 36.8840 | **1.2908** | 5.7243 | 0.1661 |
| `movie-bar` | + sub-pixel | 19.6537 | **48.8285** | 36.8388 | 1.2058 | 5.7302 | **0.1661** |
| `movie-room` | NEAREST | 29.6172 | 41.9911 | 36.3228 | 1.6794 | **0.0859** | 0.1122 |
| `movie-room` | selection | **29.6176** | 41.9501 | **36.3300** | **1.6883** | 0.0869 | **0.1099** |
| `movie-room` | + sub-pixel | 29.5446 | **42.1797** | 36.1910 | 1.6523 | 0.0913 | 0.1117 |

This is the cleanest result in the whole file, because every column moves in the same
direction on all three clips: **high band improves (+0.19 to +0.29 dB), ghost leak
improves slightly, and mid band, detail and static flicker all get worse.** The rule
written down before the run needs +0.05 dB on both band_mid and band_high with no guard
tripped, so the arm fails on mid band and on flicker in 3 of 3.

**Why the field improves and the picture does not.** The field is measured per frame; the
upscaler consumes it as a sequence. Mean frame-to-frame change of the field itself, same
12 frames of `movie-car`:

| arm | mean abs field change between consecutive frames |
|---|---|
| NEAREST | 0.4734 |
| selection + sub-pixel | 0.6127 |

A 29 % less stable field. Each pixel's candidate is chosen from that frame's residual
alone, with no memory of what it chose last frame, so where two candidates score within
noise the winner alternates - and the parabola magnifies that, because its vertex is a
continuous function of three noisy samples. FidelityFX's own field is smooth precisely
because it is a by-product of a regularised block search. Reprojecting history with a
field that jitters by a fraction of a pixel every frame is what shows up as static
flicker, and it is also why detail drops while high-band psnr rises: the moving edges are
placed better and the still ones are resampled slightly differently each frame.

So the sub-pixel arm ships default-off (`DLSS5_NVOF_SELECT_SUB`), and the honest
description of the remaining work is no longer "the field is not accurate enough" but
"the field needs a temporal constraint, and the candidate set is not worth making
temporally consistent until the upscaler rewards the accuracy it already has". Unmodified
path verified byte-identical: the default run and the explicit NEAREST arm agree on 12 of
12 dumped frames.

### Where the flicker sits, and what it is not (2026-12-01, RX 9070 XT)

The three arms above move `static_flicker` by less than 0.03 on every clip, so the field
is not what makes `movie-bar` score 5.70 against 0.086 for `movie-room`. Splitting the same
metric by brightness says where the shimmer actually is. `tools/flow-ab/flicker_by_luma.py`
reuses `output_metrics.score()`'s definitions verbatim - the same `still` test on the
reference, the same second temporal difference, the same 4x4 pooling - and buckets the
static cells by the reference's luma, so each row is a share of the total rather than a
second opinion.

Pairing gate first: the film dumps are one source frame behind their index, and the script
reports the offset scan it used (`out_00036` against source frame 37, headline psnr 19.68
against the 19.66 in the table above). A wrong pairing collapses the headline to 18.2 and
makes every bucket meaningless, so the number is printed before the buckets.

| clip | bucket (luma) | share of static px | flicker | share of total flicker |
|---|---|---|---|---|
| `movie-bar` | 0-24 | 0.558 | **9.71** | **0.718** |
| | 24-48 | 0.348 | 5.35 | 0.247 |
| | 48-72 | 0.092 | 1.97 | 0.024 |
| `movie-car` | 200-256 | 0.856 | 0.40 | **0.745** |
| | 48-72 | 0.047 | 1.09 | 0.111 |
| | 24-48 | 0.028 | 0.94 | 0.057 |
| `movie-room` | 24-48 | 0.384 | 0.10 | 0.431 |
| | 0-24 | 0.418 | 0.06 | 0.287 |
| | 48-72 | 0.190 | 0.13 | 0.266 |

Brightness is not the variable, and the two low-light clips prove it: `movie-bar`'s dark
tenth of the frame shimmers at 9.71 while `movie-room`'s dark four-tenths sits at 0.06, and
`movie-car` puts three quarters of its (small) flicker in its *bright* sky. What separates
`movie-bar` is that 92 % of its pixels are moving, so the still mask keeps only the flat
dark interior behind the crowd - defocused, low-contrast, and with no structure to
reconstruct. Against such a region the upscaler has nothing to converge on and its output
changes from frame to frame; `movie-room` holds the camera and 84 % of the frame still, and
the same kind of dark surface settles to a sixteenth of that.

So the next lever is not the field and not the brightness: it is what the upscaler does
where the picture carries no gradient to be right about. Both candidate arms for that are
in front of and behind the upscaler rather than inside it - a light edge-preserving pass on
the source, or a temporal clamp over the flat dark regions of the output - and neither has
been run yet.

### The input does not drive it (2026-12-01, RX 9070 XT)

The obvious next move after the section above is to hand the upscaler a cleaner dark
region: a light edge-preserving pass on the colour input would raise the local SNR and
give the reconstruction something to converge on. `src/SourceDenoiseShader.h` is that pass
- a 5x5 bilateral in linear light, masked to luma below linear 0.06 (about sRGB 68), so a
midtone or bright part of the frame passes through as a copy. It runs between the
conversion and FSR 4, as its own draw, and `DLSS5_SOURCE_DENOISE=0` never issues it.

Five rungs on `movie-bar`, same clip, same 12 frames, `flicker` from
`output_metrics.score()` on the aligned pair (the film dumps pair `out_00036` with source
frame 37):

| rung (strength / range sigma) | psnr | band_mid | band_high | detail | flicker |
|---|---|---|---|---|---|
| off (shipped) | 21.7032 | 36.9936 | 48.7758 | **1.3297** | **2.8616** |
| 1 (0.50 / 0.004) | 21.7091 | 37.0205 | 48.9062 | 1.2981 | 2.8178 |
| 2 (0.75 / 0.006) | 21.7145 | 37.0452 | 48.9956 | 1.2768 | 2.8030 |
| 3 (1.00 / 0.008) | 21.7197 | 37.0693 | 49.0355 | 1.2670 | 2.7945 |
| 4 (1.00 / 0.020) | 21.7251 | 37.1170 | 49.1205 | 1.2465 | 2.8047 |
| 5 (1.00 / 0.050) | 21.7263 | 37.1628 | 49.2030 | 1.2270 | 2.8121 |

Rungs 4 and 5 are not product settings. At sigma 0.05 the range term stops separating noise
from an edge in the dark, so the mask flattens that region outright - and the flicker moves
by **1.7 %**, from 2.8616 to 2.8047, while `detail` gives away 7.7 %. The monotone rise in
`band_high` with nothing to show for it in flicker is the softening trap this file already
documents: the reference is a Lanczos resample, so blurring the output reads as band gain.

That settles the mechanism. **The shimmer is not driven by what the upscaler was handed.**
Its input can be flattened to a plate and the output still changes frame to frame by nearly
the same amount, so the instability is in the reconstruction itself - its history blend over
a region with no gradient to be right about - not in the noise it was asked to reconstruct.
A pass in front of the upscaler cannot reach it; the next attempt has to sit behind it, over
the flat dark regions of the output, and will have to be judged against `detail` and
`ghost_leak` because that is where a temporal clamp spends its quality.

The pass ships default-off (rungs 1-3 are a diagnostic ladder, 4-5 answer only the causal
question above). Two runs of the same binary are byte-identical on all 12 frames, which is
the noise floor these deltas are read against. The film dumps in the section above came from
a run that dropped 3 frames and therefore decoded a different span, so their absolute
numbers are not comparable with these - only the arms within one run are.

### The clamp behind the upscaler, and why time is the wrong axis (2026-12-01, RX 9070 XT)

With the input ruled out, the same question was asked of the other side:
`src/PostStabilizeShader.h` sits between the FSR 4 output and the CAS sharpen and blends a
reprojected previous output into the current frame where the pixel is dark, its 3x3
neighbourhood is flat, and its motion is short. The history is clamped to the current
frame's own 3x3 min/max before blending - the standard neighbourhood guard, which bounds a
leftover by this frame's range rather than by how wrong the reprojection is.
`DLSS5_POST_CLAMP=0` does not draw it, and the sharpen then reads the frame it always read.

| rung | psnr | band_mid | band_high | detail | flicker | ghost |
|---|---|---|---|---|---|---|
| off (shipped) | 21.7032 | 36.9936 | 48.7758 | **1.3297** | **2.8616** | 0.0980 |
| 1 (0.55) | 21.7566 | 37.0326 | 49.1691 | 1.2400 | 2.7661 | 0.0971 |
| 2 (0.75) | 21.7753 | 37.0432 | 49.2132 | 1.2305 | 2.7355 | 0.0969 |
| 3 (1.00) | 21.7980 | 37.0537 | 49.1875 | 1.2371 | **2.7022** | **0.0968** |

Full strength buys 5.6 % of the flicker for 7.0 % of the detail. Not a verdict that pays,
and the reason is worth more than the table: **the shimmer is spatial, not temporal.** On
the same 12 frames, over the 459 dark static cells, measured three ways:

| what | value |
|---|---|
| pixel-level second difference (what `flicker` reports) | 3.930 |
| 4x4 cell-mean first difference between frames | 0.217 |
| 4x4 cell-mean second difference between frames | 0.334 |

Whole 4x4 patches hold their mean to a fifth of a grey level per frame while the pixels
inside them move by four. That is not a region breathing; it is neighbouring pixels
disagreeing with each other, independently, frame after frame. And that is exactly the case
a 3x3 neighbourhood clamp cannot bound: the neighbourhood is already filled with the
disagreement, so `min`/`max` are wide, the history passes the clamp untouched, and the
blend only averages a little of it away - 5.6 % for a fifth of the frame's high band.

So the third axis is the one left: a spatial low-pass over the flat dark region, on the
output side. It cannot be sold as a win under the current verdict, because `detail` is
measured against a Lanczos resample of the source and the source's own compression noise is
what the upscaler is amplifying - flattening it reads as losing detail even when the result
looks cleaner. That trade needs a per-region reading (detail over the dark static cells
alone, against the same reference) before any arm is run, or the metric will reject the arm
that a viewer would prefer.

Both passes ship default-off (`DLSS5_SOURCE_DENOISE`, `DLSS5_POST_CLAMP`), the shipped path
issues neither draw, and `UpscalingTests` passes on the build these were measured with.

### Where the frame's time actually goes (2026-12-01, RX 9070 XT)

Three temporal routes for the flicker were closed above without once asking what a frame
costs. That question decides what is affordable next, so it was measured before any further
picture work. Two instruments, both off by default:

* `DLSS5_GPU_TIMING=1` arms seven timestamp marks per frame on the Graphics queue
  (`D3D12Renderer::HarvestGpuMarks`): start, end of guides, end of convert, end of
  denoise+NGX, end of upscale, end of the island's convert, end of the present draw. They
  are resolved on the frame's own list and read once that slot's fence retires, then logged
  every 60 (first window) and 240 frames.
* The playback health line now splits its `present=` into `swap=` (CPU blocked inside
  `IDXGISwapChain::Present`), `wait=` (CPU parked on the frame slot's fence) and `gpu=`
  (`LastGpuFrameMs`). `present=` alone was wall time around the whole `RenderFrame` call and
  could not say which side of it the time went to.

`movie-bar`, 1280x536 -> 2560x1072, 23.976 fps, 60-frame window, **no output dump**:

| where | ms/frame |
|---|---|
| main-queue GPU busy, total | **1.25** |
| - guides (motion + depth, render size) | 0.19 |
| - convert (decoded -> linear FP16) | 0.03 |
| - FSR 4 + CAS (the whole upscale) | **0.98** |
| - present draw | 0.06 |
| frame-generation island, CPU-blocking `EvaluateIsolated` | **5.19** |
| `Present()` (CPU) | 0.41 |
| frame-slot fence wait | 0.0005 |
| command recording, uploads, state setting (residual) | 0.93 |
| **machine total** | **~8.0 of a 41.7 ms budget (19 %)** |

Four things this settles:

1. **The frame is not GPU bound, not even close.** The main queue is busy 1.25 ms of 41.7
   and the CPU never waits on its fence (0.0005 ms). Upscaling a 1280x536 frame to
   2560x1072 through FSR 4 and CAS costs 0.98 ms on this card.
2. **Interpolation is the single largest block, and it is invisible to any GPU mark.** The
   island runs on its own device and `EvaluateIsolated` does not return until the generated
   frame is done, so ~5.2 ms of the frame budget is spent blocked in a call no pass
   timestamp can see. That is why `present=` reads 6.5 ms while every visible pass sums to
   1.25.
3. **A quality pass costing a fraction of a millisecond is affordable.** The post clamp and
   the dark-region filter together are under 0.05 ms of GPU here. The reason neither ships
   is the metric verdict and the picture trade, never the time.
4. **Do not read CPU cost off an A/B run.** The same clip with `DLSS5_OUTPUT_DUMP` writing
   12 frames (about 260 MB) reads `present=11.5 ms` against `present=6.5 ms` without it. The
   dump is inside `RenderFrame`, so every "present is expensive" reading taken from a dump
   run was measuring disk writes.

Shipped path unchanged: with `DLSS5_GPU_TIMING` unset there is no query heap, no `EndQuery`
and no `ResolveQueryData`, and the twelve dumped frames of `movie-bar` match the pre-change
build byte for byte (12/12).

## What the harness measures now, and what it still cannot

`analyze.py` computes false-motion rate, per-pixel temporal σ with its p99, cell flip
rate and cut precision/recall against the manifest's ground truth inside the single
streaming pass it makes over each run, and `report.md` carries them per clip/profile,
as deltas against `baseline` for every profile whose guide string differs, and as a
per-run cut table.

What still cannot be decided by measurement here: the NVOFA cost gate has no published
scale, so calibrating it wants the forward/backward agreement mask rather than another
invented threshold; `IsHDR` on the linear FP16 input is an A/B nobody has run on the
neural pass (Super Resolution's is in `docs/measurements/sr-quality-20260924/`, the
supplied exposure's in `docs/measurements/exposure-ab-20260923/`); and depth is answerable as
`depth-constant` versus `depth-proxy`, but depth from the NVOFA structure has no
estimator in the worker, so it would have to be computed offline and run as
`depth=file:`. The VSR literature's warp-error metric remains the shape to copy for
a stronger false-motion number than a luma tolerance can give: the flow rejection
thresholds were chosen by warping the previous frame's full-resolution pixels and
scoring the residual, which works just as well pointed at DLSS output.

To A/B a guide against the **upscaling** feature rather than neural rendering,
`UpscalingGpuSmoke` takes a probe form:
`UpscalingGpuSmoke.exe <clip> <targetHeight> <out.raw> mv=1,depth=1 <frames>`
writes every captured output frame as raw BGRA, so two runs can be compared byte
for byte. That is how the mask question was settled for DLSS-SR.

The head-line PSNR is not a reconstruction score on this pipeline. Splitting the luma
residual by scale shows the band below sigma 4 holding 97% of the squared error, so a pass
can improve the 1-4 px band by 2 dB and move the head-line by 0.03 - and a pass that
quietly softens the image can gain dB while giving away the only detail the eye reads at
1080p. `analyze.py --bands` adds the three-band residual split, the output's high-band
energy against the source's, and `bands.verdict()`, which refuses to call a change an
improvement unless every band holds and the texture survives. The measurements, the
calibration against deliberately degraded sources, and the twelve-arm re-judgement are in
`docs/BENCHMARK-METRIC-VALIDITY-zh.md`.

## Which neural settings change the image (2026-09-24, RenoDX 6.5.3)

Re-measured on the pinned runtime (ReShade 6.8.0.2155, RenoDX 6.5.3, DLSS-NR 310.8.0,
RTX 4080 SUPER) with `tools/benchmark/knobs.py`: every row renders a whole clip through
the worker at the player's shipped state - the keys `NeuralAddonOverridesFor` writes,
with `NRNormGovernor` at 0 - changed in exactly one key or one guide, and is compared
with the reference as decoded rgb24 bytes over every frame. Two clips:
`real-film-cuts` (102 frames, faces on 12 of 21 sampled frames) and `real-game-cuts`
(68 frames, a static game HUD). The reference was rendered twice to 0 differing bytes;
why it writes governor 0 is the next subsection. Full table, face shares and method:
[knobs-653 report](measurements/knobs-653-20260924/REPORT.md).

| control | change | bytes differing (film / game) | mean abs delta (film / game) |
|---|---|---:|---:|
| (reference, rendered again) | none | 0 % / 0 % | 0 / 0 |
| Style | 0 → 1 (Natural) | 76.37 % / 93.64 % | 5.79 / 6.36 |
| Style | 0 → 2 (Cinematic) | 76.32 % / 92.20 % | 4.34 / 5.87 |
| Passes | 1 → 2 | 69.97 % / 89.29 % | 2.31 / 3.63 |
| **Color strength** | 1.00 → 0.20 | **68.28 % / 88.69 %** | **2.06 / 3.47** |
| **Color strength** | 1.00 → 0.60 | **59.38 % / 81.66 %** | **1.22 / 2.09** |
| Intensity | 1.00 → 0.40 | 64.74 % / 85.94 % | 1.63 / 2.76 |
| Local tone | 1.00 → 0.30 | 63.46 % / 85.29 % | 1.51 / 2.55 |
| Local structure | 1.00 → 0.30 | 53.69 % / 78.65 % | 1.12 / 2.04 |
| Chained history (2 passes, vs 2 passes chained) | on → off | 49.41 % / 77.41 % | 0.89 / 2.08 |
| Motion-vector guide | on → off | 46.89 % / 81.94 % | 1.02 / 2.72 |
| Automatic mask | on → off | 43.80 % / 67.14 % | 0.68 / 1.28 |
| Skin structure | −1.00 → 0.00 | 43.13 % / 66.34 % | 0.78 / 1.27 |
| Skin structure | −1.00 → +0.25 / +0.50 / +0.99 | 38.7-42.5 % / 65.2-66.0 % | 0.59-0.76 / 1.22-1.26 |
| Depth guide | on → off (motion on) | 35.91 % / 63.23 % | 0.54 / 1.18 |
| **Skin structure** | −1.00 → −0.50, −0.01, **+1.00** | **0 % / 0 %** | 0 / 0 |
| **Skin structure, mask off** | any value | **0 % against mask off** | 0 |
| **Render preset** | 0 → 1, 0 → 3 | **0 % / 0 %** | 0 / 0 |
| **Global tone** (`NRGlobalTone`, not written by the player) | 1.00 → 0.00, 0.30, 1.05, 2.00 | **0 % / 0 %** | 0 / 0 |
| **UI correction** (`NRUICorrection`, not written by the player) | 0 → 1 | **0 % / 0 %** | 0 / 0 |

What the table decides in the UI:

- **Color strength changes the image**: 0.20 moves more of the picture than
  Intensity at 0.40, so the dialog shows it as a 0.00-1.00 slider (default 1.00).
- **The render preset is inert**, on a third runtime now, and stays hidden.
- **Skin structure's negative values follow Local structure.** Every negative value and
  exactly +1.00 render the shipped picture byte for byte here because structure is
  1.00 in this table; at structure 0.50, −1.00 renders byte-identical to skin 0.50
  ([knobs-upper report](measurements/knobs-upper-20261003/REPORT.md)). 0.00, 0.25,
  0.50 and 0.99 each give skin its own value, and the add-on's own overlay text
  ("negative smooths, positive enhances, 0 = neutral") does not describe what the
  runtime does. The dialog's slider reads **As structure** at its left end, written
  as −1.00, then 0.00 to 0.99, greyed out with "Mask off" while Automatic mask is off;
  a saved negative value or +1.00 loads as As structure.
- **Intensity stops at 1.00.** 1.30, 1.50 and 2.00 render byte-identical to 1.00 on
  six clips at every style, so the slider is 0.00-1.00 and a saved value above it
  loads as 1.00. Below 1.00 it acts almost exactly like Color strength (identical at
  0.00). The upper halves of Local tone and Local structure are live; the Strong
  preset, which leaned on Intensity 1.50, is now Local tone 2.00 and Local structure
  1.50 ([knobs-upper report](measurements/knobs-upper-20261003/REPORT.md)).
- **Skin structure needs the automatic mask**: with `NRAutoMask=0` its value changes
  nothing, which matches the add-on's description of the mask ("so the
  Character/Skin Structure response applies to them"), and the mask's tooltip says so.
- **Neither gives face protection**. The change a skin value makes lands on
  Haar-detected face boxes 2.1× as densely as their area, against 1.8× for Intensity
  and 1.9× for Color strength on the same frames: skin is barely more face-local than
  a global control, and the mask toggle less (1.35×). There is nothing here worth
  wiring into the compare mask as a "Protect skin" option, so nothing was.
- **Global tone and UI correction are inert** on this path at every value tried, so
  the player does not write them and the dialog does not show them.
  `NRUICorrection` is read as an integer (0.5 is stored back as 0).
- **Chained history changes the image**, once the harness writes `ConfigVersion`
  (below).

### Two harness corrections this table depends on

**The normalization governor.** The add-on's `NRNormGovernor` (0 off, 1 slew, 2
stable; the add-on's default is 2) settles its brightness divisor at
rates per second. On the two synthetic near/far clips a repeat of one configuration
at the default is not byte-identical: 12.5 % of bytes from frame 69 of `depth-pan`
and 26 % from frame 37 of `depth-subject`, mean |Δ| 0.41-0.46, worst frame 0.9-2.2
levels. At `NRNormGovernor=0` every repeat of every clip tried was identical, and on
the three NR-processed captures the governor changes nothing at all (0 bytes between
0 and 2, repeats identical). So the shipped render is reproducible on the captures
and not on saturated synthetic material, and every byte-for-byte comparison in the
harness now writes `NRNormGovernor=0`. Whether the player should write 0 too is a
flicker trade this table could not decide. `docs/measurements/governor-20260924`
did: off brings frame-to-frame pumping back (2.7-6× the governed mean-luma jitter on
three clips), stable's repeats differ on five of nine clips including real footage
with lighting changes (50.7 % of bytes), and slew (1) is reproducible in every render
and damps as stable does - so the player writes `NRNormGovernor=1`.

**Schema migration.** A `[RenoDX.DLSS5]` section without `ConfigVersion` is read by
6.5.3 as config schema v0 and migrated on load ("inherited
NRCodecMode/NRChainedHistory defaults adopted", a `.bak` beside the add-on), which sets
`NRChainedHistory` back to 1 and makes a chained-off profile render the chained
picture. So `run.py` writes the player's own managed keys plus `ConfigVersion=6`, the
stamp the add-on writes on first load and so the state of every player runtime after
its first launch; at the defaults this changes no pixel (identical digests with and
without the migration on three clips). The player writes `ConfigVersion=6` into a
section it creates (`src/ReShadeConfig.cpp`), because `packaging/ReShade.ini` carries
no `[RenoDX.DLSS5]` section; a preflight on a fresh runtime logs no migration and
leaves no `.bak`.

Settings and guides are part of the render identity, so every distinct combination
renders from scratch: changing an inert control such as the render preset still costs
a full re-render and produces byte-identical output.
