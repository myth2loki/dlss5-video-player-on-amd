#pragma once
#include <windows.h>
#include <wrl/client.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "D3D12FenceWait.h"
#include "DLSSBackend.h"
#include "FrameGenBackend.h"
#include "FsrFrameGenBackend.h"
#include "FsrUpscaleBackend.h"
#include "PlaybackFrameGenPolicy.h"
#include "PixelLayout.h"
#include "MediaSource.h"
#include "FrameIdentity.h"
#include "NgxSession.h"
#include "OpticalFlowNvof.h"
#include "OpticalFlowFfx.h"
#include "PresentScalePolicy.h"
#include "TemporalStabilityPolicy.h"
#include "UpscalingPolicy.h"
#include "ExposurePolicy.h"
#include "VsrEngine.h"
#include "VsrPolicy.h"

#include "SubtitlePolicy.h"

#include <functional>

struct D3D12RendererTestAccess;

namespace d3d12_renderer_detail {

// Swapchain creation flags. A function so the one rule that matters can be
// asserted without a device: DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
// must never appear here.
//
// It is an attractive flag - it is what makes SetMaximumFrameLatency work, and
// it yields an object a message loop can block on instead of spinning. Setting
// it also stops neural rendering dead: the RenoDX add-on hooks this swapchain,
// and with the flag set its inline NR path allocates a fresh workset per
// evaluation, exhausts its pool within three frames, and logs "NR workset pool
// exhausted; preserving game output for this evaluation" while every later
// frame passes through untouched. The helper reports frames=0/0 and the player
// refuses the render with "A frame was not produced by feature 18".
//
// Found by bisect after the whole test suite stayed green through it. The
// player has no need of the flag: its message loop waits on a
// high-resolution timer (PrecisionSleeper), which measured lower CPU than the
// swapchain object did anyway.
inline constexpr UINT SwapchainFlags(bool allowTearing)
{
    return allowTearing ? UINT(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0u;
}

// The NV12 source conversion's numbers moved to MediaSource.h, beside the
// enumeration that names them: the AMD backend compiles the same algebra from
// the same table, and one table is what keeps the two decoding identically.
} // namespace d3d12_renderer_detail

// A resource whose destruction a test wants to observe, handed to the renderer
// so the renderer's own teardown order releases it.
struct D3D12RendererTestOwnedResource {
    virtual ~D3D12RendererTestOwnedResource()=default;
};

// Substitutes for the GPU operations a test cannot perform: the fence wait and
// signal, the device-removed reason, the capture readback and the process exit a
// second retained renderer ends in - plus the one request a test makes of the real
// device, Device Removed Extended Data. A renderer holds one of these only when
// something installed it, and no production renderer does, so each site below
// falls through to the real call. They are grouped behind one pointer rather than
// living as six members so that the class is the same size in every translation
// unit - the five-member form made sizeof(D3D12Renderer) depend on a macro - and
// so the whole test surface is visible in one place.
struct D3D12RendererTestHooks {
    std::function<d3d12_renderer_detail::FenceWaitResult()> waitGPU;
    std::function<HRESULT(uint64_t)> frameSignal;
    std::function<HRESULT()> deviceRemovedReason;
    std::function<bool(std::vector<uint8_t>&)> cacheCapture;
    std::function<void()> exitProcess;
    std::unique_ptr<D3D12RendererTestOwnedResource> ownedResource;
    // Turn on DRED auto-breadcrumbs and page-fault reporting before the device is
    // created, so a removal is logged with what the GPU was doing: per-list breadcrumbs
    // after a fault, and after an explicit RemoveDevice the fact that DRED was on and
    // nothing was outstanding. Process-wide once set; costs the driver a breadcrumb
    // write per command list op.
    bool dred=false;
};

class D3D12Renderer;
class NvencSurfacePool;
// Drains the queue within the teardown budget before deleting. A renderer whose
// drain did not complete - and whose device is not gone - may still have command
// lists executing, and deleting it would release their resources and the NGX
// feature underneath them, which the DLSS guide S5.5 forbids. It is kept alive
// instead, with everything it holds. A process is allowed one: a second means the
// GPU stopped answering twice in this process, so every renderer built after it
// would queue behind the same silence, and the deleter ends the process with
// RetainedRendererExitCode. The helper's parent reads a non-zero exit as a crash
// and answers with its bounded relaunch, the same path a removed device takes.
struct D3D12RendererDeleter {
    void operator()(D3D12Renderer* renderer) const noexcept;
};
inline constexpr UINT RetainedRendererExitCode = ERROR_FATAL_APP_EXIT;
using D3D12RendererOwner=std::unique_ptr<D3D12Renderer,D3D12RendererDeleter>;
D3D12RendererOwner MakeD3D12Renderer();
struct GuideFrame;

// What the capture path reads back, and therefore what the encoder is fed.
//
//  * Bgra - the cache render target as it stands. ffmpeg converts every frame to
//    yuv420p on the CPU, which measured as the export's slowest stage.
//  * Nv12 - the same picture converted on the GPU: a full-resolution Y plane followed
//    by an interleaved half-resolution UV plane, BT.709 limited range. NVENC takes it
//    unchanged, and it is 1.5 bytes per pixel instead of 4 across PCIe and the pipe.
//    Requires even output dimensions.
//  * P010 - the NV12 layout at 10 bits, the code in the top ten bits of each 16-bit
//    sample, converted from the FP16 output by the same BT.709 limited-range algebra.
//    The 10-bit rungs of the quality ladder (EncoderQuality) capture this, since an
//    8-bit capture would already have thrown away what they exist to keep. Three
//    bytes per pixel; requires even output dimensions.
enum class CaptureFormat { Bgra, Nv12, P010 };

// Which rung the asynchronous capture ring reads. NeuralOutput is the default and
// keeps the evaluation/export semantics byte for byte: it captures descriptor 1
// (the NGX DLSS output) and only when the last frame actually used DLSS.
// PresentOutput is for DLNA cast: on AMD the present samples the upscale rung,
// so it captures UpscaleSRV (m_upscaleSharp, output size) instead. On a machine
// where DLSS is really serving it falls back to descriptor 1, which is then the
// frame the viewer sees. Both sources are FP16 at the output size and go through
// the same present shader into the BGRA8 cache target; no present state is changed.
enum class CaptureSource { NeuralOutput, PresentOutput };

namespace d3d12_renderer_detail {
// Tightly packed bytes of one captured frame in `format`, which is what the capture
// hands the encoder and what the encoder checks each frame against.
constexpr uint64_t CaptureFrameBytes(CaptureFormat format, uint32_t width, uint32_t height)
{
    const uint64_t pixels = uint64_t{width} * height;
    switch (format) {
    case CaptureFormat::Nv12: return pixels + pixels / 2u;
    case CaptureFormat::P010: return (pixels + pixels / 2u) * 2u;
    case CaptureFormat::Bgra: break;
    }
    return pixels * 4u;
}
// Two planes, luma then interleaved half-size chroma, for NV12 and P010 alike.
constexpr bool CaptureFormatIsPlanar(CaptureFormat format)
{
    return format == CaptureFormat::Nv12 || format == CaptureFormat::P010;
}
} // namespace d3d12_renderer_detail

struct CapturedVideoFrame {
    // Tightly packed pixels in the renderer's active CaptureFormat, which the encoder
    // is started to match: 8-bit BGRA straight from the B8G8R8A8_UNORM cache render
    // target, or the NV12 Y plane followed by its interleaved UV plane. Neither costs a
    // CPU channel swizzle. Named for the payload, not a channel order, because the test
    // hook may supply any layout.
    std::vector<uint8_t> pixels;
    uint32_t width{};
    uint32_t height{};
    FrameIdentity id;
};

// Which member of an original/neural pair the presentation shader shows. The values
// are persisted ([Comparison] Mode) and are the shader's mode numbers, so new ones
// only ever go on the end. Vsr is not a member of the pair: it is RTX Video Super
// Resolution of the original, made live by the renderer (VsrPolicy.h).
enum class ComparisonMode { Neural, Original, Blend, SplitVertical, Wipe, Difference, SideBySide, Quad, Vsr };

struct ComparisonSettings {
    ComparisonMode mode = ComparisonMode::Neural;
    float amount = 0.5f;       // Blend: lerp(original, neural, amount)
    float splitX = 0.5f;       // SplitVertical/Wipe divider, in image UV [0,1]
    // Presentation-only neural strength dial: the composite of the neural frame against
    // the original, which costs a present instead of a re-render. The player calls it
    // the Mix and it is the one control for it: Blend at `amount` and a strength of
    // `amount` were the same lerp(original, neural, x) in the shader.
    float strength = 1.0f;     // 0..2, 1 shows the neural frame untouched
    float ratioGuard = 2.0f;   // >= 1: two-sided bound on the luminance ratio above 1
    float zoomScale = 1.0f;    // >= 1 magnifies around the zoom center
    float zoomCenterX = 0.5f;
    float zoomCenterY = 0.5f;
    // The original on the right of the split and wipe instead of the left.
    bool swap = false;
    // "Original" / "DLSS 5" tags drawn on the picture wherever both members share it.
    // Drawn from the atlas SetLabelAtlas uploads; without one nothing is drawn.
    bool labels = true;
    // How far the tags have faded in, 0..1: a mode change brings them in
    // rather than printing them at once. Presentation only, like the tags.
    float labelFade = 1.0f;
    // The synced loupe: two circles, the original and DLSS 5 at the same image point,
    // point-sampled so the texels show. Centres and radius in backbuffer pixels, the
    // point in image UV, magnification in screen pixels per output texel.
    bool loupe = false;
    float loupeU = 0.5f, loupeV = 0.5f;
    float loupeLeftX = 0.0f, loupeLeftY = 0.0f, loupeRightX = 0.0f, loupeRightY = 0.0f;
    float loupeRadius = 0.0f;
    float loupeMagnification = 4.0f;
    // Difference: |DLSS 5 at the Mix - original| in linear light, times the gain, as
    // grey luma or per channel. Drawn without the image adjustments, which would
    // move a difference that is not in the render.
    float differenceGain = 4.0f;
    bool differenceLuma = true;
    // The spatial mask on the Mix (SetMask): white shows DLSS 5 at the Mix, black the
    // original, in every view of the neural member. Drawn only once a mask is uploaded.
    bool mask = false;
    bool maskInvert = false;
    // The part of the backbuffer the window shows, in its pixels (compare_view::
    // VisibleRect): the tags sit in its corners, so Fill and a cropped 1:1 view keep them
    // on screen. Empty means all of it. Presentation only, like the tags.
    RECT visible{};
    // Quad's fourth pane: DLSS 5 at a second Mix, beside the first. Where RTX VSR can
    // run, the pane is RTX VSR instead.
    float secondMix = 0.5f;
    // What Split, Wipe, Difference, Side by side and the loupe compare the original
    // against: DLSS 5, or RTX VSR of the original. The Mix and the mask are DLSS 5's
    // and do not apply to RTX VSR.
    bool againstVsr = false;
    // The RTX VSR ladder (VsrPolicy.h). Presentation only, like everything here.
    vsr_policy::Quality vsrQuality = vsr_policy::kDefaultQuality;
    // RTX VSR as the playback upscaler (VsrPolicy.h PlaybackUpscales): where the
    // window shows the one plain picture larger than the video, VSR makes it from the
    // decoded frame at vsrQuality, at the size it is shown at, in place of the
    // compositor's scale. Here rather than a setter of its own because every path
    // that builds or refreshes a renderer already pushes these settings, and a
    // capture, which passes none, can never pick it up.
    bool playbackVsr = false;
    // The quality playback VSR runs at: the comparison ladder's, unless the keep-up
    // guard lowered it for this video (VsrPolicy.h KeepUpGuard).
    vsr_policy::Quality playbackVsrQuality = vsr_policy::kDefaultQuality;
};

// Whether the present shows RTX VSR anywhere: its own view, the 2x2 (whose fourth
// pane it takes where it can run), or as the member the original is compared with.
// Only then does the renderer run the feature. The Mix, the mask and the second Mix
// never ask for it.
inline bool ComparisonComparesAgainstVsr(const ComparisonSettings& comparison)
{
    return comparison.againstVsr &&
           (comparison.mode == ComparisonMode::SplitVertical || comparison.mode == ComparisonMode::Wipe ||
            comparison.mode == ComparisonMode::Difference || comparison.mode == ComparisonMode::SideBySide);
}
inline bool ComparisonReadsVsr(const ComparisonSettings& comparison)
{
    return comparison.mode == ComparisonMode::Vsr || comparison.mode == ComparisonMode::Quad ||
           ComparisonComparesAgainstVsr(comparison);
}

// Whether a comparison needs the window compositor (PSPresentScaled) even when the
// window is exactly the output's size, where the present would otherwise be PSPresent
// at 1:1. PSPresent is the cache capture's program and is never changed, so anything
// it cannot draw - the labels, the swap - lives in the compositor alone.
// Whether the present reads the original at all. The pure neural view at a Mix of 100%
// does not, and the player then skips uploading one (a source-size copy per frame).
inline bool ComparisonReadsReference(const ComparisonSettings& comparison)
{
    return comparison.mode != ComparisonMode::Neural || comparison.strength != 1.0f || comparison.loupe ||
           comparison.mask;
}

// Whether the present computes with the original's pixel values rather than only
// placing it beside or instead of the neural frame: the Mix off 100%, the mask,
// Difference, and 2x2 (whose panes include both). Those need the original as the
// model saw it - tone mapped, for an HDR source - so an HDR display compares them
// at SDR (HdrPolicy.h) instead of mixing PQ light with SDR light. RTX VSR takes 8-bit
// SDR input only (RTX Video SDK Programming Guide 1.1.0, 3.3.5), so a view that runs
// it takes the original as the model saw it too.
inline bool ComparisonCombinesPixels(const ComparisonSettings& comparison)
{
    return comparison.strength != 1.0f || comparison.mask || comparison.mode == ComparisonMode::Blend ||
           comparison.mode == ComparisonMode::Difference || comparison.mode == ComparisonMode::Quad ||
           ComparisonReadsVsr(comparison);
}

inline bool ComparisonNeedsCompositor(const ComparisonSettings& comparison)
{
    return (comparison.mode != ComparisonMode::Neural && comparison.mode != ComparisonMode::Blend) ||
           comparison.loupe || comparison.mask;
}

class D3D12Renderer {
public:
    D3D12Renderer()=default;
    enum class DebugView { Final, Input, MotionVectors, Depth, FrameGenerated };
    // Which upscaler serves the picture - ONE setting for the whole chain, the
    // source frames and the generated half of the playback cadence alike. At
    // every moment the two halves of a doubled cadence run the same engine:
    // there is no separate tier for frame generation, so the halves cannot
    // drift apart by accident. Three genuinely different filters, not three
    // names for one thing:
    //   Fsr4  - the FidelityFX upscaler runtime's context (tier 1: the ML,
    //           temporal upscaler). Status pill: FSR4.
    //   Fsr1  - FSR 1's EASU pass, its upscaling half; the sharpen after it is
    //           CAS, exactly as the chain has always paired them (tier 2).
    //           Status pill: FSR1.
    //   Cas   - the Catmull-Rom stretch-and-sharpen, the floor of every chain
    //           (tier 3). Status pill: CAS.
    //   Auto  - the cascade: Fsr4 where it can start, else Fsr1, else Cas.
    // A forced engine is the cascade's ENTRY POINT, not a dead end: an engine
    // that fails hands the frame - and, because the two halves share one set,
    // the session - to the next tier down, logged as it always was.
    // Known property of the Fsr4 tier on the generated half: the SECOND Fsr4
    // context measured every generated frame darker than the source frame
    // (0.686 resetting per dispatch, 0.663 accumulating, both against the
    // fallback path's 1.0, 2026-10-17) - a brightness strobe at the cadence
    // rate. It is kept because uniformity is the rule; Fsr1 and Cas are the
    // measured-matched choices, and the cause inside the runtime is still open.
    enum class UpscaleEngineMode { Auto = 0, Fsr4 = 1, Fsr1 = 2, Cas = 3 };
    // The mode's name for logs and the status line: the words the menu uses.
    static const char* UpscaleEngineModeName(UpscaleEngineMode mode)
    {
        switch (mode) {
        case UpscaleEngineMode::Fsr4: return "FSR 4";
        case UpscaleEngineMode::Fsr1: return "FSR1";
        case UpscaleEngineMode::Cas:  return "CAS";
        default:                       return "Auto";
        }
    }

