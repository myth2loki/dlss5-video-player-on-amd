#include "NeuralSettings.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <iterator>
#include <optional>
#include <string_view>

namespace {

constexpr const wchar_t* kSection = L"NeuralSettings";

std::string FormatFloat(float value)
{
    char buffer[64]{};
    std::snprintf(buffer, sizeof(buffer), "%.6f", static_cast<double>(value));
    return buffer;
}

std::wstring AbsoluteIni(const std::filesystem::path& ini)
{
    // The profile API treats relative names as Windows-directory files.
    std::error_code error;
    const auto absolute = std::filesystem::absolute(ini, error);
    return (error ? ini : absolute).wstring();
}

std::optional<std::wstring> ReadKey(const std::wstring& section, const std::wstring& path,
                              const wchar_t* key)
{
    constexpr wchar_t sentinel[] = L"\x01";
    wchar_t buffer[128]{};
    const DWORD length = GetPrivateProfileStringW(section.c_str(), key, sentinel, buffer,
                                                  static_cast<DWORD>(std::size(buffer)),
                                                  path.c_str());
    if (std::wstring_view(buffer, length) == sentinel) return std::nullopt;
    return std::wstring(buffer, length);
}

bool ReadFloat(const std::wstring& path, const wchar_t* key, float& value, float low,
               float high)
{
    const auto text = ReadKey(kSection, path, key);
    if (!text) return false;
    wchar_t* end = nullptr;
    const double parsed = std::wcstod(text->c_str(), &end);
    if (end && end != text->c_str() && std::isfinite(parsed))
        value = std::clamp(static_cast<float>(parsed), low, high);
    return true;
}

bool ReadInt(const std::wstring& path, const wchar_t* key, int& value, int low, int high)
{
    const auto text = ReadKey(kSection, path, key);
    if (!text) return false;
    wchar_t* end = nullptr;
    const long parsed = std::wcstol(text->c_str(), &end, 10);
    if (end && end != text->c_str()) value = std::clamp(static_cast<int>(parsed), low, high);
    return true;
}

bool ReadBool(const std::wstring& path, const wchar_t* key, bool& value)
{
    int number = value ? 1 : 0;
    if (!ReadInt(path, key, number, 0, 1)) return false;
    value = number == 1;
    return true;
}

bool WriteKey(const std::wstring& path, const wchar_t* key, const std::string& value)
{
    const std::wstring wide(value.begin(), value.end()); // ASCII digits only.
    return WritePrivateProfileStringW(kSection, key, wide.c_str(), path.c_str()) != FALSE;
}

} // namespace

std::vector<NeuralAddonOverride> NeuralAddonOverridesFor(const NeuralSettings& settings)
{
    std::vector<NeuralAddonOverride> overrides{
        {"NRIntensity", FormatFloat(settings.intensity)},
        {"NRLocalTone", FormatFloat(settings.localTone)},
        {"NRLocalStructure", FormatFloat(settings.localStructure)},
        {"NRSkinStructure", FormatFloat(settings.skinStructure)},
        {"NRColorStrength", FormatFloat(settings.colorStrength)},
        {"NRPreset", std::to_string(settings.preset)},
        {"NRStyle", std::to_string(settings.style)},
        {"NRAutoMask", settings.autoMask ? "1" : "0"},
        {"NRPasses", std::to_string(settings.passes)},
        {"NRChainedHistory", settings.chainedHistory ? "1" : "0"},
        {"NRNormGovernor", std::string(kPinnedNormGovernor)},
    };
    // Stacked passes 2..4 read their own strength keys and never NRIntensity or
    // NRColorStrength: at 2 passes and Intensity 0.40, adding NRPass2Intensity=0.40
    // changes the render by as much as Intensity itself does (docs/measurements/
    // knobs-upper-20261003). Unwritten they stay at 1.00, so the dialog's two
    // strength controls only reached the first pass. Every pass gets them.
    for (int pass = 2; pass <= kMaxNeuralPasses; ++pass) {
        overrides.emplace_back("NRPass" + std::to_string(pass) + "Intensity", FormatFloat(settings.intensity));
        overrides.emplace_back("NRPass" + std::to_string(pass) + "Color", FormatFloat(settings.colorStrength));
    }
    return overrides;
}

bool LoadNeuralSettings(const std::filesystem::path& ini, NeuralSettings& settings)
{
    const std::wstring path = AbsoluteIni(ini);
    int reuseDivisor = static_cast<int>(settings.nrReuseDivisor);
    const bool present[]{
        ReadFloat(path, L"Intensity", settings.intensity, 0.0f, kIntensityMax),
        ReadFloat(path, L"LocalTone", settings.localTone, 0.0f, 2.0f),
        ReadFloat(path, L"LocalStructure", settings.localStructure, 0.0f, 2.0f),
        ReadFloat(path, L"SkinStructure", settings.skinStructure, -1.0f, 1.0f),
        ReadFloat(path, L"ColorStrength", settings.colorStrength, 0.0f, 1.0f),
        ReadInt(path, L"Preset", settings.preset, 0, 3),
        ReadInt(path, L"Style", settings.style, 0, 2),
        ReadBool(path, L"AutoMask", settings.autoMask),
        ReadInt(path, L"Passes", settings.passes, 1, kMaxNeuralPasses),
        ReadInt(path, L"ReuseDivisor", reuseDivisor, 0, static_cast<int>(kMaxNrReuseDivisor)),
        ReadInt(path, L"Route", settings.route, 0, 1),
        ReadBool(path, L"ChainedHistory", settings.chainedHistory),
    };
    // The migration of a pre-Off value: see skin_structure. The next save
    // writes the normalized value back.
    settings.skinStructure = skin_structure::Normalize(settings.skinStructure);
    // 1 is not a divisor: it would mean a reused frame forever. A hand-edited
    // or stale value lands on Off rather than silently changing the picture.
    settings.nrReuseDivisor = NormalizeNrReuseDivisor(static_cast<uint32_t>(reuseDivisor));
    return std::ranges::any_of(present, [](bool value) { return value; });
}

