#pragma once

#include "NeuralSettings.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Named starting points for the six neural controls.
//
// The controls are the right surface for someone who already knows what each
// one does. They are the wrong first contact: the repository's own issue #1 is
// "So what resolution do I have to give to this?", from someone who never got
// as far as the controls. A preset answers "what should I pick" in one click
// and leaves every slider reachable afterwards.
//
// Two rules this list keeps.
//
// The default is the best-looking setting, and it is also the recommended one.
// Nothing here trades picture quality for speed - every preset is one neural
// evaluation over the same frame at the same resolution, so they all cost the
// same. That is worth saying because it is the question a "preset" usually
// raises: the speed/quality trade in this player lives in Encoder settings
// (the NVENC preset, measured at 0.12 VMAF between p5 and p7 on ordinary
// content and 0.53 on noise-heavy), not here.
//
// No preset claims a quality number. The descriptions say which control moves
// and why, because that is what is actually known; inventing "sharper by X"
// would be off-voice against every other measured claim in this project.
namespace neural_presets {

struct Preset {
    // Stable key written to the ini, so a renamed label does not silently
    // change what a user had selected.
    std::string_view key;
    // What a person types and reads: the command line's --preset value. It
    // differs from the key only where a label was renamed - the default preset
    // is "Standard" because NVIDIA's Style already has a Natural, the control
    // that moves the picture furthest - and the key still parses.
    std::string_view name;
    std::string_view label;
    // One line, shown beside the choice. Says what moves, not how good it is.
    std::string_view description;
    // What the rung costs, measured rather than guessed. The project's rule
    // is that a quality choice is an explicit ladder with the measured cost
    // printed beside each rung; a ladder without the numbers is just a menu.
    std::string_view cost;
    NeuralSettings settings;
    // AMD Mochizuki RenoDX route presets (rdx-01 / rdx-03): whether the preset
    // turns the route on, the [RenoDX] layer knobs it sets, and the
    // MochizukiOverride pairs the stage-level look and pass-1 controls travel
    // in. False/empty for the four NVIDIA look presets, where `settings` alone
    // is the preset.
    bool renoDxRoute = false;
    std::array<double, RenoDxSettings::Count> renoDx{};
    std::string_view renoDxOverride{};
};

// Measured cost, 2026-09-21, RTX 5090.
//
// tools/verification/preset-cost.cpp runs the same 640x360 range render that
// NeuralRangeRenderSmoke performs - the code path a live session takes,
// preroll included - three times per preset, writing the add-on overrides
// exactly as the player does:
//
//   natural      6.29 / 6.30 / 6.35 s
//   detail-only  6.27 / 6.31 / 6.40 s
//   gentle       6.28 / 6.30 / 6.33 s
//   strong       6.31 / 6.31 / 6.35 s
//
// The spread between presets is 0.6%, which is smaller than the spread
// between passes of the same preset. They all run the same NGX feature at the
// same resolution for the same frame count and differ only in inference
// parameters - so this says what it looked like it would say, but it is
// measured rather than assumed, and if a future runtime makes a parameter
// expensive the tool will show it.
//
// That answer is worth printing precisely because it is "no cost": a viewer
// choosing between four rungs needs to know the choice is about the look and
// nothing else.

// ---- AMD Mochizuki RenoDX route presets (2026-12-20) ----------------------
//
// The two arms the multi-pass scan kept (docs/measurements/multipass-renodx-20261220):
// the PBE Layer-2 look on the Mochizuki runtime's RenoDX route.
//   01: one Cinematic pass (style 2, intensity 0.91, local tone 0.28) - the
//       scan's lowest ghosting/flicker.
//   03: pass 1 Standard (1.00 / 1.00), pass 2 owns Cinematic (0.91 / 0.28) -
//       the best two-stage shape; better colour/texture, about 2x the ghosting.
// Both share the look: detail 0.80, highlights 0.60, tone 1.19, shadows 1.00,
// colour 1.00, detail radius 1.00, detail stability 0.00 (off), look stabilise
// 0.00, stabilise 60 ms, mvec 1.0, look mode on, chained history on, plus the
// stage-level knobs below (0.85 resolution scale, look strength 1.48, brighten
// 0.70, darken 0.31, midtones 0.75, halo 0.05 / halo bright 0.10).
//
// The stage-level knobs and pass 1's own style/intensity/tone have no panel
// field in RenoDxSettings; they travel as MochizukiOverride pairs, which is the
// only way the runtime's ABI takes them today. Applying a preset writes them to
// [AmdNeural] MochizukiOverride (merging around any other hand-written pair) so
// the selection survives a restart; the route and the layer knobs persist in
// [NeuralSettings] Route and [RenoDX] as usual.
using RenoDxValues = std::array<double, RenoDxSettings::Count>;

inline constexpr std::string_view kRenoDx01Override =
    "reno_style=2;reno_intensity=0.91;reno_local_tone=0.28;"
    "reno_resolution_scale=0.85;reno_look_strength=1.48;reno_look_brighten=0.70;"
    "reno_look_darken=0.31;reno_look_midtones=0.75;reno_look_halo_bright=0.10;reno_look_halo=0.05";
inline constexpr std::string_view kRenoDx03Override =
    "reno_style=0;reno_intensity=1.00;reno_local_tone=1.00;"
    "reno_resolution_scale=0.85;reno_look_strength=1.48;reno_look_brighten=0.70;"
    "reno_look_darken=0.31;reno_look_midtones=0.75;reno_look_halo_bright=0.10;reno_look_halo=0.05";

// The look both RenoDX presets share. Unused later passes sit at the package's
// "follow pass 1 / standard / 1.0 / 1.0", which is what the measured arms wrote
// and what makes ApplyNeuralRoute add no per-pass override for them.
inline constexpr RenoDxValues RenoDxLookValues()
{
    RenoDxValues values{};
    for (int i = 0; i < RenoDxSettings::Count; ++i) values[i] = RenoDxSettings::kStart[i];
    using R = RenoDxSettings;
    values[R::Detail] = 0.80;
    values[R::Highlights] = 0.60;
    values[R::Tone] = 1.19;
    values[R::Shadows] = 1.00;
    values[R::Colour] = 1.00;
    values[R::DetailRadius] = 1.00;
    values[R::DetailStability] = 0.00;
    values[R::LookStabilize] = 0.00;
    values[R::StabilizeMs] = 60.00;
    values[R::MvecScaleX] = 1.00;
    values[R::MvecScaleY] = 1.00;
    values[R::LookMode] = 1.00;
    values[R::ChainedHistory] = 1.00;
    for (int slot = 0; slot < 3; ++slot) {
        const int base = R::Pass2Follow + slot * 4;
        values[base + 0] = 1.00;
        values[base + 1] = 0.00;
        values[base + 2] = 1.00;
        values[base + 3] = 1.00;
    }
    return values;
}

inline constexpr RenoDxValues RenoDx01Values()
{
    RenoDxValues values = RenoDxLookValues();
    values[RenoDxSettings::RenoPasses] = 1.00;
    return values;
}

inline constexpr RenoDxValues RenoDx03Values()
{
    RenoDxValues values = RenoDxLookValues();
    using R = RenoDxSettings;
    values[R::RenoPasses] = 2.00;
    values[R::Pass2Follow] = 0.00;
    values[R::Pass2Style] = 2.00;
    values[R::Pass2Intensity] = 0.91;
    values[R::Pass2Tone] = 0.28;
    return values;
}

// The NeuralSettings the RenoDX presets carry: the neutral defaults with the
// route on. On route 1 the Mochizuki runtime reads the RenoDX layer's own
// controls, not these (measured 2026-12-20: changing every one of them on arm
// 01 rendered byte-identical output), so the neutral values are the honest ones;
// route=1 is what the panel's switch and the saved profile key on.
inline constexpr NeuralSettings kRenoDxNeuralSettings{
    1.0f, 1.0f, 1.0f, -1.0f, 1.0f, 0, 0, true, 1, 1, true};

// `Standard` (key `natural`) first: it is the shipped default, and the order is
// the order the UI offers them in.
inline constexpr Preset kPresets[] = {
    {"natural", "standard", "Standard (recommended)",
     "Every control at its default. The render the project measures and the "
     "screenshots were taken with.",
     "6.30 s measured. Every preset renders in the same time - they change the "
     "look, not the speed.",
     NeuralSettings{}},

    {"detail-only", "detail-only", "Detail only",
     "Keeps the source colour and lets the model change structure alone - "
     "NRColorStrength to 0. For material whose grade you do not want touched.",
     "6.31 s measured. Every preset renders in the same time - they change the "
     "look, not the speed.",
     NeuralSettings{1.0f, 1.0f, 1.0f, -1.0f, 0.0f, 0, 0, true}},

    {"gentle", "gentle", "Gentle",
     "Half intensity and softer local structure. For faces and film grain, "
     "where a full-strength render is the one that reads as waxy.",
     "6.30 s measured. Every preset renders in the same time - they change the "
     "look, not the speed.",
     NeuralSettings{0.5f, 1.0f, 0.5f, 0.0f, 1.0f, 0, 0, true}},

    // Strong used to be Intensity 1.50 / tone 1.25 / structure 1.50: its Intensity
    // rendered byte-identical to 1.00 and it landed 6 % further from the source
    // than Natural. Tone 2.00 and structure 1.50 land 22 % further (8-41 % over six
    // clips) - docs/measurements/knobs-upper-20261003.
    {"strong", "strong", "Strong",
     "Local tone 2.00 and local structure 1.50: the model's change pushed about a "
     "fifth further from the source than Natural. For heavily compressed sources - "
     "a low-bitrate stream - where the default leaves the artefacts visible.",
     "6.31 s measured. Every preset renders in the same time - they change the "
     "look, not the speed.",
     NeuralSettings{1.0f, 2.0f, 1.5f, -1.0f, 1.0f, 0, 0, true}},

    // AMD Mochizuki RenoDX route. Measured in
    // docs/measurements/multipass-renodx-20261220: 01 is the cleanest temporal
    // result (ghost 0.723, 2.77 ms/frame), 03 the best two-stage shape
    // (ghost 1.578, 5.82 ms/frame) - both against the PBE Layer-2 look.
    {"rdx-01", "rdx-01", "RenoDX 01: Cinematic 1-pass",
     "AMD Mochizuki RenoDX route with the PBE Layer-2 look on one Cinematic pass "
     "(intensity 0.91, local tone 0.28). The multi-pass scan's cleanest temporal "
     "result: lowest ghosting and flicker of the scan.",
     "2.77 ms/frame measured (RX 9070 XT, 1920x800, small network, 1 pass). Turns "
     "the route on and writes the look into MochizukiOverride.",
     kRenoDxNeuralSettings, true, RenoDx01Values(), kRenoDx01Override},

    {"rdx-03", "rdx-03", "RenoDX 03: Standard to Cinematic",
     "The scan's best two-stage shape: pass 1 Standard (structure), pass 2 owns "
     "Cinematic at intensity 0.91 / local tone 0.28 with the same look. Better "
     "colour and texture than repeating pass 1; ghosting about doubles against rdx-01.",
     "5.82 ms/frame measured (RX 9070 XT, 1920x800, small network, 2 passes). Turns "
     "the route on and writes the look into MochizukiOverride.",
     kRenoDxNeuralSettings, true, RenoDx03Values(), kRenoDx03Override},
};

inline constexpr size_t kPresetCount = sizeof(kPresets) / sizeof(kPresets[0]);

// The shipped default, and the one a first run gets.
inline constexpr size_t kDefaultPresetIndex = 0;

// The preset whose settings these are, or kPresetCount when the user has moved
// a control away from all of them. "Custom" is a real state, not a failure:
// the presets are starting points and editing one afterwards is the expected
// path.
inline size_t IndexOf(const NeuralSettings& settings)
{
    for (size_t index = 0; index < kPresetCount; ++index)
        if (kPresets[index].settings == settings) return index;
    return kPresetCount;
}

// Lookup by the key persisted in the ini. kPresetCount for an unknown key, so
// a file written by a later version does not silently land on a preset that
// means something else.
inline size_t IndexOfKey(std::string_view key)
{
    for (size_t index = 0; index < kPresetCount; ++index)
        if (kPresets[index].key == key) return index;
    return kPresetCount;
}

// ---- The RenoDX presets' recipe, as functions over the live settings ------
//
// The four NVIDIA presets are their NeuralSettings alone; the two RenoDX ones
// also carry the route, the [RenoDX] layer knobs and ten MochizukiOverride
// pairs. These helpers are the one spelling of that recipe shared by the
// dialog/menu detection, the preset apply and `--preset` on the command line.

inline RenoDxSettings PresetRenoDx(const Preset& preset)
{
    if (!preset.renoDxRoute) return RenoDxSettings{};
    RenoDxSettings out;
    for (int i = 0; i < RenoDxSettings::Count; ++i) out.value[i] = preset.renoDx[i];
    return out;
}

// The MochizukiOverride names a RenoDX preset owns. A preset apply replaces
// exactly these and keeps every other hand-written pair in the line.
inline constexpr std::string_view kRenoDxPresetOverrideKeys[] = {
    "reno_style", "reno_intensity", "reno_local_tone", "reno_resolution_scale",
    "reno_look_strength", "reno_look_brighten", "reno_look_darken", "reno_look_midtones",
    "reno_look_halo", "reno_look_halo_bright"};

inline bool IsRenoDxPresetOverrideKey(std::string_view name)
{
    for (const std::string_view key : kRenoDxPresetOverrideKeys)
        if (key == name) return true;
    return false;
}

inline std::vector<std::pair<std::string, double>> ParseRenoDxPresetOverrides(std::string_view text)
{
    std::vector<std::pair<std::string, double>> out;
    size_t start = 0;
    while (start < text.size()) {
        const size_t semi = text.find(';', start);
        const std::string_view item =
            text.substr(start, semi == std::string_view::npos ? std::string_view::npos : semi - start);
        start = semi == std::string_view::npos ? text.size() : semi + 1;
        const size_t eq = item.find('=');
        if (eq == std::string_view::npos || eq == 0 || eq + 1 >= item.size()) continue;
        std::string value(item.substr(eq + 1));
        char* end = nullptr;
        const double parsed = std::strtod(value.c_str(), &end);
        if (end == value.c_str() || *end != '\0' || !std::isfinite(parsed)) continue;
        out.emplace_back(std::string(item.substr(0, eq)), parsed);
    }
    return out;
}

// The MochizukiOverride line after a preset is applied: existing pairs the
// preset does not own are kept, the preset's own ten replace the previous ones.
// Values are written as the two-decimal tokens the runtime line uses, so the
// line reads back as the same doubles it was applied from.
inline std::string MergeRenoDxPresetOverrides(std::string_view existing, std::string_view presetOverrides)
{
    std::string out;
    const auto append = [&out](std::string_view item) {
        if (item.empty()) return;
        if (!out.empty()) out.push_back(';');
        out.append(item);
    };
    size_t start = 0;
    while (start < existing.size()) {
        const size_t semi = existing.find(';', start);
        const std::string_view item =
            existing.substr(start, semi == std::string_view::npos ? std::string_view::npos : semi - start);
        start = semi == std::string_view::npos ? existing.size() : semi + 1;
        const size_t eq = item.find('=');
        if (eq == std::string_view::npos || eq == 0) continue;
        if (IsRenoDxPresetOverrideKey(item.substr(0, eq))) continue;
        append(item);
    }
    for (const auto& [name, value] : ParseRenoDxPresetOverrides(presetOverrides)) {
        char number[32]{};
        std::snprintf(number, sizeof(number), "%.2f", value);
        std::string pair = name;
        pair.push_back('=');
        pair.append(number);
        append(pair);
    }
    return out;
}

// What the runtime's controls hold once ApplyNeuralSettings has applied the
// preset: the preset's own pairs first, then the keys ApplyNeuralRoute derives
// from the layer knobs (renodx_enabled, reno_look_mode, the moved look knobs) -
// the exact list MochizukiOptions::overrides carries into the job key.
inline MochizukiOptions PresetMochizukiOptions(const Preset& preset)
{
    MochizukiOptions options;
    if (!preset.renoDxRoute) return options;
    options.overrides = ParseRenoDxPresetOverrides(preset.renoDxOverride);
    ApplyNeuralRoute(options, true, PresetRenoDx(preset));
    return options;
}

// Whether the live settings are this preset's. For the NVIDIA look presets
// that is their NeuralSettings; for a RenoDX preset it also needs the route,
// the layer knobs and the effective override list to be the preset's, because
// those are as much a part of its picture (and of its job key) as the controls.
inline bool PresetMatches(const Preset& preset, const NeuralSettings& settings,
                          const RenoDxSettings& renoDx, const MochizukiOptions& mochizuki)
{
    if (!(preset.settings == settings)) return false;
    if (!preset.renoDxRoute) return true;
    if (!(PresetRenoDx(preset) == renoDx)) return false;
    return mochizuki.overrides == PresetMochizukiOptions(preset).overrides;
}

// The preset the live state is, or kPresetCount (Custom).
inline size_t IndexOf(const NeuralSettings& settings, const RenoDxSettings& renoDx,
                      const MochizukiOptions& mochizuki)
{
    for (size_t index = 0; index < kPresetCount; ++index)
        if (PresetMatches(kPresets[index], settings, renoDx, mochizuki)) return index;
    return kPresetCount;
}

} // namespace neural_presets