    struct ColorSettings {
        float brightness = 0.0f;   // exposure-like brightness, in stops (-2..+2)
        float contrast = 1.0f;     // 0..3
        float saturation = 1.0f;   // 0..3
        float gamma = 1.0f;        // 0.25..3
        float temperature = 0.0f;  // -1..+1 (cool..warm)
        float tint = 0.0f;         // -1..+1 (green..magenta)
    };

    // `captureOutput` reserves the readback ring the export path drains. The
    // player never captures - only OfflineNeuralRenderer does - and the ring
    // is four full output frames of host-visible committed memory: 59 MB at
    // 1440p, 133 MB at 4K, allocated and never touched. Off by default, so a
    // caller that wants it has to say so.
    bool Initialize(HWND hwnd, uint32_t sourceW, uint32_t sourceH,
                    uint32_t outputW, uint32_t outputH,
                    uint32_t gridW, uint32_t gridH,
                    NVSDK_NGX_PerfQuality_Value quality, bool preserveSource = false,
                    bool captureOutput = false);
    bool RenderFrame(const uint8_t* bgra, size_t bytes,
                     const float* guideGridRGBA32F, size_t guideBytes,
                     uint32_t gridW, uint32_t gridH,
                     bool temporalReset, bool motionGuides, float frameTimeMs);
    // Diagnostic only: stamp the source-frame identity of the frame about to be
    // rendered so the output-frame dump can name the decoded frame it came from.
    // The live playback path uses the legacy RenderFrame overload, which has no
    // FrameIdentity parameter; without this the A/B has to guess an integer frame
    // offset from image MSE (see docs/MOTION-GUIDE-AB-zh.md). Consumed once by
    // the next RenderFrame, so a frame that forgets to set it writes zeros rather
    // than silently reusing the previous frame's identity.
    void SetNextFrameDumpIdentity(const FrameIdentity& id) { m_nextDumpId = id; }
    // Identity-checked entry points: the guide must have been generated for
    // exactly `frame` (same source sample, same job); otherwise the frame is
    // rejected and logged. The temporal reset comes from guide.id.reset or a
    // feature (re)creation performed during this frame.
    bool RenderFrame(const uint8_t* bgra, size_t bytes, const FrameIdentity& frame,
                     const GuideFrame& guide, float frameTimeMs);
    bool RenderFrameForCache(const uint8_t* bgra, size_t bytes, const FrameIdentity& frame,
                             const GuideFrame& guide, float frameTimeMs,
                             CapturedVideoFrame& capture);

    // Number of readback slots, and therefore the number of captures that may be in
    // flight before ResolveOldestCapture must be called. One of them is normally spoken
    // for by a copy still running on another thread (see BeginResolveOldestCapture), so
    // the count is one above the GPU pipeline depth it supports.
    static constexpr uint32_t CaptureSlots = 4;

    // Where an enqueued capture's bytes are sitting, handed out so the copy out of them
    // can run somewhere other than the render loop. Valid only between the
    // BeginResolveOldestCapture that produced it and the matching End.
    struct CaptureReadbackView {
        const uint8_t* base = nullptr;   // first byte of row 0, footprint offset applied
        size_t rowPitch = 0;             // may exceed the tight row; rows are padded
        size_t bytes = 0;                // tightly packed size the copy produces
        uint32_t width = 0, height = 0;
        CaptureFormat format = CaptureFormat::Bgra;
        // NV12 and P010: the interleaved UV plane, half resolution in both axes, sitting
        // in the same readback buffer at its own aligned offset.
        const uint8_t* chromaBase = nullptr;
        size_t chromaRowPitch = 0;
        // The frame this slot's capture was recorded for, stamped when the copy was
        // queued. It is the only thing that says which frame the bytes are: the job
        // compares it with the frame it queued in that position.
        FrameIdentity id{};
        // What the copy waits on before it may read `base`. A view from
        // BeginResolveOldestCapture has already been waited for; one from
        // ReserveOldestCapture is waited for by WaitAndCopyCaptureView, on whatever
        // thread runs the copy, which records the outcome in the last two fields for
        // CompleteReservedCapture to account for on the renderer's thread.
        ID3D12Fence* fence = nullptr;
        uint64_t fenceValue = 0;
        d3d12_renderer_detail::FenceWaitResult waitResult = d3d12_renderer_detail::FenceWaitResult::Completed;
        uint64_t waitNanos = 0;
        // A direct-encode capture (SetDirectEncodeSurfaces): the surface the planes
        // were copied into. The copy then produces an NvencDirectToken naming it and
        // `fenceValue`, which NVENC waits on itself, so nothing waits on the CPU.
        static constexpr uint32_t kNoDirectSurface = UINT32_MAX;
        uint32_t directSurface = kNoDirectSurface;
        // The rows of the capture a direct-encode frame still reads back for the
        // render report (SetDirectEncodeSurfaces), or null. With them the view keeps
        // its fence and planes, and the copy appends those rows after the token.
        const std::vector<uint32_t>* metricLumaRows = nullptr;
        const std::vector<uint32_t>* metricChromaRows = nullptr;
    };

    // Asynchronous capture. EnqueueEvaluatedFrameCapture records the cache draw and the
    // readback copy for the frame just rendered and signals a per-slot fence WITHOUT
    // draining the GPU. ResolveOldestCapture then waits on the oldest slot only. This
    // lets the CPU-side copy and the encoder overlap with GPU work on the next frame,
    // where the old synchronous path left the GPU idle for the whole CPU stage.
    bool EnqueueEvaluatedFrameCapture(CaptureSource source = CaptureSource::NeuralOutput);
    uint32_t PendingCaptureCount() const { return m_capturePending; }
    // The frameNumber of the most recently evaluated frame. The DLNA cast
    // session records this at Start as the drain base: the first captured frame
    // it feeds must have a frameNumber >= this, or it is stale backlog.
    uint64_t LastRenderedFrameNumber() const { return m_lastRenderedId.frameNumber; }
    // On success every byte of capture.pixels is overwritten, and the buffer is only
    // resized when it does not already hold exactly one frame. Hand back the same
    // CapturedVideoFrame each time and the per-frame allocation and its full-frame
    // zero-fill both disappear. On failure the capture is cleared.
    bool ResolveOldestCapture(CapturedVideoFrame& capture);

    // ResolveOldestCapture split in two, so the copy does not have to run on the thread
    // that owns the renderer. Begin waits on the oldest slot's fence and describes its
    // memory; the slot stays reserved, and PendingCaptureCount keeps counting it, until
    // End retires it. Nothing may enqueue over a slot whose copy is still running, and
    // holding one is exactly what the extra CaptureSlots entry pays for. Begin retires
    // the slot itself when it fails, so a failure cannot wedge the ring; the caller must
    // then not call End. Only CopyCaptureView is safe to run off the renderer's thread.
    bool BeginResolveOldestCapture(CaptureReadbackView& view);
    void EndResolveOldestCapture();
    // BeginResolveOldestCapture without the fence wait, so the wait can leave the
    // renderer's thread along with the copy. The slot is reserved exactly as Begin
    // reserves it, and retired by Reserve itself when it fails. WaitAndCopyCaptureView
    // then waits and copies on any thread, touching no renderer state, and
    // CompleteReservedCapture - called on the renderer's thread for every successful
    // reservation, whatever the wait did - accounts for the wait, latches a device the
    // wait found lost, and retires the slot.
    bool ReserveOldestCapture(CaptureReadbackView& view);
    static bool WaitAndCopyCaptureView(CaptureReadbackView& view, std::vector<uint8_t>& pixels);
    bool CompleteReservedCapture(const CaptureReadbackView& view);
    // Unpacks a view into tightly packed BGRA. Touches no renderer state, so it may run
    // on any thread while the renderer keeps working, and it fans out on its own worker
    // pool rather than the default one for that reason.
    static void CopyCaptureView(const CaptureReadbackView& view, std::vector<uint8_t>& pixels);

    // Direct NVENC encoding (NvencDirect.h). With a pool set, a planar capture copies
    // its two planes into one of the pool's NV12/P010 surfaces instead of the readback
    // ring, and resolving it yields an NvencDirectToken in place of pixels, which the
    // encoder hands to NVENC with the capture fence to wait on. Null goes back to the
    // readback ring, which stays allocated so a render can fall back to the ffmpeg
    // child without a new device. Only with no capture pending; false when one is,
    // or when the capture is not planar.
    //
    // `metricLumaRows` and `metricChromaRows` are the rows of the two planes the
    // render report samples (temporal_metrics::SampledRows): each direct capture
    // also copies just those rows into its readback slot - a few hundred KB where
    // the frame is 3-25 MB - and the token comes back followed by them, so the
    // report is computed from the same samples the readback path would read.
    // Empty skips them, and nothing is read back at all.
    bool SetDirectEncodeSurfaces(NvencSurfacePool* pool, std::vector<uint32_t> metricLumaRows = {},
                                 std::vector<uint32_t> metricChromaRows = {});
    bool DirectEncodeActive() const { return m_directSurfaces != nullptr; }
    // What a direct-encode pool is created on and waits for.
    ID3D12Device* Device() const { return m_device.Get(); }
    ID3D12Fence* CaptureFence() const { return m_fence.Get(); }

    // Selects what the next Initialize builds its capture resources for. Ignored once
    // Initialize has run, and downgraded to Bgra when the output size is odd, so callers
    // must read ActiveCaptureFormat back rather than assume the request was honoured.
    void SetCaptureFormat(CaptureFormat format) { m_requestedCaptureFormat = format; }
    CaptureFormat ActiveCaptureFormat() const { return m_captureFormat; }
    // Ordered (8x8 Bayer) dither at the 8-bit capture store (DitherPolicy.h says why
    // not blue noise there), for whichever of the BGRA and NV12 captures is active. Selected before Initialize, which compiles
    // the dithered capture programs in place of the plain ones; off by default, because
    // it changes the bytes of every captured frame and is a cache-key term for exactly
    // that reason (NeuralRenderPipelineIdentity).
    void SetCaptureDither(bool dither) { m_requestedCaptureDither = dither; }
    bool ActiveCaptureDither() const { return m_captureDither; }
    // The deband pre-pass on the decoded source ahead of the model (DebandPolicy.h).
    // Selected before Initialize, which compiles it into the colour conversion in place
    // of the plain one; off by default, and a cache-key term because it changes what
    // the model is shown.
    void SetSourceDeband(bool deband) { m_requestedSourceDeband = deband; }
    bool ActiveSourceDeband() const { return m_sourceDeband; }
    // Supply DLSS a smoothed, metered exposure instead of letting the feature meter its
    // own (ExposurePolicy.h): each identity-checked frame meters its guide's analysis
    // grid, the smoother restarts on the guide's history reset, and the value is
    // uploaded into a 1x1 texture the evaluate binds. Selected before Initialize, which
    // creates the texture; the feature is then created without AutoExposure. Off by
    // default, and a cache-key term because it changes what the model produces.
    void SetSuppliedExposure(bool supplied) { m_requestedSuppliedExposure = supplied; }
    bool ActiveSuppliedExposure() const { return m_suppliedExposure; }
    // The exposure the last identity-checked frame was given; 1 without one.
    float LastSuppliedExposure() const { return m_exposureSmoother.Exposure(); }

    // Layout of the bytes RenderFrame/RenderFrameForCache receive. Selected before
    // Initialize like the capture format, and likewise downgraded to Bgra when the source
    // size is odd, so callers read ActiveSourceLayout back. NV12 is converted on the GPU
    // into the same 8-bit sRGB BGRA texture the BGRA path uploads, so nothing after the
    // upload changes. UploadReferenceFrame (playback comparison) stays BGRA-only.
    void SetSourceLayout(PixelLayout layout) { m_requestedSourceLayout = layout; }
    PixelLayout ActiveSourceLayout() const { return m_sourceLayout; }
    size_t SourceFrameBytes() const { return PixelLayoutFrameBytes(m_sourceLayout, m_sourceW, m_sourceH); }

    // What the source declared about its colour, which is what the NV12 source
    // conversion is specialised for. Selected before Initialize like the layout
    // above: the conversion's coefficients and range mapping are compiled into
    // the shader as literals rather than read from a constant buffer, because
    // fxc folds the chroma scale into each coefficient and the luma scale into
    // each channel's multiply-add, and a constant-buffer value cannot be folded -
    // so a parameterised pass could not be bit-identical to the BT.709
    // limited-range program every cached render on disk was made with.
    //
    // A description SourceNv12ConversionFor refuses, paired with an NV12 layout,
    // fails Initialize rather than picking the nearest matrix. That pairing is
    // unreachable: VideoDecoder is the only producer of NV12 source frames and it
    // asks for that layout only for a description the same function accepted.
    void SetSourceColor(const SourceColorDescription& color) { m_sourceColor = color; }
    // The temporal stability rung the cache capture applies (TemporalStabilityPolicy.h).
    // Off, the default, is the capture as it always was: the pass is not recorded and
    // the capture reads the neural output directly. Settable between jobs; the
    // history it keeps is judged per frame, so a new job starts it over by itself.
    void SetTemporalStability(TemporalStability level) { m_temporalStability = level; }
    TemporalStability ActiveTemporalStability() const { return m_temporalStability; }

    // The flow resolve pass's zero-motion test (NvofResolveShader.h) for a session at
    // the source's size. A Super Resolution session takes it whatever this says; the
    // neural carrier asks for it per job (NeuralMotionPolicy.h). A root constant read
    // per frame, so settable at any time; it changes the motion guide and therefore
    // the neural output, which is why the caller keys the render by it.
    void SetZeroMotionTest(bool on) { m_zeroMotionTest = on; }

    // Super Resolution's history (UpscalingPolicy.h). PerFrame resets the evaluate's
    // history on every frame of a Super Resolution session, so each output is the
    // single-frame upscale of that frame; a DLAA session ignores it. Read per frame,
    // so the menu can switch it mid-playback and the next frame starts over.
    void SetUpscalingHistory(UpscalingHistory history) { m_upscalingHistory = history; }

    // Tearing is opt-in and belongs only to a renderer nobody watches. The offline
    // carrier presents into a hidden window purely so the neural add-on sees a present
    // per frame, and capping that at the display refresh would throttle an export that
    // already runs below real time. A visible playback window must never request it:
    // syncInterval 0 without the tearing flag still returns immediately, it just scans
    // out whole frames. Selected before Initialize, which creates the swapchain.
    void SetPresentTearing(bool allow) { m_requestedTearing = allow; }

    // The visible player's renderer presents at its window's size: before each frame
    // and each re-present, a client area that no longer matches the backbuffers
    // drains the queue and resizes them, and the present pass scales the output
    // into them itself (PSPresentScaled: bilinear up, area-averaged down). Without
    // it the backbuffers stayed at the output's size and DWM stretched them with a
    // bilinear filter. The offline carrier never sets it, so its hidden window,
    // its presents and its captures are exactly as they were. Selected before
    // Initialize, which compiles the scaled present only when it is asked for.
    // The scaled present also blue-noise dithers the 8-bit backbuffer store
    // (DitherPolicy.h), so a following renderer draws with it even at 1:1: the
    // dither is presentation-only, costs the cache nothing, and only removes the
    // banding round-to-nearest leaves in a dark gradient.
    void SetPresentFollowsWindow(bool follow) { m_followWindow = follow; }

