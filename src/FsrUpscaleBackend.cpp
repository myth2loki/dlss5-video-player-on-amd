// FsrUpscaleBackend.cpp — AMD FSR Upscaling 4.1.1 as the playback upscaler.
//
// Two things are worth knowing before reading the call sequence.
//
// The first is that FSR is a *temporal* upscaler built for a renderer, and a
// decoded frame is not a rendered one: there is no jitter, no depth, no motion
// vectors, no exposure and no camera. The class comment in the header says how
// each is supplied; every one of them is a constant, and the constants are
// written on the GPU rather than uploaded, because the frame generation's
// hardest-won lesson here is that touching a staging buffer (Map/Unmap) while an
// FFX context is alive takes the device down on the next execute.
//
// The second is that this backend is a replacement for a filter, not for a
// contract: it is handed the same linear FP16 frame at the same size and writes
// the same target the Catmull-Rom pass wrote, so "which upscaler ran" is one
// branch in the renderer and the sharpen, the present slot and everything above
// them never learn which one it was.

#include "FsrUpscaleBackend.h"

#include "FsrFrameGenAbi.h"
#include "FsrUpscaleAbi.h"
#include "Log.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>
#include <windows.h>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

// The shared ABI (context handle, resource description, entry-point types and
// the resource-state/usage bit flags) is the frame generation's declaration:
// both effects are the same C API. Only the TYPES are imported: the state,
// usage and descriptor-type values below are preprocessor macros, and a using
// declaration for one expands to `using ns::(1 << 2);` - the compiler reads
// the parenthesis as the name and stops.
using fsr_fg::ffxContext;
using fsr_fg::ffxCreateBackendDX12Desc;
using fsr_fg::kFfxReturnOk;
using fsr_fg::PfnFfxConfigure;
using fsr_fg::PfnFfxCreateContext;
using fsr_fg::PfnFfxDestroyContext;
using fsr_fg::PfnFfxDispatch;
using fsr_fg::PfnFfxQuery;

using fsr_up::ffxConfigureDescUpscaleKeyValue;
using fsr_up::ffxCreateContextDescUpscale;
using fsr_up::ffxCreateContextDescUpscaleVersion;
using fsr_up::ffxDispatchDescUpscale;
using fsr_up::ffxQueryDescUpscaleGetResourceRequirements;
using fsr_up::kApiVersion;

namespace {

// The UPSCALE implementation, loaded directly. The loader is not used, because
// it does not reliably find its effect DLLs: it resolves them with
// LoadLibraryA, which follows the process search path, not the
// LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR flag a caller used to load the loader
// itself. When the effect is reachable the loader accepts this same chain
// (measured 0, same device, same headers); when it is not, it answers 2 -
// FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE - for every chain including a
// fabricated one, which is what shows the chain is never read and the failure
// is a missing file rather than a mismatched ABI. Loading the effect directly
// keeps that file in hand, so no directory layout can produce the failure at
// all. Its absence is a much more informative error than "CreateContext
// answered 0x..." with no hint that a file is missing, so it is checked first.
constexpr wchar_t kUpscalerName[] = L"amd_fidelityfx_upscaler_dx12.dll";

std::vector<fs::path> SearchDirectories()
{
    std::vector<fs::path> directories;
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) > 0)
        directories.push_back(fs::path(exe).parent_path());
    if (wchar_t sdk[MAX_PATH]{}; GetEnvironmentVariableW(L"FFX_SDK_ROOT", sdk, MAX_PATH) > 0)
        directories.push_back(fs::path(sdk) / L"Kits" / L"FidelityFX" / L"signedbin");
    // A developer's SDK clone, so a locally built player picks it up without
    // staging anything (the frame generation searches the same place).
    directories.push_back(fs::path(L"F:/dlss5-video/FidelityFX-SDK/Kits/FidelityFX/signedbin"));
    return directories;
}

std::wstring ToWide(const char* text)
{
    if (!text) return {};
    return std::wstring(text, text + std::strlen(text));
}

std::wstring Hex(uint32_t value)
{
    wchar_t buffer[16];
    std::swprintf(buffer, 16, L"0x%08x", value);
    return std::wstring(buffer);
}

