#pragma once

#include "ReShadeConfig.h"
#include "NeuralRenderTypes.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// Player-owned RenoDX 6.5.3 neural tuning. Field defaults, key names and value
// ranges follow the add-on's persisted [RenoDX.DLSS5] controls as exercised by
// the MIT-licensed DLSS5-Feeder project, confirmed against the pinned build's
// own overlay strings, and echoed in RenoDX's "active settings" log line.
// Ranges: intensity 0..1 (kIntensityMax below; the add-on takes 0..2 but the
// runtime applies no more than 1), localTone/localStructure 0..2, skinStructure
// follow-structure or 0..0.99 (skin_structure below), colorStrength 0..1,
// preset 0..3, style 0..2, passes 1..4.
//
// `passes` and `chainedHistory` arrived with RenoDX 6.x and have no 4.70
// equivalent. Stacking is the one place where an offline video render and a
// game want opposite things: the add-on's own overlay warns a game off extra
// passes because each one costs a full neural evaluate against a frame budget,
// and this renderer has no frame budget - it has a progress bar. The cost is
// render time, which the pace forecast already measures and reports.
struct NeuralSettings {
    float intensity{1.0f};       // NRIntensity
    // 1.0 is the shipped default: the runtime's own, and the value the picture
    // was A/B'd at against 2.0 (docs/AMD-MOCHIZUKI-COEXIST-PLAN-zh.md 15.8:
    // at 2.0 the render is darker and flatter without buying texture). Raising
    // it applies local tone on every pass, which is what the higher rungs of
    // this slider always did.
    float localTone{1.0f};       // NRLocalTone
    float localStructure{1.0f};  // NRLocalStructure
    float skinStructure{-1.0f};  // NRSkinStructure; -1 (skin_structure::kOff) follows localStructure
    float colorStrength{1.0f};   // NRColorStrength
    int preset{0};               // NRPreset
    int style{0};                // NRStyle
    bool autoMask{true};         // NRAutoMask
    int passes{1};               // NRPasses
    // AMD inference reuse: 0 off, or 2/3/4 source frames per NR evaluation.
    // One of every N frames reuses the previous evaluation's residual, warped
    // by this frame's motion field; the other N-1 frames are full evaluations.
    // It never stacks two reused frames, so a bad vector can affect one frame.
    // NVIDIA has no such switch: the field is left at 0 on that backend.
    uint32_t nrReuseDivisor{0};
    // The parent question on the Mochizuki runtime: 0 stacks the model (the
    // passes ladder above), 1 hands the frame to that runtime's RenoDX layer
    // instead. The two are exclusive rather than additive - the adapter's renodx
    // branch sets max_passes = 1 when it builds the network, so a count above
    // one under route 1 is a number the picture never sees - which is why the
    // panel greys the ladder instead of leaving the two to disagree.
    int route{0};                // NRRoute, Mochizuki only
    bool chainedHistory{true};   // NRChainedHistory

    friend bool operator==(const NeuralSettings&, const NeuralSettings&) = default;
};

// The most Intensity the runtime applies. DLSS-NR 310.8 (the pinned 310.8.SF-v2) renders 1.30, 1.50 and
// 2.00 byte-identical to 1.00 at every style (docs/measurements/
// knobs-upper-20261003), although RenoDX 6.5.3 accepts 0..2 and passes the value
// through. Everything that sets Intensity holds it here, so a value above it is
// never a second cache identity for the same picture.
inline constexpr float kIntensityMax = 1.0f;

// RenoDX 6.5.3 stacks the model at most four times (NRPasses 1..4).
inline constexpr int kMaxNeuralPasses = 4;

// The reuse ladder is deliberately sparse: 0 is off, and 2/3/4 are the three
// measured points. Any other value is an off value, not a smaller divisor -
// handing 1 to the scheduler would mean "reuse every frame", which the chain
// cannot do without a stale residual.
inline constexpr uint32_t kMaxNrReuseDivisor = 4;
inline uint32_t NormalizeNrReuseDivisor(uint32_t value) noexcept
{
    return value >= 2 && value <= kMaxNrReuseDivisor ? value : 0u;
}

// Whether a render stacks passes with a strength control below 1.00 - the case
// where writing NRPass{2..4}Intensity/Color changes the picture, and so the one
// that needs its own cache identity (CanonicalNeuralSettings).
inline bool StrengthReachesStackedPasses(const NeuralSettings& settings)
{
    return settings.passes > 1 && (settings.intensity != 1.0f || settings.colorStrength != 1.0f);
}