    // HDR output (P3.1). A renderer that is allowed it compiles the HDR compositor
    // at Initialize and can then switch its swapchain between 8-bit sRGB and
    // R10G10B10A2 in the SMPTE ST 2084 / BT.2020 colour space. Only the visible
    // player asks: it requires SetPresentFollowsWindow, the offline carrier never
    // presents anything anyone sees, and the cache capture (PSPresent into the
    // BGRA8 cache target) is untouched either way - HDR is the backbuffer alone.
    // Selected before Initialize.
    void SetHdrOutputAllowed(bool allow) { m_hdrAllowed = allow; }
    // What the output under the window can show, asked of DXGI on each call: the
    // window may have moved to another monitor, and the user may have switched
    // Windows HDR on or off. sdrWhiteNits is the Windows "SDR content brightness"
    // (DISPLAYCONFIG_SDR_WHITE_LEVEL), or BT.2408's 203 nits where it cannot be read.
    struct DisplayHdrState {
        bool known = false;         // an output was found under the window
        bool hdr = false;           // it is in HDR mode (ST 2084 / BT.2020 desktop)
        float sdrWhiteNits = 203.0f;
        float maxLuminanceNits = 0.0f;
        std::wstring device;        // \\.\DISPLAYn, for the log
    };
    DisplayHdrState QueryDisplayHdr() const;
    // Switches the swapchain. Never touches the Windows HDR setting and never calls
    // SetHDRMetaData. Enabling fails - and leaves the swapchain in SDR - when HDR
    // output was not allowed, or the output refuses the ST 2084 colour space; the
    // return value is whether the swapchain is now what was asked for. The SDR white
    // level applies to everything SDR on an HDR swapchain: the neural frame, SDR
    // sources and the overlays.
    bool SetHdrOutput(bool enable, float sdrWhiteNits);
    bool HdrOutputActive() const { return m_hdrOutput; }
    // Distinct for every renderer this process builds, so a caller that applied a
    // setting to one can tell a replacement from it even at the same address.
    uint64_t Instance() const { return m_instance; }
    float HdrSdrWhiteNits() const { return m_sdrWhiteNits; }
    // The bytes the NEXT RenderFrame receives are ffmpeg's x2bgr10le: R10G10B10A2
    // holding PQ BT.2020 (VideoDecoder::SetHdrPresentation). Consumed by that one
    // frame, so a caller that forgets to say so gets the SDR reading, never a stale
    // HDR one. Ignored for an NV12 source.
    void SetNextSourcePq(bool pq) { m_nextSourcePq = pq; }
    uint32_t BackbufferW() const { return m_backbufferW; }
    uint32_t BackbufferH() const { return m_backbufferH; }

    // Coarse accounting for the offline export, which otherwise cannot tell a slow GPU
    // apart from a swapchain that is pacing it. Both counters only ever move on the
    // thread that drives the renderer, so they need no synchronisation.
    //
    //  * FenceWaitNanos is time the CPU spent parked waiting for the GPU. A large share
    //    means the export is GPU bound and more CPU threads will not help.
    //  * PresentNanos is time inside IDXGISwapChain::Present, where DXGI blocks once the
    //    frame latency limit is reached. Every frame presents, hidden window or not: the
    //    RenoDX add-on runs its feature-18 pass per present, so an export that skipped
    //    them produced DLAA-only frames the evidence chain still counted as verified.
    uint64_t FenceWaitNanos() const { return m_fenceWaitNanos; }
    uint64_t RenderSlotWaitNanos() const { return m_renderSlotWaitNanos; }
    uint64_t CaptureSubmitSlotWaitNanos() const { return m_captureSubmitSlotWaitNanos; }
    uint64_t CaptureResolveWaitNanos() const { return m_captureResolveWaitNanos; }
    uint64_t PresentSlotWaitNanos() const { return m_presentSlotWaitNanos; }
    uint64_t PresentNanos() const { return m_presentNanos; }
    // Fence waits a copy worker ran for reserved captures (CompleteReservedCapture). Not
    // part of FenceWaitNanos: the renderer's thread was working while they ran, and only
    // the Join that outlasted them shows up in the caller's own resolve stage.
    uint64_t CaptureWorkerWaitNanos() const { return m_captureWorkerWaitNanos; }
    // Zeroed at the start of each export attempt so a libx264 retry after an NVENC
    // failure is measured on its own, not on the sum of both passes.
    void ResetStageCounters() {
        m_fenceWaitNanos = 0;
        m_renderSlotWaitNanos = 0;
        m_captureSubmitSlotWaitNanos = 0;
        m_captureResolveWaitNanos = 0;
        m_presentSlotWaitNanos = 0;
        m_presentNanos = 0;
        m_captureWorkerWaitNanos = 0;
    }

    void SetDLSS(bool enabled) { m_dlssEnabled = enabled; }
    bool DLSSAvailable() const { return m_dlss.Available(); }
    // True when DLSS refused every output this source could reach, as opposed to
    // being unavailable for a runtime or device reason.
    bool DLSSSourceOutsideRange() const { return m_dlss.SourceOutsideSupportedRange(); }
    bool DLSSEnabled() const { return m_dlssEnabled && m_dlss.Available(); }
    // Whether anything this frame will read the motion and depth textures: the
    // NGX evaluate, a debug view that draws them, or FSR 4 - whose reprojection
    // runs on the real motion field when the guide estimator has one (see
    // FsrUpscaleBackend). False is the shipped default - SetDLSS(false) runs on
    // every media load - and on that path the guide estimator, upload and two
    // full-resolution passes have no consumer. FSR 1 and Cas are single-frame
    // spatial filters and never join this list: when the cascade has stepped
    // down to them, m_fsrUpscaleActive is false and the guides go back to
    // having no reader.
    // FSR 4 in service and configured to read the real guides - the arm that
    // makes GuidesRequired true without DLSS. Named because the flow backend asks
    // the same question GuidesRequired does: a guide texture nothing consumes is
    // a flow estimation nothing consumes, and that is the difference between a
    // switch that changes the picture and one that only changes a log line.
    bool Fsr4GuidesInService() const {
        // The user's SR switch gates this too. With interpolation on and the SR
        // switch off, the island reads the upscaler's INPUT, so FSR 4 neither
        // dispatches nor reprojects: estimating a guide field for it would be
        // work with no consumer, which is the exact case the note above says
        // this predicate exists to avoid.
        return m_dlssEnabled && m_fsr4RealGuides && m_fsrUpscaleActive && m_fsrUpscale
            && m_fsrUpscale->Available()
            && (m_upscaleEngineMode == UpscaleEngineMode::Auto
                || m_upscaleEngineMode == UpscaleEngineMode::Fsr4);
    }
    // Whether the optional reactive mask is part of this FSR 4 dispatch. It is
    // deliberately a separate arm from Fsr4GuidesInService: the A/B must hold
    // motion and depth identical and change only the reactive input.
    bool Fsr4ReactiveInService() const {
        return m_fsr4Reactive && Fsr4GuidesInService();
    }
    bool GuidesRequired() const {
        return DLSSEnabled() || m_debugView != DebugView::Final
            || Fsr4GuidesInService();
    }
    bool LastFrameUsedDLSS() const { return m_lastDLSSUsed; }
    // ---- this player's own upscale for playback (AmdUpscaleShader.h) -------
    //
    // The SR switch means "render bigger than the source". On NVIDIA that is
    // NGX's evaluate; everywhere else it used to mean nothing at all. The
    // stretch-and-sharpen the export path runs is the same filter and the same
    // shader text, and it runs here over the linear FP16 neural frame the
    // present chain already samples - so the answer to "no NGX" is not "no
    // upscale" but this, at the output rung.
    //
    // Active when the switch is on, the runtime has no NGX, and the rung grows
    // the source. All three have to hold: the switch because it is the user's
    // own choice, the NGX absence because its evaluate is the better filter
    // when it exists, and the growth because a rung at or below the source is
    // not an upscale and the present chain's own scaling is enough.
    bool UpscalePresentActive() const
    {
        // The SR chain answers the USER'S SR switch and nothing else. It used to
        // carry a frame-generation term: with C placed after B #1 the island had
        // to read this chain's output, so turning the SR switch off while
        // interpolation was on still dispatched FSR 4 - the pill read Off while
        // the picture was still being upscaled. The interpolation case now reads
        // the upscaler's INPUT instead (FrameGenInputMode), so no consumer,
        // forced or otherwise, may keep this pass alive.
        return UpscaleUserDrivenActive();
    }
    // The user's upscaling switch as served by the present chain. The toolbar,
    // the menu checkmark, the toggle decision and the status line all read the
    // switch through here or through UpscalingActive in the player. Kept as a
    // named accessor because "the chain is serving" and "the user asked for it"
    // were once different answers and must never be different again.
    bool UpscaleUserDrivenActive() const
    {
        return m_dlssEnabled && !m_dlss.Available() && m_upscaleOffered && m_upscaleStretch != nullptr;
    }
    // Which texture the interpolation island's convert pass reads this frame.
    // The latch says the SR chain was built (and the island was sized to its
    // output rung); UpscaleUserDrivenActive says whether that chain is actually
    // serving - the user's switch with no frame-generation term. A chain that
    // was requested but is not serving (switch off, or resources missing) must
    // never be read as if it held a frame. See frame_gen_input::Decide.
    frame_gen_input::Decision FrameGenInputMode() const
    {
        return frame_gen_input::Decide(m_fgUsesUpscaledInput, UpscaleUserDrivenActive());
    }
    // The geometry the island runs at. Fixed once at Initialize, because the
    // FidelityFX context and the shared bridge textures cannot be resized.
    uint32_t FgInputWidth() const { return m_fgUsesUpscaledInput ? m_outputW : m_renderW; }
    uint32_t FgInputHeight() const { return m_fgUsesUpscaledInput ? m_outputH : m_renderH; }
    // What the toolbar and the menu ask instead of DLSSAvailable: whether this
    // machine can upscale playback at all, by either route.
    //
    // A fact about the MACHINE, not about the rung this renderer happens to be
    // built at. A renderer opened at the source size - the local-file default -
    // builds no targets, because CreateUpscalePresentResources has nothing to
    // stretch; it still has to answer the SR switch, or the toolbar greys out
    // with the very "No DLSS" pill this route exists to retire. UpscalePresentActive
    // is the narrower question: whether THIS frame is drawn through the filter.
    bool UpscalingPresentAvailable() const { return m_dlss.Available() || m_upscaleOwnEngine; }
    // Which amplifier is drawing the picture right now, for the status line:
    // the FSR 4 backend (tier 1), the FSR1 EASU shader that takes the stretch
    // half over when FSR 4 cannot start or is not the chosen engine (tier 2), or
    // the stretch-and-sharpen CATMULL-ROM filter that is the floor of every
    // chain (tier 3). Only meaningful while UpscalePresentActive() holds -
    // with DLSS up, DLSS is the engine and the question has no answer. The
    // chosen mode gates it exactly as the dispatch does, so a forced engine
    // never reports a tier it is not using.
    const wchar_t* PresentUpscaleEngineName() const
    {
        if (m_upscaleEngineMode != UpscaleEngineMode::Fsr1 &&
            m_upscaleEngineMode != UpscaleEngineMode::Cas &&
            m_fsrUpscaleActive && m_fsrUpscale && m_fsrUpscale->Available())
            return L"FSR4";
        if (m_upscaleEngineMode != UpscaleEngineMode::Cas && m_easuActive)
            return L"FSR1";
        return L"CAS";
    }
    void SetUpscaleSharpness(float sharpness) { m_upscaleSharpness = sharpness; }
    float UpscaleSharpness() const { return m_upscaleSharpness; }
    uint32_t DLSSInputW() const { return m_renderW; }
    uint32_t DLSSInputH() const { return m_renderH; }
    uint32_t OutputW() const { return m_outputW; }
    uint32_t OutputH() const { return m_outputH; }
    void SetDebugView(DebugView v) { m_debugView = v; m_presentStale = true; }
    DebugView GetDebugView() const { return m_debugView; }
    // Picture views keep the user's colour settings; raw diagnostics do not.
    // A generated frame shown without the user's gamma reads brighter than the
    // final beside it and the difference is taken for a generation defect
    // (Gamma=0.95 read ~5 codes brighter at midtones, 2026-10-15). Motion
    // vectors and depth are pseudo-colour diagnostics, where grading would
    // distort what they diagnose.
    bool DebugViewIsPicture() const {
        return m_debugView == DebugView::Final || m_debugView == DebugView::Input
            || m_debugView == DebugView::FrameGenerated;
    }
    // Playback frame generation (cadence doubling). Meaningful only when the
    // FidelityFX island came up; the call is harmless when it did not.
    void SetPlaybackFrameGeneration(bool on)
    {
        if (on && !m_playbackFrameGen) {
            m_fgResetPending = true;
            // Turning interpolation on while a raw diagnostic (keys 2/3/4) is up
            // means the user wants the cadence, not the guide: return to Final
            // exactly as key 1 would. Without this the diagnostic parks the
            // frame-generation present (see RecordAndPresentFrame), the chip
            // reads off, and flipping the control on appears to do nothing.
            if (m_debugView == DebugView::Input || m_debugView == DebugView::MotionVectors
                || m_debugView == DebugView::Depth) {
                m_debugView = DebugView::Final;
                m_presentStale = true;
            }
        }
        // Both flags: the switch going off revokes the cadence for the UI too,
        // not just for the frame in flight.
        if (!on) { m_fgDoublingActive = false; m_fgDoublingEstablished = false; }
        m_playbackFrameGen = on;
    }
    bool PlaybackFrameGeneration() const { return m_playbackFrameGen; }
    // Which upscaler serves the SOURCE frames (see UpscaleEngineMode). Auto is
    // the default: the Fsr4 -> Fsr1 -> Cas cascade the chain has always run.
    // The generated half is interpolated after this chain at the output rung,
    // so it no longer runs an engine of its own. A change
    // is a discontinuity for the context being left. Safe to call at any time;
    // the next frame records on the new engine.
    void SetUpscaleEngineMode(UpscaleEngineMode mode)
    {
        if (m_upscaleEngineEnvSet) return;   // the environment outranks the ini
        if (m_upscaleEngineMode != mode) {
            m_upscaleEngineMode = mode;
            m_upsResetPending = true;
            m_fgUpsResetPending = true;
        }
    }
    UpscaleEngineMode GetUpscaleEngineMode() const { return m_upscaleEngineMode; }
    // Whether a given engine can actually serve right now, so the menu can grey
    // the ones that cannot instead of offering a choice that silently lands
    // somewhere else. Fsr4 needs its context alive; Fsr1 and Cas need their PSOs
    // to have compiled. The renderer must be initialized for an honest answer.
    bool UpscaleEngineAvailable(UpscaleEngineMode mode) const
    {
        switch (mode) {
        case UpscaleEngineMode::Fsr4:
            return m_fsrUpscaleActive && m_fsrUpscale && m_fsrUpscale->Available();
        case UpscaleEngineMode::Fsr1:
            return m_easuActive;
        case UpscaleEngineMode::Cas:
            return m_psoUpscaleStretch && m_psoUpscaleSharp;
        default:
            return true;
        }
    }
    bool PlaybackFrameGenerationSupported() const
    {
        return playback_frame_gen::RuntimeAvailable({m_playbackFrameGen, m_fgFfxIsland,
                                                      m_fgFfxFailed, m_fgDoublingActive});
    }
    // True while the FidelityFX island is actually doubling the swapchain
    // presents - each source frame shown as the generated midpoint and then
    // itself. A renderer whose island never came up, or whose island failed
    // and was abandoned, still presents at the source rate and reports false;
    // the status chip scales its rate by this, so it never claims frames the
    // screen does not show.
    bool PlaybackFrameGenDoubling() const
    {
        return playback_frame_gen::DoublingActive({m_playbackFrameGen, m_fgFfxIsland,
                                                    m_fgFfxFailed, m_fgDoublingActive});
    }
    // The one the UI asks: is interpolation on and holding? Unlike the flag
    // above it does not fall false for a single reset frame, so the toolbar
    // pill and the rate chip stay still while the cadence hiccups.
    bool PlaybackFrameGenInterpolating() const
    {
        return playback_frame_gen::DoublingEstablished(
            {m_playbackFrameGen, m_fgFfxIsland, m_fgFfxFailed, m_fgDoublingActive,
             m_fgDoublingEstablished});
    }
    void RequestDLSSRecreate() { m_recreateRequested = true; }
    bool DLSSFeatureCreated() const { return m_dlss.FeatureCreated(); }
    uint64_t DLSSEvaluations() const { return m_dlss.EvaluationCount(); }
    NVSDK_NGX_Result DLSSLastResult() const { return m_dlss.LastResult(); }
    // Signals and drains the queue. The player's seek path keeps the short
    // teardown budget; the offline renderer passes the render budget.
    d3d12_renderer_detail::FenceWaitResult WaitGPU(
        DWORD budgetMilliseconds = d3d12_renderer_detail::TeardownFenceWaitMilliseconds);
    bool PresentCurrent();
    void SetColorSettings(const ColorSettings& settings) { m_colorSettings = settings; m_presentStale = true; }
    // Creates the RTX VSR feature the first time a comparison reads it (a synchronous
    // submission, like SetLabelAtlas), so a frame never has to.
    void SetComparison(const ComparisonSettings& settings);
    const ComparisonSettings& GetComparison() const { return m_comparison; }
    // Compiles one entry point of the presentation program the way CreatePipelines
    // does, without a device, so a test can check the text on any machine.
    // hdrOutput: the HDR backbuffer build (HDR_OUTPUT defined).
    static bool CompilePresentProgram(const char* entry, const char* target,
                                      Microsoft::WRL::ComPtr<ID3DBlob>& blob, bool hdrOutput = false);
    // Source-size BGRA reference (the original member of the current pair). May be
    // called before RenderFrame or PresentCurrent; the copy rides on that submission.
    // pq: the bytes are x2bgr10le PQ BT.2020 rather than 8-bit sRGB BGRA (see
    // SetNextSourcePq); the reference texture takes the matching format.
    bool UploadReferenceFrame(const uint8_t* bgra, size_t bytes, bool pq = false);
    // A reference has been uploaded, or is queued behind the next submission.
    bool HasReference() const { return m_hasReference || m_referencePending; }
    // The tags the compositor draws on the picture: premultiplied BGRA, one row of
    // `rowHeight` pixels per tag, in the order Original, DLSS 5, Difference, DLSS 5 at
    // the second Mix, RTX VSR,
    // each `rowWidths[i]` pixels wide from the left edge. Drawn by the caller at the
    // window's DPI; uploaded synchronously, so it drains the queue - call it when the
    // text or the DPI changes, not per frame. False leaves the previous atlas in use.
    static constexpr size_t LabelRows = 5;
    bool SetLabelAtlas(const uint8_t* premultipliedBgra, uint32_t width, uint32_t height,
                       uint32_t rowHeight, const std::array<uint32_t, LabelRows>& rowWidths);
    bool HasLabelAtlas() const { return m_labelAtlas != nullptr; }
    // The spatial mask, 8-bit grey at any size (the compositor stretches it over the
    // frame). Synchronous like SetLabelAtlas; ClearMask drains too, because the view
    // it nulls may be bound by a frame in flight.
    bool SetMask(const uint8_t* gray, uint32_t width, uint32_t height);
    void ClearMask();
    bool HasMask() const { return m_mask != nullptr; }
    // The subtitle overlay: premultiplied BGRA at the size of the part of the picture
    // the window shows, drawn by the window compositor over everything else and never by
    // PSPresent, so it cannot reach the cache capture. Copied into an upload buffer now
    // and onto the GPU by the next frame or present, like the comparison reference; only
    // a new size drains the queue. Null hides it. False when the renderer has no window
    // compositor.
    // `drawn` bounds every non-zero pixel of the picture (subtitle::NonZeroBounds);
    // with it only what changed since the last picture is copied, without it all of it.
    bool SetSubtitleOverlay(const uint8_t* premultipliedBgra, uint32_t width, uint32_t height,
                            const subtitle::PixelBox* drawn = nullptr);
    bool SubtitleOverlayShown() const { return m_subtitleShown || m_subtitlePending; }
    // The size the subtitle canvas has to be, in backbuffer pixels: the part of the
    // picture the window shows. Fit's window is all of it, but Fill and a cropped 1:1
    // view put a window larger than the video area behind the control strip, and a
    // canvas the window's size there lands the text's bottom edge under that strip -
    // out of sight, which is what a viewer reads as "the subtitles are covered".
    RECT SubtitleCanvasRect() const;
    // The picture on screen, drawn again into an offscreen target of the present's own
    // size with the present's own constants and program - so a saved comparison is what
    // the window shows, tags and loupe included - and read back as tightly packed RGBA.
    // Synchronous: it drains the queue before and after. Call PresentCurrent first so
    // a reference uploaded since the last present is in it.
    bool CaptureComposedView(std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height);
    // The same picture read back without draining the queue, for a caller that reads
    // every frame (the RTX VSR export). EnqueueComposedViewCapture records the view
    // into a B8G8R8A8 target with CaptureComposedView's program and constants - so the
    // bytes are its RGBA with R and B swapped, the order the encoder takes - and its
    // copy into readback slot `slot`, submits them, signals the queue and returns.
    // ResolveComposedViewCapture waits for that slot's copy and says where its rows
    // are; they stay valid, and may be read on any thread, until the slot is enqueued
    // again. Enqueuing a slot first waits for its previous copy, never for the queue.
    // Only the final view through the compositor: false for a debug view, and for a
    // renderer that does not follow its window.
    static constexpr uint32_t ComposedReadbackSlots = 3;
    struct ComposedReadbackView {
        const uint8_t* base = nullptr;  // first byte of row 0
        size_t rowPitch = 0;            // may exceed width * 4; rows are padded
        uint32_t width = 0, height = 0;
    };
    bool EnqueueComposedViewCapture(uint32_t slot);
    bool ResolveComposedViewCapture(uint32_t slot, ComposedReadbackView& view);
    // Something the present pass reads - colours, comparison, debug view, the
    // reference - changed since the last present was attempted. A paused player
    // presents only then, instead of re-presenting the same image at 60 Hz.
    bool PresentationStale() const { return m_presentStale; }