// The runtime's own diagnostics (the DEBUG_CHECKING flag is what makes it emit
// them): a wrong unit or an implausible camera reaches the log instead of
// failing silently. It may be called from the runtime's threads.
void FFX_API UpscaleMessage(uint32_t type, const wchar_t* message)
{
    if (!message) return;
    // Not logged here: the backend has no logger of its own on purpose (the
    // frame generation has none either). The renderer reports the outcome; a
    // per-dispatch callback would flood the log. Captured for the first few,
    // which is where an integration mistake shows up.
    static std::atomic<uint32_t> g_seen{0};
    if (g_seen.fetch_add(1u) < 8u)
        OutputDebugStringW((std::wstring(L"[fsr4] (") + std::to_wstring(type) + L") " +
                            message + L"\n").c_str());
}

PfnFfxCreateContext g_createContext = nullptr;
PfnFfxDestroyContext g_destroyContext = nullptr;
PfnFfxDispatch g_dispatch = nullptr;
PfnFfxConfigure g_configure = nullptr;
PfnFfxQuery g_query = nullptr;

// One line is enough: the first frame with a reactive resource says exactly
// what the runtime was handed. The renderer's own log already proves the mask
// texture was generated and transformed; this closes the last gap between
// "the mask is nontrivial" and "the effect received it".
std::atomic<uint32_t> g_loggedReactiveResource{0};

bool ConfigureUpscaleConstant(void** context, uint64_t key, float value,
                              const char* name)
{
    if (!g_configure || !context || !*context) return false;
    ffxConfigureDescUpscaleKeyValue desc{};
    desc.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
    desc.header.pNext = nullptr;
    desc.key = key;
    desc.u64 = 0;
    // The SDK dereferences this pointer when it applies the constant; a local
    // is safe because Configure copies the value before it returns.
    desc.ptr = &value;
    const int32_t rc = g_configure(context, &desc.header);
    if (rc != kFfxReturnOk) {
        LOG("FSR 4 upscaler: ffxConfigure(" << name << ") returned 0x"
            << std::hex << static_cast<uint32_t>(rc) << std::dec << ".");
        return false;
    }
    LOG("FSR 4 upscaler override " << name << "=" << value << ".");
    return true;
}

bool ReadFloatEnv(const wchar_t* name, float minimum, float maximum, float* out)
{
    wchar_t value[32]{};
    if (!out || GetEnvironmentVariableW(name, value, 32) == 0) return false;
    const float parsed = static_cast<float>(_wtof(value));
    if (!std::isfinite(parsed)) return false;
    *out = std::clamp(parsed, minimum, maximum);
    return true;
}

template <typename Descriptor>
fsr_fg::ffxApiHeader* NextHeader(Descriptor& descriptor)
{
    return &descriptor.header;
}

D3D12_RESOURCE_DESC TextureDesc(uint32_t width, uint32_t height, DXGI_FORMAT format)
{
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    // RENDER_TARGET because the constants are written with a clear (see the
    // header): a clear is a GPU write with no staging buffer, and the TDR the
    // frame generation mapped its way into cannot happen without one.
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    return desc;
}

} // namespace

FsrUpscaleBackend::~FsrUpscaleBackend() { Shutdown(); }

std::wstring FsrUpscaleBackend::RuntimeSearchDescription()
{
    std::wstring text;
    for (const auto& directory : SearchDirectories()) {
        if (!text.empty()) text += L", ";
        text += directory.wstring();
    }
    return text;
}

bool FsrUpscaleBackend::RuntimePresent(std::wstring* foundPath, std::wstring* detail)
{
    std::error_code ec;
    // First match wins, in the same search order the frame generation uses, so a
    // player staged beside its runtime is preferred over the developer's SDK tree.
    for (const auto& directory : SearchDirectories()) {
        const fs::path candidate = directory / kUpscalerName;
        if (fs::is_regular_file(candidate, ec)) {
            if (foundPath) *foundPath = candidate.wstring();
            if (detail) detail->clear();
            return true;
        }
    }
    if (detail)
        *detail = std::wstring(kUpscalerName) + L" was not found in: " +
                  RuntimeSearchDescription() +
                  L". It ships with FidelityFX-SDK/Kits/FidelityFX/signedbin.";
    return false;
}