bool SaveNeuralSettings(const std::filesystem::path& ini, const NeuralSettings& settings)
{
    const std::wstring path = AbsoluteIni(ini);
    const bool written[]{
        WriteKey(path, L"Intensity", FormatFloat(settings.intensity)),
        WriteKey(path, L"LocalTone", FormatFloat(settings.localTone)),
        WriteKey(path, L"LocalStructure", FormatFloat(settings.localStructure)),
        WriteKey(path, L"SkinStructure", FormatFloat(settings.skinStructure)),
        WriteKey(path, L"ColorStrength", FormatFloat(settings.colorStrength)),
        WriteKey(path, L"Preset", std::to_string(settings.preset)),
        WriteKey(path, L"Style", std::to_string(settings.style)),
        WriteKey(path, L"AutoMask", settings.autoMask ? "1" : "0"),
        WriteKey(path, L"Passes", std::to_string(settings.passes)),
        WriteKey(path, L"ReuseDivisor", std::to_string(settings.nrReuseDivisor)),
        WriteKey(path, L"Route", std::to_string(settings.route)),
        WriteKey(path, L"ChainedHistory", settings.chainedHistory ? "1" : "0"),
    };
    return std::ranges::all_of(written, [](bool value) { return value; });
}

namespace {
// The [RenoDX] keys are ASCII; widen to the wide string the profile API wants.
std::wstring WideKey(const char* key)
{
    std::wstring wide;
    for (const char* p = key; *p; ++p) wide.push_back(static_cast<wchar_t>(*p));
    return wide;
}
} // namespace

bool LoadRenoDxSettings(const std::filesystem::path& ini, RenoDxSettings& settings)
{
    const std::wstring path = AbsoluteIni(ini);
    settings = RenoDxSettings{}; // start at every default
    bool any = false;
    for (int i = 0; i < RenoDxSettings::Count; ++i) {
        const std::wstring key = WideKey(RenoDxSettings::kIniKey[i]);
        const auto text = ReadKey(L"RenoDX", path, key.c_str());
        if (!text) continue;
        any = true;
        wchar_t* end = nullptr;
        const double parsed = std::wcstod(text->c_str(), &end);
        if (end && end != text->c_str() && std::isfinite(parsed))
            settings.value[i] =
                std::clamp(parsed, RenoDxSettings::kLow[i], RenoDxSettings::kHigh[i]);
    }
    return any;
}

bool SaveRenoDxSettings(const std::filesystem::path& ini, const RenoDxSettings& settings)
{
    const std::wstring path = AbsoluteIni(ini);
    bool ok = true;
    for (int i = 0; i < RenoDxSettings::Count; ++i) {
        const std::wstring key = WideKey(RenoDxSettings::kIniKey[i]);
        // A knob at the look a fresh profile starts at is left out entirely:
        // the starting look is compiled in (RenoDxSettings::kStart), so writing
        // it would only pin a value the build already carries, and the section
        // stays as sparse as the user's own deviations. Deleting the key
        // (nullptr) is what keeps "the section is empty" exact - it means "this
        // profile never moved a knob", which is what the first-time migration
        // keys off.
        if (std::fabs(settings.value[i] - RenoDxSettings::kStart[i]) > 1e-6) {
            wchar_t number[32]{};
            swprintf_s(number, L"%.2f", settings.value[i]);
            ok &= WritePrivateProfileStringW(L"RenoDX", key.c_str(), number, path.c_str()) != FALSE;
        } else {
            ok &= WritePrivateProfileStringW(L"RenoDX", key.c_str(), nullptr, path.c_str()) != FALSE;
        }
    }
    return ok;
}

std::string CanonicalNeuralSettings(const NeuralSettings& settings)
{
    return "intensity=" + FormatFloat(settings.intensity) +
        " localTone=" + FormatFloat(settings.localTone) +
        " localStructure=" + FormatFloat(settings.localStructure) +
        " skinStructure=" + FormatFloat(settings.skinStructure) +
        " colorStrength=" + FormatFloat(settings.colorStrength) +
        " preset=" + std::to_string(settings.preset) +
        " style=" + std::to_string(settings.style) +
        " autoMask=" + (settings.autoMask ? "1" : "0") +
        " passes=" + std::to_string(settings.passes) +
        " chainedHistory=" + (settings.chainedHistory ? "1" : "0") +
        // Since every pass takes the strength controls, a stacked render with
        // either below 1.00 is a different picture from the one cached under the
        // same settings before: those renders get their own identity. Every
        // other render - one pass, or both at 1.00 - is byte for byte what it
        // was and keeps its key.
        (StrengthReachesStackedPasses(settings) ? " stackStrength=all" : "");
}