    // Playback frame generation submits the generated midpoint and the source
    // frame as a pair, and the halves have to be half a source interval apart
    // or the screen still updates at source rate. Waiting that interval inside
    // RecordAndPresentFrame stopped the message pump for 20.8 ms at 24 fps,
    // which is why a hover repaint - a tooltip fading in, a button lighting -
    // cost a dropped frame once the neural pass had taken the rest of the
    // budget. The renderer therefore queues BOTH presents on one clock, and
    // leaves the wait to the message loop: DeferredPresentPending() says one is
    // outstanding, DeferredPresentRemainMs() says how long the earliest one has
    // left, and FlushDeferredPresent() presents the earliest one. Pairs are
    // flushed in order; while any is outstanding its backbuffer still holds a
    // frame, so the next RenderFrame flushes first rather than overwriting it.
    bool DeferredPresentPending() const { return m_fgPending[0].pending || m_fgPending[1].pending; }
    double DeferredPresentRemainMs() const;
    bool FlushDeferredPresent();

    d3d12_renderer_detail::FenceWaitResult LastFenceWaitResult() const { return m_lastFenceWaitResult; }
    bool GpuUnusable() const { return m_gpuUnusable; }
    // How many renderers this process has retained rather than destroyed,
    // because their bounded GPU drain did not complete. A retained renderer
    // still owns its swapchain, so the window underneath it must outlive it -
    // which is the difference between recovery working and DXGI refusing the
    // next CreateSwapChainForHwnd. Compare across a reset to learn whether
    // that particular renderer actually died; see RecoverUnusableRenderer.
    static uint32_t RetainedRendererCount() noexcept { return s_retainedRenderers.load(); }
    // GPU time between the timestamp queries bracketing the last resolved DLSS
    // Evaluate; 0 until the first evaluated frame's fence has completed.
    double LastNeuralGpuMs() const { return m_lastNeuralGpuMs; }
    // Wall time the queue took for the last frame's whole mark run, first mark to
    // last (DLSS5_GPU_TIMING=1); 0 when the arm is off or nothing has completed.
    // This is GPU busy time, not the frame interval: the difference between the
    // two is what the display is waiting for.
    double LastGpuFrameMs() const { return m_gpuLastFrameMs; }
    // The name of one GpuMarkCount-1 segment, for the log line that reports the
    // means. Index order is the order the marks are recorded in.
    static const char* GpuSegmentName(uint32_t i) {
        static const char* const names[GpuMarkCount - 1] = {
            "guides", "convert", "denoise+neural", "upscale(fsr4+cas)", "framegen", "present"};
        return i < GpuMarkCount - 1 ? names[i] : "";
    }
    // Running maximum of the adapter's local-segment CurrentUsage sampled per frame.
    uint64_t PeakLocalVideoMemoryMiB() const { return m_peakLocalVideoMemoryMiB; }
    // Zeroed at the start of each job. A renderer that outlives its job - the
    // resident helper keeps one device across several - would otherwise report
    // the highest usage any earlier job reached as this one's peak.
    void ResetPeakLocalVideoMemory() { m_peakLocalVideoMemoryMiB = 0; }
    // Point sample of the adapter's local-segment CurrentUsage, MiB, rather
    // than the running maximum above. An idle helper's question is "what is
    // parked right now", which has no maximum in it.
    uint64_t CurrentLocalVideoMemoryMiB() const;
    // The same adapter and budget the memory samples above describe. The GPU
    // scheduler needs both identities to keep reservations attributable when a
    // hybrid machine places the player on a different adapter.
    uint64_t AdapterLuid() const;
    uint64_t LocalVideoMemoryBudgetMiB() const;
    // Drains the queue and hands the NGX feature back, asking the runtime to
    // free its memory with it. Nothing else this renderer holds is touched;
    // the next RenderFrame re-creates the feature through the ordinary
    // EnsureFeature path. False when there was no feature, or the drain did
    // not complete - releasing a feature whose command lists have not retired
    // is what the DLSS guide S5.5 forbids, so the feature is kept instead.
    bool ReleaseDLSSFeatureForIdle();