bool FsrUpscaleBackend::LoadRuntime()
{
    if (m_module) return true;

    std::wstring path, detail;
    if (!RuntimePresent(&path, &detail)) {
        m_lastError = 0x80070002;   // ERROR_FILE_NOT_FOUND
        m_lastDetail = L"AMD FSR upscaling was not found. " + detail;
        return false;
    }

    m_module = LoadLibraryExW(path.c_str(), nullptr,
                              LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!m_module) {
        m_lastError = static_cast<uint32_t>(GetLastError());
        m_lastDetail = L"Loading " + path + L" failed with Win32 error " +
                       std::to_wstring(GetLastError()) + L".";
        return false;
    }
    g_createContext = reinterpret_cast<PfnFfxCreateContext>(
        GetProcAddress(m_module, "ffxCreateContext"));
    g_destroyContext = reinterpret_cast<PfnFfxDestroyContext>(
        GetProcAddress(m_module, "ffxDestroyContext"));
    g_dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(m_module, "ffxDispatch"));
    if (!g_createContext || !g_dispatch) {
        m_lastDetail = path + L" does not export the FidelityFX C API "
                              L"(ffxCreateContext/ffxDispatch).";
        m_lastError = 0x8007007E;   // ERROR_PROC_NOT_FOUND
        FreeLibrary(m_module);
        m_module = nullptr;
        return false;
    }
    // Optional in the sense that an older runtime can omit them: Create and
    // Dispatch are enough to render. Query is how the runtime declares whether
    // it consumes the reactive mask, and Configure is how the documented
    // reactiveness constants are set; both are logged so a no-op A/B has a
    // machine-level explanation instead of a guess.
    g_query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(m_module, "ffxQuery"));
    g_configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(m_module, "ffxConfigure"));
    LOG("FSR 4 upscaler runtime exports ffxQuery=" << static_cast<int>(g_query != nullptr)
        << " ffxConfigure=" << static_cast<int>(g_configure != nullptr) << ".");
    m_lastError = 0;
    m_lastDetail.clear();
    return true;
}