// Skin structure as DLSS-NR 310.8 reads NRSkinStructure: a negative value makes
// skin follow Local structure (docs/measurements/knobs-upper-20261003 - at
// structure 0.50, -1 renders byte-identical to skin 0.50), and 0.00..0.99 give
// skin its own value; with NRAutoMask=0 no value changes anything. The earlier
// table (knobs-653-20260924) saw every negative value and +1.00 render the
// default only because structure was 1.00 there. The dialog's left end, kOff,
// is that "follow structure" and is labelled so; it is written as -1.000000,
// the value the player has always shipped, so the default render and its cache
// key stay put. +1.00 is a real value (skin 1.00) that Normalize still folds
// into kOff: the same picture at the default structure, not at others.
namespace skin_structure {
inline constexpr float kOff = -1.0f;
inline constexpr float kMax = 0.99f;
// The dialog's trackbar: 0 follows structure, 1..100 are 0.00..0.99 in steps of 0.01.
inline constexpr int kSliderMax = 100;

inline bool IsOff(float value) { return !(value >= 0.0f && value < 1.0f); }

// What a saved or hand-edited value means now: any negative value follows
// structure and becomes kOff, +1.00 and above fold into it too (see above), and
// anything else is held inside 0..0.99. Idempotent.
inline float Normalize(float value)
{
    if (IsOff(value)) return kOff;
    return value > kMax ? kMax : value;
}

inline int SliderPosition(float value)
{
    if (IsOff(value)) return 0;
    const int hundredths = static_cast<int>(Normalize(value) * 100.0f + 0.5f);
    return hundredths + 1;
}

inline float FromSliderPosition(int position)
{
    if (position <= 0) return kOff;
    const int hundredths = position > kSliderMax ? kSliderMax - 1 : position - 1;
    return static_cast<float>(hundredths) / 100.0f;
}
} // namespace skin_structure

// The add-on's normalization governor (NRNormGovernor: 0 off, 1 slew, 2 stable),
// pinned to slew rather than left at the add-on's default of stable. Measured in
// docs/measurements/governor-20260924: at stable a repeat of one render differs
// from itself wherever the governor moves - 50.7 % of the bytes of a real clip
// with lighting changes, three distinct results from three renders on each of
// five clips - because it settles at rates per second of render time, and the
// render cache assumes a render is a function of its key. Off is reproducible
// but brings the pumping back (added frame-to-frame mean-luma change 0.45
// against 0.17 on flash-exposure); slew was identical in every render (four or
// five per clip) and damps as stable does, within 0.02-0.04. On the
// three real captures all three values render the same bytes. Not a setting:
// a render property, keyed through the settings snapshot like any other key.
inline constexpr std::string_view kPinnedNormGovernor = "1";

// Exact-case [RenoDX.DLSS5] overrides in field order, then the pinned governor.
// Floats use RenoDX's six-decimal form ("1.000000"), integers are plain and
// booleans are 0/1.
std::vector<NeuralAddonOverride> NeuralAddonOverridesFor(const NeuralSettings& settings);

// [NeuralSettings] section of the player's DLSSVideoPlayer.ini. Load leaves
// absent keys at their defaults, clamps values into range (a saved skin
// structure through skin_structure::Normalize, so a -0.50 or +1.00 an older
// build saved loads as the Off it always rendered as) and returns false
// when the section holds no recognised key. Save returns false when any key
// could not be written. Relative paths are resolved against the current
// directory before use.
bool LoadNeuralSettings(const std::filesystem::path& ini, NeuralSettings& settings);
bool SaveNeuralSettings(const std::filesystem::path& ini, const NeuralSettings& settings);

// [RenoDX] section of the player's DLSSVideoPlayer.ini: the player-owned home of
// the twelve RenoDX layer knobs (see RenoDxSettings in NeuralRenderTypes.h).
// The dialog is the section's sole writer; ApplyNeuralRoute reads it through
// MochizukiOptions::overrides and the dialog commits it on Apply, so a knob the
// user never moved is never pinned into the controls the render reads.
//
// Load leaves an absent knob at its package default and clamps a hand-edited or
// out-of-range value into range; it returns false when the section holds no
// recognised knob, which is the signal to migrate the measured group in the
// first time RenoDX is enabled. Save writes only the knobs that differ from
// their default (a key is deleted, not left at its default) so an all-default
// profile keeps no [RenoDX] noise and the migration's "empty" test stays exact.
bool LoadRenoDxSettings(const std::filesystem::path& ini, RenoDxSettings& settings);
bool SaveRenoDxSettings(const std::filesystem::path& ini, const RenoDxSettings& settings);

// One-line canonical form for logs, e.g.
// "intensity=1.000000 localTone=1.000000 ... preset=0 style=0 autoMask=1".
std::string CanonicalNeuralSettings(const NeuralSettings& settings);