    // RTX Video Super Resolution (P2.8, VsrPolicy.h). Probed when a renderer that
    // follows its window - the player's - is initialized; Ready until a create is
    // refused. The view is presentation only: nothing here reaches the capture.
    vsr_policy::Reason VsrReason() const { return m_vsr.Reason(); }
    const vsr_policy::Capabilities& VsrCapabilities() const { return m_vsr.Capabilities(); }
    NVSDK_NGX_Result VsrLastResult() const { return m_vsr.LastResult(); }
    uint64_t VsrEvaluations() const { return m_vsr.EvaluationCount(); }
    // Whether the last present's picture was RTX VSR's upscale (ComparisonSettings
    // playbackVsr).
    bool PlaybackVsrShown() const { return m_playbackVsrShown; }
    // Whether the last present drew an RTX VSR frame, and the size it was made at.
    bool VsrShown() const { return m_vsrShown; }
    uint32_t VsrOutputW() const { return m_vsrOutputW; }
    uint32_t VsrOutputH() const { return m_vsrOutputH; }
    // GPU time between the timestamps bracketing the last resolved RTX VSR evaluate;
    // 0 until one has completed.
    double LastVsrGpuMs() const { return m_lastVsrGpuMs; }

private:
    friend struct D3D12RendererDeleter;
    ~D3D12Renderer();
    // An export source frame records two command lists (evaluate, then capture). Six
    // allocators keep three complete source frames in flight before CPU reuse waits.
    // Upload staging follows the allocator count because each in-flight frame owns its
    // upload until its fence completes (~+100 MB of upload heap at 4K over three).
    static constexpr uint32_t FrameCount = 6;
    // The swapchain does not: DXGI's default frame latency of 3 bounds queued presents,
    // so more backbuffers would only spend VRAM in the visible player.
    static constexpr uint32_t SwapchainBuffers = 3;
    static_assert(SwapchainBuffers <= FrameCount);
    // Comparison-reference uploads, shared by frame slots ReferenceUploads apart. The
    // reference changes at most once per presented frame, and DXGI's frame latency of
    // three bounds the frames that can still be reading one.
    static constexpr uint32_t ReferenceUploads = 3;
    static_assert(FrameCount % ReferenceUploads == 0);
    // Root signature: [0] SRV table t0 (current view), [1] SRV table t1 (comparison
    // reference) and t2 (backward flow, read by the flow resolve alone), [2]
    // PresentConstantCount 32-bit constants (Params), [3] SRV table t3..t5 (the
    // compositor's mask, label atlas and subtitles), [4] ComposeConstantCount constants
    // (Compose).
    // The last two are read by PSPresentScaled alone, and appended so that the first
    // three keep the indices every other pass binds.
    static constexpr uint32_t RootView = 0, RootReference = 1, RootConstants = 2;
    static constexpr uint32_t RootOverlay = 3, RootCompose = 4;
    // [5] SRV table t6, the RTX VSR frame, read by PSPresentScaled alone and appended
    // for the same reason as the two before it.
    static constexpr uint32_t RootVsr = 5;
    // 16 present parameters plus the capture pass's source texel size.
    static constexpr uint32_t PresentConstantCount = 20;
    // Pane, Label, LabelW, Target, Loupe, LoupeAt, Diff, Subs, Hdr, Visible; see the
    // Compose cbuffer in D3D12Renderer.cpp.
    static constexpr uint32_t ComposeConstantCount = 40;
    // A root signature holds 64 DWORDs: one per descriptor table (four here) and one per
    // root constant. With Visible this one is full.
    static_assert(4 + PresentConstantCount + ComposeConstantCount <= 64, "the root signature is over D3D12's 64 DWORDs");
    // Where Hdr sits in Compose, for the PQ source conversion that sets it alone.
    static constexpr uint32_t ComposeHdrOffset = 32;
    static constexpr uint32_t ReferenceSRV = 6;
    // NV12 source planes, bound at t0/t1 for the one conversion draw.
    static constexpr uint32_t SourceLumaSRV = 7, SourceChromaSRV = 8;
    // Hardware optical flow: the S10.5 flow grid, its per-cell cost and the reverse
    // field, bound at t0/t1/t2 for the one pass that turns them into full-resolution
    // motion. The cost and reverse slots hold null descriptors when the engine offered
    // neither, because the reference table spans both of them.
    static constexpr uint32_t NvofFlowSRV = 9, NvofCostSRV = 10, NvofBackFlowSRV = 11;
    // The compositor's overlay table: the spatial mask (t3), the label atlas (t4) and
    // the subtitle overlay (t5). Each holds a null view until something is uploaded.
    static constexpr uint32_t OverlaySRV = 12, LabelSRV = 13, SubtitleSRV = 14;
    // Temporal stability: two five-descriptor tables, one per history slot the pass can
    // read from (neural output, that slot's stabilized frame, motion, decoded source,
    // that slot's source), then one view of each slot's stabilized frame for the
    // capture to read. Written when the pass first runs; nothing reads them before.
    static constexpr uint32_t TemporalTableSRV = 15, TemporalTableSize = 5;
    static constexpr uint32_t TemporalOutputSRV = TemporalTableSRV + 2 * TemporalTableSize;
    // An HDR source frame (SetNextSourcePq), R10G10B10A2, for the one draw that
    // converts it into the linear colour texture.
    static constexpr uint32_t PqSourceSRV = TemporalOutputSRV + 2;
    // The flow engine's two input copies, for the resolve pass's zero-motion test, as
    // [0,1,0,1]: the pass binds a three-wide table at CurrentInput(), so t3 is always
    // the frame the field belongs to and t4 the one before it.
    static constexpr uint32_t NvofInputSRV = PqSourceSRV + 1;
    // The RTX VSR frame (t6): a null view until the first one is allocated.
    static constexpr uint32_t VsrSRV = NvofInputSRV + 4;
    // The upscaled playback frame (t7): this player's own stretch-and-sharpen
    // over the neural frame, written when the SR switch is on, the machine has
    // no NGX, and the output rung grows the source. Present samples it in place
    // of the source-size texture, which is why the whole zoom/pan/compositor
    // chain above it does not have to know a second geometry exists.
    static constexpr uint32_t UpscaleSRV = VsrSRV + 1;
    // The interpolated frame the playback blend writes (t8): a null view until
    // the first frame generation runs. The present pass samples it in place of
    // the source when DebugView::FrameGenerated is selected, so the intermediate
    // can be looked at without a second window or an export.
    static constexpr uint32_t GeneratedFrameSRV = UpscaleSRV + 1;
    // The island's generated frame after the envelope clamp (t9): what the
    // present samples when the clamp ran; the raw output at t8 stays the
    // fallback and the debug-pixel probe.
    static constexpr uint32_t GeneratedFrameClampedSRV = GeneratedFrameSRV + 1;
    // The generated frame after it has been upscaled by the second FSR 4 context
    // (FP16 linear, like UpscaleSRV): what the present samples when that path
    // succeeded, so the generated and source frames take the same upscaler.
    static constexpr uint32_t GeneratedUpscaledSRV = GeneratedFrameClampedSRV + 1;
    // The render-size reactive mask expanded from the compact guide grid's A
    // channel, consumed only by FSR 4's optional reactive input when the A/B
    // switch is on. A null view until the first guide pass writes it.
    static constexpr uint32_t ReactiveSRV = GeneratedUpscaledSRV + 1;
    // The resolve pass's joint-bilateral colour source, bound as a three-wide table
    // at t3..t5 in place of the flow engine's input pair. Only the FFX arm uses it:
    // the decoded frame is already BGRA8 there, and that arm has no cost or backward
    // gate to lose. The NVOFA arm keeps its own alternating pair at NvofInputSRV.
    static constexpr uint32_t ResolveColorSRV = ReactiveSRV + 1;
    static constexpr uint32_t ResolveColorSRVCount = 3;
    // The dark-region edge-preserving filter's output (SourceDenoiseShader.h): FSR 4
    // reads it instead of SRVCPU(4) when DLSS5_SOURCE_DENOISE is on.
    static constexpr uint32_t SourceDenoiseSRV = ResolveColorSRV + ResolveColorSRVCount;
    // The temporal clamp behind the upscaler (PostStabilizeShader.h): its source, the
    // previous stabilized output it reprojects, and the motion it reprojects by. The
    // last two are adjacent because the shared root signature binds t1 and t2 as one
    // two-wide table (RootReference).
    static constexpr uint32_t StabSourceSRV = SourceDenoiseSRV + 1;
    static constexpr uint32_t StabHistSRV = StabSourceSRV + 1;
    static constexpr uint32_t StabMotionSRV = StabHistSRV + 1;
    static constexpr uint32_t SRVCount = StabMotionSRV + 1;
    // RTV heap: FrameCount backbuffers, then [+0] DLSS colour, [+1] motion, [+2] cache
    // output, [+3] capture luma, [+4] capture chroma, [+5] decoded texture (NV12 source),
    // [+6] the composed-view capture (CaptureComposedView), [+7] and [+8] the two
    // temporal stability slots, [+9] the B8G8R8A8 composed view the readback ring
    // copies (EnqueueComposedViewCapture), [+10] the render-size R8 reactive mask.
    static constexpr uint32_t DecodedRTV = FrameCount + 5, ComposedRTV = FrameCount + 6;
    static constexpr uint32_t TemporalRTV = FrameCount + 7, ComposedBgraRTV = FrameCount + 9;
    static constexpr uint32_t ReactiveRTV = FrameCount + 10;
    static constexpr uint32_t SourceDenoiseRTV = FrameCount + 11;
    static constexpr uint32_t StabRTV = FrameCount + 12;
    static constexpr uint32_t RTVCount = FrameCount + 13;
    // NVIDIA's D3D12 DLSS contract expects input resources in NON_PIXEL_SHADER_RESOURCE
    // at EvaluateFeature time. Debug/presentation passes temporarily transition selected
    // resources to PIXEL_SHADER_RESOURCE and restore them before the frame ends.
    static constexpr D3D12_RESOURCE_STATES GuideReadState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    static constexpr D3D12_RESOURCE_STATES DepthGuideReadState =
        D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    bool CreateDeviceAndSwapchain(HWND hwnd);
    bool CreateHeapsAndBackbuffers();
    bool CreatePipelines();
    // The one pass whose text is not the same for every renderer: the source
    // conversion is specialised for m_sourceColor. Static, and takes no device,
    // so a test can compile every arm without one.
    static bool CompileSourceNv12(SourceNv12Conversion conversion,
                                  Microsoft::WRL::ComPtr<ID3DBlob>& blob);
    bool CreateVideoResources();
    // The comparison reference and its uploads, on first use; see CreateVideoResources.
    // pq selects the texture's format, and a reference of the other kind is replaced.
    bool CreateReferenceResources(bool pq = false);
    // The HDR source texture, on the first PQ frame.
    bool CreatePqSourceResources();
    bool InitializeDLSS(bool& gpuSynchronized);
    // The playback upscale's targets, pipeline and descriptors, built when the
    // switch is on and this machine has no NGX. The shader text is the export
    // path's own (AmdUpscaleShader.h) - the same filter, compiled for the FP16
    // targets the present chain samples instead of the export's UNORM ones.
    bool CreateUpscalePresentResources();
    // The stretch and the sharpen over the neural frame, recorded before the
    // present draw that will sample them. The neural frame arrives in FP16
    // linear light, which is also the domain the filter works best in.
    void RecordUpscalePresent(ID3D12GraphicsCommandList* cmd);
    // ---- Playback frame generation ----------------------------------------
    // The offline converter's blend, run on the play path: the previous frame's
    // copy, the interpolated result, and the compute pipeline that produces them.
    // The flow field is NOT computed here - it is m_motion, the per-pixel
    // CurrentToPrevious field the guide stage already produced this frame, which
    // is the reason this can run inside a frame budget at all.
    bool CreateFrameGenResources();
    // Blend the previous frame into the current one at `t` (0..1 along the
    // pair) into m_fgOutput, then make this frame the history for the next pair.
    // `reset` breaks continuity (first frame, scene cut): the frame is stored as
    // history and no intermediate is produced.
    void RecordPlaybackFrameGen(ID3D12GraphicsCommandList* cmd, float t, bool reset);
    // Drops the island bridge: the shared textures, the shared fence and their
    // handles. The backend (if any) is shut down by its own destructor. Called
    // when the island fails to come up and again at teardown.
    void ReleaseFrameGenBridge();
    // The FidelityFX island, driven from the play path. The convert pass lands
    // this frame in the shared BGRA8 input on the frame's own list; the frame
    // list is then closed and executed, the shared fence is signalled, and the
    // island generates on its own device while the render thread waits for its
    // completion. Returns false when the bridge broke (the caller falls back to
    // the matcher and never asks again).
    bool RunFrameGenIsland(bool reset);
    // Creates the island's device and the runtime context on it, once, at the
    // end of Initialize - never while the renderer's device is still being
    // built (see the note in CreateFrameGenResources). False when the runtime
    // is unavailable or refused; the caller falls back to the matcher.
    bool EngageFrameGenIsland();
    // The convert pass alone: FP16 linear -> BGRA8 sRGB into m_fgFfxInput. Split
    // out of RecordPlaybackFrameGen so the island path can end the frame list
    // right after it.
    void RecordFrameGenConvert(ID3D12GraphicsCommandList* cmd);
    // The envelope clamp on the island's generated frame (see
    // FrameGenClampShader.h): records onto the caller's list after the island
    // has retired, writing m_fgFfxClamped. False when the clamp resources are
    // missing - the caller presents the raw output, as before the clamp.
    bool RecordFrameGenClamp(ID3D12GraphicsCommandList* cmd);
    // RETIRED with FSR 4 context #2. C now runs after B #1 at the output rung,
    // so the island's generated frame is already full-size and needs no second
    // upscale. Kept (compiled, never called, gated off at creation) as the
    // measured rollback path; see m_fgGenUpscaleAllowed.
    bool RecordFrameGenUpscale(ID3D12GraphicsCommandList* cmd);
    // One present draw into `backbuffer`. A cadence pair reserves its two
    // buffers up front (see m_fgPending), because both lists are recorded
    // before either Present: asking swapchain for the index here would put
    // both draws into the same buffer and the second would overwrite the
    // first. `generated` selects the island's (or the matcher's) interpolated
    // frame; otherwise the normal chain output is drawn.
    bool RecordFrameGenPresentDraw(ID3D12GraphicsCommandList* cmd, uint32_t slot,
                                   bool generated, uint32_t backbuffer);
    // Bounded wait for a shared-fence value, for the case where the island
    // failed before its own completion wait could vouch for the frame list.
    bool WaitFgFenceValue(uint64_t value);
    // ---- Interpolate-on black-flicker localization (diagnostic) -------------
    // Reads the diagnostic environment once: DLSS5_FG_BLACK_PROBE (0 off,
    // 1 sampled, 2 every generated frame). DLSS5_FG_GEN_UPSCALE is retired -
    // there is no generated-frame upscale left to turn off.
    void ReadFrameGenDiagnostics();
    // True when this generated frame owes a probe sample.
    bool FrameGenProbeDue();
    // Logs the doubling cadence's backbuffer index for the first few presents,
    // so a swap-chain race is visible without a debugger.
    void TraceCadencePresent(bool generated);
    // DLSS5_FG_CADENCE_TRACE=1: logs each half's scheduled vs actual Present
    // time (no pixel readback), so an uneven pair is measurable in a field log.
    void TraceCadenceSchedule(const char* half, std::chrono::steady_clock::time_point at);
    // Lazily builds the probe's allocator/list/fence/event and tile readbacks.
    bool EnsureFrameGenProbeResources();
    // Records one center-tile copy (texture -> readback), barriering `state`
    // (updated in place) out to COPY_SOURCE and back exactly as found.
    bool RecordProbeTile(ID3D12GraphicsCommandList* cmd, ID3D12Resource* texture,
                         D3D12_RESOURCE_STATES& state, ID3D12Resource* readback,
                         DXGI_FORMAT format, uint32_t tile, uint32_t texW, uint32_t texH,
                         uint32_t* sideUsed = nullptr);
    // The probe on the generated present: a tile of the just-drawn backbuffer,
    // of the upscale output and of the island output, each covering the same
    // picture region, read back and stashed. The verdict is printed by the
    // source probe, which is the only place both halves of the cadence pair
    // are known - a dark scene blacks both halves and is not the bug. No-op
    // unless due.
    void ProbeGeneratedPresent();
    // The control probe on the source present: the same backbuffer tile, then
    // the combined verdict for the pair.
    void ProbeSourcePresent();
    // Closes, submits and waits on the recorded probe list (the probe's own
    // fence, bounded). A failure or timeout latches the probe off.
    bool SubmitProbeAndWait();
    // What fraction along the pair the debug view shows, so the intermediate can
    // be walked by hand without a UI slider.
    void SetFrameGenPreviewT(float t) { m_fgPreviewT = t; }
    float FrameGenPreviewT() const { return m_fgPreviewT; }
    bool CreateUploadForTexture(const D3D12_RESOURCE_DESC& desc,
                                Microsoft::WRL::ComPtr<ID3D12Resource>& upload,
                                uint8_t*& mapped,
                                D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint,
                                uint32_t& rows,
                                uint64_t& rowBytes,
                                uint64_t& totalBytes,
                                const char* name);
    void CopyMappedRows(uint8_t* mapped, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp,
                        const void* src, size_t tightRowBytes, uint32_t rows);
    bool WaitForFrameSlot(uint32_t slot, uint64_t* stageWaitNanos = nullptr);
    bool SignalFrameSlot(uint32_t slot);
    bool WaitGPUForContinuedUse();
    bool WaitForFenceValue(uint64_t value, uint64_t* stageWaitNanos = nullptr);
    // HR for a call on the live device inside a frame: logged the same way, then
    // asked whether the device is behind it. A removed device answers almost any
    // call with a loss code, and the first call to see it is as often an allocator
    // Reset or a Close as a Present, so a frame that fails there is a device loss
    // to latch, not a neural failure for the caller to retry.
    bool DeviceHR(HRESULT hr, const char* what);
    // The test hook when one is installed, otherwise the device's answer.
    HRESULT DeviceRemovedReason() const;
    // The one place the renderer records that its GPU cannot be used again, so the
    // device's reason is logged - with whatever DRED has to say, on every
    // configuration - once, on the transition. `reason` is what DeviceRemovedReason
    // answered the caller that classified `result`; the caller asks once and hands it on.
    void LatchGpuUnusable(d3d12_renderer_detail::FenceWaitResult result, HRESULT reason);
    // Presents the current backbuffer and accounts the time; a failure is logged
    // as `what` and classified like any other call on the device.
    bool PresentSwapchain(const char* what, UINT syncInterval = 0);
    bool RenderFrameInternal(const uint8_t* bgra, size_t bytes,
                             const float* guideGridRGBA32F, size_t guideBytes,
                             uint32_t gridW, uint32_t gridH,
                             bool temporalReset, bool motionGuides, float frameTimeMs,
                             const FrameIdentity* identity);
    // The rest of a frame once its upload list is on the queue: the guide and colour
    // passes, the NGX evaluate, the backbuffer pass and the Present. Split from
    // RenderFrameInternal at the first ExecuteCommandLists so that the caller has
    // exactly one exit after submission, which is where the slot gets published.
    bool RecordAndPresentFrame(uint32_t slot, ID3D12GraphicsCommandList* cmd, bool flowFrame,
                               bool temporalReset, float frameTimeMs, const FrameIdentity* identity);
    // Synchronous enqueue + resolve. Kept for the first-frame evidence loop, which must
    // read a capture back before it can decide whether to submit the same frame again.
    bool CaptureEvaluatedFrame(CapturedVideoFrame& capture);
    // Allocates the two history slots on first use, so a renderer that never runs
    // the pass - every player, and every job at Off - holds none of their memory.
    bool EnsureTemporalStabilityResources();
    // Records the pass for the frame the last RenderFrame produced and returns the
    // descriptor the capture should read in `captured`: SRV 1, the neural output,
    // when it is off. False when a rung was asked for and the pass cannot run.
    bool RecordTemporalStability(ID3D12GraphicsCommandList* cmd, uint32_t& captured);
    void RecordReferenceUpload(ID3D12GraphicsCommandList* cmd, uint32_t slot);
    bool CreateSubtitleResources(uint32_t width, uint32_t height);
    void RecordSubtitleUpload(ID3D12GraphicsCommandList* cmd, uint32_t slot);
    // targetWidth/targetHeight: the backbuffer the compositor draws into; the capture
    // passes pass neither, and PSPresent reads no Compose constant anyway.
    void SetPresentConstants(ID3D12GraphicsCommandList* cmd, const ColorSettings& colors,
                             const ComparisonSettings& comparison, bool useReference,
                             uint32_t targetWidth = 0, uint32_t targetHeight = 0);
    // Creates `texture`, fills it from tightly packed `pixels` and publishes its view at
    // `srvIndex`, synchronously: the queue is drained before the view is rewritten and
    // again after the copy, so the upload buffer can go. For the compositor's rare
    // uploads (the label atlas), never for per-frame data.
    bool UploadStaticTexture(Microsoft::WRL::ComPtr<ID3D12Resource>& texture, DXGI_FORMAT format,
                             const uint8_t* pixels, uint32_t width, uint32_t height,
                             uint32_t bytesPerPixel, uint32_t srvIndex, const wchar_t* name);
    // PresentCurrent's draw into `rtv`: viewport, constants, program, the view it reads.
    // hdrTarget: `rtv` is the HDR backbuffer, which takes the HDR compositor.
    // Puts the motion and depth guides in the states the guide views read them in,
    // clearing them first when no frame has drawn them yet. See the definition.
    void PrepareGuideView(ID3D12GraphicsCommandList* cmd);
    // bgraTarget: `rtv` is B8G8R8A8 (the composed-view readback ring), which takes the
    // same compositor built for that format; the final view through the compositor only.
    void RecordViewDraw(ID3D12GraphicsCommandList* cmd, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                        const present_scale::Target& target, bool hdrTarget, bool bgraTarget = false);
    // The composed-view target at this size, its RTV, and the ring's lists and
    // persistently mapped readback buffers. A size change drains the queue first.
    bool EnsureComposedReadback(uint32_t width, uint32_t height);
    // The program and view the backbuffer pass binds for the current debug view,
    // shared by the frame path and PresentCurrent so the two cannot disagree about
    // which program an HDR backbuffer takes.
    ID3D12PipelineState* BackbufferProgram(bool scaled, bool hdrTarget) const;
    // What the backbuffer pass draws into: the window-sized backbuffer through the
    // scaled present - at 1:1 too, for its dither - or, for a renderer that does not
    // follow its window, the output's size through PSPresent, exactly as before.
    present_scale::Target CurrentPresentTarget() const;
    void FollowWindowSize();
    bool ResizeSwapchain(uint32_t width, uint32_t height);
    void HarvestNeuralTimings();
    void HarvestGpuMarks();
    // RTX VSR of the reference into m_vsrOutput, when the comparison reads it and the
    // reference, the size or the quality changed since the last one. Records onto
    // `cmd` ahead of the draw that reads it and re-binds the SRV heap NGX replaced.
    void RecordVsr(ID3D12GraphicsCommandList* cmd, uint32_t slot, const present_scale::Target& target);
    bool PlaybackVsrApplies(const present_scale::Target& target) const;
    vsr_policy::PlaybackInput PlaybackVsrInput() const;
    // One evaluate of `input` (8-bit SDR, in PIXEL_SHADER_RESOURCE) into m_vsrOutput,
    // or the frame already made from the same input, serial, size and quality.
    bool EvaluateVsr(ID3D12GraphicsCommandList* cmd, uint32_t slot, ID3D12Resource* input, uint32_t inputKind,
                     uint64_t serial, vsr_policy::Size size, vsr_policy::Quality quality);
    bool EnsureVsrFeature();
    bool EnsureVsrOutput(uint32_t width, uint32_t height);
    void HarvestVsrTimings();
    void SampleLocalVideoMemory();
    d3d12_renderer_detail::FenceWaitResult DrainForRetirement();
    void Barrier(ID3D12GraphicsCommandList* cmd, ID3D12Resource* res,
                 D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after);
    D3D12_CPU_DESCRIPTOR_HANDLE RTV(uint32_t index) const;
    D3D12_CPU_DESCRIPTOR_HANDLE DSV() const;
    D3D12_CPU_DESCRIPTOR_HANDLE SRVCPU(uint32_t index) const;
    D3D12_GPU_DESCRIPTOR_HANDLE SRVGPU(uint32_t index) const;