bool FsrUpscaleBackend::CreateContext(ID3D12Device* device)
{
    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.header.pNext = nullptr;
    backend.device = device;

    // Mandatory since SDK 2.1: without it the runtime has no API version to
    // check against and CreateContext refuses the descriptor.
    ffxCreateContextDescUpscaleVersion version{};
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    version.header.pNext = NextHeader(backend);
    version.version = kApiVersion;

    ffxCreateContextDescUpscale create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    create.header.pNext = NextHeader(version);
    // HIGH_DYNAMIC_RANGE because the present chain's colour texture is FP16
    // linear light and an HDR source's highlights land well above 1.0 in it:
    // PqToLinear divides by SDR white, so a 1000-nit highlight is ~5.0. The
    // vendor's rule is that the flag goes with an extended-range buffer; what
    // it changes is where the history clamping happens (tonemapped space,
    // via an exactly invertible x/(max+1) pair, so SDR-range content is
    // unaffected). Without it the clamping runs on raw values.
    // AUTO_EXPOSURE is NOT set: the exposure is the constant 1.0 texture
    // below, so a bright scene cannot be read as an exposure change.
    // NON_LINEAR_COLORSPACE is NOT set: the input is linear light, and the
    // flag is what a display-encoded input would declare.
    // DEBUG_CHECKING is a bring-up affordance: it makes the runtime report
    // API misuse (wrong frameTimeDelta unit, implausible camera) through
    // fpMessage instead of failing silently.
    // DYNAMIC_RESOLUTION because the window is not the source's size and can
    // change under the context: the render size is the source and the upscale
    // size is the rung, and they are stated per dispatch.
    create.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE |
                   FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION |
                   FFX_UPSCALE_ENABLE_DEBUG_CHECKING;
    create.maxRenderSize = {m_renderW, m_renderH};
    create.maxUpscaleSize = {m_outputW, m_outputH};
    create.fpMessage = &UpscaleMessage;

    const int32_t rc = g_createContext(&m_context, &create.header, nullptr);
    if (rc != kFfxReturnOk || !m_context) {
        m_context = nullptr;
        m_lastError = static_cast<uint32_t>(rc);
        // The code is named, not guessed at: 2 is a descriptor-type mismatch
        // (a caller/DLL disagreement about the ABI), which reads nothing like
        // "this GPU is too old" and used to be reported as exactly that.
        const wchar_t* what = L"unrecognised return code";
        switch (rc) {
        case 1: what = L"unspecified error"; break;
        case 2: what = L"a descriptor type the runtime does not know - the caller and "
                        L"the DLL disagree about the ABI"; break;
        case 3: what = L"the D3D12 runtime or the effect returned an error"; break;
        case 5: what = L"a memory allocation failed"; break;
        case 6: what = L"a descriptor parameter was invalid (size, resource or enum)"; break;
        default: break;
        }
        m_lastDetail = L"ffxCreateContext(Upscale) answered " + Hex(static_cast<uint32_t>(rc)) +
                       L" (" + what + L").";
        return false;
    }

    // Which provider did this context actually get? The signed DLL ships both
    // FSR3 and FSR4 (and FSR4-Int8) providers; FSR3's own query declares the
    // reactive mask optional, FSR4's does not. Without this line the two are
    // indistinguishable from the outside.
    if (g_query) {
        fsr_up::ffxQueryGetProviderVersion provider{};
        provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        provider.header.pNext = nullptr;
        if (g_query(&m_context, &provider.header) == kFfxReturnOk) {
            LOG("FSR 4 upscaler active provider: id=" << provider.versionId
                << " name=" << (provider.versionName ? provider.versionName : "(null)") << ".");
        }
        fsr_up::ffxQueryDescGetVersions versions{};
        versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        versions.header.pNext = nullptr;
        versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        versions.device = device;
        uint64_t count = 0;
        versions.outputCount = &count;
        if (g_query(nullptr, &versions.header) == kFfxReturnOk && count > 0 && count <= 16) {
            std::vector<uint64_t> ids(count);
            std::vector<const char*> names(count);
            versions.versionIds = ids.data();
            versions.versionNames = names.data();
            if (g_query(nullptr, &versions.header) == kFfxReturnOk) {
                for (uint64_t i = 0; i < count; ++i) {
                    fsr_up::ffxOverrideVersion override{};
                    // The QUERY is the root descriptor and the version
                    // override hangs off its pNext - not the other way round.
                    // Chaining it backwards returns FFX_API_RETURN_ERROR_*
                    // for every version and proves nothing about capability.
                    fsr_up::ffxQueryDescUpscaleGetResourceRequirements req{};
                    req.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS;
                    override.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
                    override.versionId = ids[i];
                    override.header.pNext = nullptr;
                    req.header.pNext = &override.header;
                    const int32_t versionQueryRc = g_query(nullptr, &req.header);
                    LOG("FSR 4 upscaler version[" << i << "] id=" << ids[i]
                        << " name=" << (names[i] ? names[i] : "(null)")
                        << " query=" << versionQueryRc << " optional=0x" << std::hex
                        << req.optional_resources << std::dec << ".");
                }
            }
        }
    }

    // Ask, rather than infer from a byte-identical A/B: if the signed runtime
    // does not advertise the reactive-mask input under this context, no amount
    // of mask generation can change the upscaler output.
    if (g_query) {
        ffxQueryDescUpscaleGetResourceRequirements requirements{};
        requirements.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS;
        requirements.header.pNext = nullptr;
        const int32_t queryRc = g_query(&m_context, &requirements.header);
        if (queryRc != kFfxReturnOk) {
            LOG("FSR 4 upscaler: resource-requirements query returned 0x"
                << std::hex << static_cast<uint32_t>(queryRc) << std::dec << ".");
        } else {
            LOG("FSR 4 upscaler resource requirements: required=0x" << std::hex
                << requirements.required_resources << " optional=0x"
                << requirements.optional_resources << std::dec
                << " reactive="
                << ((requirements.optional_resources &
                     FFX_API_QUERY_RESOURCE_INPUT_REACTIVEMASK) != 0u)
                << " transparencyComposition="
                << ((requirements.optional_resources &
                     FFX_API_QUERY_RESOURCE_INPUT_TRANSPARENCYCOMPOSITION) != 0u)
                << ".");
        }
    }

    // Bring-up overrides. They are off unless the A/B script sets them, so the
    // shipped path keeps the vendor defaults. fReactivenessScale is the
    // documented knob for "does a reactive mask have any traction"; lowering
    // accumulationAddedPerFrame is the documented way to make near-1 reactive
    // pixels avoid history. Both are deliberately exposed as raw floats here
    // so a forced test can be made unambiguous.
    float value = 0.0f;
    if (ReadFloatEnv(L"DLSS5_FSR4_FVELOCITY", 0.0f, 1.0f, &value))
        ConfigureUpscaleConstant(&m_context, FFX_API_CONFIGURE_UPSCALE_KEY_FVELOCITYFACTOR,
                                 value, "fVelocityFactor");
    if (ReadFloatEnv(L"DLSS5_FSR4_REACTIVENESS_SCALE", 0.0f, 100.0f, &value))
        ConfigureUpscaleConstant(&m_context, FFX_API_CONFIGURE_UPSCALE_KEY_FREACTIVENESSSCALE,
                                 value, "fReactivenessScale");
    if (ReadFloatEnv(L"DLSS5_FSR4_FSHADINGCHANGE_SCALE", 0.0f, 100.0f, &value))
        ConfigureUpscaleConstant(&m_context, FFX_API_CONFIGURE_UPSCALE_KEY_FSHADINGCHANGESCALE,
                                 value, "fShadingChangeScale");
    if (ReadFloatEnv(L"DLSS5_FSR4_ACCUMULATION_ADDED", 0.0f, 1.0f, &value))
        ConfigureUpscaleConstant(&m_context,
                                 FFX_API_CONFIGURE_UPSCALE_KEY_FACCUMULATIONADDEDPERFRAME,
                                 value, "fAccumulationAddedPerFrame");
    if (ReadFloatEnv(L"DLSS5_FSR4_MIN_DISOCCLUSION_ACCUMULATION", -1.0f, 1.0f, &value))
        ConfigureUpscaleConstant(&m_context,
                                 FFX_API_CONFIGURE_UPSCALE_KEY_FMINDISOCCLUSIONACCUMULATION,
                                 value, "fMinDisocclusionAccumulation");
    return true;
}