    HWND m_hwnd = nullptr;
    uint32_t m_sourceW=0,m_sourceH=0,m_outputW=0,m_outputH=0,m_renderW=0,m_renderH=0,m_gridW=0,m_gridH=0;
    NVSDK_NGX_PerfQuality_Value m_quality = DefaultNeuralCarrierQuality();

    Microsoft::WRL::ComPtr<IDXGIFactory6> m_factory;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> m_adapter;
    Microsoft::WRL::ComPtr<IDXGIAdapter3> m_adapter3;
    // PCI vendor of the adapter the renderer actually opened. The motion-guide
    // default reads it: the flow engine is a block of the NVIDIA driver, so on
    // any other vendor the compute estimator is the default rather than the
    // fallback. 0 until CreateDeviceAndSwapchain has picked the adapter, which
    // is before anything asks.
    uint32_t m_adapterVendorId = 0;
    Microsoft::WRL::ComPtr<ID3D12Device> m_device;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> m_queue;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> m_swapchain;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_allocators[FrameCount];
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_cmds[FrameCount];
    // Uploads and the optical-flow capture are recorded separately from the frame, so
    // the queue can be signalled past them and the engine started without either a CPU
    // stall or a second reset of the allocator the rest of the frame is still using.
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_uploadAllocators[FrameCount];
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_uploadCmds[FrameCount];
    // The SECOND present of a frame-generation pair. Cadence doubling presents
    // the generated midpoint and then the source frame, and each Present takes
    // its own backbuffer - so the second draw cannot share the list the first
    // one is still queued behind. A pair per slot, reset at frame start like
    // the others: the frame fence is signalled only after both presents'
    // lists have executed, so the next frame's slot wait covers them.
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_presentAllocators[FrameCount];
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_presentCmds[FrameCount];
    OpticalFlowNvof m_nvof;
    bool m_nvofActive = false;
    // The compute estimator, for cards with no flow engine. Mutually exclusive
    // with m_nvofActive: both write the motion texture through the same resolve
    // pass, and only one of them can own it in a session.
    OpticalFlowFfx m_ffxOf;
    bool m_ffxOfActive = false;
    // True when the flow field the resolve pass is about to read suppresses
    // small vectors by comparing the pair that produced it (NVOFA keeps both
    // inputs; FidelityFX does not expose them, so this is false there).
    bool m_flowZeroMotionTest = false;
    // Joint-bilateral expansion of the FFX 8x8 field instead of NEAREST. Off by
    // default until the two arms are compared on the field the upscaler reads;
    // DLSS5_NVOF_RESOLVE_EDGE is a measurement switch, not a user setting.
    bool m_resolveEdgeAware = false;
    float m_resolveColorSigma = 0.12f;
    // Per-pixel selection over the four cells around a sample, their bilinear
    // blend and "nothing moved", scored by the residual each leaves against the
    // previous decoded frame. Where the joint-bilateral arm above *blends* by
    // colour similarity - which measured flat, because two cells on one surface
    // have the same colour and the weights cancel - this *chooses* by measured
    // match, so a boundary lands on one side instead of on a weighted average of
    // both. DLSS5_NVOF_RESOLVE_SELECT, off by default until it is measured.
    bool m_resolveSelect = false;
    // 1 selects; 2 and 3 are the diagnostic arms that dump the previous and the
    // current decoded frame's luma through the same pass, so "the pair is wrong"
    // and "the estimator found nothing" can be told apart with one field dump.
    uint32_t m_resolveSelectMode = 0;
    // Length-preference term of the residual score, per engine pixel of vector.
    // Zero by default: the sweep (DLSS5_NVOF_SELECT_BIAS 0 / 0.001 / 0.003 / 0.006
    // / 0.015) showed that on video texture even 0.001 is enough to make "nothing
    // moved" win over a real six-pixel move inside a smoothly shaded patch, while
    // the tie it was meant to break is decided deterministically anyway - the
    // candidate list is fixed and the test is strict, so equal scores keep the
    // first one and cannot alternate between frames.
    float m_selectBias = 0.0f;
    // Parabolic sub-pixel refinement of the winning candidate (DLSS5_NVOF_SELECT_SUB).
    // The field is whole-pixel in both axes on this backend, so a real fractional
    // pan is represented by whichever integer is nearest; three residual samples per
    // axis through the winner recover the vertex when the measurement supports it.
    bool m_selectSub = false;
    // The decoded frame the resolve pass treats as "previous". A copy, not a
    // second decode slot: the decoder writes one texture per frame and the
    // selection needs the pair after the fact. Invalid on the first frame of a
    // stream, after a cut, and whenever the source is still a copy destination.
    bool m_prevDecodedValid = false;
    // Engine-input pixels -> DLSS input pixels for the flow resolve pass, from
    // PlanHardwareFlow. Both are 1 unless this is a Super Resolution session.
    float m_nvofMotionScaleX = 1.0f, m_nvofMotionScaleY = 1.0f;
    // Motion-field dump: a measurement hook, not a playback feature.
    // DLSS5_FLOW_DUMP=<dir> writes the RESOLVED motion texture - the exact field
    // the upscaler's history reprojection reads, after the estimator's own grid
    // has been expanded into DLSS-input pixels - once per source frame, from
    // DLSS5_FLOW_DUMP_FROM for DLSS5_FLOW_DUMP_COUNT frames, as raw RG16F plus a
    // manifest line. Without it "which estimator is better" can only be argued
    // from screenshots, and the two arms differ by a fraction of a pixel in
    // places no screenshot resolves.
    // DLSS_VIDEO_MOTION_FLOW=off: neither estimator runs and the field the
    // upscaler receives is exactly zero. It is the control arm - what the guide
    // is worth at all - and it is an env switch rather than the ini's
    // [NeuralGuides] MotionVectors key because the player rewrites that key from
    // its own state, which silently turned this arm into the CPU arm.
    bool m_flowOff = false;
    std::wstring m_flowDumpDir;
    uint32_t m_flowDumpFrom = 0, m_flowDumpCount = 0, m_flowDumpWritten = 0;
    uint32_t m_flowDumpIndex = 0;      // source frames seen, decode order
    float m_flowGridFill = 0.0f;      // this frame's CPU-grid cells that carry motion
    uint64_t m_flowDumpStagingBytes = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_flowDumpStaging;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_flowDumpAllocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_flowDumpList;
    bool DumpFlowField(bool resolved, float gridFill);

    // Stage-2 A/B: the FSR 4 output frame itself, in linear FP16 at the output
    // rung. Not CaptureComposedView - RecordViewDraw binds the source-sized
    // m_dlssColor on AMD (DLSSEnabled() is false there), so that capture does
    // not contain the upscale. This copies m_upscaleSharp after the frame's
    // list has executed and presented; see docs/MOTION-GUIDE-AB-zh.md.
    // Purely diagnostic: nothing here changes a rendered pixel, and a failure
    // to write a file is logged rather than allowed to fail playback.
    std::wstring m_outputDumpDir;
    uint32_t m_outputDumpFrom = 0, m_outputDumpCount = 0, m_outputDumpWritten = 0;
    uint32_t m_outputDumpIndex = 0;   // source frames seen, decode order
    bool m_outputDumpWarned = false;
    uint64_t m_outputDumpStagingBytes = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_outputDumpStaging;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_outputDumpAllocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_outputDumpList;
    FrameIdentity m_nextDumpId{};   // set by playback before the next RenderFrame
    FrameIdentity m_dumpFrameId{};  // identity of the frame DumpOutputFrame reads
    bool DumpOutputFrame();

    Microsoft::WRL::ComPtr<ID3D12Fence> m_fence;
    HANDLE m_fenceEvent = nullptr;
    uint64_t m_fenceValue = 0;
    uint64_t m_frameFence[FrameCount]{};
    uint32_t m_frameSlot = 0;
    uint64_t m_renderSlotWaitNanos = 0;
    uint64_t m_captureSubmitSlotWaitNanos = 0;
    uint64_t m_captureResolveWaitNanos = 0;
    uint64_t m_presentSlotWaitNanos = 0;
    uint64_t m_captureWorkerWaitNanos = 0;

    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_srvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_dsvHeap;
    uint32_t m_rtvInc=0,m_srvInc=0,m_dsvInc=0;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_backbuffers[SwapchainBuffers];

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoConvert;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoPresent;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoPresentScaled; // only when m_followWindow
    // PSPresentScaled into B8G8R8A8, for the composed-view readback ring.
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoPresentScaledBgra;
    // The composed-view readback ring (EnqueueComposedViewCapture). One target is
    // enough for every slot: each slot's draw into it and copy out of it are recorded
    // on the same queue, so the GPU runs them in order.
    struct ComposedReadback {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        uint8_t* mapped = nullptr;
        uint64_t fence = 0;  // the copy's signal; 0 when the slot holds none
    };
    ComposedReadback m_composedReadback[ComposedReadbackSlots];
    Microsoft::WRL::ComPtr<ID3D12Resource> m_composedBgra;
    uint32_t m_composedBgraW = 0, m_composedBgraH = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_composedFootprint{};
    // HDR output, only when m_hdrAllowed: PSPresentScaled and the two debug views
    // compiled with HDR_OUTPUT into R10G10B10A2, and the PQ source conversion.
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoPresentHdr;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoMotionDebugHdr;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoDepthDebugHdr;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoConvertPq;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoCacheCapture; // present shader into a BGRA8 target
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoCaptureLuma;   // present shader into an R8 Y plane
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoCaptureChroma; // ...and a half-size R8G8 UV plane
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoSourceNv12;    // NV12 planes -> decoded BGRA8
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoMotionDebug;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoDepthDebug;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoDepthWrite;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoExpandGuides;
    // Expands the compact guide grid's A channel into an R8 reactive mask,
    // bilinear like the motion expansion so block edges do not alias.
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoExpandReactive;
    // The dark-region edge-preserving filter on the upscaler's colour input
    // (SourceDenoiseShader.h). Shares the pipeline-state template and the root
    // signature with the two expansions above; only its program differs.
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoSourceDenoise;
    // The temporal clamp applied to the upscaler's own output, before the sharpen.
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoPostStabilize;
    // Turns the NVOFA S10.5 flow grid into the same R16G16_FLOAT motion texture
    // PSExpandGuides writes, so everything downstream is unchanged.
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoNvofMotion;
    // The temporal stability pass has a root signature of its own: it reads five
    // textures, which the shared signature's two tables cannot bind.
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_stabilityRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoTemporalStability;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_decodedTexture;
    // The frame before it, at the same size and format, filled by one CopyResource
    // after the guides are drawn. Only the residual-scored resolve reads it, and
    // only on the FFX arm, which has no input pair of its own to hand over.
    Microsoft::WRL::ComPtr<ID3D12Resource> m_prevDecodedTexture;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_upload[FrameCount];
    Microsoft::WRL::ComPtr<ID3D12Resource> m_sourceLuma;    // NV12 source only, R8
    Microsoft::WRL::ComPtr<ID3D12Resource> m_sourceChroma;  // NV12 source only, R8G8 half size
    Microsoft::WRL::ComPtr<ID3D12Resource> m_dlssColor;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_depth;      // R32_TYPELESS: D32 DSV + R32 SRV, same resource passed to NGX
    Microsoft::WRL::ComPtr<ID3D12Resource> m_motion;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_reactive;   // render-size R8, optional FSR 4 input
    // The dark-region filter's output, and what FSR 4 reads in place of m_dlssColor
    // when DLSS5_SOURCE_DENOISE is on. Zero strength means the pass is never drawn
    // and this image is never read, which is the shipped path.
    Microsoft::WRL::ComPtr<ID3D12Resource> m_denoiseColor;
    int m_sourceDenoise = 0;
    float m_denoiseStrength = 0.0f;
    float m_denoiseSigma = 0.0f;
    // The temporal clamp behind the upscaler: the frame it writes this frame, the one
    // it wrote last frame (its reprojection source), and the strength rung. A read of
    // m_postValid false is the first frame after a reset, which runs as a copy.
    Microsoft::WRL::ComPtr<ID3D12Resource> m_stableOut;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_stablePrev;
    int m_postClamp = 0;
    float m_postStrength = 0.0f;
    bool m_postValid = false;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_dlssOutput;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_guideGrid;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_guideUpload[FrameCount];
    Microsoft::WRL::ComPtr<ID3D12Resource> m_cacheOutput;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_captureLuma;    // NV12 only
    Microsoft::WRL::ComPtr<ID3D12Resource> m_captureChroma;  // NV12 only
    Microsoft::WRL::ComPtr<ID3D12Resource> m_cacheReadback[CaptureSlots];
    // Temporal stability history, two slots (TemporalStabilityPolicy.h History): the
    // stabilized output at output size and the decoded source it was made from.
    Microsoft::WRL::ComPtr<ID3D12Resource> m_stableOutput[2];
    Microsoft::WRL::ComPtr<ID3D12Resource> m_stableSource[2];
    Microsoft::WRL::ComPtr<ID3D12Resource> m_reference;   // source-size BGRA original member
    Microsoft::WRL::ComPtr<ID3D12Resource> m_decodedPq;   // source-size R10G10B10A2 PQ frame
    Microsoft::WRL::ComPtr<ID3D12Resource> m_referenceUpload[ReferenceUploads];
    Microsoft::WRL::ComPtr<ID3D12Resource> m_labelAtlas;  // premultiplied BGRA tags, see SetLabelAtlas
    Microsoft::WRL::ComPtr<ID3D12Resource> m_mask;        // R8 spatial mask, see SetMask
    Microsoft::WRL::ComPtr<ID3D12Resource> m_subtitle;    // premultiplied BGRA, see SetSubtitleOverlay
    Microsoft::WRL::ComPtr<ID3D12Resource> m_subtitleUpload[ReferenceUploads];
    uint8_t* m_subtitleMapped[ReferenceUploads]{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_subtitleFootprint{};
    uint32_t m_subtitleW = 0, m_subtitleH = 0, m_subtitleUploadSlot = 0;
    bool m_subtitlePending = false, m_subtitleInCopyDest = false, m_subtitleShown = false;
    // What the subtitle texture holds (or will, once the pending copy lands) outside
    // of which it is all zeroes, and the rectangle the pending copy rewrites.
    subtitle::PixelBox m_subtitleHeld, m_subtitleDirty;
    uint32_t m_labelAtlasW = 0, m_labelAtlasH = 0, m_labelRowHeight = 0;
    std::array<uint32_t, LabelRows> m_labelWidths{};
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> m_timestampHeap; // 2 timestamps per frame slot
    Microsoft::WRL::ComPtr<ID3D12Resource> m_timestampReadback;
    // Frame-level GPU timing, off unless DLSS5_GPU_TIMING=1. The health line's
    // `present=` is CPU wall time around the whole RenderFrame call, so it cannot
    // say whether a slow frame was the GPU or the wait for it. These marks can:
    // eight per slot, one EndQuery each, resolved together at the end of the
    // frame's own list and harvested once that slot's fence is known complete.
    // GpuMarkCount-1 segments per frame, named by GpuSegment().
    static constexpr uint32_t GpuMarkCount = 8;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> m_gpuMarkHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_gpuMarkReadback;
    const uint64_t* m_gpuMarkMapped = nullptr;
    bool m_gpuMarkTiming = false;
    bool m_gpuMarkPending[FrameCount]{};
    double m_gpuSegSum[GpuMarkCount - 1]{};
    double m_gpuFrameSum = 0.0;
    uint32_t m_gpuSegFrames = 0;
    uint32_t m_gpuSegReports = 0;
    // Wall time this thread spends inside the frame-generation island per frame,
    // measured around EvaluateIsolated. It is not on the Graphics queue at all, so
    // no mark can see it, and it is the largest single block of the frame's
    // RenderFrame call whenever interpolation is on.
    double m_fgIslandMsSum = 0.0;
    uint32_t m_fgIslandFrames = 0;
    double m_gpuLastFrameMs = 0.0;

    uint8_t* m_uploadMapped[FrameCount]{};
    uint8_t* m_guideMapped[FrameCount]{};
    uint8_t* m_referenceMapped[ReferenceUploads]{};
    uint8_t* m_cacheReadbackMapped[CaptureSlots]{};
    // Mapped for the renderer's lifetime like the capture readbacks beside it, and for
    // the same reason: the alternative is a Map/Unmap pair on every frame.
    const uint64_t* m_timestampMapped = nullptr;
    uint64_t m_captureFence[CaptureSlots]{};
    // The direct-encode surface each capture slot's frame was copied into, or
    // CaptureReadbackView::kNoDirectSurface for one read back.
    uint32_t m_captureSurface[CaptureSlots]{};
    NvencSurfacePool* m_directSurfaces = nullptr;
    std::vector<uint32_t> m_directMetricLumaRows, m_directMetricChromaRows;
    // Identity of the frame each readback slot holds, recorded at enqueue and handed
    // back when the slot resolves, so a ring that fell out of step is caught rather
    // than trusted.
    FrameIdentity m_captureId[CaptureSlots]{};
    // Identity of the frame the last RenderFrame recorded; empty after a failed or
    // unidentified frame, so a capture of it can never match a real one.
    FrameIdentity m_lastRenderedId{};
    uint32_t m_captureWrite = 0;
    uint32_t m_captureRead = 0;
    uint32_t m_capturePending = 0;
    uint64_t m_fenceWaitNanos = 0;
    uint64_t m_presentNanos = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_uploadFootprint{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_guideFootprint{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_cacheFootprint{};
    // Both planes share one readback buffer, chroma at an alignment-padded offset.
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_lumaFootprint{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_chromaFootprint{};
    CaptureFormat m_requestedCaptureFormat = CaptureFormat::Bgra;
    CaptureFormat m_captureFormat = CaptureFormat::Bgra;
    bool m_requestedCaptureDither = false;
    bool m_captureDither = false;
    bool m_requestedSourceDeband = false;
    bool m_sourceDeband = false;
    bool m_requestedSuppliedExposure = false;
    bool m_suppliedExposure = false;
    exposure::Smoother m_exposureSmoother;
    // 1x1 R32_FLOAT the evaluate reads, and its upload: one 512-byte placed footprint
    // per frame slot, so a slot's value is never overwritten under a copy in flight.
    Microsoft::WRL::ComPtr<ID3D12Resource> m_exposureTexture;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_exposureUpload;
    uint8_t* m_exposureUploadMapped = nullptr;
    bool m_exposureInCopyDest = true;
    // NV12 source: both planes in one upload buffer per slot, chroma at an aligned offset.
    // m_uploadFootprint keeps describing the BGRA layout, which the reference upload shares.
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_sourceLumaFootprint{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_sourceChromaFootprint{};
    PixelLayout m_requestedSourceLayout = PixelLayout::Bgra;
    PixelLayout m_sourceLayout = PixelLayout::Bgra;
    SourceColorDescription m_sourceColor{};
    bool m_sourcePlanesInCopyDest = true;
    uint32_t m_numRows=0,m_guideRows=0;
    uint64_t m_rowSize=0,m_uploadBytes=0,m_guideRowSize=0,m_guideUploadBytes=0;
    uint32_t m_cacheRows=0;
    uint64_t m_cacheRowSize=0,m_cacheReadbackBytes=0;

    bool m_sourceInCopyDest = true;
    bool m_gridInCopyDest = true;
    bool m_referenceInCopyDest = true;
    bool m_referencePending = false;   // upload slot holds pixels not yet copied
    bool m_hasReference = false;       // a reference copy has been submitted
    bool m_presentStale = false;       // see PresentationStale
    uint32_t m_referenceUploadSlot = 0;
    bool m_neuralTimingPending[FrameCount]{};
    uint64_t m_timestampFrequency = 0;
    double m_lastNeuralGpuMs = 0.0;
    uint64_t m_peakLocalVideoMemoryMiB = 0;
    bool m_colorInRT = true;
    bool m_guidesInRT = true;
    bool m_reactiveInRT = true;
    bool m_depthInWrite = true;
    bool m_outputInUAV = true;
    bool m_dlssEnabled = true;
    // The playback upscale's own state (see UpscalePresentActive). Built only
    // when the machine has no NGX and the rung grows the source; the switch is
    // what the panel holds, so a rung that does not grow leaves this null and
    // the present chain scales as it always did.
    bool m_upscaleOffered = false;
    // This machine has no NGX, so the player's own stretch-and-sharpen is the
    // playback upscaler. Recorded at Initialize before the targets are built,
    // so a renderer whose rung does not grow still answers the SR switch.
    bool m_upscaleOwnEngine = false;
    float m_upscaleSharpness = 0.6f;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_upscaleStretch;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_upscaleSharp;
    // CAS leaves its output in PIXEL_SHADER_RESOURCE for the present draw. C
    // now reads the same texture with a compute Load, so RecordFrameGenConvert
    // crosses it to NON_PIXEL_SHADER_RESOURCE and hands it back; this member
    // is the renderer's record of that state (the source chain used to rely on
    // the implicit constant).
    D3D12_RESOURCE_STATES m_upscaleSharpState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_upscaleRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoUpscaleStretch;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoUpscaleSharp;
    // FSR1 EASU, the middle rung of the upscale chain: replaces the
    // Catmull-Rom stretch (same input, same target, CAS still sharpens below).
    // A pure-shader pass, so it is available whenever the PSO compiles.
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoUpscaleEasu;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_upscaleSrvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_upscaleRtvHeap;
    // Playback frame generation. m_fgHistory is the previous frame's copy, and
    // m_fgOutput the interpolated result (so the one carrying
    // ALLOW_UNORDERED_ACCESS). m_fgFlow is the matcher's per-tile displacement
    // field, at ceil(render/8) resolution - the renderer runs the SAME matcher
    // the offline converter does (FrameGenFlowShader.h) rather than consuming
    // m_motion, because that field is a 128x72 compact grid stretched to full
    // resolution: fine enough for the neural renderer's temporal accumulation,
    // far too coarse to warp a frame with. Warping against it left the two
    // frames visibly misregistered, which is the ghosting this replaced.
    Microsoft::WRL::ComPtr<ID3D12Resource> m_fgHistory;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_fgOutput;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_fgFlow;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_fgRootSig;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_fgFlowRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoFrameGen;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoFrameGenFlow;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_fgDescriptorHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_fgFlowDescriptorHeap;
    uint32_t m_fgDescriptorIncrement = 0;
    uint32_t m_fgFlowDescriptorIncrement = 0;
    // m_fgOutput's and m_fgFlow's states as the last record left them, so the
    // next one transitions from where they really are. Same trap as the
    // converter's flow texture: a transition whose before- and after-state are
    // equal is rejected by the runtime and cmd->Close() answers E_INVALIDARG.
    D3D12_RESOURCE_STATES m_fgOutputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_RESOURCE_STATES m_fgFlowState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    // The matcher's search radius, in pixels. Its cost is quadratic, so this is
    // the speed dial as much as the motion-coverage one; see FrameGenFlowShader.h.
    uint32_t m_fgSearch = 16;
    float m_fgPreviewT = 0.5f;
    // The FidelityFX runtime as the PRIMARY generator: it infers motion and
    // disocclusion from the colour buffers themselves, where the matcher above
    // ghosts on occlusions and tears wherever its per-tile field jumps. Built
    // once in CreateFrameGenResources; a null or failed backend falls back to
    // the matcher pipeline, which stays as the no-SDK path.
    //
    // In playback it runs in ISOLATED-ISLAND mode - its own D3D12 device, its
    // own queue, synchronous submissions - because on the renderer's shared
    // device the runtime removes that device within ~45 ms of its context being
    // created (measured 2026-10-14 on the RX 9070 XT, every run since d814141).
    // The typed pointer is what gives this renderer the island entry points;
    // the offline conversion still drives the same class through
    // IFrameGenBackend on a device it owns.
    std::unique_ptr<FsrFrameGenBackend> m_fgFfx;
    // The island bridge: the two frames and the fence the renderer and the
    // island hand each other. The textures are the renderer's (shared heap
    // flag), the fence is the renderer's too; the island opens all three. The
    // fence carries one direction - the renderer signals it after the convert
    // pass has written the input, the island's queue waits on it - and the
    // island's own completion wait covers the other.
    Microsoft::WRL::ComPtr<ID3D12Fence> m_fgFfxFence;
    HANDLE m_fgFfxInputHandle = nullptr;
    HANDLE m_fgFfxOutputHandle = nullptr;
    HANDLE m_fgFfxFenceHandle = nullptr;
    uint64_t m_fgFfxFenceValue = 0;
    // True when the island came up. Distinct from m_fgFfx != null: a failed
    // island leaves the backend object behind (for its LastDetail) but never
    // usable again.
    bool m_fgFfxIsland = false;
    // Set when the island's first generated frame has been logged, so the
    // report is once rather than per frame.
    bool m_fgIslandReported = false;
    // Set when the cadence double-present has been logged, once.
    bool m_fgCadenceReported = false;
    // Set when the vsync-held generated frame has been logged, once.
    bool m_fgVsyncPaceReported = false;
    // FidelityFX runs in the reference's validated colour domain - BGRA8 sRGB -
    // not the chain's FP16 linear light. m_fgFfxInput is the converted frame
    // (this chain -> the runtime), m_fgFfxOutput the generated frame back, via
    // the small convert pipeline below. The matcher fallback keeps using the
    // FP16 pair, so the two paths hold separate resources.
    Microsoft::WRL::ComPtr<ID3D12Resource> m_fgFfxInput;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_fgFfxOutput;
    // The previous frame's converted input, kept so the clamp pass can build
    // the envelope the generated frame must stay inside (see
    // RecordFrameGenClamp). CopyResource'd from m_fgFfxInput before the convert
    // pass overwrites it, every island frame.
    Microsoft::WRL::ComPtr<ID3D12Resource> m_fgFfxPrevInput;
    // The generated frame after the envelope clamp - the texture the presents
    // sample when the clamp ran. Renderer-private; the island never sees it.
    Microsoft::WRL::ComPtr<ID3D12Resource> m_fgFfxClamped;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_fgClampRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoFgClamp;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_fgClampHeap;
    // True for the frames whose generated present should sample the clamped
    // texture; false when the clamp resources are missing or the pass failed,
    // which falls back to the raw island output.
    bool m_fgClampRan = false;
    // Set when the clamp's first run has been logged, once.
    bool m_fgClampReported = false;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_fgConvertRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoFgConvert;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_fgConvertHeap;
    uint32_t m_fgConvertDescriptorIncrement = 0;
    D3D12_RESOURCE_STATES m_fgFfxInputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_RESOURCE_STATES m_fgFfxOutputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_RESOURCE_STATES m_fgFfxPrevInputState = D3D12_RESOURCE_STATE_COPY_DEST;
    D3D12_RESOURCE_STATES m_fgFfxClampedState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    // FidelityFX wants a per-frame counter that only ever advances by one, and
    // a real inter-frame interval it scales its motion estimate by.
    uint64_t m_fgFrameId = 0;
    bool m_fgFfxFailed = false;
    // A re-enabled session must not reuse the runtime's pre-off history.
    bool m_fgResetPending = false;
    // Set only after a generated/source pair has actually been presented, and
    // cleared at the top of every frame: "the pair I just presented came in a
    // pair". Read by nothing that outlives the frame.
    bool m_fgDoublingActive = false;
    // The same fact held until something revokes it: the switch going off, the
    // island failing, or the island being released. This is the one the UI
    // reads - see PlaybackFrameGenInterpolating, and the note in
    // playback_frame_gen::DoublingEstablished about why a pill painted from
    // m_fgDoublingActive strobed.
    bool m_fgDoublingEstablished = false;
    // Both halves of a cadence pair wait for their own slot on one clock. Only
    // the generated Present is queued by the tick: its draw is already on the
    // queue, and the source draw is recorded when that Present rotates the
    // swapchain (DXGI only promises the CURRENT backbuffer is writable). The
    // wait lives in the message loop, so it pumps messages instead of
    // blocking a tick.
    struct FgPendingPresent {
        bool pending = false;
        bool generated = false;   // generated midpoint vs source frame
        bool doubling = false;    // m_fgDoublingActive to publish on flush
        bool probe = false;       // black-frame probe sample owed on flush
        std::chrono::steady_clock::time_point at{};
    };
    FgPendingPresent m_fgPending[2];
    // Hand-off from the tick to the generated half's flush: the frame slot
    // whose source list is recorded there, and the source half's due time and
    // flags on the same clock.
    uint32_t m_fgCadenceSlot = 0;
    bool m_fgCadenceProbeSource = false;
    bool m_fgCadenceDoubling = false;
    std::chrono::steady_clock::time_point m_fgCadenceSourceAt{};
    // The generated half of the next pair on the shared clock: the previous
    // pair's source slot plus one half-interval. Both halves are derived from
    // it, so render-time jitter lands in the lead-in before a pair, never
    // between its halves. Empty at the start of a session.
    std::chrono::steady_clock::time_point m_fgCadenceNextGeneratedAt{};
    // The interval the current frame arrived with (RenderFrame's argument),
    // remembered so the generation record can pass it to FidelityFX.
    float m_fgFrameTimeMs = 0.0f;
    // The playback upscale, when this machine can run AMD FSR Upscaling 4.1.1:
    // it replaces ONLY the stretch half of the pair below, so a machine without
    // it - or a runtime that refuses it - keeps the filter it always used and
    // no other pass learns the difference.
    std::unique_ptr<FsrUpscaleBackend> m_fsrUpscale;
    bool m_fsrUpscaleActive = false;
    // Whether FSR 4 reprojects against the playback guide estimator's real
    // motion field (and its depth proxy) instead of the backend's zero-motion
    // constants. On by default: the guides are already computed for the neural
    // chain whenever anything reads them, and FSR 4 in service is now a reader
    // (see GuidesRequired). DLSS5_FSR4_GUIDES=0 latches this false, which puts
    // the identity reprojection back - the A/B arm for a picture comparison,
    // and the way back if a measured field ever proves worse than none.
    bool m_fsr4RealGuides = true;
    // Optional reactive mask arm. Off by default so a normal run is byte for
    // byte the shipped picture; DLSS5_FSR4_REACTIVE=1 expands the guide grid's
    // reprojection-SAD A channel into an R8 mask and binds it to FSR's
    // reactive input. Both arms keep motion and depth identical.
    bool m_fsr4Reactive = false;
    // Remap of the raw reprojection SAD before FSR consumes it:
    // saturate((raw - threshold) / scale) * max. Inverse confidence measured
    // ~0.945 on rp01 and was far too broad, so SAD is the reactive signal now.
    float m_reactiveThreshold = 0.02f;
    float m_reactiveScale = 0.10f;
    float m_reactiveMax = 0.80f;
    // Running mean / high-value count of the final mask, logged every 12
    // reactive frames so an A/B can prove the mask was non-trivial.
    uint64_t m_reactiveStatsFrames = 0;
    uint64_t m_reactiveStatsCells = 0;
    double m_reactiveStatsSum = 0.0;
    uint64_t m_reactiveStatsHigh = 0;
    // FSR1 EASU, the middle tier (see PresentUpscaleEngineName). True when its
    // PSO compiled; it then serves every frame FSR 4 does not.
    bool m_easuActive = false;

    // True when B #1 (the source SR chain) exists at Initialize: the island and
    // its bridge were then sized to the OUTPUT rung. False on NGX machines or a
    // rung that does not grow the source, where they stay at render res. Latched
    // once - the geometry is not allowed to change under a live FFX context.
    // It no longer says which texture C reads: that is the per-frame case in
    // FrameGenInputMode(), which falls back to the upscaler's INPUT when the
    // user turns the SR switch off (the island keeps its latched geometry and
    // the convert pass resamples instead).
    bool m_fgUsesUpscaledInput = false;
    // Field-log line: the evidence of which case is serving. Re-printed on a
    // case change, not just once, so a log can prove that turning the SR switch
    // off really moved interpolation off the FSR 4 chain.
    bool m_fgTopologyReported = false;
    frame_gen_input::Mode m_fgInputMode = frame_gen_input::Mode::UpscaleInput;

    // Generated-frame FSR 4 upscale (context #2). RETIRED: with C after B #1
    // there is no second upscale to run. The members below stay compiled but
    // are never built or dispatched, so the old topology remains a one-line
    // rollback if a picture A/B ever rejects the new one.
    std::unique_ptr<FsrUpscaleBackend> m_fsrUpscaleGenerated;
    bool m_fgUpscaleFailed = false;   // permanent latch, mirrors m_fgFfxFailed
    bool m_fgUpscaledReady = false;   // per-frame: did this frame's generated upscale succeed
    bool m_fgUpscaledReported = false;// once-only first-success log
    // Which engine upscales the picture, both halves of the cadence alike.
    // Default Auto: the Fsr4 -> Fsr1 -> Cas cascade. The generated half of the
    // cadence stays off the Fsr4 tier inside Auto (see UpscaleEngineMode), so
    // this is also where the flicker-free default lives. The
    // DLSS5_UPSCALE_ENGINE environment variable (0..3) sets this and latches
    // m_upscaleEngineEnvSet, which outranks the persisted ini choice.
    UpscaleEngineMode m_upscaleEngineMode = UpscaleEngineMode::Auto;
    // Set when DLSS5_UPSCALE_ENGINE was read from the environment: an A/B run
    // is then not silently overridden by the persisted ini choice.
    bool m_upscaleEngineEnvSet = false;
    // The second context's reset latch, mirroring m_upsResetPending exactly:
    // true on the first dispatch after the context is built and on every
    // discontinuity, false while the generated frames run continuously. The
    // generated midpoints are their own temporally adjacent sequence (one per
    // source frame, half a frame apart), so history is as meaningful for this
    // context as it is for the source's - which matters because a context that
    // resets on every dispatch never accumulates, and FSR 4's output without
    // accumulated history does not match the source frame's brightness (see
    // RecordFrameGenUpscale).
    bool m_fgUpsResetPending = true;

    // Generated-frame upscale textures, same rung/format as the source upscale.
    Microsoft::WRL::ComPtr<ID3D12Resource> m_fgLinearColor;   // render res FP16, FSR4 #2 input
    Microsoft::WRL::ComPtr<ID3D12Resource> m_fgUpscaleStretch;// output res FP16, FSR4 #2 output
    Microsoft::WRL::ComPtr<ID3D12Resource> m_fgUpscaleSharp;  // output res FP16, CAS output (present)
    D3D12_RESOURCE_STATES m_fgLinearColorState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_RESOURCE_STATES m_fgUpscaleSharpState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    // Linearize pass (sRGB-encoded BGRA8 -> FP16 linear) resources. Mirrors the
    // convert pipeline's root sig / PSO / heap shape.
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_fgLinearRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoFgLinear;
    // 4 slots: [clamped SRV, linear UAV, raw SRV, linear UAV] - the UAV is
    // duplicated so the contiguous [SRV][UAV] descriptor table can start at the
    // slot of whichever source (clamped or raw) this frame sampled.
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_fgLinearHeap;
    uint32_t m_fgLinearInc = 0;
    // CAS over the generated upscale reuses m_upscaleRootSig + m_psoUpscaleSharp,
    // but needs its own heaps: it samples m_fgUpscaleStretch and writes
    // m_fgUpscaleSharp, which the source upscale's heaps are pinned to the
    // source's own textures.
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_fgUpscaleHeap;  // 2-slot SRV: [0]=linColor [1]=upStretch
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_fgUpscaleRtvHeap;// 2-slot RTV: [0]=upStretch [1]=upSharp

    // Interpolate-on black-flicker localization. With playback frame generation
    // on, each source frame is presented twice (generated midpoint, then the
    // source). A black midpoint strobes against the source and reads as the
    // reported flicker. This probe reads a tile of each stage of the generated
    // frame back to the CPU - island output, the upscale output (FSR 4 context
    // #2 + CAS) and the presented backbuffer - and logs which one is black, so
    // the root cause is machine-confirmed instead of eyeballed. Gated by
    // DLSS5_FG_BLACK_PROBE (0 off / 1 every 30th generated frame / 2 every
    // generated frame); DLSS5_FG_GEN_UPSCALE=0 forces the fallback for an
    // instant A/B.
    //
    // OFF by default, and it is a diagnostic that has to be asked for: the
    // strobe it was written for is closed and fixed, and every frame read back
    // to the CPU is a copy plus a bounded wait on a GPU that is also
    // converting the film. It was left on every generated frame while that was
    // being chased, which is not a default anyone should inherit. A run that
    // needs it sets DLSS5_FG_BLACK_PROBE=2.
    int m_fgProbeMode = 0;
    // The single gate for the retired #2 path: false keeps its context,
    // textures and dispatch out of the frame entirely. DLSS5_FG_GEN_UPSCALE no
    // longer toggles anything - there is no generated-frame upscale to disable.
    bool m_fgGenUpscaleAllowed = false;
    bool m_fgDiagRead = false;
    bool m_fgCadenceTrace = false;  // DLSS5_FG_CADENCE_TRACE: timing only, no readback
    int64_t m_fgCadenceLastPresentUs = 0;  // actual Present time of the previous half
    uint32_t m_fgProbeFrames = 0;    // generated frames seen by the probe gate
    uint32_t m_fgPresentTrace = 0;   // doubling presents whose index was traced
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_probeAllocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_probeList;
    Microsoft::WRL::ComPtr<ID3D12Fence> m_probeFence;
    uint64_t m_probeFenceValue = 0;
    HANDLE m_probeEvent = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_probeBackbuffer;  // tile, backbuffer format
    Microsoft::WRL::ComPtr<ID3D12Resource> m_probeSharp;       // tile, R16G16B16A16_FLOAT
    Microsoft::WRL::ComPtr<ID3D12Resource> m_probeIsland;      // tile, B8G8R8A8_UNORM
    // The generated half of the probed cadence pair, stashed for the verdict
    // the source probe prints once both halves are known.
    float m_probeGenMax = 0.0f;
    float m_probeGenMean = 0.0f;
    float m_probeSharpMaxLinear = 0.0f;   // the upscale leaves FP16 linear light
    float m_probeIslandMax = 0.0f;        // the island output is sRGB-encoded
    float m_probeIslandMean = 0.0f;       // ditto, mean: the luminance comparison
    bool m_probeGenSampled = false;
    bool m_probeSharpSampled = false;
    // EASU's four constant vectors (con0, con1) as float, computed from the
    // render and output sizes in CreateUpscalePresentResources.
    float m_easuCon[8] = {};
    // FSR's history is invalid wherever the source's is: a seek, a cut, a
    // switch, or the first frame. Latched from the frame's temporal reset and
    // consumed by the next upscale.
    bool m_upsResetPending = true;
    float m_upsFrameTimeMs = 16.6667f;
    // Playback frame generation as a feature rather than a debug view: each
    // source frame is presented twice - the generated midpoint between it and
    // its predecessor, then the frame itself - which is the cadence MPCVR-FSR-
    // FrameGen presents with. Off by default; the offline conversion remains
    // the shipped path for a converted file.
    bool m_playbackFrameGen = false;
    bool m_requestedTearing = false;
    bool m_followWindow = false;
    static inline std::atomic<uint64_t> s_instances{0};
    const uint64_t m_instance = ++s_instances;
    bool m_hdrAllowed = false;
    bool m_hdrOutput = false;       // the swapchain is R10G10B10A2 / ST 2084
    float m_sdrWhiteNits = 203.0f;
    bool m_nextSourcePq = false;    // consumed by the next RenderFrame
    bool m_framePq = false;         // the frame being recorded was a PQ one
    bool m_referencePq = false;     // m_reference is R10G10B10A2 PQ
    bool m_pqSourceInCopyDest = true;
    uint32_t m_backbufferW = 0, m_backbufferH = 0;
    bool m_allowTearing = false;
    bool m_recreateRequested = false;
    bool m_preserveSource = false;
    bool m_zeroMotionTest = false;
    UpscalingHistory m_upscalingHistory = kDefaultUpscalingHistory;
    // True when a caller asked for the capture readback ring at Initialize.
    bool m_captureOutput=false;
    // One-shot cast capture gate diagnosis (see EnqueueEvaluatedFrameCapture).
    bool m_castCaptureDiagLogged=false;
    uint64_t m_framesPresented = 0;
    DebugView m_debugView = DebugView::Final;
    ColorSettings m_colorSettings{};
    ComparisonSettings m_comparison{};
    bool m_lastDLSSUsed = false;
    // Whether the last recorded frame reset NGX's history for any reason, the feature
    // recreate included, which the identity does not carry.
    bool m_lastFrameTemporalReset = false;
    TemporalStability m_temporalStability = TemporalStability::Off;
    temporal_stability::History m_stabilityHistory{};
    bool m_gpuUnusable = false;
    d3d12_renderer_detail::FenceWaitResult m_lastFenceWaitResult =
        d3d12_renderer_detail::FenceWaitResult::Completed;
    DLSSBackend m_dlss;
    // After m_dlss, so it is destroyed first; the destructor shuts it down ahead of
    // m_dlss in any case, so the session DLSSBackend opened outlives the lease on it.
    VsrEngine m_vsr;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_vsrOutput;  // R8G8B8A8 UAV, VsrPolicy.h OutputSize
    uint32_t m_vsrOutputW = 0, m_vsrOutputH = 0;
    bool m_vsrOutputInUAV = true;
    // A new output size waits until the window stops changing (vsr_policy::SizeSettled).
    // While one waits the present is marked stale, so a paused player presents again
    // and the frame gets its VSR once the size has settled.
    vsr_policy::SizeSettle m_vsrSettle{};
    bool m_vsrSizeHeld = false;
    // Bumped by every reference copy; the VSR frame is made again only when this,
    // its size or its quality moved, so a paused split drag re-presents without it.
    uint64_t m_referenceSerial = 0;
    uint64_t m_vsrSerial = 0;
    vsr_policy::Quality m_vsrQuality = vsr_policy::kDefaultQuality;
    bool m_vsrShown = false;
    bool m_vsrValid = false;  // the last evaluate (m_vsrSerial, m_vsrQuality) succeeded
    // Which texture the kept frame was made from: 1 the reference, 2 the decoded frame.
    uint32_t m_vsrInputKind = 0;
    // Bumped by every decoded frame the upload writes, as m_referenceSerial is by a
    // reference copy: a paused re-present keeps the playback frame it made.
    uint64_t m_decodedSerial = 0;
    bool m_playbackVsrShown = false;
    // Consecutive refused evaluates. The kept-frame rule stops a refusal repeating
    // only while the input holds still, and playback moves it every frame, so a
    // driver that keeps refusing would be asked - and logged - sixty times a second.
    // Three in a row and neither playback nor a comparison asks again for this
    // renderer's life (EvaluateVsr).
    uint32_t m_vsrFailures = 0;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> m_vsrTimestampHeap;  // 2 per frame slot
    Microsoft::WRL::ComPtr<ID3D12Resource> m_vsrTimestampReadback;
    const uint64_t* m_vsrTimestampMapped = nullptr;
    bool m_vsrTimingPending[FrameCount]{};
    double m_lastVsrGpuMs = 0.0;
    // Running totals the log reports every 300 timed evaluations and on teardown.
    uint64_t m_vsrTimed = 0;
    double m_vsrTimedSum = 0.0, m_vsrTimedMin = 0.0, m_vsrTimedMax = 0.0;
    // Renderers this process has kept alive after a drain that did not complete;
    // see D3D12RendererDeleter. Process-wide because the limit is on the process.
    static std::atomic<uint32_t> s_retainedRenderers;

    friend struct D3D12RendererTestAccess;
    // Null in every production renderer; see D3D12RendererTestHooks.
    std::unique_ptr<D3D12RendererTestHooks> m_testHooks;
};