bool FsrUpscaleBackend::CreateGuides(ID3D12Device* device)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    const D3D12_RESOURCE_DESC depthDesc =
        TextureDesc(m_renderW, m_renderH, DXGI_FORMAT_R32_FLOAT);
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &depthDesc,
                                               D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(m_depth.GetAddressOf()))))
        return false;
    const D3D12_RESOURCE_DESC motionDesc =
        TextureDesc(m_renderW, m_renderH, DXGI_FORMAT_R16G16_FLOAT);
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &motionDesc,
                                               D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(m_motion.GetAddressOf()))))
        return false;
    const D3D12_RESOURCE_DESC exposureDesc = TextureDesc(1, 1, DXGI_FORMAT_R32_FLOAT);
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &exposureDesc,
                                               D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(m_exposure.GetAddressOf()))))
        return false;

    D3D12_DESCRIPTOR_HEAP_DESC rtvHeap{};
    rtvHeap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvHeap.NumDescriptors = 3;
    if (FAILED(device->CreateDescriptorHeap(&rtvHeap,
                                            IID_PPV_ARGS(m_guideRtvHeap.GetAddressOf()))))
        return false;
    const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE base = m_guideRtvHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(m_depth.Get(), nullptr, base);
    D3D12_CPU_DESCRIPTOR_HANDLE second = base;
    second.ptr += increment;
    device->CreateRenderTargetView(m_motion.Get(), nullptr, second);
    D3D12_CPU_DESCRIPTOR_HANDLE third = base;
    third.ptr += 2ull * increment;
    device->CreateRenderTargetView(m_exposure.Get(), nullptr, third);

    // A list of this backend's own: the renderer has no command list at the
    // point the rung is built, and these three textures are written once.
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(allocator.GetAddressOf()))))
        return false;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                         nullptr, IID_PPV_ARGS(list.GetAddressOf()))))
        return false;
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.GetAddressOf()))))
        return false;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))))
        return false;

    // Measurement arm: with DLSS5_FSR4_GUIDES=0 the renderer hands no guide and
    // this backend's own field is what FSR reprojects against. Clearing it to
    // the corpus's exact translation gives the "perfect motion" control that
    // the 8x8 estimator cannot: that field is binary (0 or 1 px) on a 0.5 px
    // pan, right in the mean and wrong on every block. Unset, this stays the
    // shipped zero-motion identity reprojection.
    float constantX = 0.0f, constantY = 0.0f;
    wchar_t motionValue[64]{};
    if (GetEnvironmentVariableW(L"DLSS5_FSR4_CONSTANT_MOTION", motionValue, 64) != 0) {
        if (wchar_t* comma = wcschr(motionValue, L',')) {
            *comma = L'\0';
            constantX = static_cast<float>(_wtof(motionValue));
            constantY = static_cast<float>(_wtof(comma + 1));
        }
    }
    ID3D12Resource* resources[3] = {m_depth.Get(), m_motion.Get(), m_exposure.Get()};
    const float clears[3][4] = {{1.0f, 1.0f, 1.0f, 1.0f},    // flat far depth
                               {constantX, constantY, 0.0f, 0.0f},
                               {1.0f, 1.0f, 1.0f, 1.0f}};    // unit exposure
    for (int index = 0; index < 3; ++index) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resources[index];
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        list->ResourceBarrier(1, &barrier);
        D3D12_CPU_DESCRIPTOR_HANDLE target = base;
        target.ptr += static_cast<UINT64>(index) * increment;
        list->ClearRenderTargetView(target, clears[index], 0, nullptr);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        // The state every dispatch declares these in.
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        list->ResourceBarrier(1, &barrier);
    }
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    if (FAILED(queue->Signal(fence.Get(), 1))) return false;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) return false;
    if (FAILED(fence->SetEventOnCompletion(1, event))) {
        CloseHandle(event);
        return false;
    }
    WaitForSingleObject(event, 2000);
    CloseHandle(event);
    return true;
}

bool FsrUpscaleBackend::Initialize(ID3D12Device* device, uint32_t renderW, uint32_t renderH,
                                   uint32_t outputW, uint32_t outputH, DXGI_FORMAT colorFormat,
                                   DXGI_FORMAT outputFormat)
{
    m_renderW = renderW;
    m_renderH = renderH;
    m_outputW = outputW;
    m_outputH = outputH;
    m_colorFormat = colorFormat;
    m_outputFormat = outputFormat;
    m_lastDetail.clear();
    m_lastError = 0;

    if (!device || renderW == 0 || renderH == 0 || outputW < renderW || outputH < renderH) {
        m_lastError = 0x80070057;   // ERROR_INVALID_PARAMETER
        m_lastDetail = L"FSR upscaling needs a device and an output rung at least "
                       L"as large as the source.";
        return false;
    }
    // Guides first: they are written with a clear and a queue of this backend's
    // own, so nothing has to reach into the renderer's frame to make them.
    if (!CreateGuides(device)) {
        m_lastError = 0x8007000E;   // ERROR_OUTOFMEMORY
        m_lastDetail = L"FSR upscaling could not allocate its depth/motion/exposure "
                       L"textures.";
        Shutdown();
        return false;
    }
    if (!LoadRuntime()) return false;
    if (!CreateContext(device)) {
        Shutdown();
        return false;
    }
    return true;
}

bool FsrUpscaleBackend::Dispatch(ID3D12GraphicsCommandList* cmd, ID3D12Resource* color,
                                 ID3D12Resource* output, bool reset, float frameTimeMs,
                                 ID3D12Resource* depthGuide, ID3D12Resource* motionGuide,
                                 ID3D12Resource* reactiveGuide)
{
    if (!m_context || !g_dispatch || m_failed) return false;

    ffxDispatchDescUpscale dispatch{};
    dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dispatch.header.pNext = nullptr;
    dispatch.commandList = cmd;
    dispatch.color = fsr_fg::GetResourceDX12(color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    // The playback guides when the caller ran them this frame, the constants
    // otherwise. Both arrive in a state FSR reads as-is: the constants sit in
    // NON_PIXEL_SHADER_RESOURCE after their one clear, and the guide pass
    // leaves the renderer's pair in GuideReadState / DepthGuideReadState, whose
    // NON_PIXEL bit is what makes them compute-readable - the same contract
    // NGX consumes the depth resource under, so no barrier is inserted here.
    // The guide motion is backward (current -> previous) in render-size
    // pixels, which is what motionVectorScale of 1,1 below spells out.
    dispatch.depth = fsr_fg::GetResourceDX12(depthGuide ? depthGuide : m_depth.Get(),
                                             FFX_API_RESOURCE_STATE_COMPUTE_READ,
                                             FFX_API_RESOURCE_USAGE_DEPTHTARGET);
    dispatch.motionVectors =
        fsr_fg::GetResourceDX12(motionGuide ? motionGuide : m_motion.Get(),
                                FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dispatch.exposure = fsr_fg::GetResourceDX12(m_exposure.Get(),
                                                FFX_API_RESOURCE_STATE_COMPUTE_READ);
    // Optional. The shipped arm leaves it absent; the A/B arm hands over the
    // renderer's R8 reprojection-SAD field in the same compute-readable
    // state as the depth and motion guides.
    dispatch.reactive = reactiveGuide
        ? fsr_fg::GetResourceDX12(reactiveGuide, FFX_API_RESOURCE_STATE_COMPUTE_READ)
        : fsr_fg::FfxApiResource{};
    if (reactiveGuide && g_loggedReactiveResource.fetch_add(1u) == 0u) {
        const auto& d = dispatch.reactive.description;
        LOG("FSR 4 dispatch reactive resource: resource="
            << dispatch.reactive.resource << " state=0x" << std::hex
            << dispatch.reactive.state << std::dec << " type=" << d.type
            << " format=" << d.format << " size=" << d.width << "x" << d.height
            << " mips=" << d.mipCount << " flags=0x" << std::hex << d.flags
            << " usage=0x" << d.usage << std::dec << ".");
    }
    dispatch.transparencyAndComposition = fsr_fg::FfxApiResource{};
    dispatch.output = fsr_fg::GetResourceDX12(output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS,
                                              FFX_API_RESOURCE_USAGE_UAV);
    // Zero jitter, reported as zero: the source is one fixed sample grid, and
    // shifting it per frame would be a wobble the (identity) reprojection
    // cannot undo. See the header.
    dispatch.jitterOffset = {0.0f, 0.0f};
    dispatch.motionVectorScale = {1.0f, 1.0f};
    dispatch.renderSize = {m_renderW, m_renderH};
    dispatch.upscaleSize = {m_outputW, m_outputH};
    // The present chain's own CAS runs after this and owns sharpening.
    dispatch.enableSharpening = false;
    dispatch.sharpness = 0.0f;
    dispatch.frameTimeDelta = frameTimeMs > 0.0f ? frameTimeMs : 16.6667f;
    dispatch.preExposure = 1.0f;
    // Measurement-only arm: resetting the history on every dispatch scores FSR
    // as a single-frame upscaler, which is the number the stacking ceiling has
    // to be compared against. Read once, and only when the A/B script asks, so
    // the shipped path keeps its history and every cached render keeps its key.
    // The five ffxConfigure constants cannot stand in for this: FSR asks for no
    // reactive resource here (the log line reads reactive=0), and the
    // accumulation keys hang off that path, so forcing them changes nothing.
    static const bool resetEveryFrame = [] {
        wchar_t value[8]{};
        return GetEnvironmentVariableW(L"DLSS5_FSR4_RESET_EVERY_FRAME", value, 8) != 0 &&
               value[0] != L'\0' && value[0] != L'0';
    }();
    dispatch.reset = reset || resetEveryFrame;
    // A plausible camera for a depth buffer that is flat: nothing is derived
    // from it here, but the runtime's debug checking rejects an implausible one.
    dispatch.cameraNear = 0.1f;
    dispatch.cameraFar = 1000.0f;
    dispatch.cameraFovAngleVertical = 1.04719755f;   // 60 degrees
    dispatch.viewSpaceToMetersFactor = 1.0f;
    dispatch.flags = 0;

    const int32_t rc = g_dispatch(&m_context, &dispatch.header);
    if (rc != kFfxReturnOk) {
        m_lastError = static_cast<uint32_t>(rc);
        m_lastDetail = L"ffxDispatch(Upscale) answered " + Hex(static_cast<uint32_t>(rc)) + L".";
        // A failed dispatch is a machine-level answer, not a transient one: the
        // caller drops this backend and keeps the filter it replaced.
        m_failed = true;
        return false;
    }
    ++m_dispatches;
    return true;
}

void FsrUpscaleBackend::Shutdown()
{
    if (m_context && g_destroyContext) {
        g_destroyContext(&m_context, nullptr);
        m_context = nullptr;
    }
    m_depth.Reset();
    m_motion.Reset();
    m_exposure.Reset();
    m_guideRtvHeap.Reset();
    if (m_module) {
        FreeLibrary(m_module);
        m_module = nullptr;
    }
    // These point into the module that was just unloaded; leaving them behind
    // would make a later Initialize call jump into unmapped memory.
    g_createContext = nullptr;
    g_destroyContext = nullptr;
    g_dispatch = nullptr;
    g_configure = nullptr;
    g_query = nullptr;
}
