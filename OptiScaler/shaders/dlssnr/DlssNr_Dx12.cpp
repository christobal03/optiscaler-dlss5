#include "pch.h"

#include <set>
#include <fstream>
#include <map>

#include <dlssnr/DlssNr.h>


#include <dlssnr/DlssNr_Capture.h>
#include <dlssnr/DlssNr_Proxy.h>
#include <dlssnr/DlssNr_ExposureScan.h>

#include "DlssNr_Dx12.h"
#include "DlssNr_EditCache_Dx12.h"
#include "DlssNr_Shot_Dx12.h"

#include <Config.h>
#include <State.h>
#include <Util.h>

#include <proxies/Nvngx_Proxy.h>
#include <hooks/D3D12_Hooks.h>
#include <gpu_time/GpuTime_Dx12.h>
#include <hudfix/Hudfix_Dx12.h>

#include <mutex>
#include <algorithm>
#include <cstring>
#include <ctime>
#include <format>
#include "precompile/DlssNr_Shader.h"
#include "../output_scaling/OS_Dx12.h"
#include "DlssNr_Periphery_Dx12.h"
#include "DlssNr_Outline_Dx12.h"
#include "DlssNr_Effects.h"
#include "DlssNr_Spread_Dx12.h"
#include "DlssNr_FarDepth_Dx12.h"
#include "DlssNr_Small_Dx12.h"
#include "DlssNr_Steady_Dx12.h"
#include "DlssNr_Hold_Dx12.h"
#include "DlssNr_Skin_Dx12.h"
#include <dlssnr/DlssNr_Weights.h>
#include <dlssnr/DlssNr_ModelFile.h>
#include <dlssnr/DlssNr_Others.h>
#include "DlssNr_DepthSense_Dx12.h"
#include "DlssNr_Film_Dx12.h"
#include "DlssNr_Replay_Dx12.h"
#include "DlssNr_Lab_Dx12.h"
#include <dlssnr/DlssNr_Choose.h>
#include <shaders/watch/Watch_Dx12.h>
#include <dlssnr/DlssNr_StyleQuest.h>
#include "DlssNr_Steps_Dx12.h"
#include <dlssnr/DlssNr_Upright.h>
#include <dlssnr/DlssNr_Views.h>
#include <dlssnr/DlssNr_Exposure.h>
#include <imgui/ImGuiNotify.hpp>
#include "DlssNr_Turn_Dx12.h"
#include "DlssNr_Fill_Dx12.h"
#include <atomic>
#include <dlssnr/DlssNr_GpuLoad.h>
#include <dlssnr/DlssNr_SideReader.h>
#include <dlssnr/DlssNr_Smooth.h>
#include <dlssnr/DlssNr_SmoothHook.h>
#include <dwmapi.h>
#include <menu/menu_overlay_base.h>
#include <menu/Language.h>
#include <dlssnr/DlssNr_Journal.h>
#include <dlssnr/DlssNr_GpuTrace.h>
#include <dlssnr/DlssNr_Made.h>
#include <dlssnr/DlssNr_Sizes.h>
#include <dlssnr/NrPassBorrow.h>

namespace
{
// What our own code was at when it held the game's thread: the longest part of a frame, and how much of it the thread
// really worked. The rest of the time it waited, for the driver, for memory or for its turn on the processor.
struct OurParts
{
    const char* name = nullptr;
    double since = 0.0;
    unsigned long long cycles = 0, stamp = 0;

    const char* longest = nullptr;
    double ms = 0.0;
    double worked = 0.0; // of 1

    // The game's thread only.
    void Next(const char* next, double now)
    {
        unsigned long long spent = 0;
        QueryThreadCycleTime(GetCurrentThread(), &spent);
        const unsigned long long at = __rdtsc();

        if (const double took = (now - since) * 1000.0; name != nullptr && took > ms)
            longest = name, ms = took, worked = at > stamp ? std::clamp((double) (spent - cycles) / (double) (at - stamp), 0.0, 1.0) : 1.0;

        name = next, since = now, cycles = spent, stamp = at;
    }

    void Forget() { longest = nullptr, ms = worked = 0.0; }
};

// How long a call of ours keeps the game's thread, calls within it left out.
struct OurTime
{
    static inline thread_local int depth = 0;
    double from = 0.0;

    OurTime();
    ~OurTime();
};

void OurPart(const char* name);

// NGX result codes, by name.
//
// A user's log recently read "init 0x-452FFFFF", which is an int formatted as hex and is
// undiagnosable by anyone. It was 0xBAD00001, FeatureNotSupported -- a complete answer, printed as
// noise. Names cost nothing and turn a bug report into a diagnosis.
const char* NgxResultName(unsigned int r)
{
    switch (r)
    {
    case 0x1: return "Success";
    case 0xBAD00001: return "FAIL_FeatureNotSupported";
    case 0xBAD00002: return "FAIL_PlatformError";
    case 0xBAD00003: return "FAIL_FeatureAlreadyExists";
    case 0xBAD00004: return "FAIL_FeatureNotFound";
    case 0xBAD00005: return "FAIL_InvalidParameter";
    case 0xBAD00006: return "FAIL_ScratchBufferTooSmall";
    case 0xBAD00007: return "FAIL_NotInitialized";
    case 0xBAD00008: return "FAIL_UnsupportedInputFormat";
    case 0xBAD00009: return "FAIL_RWFlagMissing";
    case 0xBAD0000A: return "FAIL_MissingInput";
    case 0xBAD0000B: return "FAIL_UnableToInitializeFeature";
    case 0xBAD0000C: return "FAIL_OutOfDate";
    case 0xBAD0000D: return "FAIL_OutOfGPUMemory";
    case 0xBAD0000E: return "FAIL_UnsupportedFormat";
    case 0xBAD0000F: return "FAIL_UnableToWriteToAppDataPath";
    case 0xBAD00010: return "FAIL_UnsupportedParameter";
    case 0xBAD00011: return "FAIL_Denied";
    case 0xBAD00012: return "FAIL_NotImplemented";
    default: return "unknown";
    }
}

// Does the driver's own nvngx.dll dispatch Neural Rendering?
//
// The trick is that correct parameters are not needed to find out, because the KIND of failure is
// the answer. A dispatcher that has never heard of feature 18 rejects it before looking at anything:
//
//   FeatureNotFound / FeatureNotSupported / NotImplemented -- the driver does not route it, and the
//       forwarder is necessary rather than merely tolerated.
//   MissingInput / InvalidParameter / UnsupportedParameter -- the driver DOES route it. It reached
//       the feature, which then complained about the arguments. That is the win: it means the whole
//       forwarder, and the per-game copy of the model, can go.
//   Success -- better still, though not expected from an empty parameter block.
//
// Once per session, and only when asked for.
void ProbeProxyDispatch(ID3D12GraphicsCommandList* cmdList)
{
    static bool done = false;

    if (done)
        return;

    done = true;

    if (!NVNGXProxy::IsDx12Inited())
    {
        LOG_INFO("DLSS-NR proxy probe: the driver's nvngx is not initialised here, nothing to ask");
        return;
    }

    const auto allocate = NVNGXProxy::D3D12_AllocateParameters();
    const auto destroy = NVNGXProxy::D3D12_DestroyParameters();
    const auto create = NVNGXProxy::D3D12_CreateFeature();
    const auto release = NVNGXProxy::D3D12_ReleaseFeature();

    if (allocate == nullptr || create == nullptr)
    {
        LOG_INFO("DLSS-NR proxy probe: the driver's nvngx does not export what the probe needs");
        return;
    }

    NVSDK_NGX_Parameter* params = nullptr;

    if (allocate(&params) != NVSDK_NGX_Result_Success || params == nullptr)
    {
        LOG_INFO("DLSS-NR proxy probe: could not allocate a parameter block");
        return;
    }

    // Feature 18, and a feature that certainly does not exist, asked the same way.
    //
    // A single result cannot answer this. "UnableToInitializeFeature" for 18 looks like the
    // dispatcher having found the feature and failed to start it on an empty parameter block -- but
    // it might equally be what this dispatcher says about anything it cannot set up. The control
    // settles it: if a nonsense id comes back differently, the difference is knowledge of feature
    // 18. If both come back the same, the first result meant nothing.
    NVSDK_NGX_Handle* handle = nullptr;
    const auto result = (unsigned int) create(cmdList, (NVSDK_NGX_Feature) 18, params, &handle);

    if (handle != nullptr && release != nullptr)
        release(handle);

    NVSDK_NGX_Handle* controlHandle = nullptr;
    const auto control =
        (unsigned int) create(cmdList, (NVSDK_NGX_Feature) 200, params, &controlHandle);

    if (controlHandle != nullptr && release != nullptr)
        release(controlHandle);

    LOG_INFO("DLSS-NR proxy probe: feature 18 -> 0x{:X} ({}), control feature 200 -> 0x{:X} ({})",
             result, NgxResultName(result), control, NgxResultName(control));

    const bool rejectedOutright =
        result == 0xBAD00004 || result == 0xBAD00001 || result == 0xBAD00012;

    if (result == control)
        LOG_INFO("DLSS-NR proxy probe: both answers identical, so this says nothing about feature 18 "
                 "-- the driver treats it exactly as it treats a feature that does not exist");
    else if (rejectedOutright)
        LOG_INFO("DLSS-NR proxy probe: feature 18 is rejected outright -- the driver does not route "
                 "it and the forwarder is required");
    else
        LOG_INFO("DLSS-NR proxy probe: feature 18 answers differently from a nonexistent one, so the "
                 "driver knows it -- the forwarder and the per-game model copy could both go");

    if (destroy != nullptr)
        destroy(params);
}

// Everything the model is reached through. The snippet refuses callers whose module path does not
// contain "nvngx.dll", so the calls are made from a small library named for exactly that reason and
// shipped beside OptiScaler; see nvngx.dll_dlssnr.dll.
using PFN_NrCreate = void*(__cdecl*) (const wchar_t*, const wchar_t*, ID3D12Device*,
                                      ID3D12GraphicsCommandList*, void*, unsigned int, unsigned int, int,
                                      float, int, float, float, float, int, int);
using PFN_NrEvaluate = int(__cdecl*) (ID3D12GraphicsCommandList*, void*, void*, ID3D12Resource*,
                                      ID3D12Resource*, ID3D12Resource*, ID3D12Resource*, unsigned int,
                                      unsigned int, unsigned int, unsigned int, int, int, float, int,
                                      float, float, float, int, float, float);
using PFN_NrEvaluateRect = int(__cdecl*) (ID3D12GraphicsCommandList*, void*, void*, ID3D12Resource*,
                                          ID3D12Resource*, ID3D12Resource*, ID3D12Resource*, unsigned int,
                                          unsigned int, unsigned int, unsigned int, int, int, float, int, float,
                                          float, float, int, float, float, unsigned int, unsigned int,
                                          unsigned int, unsigned int, unsigned int, unsigned int);
using PFN_NrRelease = void(__cdecl*) (void*);
using PFN_NrSetExtras = void(__cdecl*) (void*, float, ID3D12Resource*, ID3D12Resource*, ID3D12Resource*,
                                        unsigned int, unsigned int, unsigned int, unsigned int);
using PFN_NrSetFloatSlot = void(__cdecl*) (int);
using PFN_NrProbeFloat = void(__cdecl*) (void*, const char*, float, int);

// One per back buffer, so an allocator is never reset while its frame is still in flight.

// The most passes the model may be run in on one frame (DlssNrPasses), each on a feature of its own.
constexpr unsigned int kMaxPasses = 30;

struct NrState
{
    HMODULE forwarder = nullptr;
    PFN_NrCreate create = nullptr;
    PFN_NrEvaluate evaluate = nullptr;
    PFN_NrEvaluateRect evaluateRect = nullptr; // tile probe only; absent from older forwarders
    PFN_NrRelease release = nullptr;
    PFN_NrSetExtras setExtras = nullptr;
    PFN_NrSetFloatSlot setFloatSlot = nullptr;
    PFN_NrProbeFloat probeFloat = nullptr;
    bool floatSlotKnown = false;

    // The scaling-ratio probe, resolved alongside the other forwarder entry points.
    int (*queryRatio)(const wchar_t*, void*, unsigned int, float*) = nullptr;
    const int* lastRatioStage = nullptr;
    int* lastInit = nullptr;
    int* lastCreate = nullptr;

    NVSDK_NGX_Parameter* capabilityParams = nullptr;
    void* feature = nullptr;

    // CacheAsync: the feature was built on our compute queue, and is evaluated there and nowhere else.
    bool featureOnCompute = false;

    // A feature per extra pass, each with its own temporal history.
    //
    // One feature run three times in a frame is told three frames passed with nothing moving between
    // them, so its history fights every pass after the first -- which is what "loses detail on later
    // passes" was. Separate features each see one frame per frame, which is the contract they were
    // built for.
    //
    // It is also the only reading that fits the one clue we have about how this is done elsewhere:
    // that implementation's memory grows with the pass count, and reusing a single feature cannot do
    // that. A feature apiece can, because each carries its own history.
    //
    // Indexed by pass, so [0] is unused and the first extra pass is [1]. Wasting one pointer keeps
    // every index here equal to the pass number it belongs to.
    void* passFeature[kMaxPasses] = {};

    // The first pass at two thirds of the size, when it runs ahead of the others: a feature, a picture and an answer of its
    // own. Whichever of the two ran last knows what came before; the other one starts again.
    void* firstSmall = nullptr;
    // With the first pass on a model of its own, feature would be there for nothing: it is the second pass then, instead of one more
    // (0.4 GB in 1440p). See ModelOf.
    bool mainSecond = false;
    int mainWas = 0; // which pass it ran as the last time: what it remembers is of that one
    ID3D12Resource* firstSmallIn = nullptr;
    ID3D12Resource* firstSmallOut = nullptr;
    unsigned int firstSmallSize[2] {};

    // What each of them was made for. It works at anything smaller as well (DlssNr_Sizes.h).
    DlssNrSizes::Size madeFor, passMadeFor[kMaxPasses], firstMadeFor;
    double resizedAt = -1.0; // when it was last given another size as it is; below 0: it works at its own
    bool resizedPass = false; // the last pass has yet to run at the new size, and has nothing else against it

    // What it works at: as it is set, or as it was while another size is being made ready.
    struct Shape
    {
        float scale = 1.0f;
        DlssNrSizes::Size work, model;
        bool periphery = false;
        DlssNrPeriphery_Dx12::Setup setup {};

        bool Alike(const Shape& o) const
        {
            return work == o.work && model == o.model && periphery == o.periphery &&
                   (!periphery || (setup.zoneX == o.setup.zoneX && setup.zoneY == o.setup.zoneY && setup.centerX == o.setup.centerX &&
                                   setup.centerY == o.setup.centerY && setup.workX == o.setup.workX && setup.workY == o.setup.workY));
        }
    } shape;
    bool firstWasSmall = false;

    // Multi-pass: each extra pass's first evaluate resets its history, and the copy of the previous
    // pass's answer the next pass reads (the model cannot read and write one resource).
    bool passReset[kMaxPasses] = {};

    // The style each extra pass was built with: a pass whose style is changed is rebuilt, alone.
    uint32_t passStyle[kMaxPasses] = {};
    ID3D12Resource* passIn = nullptr;
    unsigned int passesRun = 1;

    // The model cannot read and write one resource, so the frame is staged through these.
    ID3D12Resource* colorCopy = nullptr;
    ID3D12Resource* output = nullptr;

    // The frame as the upscaler wrote it. The resolve adds the model's edit to this rather than
    // reconstructing it by inverting the tone curve, which is what turned every light in the frame into
    // a string of coloured cells.
    ID3D12Resource* hdrCopy = nullptr;

    // RegionMask: the edited frame, copied so the mask can read it while it writes the output. Only made
    // while the mask is on.
    ID3D12Resource* maskEdited = nullptr;

    // Clean outlines: a later pass's answer, copied so it can be read while it is written. Only made with several passes.
    ID3D12Resource* passMix = nullptr;

    // The frame shrunk for the model, when it is working below full resolution.
    ID3D12Resource* colorSmall = nullptr;

    // Supersampling (working scale > 1): the Output Scaling upsampler used to enlarge the proxy to the
    // model's larger-than-native working size with a real filter instead of the box minifier. Created
    // lazily on the first super-native frame, released in Shutdown; sizes from the resources each call,
    // so a resolution change needs no rebuild.
    OS_Dx12* superUp = nullptr;

    // Supersampling down-leg: the native-sized buffer the Nx model answer is averaged into, and the
    // downscaler that does it. With superUp this lands the super-native answer at native for a 1:1
    // composite (no aliased minify). nrScaler is the filter both were built with, so a changed
    // DlssNrScalingDownscaler rebuilds them.
    ID3D12Resource* outputNative = nullptr;
    OS_Dx12* superDown = nullptr;
    Scaler nrScaler = Scaler::Count;

    // Frame hold (design/frame-hold.md): a persistent copy of the output taken on hold-on and restored
    // over the live output before the encode reads it while held, so a setting change re-renders the
    // same frame. heldWhitePoint is the snapshot used while held -- measurement is suspended.
    ID3D12Resource* heldColor = nullptr;
    bool heldActive = false;
    unsigned int heldWidth = 0;
    unsigned int heldHeight = 0;
    DXGI_FORMAT heldFormat = DXGI_FORMAT_UNKNOWN;
    float heldWhitePoint = 1.0f;

    unsigned int workWidth = 0;
    unsigned int workHeight = 0;

    // The white point meter.
    //
    // A 64x64 grid of tile luminances, copied to a readback buffer and looked at a few frames later.
    // Four buffers deep rather than one: the copy is recorded into the game's own command list and
    // there is no fence here to wait on, so the only thing making a read safe is that the frame it
    // came from is long retired. Three frames of distance is what the meter this replaces used.
    //
    // A stale read costs a slightly wrong float that the average below absorbs. A read of a buffer
    // still being written would cost the same, which is why the value is smoothed rather than used
    // raw.
    ID3D12Resource* meter = nullptr;
    ID3D12Resource* meterReadback[4] = {};

    // The calibration grid: what scale the game's buffer is on, measured from the untouched copy.
    // Its own surface and ring rather than sharing the meter's, because the two run at different
    // sizes -- the meter fetches one texel and this reads the whole frame.
    ID3D12Resource* calib = nullptr;
    ID3D12Resource* calibReadback[4] = {};
    unsigned long long calibFrames = 0;

    // The last few answers, so the menu can say how settled the number is. A suggestion taken during
    // a fade or a loading screen is worth less than one taken while standing still, and the spread
    // across recent frames is what tells them apart.
    static constexpr unsigned int kCalibHistory = 32;
    float calibHistory[kCalibHistory] = {};
    unsigned int calibCount = 0;
    float calibSuggestion = 0.0f;
    float calibSteadiness = 0.0f;
    bool calibUsable = false;
    const char* calibWhy = "measuring...";
    bool calibPassthrough = false;

    // Whether the frame that filled each readback slot actually had an exposure texture bound.
    //
    // The meter writes tile 0 from whatever sits in the exposure slot, and DispatchPass substitutes
    // the source picture when nothing is bound -- so without this the "exposure" read back is the red
    // channel of the frame's top-left pixel. In Cyberpunk, which supplies no exposure texture, that
    // pixel is scene content: it moved by up to 272x between consecutive frames and drove the white
    // point from 0.18 to 74. That is the whole frame flashing in luminance.
    //
    // The grid is read three frames after it is written, so the flag has to travel with the slot
    // rather than being asked of the current frame.
    bool meterExposureValid[4] = {};
    unsigned int meterSlot = 0;
    unsigned long long meterFrames = 0;

    // The automatic white point (source 3): the scene's average luminance, measured on the frame as the
    // upscaler wrote it -- before this pass touches it, so nothing it writes can feed back into what it
    // measures -- and smoothed in log space. A fixed paper white cannot serve a bright exterior and a
    // dark interior at once: high enough for the first, it shows the model a black picture in the
    // second, and the model answers a black picture with speckle that pops on and off.
    bool autoWhiteValid = false;
    float autoWhiteLog = 0.0f;      // log2 of the smoothed white point
    float autoWhiteMeasured = 0.0f; // the last raw reading, for the menu
    LARGE_INTEGER autoWhiteLast {};
    bool autoWhiteSnap = true;

    // How long the scene has read far darker than the value in use: a fade, a loading screen, a menu --
    // or a genuinely dark place, if it lasts.
    double autoWhiteDarkFor = 0.0;

    // Whether the setting was on last frame, so the off->on edge can be caught.
    //
    // Deliberately the SETTING and not `wantExposure`: the texture itself comes and goes between
    // frames and holding the last good value across those gaps is the whole point of the field below.
    // Only the user turning the option back on means "anything held is from an unknown time ago".
    bool exposureSettingWasOn = false;

    // The game's exposure, as last read back, and the pre-exposure that goes with it. Held rather
    // than defaulted: the texture comes and goes between frames and a fallback to 1.0 on the gaps
    // would be a flicker source.
    float gameExposure = 0.0f;
    float gamePreExposure = 1.0f;

    // Whether the game's exposure can be believed at all. Some games hand DLSS a texture under that name
    // that is not a stable exposure: Control's moved from 0.00025 to 116 within seconds, which put the
    // white point at the 0.01 floor one moment and the 4096 ceiling the next. The model was then shown
    // a black frame, then a blown one, and answered with black patches popping on and off. Once seen, it
    // is latched for the session and the measured white point, or the paper white slider, takes over.
    DlssNrExposure::Belief exposure;

    // What the game OFFERS, as opposed to what has been read. Recorded from the parameter block every
    // frame whether or not the setting is on, and deliberately so: the menu has to be able to answer
    // "would this do anything here?" before the user turns it on, and reading a pointer for null costs
    // nothing. Whether it was ever offered is kept separately from whether it was offered this frame,
    // because games drop it on transitions -- GTA V dropped it three times in one session -- and one
    // absent frame is not the same answer as never.
    bool exposureOfferedNow = false;
    bool exposureEverOffered = false;
    unsigned long long exposureFrames = 0;

    // Cloned unconditionally when running at present, and only for typeless formats otherwise.
    ID3D12Resource* depthClone = nullptr;
    ID3D12Resource* motionClone = nullptr;

    // The constant-depth probe's surface. Separate from depthClone on purpose: it is defined by
    // never having been written, and sharing a surface with a mode that writes would destroy that.
    ID3D12Resource* depthConstant = nullptr;

    unsigned int width = 0;
    unsigned int height = 0;
    bool reset = true;

    // Dimensions of the guides as the upscaler handed them over, kept for the present path, which runs
    // long after that call has returned.
    unsigned int guideWidth = 0;
    unsigned int guideHeight = 0;

    // How the game encodes its guides, as the game itself reports it. Captured with the guides, since
    // the finished-frame path runs long after the upscaler's call has returned.
    bool guideDepthInverted = false;
    float guideMvScaleX = 1.0f;
    float guideMvScaleY = 1.0f;

    // The values the live feature was created with, and when a difference from them was first seen.
    unsigned int builtPreset = 0;
    float builtIntensity = 0.0f;
    unsigned int builtStyle = 0;
    float builtLocalStructure = 0.0f;
    float builtLocalTone = 0.0f;
    float builtSkinStructure = 0.0f;
    bool builtAutoMask = false;
    unsigned long long settledAt = 0;

    // Once something fails there is no recovering it mid-session, and retrying every frame turns a
    // failure into a crash. It stays off and says why.
    bool failed = false;
    const char* reason = "";
};

NrState g_nr;
std::unique_ptr<DlssNr_Dx12> g_compose;

// Why it stopped, said on the screen as well: nobody has the menu open when it happens. What was missing may be there again in
// a moment -- video memory, most often -- so some of them are tried again, a few times, further and further apart.
double RecordClock();

// A later pass that could not be built: tried on every frame, it stopped the game each time. Now and then is enough.
int g_passFails = 0;
double g_passRetryAt = 0.0;

int g_stops = 0;
bool g_stopAgain = false;
double g_stoppedAt = 0.0;

void StopHere(const char* reason, bool again)
{
    g_nr.failed = true;
    g_nr.reason = reason;
    g_stopAgain = again && g_stops < 4;
    g_stoppedAt = RecordClock();
    LOG_ERROR("DLSS-NR unavailable: {}{}", reason, g_stopAgain ? " (it will be tried again)" : "");

    if (++g_stops == 1 || !g_stopAgain)
    {
        ImGuiToast toast { ImGuiToastType::Warning, 15000 };
        toast.setTitle("%s", Lang::T(g_stopAgain ? "DLSS 5 is off for a moment" : "DLSS 5 is off"));
        toast.setContent("%s", Lang::T(reason));
        ImGui::InsertNotification(toast);
    }
}

// True: still stopped.
bool Stopped()
{
    if (!g_nr.failed)
    {
        if (g_stops > 0 && RecordClock() > g_stoppedAt + 300.0)
            g_stops = 0;

        return false;
    }

    if (!g_stopAgain || RecordClock() < g_stoppedAt + 5.0 * g_stops)
        return true;

    LOG_INFO("DLSS-NR: tried again after \"{}\"", g_nr.reason);
    g_nr.failed = false;
    g_nr.reason = "";
    g_nr.reset = true;
    return false;
}

// The temporal edit cache, and the joint bilateral upsampler that shares its shader. Created on first
// use only -- with both options off nothing of it exists.
std::unique_ptr<DlssNrEditCache_Dx12> g_cache;
std::unique_ptr<DlssNrOutline_Dx12> g_outline;
std::unique_ptr<DlssNrFarDepth_Dx12> g_farDepth;
std::unique_ptr<DlssNrSteady_Dx12> g_steady;

// All of it on a smaller copy of the frame (DlssNr_Small_Dx12.h).
struct SmallState
{
    std::unique_ptr<DlssNrSmall_Dx12> shader;
    ID3D12Resource* tex = nullptr;    // the copy the pass works on
    ID3D12Resource* before = nullptr; // the same, as it was
    ID3D12Resource* whole = nullptr;  // the frame as it was
    ID3D12Resource* target = nullptr; // what this frame's goes on, in its usual state; null: not on this one
    float part = 1.0f;                // of the picture, 1: all of it
    float dark = 0.002f;
    DlssNrSizes::Size full;
};
SmallState g_small;
std::shared_ptr<DlssNrPeriphery_Dx12> g_periphery;
unsigned long long g_steadyAt = 0; // the frame it last ran on
std::unique_ptr<DlssNrHold_Dx12> g_hold;
unsigned long long g_holdAt = 0;
std::unique_ptr<DlssNrSkin_Dx12> g_skin;
bool g_skinOn = false;            // on this frame
unsigned int g_skinFrame = 0;
unsigned long long g_skinAt = 0;  // the last one it was laid on
std::atomic<int> g_skinSays { 0 }; // SkinState of DlssNrFeature_Dx12.h
DlssNrSkinRead::Reader g_skinReader;
bool g_skinMadeOver = false;  // NVIDIA's file, made over for other cards
bool g_skinNotKnown = false;  // and the network of it that is not known
int g_skinFrom = 0; // the pass it is read in: the first, or the next one where that is of a size that cannot be read

// Around the model's run: what it knows of the skin is read on the way.
struct SkinTap
{
    ID3D12GraphicsCommandList* list;
    int pass;
    unsigned int w, h;
    bool ours, on;

    SkinTap(ID3D12GraphicsCommandList* onList, int ofPass, unsigned int width, unsigned int height, bool onOurs = false)
        : list(onList), pass(ofPass), w(width), h(height), ours(onOurs), on(ofPass <= g_skinFrom && g_skinOn && g_skin != nullptr && g_skin->Ready())
    {
        if (!on)
            return;

        NrPassBorrow::Tap(&Look, this);
    }

    static void Look(void* user, ID3D12GraphicsCommandList* at, const NrPassBorrow::Seen& seen)
    {
        const auto& me = *(const SkinTap*) user;
        DlssNrSkinRead::Found found;

        if (!g_skinReader.Before(seen.name, seen.params, seen.size, seen.grid, seen.launched, found, Config::Instance()->DlssNrSkinDump.value_or_default()))
        {
            static bool not_ = false;

            if (!not_ && (g_skinReader.Odd() || g_skinReader.Uneven()))
                not_ = true, LOG_INFO("DLSS-NR: the skin cannot be read in the model here ({}, {}x{}, {})", g_skinReader.Uneven() ? "its size" : "not as it is known", me.w, me.h, seen.name);

            return;
        }

        if (found.uneven)
            return g_skin->Read(at, found, me.w, me.h, g_skinFrame, me.ours);

        // The large network of those was never looked at.
        g_skinNotKnown = g_skinMadeOver && found.net == 0 && !Config::Instance()->DlssNrSkinDump.value_or_default();

        if (g_skinNotKnown)
            return;

        g_skinFrom = me.pass;
        static bool said = false;
        static int last = 0;

        if (me.pass != last)
            LOG_INFO("DLSS-NR: the skin is read in pass {} now, {}x{}", me.pass + 1, me.w, me.h);

        last = me.pass;

        if (!said)
            LOG_INFO("DLSS-NR: the skin is read in the model: {} x {} places, {} byte(s), the {} network, {}x{}, pass {}", found.cols, found.rows, found.bytes,
                     found.net == 0 ? "large" : "small", me.w, me.h, me.pass + 1);

        said = true;
        g_skin->Read(at, found, me.w, me.h, g_skinFrame, me.ours, g_skinMadeOver);
    }

    ~SkinTap()
    {
        if (!on)
            return;

        NrPassBorrow::Tap(nullptr, nullptr);

        if (g_skinReader.Uneven() && pass == g_skinFrom && pass < 2)
            g_skinFrom = pass + 1;

        // The stand-in for the model of our own tests has no kernels: a memory of nothing but zeros is read, which is a little skin everywhere.
        static const bool test = getenv("DLSSNR_TEST_SKIN") != nullptr;
        static ID3D12Resource* zeros = nullptr;
        static ID3D12Device* of = nullptr;
        ID3D12Device* device = nullptr;

        if (!test || FAILED(list->GetDevice(IID_PPV_ARGS(&device))))
            return;

        DlssNrSkinRead::Found found;
        found.cols = (w + 63) / 64 * 4, found.rows = (h + 127) / 128 * 8, found.bytes = 2, found.net = 1;

        if (of != device)
        {
            D3D12_HEAP_PROPERTIES heap {};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d {};
            d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            d.Width = 65536ull * 512;
            d.Height = d.DepthOrArraySize = d.MipLevels = 1;
            d.SampleDesc.Count = 1;
            d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            zeros = nullptr, of = device;
            device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&zeros));
        }

        if (zeros != nullptr)
            found.tensor = zeros->GetGPUVirtualAddress(), g_skin->Read(list, found, w, h, g_skinFrame, ours);

        device->Release();
    }

    SkinTap(const SkinTap&) = delete;
    SkinTap& operator=(const SkinTap&) = delete;
};
unsigned long long g_ourReset = 0, g_ourPaced = 0; // the frames a history began anew, and another Speed was set
std::unique_ptr<DlssNrDepthSense_Dx12> g_depthSense; // which way the depth really runs
DlssNrDepth::Judge g_depthJudge;
std::unique_ptr<DlssNrTurn_Dx12> g_turn;
std::unique_ptr<DlssNrFill_Dx12> g_fill;
std::atomic<unsigned int> g_guideSizes[4]; // depth and motion, width and height, for the report
unsigned long long g_turnAt = 0; // the last frame (g_farFrame) it was measured on
bool g_turnRan = false;          // the model ran on that frame
unsigned long long g_farFrame = 0; // frames this pass is reached on
unsigned long long g_farAt = 0;    // the last one it was made on

// Spread passes (DlssNr_Spread_Dx12.h). The clock counts the frames this pass is reached on.
std::unique_ptr<DlssNrSpread_Dx12> g_spread;
std::unique_ptr<DlssNrListen_Dx12> g_listen; // Follow the first pass
unsigned long long g_spreadClock = 0;
unsigned long long g_spreadKeptAt = 0;   // frame whose passes ahead are kept
unsigned int g_spreadKeptPasses = 0;     // how many passes are in what is kept
unsigned long long g_spreadSecondAt = 0; // last frame the last pass ran on its own
unsigned long long g_spreadChainAt = 0;  // last frame followed by the first pass's motion
bool g_spreadAhead = false;              // the first pass last ran ahead, not together with the second
bool g_spreadBroken = false;             // could not be set up: both passes run together

// CacheAsync: the model on a compute queue of our own, in parallel with the game's frame. See AsyncLaunch for
// the frame-by-frame flow. Nothing of it exists until it is switched on.
struct AsyncState
{
    static constexpr unsigned int kAllocators = 3;
    static constexpr unsigned int kStampSlots = 4;

    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc[kAllocators] = {};
    UINT64 allocDone[kAllocators] = {}; // the run after which each allocator is free again
    unsigned int allocCur = 0;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* inputsReady = nullptr; // signalled on the game's queue after the launch frame
    ID3D12Fence* modelDone = nullptr;   // signalled on ours after the model
    UINT64 inputsValue = 0;
    UINT64 doneValue = 0;
    ID3D12CommandQueue* gameQueue = nullptr;

    ID3D12Resource* output = nullptr;   // the model's answer, at the working size
    ID3D12Resource* depth = nullptr;    // the launch frame's guides, as the model and the landing read them
    ID3D12Resource* motion = nullptr;
    ID3D12Resource* keep = nullptr;     // the cache's untouched frame, while hdrCopy holds the launch frame
    ID3D12Resource* composed = nullptr; // the launch frame composed with the answer, at the landing

    // The run in flight: 0 none, 1 recorded (sent to our queue at the next frame), 2 on our queue.
    int phase = 0;
    unsigned long long launchFrame = 0;
    UINT64 job = 0;
    bool held = false;                   // the launch frame's proxy and frame kept readable until the landing
    ID3D12Resource* heldInput = nullptr; // what the model reads: colorSmall, or colorCopy at full size
    bool reduced = false;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    unsigned int width = 0;
    unsigned int height = 0;
    unsigned int workW = 0;
    unsigned int workH = 0;
    float whitePoint = 1.0f;

    // The model's time on our queue.
    ID3D12QueryHeap* stamps = nullptr;
    ID3D12Resource* stampsBack = nullptr;
    UINT64 stampJob[kStampSlots] = {};
    unsigned int stampSlot = 0;
    double modelMs = 0.0;

    unsigned long long launches = 0;
    unsigned long long landed = 0;
    bool active = false;  // on this frame
    bool broken = false;  // something refused: the model runs in step for the rest of the session
    const char* why = ""; // why it is not running, when it is asked for
};

AsyncState g_async;

// A run launched on frame N lands on N + 2: the model runs alongside N + 1.
constexpr unsigned long long kAsyncLatency = 2;

// The pass's cost on a landing frame, for the GPU budget.
double g_costLand = 0.0;

// The pass's cost averaged over frames, because with the cache on consecutive frames cost very
// different amounts and the last reading alone says little.
double g_avgGpuTime = 0.0;

// The pass's cost by kind of frame, for the edit cache's GPU budget: a frame the model ran on under the
// cache (1) and a cached frame (2); 0 is a frame without the cache. The pass timer reads a frame two
// starts late from a ring of three, so the kind travels with its slot.
double g_costRefresh = 0.0;
double g_costCached = 0.0;
unsigned long long g_costCachedAt = 0; // the frame it was last measured on
double g_costFirst = 0.0;  // Spread passes: a frame with the first pass
double g_costSecond = 0.0; // one with the last
double g_costMiddle = 0.0; // and, of three, one with the middle one
// Passes cut in two: the frames with the other half, of the first, the last and the middle pass (g_frameKind 7, 8, 9).
double g_costHalf[3] {};
int g_frameKind = 0;

// What the pass runs as right now. The saved settings, unless the comparison key or the benchmark says
// otherwise for the moment; neither ever writes a setting, so nothing of this can end up in the ini.
//   0 your settings, 1 as OptiScaler ships it (the model every frame, full size, after the upscaler),
//   2 off, 3 your settings at the other placement (the benchmark's last phase: before the upscaler if
//   yours run after it, after it if yours run before)
int g_userCompare = 0;
int g_benchCompare = -1;
constexpr int kCompareOtherPlacement = 3;

int ActiveCompare() { return g_benchCompare >= 0 ? g_benchCompare : g_userCompare; }

bool EffEnabled(const Config& cfg)
{
    const int m = ActiveCompare();

    if (m == 2)
        return false;

    return m == 1 || m == kCompareOtherPlacement || cfg.DlssNrEnabled.value_or_default();
}

bool EffPreSr(const Config& cfg)
{
    const int m = ActiveCompare();
    const bool saved = cfg.DlssNrPreSr.value_or_default();
    return m != 1 && (m == kCompareOtherPlacement ? !saved : saved);
}

// Safe start: the edit cache waits until the model has run steadily for a few seconds (SafeStartTick).
bool g_cacheHeld = false;
std::atomic<bool> g_gameChanged = false; // the game made or let go a DLSS feature of its own
std::atomic<bool> g_gameMade = false;    // it made one: the first frames after a loading
std::atomic<bool> g_gameRemade = false;  // it made its upscaler again, later on: a level was loaded
bool g_heldForLoad = false;              // under g_autoMutex or the pass: safe start waits for that
DlssNr::Journal g_journal;

bool EffCache(const Config& cfg)
{
    return ActiveCompare() != 1 && cfg.DlssNrCacheEnabled.value_or_default() && !g_cacheHeld;
}

// The size by itself (AutoTick): what part of the one that is set.
DlssNrAuto::SizeController g_autoSize;
std::atomic<float> g_sizePart = 1.0f;
DlssNrAuto::Settled g_settled; // under g_autoMutex
std::atomic<bool> g_smallStays = false; // and what comes of it
std::atomic<bool> g_measuring = false; // MeasureTick has the settings
std::atomic<double> g_costMean = 0.0;  // ms a frame, what DLSS 5 takes; 0: not known
std::atomic<double> g_costLong = 0.0;  // the same on the frames that take longest
std::atomic<double> g_costMay = 0.0;   // ms a frame may take; 0: nothing holds the frame rate
std::atomic<double> g_wantedFps = 0.0; // drawn by the game itself, as it was asked for; 0: it was not
// Given back for want of video memory (ShedTick).
std::atomic<int> g_shedPasses = 0;
std::atomic<bool> g_shedSmall = false;
bool g_shedTakes = false; // this very frame all of it is made again, as it is set
std::atomic<bool> g_choking = false; // what is read of the game just now is not what it takes

// What the game's picture measures: the pass may work on a smaller copy of it.
DlssNrSizes::Size FullPicture()
{
    return g_small.part < 1.0f ? g_small.full : DlssNrSizes::Size { g_nr.width, g_nr.height };
}

float EffWorkScale(const Config& cfg)
{
    if (ActiveCompare() == 1)
        return 1.0f;

    const float set = cfg.DlssNrWorkingScale.value_or_default();

    if (set > 1.0f || g_measuring || g_shedTakes)
        return set;

    if (g_shedSmall)
        return set * std::min(g_sizePart.load(), DlssNrAuto::SizeController::kPart[DlssNrAuto::SizeController::FloorFor(set)]);

    // Made for the whole of what is set: it can work at less as it is, and not at more.
    return g_nr.feature != nullptr ? set * g_sizePart.load() : set;
}

bool EffJbu(const Config& cfg) { return ActiveCompare() != 1 && cfg.DlssNrJbuUpsample.value_or_default(); }

// The benchmark's style and pass-count phases override these two for the length of a phase.
int g_benchStyle = -1;
int g_benchPasses = -1;

// The model's style: the user's, everywhere, vanilla included -- it is a look, not an optimisation.
uint32_t EffStyle(const Config& cfg)
{
    return g_benchStyle >= 0 ? (uint32_t) g_benchStyle : std::min(cfg.DlssNrStyle.value_or_default(), 2u);
}

// How many times the model runs on a frame it runs on. Vanilla is one pass, as OptiScaler ships it.
unsigned int EffPasses(const Config& cfg)
{
    if (ActiveCompare() == 1)
        return 1;

    const unsigned int p = std::clamp(g_benchPasses > 0 ? (unsigned int) g_benchPasses : cfg.DlssNrPasses.value_or_default(), 1u, (unsigned int) kMaxPasses);
    const unsigned int fewer = g_benchPasses > 0 || g_measuring ? 0u : (unsigned int) g_shedPasses.load();
    return p > fewer ? p - fewer : 1u;
}

// Passes that share their work: how much of it, 0 to 3. 0 as well when it turned out not to be possible: they are then
// spread again, as without it.
bool g_shareRefused = false;
bool g_shareWorking = false;

int EffShare(const Config& cfg)
{
    return EffPasses(cfg) > 1 && !g_shareRefused ? std::clamp(cfg.DlssNrSharePasses.value_or_default(), 0, 3) : 0;
}

// The passes on frames of their own. What is shared is one frame's: not both.
bool EffSpread(const Config& cfg) { return cfg.DlssNrSpreadPasses.value_or_default() && EffShare(cfg) == 0; }

// Each pass cut in two halves, on two frames. Not with passes that share their work, which have to be on one.
bool g_cutBroken = false;

bool EffCut(const Config& cfg)
{
    return cfg.DlssNrCutPasses.value_or_default() && !g_cutBroken && EffPasses(cfg) >= 2 && EffPasses(cfg) <= 3 && EffSpread(cfg);
}

// The style of pass `pass` (1-based): pass 1 is the main style; later passes take theirs from PassStyles, or
// inherit. A benchmark phase that sets a style sets it for every pass.
uint32_t EffPassStyle(const Config& cfg, unsigned int pass)
{
    if (pass <= 1 || g_benchStyle >= 0 || ActiveCompare() == 1)
        return EffStyle(cfg);

    const std::string list = cfg.DlssNrPassStyles.value_or_default();
    unsigned int index = 2;
    size_t start = 0;

    while (start <= list.size())
    {
        const size_t end = std::min(list.find(',', start), list.size());

        if (index == pass)
        {
            const std::string token = list.substr(start, end - start);
            char* stop = nullptr;
            const long v = std::strtol(token.c_str(), &stop, 10);

            if (stop != token.c_str() && v >= 0 && v <= 2)
                return (uint32_t) v;

            return EffStyle(cfg);
        }

        index++;
        start = end + 1;
    }

    return EffStyle(cfg);
}

// The state the upscaler leaves its output in, and every pass here hands it back in.
D3D12_RESOURCE_STATES OutputRestState()
{
    return Config::Instance()->OutputResourceBarrier.has_value()
               ? (D3D12_RESOURCE_STATES) Config::Instance()->OutputResourceBarrier.value()
               : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
}

// Pre-SR: the pass runs on a copy of the game's render-resolution colour, and the upscaler is handed the
// copy instead. The game's own colour is never written.
struct PreSrState
{
    ID3D12Resource* tex = nullptr; // the copy the pass rewrites; the upscaler reads it
    D3D12_RESOURCE_STATES texState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ID3D12Resource* original = nullptr; // the game's colour, put back after the upscaler
    bool typed = true;                  // which slot of the parameter block it came through
    bool swapped = false;
    bool ranThisFrame = false;
    bool wasOn = false;
};

PreSrState g_preSr;

// Set around the pre-SR dispatch, so the pass knows its target is the copy rather than the output.
bool g_preSrDispatch = false;

// Frames the pass ran before and after the upscaler, for the benchmark's "where it really ran".
unsigned long long g_passBefore = 0;
unsigned long long g_passAfter = 0;

// The last pre-SR frame's jitter, for the change the cache moves its edit by; and which way the game's
// jitter runs against the image (+1 the sample sits at the pixel centre plus the jitter, -1 minus it,
// 0 no compensation). -1 measured steadiest in Control (flicker 0.47% against 0.54% uncompensated and
// 0.59% the other way); settable with JitterSign in dlssnr-set.txt for testing.
float g_lastJitterX = 0.0f;
float g_lastJitterY = 0.0f;
bool g_jitterValid = false;
int g_jitterSign = -1;

// What the pass costs on the GPU, for the breakdown in the overlay.
std::unique_ptr<GpuTime_Dx12> g_gpuTime;

// A second timer, around the model's evaluate and nothing else.
//
// The first one brackets the whole pass, which is the number the menu shows and the right one for
// "what does this feature cost". It is the wrong number for deciding what to optimise: the 4.10 ms at
// full model resolution and 2.24 ms at half were both whole-pass, and both included this pass's own
// encode and resolve at DISPLAY resolution plus the guide copies, none of which move when the model's
// resolution does. Fitting a fixed term to those two points therefore attributes our own unchanging
// work to NGX overhead.
//
// Splitting them says how much of the pass is the model and how much is ours -- and ours is the half
// we can actually do something about.
std::unique_ptr<GpuTime_Dx12> g_ngxTime;
std::optional<double> g_lastNgxTime;
std::optional<double> g_lastGpuTime;

// Writes matched before/after frames on request, so comparisons stop depending on video.
capture::FrameCapture g_capture;

// One capture happens on its own each session, so there is always a fresh sample without anyone having
// to remember to ask. Started after the scene has had a moment to settle: the first frames after a
// feature is built carry its reset, and are not representative of anything.
constexpr unsigned long long kAutoCaptureAfterFrames = 180;
bool g_autoCaptureDone = false;

// Cleared once per run, so a session's captures are its own and nothing accumulates across launches.
void ClearCaptureDirectory()
{
    static bool cleared = false;

    if (cleared)
        return;

    cleared = true;

    std::error_code ec;
    const auto dir = Util::DllPath().remove_filename() / "dlssnr-capture";

    if (std::filesystem::exists(dir, ec))
    {
        std::filesystem::remove_all(dir, ec);

        if (ec)
            LOG_WARN("DLSS-NR could not clear {}: {}", dir.string(), ec.message());
    }
}

unsigned long long g_frames = 0;

// A capture requested from outside the game: when the render path has no fence of its own, the write
// waits until this frame count, by which point the GPU is certainly past the copies.
unsigned long long g_captureWriteAtFrame = 0;

// Dropping a file named dlssnr-capture.trigger beside OptiScaler requests a capture, so a session can
// be asked for one from outside the game -- no alt-tab, no menu. Checked once a second, effectively.
// RequestSettleReset: the frames at which every temporal history is flushed (0 = none pending).
unsigned long long g_settleResetAt[2] = {};
bool g_upscalerResetWanted = false;

// Set by dlssnr-tileprobe.trigger: the next frame the model runs snapshots its inputs for RunTileProbe.
bool g_tileProbeWanted = false;

// Set by dlssnr-asyncprobe.trigger: the next frame the model runs also runs RunAsyncProbe.
bool g_asyncProbeWanted = false;

// Record what is shown (the menu's test tools): a countdown, then one turn of the model and a frame more, as they reach the
// screen, with what the passes were shown and the settings. The menu asks, the render thread does it.
std::mutex g_recordMutex;
std::string g_recordNotes;
std::string g_recordSaid;
std::filesystem::path g_recordFolder;
double g_recordAt = 0.0; // when it starts; 0: none waiting
bool g_recordRunning = false;
unsigned int g_recordFrames = 0; // 0: one whole turn of the model and a frame more
bool g_recordOnMotion = false; // after the countdown, not before the view moves
bool g_recordReference = false; // the model on every frame, with every pass, to tune against
double g_recordSaidAt = 0.0;    // when g_recordSaid was first asked for
constexpr unsigned int kReferenceFrames = 60;
double g_recordBegan = 0.0;

// Film what I see (DlssNr_Film_Dx12.h). The menu or the key asks, the render thread does it. Under g_recordMutex.
std::unique_ptr<DlssNrFilm_Dx12> g_film;
bool g_filmAsked = false;
bool g_filmStop = false;
bool g_filmSaving = false;
double g_filmBegan = 0.0; // when its first frame was taken
std::string g_filmNotes;
std::string g_filmSaid;
double g_filmSaidAt = 0.0;
std::filesystem::path g_filmPath;

// Hunt for defects: while one plays, a few seconds of reference by itself, at the moments that are hard to get right. The
// render thread's, but for the asking.
struct Hunt
{
    static constexpr int kMost = 8;
    static constexpr unsigned int kFrames = 96; // long enough for x8 to be judged: 12 answers of the model
    static constexpr double kApart = 25.0;       // seconds of plain play between two

    bool on = false;
    int taken = 0;
    int kinds[3] {};     // scenery uncovered, light that moves, fast view
    float usual[3] {};   // what each comes to in this game, over the last seconds
    double nextAt = 0.0;
    std::string notes;
};

Hunt g_hunt;
std::atomic<int> g_huntTaken = -1; // -1: no hunt

double RecordClock()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Asks for a recording when the moment is one worth having. Under g_recordMutex.
void HuntTick()
{
    if (!g_hunt.on || g_cache == nullptr || !EffEnabled(*Config::Instance()) || g_recordAt > 0.0 || g_recordRunning ||
        g_cache->DumpActive() || DlssNrEditCache_Dx12::DumpWriting())
        return;

    const double now = RecordClock();
    static const char* kNames[] = { "scenery uncovered", "light that moves", "fast view" };
    const float seen[] = { g_cache->Revealed(), g_cache->Changed(), std::max(g_cache->Speed(), 0.0f) };
    static constexpr float kLeast[] = { 0.03f, 0.05f, 12.0f };
    int kind = -1;

    for (int k = 0; k < 3; ++k)
    {
        const bool much = seen[k] > std::max(kLeast[k], g_hunt.usual[k] * 2.0f);
        g_hunt.usual[k] += (seen[k] - g_hunt.usual[k]) * 0.01f;

        // Some of each, and first what there is least of.
        if (much && g_hunt.kinds[k] < 3 && (kind < 0 || g_hunt.kinds[k] < g_hunt.kinds[kind]))
            kind = k;
    }

    if (kind < 0 || now < g_hunt.nextAt || MenuOverlayBase::IsVisible())
        return;

    // A clip is some 350 MB, twice that while it is written.
    std::error_code error;
    const auto room = std::filesystem::space(Util::DllPath().remove_filename(), error);

    if (error || room.available < 4ull << 30)
    {
        g_hunt.on = false;
        g_huntTaken = -1;
        g_recordSaid = "Hunt stopped: less than 4 GB free on the disk.";
        g_recordSaidAt = 0.0;
        return;
    }

    ++g_hunt.kinds[kind];
    g_recordNotes = std::format("Hunt for defects, {} of {}: {} (uncovered {:.3f}, changed {:.3f}, view {:.1f} px)\n\n",
                                g_hunt.taken + 1, Hunt::kMost, kNames[kind], seen[0], seen[1], seen[2]) +
                    g_hunt.notes;
    g_recordFrames = Hunt::kFrames;
    g_recordOnMotion = false;
    g_recordReference = true;
    g_recordSaid.clear();
    g_recordSaidAt = 0.0;
    g_recordAt = now;
}

void RecordTick()
{
    std::lock_guard<std::mutex> lock(g_recordMutex);
    HuntTick();

    if (g_recordAt <= 0.0 && !g_recordRunning)
        return;

    const double now = RecordClock();

    if (!g_recordRunning)
    {
        if (now < g_recordAt)
            return;

        if (g_recordOnMotion && g_cache != nullptr && !g_cache->DumpActive() && g_cache->Speed() < 6.0f)
        {
            if (now < g_recordAt + 20.0)
                return;

            g_recordAt = 0.0;
            g_recordSaid = "Nothing recorded: the view did not move.";
            MessageBeep(MB_ICONERROR);
            return;
        }

        if (g_cache == nullptr || g_cache->DumpActive())
        {
            g_recordAt = 0.0;
            g_recordSaid = "Nothing recorded: DLSS 5 must be on, with Speed above 1.";
            MessageBeep(MB_ICONERROR);
            return;
        }

        const auto beside = Util::DllPath().remove_filename() / "dlssnr-recordings";
        std::error_code ec;
        int n = 1;

        const char* const kind = g_hunt.on ? "hunt" : "recording";
        auto taken = [&](int i)
        {
            auto name = beside / std::format("{}-{:02}", kind, i);
            const bool folder = std::filesystem::exists(name, ec);
            name += ".nrclip";
            const bool file = std::filesystem::exists(name, ec);
            name += ".part";
            return folder || file || std::filesystem::exists(name, ec);
        };

        while (n < 999 && taken(n))
            ++n;

        g_recordFolder = beside / std::format("{}-{:02}", kind, n);
        const unsigned int frames = g_recordFrames > 0 ? g_recordFrames : g_cache->GetStatus().intervalNow + 1;

        if (!g_recordReference)
            g_cache->RequestDump(std::clamp(frames, 4u, 12u), true, g_recordFolder, g_recordNotes);
        else if (!g_cache->RequestReference(g_recordFrames > 0 ? g_recordFrames : kReferenceFrames, EffPasses(*Config::Instance()), g_recordFolder,
                                            g_recordNotes))
        {
            g_recordAt = 0.0;
            g_recordSaid = "Nothing recorded: the reference could not be set up.";
            MessageBeep(MB_ICONERROR);
            return;
        }

        g_recordRunning = true;
        g_recordBegan = now;

        if (!g_hunt.on)
            MessageBeep(MB_OK);

        return;
    }

    if (g_cache != nullptr && g_cache->DumpActive() && now < g_recordBegan + 40.0)
        return;

    // A reference is packed beside the game: over once its file is there.
    if (g_recordReference && DlssNrEditCache_Dx12::DumpWriting())
        return;

    std::error_code ec;
    auto result = g_recordFolder;

    if (g_recordReference)
        result += ".nrclip";
    else
        result /= "manifest.json";

    const bool done = std::filesystem::exists(result, ec);

    if (!done && g_cache != nullptr)
        g_cache->CancelDump();

    if (g_hunt.on)
    {
        g_recordRunning = false;
        g_recordAt = 0.0;
        g_hunt.nextAt = now + Hunt::kApart;

        // One that came to nothing, on a loading screen say, does not count; the next moment will do.
        if (!done)
            return;

        g_huntTaken = ++g_hunt.taken;
        g_recordSaid = std::format("Hunt: {} of {} saved", g_hunt.taken, Hunt::kMost);
        g_recordSaidAt = 0.0;

        if (g_hunt.taken >= Hunt::kMost)
        {
            g_hunt.on = false;
            g_huntTaken = -1;
            g_recordSaid = "Hunt over: all saved in dlssnr-recordings";
            MessageBeep(MB_ICONASTERISK);
        }

        return;
    }

    g_recordSaid = done ? "Saved: dlssnr-recordings\\" + g_recordFolder.filename().string() +
                              (g_recordReference ? " (reference)" : "")
                        : std::string("Nothing recorded: DLSS 5 must be on, with Speed above 1.");
    g_recordRunning = false;
    g_recordAt = 0.0;
    MessageBeep(done ? MB_ICONASTERISK : MB_ICONERROR);
}

void CheckCaptureTrigger()
{
    // Every rendered frame reaches here, the pass on or off, so it keeps its own count.
    static unsigned long long calls = 0;

    if ((calls++ % 60) != 0)
        return;

    // Seven files looked for on the disk, in the middle of a frame: only for whoever tests, and once one is there.
    static const auto folder = Util::DllPath().remove_filename();

    if (!Config::Instance()->DlssNrTestTools.value_or_default() || !DlssNr::SideReader::FileWaiting(folder))
        return;

    std::error_code ec;
    const auto trigger = Util::DllPath().remove_filename() / "dlssnr-capture.trigger";

    if (std::filesystem::exists(trigger, ec))
    {
        std::filesystem::remove(trigger, ec);
        DlssNr::RequestCapture(capture::kMaxFrames);
        LOG_INFO("DLSS-NR capture requested by trigger file");
    }

    // The async compute probe (RunAsyncProbe), the same way: run once on the next frame the model runs.
    const auto tileTrigger = Util::DllPath().remove_filename() / "dlssnr-tileprobe.trigger";

    if (std::filesystem::exists(tileTrigger, ec))
    {
        std::filesystem::remove(tileTrigger, ec);
        g_tileProbeWanted = true;
        LOG_INFO("DLSS-NR tile probe requested by trigger file");
    }

    const auto asyncTrigger = Util::DllPath().remove_filename() / "dlssnr-asyncprobe.trigger";

    if (std::filesystem::exists(asyncTrigger, ec))
    {
        std::filesystem::remove(asyncTrigger, ec);
        g_asyncProbeWanted = true;
        LOG_INFO("DLSS-NR async probe requested by trigger file");
    }

    // The edit cache's measurement dump, the same way.
    const auto cacheTrigger = Util::DllPath().remove_filename() / "dlssnr-cachedump.trigger";

    if (std::filesystem::exists(cacheTrigger, ec))
    {
        std::filesystem::remove(cacheTrigger, ec);
        DlssNr::RequestCacheDump();
        LOG_INFO("DLSS-NR edit cache dump requested by trigger file");
    }

    // An observation dump: what the cache shows, every frame, model not forced.
    const auto observeTrigger = Util::DllPath().remove_filename() / "dlssnr-cacheobserve.trigger";

    if (std::filesystem::exists(observeTrigger, ec))
    {
        std::filesystem::remove(observeTrigger, ec);

        if (g_cache != nullptr)
            g_cache->RequestDump(Config::Instance()->DlssNrCacheDumpFrames.value_or_default(), true);

        LOG_INFO("DLSS-NR edit cache observation dump requested by trigger file");
    }

    // Live settings, so a setting can be changed and compared without restarting the game: a file named
    // dlssnr-set.txt beside OptiScaler holding Key=Value lines (the [DlssNr] key names). Assigned, not
    // re-read -- OptiScaler's config reload keeps any value it already holds, so a reload changes nothing.
    const auto setFile = Util::DllPath().remove_filename() / "dlssnr-set.txt";

    if (std::filesystem::exists(setFile, ec))
    {
        Config* c = Config::Instance();
        FILE* f = _wfopen(setFile.wstring().c_str(), L"r");
        char line[256];

        while (f != nullptr && fgets(line, sizeof(line), f) != nullptr)
        {
            char key[128] = {};
            char value[64] = {};

            if (sscanf(line, " %127[^= ] = %63s", key, value) != 2)
                continue;

            const std::string k(key);
            const float v = (float) atof(value);
            const bool b = v != 0.0f || std::string(value) == "true";

            if (k == "CacheEnabled") c->DlssNrCacheEnabled = b;
            else if (k == "Pace") c->DlssNrPace = v;
            else if (k == "Auto") c->DlssNrAuto = b;
            else if (k == "AutoSize") c->DlssNrAutoSize = b;
            else if (k == "LighterCorrections") c->DlssNrLighter = b;
            else if (k == "CacheInterval") c->DlssNrCacheInterval = (uint32_t) v;
            else if (k == "CacheAdaptive") c->DlssNrCacheAdaptive = b;
            else if (k == "CacheAdaptiveThreshold") c->DlssNrCacheAdaptiveThreshold = v;
            else if (k == "CacheDepthTolerance") c->DlssNrCacheDepthTolerance = v;
            else if (k == "CacheColourTolerance") c->DlssNrCacheColourTolerance = v;
            else if (k == "CacheHighDecay") c->DlssNrCacheHighDecay = v;
            else if (k == "CacheRefreshBlend") c->DlssNrCacheRefreshBlend = v;
            else if (k == "CacheStabilize") c->DlssNrCacheStabilize = v;
            else if (k == "CacheDespeckle") c->DlssNrCacheDespeckle = b;
            else if (k == "CacheCrossfade") c->DlssNrCacheCrossfade = b;
            else if (k == "CacheTemporal") c->DlssNrCacheTemporal = v;
            else if (k == "CacheLowTemporal") c->DlssNrCacheLowTemporal = v;
            else if (k == "CacheSoftRefresh") c->DlssNrCacheSoftRefresh = b;
            else if (k == "CacheDebugView") c->DlssNrCacheDebugView = (uint32_t) v;
            else if (k == "CacheModelHistory") c->DlssNrCacheModelHistory = (uint32_t) v;
            else if (k == "CacheDumpFrames") c->DlssNrCacheDumpFrames = (uint32_t) v;
            else if (k == "WhitePointSource") c->DlssNrWhitePointSource = (uint32_t) v;
            else if (k == "WhitePointScale") c->DlssNrWhitePointScale = v;
            else if (k == "WhitePointTrim") c->DlssNrWhitePointTrim = v;
            else if (k == "PreSr") c->DlssNrPreSr = b;
            else if (k == "PreSrReduced") c->DlssNrPreSrReduced = b;
            else if (k == "Passes") c->DlssNrPasses = (uint32_t) v;
            else if (k == "Style") c->DlssNrStyle = (uint32_t) v;
            else if (k == "JitterSign") g_jitterSign = (int) v;
            else if (k == "ShowStats") c->DlssNrShowStats = b;
            else if (k == "Compare") DlssNr::SetCompareMode((DlssNr::CompareMode) (int) v);
            else if (k == "WorkingScale") c->DlssNrWorkingScale = v;
            else if (k == "Periphery") c->DlssNrPeriphery = b;
            else if (k == "FirstPassSmall") c->DlssNrFirstPassSmall = b;
            else if (k == "FirstPassHalf") c->DlssNrFirstPassHalf = b;
            else if (k == "FirstPassRatio") c->DlssNrFirstPassRatio = v;
            else if (k == "JbuUpsample") c->DlssNrJbuUpsample = b;
            else if (k == "Enabled") c->DlssNrEnabled = b;
            else if (k == "CacheNoiseAware") c->DlssNrCacheNoiseAware = b;
            else if (k == "CacheAsync") c->DlssNrCacheAsync = b;
            else if (k == "FGSync") c->DlssNrFGSync = b;
            else if (k == "PrivateCreate") c->DlssNrPrivateCreate = b;
            else if (k == "RegionMask") c->DlssNrRegionMask = (uint32_t) v;
            else if (k == "RegionMaskDistance") c->DlssNrRegionMaskDistance = v;
            else if (k == "RegionMaskSoftness") c->DlssNrRegionMaskSoftness = v;
            else if (k == "RegionMaskStrength") c->DlssNrRegionMaskStrength = v;
            else if (k == "RegionMaskIgnoreFloor") c->DlssNrRegionMaskIgnoreFloor = b;
            else if (k == "RegionMaskShow") c->DlssNrRegionMaskShow = b;
            else if (k == "SkinStrength") c->DlssNrSkinStrength = v;
            else if (k == "SkinColour") c->DlssNrSkinColour = v;
            else if (k == "SkinSoftness") c->DlssNrSkinSoftness = v;
            else if (k == "SkinShow") c->DlssNrSkinShow = b;
            else if (k == "SyncedFrames") c->FGSyncedFrames = (uint32_t) v;
            else if (k == "SyncedDebug") c->FGSyncedDebug = b;
            else if (k == "FGActive")
            {
                // As the menu's Active switch does it: switching on also marks frame generation as changed.
                c->FGEnabled = b;

                if (b)
                    State::Instance().fgChanged = true;
            }
            else if (k == "CacheFingerprint") c->DlssNrCacheFingerprint = b;
            else if (k == "CacheContext") c->DlssNrCacheContext = b;
            else if (k == "CacheFingerprintTolerance") c->DlssNrCacheFingerprintTolerance = v;
            else if (k == "CacheSurfaceFill") c->DlssNrCacheSurfaceFill = b;
            else if (k == "CacheCrossfadeFrames") c->DlssNrCacheCrossfadeFrames = (uint32_t) v;
            else if (k == "CacheGuided") c->DlssNrCacheGuided = b;
            else if (k == "CacheAging") c->DlssNrCacheAging = b;
            else if (k == "CacheAdaptiveSpeed") c->DlssNrCacheAdaptiveSpeed = b;
            else if (k == "CacheAdaptiveMin") c->DlssNrCacheAdaptiveMin = (uint32_t) v;
            else if (k == "CacheMotionPriority") c->DlssNrCacheMotionPriority = v;
            else if (k == "CacheBudgetMs") c->DlssNrCacheBudgetMs = v;
            else if (k == "CacheStillMax") c->DlssNrCacheStillMax = (uint32_t) v;
            else if (k == "CacheStillHold") c->DlssNrCacheStillHold = b;
            else if (k == "CacheAntiPop") c->DlssNrCacheAntiPop = b;
            else if (k == "CacheAntiPopRate") c->DlssNrCacheAntiPopRate = v;
            else
            {
                LOG_WARN("DLSS-NR dlssnr-set.txt: unknown key {}", k);
                continue;
            }

            LOG_INFO("DLSS-NR live setting {} = {}", k, value);
        }

        if (f != nullptr)
            fclose(f);

        std::filesystem::remove(setFile, ec);
    }

    // And the FPS comparison, so a test can be run without opening the menu.
    const auto benchTrigger = Util::DllPath().remove_filename() / "dlssnr-benchmark.trigger";

    if (std::filesystem::exists(benchTrigger, ec))
    {
        // Its content may ask for the extra phases: "styles" and/or "passes".
        std::string wants;

        if (FILE* tf = _wfopen(benchTrigger.wstring().c_str(), L"r"))
        {
            char buf[128] = {};
            fread(buf, 1, sizeof(buf) - 1, tf);
            fclose(tf);
            wants = buf;
        }

        std::filesystem::remove(benchTrigger, ec);
        DlssNr::StartBenchmark(true, wants.find("noother") == std::string::npos, true,
                               wants.find("styles") != std::string::npos, wants.find("passes") != std::string::npos);
        LOG_INFO("DLSS-NR benchmark requested by trigger file");
    }
}

// The encoded mean is aimed here. Mid-grey rather than anything brighter: the model has to see both the
// shadow detail it might lift and the highlights it must not blow out.
constexpr float kTargetEncodedMean = 0.45f;

// How fast the derived value follows the scene. Readings arrive a few times a second, and an exposure
// that lunges at every cut is worse than one that arrives a moment late.
constexpr float kWhitePointBlend = 0.25f;

// Recomputes the white point from a measured mean. Inverting the encode for the white point that puts
// that mean at the target gives wp = mean * (1 - t^g) / t^g.
float WhitePointForMean(float meanLuma)
{
    const float encoded = powf(kTargetEncodedMean, 2.2f);
    const float ratio = encoded / (1.0f - encoded);
    const float wp = meanLuma / ratio;
    // A black frame between scenes would otherwise drive this to zero and divide the next frame by it.
    return wp < 0.01f ? 0.01f : (wp > 10000.0f ? 10000.0f : wp);
}

std::filesystem::path g_dllDir;

PFN_NrCreate g_nrCreate = nullptr;

// Every model is made here: with the weights of the one before, where there is one (DlssNr_Weights.h).
void* __cdecl NrCreate(const wchar_t* snippet, const wchar_t* data, ID3D12Device* device, ID3D12GraphicsCommandList* list, void* params, unsigned int width, unsigned int height,
                       int preset, float intensity, int style, float structure, float tone, float skin, int autoMask, int ui)
{
    const DlssNr::Weights::Scope making(Config::Instance()->DlssNrSharedWeights.value_or_default(), preset);
    void* const made = g_nrCreate(snippet, data, device, list, params, width, height, preset, intensity, style, structure, tone, skin, autoMask, ui);

    if (DlssNr::Weights::Shared())
        LOG_INFO("DLSS-NR: {}x{}: with the weights that are there already, {} MB spared", width, height, DlssNr::Weights::The().size >> 20);

    return made;
}

// Loads the forwarder that owns the calls into the snippet.
bool EnsureForwarder()
{
    if (g_nr.forwarder != nullptr)
        return g_nr.create != nullptr;

    if (g_dllDir.empty())
        g_dllDir = Util::DllPath().remove_filename();

    // Beside OptiScaler first, then beside the executable: someone dropping this into a game folder may
    // reasonably put it in either place.
    auto found = Util::FindFilePath(g_dllDir, "nvngx.dll_dlssnr.dll");

    if (!found.has_value())
        found = Util::FindFilePath(Util::ExePath().remove_filename(), "nvngx.dll_dlssnr.dll");

    if (!found.has_value())
    {
        LOG_ERROR("nvngx.dll_dlssnr.dll not found beside OptiScaler ({}) or the game executable",
                  g_dllDir.string());
        g_nr.reason = "nvngx.dll_dlssnr.dll is missing";
        return false;
    }

    // FindFilePath hands back the file itself, not the directory holding it.
    const auto path = found.value();
    g_nr.forwarder = LoadLibraryW(path.wstring().c_str());

    if (g_nr.forwarder == nullptr)
    {
        LOG_ERROR("nvngx.dll_dlssnr.dll found at {} but would not load, error {}", path.string(),
                  GetLastError());
        g_nr.reason = "nvngx.dll_dlssnr.dll would not load";
        return false;
    }

    g_nr.queryRatio = (int (*)(const wchar_t*, void*, unsigned int, float*)) GetProcAddress(
        g_nr.forwarder, "dlssnr_query_scaling_ratio");
    g_nr.lastRatioStage = (const int*) GetProcAddress(g_nr.forwarder, "dlssnr_last_ratio_stage");

    g_nrCreate = (PFN_NrCreate) GetProcAddress(g_nr.forwarder, "dlssnr_call_create");
    g_nr.create = g_nrCreate != nullptr ? &NrCreate : nullptr;
    g_nr.evaluate = (PFN_NrEvaluate) GetProcAddress(g_nr.forwarder, "dlssnr_call_evaluate");
    g_nr.evaluateRect = (PFN_NrEvaluateRect) GetProcAddress(g_nr.forwarder, "dlssnr_call_evaluate_rect");
    g_nr.release = (PFN_NrRelease) GetProcAddress(g_nr.forwarder, "dlssnr_call_release");
    // Optional: an older forwarder simply lacks it, and the model runs as before.
    g_nr.setExtras = (PFN_NrSetExtras) GetProcAddress(g_nr.forwarder, "dlssnr_call_set_extras");
    g_nr.setFloatSlot = (PFN_NrSetFloatSlot) GetProcAddress(g_nr.forwarder, "dlssnr_call_set_float_slot");
    g_nr.probeFloat = (PFN_NrProbeFloat) GetProcAddress(g_nr.forwarder, "dlssnr_call_probe_float");
    g_nr.lastInit = (int*) GetProcAddress(g_nr.forwarder, "dlssnr_call_last_init");
    g_nr.lastCreate = (int*) GetProcAddress(g_nr.forwarder, "dlssnr_call_last_create");

    if (g_nr.create == nullptr || g_nr.evaluate == nullptr)
    {
        g_nr.reason = "the forwarder is missing its exports";
        return false;
    }

    LOG_INFO("DLSS-NR forwarder loaded from {}", path.string());
    return true;
}

// The model needs the driver core's own capability block: it carries the snippet and preset callbacks a
// feature expects at create time, which a freshly allocated block does not have.
void DiscoverFloatSlot(NVSDK_NGX_Parameter* params);
void ReportScalingRatios();

bool EnsureCapabilityParams(ID3D12Device* device)
{
    if (g_nr.capabilityParams != nullptr)
        return true;

    if (!NVNGXProxy::IsDx12Inited() && !NVNGXProxy::InitDx12(device))
    {
        g_nr.reason = "the NGX core would not initialise";
        return false;
    }

    if (NVNGXProxy::D3D12_GetCapabilityParameters() == nullptr)
    {
        g_nr.reason = "the NGX core has no capability parameters";
        return false;
    }

    if (NVNGXProxy::D3D12_GetCapabilityParameters()(&g_nr.capabilityParams) != NVSDK_NGX_Result_Success ||
        g_nr.capabilityParams == nullptr)
    {
        g_nr.capabilityParams = nullptr;
        g_nr.reason = "the NGX core refused its capability parameters";
        return false;
    }

    // Before anything is written to it, work out where this block keeps floats.
    DiscoverFloatSlot(g_nr.capabilityParams);
    // What a model that is let go had is given back, and not kept for the next one.
    g_nr.capabilityParams->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);

    // Ask the model what scaling ratio it wants, once, for every quality level it might accept.
    //
    // Read-only and answered before any feature exists. The point is to find out whether NVIDIA's own
    // performance mode for this model is reachable: the snippet has ComputeScalingRatioCommon and the
    // kernel table has _ds, _upsample and _upsample_tilesync variants of every fused Swin block, which
    // together suggest the model can run its interior below display resolution natively -- rather than
    // being handed a picture we shrank ourselves, which costs an extra resample of the edit on the way
    // back and quantises the Swin grid to a lattice we chose rather than the one it was trained on.
    ReportScalingRatios();
    return true;
}

// What the model says it wants to run at, per quality level. Logged once, used for nothing yet.
//
// Answered by the snippet's own callback rather than chosen by us. If it answers, NVIDIA ships a
// performance mode for Neural Rendering and the resolution slider is a worse hand-rolled version of
// it. If it does not, the slider is all there is and that is worth knowing too.
void ReportScalingRatios()
{
    if (g_nr.queryRatio == nullptr || g_nr.capabilityParams == nullptr)
        return;

    auto snippet = Util::FindFilePath(g_dllDir, "nvngx_dlssnr.dll");

    if (!snippet.has_value())
        snippet = Util::FindFilePath(Util::ExePath().remove_filename(), "nvngx_dlssnr.dll");

    if (!snippet.has_value())
        return;

    static const char* kNames[] = { "MaxPerf",         "Balanced",    "MaxQuality",
                                    "UltraPerformance", "UltraQuality", "DLAA" };

    char line[512] = {};
    size_t used = 0;
    bool any = false;

    for (unsigned int q = 0; q < 6; ++q)
    {
        float ratio = -1.0f;
        const int rc = g_nr.queryRatio(snippet->wstring().c_str(), g_nr.capabilityParams, q, &ratio);
        int written = 0;

        if (rc == 1)
        {
            any = true;
            written = snprintf(line + used, sizeof(line) - used, "%s=%.4f ", kNames[q], ratio);
        }
        else if (rc == -1)
        {
            written = snprintf(line + used, sizeof(line) - used, "%s=refused ", kNames[q]);
        }

        if (written > 0)
            used += (size_t) written;
    }

    if (any)
        LOG_INFO("DLSS-NR the model's own scaling ratios: {}", line);
    else
        LOG_INFO("DLSS-NR scaling ratio callback not published by this snippet (stage {})",
                 g_nr.lastRatioStage != nullptr ? *g_nr.lastRatioStage : -1);
}

// Works out which vtable slot this parameter block keeps floats in, by writing a known value through
// each candidate and asking for it back through the header's typed getter. Only a slot that returns the
// value it was given is accepted.
//
// Slot 1 is where the public header declares the float overload, so it is tried first and wins wherever
// that assumption holds. It does not hold for the driver's own block: every float written there reads
// back as FAIL_UnsupportedParameter while every uint lands, which is why intensity, local structure,
// local tone and skin structure never did anything.
void DiscoverFloatSlot(NVSDK_NGX_Parameter* params)
{
    if (g_nr.floatSlotKnown || params == nullptr || g_nr.probeFloat == nullptr ||
        g_nr.setFloatSlot == nullptr)
        return;

    g_nr.floatSlotKnown = true;

    static const char* kProbeKey = "DLSSNR.OptiScalerFloatProbe";
    static const int kCandidates[] = { 1, 2, 5, 6, 7, 4, 3, 0 };
    const float expected = 0.375f; // exact in binary, so the round trip is exact or it is wrong

    for (int slot : kCandidates)
    {
        float readBack = 0.0f;
        g_nr.probeFloat(params, kProbeKey, expected, slot);

        if (params->Get(kProbeKey, &readBack) == NVSDK_NGX_Result_Success && readBack == expected)
        {
            g_nr.setFloatSlot(slot);
            LOG_INFO("DLSS-NR float parameters go through vtable slot {}", slot);
            return;
        }
    }

    LOG_ERROR("DLSS-NR could not find the float setter: intensity, local structure, local tone and skin "
              "structure will have no effect. The uint parameters still apply.");
}

// Switching inject points changes the surface format underneath the scratch set: the finished frame
// works in the swapchain's format, the pre-frame-generation path in the upscaler's. A stale set either
// clamps linear HDR into an 8-bit texture -- wrong brightness until something forces a rebuild -- or
// hands CopyResource mismatched formats, which fails silently and makes the whole pass appear to do
// nothing. So the set is torn down whenever the format it was built for is not the format needed now.
// Retired model features and surfaces are parked and freed a comfortable number of evaluates later.
// Releasing them immediately was the device hang: with frame generation the GPU runs several frames
// behind, this work rides the game's own queue that no module fence covers, and an NGX feature or
// scratch texture freed under in-flight work kills the device.
struct NrRetired
{
    void* feature = nullptr;
    ID3D12Resource* resource = nullptr;
    int framesLeft = 32;
};

std::vector<NrRetired> g_nrRetired;

// Effects replaced by Reload effects: the GPU may still be running them.
std::vector<std::pair<std::shared_ptr<void>, int>> g_effectsRetired;

template <typename T> void ParkEffect(std::unique_ptr<T>& effect)
{
    if (effect != nullptr)
        g_effectsRetired.emplace_back(std::shared_ptr<T>(std::move(effect)), 32);
}

template <typename T> void ParkEffect(std::shared_ptr<T>& effect)
{
    if (effect != nullptr)
        g_effectsRetired.emplace_back(std::move(effect), 32);

    effect = nullptr;
}

// Reload effects: they are made again where they are next needed, from the files if there are any.
void ReloadEffects()
{
    if (!DlssNrEffects::reloadWanted.exchange(false))
        return;

    DlssNrEffects::Forget();

    if (g_cache != nullptr && g_cache->IsInit())
        if (ID3D12PipelineState* old = g_cache->ReloadShader(); old != nullptr)
            g_effectsRetired.emplace_back(std::shared_ptr<void>(old, [](void* p) { ((ID3D12PipelineState*) p)->Release(); }),
                                          32);

    ParkEffect(g_outline);
    ParkEffect(g_turn);
    ParkEffect(g_fill);
    ParkEffect(g_listen);
    ParkEffect(g_spread);
    g_turnAt = 0;
    g_spreadAhead = false;
    g_spreadBroken = false;
    g_spreadKeptAt = 0;
    g_spreadKeptPasses = 0;
    g_spreadChainAt = 0;
    LOG_INFO("DLSS-NR: effects read again");
}

// Models let go and not freed yet. Each takes hundreds of megabytes: no new one while there are this many, which is what two
// changes of three passes leave.
constexpr int kMostParked = 8;

// How many of them may still be there when one is made. Where the video memory is full they may not: for some seconds there are the old ones
// and the new ones then, Windows moves the game's own things out to make room, and takes ten to twenty seconds to bring them back. In Silent
// Hill 2 with 8 GB that was 10 frames a second after every change of size. So the old ones go first: half a second without DLSS 5.
int ParkedMost();

int ParkedModels()
{
    return (int) std::count_if(g_nrRetired.begin(), g_nrRetired.end(), [](const NrRetired& r) { return r.feature != nullptr; });
}

void ParkNrFeature(void*& feature)
{
    if (feature == nullptr)
        return;

    NrRetired r;
    r.feature = feature;
    feature = nullptr;

    // More than the frames a graphics card is ever behind, still: DXGI lets it be sixteen.
    if (ParkedMost() == 0)
        r.framesLeft = 18;

    g_nrRetired.push_back(r);
}

void ParkNrResource(ID3D12Resource*& res)
{
    if (res == nullptr)
        return;

    NrRetired r;
    r.resource = res;
    res = nullptr;
    g_nrRetired.push_back(r);
}

// After a frame whose passes shared their work: what it did not need any more is let go, and what stands in its way is said.
void ShareAfter(bool worked)
{
    ID3D12Object* old[8];

    for (unsigned int n = 8; n == 8;)
    {
        n = NrPassBorrow::TakeRetired(old, 8);

        for (unsigned int i = 0; i < n; ++i)
        {
            NrRetired r;
            r.resource = static_cast<ID3D12Resource*>(old[i]); // only ever released
            g_nrRetired.push_back(r);
        }
    }

    if (worked != g_shareWorking)
    {
        char text[160] = {};
        NrPassBorrow::Status(text, sizeof(text));
        LOG_INFO("DLSS-NR shared passes: {}", text);
        g_journal.Event("shared passes: %s", text);
    }

    g_shareWorking = worked;
    g_shareRefused = !worked && NrPassBorrow::Refused();

    // Another build of the model launches other kernels: written down, they can be taught.
    if (const std::string kernels = NrPassBorrow::TakeUnknownSequence(); !kernels.empty())
    {
        try
        {
            const auto folder = Util::DllPath().remove_filename() / "dlssnr-recordings";
            std::error_code error;
            std::filesystem::create_directories(folder, error);
            std::ofstream(folder / "share-kernels.txt", std::ios::trunc) << kernels;
        }
        catch (...)
        {
        }
    }
}

void TickNrRetired()
{
    if (Config::Instance()->DlssNrMemoryReport.value_or_default())
        DlssNr::Others::Start();

    DlssNr::Ahead::The().Tick();
    std::erase_if(g_effectsRetired,
                  [](auto& e)
                  {
                      if (--e.second > 0)
                          return false;

                      DlssNr::Beside::The().Do([gone = std::move(e.first)] {});
                      return true;
                  });
    ReloadEffects();

    for (size_t i = 0; i < g_nrRetired.size();)
    {
        if (--g_nrRetired[i].framesLeft > 0)
        {
            ++i;
            continue;
        }

        if (g_nrRetired[i].feature != nullptr && g_nr.release != nullptr)
            g_nr.release(g_nrRetired[i].feature), DlssNr::Weights::LetGo(false);

        DlssNr::LetGoBeside(g_nrRetired[i].resource);
        g_nrRetired.erase(g_nrRetired.begin() + i);
    }
}

// The inject point decides which buffer is being measured -- the upscaler's linear output or the
// finished frame in swapchain format -- so a reading taken before a change describes a different
// picture to one taken after. Everything else that depends on the format is invalidated here.
void ForgetCalibration()
{
    g_nr.calibCount = 0;
    g_nr.calibSuggestion = 0.0f;
    g_nr.calibSteadiness = 0.0f;
    g_nr.calibUsable = false;
    g_nr.calibWhy = "measuring...";
}

// DLSS 5 Lab alone: the size of the first pass against that of the others, with all of them on one frame. 0: as set.
std::atomic<float> g_labFirst = 0.0f;

// The model of each pass, the first at its whole size.
void* ModelOf(int pass) { return pass <= 0 || (pass == 1 && g_nr.mainSecond) ? g_nr.feature : g_nr.passFeature[pass]; }

// It remembers another pass than the one it is to run as.
bool ModelForgets(int pass) { return ModelOf(pass) == g_nr.feature && g_nr.mainWas != std::max(pass, 0); }

void ModelRan(int pass)
{
    if (ModelOf(pass) == g_nr.feature)
        g_nr.mainWas = std::max(pass, 0);
}

// Whether the second pass is to be the one that was made first. Of the same look only: it is made with the model.
bool SecondAsMain(const Config& cfg, bool firstSmall)
{
    return firstSmall && EffPasses(cfg) >= 2 && EffPassStyle(cfg, 2) == EffStyle(cfg) && EffShare(cfg) == 0;
}

void MainIsFirst()
{
    if (std::exchange(g_nr.mainSecond, false))
        g_nr.passReset[1] = true, g_nr.resizedPass = false;
}

void ParkFirstSmall()
{
    MainIsFirst();
    ParkNrFeature(g_nr.firstSmall);
    ParkNrResource(g_nr.firstSmallIn);
    ParkNrResource(g_nr.firstSmallOut);
}

void ReleaseSurfacesIfFormatChanged(DXGI_FORMAT needed)
{
    if (g_nr.output == nullptr || g_nr.output->GetDesc().Format == needed)
        return;

    LOG_INFO("DLSS-NR rebuilding surfaces: format {} -> {} (inject point changed)",
             (int) g_nr.output->GetDesc().Format, (int) needed);

    ForgetCalibration();

    ParkNrFeature(g_nr.feature);

    // The extras go with it: they were built for this raster and this tuning too.
    for (void*& f : g_nr.passFeature)
        ParkNrFeature(f);

    ParkFirstSmall();

    for (ID3D12Resource** r :
         { &g_nr.output, &g_nr.passIn, &g_nr.passMix, &g_nr.colorCopy, &g_nr.hdrCopy, &g_nr.colorSmall })
        ParkNrResource(*r);

    g_nr.reset = true;
}

void Barrier(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* res, D3D12_RESOURCE_STATES from,
             D3D12_RESOURCE_STATES to);

// The meter's grid is R32_FLOAT, which makes a row exactly 64 * 4 = 256 bytes -- the alignment a
// texture-to-buffer copy demands, met without padding, so the readback is a flat array of floats.
constexpr unsigned int kMeterRowBytes = kDlssNrMeterGrid * sizeof(float);
constexpr unsigned int kMeterBytes = kMeterRowBytes * kDlssNrMeterGrid;

// Records the copy of this frame's grid into whichever readback buffer is furthest from being read.
// Same shape as the meter's copy, against the calibration surface and its own ring.
void CopyCalibrationToReadback(ID3D12GraphicsCommandList* cmdList)
{
    const unsigned int slot = (unsigned int) (g_nr.calibFrames % 4);

    if (g_nr.calibReadback[slot] == nullptr || g_nr.calib == nullptr)
        return;

    D3D12_TEXTURE_COPY_LOCATION srcLoc {};
    srcLoc.pResource = g_nr.calib;
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    srcLoc.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION dst {};
    dst.pResource = g_nr.calibReadback[slot];
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = 0;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_FLOAT;
    dst.PlacedFootprint.Footprint.Width = kDlssNrMeterGrid;
    dst.PlacedFootprint.Footprint.Height = kDlssNrMeterGrid;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = kMeterRowBytes;

    Barrier(cmdList, g_nr.calib, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmdList->CopyTextureRegion(&dst, 0, 0, 0, &srcLoc, nullptr);
    Barrier(cmdList, g_nr.calib, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    g_nr.calibFrames++;
}

void CopyMeterToReadback(ID3D12GraphicsCommandList* cmdList, ID3D12Device* device,
                         bool exposureBound)
{
    const unsigned int slot = (unsigned int) (g_nr.meterFrames % 4);

    if (g_nr.meterReadback[slot] == nullptr)
        return;

    // Travels with the grid: read back three frames from now, alongside the tiles it describes.
    g_nr.meterExposureValid[slot] = exposureBound;

    D3D12_TEXTURE_COPY_LOCATION src {};
    src.pResource = g_nr.meter;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION dst {};
    dst.pResource = g_nr.meterReadback[slot];
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = 0;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_FLOAT;
    dst.PlacedFootprint.Footprint.Width = kDlssNrMeterGrid;
    dst.PlacedFootprint.Footprint.Height = kDlssNrMeterGrid;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = kMeterRowBytes;

    Barrier(cmdList, g_nr.meter, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmdList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Barrier(cmdList, g_nr.meter, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    g_nr.meterFrames++;
}

// Takes the game's exposure out of tile 0 of the grid recorded three frames ago.
//
// Only tile 0 is written now. The frame-statistics meter this served was removed: a divisor measured
// off a frame this pass writes is a feedback loop rather than a measurement. What is left is a
// courier -- the game's exposure is a 1x1 texture in a resource state this pass did not set and must
// not transition, so the shader reads it as an SRV and it rides home on a readback that exists.
// Reads the calibration grid written four frames ago and turns it into one number.
//
// A high percentile of tile peaks, not the maximum: the maximum is a sun or a specular hit and would
// normalise the whole picture into the dark. The 90th percentile is high enough to sit at the top of
// the real range and common enough that no single highlight decides it.
void ConsumeCalibrationReadback()
{
    if (g_nr.calibFrames < 4)
        return;

    const unsigned int slot = (unsigned int) (g_nr.calibFrames % 4);
    ID3D12Resource* buffer = g_nr.calibReadback[slot];

    if (buffer == nullptr)
        return;

    void* mapped = nullptr;
    D3D12_RANGE range { 0, kMeterBytes };

    if (FAILED(buffer->Map(0, &range, &mapped)) || mapped == nullptr)
        return;

    const float* src = (const float*) mapped;

    std::vector<float> tiles;
    tiles.reserve(kDlssNrMeterGrid * kDlssNrMeterGrid);

    for (unsigned int i = 0; i < kDlssNrMeterGrid * kDlssNrMeterGrid; ++i)
    {
        if (std::isfinite(src[i]) && src[i] > 1e-6f)
            tiles.push_back(src[i]);
    }

    D3D12_RANGE nothingWritten { 0, 0 };
    buffer->Unmap(0, &nothingWritten);

    if (tiles.size() < 16)
        return;

    const size_t nth = (size_t) ((float) (tiles.size() - 1) * 0.90f);
    std::nth_element(tiles.begin(), tiles.begin() + nth, tiles.end());

    // How much of the frame carries light, measured against its own brightest tile rather than an
    // absolute threshold -- the units here are the game's and there is no absolute scale.
    //
    // This is what separates "the buffer is scaled by 240" from "I am standing in a dark cave". A
    // percentile of tile peaks is a statement about scene content; it only describes the buffer when
    // enough of the picture is lit for the top of the range to actually appear in it.
    float brightest = 0.0f;

    for (float v : tiles)
        brightest = std::max(brightest, v);

    unsigned int lit = 0;

    for (float v : tiles)
    {
        if (v > brightest * 0.10f)
            ++lit;
    }

    const float litFraction = tiles.empty() ? 0.0f : (float) lit / (float) tiles.size();

    // A torn readback survives isfinite and would clamp to exactly the ceiling, which since the
    // ceiling became 2000 is a value the slider can hold -- so a garbage frame could be offered as a
    // real answer. Reject rather than clamp.
    if (!(tiles[nth] > 0.0f) || tiles[nth] >= 1999.0f)
        return;

    const float suggestion = std::clamp(tiles[nth], 0.25f, 1990.0f);

    g_nr.calibUsable = !g_nr.calibPassthrough && litFraction > 0.20f;
    g_nr.calibWhy = g_nr.calibPassthrough  ? "this game hands over a frame it already tone mapped, so there is nothing to normalise"
                    : litFraction <= 0.20f ? "too little of this scene is lit to say where the top of the range is"
                                           : "";

    g_nr.calibHistory[g_nr.calibCount % NrState::kCalibHistory] = suggestion;
    g_nr.calibCount++;
    g_nr.calibSuggestion = suggestion;

    // Confidence is the spread of recent answers, not their absolute size. A number that has held
    // still for a second is one worth taking; one that is swinging means the scene is changing under
    // the measurement, and no single value would serve anyway.
    const unsigned int have = std::min<unsigned int>(g_nr.calibCount, NrState::kCalibHistory);

    if (have >= 8)
    {
        float lo = g_nr.calibHistory[0];
        float hi = g_nr.calibHistory[0];

        for (unsigned int i = 0; i < have; ++i)
        {
            lo = std::min(lo, g_nr.calibHistory[i]);
            hi = std::max(hi, g_nr.calibHistory[i]);
        }

        // A spread of 1.0x is perfect agreement and 2x or worse is none.
        const float spread = hi / lo;
        g_nr.calibSteadiness = std::clamp(1.0f - (spread - 1.0f), 0.0f, 1.0f);
    }
}

void ConsumeMeterReadback()
{
    if (g_nr.meterFrames < 4)
        return;

    const unsigned int slot = (unsigned int) (g_nr.meterFrames % 4);
    ID3D12Resource* buffer = g_nr.meterReadback[slot];

    if (buffer == nullptr)
        return;

    void* mapped = nullptr;
    D3D12_RANGE range { 0, sizeof(float) };

    if (FAILED(buffer->Map(0, &range, &mapped)) || mapped == nullptr)
        return;

    const float* src = (const float*) mapped;

    // Only believed when the frame that wrote this grid actually had an exposure texture bound. With
    // nothing bound DispatchPass substitutes the source picture, and tile 0 is then a scene pixel
    // rather than an exposure -- believing it made the white point follow the top-left corner of the
    // screen, which in Cyberpunk moved by up to 272x between frames and flashed the whole picture.
    //
    // When it is not believed gameExposure keeps its last good value, or stays 0 and lets
    // ResolveWhitePoint fall back to the slider, which is what a game supplying none should get.
    if (g_nr.meterExposureValid[slot] && std::isfinite(src[0]) && src[0] > 0.0f)
    {
        g_nr.gameExposure = src[0];

        // The white point this exposure implies, judged for plausibility.
        if (!g_nr.exposure.Lost() && !g_nr.exposure.Read(g_nr.gamePreExposure / src[0]))
        {
            // What the picture was measured at before the game's exposure took over is of another scene.
            g_nr.autoWhiteValid = false;
            LOG_WARN("DLSS-NR: the game's exposure is not a usable exposure (white point {:.4f}..{:.1f}, {} "
                     "readings out of range) -- ignoring it for this session",
                     g_nr.exposure.Lowest(), g_nr.exposure.Highest(), g_nr.exposure.OutOfRange());
        }
    }

    D3D12_RANGE nothingWritten { 0, 0 };
    buffer->Unmap(0, &nothingWritten);
}

// Reads the tile grid written four frames ago and moves the automatic white point toward it.
//
// The statistic is the geometric mean of tile means with the darkest and brightest 5% of tiles left
// out: a sky or a lamp cannot decide it, nor can a black HUD bar. The white point then puts that
// average where the encode wants a mid-grey -- the same target the proxy has always aimed at.
void ConsumeAutoWhite(bool snap)
{
    if (g_nr.meterFrames < 4)
        return;

    const unsigned int slot = (unsigned int) (g_nr.meterFrames % 4);
    ID3D12Resource* buffer = g_nr.meterReadback[slot];

    if (buffer == nullptr)
        return;

    void* mapped = nullptr;
    D3D12_RANGE range { 0, kMeterBytes };

    if (FAILED(buffer->Map(0, &range, &mapped)) || mapped == nullptr)
        return;

    const float* src = (const float*) mapped;
    std::vector<float> logs;
    logs.reserve(kDlssNrMeterGrid * kDlssNrMeterGrid);

    // Tile 0 carries the exposure courier's value, not a tile mean; it is skipped.
    for (unsigned int i = 1; i < kDlssNrMeterGrid * kDlssNrMeterGrid; ++i)
    {
        if (std::isfinite(src[i]) && src[i] > 1e-12f)
            logs.push_back(std::log2(src[i]));
    }

    D3D12_RANGE nothingWritten { 0, 0 };
    buffer->Unmap(0, &nothingWritten);

    if (logs.size() < 64)
        return;

    const size_t lo = logs.size() / 20;
    const size_t hi = logs.size() - 1 - logs.size() / 20;
    std::nth_element(logs.begin(), logs.begin() + lo, logs.end());
    const float lowCut = logs[lo];
    std::nth_element(logs.begin(), logs.begin() + hi, logs.end());
    const float highCut = logs[hi];

    double sum = 0.0;

    for (float v : logs)
        sum += std::clamp(v, lowCut, highCut);

    const float meanLuma = std::exp2((float) (sum / logs.size()));

    // WhitePointForMean caps at 10000 for its own purposes; the auto path needs the room some games
    // ask for (Control wants thousands in daylight).
    const float encoded = powf(kTargetEncodedMean, 2.2f);
    const float target = std::clamp(meanLuma / (encoded / (1.0f - encoded)), 0.01f, 65536.0f);
    const float targetLog = std::log2(target);
    g_nr.autoWhiteMeasured = target;

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    // Only the very first reading is taken whole. A reset used to snap too, but a reset is where the
    // fades are: the game cuts to black, the white point snapped to the black, and the next scene was
    // shown to the model blown out while the value climbed back -- a flash at every cut.
    (void) snap;

    if (!g_nr.autoWhiteValid || g_nr.autoWhiteSnap)
    {
        if (!g_nr.autoWhiteValid)
            g_nr.autoWhiteLog = targetLog;

        g_nr.autoWhiteValid = true;
        g_nr.autoWhiteSnap = false;
        g_nr.autoWhiteDarkFor = 0.0;
        g_nr.autoWhiteLast = now;
        return;
    }

    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const double dt = std::clamp((double) (now.QuadPart - g_nr.autoWhiteLast.QuadPart) / f.QuadPart, 0.0, 0.25);
    g_nr.autoWhiteLast = now;

    // A scene suddenly five stops or more darker than the value in use is a fade, a loading screen or a
    // menu far more often than a place: the value is held through it, and only follows once the dark
    // has lasted two seconds (a real cave, a night interior).
    if (targetLog < g_nr.autoWhiteLog - 5.0f)
    {
        g_nr.autoWhiteDarkFor += dt;

        if (g_nr.autoWhiteDarkFor < 2.0)
            return;
    }
    else
    {
        g_nr.autoWhiteDarkFor = 0.0;
    }

    // An eye adapting, not a meter jumping, and slower than it was (0.4 s): the white point decides what
    // the model is shown for the whole frame, so every lunge of it -- the sky panning into view -- made
    // the model's whole answer pump. About a second toward brighter, two toward darker, and never more
    // than three stops a second whatever the scene does.
    //
    // And a dead band, as a camera's exposure lock has: while the scene stays within 0.4 stop of the value
    // in use, the value does not move at all. Every small drift of the scene's average while walking
    // otherwise nudged what the model was shown, and the model's whole answer trembled with it.
    const float deadBand = 0.4f;
    const float excess = targetLog - g_nr.autoWhiteLog;

    if (std::abs(excess) <= deadBand)
        return;

    const float goal = targetLog - (excess > 0.0f ? deadBand : -deadBand);
    const float tau = targetLog > g_nr.autoWhiteLog ? 0.8f : 1.6f;
    const float a = 1.0f - (float) std::exp(-dt / tau);
    const float maxStep = 3.0f * (float) dt;
    g_nr.autoWhiteLog += std::clamp((goal - g_nr.autoWhiteLog) * a, -maxStep, maxStep);
}

// Forget everything the meter knows, so nothing read before this moment can be believed after it.
//
// The exposure is written only inside the block that dispatches the meter, and that block does not
// run while the option is off. Nothing used to clear any of this when it stopped, so the reading
// simply froze: switching the option back on returned the value from whenever it was switched off,
// and ResolveWhitePoint took it as current because a held value is exactly what it expects to see.
// GTA V's exposure spans 0.127 to 0.511 in one session, so re-enabling in different light handed the
// encode a white point up to 4x wrong -- which trips the soft knee, scales the model's answer away
// and leaves its hue behind. That is the colour cast, and it looked random because it depends on the
// light at the moment of the PREVIOUS switch-off, which nothing on screen shows.
//
// The readback ring made it worse. `meterFrames` also only advances inside that block, so the four
// slots kept their contents and their valid flags across the gap, and the first frames after
// re-enabling consumed buffers written before it as though they had just arrived.
//
// Zero is not a fallback value here, it is the absence of one: ResolveWhitePoint's `> 1e-6f` guard
// fails and the manual slider is used, which is what a game supplying no exposure already gets.
void InvalidateExposureMeter()
{
    g_nr.gameExposure = 0.0f;

    for (bool& valid : g_nr.meterExposureValid)
        valid = false;

    // Re-arms the `< 4` guard in ConsumeMeterReadback, so nothing is read back until four frames
    // have genuinely been queued since this point.
    g_nr.meterFrames = 0;
}

// Turns what the meter saw into the divisor the encode uses, or falls back to the slider.
//
// `cut` says the exposure may jump rather than drift, and it is the difference between this working
// and not. GTA V's character switch pulls the camera up through the sky: a linear HDR buffer's sky is
// tens of times brighter than the ground, the proxy clips to flat white, and the frame blows out until
// the camera comes back down. Easing across that at two percent a frame takes three and a half
// seconds, which is longer than the transition -- so a meter that only eases would lag through the
// whole thing and fix nothing.
//
// So a cut snaps and a drift eases. Walking out of a cave is a drift; a camera cut is not, and
// pretending otherwise to avoid pumping just moves the failure somewhere more visible.
// The source actually in use. Automatic (3) gives way to the game's own exposure (1) once the game has
// handed one over and while it still reads as a real exposure: two adaptations on one picture pump. Latched
// on "ever offered", not "offered this frame", so a game dropping the texture on a transition does not flip
// the source back and forth -- source 1 already holds the last reading across those gaps.
uint32_t EffectiveWhitePointSource(const Config& cfg)
{
    const uint32_t source = cfg.DlssNrWhitePointSource.value_or_default();

    if (source == 3 && cfg.DlssNrAutoFollowsGameExposure.value_or_default() && g_nr.exposureEverOffered &&
        !g_nr.exposure.Lost())
        return 1;

    return source;
}

float ResolveWhitePoint(const Config& cfg, bool isHdrBuffer)
{
    const float slider = cfg.DlssNrWhitePointScale.value_or_default();
    const uint32_t source = EffectiveWhitePointSource(cfg);

    // A frame the game already tone mapped is display-referred: white is at 1 by definition and there
    // is nothing to measure. The slider stays available as a manual exposure on that path.
    if (!isHdrBuffer)
        return slider;

    // The game's own exposure, where it supplies one.
    //
    // Exposure is the step that makes a cave and a field comparable: the renderer works in arbitrary
    // scene-referred units and multiplies by this before tone mapping, which is precisely why one
    // fixed paper white cannot serve both. FSR spells the relationship out -- frame / preExposure *
    // exposure -- so undoing it gives the divisor this pass wants, and paper white becomes a constant
    // on top rather than a value chasing the scene.
    //
    // Unlike anything measured off the frame this cannot be moved by what the pass writes, which is
    // what killed the statistical meter. It is the game's number, decided upstream.
    //
    // Held across the frames where the texture is absent -- GTA V dropped it three times in one
    // session -- because falling back to a default on those frames is a flicker, not a fallback.
    // The scan's anchor, where the game supplies no exposure of its own.
    //
    // Only ratios are used, so the units of the buffer never have to be known -- which is the whole
    // reason this is anchored rather than absolute. The anchor is the user's own white point at the
    // moment they pressed the button; everything after that is the scan moving it.
    //
    // Deliberately below the exposure texture in priority and mutually exclusive with it in the
    // menu. A game that hands over a real exposure has no business being driven by a buffer found by
    // its shape, and two sources fighting over one number is the class of bug worth making
    // unreachable rather than merely unlikely.
    // Automatic: the scene's own average, times the user's trim.
    if (source == 3 && g_nr.autoWhiteValid)
    {
        const float trim = std::clamp(cfg.DlssNrWhitePointTrim.value_or_default(), 0.25f, 4.0f);
        return std::clamp(std::exp2(g_nr.autoWhiteLog) * trim, 0.01f, 65536.0f);
    }

    // The game's exposure has just been dropped and the first measure of the picture comes four frames later: the last light
    // that made sense, rather than the slider, which has nothing to do with the scene.
    if (source == 3 && g_nr.exposure.Lost() && g_nr.exposure.Last() > 0.0f)
        return std::clamp(g_nr.exposure.Last() * std::clamp(cfg.DlssNrWhitePointTrim.value_or_default(), 0.25f, 4.0f), 0.01f,
                          4096.0f);

    if (source == 2)
    {
        // Multi-point: one or more calibration points the user placed, interpolated in log space by
        // the current scan value. One point is the original ratio law; more fit the buffer's actual
        // relationship so the white point holds across the whole range, not only near one anchor.
        const float w = DlssNr::ExposureScan::AnchoredWhitePoint(
            DlssNr::ExposureScan::BestValue(), cfg.DlssNrScanInverted.value_or_default(),
            cfg.DlssNrScanTrim.value_or_default());

        if (w > 0.0f)
            return w;
    }

    if (source == 1 && g_nr.gameExposure > 1e-6f && !g_nr.exposure.Lost())
    {
        // Its own setting, not the manual divisor. See Config: they are different quantities with
        // different units and different sensible ranges, and sharing one value meant adjusting the
        // trim destroyed the divisor somebody had found by hand.
        //
        // Still bounded at the point of use rather than only in the menu that draws it.
        //
        // Bounding it at the slider would have been cosmetic: someone who found 64 by hand on the
        // manual path and then switched the exposure source on keeps that 64 in their ini, and the
        // composition would go on reading it until they happened to touch the control. The picture
        // would be wrong for a reason the menu was no longer showing.
        //
        // Their value is left in the config untouched, so switching back to manual restores the
        // number they arrived at. It is only what this path consumes that is limited.
        const float trim = std::clamp(cfg.DlssNrWhitePointTrim.value_or_default(), 0.25f, 4.0f);

        return std::clamp(g_nr.gamePreExposure / g_nr.gameExposure * trim, 0.01f, 4096.0f);
    }

    // Otherwise the slider, and only the slider.
    //
    // Measuring white from the frame was tried and removed. It could not be made to work because the
    // pass writes the frame it measures: in Enshrouded one session walked the divisor from 0.010 to
    // 97.910, and toggling NR at a fixed spot read 41.31 off and 0.46 on. Two attempts to damp it --
    // a relative lit threshold, then a rate limit with a cut snap -- both treated a coupled system as
    // a noisy one and neither held. A constant cannot do that, which is the whole argument for it,
    // and is what RenoDX has always done.
    return slider;
}

ID3D12Resource* CreateScratch(ID3D12Device* device, DXGI_FORMAT format, unsigned int width,
                              unsigned int height)
{
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC desc {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    // The model writes its result, so the destination has to be a UAV.
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ID3D12Resource* res = DlssNr::Ahead::The().Take(device, desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    if (res == nullptr)
        device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&res));

    if (res != nullptr)
        res->SetName(L"DLSS 5 surface");

    return res;
}

void Barrier(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* res, D3D12_RESOURCE_STATES from,
             D3D12_RESOURCE_STATES to)
{
    if (from == to)
        return;

    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    cmdList->ResourceBarrier(1, &b);
}

// A typeless resource cannot be viewed, and NGX builds its own views with nothing to tell it which
// format to use. Depth is very often declared typeless, so the typed member of the same family is
// substituted; CopyResource accepts that as a destination for the typeless original.
DXGI_FORMAT TypedGuideFormat(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R24G8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    // Colour formats, for pre-SR's copy of the game's colour.
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    default:
        return f;
    }
}

bool IsTypeless(DXGI_FORMAT f) { return TypedGuideFormat(f) != f; }

// Creates a typed twin of a guide buffer, matching everything but the format.
ID3D12Resource* CreateGuideClone(ID3D12Device* device, ID3D12Resource* source)
{
    D3D12_RESOURCE_DESC desc = source->GetDesc();
    desc.Format = TypedGuideFormat(desc.Format);
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    ID3D12Resource* res = nullptr;
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                    nullptr, IID_PPV_ARGS(&res));
    return res;
}

// Hands back something the model can actually read: the guide itself when it is typed, or a typed copy
// of it when it is not. NGX requires its inputs in NON_PIXEL_SHADER_RESOURCE at evaluate time, which is
// a documented contract rather than a guess about any one game's frame graph, so that is the state
// transitioned away from and back to here.
// Freezing is a diagnostic, and it reuses this function because the clone it already keeps is
// exactly the thing a frozen guide is: a private copy the model reads instead of the live resource.
// Freezing is then not a new mechanism but the absence of one -- stop refreshing the copy.
//
// A frozen guide is valid data that is wrong for this frame, which is a far better probe than a
// constant would be. A constant is degenerate and a model may special-case it; stale depth is
// ordinary depth that simply disagrees with the picture, and anything reading it has to notice.
// Hands back something the model can actually read: the guide itself when it is typed, or a typed
// copy of it when it is not. NGX requires its inputs in NON_PIXEL_SHADER_RESOURCE at evaluate time,
// which is a documented contract rather than a guess about any one game's frame graph, so that is
// the state transitioned away from and back to here.
ID3D12Resource* ReadableGuide(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList,
                              ID3D12Resource* source, ID3D12Resource** clone)
{
    if (source == nullptr || !IsTypeless(source->GetDesc().Format))
        return source;

    // A dynamic-resolution game reallocates its depth and motion vectors as the render size moves, so
    // the clone made for the old size no longer matches -- and CopyResource demands identical
    // dimensions. Copying a 1970x1108 source into a 984x554 clone is undefined and removes the device,
    // which is the DRS crash. Rebuild the clone whenever the source's shape has changed under it.
    if (*clone != nullptr)
    {
        const D3D12_RESOURCE_DESC have = (*clone)->GetDesc();
        const D3D12_RESOURCE_DESC want = source->GetDesc();

        if (have.Width != want.Width || have.Height != want.Height ||
            have.Format != TypedGuideFormat(want.Format))
        {
            // Retired, not released: the previous copy may still be in flight on the game's queue.
            ParkNrResource(*clone);
        }
    }

    if (*clone == nullptr)
    {
        *clone = CreateGuideClone(device, source);

        if (*clone == nullptr)
            return nullptr;

        LOG_DEBUG("DLSS-NR cloned a typeless guide as format {}",
                  (int) TypedGuideFormat(source->GetDesc().Format));
    }

    Barrier(cmdList, source, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmdList->CopyResource(*clone, source);
    Barrier(cmdList, source, D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(cmdList, *clone, D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return *clone;
}

// The upscaler's own names differ between super resolution and ray reconstruction, and only one set is
// present on any given block.
// Whether a surface can physically hold linear HDR.
//
// Only a float format can: linear light is open-ended and runs far past 1.0, which a normalised
// integer surface cannot represent. An 8-bit UNORM frame is finished, display-referred output, and
// so is a 10-bit one -- HDR10 is PQ-encoded, which is display-referred too.
//
// The game's IsHDR flag is a statement of intent that is not always true, and believing it over a
// format that cannot hold linear light means encoding an already-encoded frame a second time.
bool FormatCanHoldLinearHdr(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return true;
    default:
        return false;
    }
}

ID3D12Resource* GetResource(NVSDK_NGX_Parameter* params, const char* a, const char* b)
{
    ID3D12Resource* res = nullptr;

    if (params->Get(a, &res) == NVSDK_NGX_Result_Success && res != nullptr)
        return res;

    res = nullptr;

    if (params->Get(b, &res) == NVSDK_NGX_Result_Success && res != nullptr)
        return res;

    // The same key again, as a plain pointer.
    //
    // NVSDK_NGX_Parameter has a typed setter per resource kind and an untyped one, and on a real NGX
    // parameter block those are separate slots: what goes in through Set(name, void*) does not come
    // back out of Get(name, ID3D12Resource**). A game running its own D3D12 upscaler sets these
    // typed, so the typed read above is enough and always was.
    //
    // Both of OptiScaler's bridges write them untyped. IFeature_Dx11wDx12 and IFeature_VkwDx12 turn
    // the game's D3D11 textures or Vulkan images into D3D12 resources and hand them over with
    // Set(name, (void*) resource) -- so the typed read came back null a few lines after the resource
    // had been written, and the pass quietly did nothing. That is the whole reason this never ran in
    // a DirectX 11 or Vulkan game.
    void* untyped = nullptr;

    if (params->Get(a, &untyped) == NVSDK_NGX_Result_Success && untyped != nullptr)
        return static_cast<ID3D12Resource*>(untyped);

    untyped = nullptr;

    if (params->Get(b, &untyped) == NVSDK_NGX_Result_Success && untyped != nullptr)
        return static_cast<ID3D12Resource*>(untyped);

    return nullptr;
}

// A change has to hold still before it is acted on: a slider being dragged reports a new value every
// frame, and each one would otherwise mean a new model.
constexpr unsigned long long kSettleFrames = 30;

// The extras the official integration sets: global tone (read at create) and the interface inputs.
// Written before every create and evaluate, nulls included, so nothing stale ever sits in the block.
// Async compute feasibility probe. Running the model on a compute queue of our own, in parallel with the
// game's rendering, only works if NGX accepts a feature built and evaluated on a COMPUTE command list. This
// answers that, once, without touching the normal pass: a separate feature on blank inputs of our own,
// recorded on our own compute list, executed on our own compute queue and waited for here (one hitch). The
// log says whether the feature was built, what the evaluate returned, whether the GPU finished, whether the
// device survived, and how long the model took on that queue.
void SetExtras(const Config& cfg, ID3D12Resource* ui, ID3D12Resource* backbuffer, unsigned int uiWidth,
               unsigned int uiHeight, unsigned int bbWidth, unsigned int bbHeight);

void RunAsyncProbe(ID3D12Device* device, const Config& cfg, DXGI_FORMAT format, unsigned int w, unsigned int h,
                   unsigned int gw, unsigned int gh)
{
    g_asyncProbeWanted = false;
    LOG_INFO("DLSS-NR async probe: model {}x{}, guides {}x{}, format {}", w, h, gw, gh, (int) format);

    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    ID3D12QueryHeap* stamps = nullptr;
    ID3D12Resource* stampsBack = nullptr;
    ID3D12Resource* in = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* motion = nullptr;
    ID3D12Resource* out = nullptr;
    void* feature = nullptr;
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    auto cleanup = [&]()
    {
        if (feature != nullptr && g_nr.release != nullptr)
            g_nr.release(feature);

        for (ID3D12Resource* r : { in, depth, motion, out, stampsBack })
        {
            if (r != nullptr)
                r->Release();
        }

        if (stamps != nullptr)
            stamps->Release();

        if (list != nullptr)
            list->Release();

        if (alloc != nullptr)
            alloc->Release();

        if (fence != nullptr)
            fence->Release();

        if (queue != nullptr)
            queue->Release();

        if (done != nullptr)
            CloseHandle(done);
    };

    D3D12_COMMAND_QUEUE_DESC qd {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;

    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&alloc))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alloc, nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
    {
        LOG_ERROR("DLSS-NR async probe: could not create a compute queue, list or fence");
        cleanup();
        return;
    }

    D3D12_QUERY_HEAP_DESC hd {};
    hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    hd.Count = 2;
    device->CreateQueryHeap(&hd, IID_PPV_ARGS(&stamps));

    {
        D3D12_HEAP_PROPERTIES rb {};
        rb.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 16;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                        IID_PPV_ARGS(&stampsBack));
    }

    in = CreateScratch(device, format, w, h);
    depth = CreateScratch(device, DXGI_FORMAT_R32_FLOAT, gw, gh);
    motion = CreateScratch(device, DXGI_FORMAT_R16G16_FLOAT, gw, gh);
    out = CreateScratch(device, format, w, h);

    auto snippet = Util::FindFilePath(g_dllDir, "nvngx_dlssnr.dll");

    if (!snippet.has_value())
        snippet = Util::FindFilePath(Util::ExePath().remove_filename(), "nvngx_dlssnr.dll");

    if (in == nullptr || depth == nullptr || motion == nullptr || out == nullptr || !snippet.has_value() ||
        g_nr.create == nullptr || g_nr.evaluate == nullptr)
    {
        LOG_ERROR("DLSS-NR async probe: no inputs or no runtime");
        cleanup();
        return;
    }

    // Inputs as the model reads them; all three states are allowed on a compute queue.
    Barrier(list, in, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(list, depth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(list, motion, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    SetExtras(cfg, nullptr, nullptr, 0, 0, 0, 0);
    feature = g_nr.create(snippet->wstring().c_str(), State::Instance().NVNGX_ApplicationDataPath.c_str(), device, list,
                          g_nr.capabilityParams, w, h, (int) cfg.DlssNrPreset.value_or_default(),
                          cfg.DlssNrIntensity.value_or_default(), (int) EffStyle(cfg),
                          cfg.DlssNrLocalStructure.value_or_default(), cfg.DlssNrLocalTone.value_or_default(),
                          cfg.DlssNrSkinStructure.value_or_default(), cfg.DlssNrAutoMask.value_or_default() ? 1 : 0, 1);

    if (feature == nullptr)
    {
        LOG_ERROR("DLSS-NR async probe: the feature could NOT be built on a compute command list");
        list->Close();
        cleanup();
        return;
    }

    if (stamps != nullptr)
        list->EndQuery(stamps, D3D12_QUERY_TYPE_TIMESTAMP, 0);

    const int result = g_nr.evaluate(list, feature, g_nr.capabilityParams, in, depth, motion, out, w, h, gw, gh,
                                     g_nr.guideDepthInverted ? 1 : 0, 1, cfg.DlssNrIntensity.value_or_default(),
                                     (int) EffStyle(cfg), cfg.DlssNrLocalStructure.value_or_default(),
                                     cfg.DlssNrLocalTone.value_or_default(), cfg.DlssNrSkinStructure.value_or_default(),
                                     cfg.DlssNrAutoMask.value_or_default() ? 1 : 0, 1.0f, 1.0f);

    if (stamps != nullptr && stampsBack != nullptr)
    {
        list->EndQuery(stamps, D3D12_QUERY_TYPE_TIMESTAMP, 1);
        list->ResolveQueryData(stamps, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, stampsBack, 0);
    }

    const HRESULT closed = list->Close();
    bool finished = false;

    if (SUCCEEDED(closed))
    {
        ID3D12CommandList* lists[] = { list };
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence, 1);
        fence->SetEventOnCompletion(1, done);
        finished = WaitForSingleObject(done, 5000) == WAIT_OBJECT_0;
    }

    const HRESULT removed = device->GetDeviceRemovedReason();
    double ms = -1.0;
    UINT64 freq = 0;

    if (finished && stampsBack != nullptr && SUCCEEDED(queue->GetTimestampFrequency(&freq)) && freq != 0)
    {
        UINT64* t = nullptr;
        D3D12_RANGE r { 0, 16 };

        if (SUCCEEDED(stampsBack->Map(0, &r, (void**) &t)) && t != nullptr)
        {
            if (t[1] >= t[0])
                ms = (double) (t[1] - t[0]) * 1000.0 / (double) freq;

            D3D12_RANGE none { 0, 0 };
            stampsBack->Unmap(0, &none);
        }
    }

    LOG_INFO("DLSS-NR async probe: feature built on a compute list, evaluate returned {} ({}), list close 0x{:X}, "
             "GPU {}, device {} (0x{:X}), model on the compute queue {:.2f} ms",
             result, NgxResultName((unsigned int) result), (uint32_t) closed, finished ? "finished" : "DID NOT FINISH",
             removed == S_OK ? "fine" : "REMOVED", (uint32_t) removed, ms);

    cleanup();
}

// ---------------------------------------------------------------------------------------------
// CacheAsync: the model on a compute queue of our own.
//
// On the frame the model would run on (the launch), its evaluate is recorded on our list instead, against
// copies of the guides (the game rewrites its own), and the frame shows the carried edit as a cached frame
// does. The list goes to our queue at the next frame, behind a fence the game's queue signals after everything
// it has been given by then -- the launch frame included -- so the model runs alongside that next frame. The
// frame after it (the landing) makes the game's queue wait for the model, which has normally long finished,
// composes the answer with the launch frame into a texture of ours and hands it to the edit cache, which
// carries it to the frame on screen along the motion since and stores it as on a frame the model runs.
//
// The model's cost leaves the game's queue; the price is two frames of latency on its answer, which the
// cache's reprojection carries. There is one feature, built on our queue while this runs (AsyncBuildMain), and
// rebuilt on the game's list -- the model in step, as without this -- whenever a condition is missing: before
// the upscaler, more than one pass, a model above 100%, an instrument on.
// ---------------------------------------------------------------------------------------------

// Lets everything go. Waits for our queue first (a second at most): nothing of ours may be freed under it.
void AsyncDestroy()
{
    if (g_async.modelDone != nullptr && g_async.doneValue > 0 &&
        g_async.modelDone->GetCompletedValue() < g_async.doneValue)
    {
        if (HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr))
        {
            if (SUCCEEDED(g_async.modelDone->SetEventOnCompletion(g_async.doneValue, done)))
                WaitForSingleObject(done, 1000);

            CloseHandle(done);
        }
    }

    for (ID3D12Resource** r : { &g_async.output, &g_async.depth, &g_async.motion, &g_async.keep, &g_async.composed,
                                &g_async.stampsBack })
    {
        if (*r != nullptr)
        {
            (*r)->Release();
            *r = nullptr;
        }
    }

    if (g_async.stamps != nullptr)
        g_async.stamps->Release();

    if (g_async.list != nullptr)
        g_async.list->Release();

    for (auto*& a : g_async.alloc)
    {
        if (a != nullptr)
            a->Release();

        a = nullptr;
    }

    if (g_async.inputsReady != nullptr)
        g_async.inputsReady->Release();

    if (g_async.modelDone != nullptr)
        g_async.modelDone->Release();

    if (g_async.queue != nullptr)
        g_async.queue->Release();

    g_async.stamps = nullptr;
    g_async.list = nullptr;
    g_async.inputsReady = nullptr;
    g_async.modelDone = nullptr;
    g_async.queue = nullptr;
    g_async.phase = 0;
    g_async.held = false;
}

bool AsyncEnsureQueue(ID3D12Device* device)
{
    if (g_async.queue != nullptr)
        return true;

    if (g_async.broken)
        return false;

    D3D12_COMMAND_QUEUE_DESC qd {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;

    bool ok = SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_async.queue)));

    for (auto*& a : g_async.alloc)
        ok = ok && SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&a)));

    ok = ok && SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, g_async.alloc[0], nullptr,
                                                   IID_PPV_ARGS(&g_async.list)));
    ok = ok && SUCCEEDED(g_async.list->Close());
    ok = ok && SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_async.inputsReady)));
    ok = ok && SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_async.modelDone)));

    if (!ok)
    {
        AsyncDestroy();
        g_async.broken = true;
        g_async.why = "no compute queue could be created";
        LOG_ERROR("DLSS-NR async: {}; the model runs in step", g_async.why);
        return false;
    }

    g_async.queue->SetName(L"DLSS-NR model (CacheAsync)");

    // The model's time on our queue, for the overlay. Optional.
    D3D12_QUERY_HEAP_DESC hd {};
    hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    hd.Count = 2 * AsyncState::kStampSlots;

    if (SUCCEEDED(device->CreateQueryHeap(&hd, IID_PPV_ARGS(&g_async.stamps))))
    {
        D3D12_HEAP_PROPERTIES rb {};
        rb.Type = D3D12_HEAP_TYPE_READBACK;

        D3D12_RESOURCE_DESC bd {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 2 * AsyncState::kStampSlots * sizeof(UINT64);
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        if (FAILED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&g_async.stampsBack))))
        {
            g_async.stampsBack = nullptr;
            g_async.stamps->Release();
            g_async.stamps = nullptr;
        }
    }
    else
    {
        g_async.stamps = nullptr;
    }

    LOG_INFO("DLSS-NR async: compute queue ready");
    return true;
}

// Whether this frame may run the model in the background, and when it is asked for and may not, why.
bool AsyncWanted(const Config& cfg, float workScale)
{
    if (!cfg.DlssNrCacheAsync.value_or_default() || g_async.broken)
        return false;

    const char* why = nullptr;

    if (!EffCache(cfg))
        why = "needs the edit cache";
    else if (g_preSrDispatch)
        why = "runs after the upscaler only";
    else if (workScale > 1.0f)
        why = "not with a model above 100%";
    else if (EffPasses(cfg) > 1)
        why = "one pass only";
    else if (cfg.DlssNrHoldFrame.value_or_default() || cfg.DlssNrCompare.value_or_default() != 0 ||
             cfg.DlssNrDebugView.value_or_default() != 0 || cfg.DlssNrUseProxy.value_or_default() ||
             g_capture.isActive() || (g_cache != nullptr && g_cache->DumpActive()))
        why = "stands aside while an instrument is on";

    g_async.why = why != nullptr ? why : "";
    return why == nullptr;
}

// Our queue, the game's, and the frame-sized textures: all a launch or a landing needs but the feature.
bool AsyncReady(ID3D12Device* device, ID3D12CommandQueue* timingQueue, DXGI_FORMAT format, unsigned int width,
                unsigned int height)
{
    if (!AsyncEnsureQueue(device))
        return false;

    // The queue the game submits the upscaler's list on: the one it says, or the one it presents with.
    auto* gameQueue =
        timingQueue != nullptr ? timingQueue : (ID3D12CommandQueue*) State::Instance().currentCommandQueue;

    if (gameQueue == nullptr)
    {
        g_async.why = "the game's queue is not known";
        return false;
    }

    // A run in flight keeps the queue it was launched on.
    if (g_async.phase == 0)
        g_async.gameQueue = gameQueue;

    for (ID3D12Resource** r : { &g_async.keep, &g_async.composed })
    {
        if (*r != nullptr)
        {
            const D3D12_RESOURCE_DESC d = (*r)->GetDesc();

            if ((unsigned int) d.Width != width || d.Height != height || d.Format != format)
                ParkNrResource(*r);
        }

        if (*r == nullptr)
            *r = CreateScratch(device, format, width, height);

        if (*r == nullptr)
        {
            g_async.why = "no memory for its textures";
            return false;
        }
    }

    return true;
}

// The launch frame's proxy and frame back to rest, and no run in flight.
void AsyncRelease(ID3D12GraphicsCommandList* cmdList)
{
    if (g_async.held)
    {
        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        if (g_nr.colorCopy != nullptr)
            Barrier(cmdList, g_nr.colorCopy, read, rest);

        if (g_nr.hdrCopy != nullptr)
            Barrier(cmdList, g_nr.hdrCopy, read, rest);

        if (g_async.reduced && g_nr.colorSmall != nullptr)
            Barrier(cmdList, g_nr.colorSmall, read, rest);

        g_async.held = false;
    }

    g_async.phase = 0;
}

// A run that can no longer land is let go. The game's queue waits for it -- nothing after may touch what it
// reads before it is done -- and the model starts again from nothing the next time it runs here.
void AsyncAbandon(ID3D12GraphicsCommandList* cmdList)
{
    if (g_async.phase == 2 && g_async.gameQueue != nullptr)
        g_async.gameQueue->Wait(g_async.modelDone, g_async.job);

    AsyncRelease(cmdList);
    g_nr.reset = true;
}

// The run recorded on the last frame goes to our queue, behind a fence the game's queue signals after all it has
// been given so far -- the launch frame's list included, since a game submits a frame before it records the
// next. The model then runs alongside the rest of this frame.
void AsyncSubmit()
{
    if (g_async.phase != 1 || g_async.gameQueue == nullptr)
        return;

    g_async.gameQueue->Signal(g_async.inputsReady, ++g_async.inputsValue);
    g_async.queue->Wait(g_async.inputsReady, g_async.inputsValue);

    ID3D12CommandList* lists[] = { g_async.list };
    g_async.queue->ExecuteCommandLists(1, lists);
    g_async.queue->Signal(g_async.modelDone, ++g_async.doneValue);

    g_async.job = g_async.doneValue;
    g_async.allocDone[g_async.allocCur] = g_async.job;
    g_async.stampJob[g_async.stampSlot] = g_async.job;
    g_async.stampSlot = (g_async.stampSlot + 1) % AsyncState::kStampSlots;
    g_async.phase = 2;
}

// The model's time on our queue, from the runs that have finished.
void AsyncReadStamps()
{
    UINT64 frequency = 0;

    if (g_async.stampsBack == nullptr || g_async.modelDone == nullptr ||
        FAILED(g_async.queue->GetTimestampFrequency(&frequency)) || frequency == 0)
        return;

    const UINT64 done = g_async.modelDone->GetCompletedValue();

    for (unsigned int s = 0; s < AsyncState::kStampSlots; ++s)
    {
        if (g_async.stampJob[s] == 0 || done < g_async.stampJob[s])
            continue;

        D3D12_RANGE range { 2 * s * sizeof(UINT64), (2 * s + 2) * sizeof(UINT64) };
        void* mapped = nullptr;

        if (SUCCEEDED(g_async.stampsBack->Map(0, &range, &mapped)) && mapped != nullptr)
        {
            const UINT64* t = (const UINT64*) mapped + 2 * s;

            if (t[1] > t[0])
            {
                const double ms = (double) (t[1] - t[0]) * 1000.0 / (double) frequency;
                g_async.modelMs = g_async.modelMs <= 0.0 ? ms : g_async.modelMs * 0.9 + ms * 0.1;
            }

            D3D12_RANGE nothing { 0, 0 };
            g_async.stampsBack->Unmap(0, &nothing);
        }

        g_async.stampJob[s] = 0;
    }
}

// Off, or standing aside: the textures go (the queue stays; it costs nothing). Memory matters here -- with a second
// instance of the model beside the main one, Control at 1440p went past a 12 GB card's budget and every frame
// slowed down, the stock pass included.
void AsyncTrim()
{
    for (ID3D12Resource** r : { &g_async.output, &g_async.depth, &g_async.motion, &g_async.keep, &g_async.composed })
        ParkNrResource(*r);
}

// The main feature, built on our compute queue: with CacheAsync the model runs only there, so there is one
// feature and not a second beside it. A feature runs on the kind of queue it was built on; this one is never
// evaluated on the game's list (it is rebuilt there when the background stands aside). The build is executed at
// once on our queue; the first evaluate comes on a later frame, in a later list of the same queue.
// busy: our queue is too far behind to take it now (try again next frame).
// PrivateCreate. The model's creation is recorded into a command list of ours, run on a direct queue of ours and
// waited for, so it is finished before the game's frame ever sees the feature and never sits inside that frame.
// Recorded into the game's list it was a dice roll ("every crash died on a creation frame"), and frame
// generation -- its own queue, more frames in flight -- loaded the dice: re-enabling DLSS 5 before the upscaler
// hung the GPU in The Last of Us. Built once; the wait is a few milliseconds, on the frames the model is rebuilt.
struct PrivateCreator
{
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE done = nullptr;
    UINT64 value = 0;
    bool broken = false;
} g_privCreate;

ID3D12GraphicsCommandList* PrivateCreateBegin(ID3D12Device* device)
{
    auto& p = g_privCreate;

    if (p.broken)
        return nullptr;

    if (p.queue == nullptr)
    {
        D3D12_COMMAND_QUEUE_DESC qd {};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;

        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&p.queue))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&p.alloc))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, p.alloc, nullptr, IID_PPV_ARGS(&p.list))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&p.fence))) ||
            (p.done = CreateEventW(nullptr, FALSE, FALSE, nullptr)) == nullptr)
        {
            LOG_ERROR("DLSS-NR: no queue of our own to create the model on; it is created in the game's frame");
            p.broken = true;
            return nullptr;
        }

        p.queue->SetName(L"DLSS-NR model creation");
        p.list->Close();
    }

    if (FAILED(p.alloc->Reset()) || FAILED(p.list->Reset(p.alloc, nullptr)))
        return nullptr;

    return p.list;
}

// Runs what PrivateCreateBegin's list recorded and waits for it.
bool PrivateCreateEnd()
{
    auto& p = g_privCreate;

    if (FAILED(p.list->Close()))
        return false;

    ID3D12CommandList* lists[] = { p.list };
    p.queue->ExecuteCommandLists(1, lists);
    ++p.value;
    p.queue->Signal(p.fence, p.value);

    if (p.fence->GetCompletedValue() < p.value)
    {
        p.fence->SetEventOnCompletion(p.value, p.done);

        if (WaitForSingleObject(p.done, 5000) != WAIT_OBJECT_0)
        {
            LOG_ERROR("DLSS-NR: the model's creation did not finish on our queue within 5 s");
            return false;
        }
    }

    return true;
}

void* AsyncBuildMain(ID3D12Device* device, const Config& cfg, const wchar_t* snippet, unsigned int workW,
                     unsigned int workH, bool& busy)
{
    busy = false;
    const unsigned int a = (g_async.allocCur + 1) % AsyncState::kAllocators;

    if (g_async.modelDone->GetCompletedValue() < g_async.allocDone[a])
    {
        busy = true;
        return nullptr;
    }

    if (FAILED(g_async.alloc[a]->Reset()) || FAILED(g_async.list->Reset(g_async.alloc[a], nullptr)))
        return nullptr;

    SetExtras(cfg, nullptr, nullptr, 0, 0, 0, 0);
    void* feature = g_nr.create(snippet, State::Instance().NVNGX_ApplicationDataPath.c_str(), device, g_async.list,
                                g_nr.capabilityParams, workW, workH, (int) cfg.DlssNrPreset.value_or_default(),
                                cfg.DlssNrIntensity.value_or_default(), (int) EffStyle(cfg),
                                cfg.DlssNrLocalStructure.value_or_default(), cfg.DlssNrLocalTone.value_or_default(),
                                cfg.DlssNrSkinStructure.value_or_default(),
                                cfg.DlssNrAutoMask.value_or_default() ? 1 : 0, 1);

    const HRESULT closed = g_async.list->Close();

    if (feature == nullptr || FAILED(closed))
    {
        // Its list never ran, so nothing on the GPU refers to it.
        if (feature != nullptr && g_nr.release != nullptr)
            g_nr.release(feature);

        return nullptr;
    }

    ID3D12CommandList* lists[] = { g_async.list };
    g_async.queue->ExecuteCommandLists(1, lists);
    g_async.queue->Signal(g_async.modelDone, ++g_async.doneValue);
    g_async.allocDone[a] = g_async.doneValue;
    g_async.allocCur = a;
    return feature;
}

// A copy of a guide (NON_PIXEL_SHADER_RESOURCE, left so) the game cannot rewrite before the model reads it. The
// copy rests in NON_PIXEL_SHADER_RESOURCE.
bool AsyncSnapshot(ID3D12GraphicsCommandList* cmdList, ID3D12Device* device, ID3D12Resource* src,
                   ID3D12Resource*& snap)
{
    if (src == nullptr)
        return false;

    const D3D12_RESOURCE_DESC want = src->GetDesc();
    bool fresh = false;

    if (snap != nullptr)
    {
        const D3D12_RESOURCE_DESC have = snap->GetDesc();

        if (have.Width != want.Width || have.Height != want.Height || have.Format != TypedGuideFormat(want.Format) ||
            have.MipLevels != want.MipLevels)
            ParkNrResource(snap);
    }

    if (snap == nullptr)
    {
        snap = CreateGuideClone(device, src); // created in COPY_DEST
        fresh = true;

        if (snap == nullptr)
            return false;
    }

    if (!fresh)
        Barrier(cmdList, snap, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);

    Barrier(cmdList, src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmdList->CopyResource(snap, src);
    Barrier(cmdList, src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(cmdList, snap, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return true;
}

// ---- Passes cut in two ----------------------------------------------------------------------------------------------
//
//   frame A   the first half of a pass, on the picture of A; the carried edit on screen
//   frame B   its second half, still on the picture of A, whose guides were kept. A pass that is not the last: what it
//             changed is kept, as of A. The last one: its answer is stored as of A, then carried to B like any other.
//
// What the first half works out stays in the model's own memory on the GPU, which nobody else writes to.

struct CutHeld
{
    unsigned long long at = 0; // the frame of the first half; 0: nothing is waiting
    int pass = 0;
    bool last = false, reset = false, lesser = false, laid = false;
    unsigned int to = 0, steps = 0; // where it was cut, of how many
    const void* packed = nullptr;   // the Periphery that holds what the model is shown
    const void* feature = nullptr;  // the model that did the first half: only that one can do the second
    ID3D12Resource* depth = nullptr;  // the game's
    ID3D12Resource* motion = nullptr;
    ID3D12Resource* merged = nullptr; // the far scenery's put together
    ID3D12Resource* given = nullptr;  // the motion since the model last ran
    ID3D12Resource* composed = nullptr; // that frame with the answer
    bool ownMerged = false, ownGiven = false;
    DlssNrSpread_Dx12::Guides guides {};
    DlssNrCacheInputs in {};
    unsigned int size[2] {}, frame[2] {}, guide[2] {};
    float mv[2] {};
    float whitePoint = 1.0f;
};

CutHeld g_cut;
unsigned long long g_cutWorked = 0; // the last frame an answer came of two halves
bool CutLive() { return g_cutWorked != 0 && g_spreadClock - g_cutWorked <= 12; }

// Where each pass is cut. Its two frames have other work to do as well, not the same: the cut moves until they take the same
// time. How long the steps take, of a pass of 7.9 ms (RTX 3070, 1920x1080 with Periphery), says how far.
constexpr int kCutSteps = 82;
constexpr unsigned short kCutUs[kCutSteps] = {
    50, 2, 868, 212, 221, 187, 192, 172, 162, 172, 177, 50, 16, 61, 24, 42, 25, 63, 16, 14,
    6, 85, 69, 54, 29, 21, 84, 66, 57, 30, 22, 83, 67, 57, 29, 23, 83, 66, 58, 29,
    21, 83, 65, 59, 29, 21, 84, 65, 58, 29, 22, 82, 66, 57, 29, 21, 83, 65, 59, 29,
    20, 5, 26, 52, 19, 67, 16, 44, 29, 73, 21, 203, 163, 189, 145, 213, 176, 232, 210, 1022,
    46, 124
};

struct CutPlace
{
    unsigned int at = 0;   // 0: not known yet
    double sum[2] {};
    int count[2] {};
    int skip = 0;
};

CutPlace g_cutPlace[3]; // the first pass, the middle one, the last

unsigned int CutAt(int place, unsigned int steps)
{
    CutPlace& c = g_cutPlace[place];

    if (steps != kCutSteps)
        return steps != 0 ? steps / 2 : kCutSteps / 2;

    if (c.at == 0)
        c.at = 48;

    return c.at;
}

// The time of one frame, and which half was on it.
void CutTune(int kind, double ms)
{
    const int place = kind == 4 || kind == 7 ? 0 : kind == 6 || kind == 9 ? 1 : 2;
    const int half = kind == 4 || kind == 6 || kind == 8 ? 0 : 1;
    CutPlace& c = g_cutPlace[place];

    if (c.at == 0 || ms <= 0.0 || ms > 60.0)
        return;

    if (c.skip > 0)
    {
        --c.skip;
        return;
    }

    c.sum[half] += ms;
    ++c.count[half];

    if (c.count[0] < 16 || c.count[1] < 16)
        return;

    double off = 0.7 * 0.5 * (c.sum[0] / c.count[0] - c.sum[1] / c.count[1]);
    c.sum[0] = c.sum[1] = 0.0;
    c.count[0] = c.count[1] = 0;

    if (std::fabs(off) < 0.12)
        return;

    int at = (int) c.at;

    while (off > 0.0 && at > 10)
    {
        const double step = kCutUs[at - 1] * 0.001;

        if (off < step * 0.5)
            break;

        off -= step, --at;
    }

    while (off < 0.0 && at < kCutSteps - 5)
    {
        const double step = kCutUs[at] * 0.001;

        if (-off < step * 0.5)
            break;

        off += step, ++at;
    }

    if (at != (int) c.at)
    {
        LOG_DEBUG("DLSS-NR: pass cut at step {} instead of {}", at, c.at);
        c.at = (unsigned int) at;
        c.skip = 8;
    }
}

// Nothing came of the first half: that pass starts anew, and what it left open is closed.
void CutDrop(ID3D12GraphicsCommandList* cmdList, DlssNrPeriphery_Dx12* periphery)
{
    if (g_cut.at == 0)
        return;

    g_cut.at = 0;

    if (periphery != nullptr && g_cut.packed == periphery)
        periphery->Abandon(cmdList);

    if (g_cut.pass > 0)
        g_nr.passReset[g_cut.pass] = true, g_nr.resizedPass = false;

    if (!g_cut.last && g_spread != nullptr)
        g_spread->Break(g_cut.pass);
}

void CutPark()
{
    for (ID3D12Resource** r : { &g_cut.depth, &g_cut.motion, &g_cut.merged, &g_cut.given, &g_cut.composed })
        ParkNrResource(*r);
}

// The launch: the model's run recorded on our list against copies of this frame's guides, and the proxy and the
// frame held readable for the landing. False holds nothing: the frame is then shown from the cache.
bool AsyncLaunch(ID3D12GraphicsCommandList* cmdList, ID3D12Device* device, const Config& cfg,
                 ID3D12Resource* modelInput, ID3D12Resource* depthIn, ID3D12Resource* motionIn, DXGI_FORMAT format,
                 unsigned int width, unsigned int height, unsigned int workW, unsigned int workH, unsigned int guideW,
                 unsigned int guideH, float mvScaleX, float mvScaleY, bool reduced, bool reset)
{
    if (g_nr.feature == nullptr || !g_nr.featureOnCompute)
        return false;

    // Each allocator comes round every third run, many frames on: one still busy means the GPU is that far behind.
    const unsigned int a = (g_async.allocCur + 1) % AsyncState::kAllocators;

    if (g_async.modelDone->GetCompletedValue() < g_async.allocDone[a])
        return false;

    if (g_async.output != nullptr)
    {
        const D3D12_RESOURCE_DESC d = g_async.output->GetDesc();

        if ((unsigned int) d.Width != workW || d.Height != workH || d.Format != format)
            ParkNrResource(g_async.output);
    }

    if (g_async.output == nullptr)
        g_async.output = CreateScratch(device, format, workW, workH);

    if (g_async.output == nullptr || !AsyncSnapshot(cmdList, device, depthIn, g_async.depth) ||
        !AsyncSnapshot(cmdList, device, motionIn, g_async.motion))
        return false;

    if (FAILED(g_async.alloc[a]->Reset()) || FAILED(g_async.list->Reset(g_async.alloc[a], nullptr)))
        return false;

    const unsigned int s = g_async.stampSlot;
    g_async.stampJob[s] = 0;

    if (g_async.stamps != nullptr)
        g_async.list->EndQuery(g_async.stamps, D3D12_QUERY_TYPE_TIMESTAMP, 2 * s);

    SetExtras(cfg, nullptr, nullptr, 0, 0, 0, 0);
    std::optional<SkinTap> skinTap;
    skinTap.emplace(g_async.list, 0, workW, workH, true);
    const int result = g_nr.evaluate(
        g_async.list, g_nr.feature, g_nr.capabilityParams, modelInput, g_async.depth, g_async.motion,
        g_async.output, workW, workH, guideW, guideH, g_nr.guideDepthInverted ? 1 : 0, reset ? 1 : 0, cfg.DlssNrIntensity.value_or_default(), (int) EffStyle(cfg),
        cfg.DlssNrLocalStructure.value_or_default(), cfg.DlssNrLocalTone.value_or_default(),
        cfg.DlssNrSkinStructure.value_or_default(), cfg.DlssNrAutoMask.value_or_default() ? 1 : 0, mvScaleX, mvScaleY);
    skinTap.reset();

    if (g_async.stamps != nullptr && g_async.stampsBack != nullptr)
    {
        g_async.list->EndQuery(g_async.stamps, D3D12_QUERY_TYPE_TIMESTAMP, 2 * s + 1);
        g_async.list->ResolveQueryData(g_async.stamps, D3D12_QUERY_TYPE_TIMESTAMP, 2 * s, 2, g_async.stampsBack,
                                       2 * s * sizeof(UINT64));
    }

    const HRESULT closed = g_async.list->Close();

    if (result != NVSDK_NGX_Result_Success || FAILED(closed))
    {
        g_async.broken = true;
        g_async.why = "the model refused to run on a compute queue";
        LOG_ERROR("DLSS-NR async: evaluate on our queue returned 0x{:X} ({}), list close 0x{:X}; the model runs "
                  "in step from now on",
                  (uint32_t) result, NgxResultName((unsigned int) result), (uint32_t) closed);
        return false;
    }

    g_async.allocCur = a;
    g_async.phase = 1;
    g_async.launchFrame = g_frames;
    g_async.held = true;
    g_async.heldInput = modelInput;
    g_async.reduced = reduced;
    g_async.format = format;
    g_async.width = width;
    g_async.height = height;
    g_async.workW = workW;
    g_async.workH = workH;
    ++g_async.launches;
    return true;
}

// What the edit cache's GPU budget weighs a model run at in the background: the launch and the landing on the
// game's queue, and the model's own time on ours.
double AsyncRefreshCost() { return g_costRefresh + std::max(0.0, g_costLand - g_costCached) + g_async.modelMs; }

void SetExtras(const Config& cfg, ID3D12Resource* ui, ID3D12Resource* backbuffer, unsigned int uiWidth,
               unsigned int uiHeight, unsigned int bbWidth, unsigned int bbHeight)
{
    if (g_nr.setExtras == nullptr || g_nr.capabilityParams == nullptr)
        return;

    // Global tone is written at the model's own default: the control that exposed it changed nothing
    // that could be seen, and the block persists, so a value still has to be put there.
    g_nr.setExtras(g_nr.capabilityParams, 1.0f, ui, ui, backbuffer,
                   uiWidth, uiHeight, bbWidth, bbHeight);
}

bool TuningMatchesFeature(const Config& cfg)
{
    return g_nr.builtPreset == cfg.DlssNrPreset.value_or_default() &&
           g_nr.builtIntensity == cfg.DlssNrIntensity.value_or_default() &&
           g_nr.builtStyle == EffStyle(cfg) &&
           g_nr.builtLocalStructure == cfg.DlssNrLocalStructure.value_or_default() &&
           g_nr.builtLocalTone == cfg.DlssNrLocalTone.value_or_default() &&
           g_nr.builtSkinStructure == cfg.DlssNrSkinStructure.value_or_default() &&
           g_nr.builtAutoMask == cfg.DlssNrAutoMask.value_or_default();
}

unsigned long long g_modelRuns = 0; // model runs so far
unsigned long long g_modelMadeAt = 0;
int g_modelsMade = 0;

void RecordBuiltTuning(const Config& cfg)
{
    ++g_modelsMade, g_modelMadeAt = g_modelRuns;
    g_nr.builtPreset = cfg.DlssNrPreset.value_or_default();
    g_nr.builtIntensity = cfg.DlssNrIntensity.value_or_default();
    g_nr.builtStyle = EffStyle(cfg);
    g_nr.builtLocalStructure = cfg.DlssNrLocalStructure.value_or_default();
    g_nr.builtLocalTone = cfg.DlssNrLocalTone.value_or_default();
    g_nr.builtSkinStructure = cfg.DlssNrSkinStructure.value_or_default();
    g_nr.builtAutoMask = cfg.DlssNrAutoMask.value_or_default();
}

// Guards the module's state. Every caller is now on the game's render thread, so this is no longer
// holding two threads apart -- but the D3D11-on-D3D12 bridge enters from its own call site, and the
// cost is a CPU-side lock on a path that already records command lists.
std::mutex g_nrMutex;

// Runs the pass inside the same state envelope every other OptiScaler compute pass runs in.
//
// The upscaler's own evaluate is wrapped like this by TryEvaluateOptiFeature: root-signature tracking
// off so the hooks do not record the pass's binds as the game's, heap capture skipped, and RestoreRoot
// afterwards to put the game's compute state back. Neural Rendering ran outside that envelope -- after
// the upscaler had already restored and re-armed -- so it left its own root signature and descriptor
// heaps bound and captured. On an ordinary engine the game rebinds and never notices. On a bindless
// engine (007 First Light, Monster Hunter Wilds, and the rest of the RestoreComputeSig* quirks) the
// game resumes off the pass's bindings and the device is removed.
//
// As RAII so every early return from the pass is covered. RestoreRoot is gated internally on the
// RestoreComputeSignature / RestoreGraphicSignature config, so this is a no-op on games that do not
// ask for it and only acts where it is needed.
struct ScopedNrStateEnvelope
{
    ID3D12GraphicsCommandList* cmd;
    ScopedSkipHeapCapture skipHeap;

    explicit ScopedNrStateEnvelope(ID3D12GraphicsCommandList* c) : cmd(c)
    {
        D3D12Hooks::SetRootSignatureTracking(false);
    }

    ~ScopedNrStateEnvelope()
    {
        D3D12Hooks::RestoreRoot(cmd);
        D3D12Hooks::SetRootSignatureTracking(true);
    }
};

// Around all that DLSS 5 does to the game's list: whatever was put on it outside of an envelope was written down as the game's own, and the
// game would go on with it. Then the game's is put back, and it is said: that is a mistake of ours (the watch over the colours, RE9).
struct GamesRootStays
{
    ID3D12GraphicsCommandList* cmd;
    ID3D12RootSignature* games;

    explicit GamesRootStays(ID3D12GraphicsCommandList* c) : cmd(c), games(c != nullptr ? D3D12Hooks::GamesComputeRoot(c) : nullptr) {}

    ~GamesRootStays()
    {
        if (games == nullptr || D3D12Hooks::GamesComputeRoot(cmd) == games)
            return;

        D3D12Hooks::PutComputeRootBack(cmd, games);
        static bool said = false;

        if (!std::exchange(said, true))
            LOG_ERROR("DLSS-NR: something of ours was left on the game's list as its own; the game's root signature is put back");
    }
};

// Every way out of the pass before it does anything is silent on purpose -- an evaluate that carries
// no depth is normal and would otherwise print every frame forever. That silence is fine until the
// pass does nothing at all and the log has no opinion about why.
//
// So each distinct reason is reported once. Once, not once per frame.
void ReportSkipOnce(const char* reason)
{
    static std::set<std::string> seen;

    if (seen.insert(reason).second)
        LOG_INFO("DLSS-NR did not run: {}", reason);
}

// Defined after the pass; shared by its model path and the edit cache's cached frames.
void FinishPassTiming(ID3D12GraphicsCommandList* cmdList, ID3D12CommandQueue* timingQueue);

// Tile probe (dlssnr-tileprobe.trigger, diagnostics only). Can the model run on PART of the frame, so a scheduler
// could spend it where the picture needs it? It answers three questions on one real frame:
//   cost   -- the model on the whole frame, then features built for 6%, 25% and 56% tiles evaluated through a
//             subrect of the same inputs: the cost curve, and how much of a call is fixed.
//   seams  -- the frame covered by 2x2 tiles (four features, each with its own history), against the full run.
//   history-- one feature roaming the four tiles, reset at each move, then roaming without reset.
// The frame's inputs are copied on the game's list; four frames later everything runs on a direct queue of ours,
// waited for (one hitch), and the outputs are written to dlssnr-tileprobe\ as .npy beside a summary.
// A .npy file, as the edit cache's dump writes them.
bool TileNpy(const std::filesystem::path& path, const char* descr, unsigned int height, unsigned int width,
             unsigned int channels, const unsigned char* data, size_t bytesPerRow, size_t rowPitch)
{
    std::ofstream f(path, std::ios::binary);

    if (!f)
        return false;

    char dict[256];
    snprintf(dict, sizeof(dict), "{'descr': '%s', 'fortran_order': False, 'shape': (%u, %u, %u), }", descr, height,
             width, channels);
    std::string header(dict);
    const size_t total = 10 + header.size() + 1;
    header.append((64 - (total % 64)) % 64, ' ');
    header.push_back('\n');
    const unsigned char magic[8] = { 0x93, 'N', 'U', 'M', 'P', 'Y', 1, 0 };
    f.write((const char*) magic, 8);
    const uint16_t len = (uint16_t) header.size();
    f.write((const char*) &len, 2);
    f.write(header.data(), header.size());

    for (unsigned int y = 0; y < height; ++y)
        f.write((const char*) data + y * rowPitch, bytesPerRow);

    return (bool) f;
}

namespace TileProbe
{
int phase = 0; // 0 idle, 1 inputs copied
unsigned long long snapFrame = 0;
ID3D12Resource* color = nullptr;
ID3D12Resource* depth = nullptr;
ID3D12Resource* motion = nullptr;
DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
unsigned int w = 0, h = 0, gw = 0, gh = 0;
float mvx = 1.0f, mvy = 1.0f;
} // namespace TileProbe

void RunTileProbe(ID3D12Device* device, const Config& cfg);

void TileProbeTick(ID3D12GraphicsCommandList* cmdList, ID3D12Device* device, const Config& cfg,
                   ID3D12Resource* modelInput, ID3D12Resource* depthIn, ID3D12Resource* motionIn, DXGI_FORMAT format,
                   unsigned int w, unsigned int h, unsigned int gw, unsigned int gh, float mvx, float mvy)
{
    using namespace TileProbe;

    if (phase == 1 && g_frames >= snapFrame + 4)
    {
        phase = 0;
        RunTileProbe(device, cfg);
        return;
    }

    if (!g_tileProbeWanted || phase != 0)
        return;

    g_tileProbeWanted = false;

    if (g_nr.evaluateRect == nullptr)
    {
        LOG_ERROR("DLSS-NR tile probe: this forwarder has no dlssnr_call_evaluate_rect");
        return;
    }

    if (!AsyncSnapshot(cmdList, device, modelInput, color) || !AsyncSnapshot(cmdList, device, depthIn, depth) ||
        !AsyncSnapshot(cmdList, device, motionIn, motion))
    {
        LOG_ERROR("DLSS-NR tile probe: could not copy the inputs");
        return;
    }

    TileProbe::format = format;
    TileProbe::w = w & ~3u;
    TileProbe::h = h & ~3u;
    TileProbe::gw = gw;
    TileProbe::gh = gh;
    TileProbe::mvx = mvx;
    TileProbe::mvy = mvy;
    snapFrame = g_frames;
    phase = 1;
    LOG_INFO("DLSS-NR tile probe: inputs copied ({}x{}, guides {}x{}, format {}), running in 4 frames", w, h, gw, gh,
             (int) format);
}

void RunTileProbe(ID3D12Device* device, const Config& cfg)
{
    using namespace TileProbe;

    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    ID3D12QueryHeap* stamps = nullptr;
    ID3D12Resource* stampsBack = nullptr;
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 fenceValue = 0;

    // The outputs: 0 the full run, 1 the 2x2 tiles with their own features, 2 one feature roaming with resets,
    // 3 one feature roaming without, 4 a second full run on a feature of its own (the noise floor), 5-8 the
    // overlapping tiles, each in a frame of its own (composited by the analysis); then the input.
    constexpr int kOutputs = 9;
    constexpr unsigned int kOverlap = 64;
    ID3D12Resource* outputs[kOutputs] = {};
    ID3D12Resource* readback[kOutputs + 1] = {};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint {};
    UINT64 readbackBytes = 0;

    // Features: 0 full, 1-3 the single tiles (6%, 25%, 56%), 4-7 the 2x2 tiles, 8 the roaming one, 9 the second
    // full, 10 the overlapping tile.
    constexpr int kFeatures = 11;
    void* features[kFeatures] = {};
    unsigned int fw[kFeatures] = {}, fh[kFeatures] = {};

    auto cleanup = [&]()
    {
        for (void*& f : features)
        {
            if (f != nullptr && g_nr.release != nullptr)
                g_nr.release(f);
            f = nullptr;
        }

        for (ID3D12Resource* r : outputs)
            if (r != nullptr)
                r->Release();

        for (ID3D12Resource* r : readback)
            if (r != nullptr)
                r->Release();

        for (IUnknown* u : std::initializer_list<IUnknown*> { stampsBack, stamps, list, alloc, fence, queue })
            if (u != nullptr)
                u->Release();

        if (done != nullptr)
            CloseHandle(done);
    };

    auto submit = [&](const char* what) -> bool
    {
        if (FAILED(list->Close()))
        {
            LOG_ERROR("DLSS-NR tile probe: {}: the list would not close", what);
            return false;
        }

        ID3D12CommandList* lists[] = { list };
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence, ++fenceValue);
        fence->SetEventOnCompletion(fenceValue, done);

        if (WaitForSingleObject(done, 10000) != WAIT_OBJECT_0 || FAILED(device->GetDeviceRemovedReason()))
        {
            LOG_ERROR("DLSS-NR tile probe: {}: the GPU did not finish (removed 0x{:X})", what,
                      (unsigned int) device->GetDeviceRemovedReason());
            return false;
        }

        return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc, nullptr));
    };

    D3D12_COMMAND_QUEUE_DESC qd {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;

    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
    {
        LOG_ERROR("DLSS-NR tile probe: no queue, list or fence");
        cleanup();
        return;
    }

    constexpr UINT kStamps = 512;
    D3D12_QUERY_HEAP_DESC hd {};
    hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    hd.Count = kStamps;
    device->CreateQueryHeap(&hd, IID_PPV_ARGS(&stamps));

    auto makeBuffer = [&](UINT64 bytes) -> ID3D12Resource*
    {
        ID3D12Resource* b = nullptr;
        D3D12_HEAP_PROPERTIES rb {};
        rb.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = bytes;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                        IID_PPV_ARGS(&b));
        return b;
    };

    stampsBack = makeBuffer(kStamps * sizeof(UINT64));

    for (ID3D12Resource*& o : outputs)
        o = CreateScratch(device, format, w, h); // UNORDERED_ACCESS

    auto snippet = Util::FindFilePath(g_dllDir, "nvngx_dlssnr.dll");

    if (!snippet.has_value())
        snippet = Util::FindFilePath(Util::ExePath().remove_filename(), "nvngx_dlssnr.dll");

    if (stamps == nullptr || stampsBack == nullptr || outputs[kOutputs - 1] == nullptr || !snippet.has_value())
    {
        LOG_ERROR("DLSS-NR tile probe: no outputs, timestamps or runtime");
        cleanup();
        return;
    }

    // Feature sizes. Single tiles centred; the 2x2 tiles cover the frame exactly.
    const float single[3] = { 0.25f, 0.5f, 0.75f };
    fw[0] = w;
    fh[0] = h;

    for (int i = 0; i < 3; ++i)
    {
        fw[1 + i] = ((unsigned int) (w * single[i])) & ~1u;
        fh[1 + i] = ((unsigned int) (h * single[i])) & ~1u;
    }

    for (int i = 4; i < 9; ++i)
    {
        fw[i] = w / 2;
        fh[i] = h / 2;
    }

    fw[9] = w;
    fh[9] = h;
    fw[10] = w / 2 + kOverlap;
    fh[10] = h / 2 + kOverlap;

    // Built on one list and first evaluated on the next: building and evaluating together is the known hang.
    SetExtras(cfg, nullptr, nullptr, 0, 0, 0, 0);

    for (int i = 0; i < kFeatures; ++i)
    {
        features[i] = g_nr.create(snippet->wstring().c_str(), State::Instance().NVNGX_ApplicationDataPath.c_str(),
                                  device, list, g_nr.capabilityParams, fw[i], fh[i],
                                  (int) cfg.DlssNrPreset.value_or_default(), cfg.DlssNrIntensity.value_or_default(),
                                  (int) EffStyle(cfg), cfg.DlssNrLocalStructure.value_or_default(),
                                  cfg.DlssNrLocalTone.value_or_default(), cfg.DlssNrSkinStructure.value_or_default(),
                                  cfg.DlssNrAutoMask.value_or_default() ? 1 : 0, 1);

        if (features[i] == nullptr)
        {
            LOG_ERROR("DLSS-NR tile probe: feature {} ({}x{}) could not be built", i, fw[i], fh[i]);
            list->Close();
            cleanup();
            return;
        }
    }

    if (!submit("building"))
    {
        cleanup();
        return;
    }

    // The evaluations. Each is stamped; `job` records which feature and which iteration each stamp pair is.
    struct Job
    {
        int feature;
        int iteration;
    };
    std::vector<Job> jobs;
    constexpr int kIterations = 12;

    auto eval = [&](int f, ID3D12Resource* out, unsigned int bx, unsigned int by, unsigned int obx, unsigned int oby,
                    bool reset, int iteration) -> int
    {
        const unsigned int gbx = (unsigned int) ((unsigned long long) bx * gw / w);
        const unsigned int gby = (unsigned int) ((unsigned long long) by * gh / h);
        const unsigned int gfw = (unsigned int) ((unsigned long long) fw[f] * gw / w);
        const unsigned int gfh = (unsigned int) ((unsigned long long) fh[f] * gh / h);
        const UINT s = (UINT) jobs.size() * 2;
        const bool stamped = s + 1 < kStamps;

        if (stamped)
            list->EndQuery(stamps, D3D12_QUERY_TYPE_TIMESTAMP, s);

        SetExtras(cfg, nullptr, nullptr, 0, 0, 0, 0);
        const int r = g_nr.evaluateRect(
            list, features[f], g_nr.capabilityParams, color, depth, motion, out, fw[f], fh[f], gfw, gfh,
            g_nr.guideDepthInverted ? 1 : 0, reset ? 1 : 0, cfg.DlssNrIntensity.value_or_default(),
            (int) EffStyle(cfg), cfg.DlssNrLocalStructure.value_or_default(), cfg.DlssNrLocalTone.value_or_default(),
            cfg.DlssNrSkinStructure.value_or_default(), cfg.DlssNrAutoMask.value_or_default() ? 1 : 0, mvx, mvy, bx,
            by, obx, oby, gbx, gby);

        if (stamped)
        {
            list->EndQuery(stamps, D3D12_QUERY_TYPE_TIMESTAMP, s + 1);
            jobs.push_back({ f, iteration });
        }

        return r;
    };

    int firstError = 1;
    auto note = [&](int r)
    {
        if (r != NVSDK_NGX_Result_Success && firstError == 1)
            firstError = r;
    };

    // Cost: the full frame and the three single tiles, each run kIterations times on the same frame.
    for (int it = 0; it < kIterations; ++it)
        note(eval(0, outputs[0], 0, 0, 0, 0, it == 0, it));

    ID3D12Resource* scratch = outputs[3]; // overwritten later by the roaming run
    for (int i = 1; i <= 3; ++i)
        for (int it = 0; it < kIterations; ++it)
        {
            const unsigned int bx = (w - fw[i]) / 2, by = (h - fh[i]) / 2;
            note(eval(i, scratch, bx, by, bx, by, it == 0, 10 + it));
        }

    // Seams: 2x2 tiles, each its own feature and history, written into one frame.
    const unsigned int tx[4] = { 0, w / 2, 0, w / 2 }, ty[4] = { 0, 0, h / 2, h / 2 };

    for (int it = 0; it < kIterations; ++it)
        for (int t = 0; t < 4; ++t)
            note(eval(4 + t, outputs[1], tx[t], ty[t], tx[t], ty[t], it == 0, 20 + it));

    // History: one feature roaming the four tiles -- reset at every move (output 2), then never (output 3).
    for (int it = 0; it < kIterations; ++it)
        for (int t = 0; t < 4; ++t)
            note(eval(8, outputs[2], tx[t], ty[t], tx[t], ty[t], true, 30 + it));

    for (int it = 0; it < kIterations; ++it)
        for (int t = 0; t < 4; ++t)
            note(eval(8, outputs[3], tx[t], ty[t], tx[t], ty[t], it == 0 && t == 0, 40 + it));

    // Noise floor: the full frame again, on a feature of its own.
    for (int it = 0; it < kIterations; ++it)
        note(eval(9, outputs[4], 0, 0, 0, 0, it == 0, 50 + it));

    // Overlapping tiles, kOverlap px into each other, each written into a frame of its own.
    const unsigned int ox[4] = { 0, w / 2 - kOverlap, 0, w / 2 - kOverlap };
    const unsigned int oy[4] = { 0, 0, h / 2 - kOverlap, h / 2 - kOverlap };

    for (int t = 0; t < 4; ++t)
        for (int it = 0; it < 4; ++it)
            note(eval(10, outputs[5 + t], ox[t], oy[t], ox[t], oy[t], it == 0, 60 + it));

    list->ResolveQueryData(stamps, D3D12_QUERY_TYPE_TIMESTAMP, 0, (UINT) jobs.size() * 2, stampsBack, 0);

    // Read the outputs and the input back.
    D3D12_RESOURCE_DESC od = outputs[0]->GetDesc();
    device->GetCopyableFootprints(&od, 0, 1, 0, &footprint, nullptr, nullptr, &readbackBytes);
    ID3D12Resource* sources[kOutputs + 1] = { outputs[0], outputs[1], outputs[2], outputs[3], outputs[4],
                                              outputs[5], outputs[6], outputs[7], outputs[8], color };

    for (int i = 0; i < kOutputs + 1; ++i)
    {
        readback[i] = makeBuffer(readbackBytes);

        if (readback[i] == nullptr)
            continue;

        const D3D12_RESOURCE_STATES from =
            i < kOutputs ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        Barrier(list, sources[i], from, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst {};
        dst.pResource = readback[i];
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION src {};
        src.pResource = sources[i];
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        // The input copy is the size the frame was; only the probed w x h is read.
        D3D12_BOX box { 0, 0, 0, w, h, 1 };
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        Barrier(list, sources[i], D3D12_RESOURCE_STATE_COPY_SOURCE, from);
    }

    if (!submit("evaluating"))
    {
        cleanup();
        return;
    }

    // Timings.
    UINT64 freq = 0;
    queue->GetTimestampFrequency(&freq);
    std::map<int, std::vector<double>> perGroup; // iteration / 10 * 10 + feature-kind
    std::map<int, std::vector<double>> perFeature;
    void* mapped = nullptr;

    if (freq != 0 && SUCCEEDED(stampsBack->Map(0, nullptr, &mapped)) && mapped != nullptr)
    {
        const UINT64* t = (const UINT64*) mapped;

        for (size_t j = 0; j < jobs.size(); ++j)
        {
            const double ms = (double) (t[2 * j + 1] - t[2 * j]) * 1000.0 / (double) freq;

            if (jobs[j].iteration % 10 != 0) // the first run of each carries the reset
                perFeature[jobs[j].iteration / 10 * 100 + jobs[j].feature].push_back(ms);
        }

        D3D12_RANGE nothing { 0, 0 };
        stampsBack->Unmap(0, &nothing);
    }

    // The minimum is the model's own cost: our queue shares the GPU with the game running beside it, and that
    // only ever adds. The median is kept to show how much it added.
    auto median = [](std::vector<double> v)
    {
        if (v.empty())
            return -1.0;
        std::sort(v.begin(), v.end());
        return v[0];
    };
    auto middle = [](std::vector<double> v)
    {
        if (v.empty())
            return -1.0;
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    };

    std::string summary = std::format("frame {}x{}, guides {}x{}, format {}, first error 0x{:X}\n", w, h, gw, gh,
                                      (int) format, (unsigned int) firstError);
    const double full = median(perFeature[0]);
    summary += std::format("(minimum of {} runs; medians shown in brackets, inflated by the game beside us)\n",
                           kIterations - 1);
    summary += std::format("full {}x{}: {:.3f} ms [{:.3f}]\n", w, h, full, middle(perFeature[0]));
    summary += std::format("full again, own feature: {:.3f} ms [{:.3f}]\n", median(perFeature[500 + 9]),
                           middle(perFeature[500 + 9]));
    summary += std::format("overlapping tile {}x{}: {:.3f} ms\n", fw[10], fh[10], median(perFeature[600 + 10]));

    for (int i = 1; i <= 3; ++i)
    {
        const double ms = median(perFeature[100 + i]);
        summary += std::format("tile {}x{} ({:.1f}% of the pixels): {:.3f} ms ({:.1f}% of full)\n", fw[i], fh[i],
                               100.0 * fw[i] * fh[i] / (w * h), ms, full > 0 ? 100.0 * ms / full : 0.0);
    }

    double tiles = 0.0;
    for (int t = 0; t < 4; ++t)
        tiles += median(perFeature[200 + 4 + t]);
    summary += std::format("2x2 tiles, own features: {:.3f} ms for all four\n", tiles);
    summary += std::format("roaming feature with reset: {:.3f} ms per tile, without: {:.3f} ms per tile\n",
                           median(perFeature[300 + 8]), median(perFeature[400 + 8]));

    // Files.
    const auto dir = Util::DllPath().remove_filename() / "dlssnr-tileprobe";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    static const char* names[kOutputs + 1] = { "full", "tiles", "roam_reset", "roam_keep", "full_b",
                                               "ov_tl", "ov_tr", "ov_bl", "ov_br", "input" };
    const bool half4 = format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    const bool float4 = format == DXGI_FORMAT_R32G32B32A32_FLOAT;
    const unsigned int bpp = half4 ? 8 : (float4 ? 16 : 4);

    for (int i = 0; i < kOutputs + 1; ++i)
    {
        void* m = nullptr;

        if (readback[i] == nullptr || FAILED(readback[i]->Map(0, nullptr, &m)) || m == nullptr)
            continue;

        TileNpy(dir / (std::string(names[i]) + ".npy"), half4 ? "<f2" : (float4 ? "<f4" : "<u4"), h, w,
                 half4 || float4 ? 4 : 1, (const unsigned char*) m + footprint.Offset, (size_t) w * bpp,
                 footprint.Footprint.RowPitch);
        D3D12_RANGE nothing { 0, 0 };
        readback[i]->Unmap(0, &nothing);
    }

    std::ofstream(dir / "summary.txt") << summary;
    LOG_INFO("DLSS-NR tile probe:\n{}", summary);
    cleanup();
}

// ---- Auto: keep the GPU's load under a limit (dlssnr/DlssNr_Auto.h has the logic) ---------------
// What Auto sets is volatile: Save ini keeps writing the user's own values, and switching Auto off puts them back.

struct AutoRun
{
    DlssNrAuto::Controller controller;
    bool active = false;
    LARGE_INTEGER last {};

    // The user's settings, from before Auto took over.
    std::optional<float> pace, budget;
    std::optional<uint32_t> interval;
    std::optional<bool> cache, adaptive, async, cut;

    // Passes in two because frames came late (EvenTick); and not again where that was taken off by hand.
    bool cutting = false, cutRefused = false;
    bool beyond = false; // above the highest Speed that was asked for
    double beyondFor = 0.0;
    double lateFor = 0.0;

    // What Auto last wrote. A setting that no longer matches was changed by hand, and stays.
    float appliedPace = -1.0f;
};

AutoRun g_auto;
std::mutex g_autoMutex;

// Measure smoothness (DlssNr_Smooth.h). The menu or a key asks, the render thread feeds it, a thread of its own writes.
enum class SmoothState
{
    Idle,
    Waiting, // the countdown
    Running,
    Writing
};

std::mutex g_smoothMutex; // the texts and the asking
std::atomic<SmoothState> g_smoothState = SmoothState::Idle;
DlssNr::Smoothness g_smooth;
std::string g_smoothNotes;
std::string g_smoothSaid;
std::string g_smoothText;
double g_smoothSaidAt = 0.0;
double g_smoothAt = 0.0; // when it starts, then when it started
double g_smoothSeconds = 300.0;
double g_ourMs = 0.0;           // our own code on the game's thread since the frame before
OurParts g_ourParts;
std::atomic<bool> g_smoothBuilt = false;

double SmoothClock()
{
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return (double) now.QuadPart / (double) frequency.QuadPart;
}

// From here on, our code does this. The name has to be a literal.
void OurPart(const char* name)
{
    if (OurTime::depth > 0)
        g_ourParts.Next(name, SmoothClock());
}

OurTime::OurTime()
{
    if (depth++ == 0)
        from = SmoothClock(), g_ourParts.Next("before the pass", from);
}

OurTime::~OurTime()
{
    if (--depth == 0)
    {
        const double now = SmoothClock();
        g_ourParts.Next(nullptr, now);
        g_ourMs += (now - from) * 1000.0;
    }
}

// Under g_autoMutex: what the frames and the GPU look like, Auto or not. Read once a second.
DlssNrAuto::FrameMeter g_meter;
DlssNrAuto::FrameMeter::Reading g_meterRead;
double g_costGame = -1.0;
DlssNrChoose::Heavy g_costHeavy;
double g_loadRead = -1.0;
DlssNr::GpuLoad::Memory g_memoryRead;
double g_sinceRead = 0.0;
DlssNrAuto::Target g_target;
DlssNrAuto::Hurry g_hurry;
DlssNrAuto::Choke g_choke;
DlssNrAuto::Shed g_shed;
bool g_unseen = false; // nothing was drawn for some seconds, as behind a loading screen

// Read with it, without the lock: gigabytes that are left on the card for this game. Negative: not known.
std::atomic<double> g_memoryLeft = -1.0;

// Its colours are watched (DlssNr_Watch.h).
std::unique_ptr<Watch_Dx12> g_watch;
DlssNrWatch::Judge g_watchJudge;
bool g_watchApplied = false;               // the pass has put something on this frame
bool g_watchForget = false;                // what it remembers goes with the next frame it runs on
std::atomic<bool> g_watchPicture = false;  // a picture of DLSS 5 Lab may have been taken of that: once more

int ParkedMost()
{
    // A model takes three to five tenths of a gigabyte (costs.txt), and two or three of them are made. Something has to be left for the game to
    // turn round in.
    // The variable is for tests/stress: its graphics card has no such driver to ask.
    static const char* const said = getenv("DLSSNR_TEST_MEMORY_LEFT");
    const double left = said != nullptr ? atof(said) : g_memoryLeft.load();
    return left >= 0.0 && left < 1.2 ? 0 : kMostParked;
}
unsigned long long g_modelRunsSeen = 0;

bool g_resizeRefused = false; // the model would not work at a size it was not made for
std::atomic<int> g_resizeWatch = 0; // frames yet to be looked at since another size

// Whether the models that are there can work at another size as they are. Builds older than the one this was seen on are made again.
// A version of it that is known to.
bool ResizeKnown()
{
    static const bool known = []
    {
        auto snippet = Util::FindFilePath(g_dllDir, "nvngx_dlssnr.dll");

        if (!snippet.has_value())
            snippet = Util::FindFilePath(Util::ExePath().remove_filename(), "nvngx_dlssnr.dll");

        // The stand-in of tests/stress has no such file beside it.
        version_t v {};
        return !snippet.has_value() || !Util::GetFileVersion(snippet->wstring(), &v) || v.major != 310 || v.minor >= 9;
    }();

    return known;
}

bool CanResize(DlssNrSizes::Size asked)
{
    if (!ResizeKnown() || g_resizeRefused || !DlssNrSizes::Holds(g_nr.madeFor, asked))
        return false;

    for (unsigned int p = 1; p < kMaxPasses; ++p)
        if (g_nr.passFeature[p] != nullptr && !DlssNrSizes::Holds(g_nr.passMadeFor[p], asked))
            return false;

    return true;
}

void ResizeAnswered(int result)
{
    if (result == NVSDK_NGX_Result_Success || g_nr.resizedAt < 0.0 || g_resizeRefused)
        return;

    g_resizeRefused = true;
    LOG_WARN("DLSS-NR: the model refuses a size it was not made for (0x{:X}): it is made again, now and from now on", (uint32_t) result);
}

// The packed periphery of another size: its surfaces and all it works with, made beside the game.
struct PeripheryAhead
{
    DlssNrPeriphery_Dx12 made;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    DlssNrSizes::Size work, guide;
    DlssNrPeriphery_Dx12::Setup setup {};
    bool good = false;
    std::atomic<bool> done = false;
};

std::shared_ptr<PeripheryAhead> g_peripheryAhead;

bool PeripheryReady(ID3D12Device* device, DXGI_FORMAT format, const NrState::Shape& s, DlssNrSizes::Size guide)
{
    if (!s.periphery || (g_periphery != nullptr && g_periphery->Matches(format, s.work.w, s.work.h, guide.w, guide.h, s.setup)))
        return true;

    if (const auto& a = g_peripheryAhead;
        a != nullptr && a->format == format && a->work == s.work && a->guide == guide && memcmp(&a->setup, &s.setup, sizeof(a->setup)) == 0)
        return a->done;

    auto ahead = std::make_shared<PeripheryAhead>();
    ahead->format = format, ahead->work = s.work, ahead->guide = guide, ahead->setup = s.setup;
    g_peripheryAhead = ahead;
    device->AddRef();
    DlssNr::Beside::The().Do(
        [ahead, device]
        {
            ahead->good = ahead->made.Init(device, ahead->format, ahead->work.w, ahead->work.h, ahead->guide.w, ahead->guide.h, ahead->setup);
            ahead->done = true;
            device->Release();
        });
    return ahead->done;
}

DlssNrSizes::Size FirstSize(const Config& cfg, DlssNrSizes::Size model, float own)
{
    return DlssNrSizes::Of(model, own > 0.0f ? own : cfg.DlssNrFirstPassHalf.value_or_default() ? 0.5f : 2.0f / 3.0f);
}

// All that another size takes, made while the model still works at the one it has. True once it is there.
bool SizeReady(ID3D12Device* device, const Config& cfg, DXGI_FORMAT format, DlssNrSizes::Size frame, DlssNrSizes::Size guide, const NrState::Shape& s)
{
    using Want = DlssNr::Ahead::Want;
    std::vector<Want> wants { { format, s.work.w, s.work.h } };

    if (s.work != frame)
        wants.push_back({ format, s.work.w, s.work.h });

    for (ID3D12Resource* r : { g_nr.passIn, g_nr.passMix })
        if (r != nullptr)
            wants.push_back({ format, s.model.w, s.model.h });

    if (g_nr.firstSmall != nullptr)
    {
        const float own = cfg.DlssNrFirstPassRatio.value_or_default();
        const auto first = FirstSize(cfg, s.model, own > 0.0f ? std::clamp(own, 0.3f, 1.0f) : 0.0f);
        wants.push_back({ format, first.w, first.h });
        wants.push_back({ format, first.w, first.h });
        wants.push_back({ format, s.model.w, s.model.h }); // its answer, as large as the others
    }

    if (g_spread != nullptr && g_spread->Ready())
        for (const Want& w : DlssNrSpread_Dx12::Pictures(format, s.work.w, s.work.h))
            wants.push_back(w);

    const bool pictures = DlssNr::Ahead::The().Ready(device, wants);
    return PeripheryReady(device, format, s, guide) && pictures;
}

// Some ninety bytes for every pixel the model fills up: what those that work at less than they were made for hold for nothing. Or it has
// refused to, and they are made again.
// unseen: nothing was drawn for some seconds, as behind a loading screen. Made again in the middle of a game it is gone for most of a second.
bool GiveRoomBack(DlssNrSizes::Size at, bool unseen)
{
    if (g_nr.resizedAt < 0.0)
        return false;

    if (g_resizeRefused)
        return true;

    // By itself it goes up again as soon as it can. Where the video memory is over it is given back at once.
    if (!g_shedSmall && (!unseen || g_measuring || ParkedMost() != 0 || Config::Instance()->DlssNrAutoSize.value_or_default()))
        return false;

    auto pixels = [](DlssNrSizes::Size s) { const auto p = DlssNrSizes::Padded(s); return (double) p.w * p.h; };
    double spare = pixels(g_nr.madeFor) - pixels(at);

    for (unsigned int p = 1; p < kMaxPasses; ++p)
        if (g_nr.passFeature[p] != nullptr)
            spare += pixels(g_nr.passMadeFor[p]) - pixels(at);

    if (g_nr.firstSmall != nullptr)
        spare += pixels(g_nr.firstMadeFor) - pixels({ g_nr.firstSmallSize[0], g_nr.firstSmallSize[1] });

    // The tests work on small pictures.
    static const bool any = getenv("DLSSNR_TEST_CHOKE") != nullptr;
    return spare * 90.0 > (any ? 0.0 : 60.0 * 1024.0 * 1024.0);
}

void AutoApply(Config& cfg)
{
    const float pace = (float) g_auto.controller.Pace();
    const bool wasCached = cfg.DlssNrCacheEnabled.value_or_default();

    g_auto.appliedPace = pace;
    cfg.DlssNrPace.set_volatile_value(pace);
    cfg.DlssNrCacheEnabled.set_volatile_value(pace > 1.0f);

    if (pace > 1.0f)
    {
        cfg.DlssNrCacheInterval.set_volatile_value((uint32_t) std::ceil(pace));
        cfg.DlssNrCacheAdaptive.set_volatile_value(false);
        cfg.DlssNrCacheBudgetMs.set_volatile_value(0.0f);
        cfg.DlssNrCacheAsync.set_volatile_value(false);

        // The edit held from before the cache was switched off belongs to another scene.
        if (!wasCached && g_cache != nullptr)
            g_cache->Invalidate();
    }
}

// Under g_autoMutex.
void AutoRestore(Config& cfg)
{
    if (!g_auto.active)
        return;

    g_auto.active = false;

    if (std::exchange(g_auto.cutting, false) && cfg.DlssNrCutPasses.value_or_default())
        cfg.DlssNrCutPasses = g_auto.cut;

    if (std::fabs(cfg.DlssNrPace.value_or_default() - g_auto.appliedPace) < 0.005f)
    {
        const bool wasCached = cfg.DlssNrCacheEnabled.value_or_default();
        cfg.DlssNrPace = g_auto.pace;
        cfg.DlssNrCacheEnabled = g_auto.cache;
        cfg.DlssNrCacheInterval = g_auto.interval;
        cfg.DlssNrCacheAdaptive = g_auto.adaptive;
        cfg.DlssNrCacheBudgetMs = g_auto.budget;
        cfg.DlssNrCacheAsync = g_auto.async;

        if (!wasCached && cfg.DlssNrCacheEnabled.value_or_default() && g_cache != nullptr)
            g_cache->Invalidate();
    }

    LOG_INFO("DLSS-NR Auto: off, your settings are back");
}

// Safe start. With the edit cache saved as on, it ran from the very first frame of the next launch, while the game
// was still starting; Silent Hill 2 crashed there, and did not with the cache switched on later from the menu. So
// that is what happens now at every launch: the model runs on every frame until it has done so for five seconds
// and 120 frames, then the cache (Speed, Auto) and the second pass come in. The main menu alone used to be enough for
// that, and starting a game from it met the crash again: a loading (no frame for a second, or the game making or
// letting go a DLSS feature) now starts the wait again at any time, and so does a new output size -- except before the
// upscaler, where the size may change every frame.
//
// And not in the main menu at all. The GPU was still lost on the way from the menu into a level with nothing of this pass
// recorded for a second before: it takes the cache having run in the menu, whatever the reason. So the first wait lasts
// until the game has loaded a level, which shows as its upscaler being made a second time. Not every game does that:
// one that has is remembered (a small file beside the profiles), and for the others the wait ends after 45 seconds. That
// used to be learnt only while waiting: in Silent Hill 2, 48 seconds in the menu ended the wait, the second pass came in,
// and the level loaded 0.3 s later on a lost GPU. It is learnt at any time now, from any game, and that one is known.
// Changing the upscaler's quality looks the same, so a game that is only remembered gets five minutes.
//
// That part is for the games that have lost the GPU before. The others would only wait at Speed 1 for nothing.
std::filesystem::path RemadePath()
{
    wchar_t base[MAX_PATH] = {}, exe[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    GetModuleFileNameW(nullptr, exe, MAX_PATH);

    if (n == 0 || n >= MAX_PATH)
        return {};

    return std::filesystem::path(base) / L"OptiScaler-DLSS5" /
           (L"loads-" + std::filesystem::path(exe).stem().wstring() + L".txt");
}

bool LevelLoaded(double seconds)
{
    static int known = -1; // whether this game makes its upscaler again when it loads: 0 not seen, 1 seen, 2 certain
    static bool loaded = false;
    static double waited = 0.0;
    std::error_code error;

    if (known < 0)
        known = DlssNr::GpuTrace::IsSilentHill2() ? 2 : std::filesystem::exists(RemadePath(), error) ? 1 : 0;

    if (g_gameRemade && known == 0)
    {
        known = 1;

        if (const auto path = RemadePath(); !path.empty())
        {
            std::filesystem::create_directories(path.parent_path(), error);
            std::ofstream(path) << "This game makes its DLSS feature again when it loads a level.\n";
        }
    }

    if (loaded || !DlssNr::GpuTrace::GameLostGpu())
        return true;

    waited += std::min(seconds, 1.0);
    loaded = g_gameRemade || (known == 0 && waited >= 45.0) || (known == 1 && waited >= 300.0);
    return loaded;
}

// A build of our own stops the game for a moment, when it is made and when it first runs: not a loading.
int g_ownBuild = 0;

void SafeStartTick(const Config& cfg, unsigned int width, unsigned int height)
{
    // The games that have lost the GPU keep the whole wait, every time.
    static const bool careful = DlssNr::GpuTrace::GameLostGpu();
    static double wait = 5.0;
    static unsigned long long runs = 120;
    const bool ours = g_ownBuild > 0;

    if (ours)
        --g_ownBuild;

    static LARGE_INTEGER since {}, last {};
    static unsigned long long runsAt = 0;
    static unsigned int seenWidth = 0, seenHeight = 0;
    static bool ready = false;

    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);

    const bool resized = !g_preSrDispatch && (width != seenWidth || height != seenHeight);
    const double away = last.QuadPart != 0 ? (double) (now.QuadPart - last.QuadPart) / (double) frequency.QuadPart : 0.0;
    const bool gap = away > 1.0;
    const bool changed = g_gameChanged.exchange(false);
    last = now;

    if (resized || changed || (gap && careful))
    {
        g_journal.Event("safe start: waiting (%ux%u, %.1f s without a frame%s%s)", width, height, away,
                        resized ? ", new size" : "", changed ? ", the game changed DLSS" : "");
        ready = false;
        since = now;
        runsAt = g_modelRuns;
        wait = 5.0;
        runs = careful ? 120 : 60;

        if (!g_preSrDispatch)
        {
            seenWidth = width;
            seenHeight = height;
        }
    }
    else if (gap && !ours && ready)
    {
        // Only a pause, or another window: the scene is the one that ran before.
        g_journal.Event("safe start: a short wait (%.1f s without a frame)", away);
        ready = false;
        since = now;
        runsAt = g_modelRuns;
        wait = 1.0;
        runs = 10;
    }

    const bool loaded = LevelLoaded(away);
    g_heldForLoad = !loaded;

    if (!ready && loaded && (double) (now.QuadPart - since.QuadPart) >= wait * (double) frequency.QuadPart &&
        g_modelRuns - runsAt >= runs)
    {
        ready = true;
        LOG_INFO("DLSS-NR safe start: the model runs steadily, the edit cache may start");
        g_journal.Event("safe start: over, Speed and the second pass may start");
    }

    g_cacheHeld = !ready && cfg.DlssNrSafeStart.value_or_default();
}

// Whether the two passes are running on frames of their own just now.
bool SpreadLive() { return g_spreadSecondAt != 0 && g_spreadClock - g_spreadSecondAt <= 9; }

// The first second after the game made its DLSS feature, DLSS 5 records nothing at all. Silent Hill 2 lost the GPU on the
// very first frame after a loading, with the cache and the second pass already waiting: whatever is still being freed or
// moved then, this pass is not in the way. It comes in under the fade from black.
bool StandAside(const Config& cfg)
{
    static LARGE_INTEGER since {}, last {};
    static unsigned int frames = 0;
    static bool aside = false;

    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    const double away = last.QuadPart != 0 ? (double) (now.QuadPart - last.QuadPart) / (double) frequency.QuadPart : 0.0;
    last = now;

    // What its frames take of late. Where all of them take that long none is the first after a loading: every second one was left alone.
    static double usual = 0.0;
    const double before = usual;
    usual += (std::min(away, 0.3) - usual) * 0.3;

    if (g_gameMade.exchange(false) && cfg.DlssNrSafeStart.value_or_default())
    {
        g_journal.Event("standing aside: the game has just made its DLSS feature");
        aside = true;
        since = now;
        frames = 0;
    }

    if (aside && ++frames > 20 && now.QuadPart - since.QuadPart >= frequency.QuadPart)
    {
        g_journal.Event("standing aside: over after %u frames", frames - 1);
        aside = false;
    }

    // A fifth of a second without a frame: the game is leaving a scene or loading one, and the frame that comes after is
    // the one the GPU was lost on (15.55 s in Silent Hill 2's journal). It goes through as the game made it, and what
    // follows starts afresh.
    if (!aside && away > 0.2 && away > before * 2.5 && cfg.DlssNrSafeStart.value_or_default())
    {
        g_journal.Event("one frame left alone, %.2f s after the last", away);
        g_nr.reset = true;
        return true;
    }

    return aside;
}

// Before the upscaler, above the size of the picture, and where it would have to be loaded again for it, it stays as it is set.
bool AutoSizeCan(const Config& cfg)
{
    return cfg.DlssNrAutoSize.value_or_default() && cfg.DlssNrWorkingScale.value_or_default() <= 1.0f && !cfg.DlssNrPreSr.value_or_default() &&
           !cfg.DlssNrCacheAsync.value_or_default() && !g_resizeRefused && ResizeKnown();
}

// The first of the sizes our corrections can go by (DlssNr_Small_Dx12.h).
int SmallLevel(float set)
{
    int level = 0;

    while (level + 1 < DlssNrAuto::SizeController::kLevels && set * DlssNrAuto::SizeController::kPart[level] > DlssNrSmall_Dx12::kPart + 0.03f)
        ++level;

    return level;
}

// The size by itself. span: seconds since the last reading, 0 on the frames between. True when it has just changed.
bool AutoSizeTick(const Config& cfg, double span, const DlssNrAuto::Longest& frame, bool late)
{
    if (!AutoSizeCan(cfg))
    {
        g_settled.Start();
        g_smallStays = false;

        if (g_sizePart.exchange(1.0f) != 1.0f)
            g_autoSize.Start();

        return false;
    }

    if (span <= 0.0 || g_nr.feature == nullptr || g_benchCompare >= 0 || ActiveCompare() != 0 || g_cacheHeld || !g_meterRead.valid)
        return false;

    DWORD foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);

    if (foreground != GetCurrentProcessId())
        return false;

    const double model = g_costMean;
    // Of what it takes, only the passes grow and shrink with it: what is carried to the other frames is done on the whole picture.
    const int pace = std::max((int) std::lround(g_meterRead.pace), 1);
    const double passes = pace > 1 ? std::max(model - g_costCached, model * 0.3) : model;
    const float set = cfg.DlssNrWorkingScale.value_or_default();
    g_autoSize.SetFloor(DlssNrAuto::SizeController::FloorFor(set));
    g_autoSize.SetTop(g_smallStays ? SmallLevel(set) : 0);
    const DlssNrSizes::Size picture = FullPicture();
    auto cost = [&](int level) { return DlssNrSizes::Cost(DlssNrSizes::Of(picture, set * DlssNrAuto::SizeController::kPart[level])); };
    const int was = g_autoSize.Level();
    const double maxLoad = std::clamp(cfg.DlssNrAutoMaxLoad.value_or_default(), 50.0f, 99.0f);
    const bool mayGrow = !g_shedSmall && (g_memoryRead.given <= 0.0 || g_memoryRead.taken < g_memoryRead.given - 0.02) && (!g_auto.active || g_auto.controller.Pace() <= g_auto.controller.Slower());

    auto part = [&](int level) { return cost(level) / std::max(cost(was), 0.1); };

    // Another size is set, or another picture: nothing of before counts.
    static float setThen = 0.0f;

    if (std::exchange(setThen, set) != set)
        g_settled.Start(), g_smallStays = false;
    else if (cfg.DlssNrLighter.value_or_default() && set >= DlssNrSmall_Dx12::kPart + 0.005f)
        // The passes one size up, and our corrections on the whole picture again: about twice what they are.
        g_settled.Sample(span, was >= SmallLevel(set), g_loadRead + (passes * (part(std::max(was - 1, 0)) - 1.0) + g_costCached) * g_meterRead.fps / 10.0 < maxLoad - 8.0);

    if (!g_autoSize.Sample(span, g_loadRead, maxLoad, passes, g_meterRead.fps, mayGrow, part, late, was == 0 || !frame.TooLong(part(was - 1))))
        return false;

    g_sizePart = g_autoSize.Part();
    g_journal.Event("size by itself: %.0f%% (GPU %.0f%%)", set * g_autoSize.Part() * 100.0, g_loadRead);
    LOG_INFO("DLSS-NR: the size by itself: GPU {:.0f}% (limit {:.0f}%), {:.1f} fps, {:.0f} / {:.0f} ms{}, DLSS 5 {:.1f} ms, {:.1f} at most, game {:.1f} ms -> {:.0f}%", g_loadRead, maxLoad,
             g_meterRead.fps, g_meterRead.slowMs, g_meterRead.fastMs, late ? ", late" : "", model, frame.longest, g_costGame,
             set * g_autoSize.Part() * 100.0);
    return true;
}

// What DLSS 5 holds of the video memory for one pass at that size, GB.
double ModelHolds(DlssNrSizes::Size at)
{
    const auto p = DlssNrSizes::Padded(at);
    return (0.114e9 + 90.0 * p.w * p.h) / 1073741824.0;
}

// The video memory is over, and the game draws its frames from the computer's: three times as long for 0.2 GB (A Plague Tale, 01/01). True:
// something was just given back, or what is there has yet to settle.
bool ShedTick(Config& cfg, double span, bool behind)
{
    static uint32_t passesSet = 0;
    static float scaleSet = 0.0f;
    const uint32_t passes = std::clamp(cfg.DlssNrPasses.value_or_default(), 1u, (unsigned int) kMaxPasses);
    const float scale = cfg.DlssNrWorkingScale.value_or_default();
    const bool itself = cfg.DlssNrAuto.value_or_default() || cfg.DlssNrAutoSize.value_or_default();
    g_shedTakes = false;

    auto put = [&]
    {
        g_shedPasses = g_shed.passes, g_shedSmall = g_shed.small_;
    };

    // Something else was asked for: it is tried as it is.
    if (!itself || std::exchange(passesSet, passes) != passes || std::exchange(scaleSet, scale) != scale)
    {
        g_shed = {};
        put();

        if (!itself)
            return false;
    }

    const DlssNrSizes::Size picture = FullPicture();
    const float smallest = scale * DlssNrAuto::SizeController::kPart[DlssNrAuto::SizeController::FloorFor(scale)];

    // Behind a loading nobody sees it come back.
    if (g_unseen && g_shed.Any() && picture.w != 0)
    {
        const double whole = ModelHolds(DlssNrSizes::Of(picture, scale)), less = ModelHolds(DlssNrSizes::Of(picture, smallest));
        const int running = (int) EffPasses(cfg);
        const double needs = g_shed.small_ ? passes * whole - running * less : g_shed.passes * whole;

        if (g_shed.Back(g_memoryLeft, needs))
        {
            const bool made = g_shedSmall;
            put();
            g_shedTakes = made;
            g_journal.Event("video memory: all of it again, %.2f GB are left", g_memoryLeft.load());
            LOG_INFO("DLSS-NR: {} passes at {:.0f}% again: {:.2f} GB of video memory are left, {:.2f} wanted", passes, scale * 100.0f, g_memoryLeft.load(), needs);
            return true;
        }
    }

    if (span <= 0.0)
        return false;

    double taken = g_memoryRead.taken, given = g_memoryRead.given, game = g_costGame;

    // Of the tests: how much the game takes without DLSS 5, of seven, and three times as long a frame above that.
    static const char* const said = getenv("DLSSNR_TEST_CHOKE");

    if (said != nullptr)
    {
        // "6.5/4": and less than that after a minute.
        static const double from = SmoothClock();
        const char* const later = strchr(said, '/');
        taken = atof(later != nullptr && SmoothClock() - from > 60.0 ? later + 1 : said), given = 7.0;

        for (int p = 0; p < (int) EffPasses(cfg); ++p)
            taken += 0.3 - (g_shed.small_ ? 0.15 : 0.0);

        behind = taken > given, game = behind ? 45.0 : 15.0;
        g_memoryLeft = std::max(given - taken, 0.0);
    }

    // Speed as high as it may go and the size as small: there is nothing else to make lighter.
    const int highest = g_auto.beyond ? DlssNrAuto::Controller::kMost : DlssNrAuto::Controller::Known(std::clamp(cfg.DlssNrMaxPace.value_or_default(), 1, DlssNrAuto::Controller::kMost));
    const bool spent = (!g_auto.active || g_auto.controller.Pace() >= highest) && (!AutoSizeCan(cfg) || g_autoSize.Level() >= DlssNrAuto::SizeController::FloorFor(scale));
    const bool now = g_meterRead.valid && g_choke.Sample(span, taken, given, g_memoryLeft, game, behind, spent);
    g_choking = g_choke.Now();

    if (!now)
        return false;

    const bool canShrink = scale <= 1.0f && smallest < scale && !cfg.DlssNrPreSr.value_or_default() && !cfg.DlssNrCacheAsync.value_or_default();

    if (!g_shed.Next((int) passes, canShrink))
        return false;

    put();
    g_journal.Event("video memory over: %d passes%s", (int) EffPasses(cfg), g_shed.small_ ? ", made smaller" : "");
    LOG_INFO("DLSS-NR: the video memory is over, {:.2f} of {:.2f} GB, and the game takes {:.0f} ms a frame and not {:.0f}: {} passes of {}{}", taken, given, game,
             g_choke.Usual(), EffPasses(cfg), passes, g_shed.small_ ? ", made for a smaller size" : "");
    ImGuiToast toast { ImGuiToastType::Warning, 9000 };
    toast.setTitle("%s", Lang::T("The video memory is full"));

    if (g_shed.passes > 0)
        toast.setContent(Lang::T("DLSS 5 goes on with %d pass(es) instead of %d, so that the game stays smooth."), (int) EffPasses(cfg), (int) passes);
    else
        toast.setContent("%s", Lang::T("DLSS 5 works on a smaller picture, so that the game stays smooth."));

    ImGui::InsertNotification(toast);
    return true;
}

// Whether every pass can still be cut in two, where Speed leaves the frames for it: nothing is lost on the picture, so it comes first.
bool CanEven(const Config& cfg)
{
    const unsigned int passes = EffPasses(cfg);
    return g_auto.active && !g_cacheHeld && !g_auto.cutting && !g_auto.cutRefused && !g_cutBroken && !cfg.DlssNrCutPasses.value_or_default() && passes >= 2 && passes <= 3 &&
           EffSpread(cfg) && g_auto.controller.Pace() >= (int) (2 * passes);
}

void EvenNow(Config& cfg)
{
    cfg.DlssNrCutPasses.set_volatile_value(true);
    g_auto.cutting = true;
    g_auto.lateFor = -3.0; // what is read is from before for a while
    g_journal.Event("Auto: passes in two, frames came late");
}

// Frames that come late for the passes on them. True when they have just been cut.
bool EvenTick(Config& cfg, double span, bool late)
{
    if (span <= 0.0 || !g_auto.active)
        return false;

    // Taken off again by hand: then it stays off.
    if (g_auto.cutting && !cfg.DlssNrCutPasses.value_or_default())
        g_auto.cutting = false, g_auto.cutRefused = true;

    g_auto.lateFor = late ? g_auto.lateFor + span : 0.0;

    if (g_auto.lateFor < 1.5 || !CanEven(cfg))
        return false;

    EvenNow(cfg);
    LOG_INFO("DLSS-NR Auto: frames come late, {:.0f} / {:.0f} ms with the GPU at {:.0f}%: the passes are cut in two", g_meterRead.slowMs, g_meterRead.fastMs, g_loadRead);
    return true;
}

int CostTurn(const Config& cfg);

// Now and then, how it runs: what a log could not tell so far.
void Rhythm(const Config& cfg, double seconds, double span, bool late)
{
    static double since = 0.0, lateFor = 0.0, all = 0.0, longest = 0.0;
    since += seconds, longest = std::max(longest, seconds < 0.25 ? seconds : 0.0);

    if (span > 0.0 && g_meterRead.valid)
        all += span, lateFor += late ? span : 0.0;

    if (since < 30.0)
        return;

    if (all > 10.0)
        LOG_INFO("DLSS-NR: {:.0f} s: {:.1f} fps, {:.0f} / {:.0f} ms, late {:.0f}% of the time, longest {:.0f} ms; GPU {:.0f}%, game {:.1f} ms, DLSS 5 {:.1f}, {:.1f} at most; x{}{}, {} passes, {:.0f}%; video memory {:.1f} of {:.1f} GB, the game {:.2f} of {:.2f}",
                 since, g_meterRead.fps, g_meterRead.slowMs, g_meterRead.fastMs, 100.0 * lateFor / all, longest * 1000.0, g_loadRead, g_costGame, g_costMean.load(), g_costLong.load(), CostTurn(cfg),
                 EffCut(cfg) ? " in two" : "", EffPasses(cfg), EffWorkScale(cfg) * 100.0f, g_memoryRead.usedGb, g_memoryRead.totalGb, g_memoryRead.taken, g_memoryRead.given);

    since = lateFor = all = longest = 0.0;
}

// What the passes take together, each of them on its frames: ms, beside what every frame takes.
double PassesCost(const Config& cfg)
{
    return SpreadLive()
                               ? std::max(0.0, g_costFirst - g_costCached) + std::max(0.0, g_costSecond - g_costCached) +
                                     (EffPasses(cfg) == 3 ? std::max(0.0, g_costMiddle - g_costCached) : 0.0) +
                                     (CutLive() ? std::max(0.0, g_costHalf[0] - g_costCached) + std::max(0.0, g_costHalf[1] - g_costCached) +
                                                      (EffPasses(cfg) == 3 ? std::max(0.0, g_costHalf[2] - g_costCached) : 0.0)
                                                : 0.0)
                               : std::max(0.0, g_costRefresh - g_costCached);
}

// A few frames in a row have come late: what is done for it at once (DlssNr_Hurry.h). True when something was.
bool HurryTick(Config& cfg, double seconds, double budget)
{
    // Of the tests: too heavy every ten seconds, wherever the passes are in their round.
    static const bool said = getenv("DLSSNR_TEST_HURRY") != nullptr;
    const bool can = cfg.DlssNrAuto.value_or_default() && g_auto.active && !g_cacheHeld && !g_choking && g_benchCompare < 0 && ActiveCompare() == 0 && g_nr.feature != nullptr &&
                     (g_costMean > 0.0 || said);


    if (said)
    {
        static double next = 10.0;
        next -= seconds;

        if (!can || next > 0.0 || g_loadRead < 80.0)
            return false;

        next = 10.0, budget = std::max(seconds * 600.0, 1.0);
        g_hurry.Frame(seconds * 1000.0, budget, g_loadRead);
    }
    else if (!g_hurry.Frame(seconds * 1000.0, can ? budget : 0.0, g_loadRead))
        return false;

    // And where the real model runs on a card that tells no time.
    const bool untold = said && g_costMean <= 0.0;
    const double passes = untold ? budget : PassesCost(cfg), carried = untold ? budget * 0.3 : g_costCached, ran = g_hurry.Mean();
    const int pace = g_auto.controller.Pace();
    // The game as it is now, and not as it was on average: what the frames take beside DLSS 5. The card is taken for full, whatever was read
    // of it a moment ago: too low a guess is one more second too heavy (x4, then x8), too high a one a few at a Speed it comes back from.
    const double game = std::max(g_costGame, ran * 0.98 - carried - passes / std::max(pace, 1));
    const int enough = DlssNrAuto::EnoughPace(pace, budget, game, carried, passes);
    const int wish = DlssNrAuto::Controller::Known(std::clamp(cfg.DlssNrMaxPace.value_or_default(), 1, DlssNrAuto::Controller::kMost));
    const bool sizes = AutoSizeCan(cfg) && !g_autoSize.AtFloor();

    // Above what was asked for only where nothing else is left.
    if (enough > wish && pace >= wish && !sizes)
        g_auto.beyond = true;

    // The size as well where the longest frame is too long, which no Speed helps, or where Speed would have to go far: it comes back first then.
    const bool tooLong = game + std::max(g_costLong.load(), carried) > budget * 0.97;
    const bool sized = sizes && (enough > wish || enough >= 6 || tooLong) && g_autoSize.Jump();
    const bool faster = g_auto.controller.Jump(std::min(enough, g_auto.beyond ? DlssNrAuto::Controller::kMost : wish));

    const bool cut = tooLong && CanEven(cfg);

    if (!sized && !faster && !cut)
        return false;

    if (sized)
        g_sizePart = g_autoSize.Part();

    if (cut)
        EvenNow(cfg);

    if (faster)
    {
        AutoApply(cfg);
        g_ourPaced = g_frames;
    }

    const int size = (int) std::lround(cfg.DlssNrWorkingScale.value_or_default() * g_sizePart.load() * 100.0f);
    g_journal.Event("at once: Speed x%d, size %d%%, frames of %.0f ms", g_auto.controller.Pace(), size, ran);
    LOG_INFO("DLSS-NR at once: {:.0f} ms a frame of {:.0f}, GPU {:.0f}%, game {:.1f} ms, passes {:.1f}, on every frame {:.1f} -> Speed x{}{}, size {}%", ran, budget, g_loadRead, game,
             passes, carried, g_auto.controller.Pace(), cut ? " in two" : "", size);
    return true;
}

// ---- Where it begins after a loading (DlssNr_Held.h) ----

DlssNrAuto::Held g_held; // under g_autoMutex, all of it

// What it was learnt with: with anything else set it says nothing.
std::string HeldWith(const Config& cfg)
{
    return std::format("{} passes, {:.0f} %, first {:.0f} %, from x{} to x{}, size {}", cfg.DlssNrPasses.value_or_default(), cfg.DlssNrWorkingScale.value_or_default() * 100.0f,
                       cfg.DlssNrFirstPassSmall.value_or_default() ? cfg.DlssNrFirstPassRatio.value_or_default() * 100.0f : 100.0f, (int) std::lround(cfg.DlssNrAutoMinPace.value_or_default()),
                       cfg.DlssNrMaxPace.value_or_default(), cfg.DlssNrAutoSize.value_or_default());
}

std::filesystem::path HeldPath()
{
    auto path = RemadePath();
    return path.empty() ? path : path.parent_path() / (L"held" + path.filename().wstring().substr(5)); // "loads-game.txt"
}

// span: seconds since the last reading, 0 on the frames between.
void HeldTick(Config& cfg, double span, double seconds)
{
    static std::string with, written;
    static DlssNrAuto::Held::What toBegin;
    static double waits = 0.0; // for the model to be there: until then no size can be taken
    static bool wasUnseen = false, first = true;
    const bool unseen = g_unseen && !wasUnseen;
    wasUnseen = g_unseen;

    if (!g_auto.active)
        return;

    if (first || span > 0.0)
        if (auto now = HeldWith(cfg); now != with)
            with = std::move(now), g_held.Start(), waits = 0.0;

    if (first)
    {
        // The time before.
        first = false;
        std::ifstream in(HeldPath());
        std::string was;
        int pace = 0, size = 0;

        if (std::getline(in, was) && was == with && in >> pace >> size && pace >= 1 && pace <= DlssNrAuto::Controller::kMost && size >= 0 && size < DlssNrAuto::SizeController::kLevels)
            toBegin = { pace, size }, waits = 30.0, written = std::format("{}\n{} {}\n", with, pace, size);
    }
    else if (unseen && g_held.Known())
    {
        toBegin = g_held.Now(), waits = 10.0;

        // Nobody sees it here. Of the next time the game is started, too.
        if (const auto text = std::format("{}\n{} {}\n", with, toBegin.pace, toBegin.size); text != written)
            if (const auto path = HeldPath(); !path.empty())
            {
                std::error_code error;
                std::filesystem::create_directories(path.parent_path(), error);
                std::ofstream(path, std::ios::trunc) << text;
                written = text;
            }
    }

    if (waits > 0.0 && !g_cacheHeld && g_nr.feature != nullptr)
    {
        waits = 0.0;
        // Above what was asked for it goes only when it has to.
        const int pace = std::min(toBegin.pace, DlssNrAuto::Controller::Known(std::clamp(cfg.DlssNrMaxPace.value_or_default(), 1, DlssNrAuto::Controller::kMost)));
        const bool faster = g_auto.controller.Begin(pace), smaller = AutoSizeCan(cfg) && g_autoSize.Begin(toBegin.size);

        if (faster)
            AutoApply(cfg), g_ourPaced = g_frames;

        if (smaller)
            g_sizePart = g_autoSize.Part();

        if (faster || smaller)
        {
            g_journal.Event("as it held before: Speed x%d, size %.0f%% of what is set", g_auto.controller.Pace(), g_sizePart * 100.0f);
            LOG_INFO("DLSS-NR: begins as it held before the loading: Speed x{}, size {:.0f}% of what is set", g_auto.controller.Pace(), g_sizePart * 100.0f);
        }
    }
    else if (waits > 0.0)
        waits -= std::min(seconds, 1.0);

    // A menu, or the game left alone: that says nothing of what the game needs.
    if (span > 0.0 && !g_unseen && !g_cacheHeld && g_meterRead.valid && g_loadRead >= 60.0)
        g_held.Sample(span, g_auto.controller.Pace(), AutoSizeCan(cfg) ? g_autoSize.Level() : 0);
}

// Once per rendered frame the pass runs on.
void AutoTick()
{
    Config& cfg = *Config::Instance();
    std::lock_guard<std::mutex> lock(g_autoMutex);

    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    const double seconds = g_auto.last.QuadPart != 0
                               ? (double) (now.QuadPart - g_auto.last.QuadPart) / (double) frequency.QuadPart
                               : 0.0;
    g_auto.last = now;

    // The frame that just ended, and whether the model ran in it.
    g_meter.Add(seconds, g_modelRuns != g_modelRunsSeen);
    g_modelRunsSeen = g_modelRuns;
    g_sinceRead += seconds;

    double span = 0.0;
    static double sinceLoad = 0.0;
    static const bool loadSaid = getenv("DLSSNR_TEST_LOAD") != nullptr;

    if ((sinceLoad += seconds) >= 0.25 && g_sinceRead < 1.0 && !loadSaid)
        sinceLoad = 0.0, g_loadRead = DlssNr::SideReader::Get().load;

    if (g_sinceRead >= 1.0)
    {
        span = std::min(g_sinceRead, 2.0);
        g_sinceRead = 0.0;
        // Read beside the frame, a second old at most (DlssNr_SideReader.h).
        const auto side = DlssNr::SideReader::Get();
        g_loadRead = side.load;

        // Of the tests, where there is no driver to say it.
        static const char* const said = getenv("DLSSNR_TEST_LOAD");

        // Two of them, "99/60": ten seconds of the one, ten of the other.
        if (said != nullptr)
        {
            const char* const other = strchr(said, '/');
            g_loadRead = atof(other != nullptr && GetTickCount64() / 10000 % 2 != 0 ? other + 1 : said);
        }

        g_memoryRead = side.memory;
        g_memoryLeft = g_memoryRead.totalGb <= 0.0 ? -1.0 : std::max(std::min(g_memoryRead.totalGb - g_memoryRead.usedGb, g_memoryRead.given > 0.0 ? g_memoryRead.given - g_memoryRead.taken : g_memoryRead.totalGb), 0.0);

        // The last full reading stays through a pause: loading, or the game left for another window.
        if (const auto read = g_meter.Read(); read.valid)
            g_meterRead = read;
    }

    // The settings are being tried one after the other, Speed among them.
    // And for some seconds after that the load is still theirs.
    static double after = 0.0;

    if (g_measuring)
    {
        after = 8.0;
        g_shed = {}, g_shedPasses = 0, g_shedSmall = false;
        g_sizePart = 1.0f, g_autoSize.Start(); // from the top again: the size may be another one afterwards
        return;
    }

    if (after > 0.0)
    {
        after -= seconds;
        return;
    }

    // The size first: smaller, the longest frames are shorter too. Speed after it, and the first to go back.
    DlssNrAuto::Longest frame;
    static bool inFront = true;

    if (span > 0.0)
    {
        DWORD foreground = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
        inFront = foreground == GetCurrentProcessId();
    }

    // In the background many games slow themselves down.
    if (g_unseen && g_settled.Loading())
    {
        g_smallStays = g_settled.On();
        LOG_INFO("DLSS-NR: behind a loading: our corrections at {}", g_smallStays ? "the size DLSS 5 mostly works at, and no larger for now" : "the whole picture again, there is room");
        g_journal.Event("our corrections: %s", g_smallStays ? "lighter" : "whole");
    }

    if (span > 0.0 && inFront && g_meterRead.valid)
        g_target.Sample(span, g_meterRead.fps, g_wantedFps, g_costMay);

    const bool behind = inFront && g_meterRead.valid && g_target.Behind(g_meterRead.fps);
    frame.budget = g_target.Budget(), frame.game = g_costGame, frame.carried = g_costCached, frame.longest = g_costLong, frame.load = g_loadRead;
    frame.uneven = g_meterRead.valid ? g_meterRead.uneven : 0, frame.slow = g_meterRead.valid ? g_meterRead.slowMs : 0.0;
    bool late = span > 0.0 && (frame.Late() || (behind && g_loadRead >= 80.0));
    Rhythm(cfg, seconds, span, late);

    if (inFront && g_benchCompare < 0 && ActiveCompare() == 0)
        HeldTick(cfg, span, seconds);

    if (inFront && HurryTick(cfg, seconds, g_target.Budget()))
        return;

    // Too much in the video memory: nothing else helps, and all else would only make the picture worse.
    if (ShedTick(cfg, span, behind))
        return;

    // Before anything that is seen: every pass in two, on two frames, and all of them are as long.
    if (EvenTick(cfg, span, late))
        return;

    late = late && !CanEven(cfg);
    const bool sizeMoved = AutoSizeTick(cfg, span, frame, late);

    if (!cfg.DlssNrAuto.value_or_default())
    {
        AutoRestore(cfg);
        return;
    }

    // A benchmark or a comparison sets the settings itself.
    if (g_benchCompare >= 0 || ActiveCompare() != 0)
        return;

    // As high as it was asked to go at most; above that only where the game is not smooth with all the rest done, and back as soon as it can.
    const int wish = DlssNrAuto::Controller::Known(std::clamp(cfg.DlssNrMaxPace.value_or_default(), 1, DlssNrAuto::Controller::kMost));
    const double maxLoad = std::clamp(cfg.DlssNrAutoMaxLoad.value_or_default(), 50.0f, 99.0f);

    if (g_auto.controller.Pace() <= wish && span > 0.0)
    {
        const bool still = g_auto.active && g_auto.controller.Pace() == wish && (late || g_loadRead > maxLoad) && (!AutoSizeCan(cfg) || g_autoSize.AtFloor());
        g_auto.beyondFor = still ? g_auto.beyondFor + span : 0.0;
        g_auto.beyond = g_auto.beyondFor >= 2.0;
    }

    const int maxPace = g_auto.beyond ? DlssNrAuto::Controller::kMost : wish;
    const int minPace = std::min(DlssNrAuto::Controller::Known((int) std::lround(cfg.DlssNrAutoMinPace.value_or_default())), maxPace);

    if (!g_auto.active)
    {
        g_auto.pace = cfg.DlssNrPace;
        g_auto.cache = cfg.DlssNrCacheEnabled;
        g_auto.interval = cfg.DlssNrCacheInterval;
        g_auto.adaptive = cfg.DlssNrCacheAdaptive;
        g_auto.budget = cfg.DlssNrCacheBudgetMs;
        g_auto.async = cfg.DlssNrCacheAsync;
        g_auto.cut = cfg.DlssNrCutPasses;
        g_auto.cutting = g_auto.cutRefused = false;
        g_auto.lateFor = 0.0;

        // Start from what is running, so switching Auto on changes as little as possible.
        float pace = 1.0f;

        if (cfg.DlssNrCacheEnabled.value_or_default())
        {
            pace = cfg.DlssNrPace.value_or_default();

            if (pace <= 1.0f)
                pace = (float) cfg.DlssNrCacheInterval.value_or_default();
        }

        g_auto.controller.Start(std::max((int) std::lround(pace), minPace), maxPace);
        g_auto.active = true;
        AutoApply(cfg);
        LOG_INFO("DLSS-NR Auto: on, GPU load up to {:.0f}%, Speed up to x{}", maxLoad, maxPace);
        return;
    }

    if (span <= 0.0 || sizeMoved || (AutoSizeCan(cfg) && !g_autoSize.AtFloor() && (g_loadRead > maxLoad || late)))
        return;

    // In the background many games slow themselves down; that says nothing about what they need.
    DWORD foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);

    if (foreground != GetCurrentProcessId() || !g_meterRead.valid || g_cacheHeld)
        return;

    const double modelMs = PassesCost(cfg);

    // The lowest Speed above 1 that leaves each pass a frame of its own.
    const int apart = EffSpread(cfg) ? std::min((int) EffPasses(cfg), 3) : 1;
    // One step slower there are too few frames for that, and all of them are on one: it went to and fro between x2 and x3 with three passes.
    const bool piled = g_auto.controller.Slower() < (int) EffPasses(cfg) && frame.Piled(modelMs);

    if (g_auto.controller.Sample(span, late ? std::max(g_loadRead, maxLoad + 0.5) : g_loadRead, maxLoad, maxPace, modelMs, g_meterRead.fps, apart, minPace, frame.TooLong() || piled))
    {
        AutoApply(cfg);
        g_ourPaced = g_frames;
        LOG_INFO("DLSS-NR Auto: GPU {:.0f}% (limit {:.0f}%), {:.1f} fps{}, model {:.2f} ms, {:.1f} at most, game {:.1f} ms, video memory {:.1f} of {:.1f} GB -> Speed x{}", g_loadRead,
                 maxLoad, g_meterRead.fps, late ? ", late" : "", modelMs, frame.longest, g_costGame, g_memoryRead.usedGb, g_memoryRead.totalGb, g_auto.controller.Pace());
    }
}


// ---- What each setting costs (dlssnr/DlssNr_Costs.h has the logic) -------------------------------------------------------

std::mutex g_costMutex;
DlssNrCosts::Stream g_costStream; // of its own for each of the two: they start again at different times
DlssNrCosts::Stream g_costLately;
DlssNrCosts::Watcher g_costWatch;
DlssNrCosts::Measurer g_measure;

// Calibrate (dlssnr/DlssNr_Calibrate.h chooses), under g_costMutex.
enum class CalStage
{
    Off,
    Yours,   // how smooth the game is as it stands, and a moment of it to be played again
    Trying,  // every setting, one after the other
    Looking, // at the pictures
    Checking, // the choice, for real
    Ready    // tried: it becomes the settings, a moment later
};

struct Calibration
{
    CalStage stage = CalStage::Off;
    DlssNrCalibrate::Goal goal;
    DlssNrCalibrate::Set base, chosen;
    DlssNrCalibrate::Known known;
    DlssNrCalibrate::Search search;
    DlssNrCalibrate::Flow flow; // the frames as they come, of what is on now
    double flowAt = 0.0;
    DlssNrCalibrate::Search::Try mine; // yours, and how they went
    bool mineKnown = false, recording = false, same = false;
    bool again = false, kept = false; // yours tried once more at the end; they stay
    int minePace = 1, minePasses = 0, reliefs = 0;
    bool mineCut = false;
    std::string notes, tries;
    DlssNrCosts::Window found;
    double at = 0.0, game = -1.0; // game: what it took before the first try
    std::vector<double> busy;     // how long the GPU worked for a frame of the base, ms
    std::string readings;         // the same for every step, with the video memory: for costs.txt
    int readingOf = -1;
    bool relief = false, relieved = false; // the lightest there is for a moment; it has been
    bool before = false;                   // that is before the choice was on at all: the one before it left the GPU full
    int round = 0;
    bool looking = false, pictures = false;
    DlssNrCalibrate::Missing missing; // pictures that said nothing
    double basePicture = -1.0, baseDetail = -1.0;
    std::string compared;
    bool held = false; // something keeps the frame rate at the one wanted
    std::string words, verdict;
    // The GPU stuck: far more time on a frame than the game and DLSS 5 take together. Speed x8 for a moment frees it.
    bool freeing = false;
    double freeAt = 0.0;
    int frees = 0, freedStep = -1;
    unsigned long long evictions = 0; // of the video memory, as last read
    double seen = 0.0, stepAt = 0.0; // the last frame, and when this step began
    int slow = 0, step = -1;         // frames in a row that took far too long
};

Calibration g_cal;
std::atomic<bool> g_measureFilmStop = false;

DlssNrCosts::Window g_costNow;
double g_costFrame = 0.0; // the game's frames, ms
double g_costReadAt = 0.0;
int g_costTurn = 1;
std::string g_costChange, g_measureSaid, g_measureAdvice;
// Its pictures: how many steps want some, the step they are wanted of now, and whether they are being taken.
std::string g_measureNames, g_measureNotes;
std::vector<int> g_measureBest;
std::atomic<bool> g_measureKeepFilm = true, g_measureFilmed = false; // filmed: there is a film for this one
std::atomic<int> g_measureFilmFor = 0;
std::atomic<int> g_measureAsk = -1;
std::atomic<bool> g_measurePicturing = false;
std::unique_ptr<DlssNrFilm_Dx12> g_measureFilm;
DlssNrReplay_Dx12 g_replay; // on the render thread only

// DLSS 5 Lab (dlssnr/DlssNr_LabLook.h): the model alone, at one size after the other. Under g_costMutex but for g_lab, which is the
// render thread's.
enum class LabStage
{
    Off,
    Moment, // half a second of the game is kept, to be given to every size
    Build,  // the model of this size
    Cost,
    Picture,
    Live, // what was chosen, while playing
    Idle  // of the style: every look that is wanted is there
};

struct Lab
{
    LabStage stage = LabStage::Off;
    std::vector<DlssNrLab::Step> sizes;
    size_t at = 0;
    int passes = 1;
    double since = 0.0, stepSince = 0.0, seen = 0.0;
    bool begun = false; // there is room for its pictures

    // "Help me choose": what one pass costs is measured at two sizes, the rest is reckoned, and only what fits is made a picture of.
    bool choose = false, thorough = false;
    DlssNrChoose::Room room;
    std::vector<DlssNrChoose::Combo> combos; // known beforehand at another place
    double measured[2] = { -1.0, -1.0 };
    DlssNrChoose::Combo ran; // what was on before, at that Speed, and the time it took: the reckoning is held against it
    int ranPace = 1;
    double ranMean = -1.0;

    // "Help me choose the style": looks[i] is what picture i is of, or is to be of.
    bool style = false;
    std::vector<DlssNrStyle::Look> wants;
    std::vector<std::optional<DlssNrStyle::Look>> looks;
    std::vector<char> sure; // of each: taken twice, and the same
    int takes = 0;
    std::optional<DlssNrStyle::Look> on; // what the model has now
    bool builds = false;                 // for the one that is made
};

constexpr size_t kChoosePictures = 13; // Combos() has no more
DlssNrChoose::Cost g_labCost;          // of one pass, as measured at the first place
DlssNrChoose::Room g_labRoom;
bool g_labNoFit = false;               // the last time nothing fitted
std::vector<DlssNrChoose::Combo> g_labCombos[3]; // what there are pictures of, to choose from

DlssNrLab::Step LabStep(const DlssNrChoose::Combo& c)
{
    DlssNrLab::Step s;
    s.size = c.size, s.first = c.passes < 2 ? c.size : c.first, s.passes = c.passes;
    return s;
}

// Those of the first place stay while the last two meet at another one: all of them can be looked at in the end.
// The third is the style's.
DlssNrLab_Dx12 g_labs[3];
constexpr int kStylePlace = 2;
std::atomic<int> g_labPlace = 0; // the one that is at work, or looked at
std::atomic<bool> g_styleLetGo = false;

DlssNrLab_Dx12& TheLab() { return g_labs[g_labPlace]; }
Lab g_labNow;
std::string g_labSaid;
std::atomic<bool> g_labLetGo = false;
std::vector<DlssNrLab::Run> g_labRuns;
DlssNrLab::Run g_labAbout;
std::atomic<bool> g_labAsked = false; // the render thread makes room for the pictures, and keeps a moment of the game
bool g_labRunsRead = false;
int g_replayStep = -1;      // the step whose pictures wait for it
std::atomic<bool> g_replayStop = false;
DlssNrCosts::Verdict g_shareVerdict;
DlssNrSteps_Dx12 g_steps;
double g_costChangeAt = -100.0, g_measureSaidAt = -100.0;

// The settings that are tried, whole: with what the file says and what Auto has put over it.
struct MeasureKept
{
    decltype(Config::DlssNrPeriphery) periphery;
    decltype(Config::DlssNrPeripheryCenter) center, centerY;
    decltype(Config::DlssNrCoverage) coverage, coverageY;
    decltype(Config::DlssNrEdgeQuality) edge, edgeY;
    decltype(Config::DlssNrWorkingScale) scale;
    decltype(Config::DlssNrFirstPassSmall) firstSmall;
    decltype(Config::DlssNrFirstPassHalf) firstHalf;
    decltype(Config::DlssNrFirstPassRatio) firstRatio;
    decltype(Config::DlssNrSharePasses) share;
    decltype(Config::DlssNrCutPasses) cut;
    decltype(Config::DlssNrSpreadPasses) spread;
    decltype(Config::DlssNrPasses) passes;
    decltype(Config::DlssNrCleanOutlines) outlines;
    decltype(Config::DlssNrPace) pace;
    decltype(Config::DlssNrCacheEnabled) cache;
    decltype(Config::DlssNrCacheInterval) interval;
    decltype(Config::DlssNrCacheAdaptive) adaptive;
    decltype(Config::DlssNrCacheBudgetMs) budget;
    decltype(Config::DlssNrCacheAsync) async;
};

std::optional<MeasureKept> g_measureKept;

MeasureKept MeasureCopy(const Config& cfg)
{
    return { cfg.DlssNrPeriphery, cfg.DlssNrPeripheryCenter, cfg.DlssNrPeripheryCenterY, cfg.DlssNrCoverage, cfg.DlssNrCoverageY,
             cfg.DlssNrEdgeQuality, cfg.DlssNrEdgeQualityY, cfg.DlssNrWorkingScale, cfg.DlssNrFirstPassSmall, cfg.DlssNrFirstPassHalf, cfg.DlssNrFirstPassRatio,
             cfg.DlssNrSharePasses, cfg.DlssNrCutPasses, cfg.DlssNrSpreadPasses, cfg.DlssNrPasses, cfg.DlssNrCleanOutlines,
             cfg.DlssNrPace, cfg.DlssNrCacheEnabled, cfg.DlssNrCacheInterval, cfg.DlssNrCacheAdaptive, cfg.DlssNrCacheBudgetMs,
             cfg.DlssNrCacheAsync };
}

// What the last calibration has replaced, to be undone.
struct CalibrationUndo
{
    MeasureKept kept;
    decltype(Config::DlssNrAuto) automatic;
    decltype(Config::DlssNrAutoMinPace) minPace;
    decltype(Config::DlssNrAutoSize) autoSize;
};

std::optional<CalibrationUndo> g_calUndo;
std::string g_calWords, g_calVerdict;
int g_calDone = 0;       // how many times Calibrate came to its end
bool g_calGood = false;  // the last time with a game that is smooth
std::string g_calProblem; // why it did not start, or stopped by itself
bool g_pictureChosen = false; // against what was chosen by eye instead
double g_picture = -1.0; // how much of it differs from DLSS 5 at its best, as last measured, or worked out by Calibrate
bool g_pictureReckoned = false;
double g_pictureNoise = 0.0;
double g_costQuiet = 0.0; // until then the load and the frame rate are still those of what was tried last

int CostTurn(const Config& cfg)
{
    if (!EffCache(cfg))
        return 1;

    const float pace = cfg.DlssNrPace.value_or_default();
    return std::clamp((int) std::lround(pace > 1.0f ? pace : (float) cfg.DlssNrCacheInterval.value_or_default()), 1, 16);
}

void MeasurePut(Config& cfg, const MeasureKept& k)
{
    const bool wasCached = cfg.DlssNrCacheEnabled.value_or_default();
    cfg.DlssNrPeriphery = k.periphery;
    cfg.DlssNrPeripheryCenter = k.center, cfg.DlssNrPeripheryCenterY = k.centerY;
    cfg.DlssNrCoverage = k.coverage, cfg.DlssNrCoverageY = k.coverageY;
    cfg.DlssNrEdgeQuality = k.edge, cfg.DlssNrEdgeQualityY = k.edgeY;
    cfg.DlssNrWorkingScale = k.scale;
    cfg.DlssNrFirstPassSmall = k.firstSmall;
    cfg.DlssNrFirstPassHalf = k.firstHalf;
    cfg.DlssNrFirstPassRatio = k.firstRatio;
    cfg.DlssNrSharePasses = k.share;
    cfg.DlssNrCutPasses = k.cut;
    cfg.DlssNrSpreadPasses = k.spread;
    cfg.DlssNrPasses = k.passes;
    cfg.DlssNrCleanOutlines = k.outlines;
    cfg.DlssNrPace = k.pace;
    cfg.DlssNrCacheEnabled = k.cache;
    cfg.DlssNrCacheInterval = k.interval;
    cfg.DlssNrCacheAdaptive = k.adaptive;
    cfg.DlssNrCacheBudgetMs = k.budget;
    cfg.DlssNrCacheAsync = k.async;

    // What the cache held from before it was switched off belongs to another moment.
    if (!wasCached && cfg.DlssNrCacheEnabled.value_or_default() && g_cache != nullptr)
        g_cache->Invalidate();
}

// How it looks, whole as well. Only "Help me choose the style" touches it.
struct LooksKept
{
    decltype(Config::DlssNrStyle) style;
    decltype(Config::DlssNrPassStyles) passes;
    decltype(Config::DlssNrTransferStrength) strength;
    decltype(Config::DlssNrLocalTone) tone;
    decltype(Config::DlssNrColourStrength) colour;
    decltype(Config::DlssNrLocalStructure) structure;
    decltype(Config::DlssNrSkinStructure) skin;
    decltype(Config::DlssNrSkinStrength) skinStrength;
    decltype(Config::DlssNrSkinColour) skinColour;
    decltype(Config::DlssNrSkinSoftness) skinSoft;
};

std::optional<LooksKept> g_looksKept;

// Under g_costMutex.
void MeasureRestore(Config& cfg)
{
    if (g_measureKept.has_value())
        MeasurePut(cfg, *g_measureKept);

    if (g_looksKept.has_value())
    {
        const auto& k = *g_looksKept;
        cfg.DlssNrStyle = k.style, cfg.DlssNrPassStyles = k.passes, cfg.DlssNrTransferStrength = k.strength, cfg.DlssNrLocalTone = k.tone;
        cfg.DlssNrColourStrength = k.colour, cfg.DlssNrLocalStructure = k.structure, cfg.DlssNrSkinStructure = k.skin;
        cfg.DlssNrSkinStrength = k.skinStrength, cfg.DlssNrSkinColour = k.skinColour, cfg.DlssNrSkinSoftness = k.skinSoft;
    }
}

void MeasureBase(Config& cfg);

// Under g_costMutex. None of it goes to the file.
void MeasureApply(Config& cfg, const DlssNrCosts::Step& step)
{
    using DlssNrCosts::What;
    MeasureRestore(cfg);
    MeasureBase(cfg);

    auto speed = [&cfg](int pace)
    {
        const bool wasCached = cfg.DlssNrCacheEnabled.value_or_default();
        cfg.DlssNrPace.set_volatile_value((float) pace);
        cfg.DlssNrCacheEnabled.set_volatile_value(pace > 1);
        cfg.DlssNrCacheInterval.set_volatile_value((uint32_t) std::max(pace, 1));
        cfg.DlssNrCacheAdaptive.set_volatile_value(false);
        cfg.DlssNrCacheBudgetMs.set_volatile_value(0.0f);
        cfg.DlssNrCacheAsync.set_volatile_value(false);

        if (!wasCached && pace > 1 && g_cache != nullptr)
            g_cache->Invalidate();
    };

    switch (step.what)
    {
    case What::Periphery:
        cfg.DlssNrPeriphery.set_volatile_value(step.value != 0);

        if (step.value >= 1 && step.value <= 3)
        {
            const auto& p = DlssNrPeriphery_Dx12::kPresets[step.value - 1];
            cfg.DlssNrPeripheryCenter.set_volatile_value(p.full), cfg.DlssNrPeripheryCenterY.set_volatile_value(p.full);
            cfg.DlssNrCoverage.set_volatile_value(p.coverage), cfg.DlssNrCoverageY.set_volatile_value(p.coverage);
            cfg.DlssNrEdgeQuality.set_volatile_value(p.edge), cfg.DlssNrEdgeQualityY.set_volatile_value(p.edge);
        }

        break;
    case What::Best:
        // Every pass on every frame, whole, the picture whole.
        speed(1);
        cfg.DlssNrPeriphery.set_volatile_value(false);
        cfg.DlssNrWorkingScale.set_volatile_value(1.0f);
        cfg.DlssNrFirstPassSmall.set_volatile_value(false);
        cfg.DlssNrSharePasses.set_volatile_value(0);

        // Chosen by eye: what was looked at is what it is to be like, and not something larger that would never run.
        if (g_cal.stage != CalStage::Off && g_cal.goal.sizes)
        {
            cfg.DlssNrWorkingScale.set_volatile_value((float) g_cal.goal.scale * 0.01f);
            g_labFirst = g_cal.goal.passes > 1 && g_cal.goal.firstAt < 100 ? (float) g_cal.goal.firstAt * 0.01f : 0.0f;
        }

        break;
    case What::FirstSmall:
        cfg.DlssNrFirstPassSmall.set_volatile_value(step.value != 0);
        cfg.DlssNrFirstPassHalf.set_volatile_value(step.value == 2);
        cfg.DlssNrFirstPassRatio.set_volatile_value(0.0f);
        break;
    case What::Scale: cfg.DlssNrWorkingScale.set_volatile_value((float) step.value * 0.01f); break;
    case What::Share: cfg.DlssNrSharePasses.set_volatile_value(step.value); break;
    case What::Cut: cfg.DlssNrCutPasses.set_volatile_value(step.value != 0); break;
    case What::Passes: cfg.DlssNrPasses.set_volatile_value((uint32_t) step.value); break;
    case What::Outlines: cfg.DlssNrCleanOutlines.set_volatile_value(0.0f); break;
    case What::Mine: MeasureRestore(cfg); break;
    case What::Speed: speed(step.value); break;
    default: break;
    }
}

// Under g_costMutex.
void MeasureEnd(Config& cfg, const std::string& said)
{
    MeasureRestore(cfg);
    g_measureKept.reset();
    g_looksKept.reset();
    g_measure.Cancel();
    DlssNrEffects::gpuClock.alone = false;
    g_labNow.stage = LabStage::Off;
    g_labFirst = 0.0f;
    g_cal.stage = CalStage::Off;
    g_replayStop = true;
    g_measuring = false;
    g_costWatch.Forget();
    g_measureSaid = said;
    g_measureSaidAt = SmoothClock();
    g_costQuiet = g_measureSaidAt + 5.0;

    if (said.empty())
        g_measureSaidAt = -100.0;
}

// ---- Calibrate (dlssnr/DlssNr_Calibrate.h chooses) -----------------------------------------------------------------------
// Under g_costMutex. The settings it tries are volatile, like Measure's: yours are put back when it is stopped, and replaced at its
// end (CalFinish).


void CalApply(Config& cfg, const DlssNrCalibrate::Set& s)
{
    g_labFirst = 0.0f;
    const bool wasCached = cfg.DlssNrCacheEnabled.value_or_default();
    cfg.DlssNrPasses.set_volatile_value((uint32_t) s.passes);
    cfg.DlssNrSharePasses.set_volatile_value(s.share ? 3 : 0);
    cfg.DlssNrSpreadPasses.set_volatile_value(true);
    cfg.DlssNrCutPasses.set_volatile_value(s.cut);
    cfg.DlssNrFirstPassSmall.set_volatile_value(s.first > 0);
    cfg.DlssNrFirstPassHalf.set_volatile_value(s.first == 2);
    cfg.DlssNrFirstPassRatio.set_volatile_value(s.first == 3 ? (float) s.firstAt * 0.01f : 0.0f);
    cfg.DlssNrWorkingScale.set_volatile_value((float) s.scale * 0.01f);
    cfg.DlssNrPeriphery.set_volatile_value(s.periphery > 0);

    if (s.periphery > 0)
    {
        const auto& p = DlssNrPeriphery_Dx12::kPresets[s.periphery - 1];
        cfg.DlssNrPeripheryCenter.set_volatile_value(p.full), cfg.DlssNrPeripheryCenterY.set_volatile_value(p.full);
        cfg.DlssNrCoverage.set_volatile_value(p.coverage), cfg.DlssNrCoverageY.set_volatile_value(p.coverage);
        cfg.DlssNrEdgeQuality.set_volatile_value(p.edge), cfg.DlssNrEdgeQualityY.set_volatile_value(p.edge);
    }

    cfg.DlssNrPace.set_volatile_value((float) s.pace);
    cfg.DlssNrCacheEnabled.set_volatile_value(s.pace > 1);
    cfg.DlssNrCacheInterval.set_volatile_value((uint32_t) std::max(s.pace, 1));
    cfg.DlssNrCacheAdaptive.set_volatile_value(false);
    cfg.DlssNrCacheBudgetMs.set_volatile_value(0.0f);
    cfg.DlssNrCacheAsync.set_volatile_value(false);

    if (!wasCached && s.pace > 1 && g_cache != nullptr)
        g_cache->Invalidate();
}

// What frees a GPU that is stuck at full. Speed x8 alone does not always: in A Plague Tale, with the video memory full as well, it stayed at
// 18 frames a second for 20 seconds with the whole model at x8, three times over, and came back at once with a smaller one.
void CalLightest(Config& cfg)
{
    DlssNrCalibrate::Set s;
    s.passes = g_cal.goal.passes, s.pace = 8, s.periphery = 3, s.first = 2, s.scale = 90;
    CalApply(cfg, s);
}

// What MeasureApply puts a step on top of.
void MeasureBase(Config& cfg)
{
    if (g_cal.stage != CalStage::Off)
        CalApply(cfg, g_cal.base);
}

// The next of the settings to be tried for real. False: there is none left.
bool CalNext(Config& cfg, double now)
{
    const auto* next = g_cal.search.Next();

    if (next == nullptr)
        return false;

    g_cal.chosen = next->set;
    CalApply(cfg, g_cal.chosen);
    g_cal.stage = CalStage::Checking;
    g_cal.at = now;
    g_cal.looking = false;
    g_cal.relief = g_cal.relieved = false;
    g_cal.round = g_cal.search.Count();
    LOG_INFO("DLSS-NR Calibrate: trying {}, {:.1f} ms reckoned, fault {:.1f}", DlssNrCalibrate::Words(g_cal.chosen), next->mean, next->harm);
    return true;
}

// The one to be tried now waits until the GPU is free of the one before.
void CalFreeFirst(Config& cfg, double now)
{
    CalLightest(cfg);
    g_cal.relief = g_cal.before = true;
    g_cal.looking = true;
    g_cal.at = now;
}

// A sentence for the menu, in its language.
template <typename... A> std::string Said(const char* format, A... a)
{
    char text[800];
    snprintf(text, sizeof(text), Lang::T(format), a...);
    return text;
}

void CalWrite(const std::string& text)
{
    LOG_INFO("DLSS-NR Calibrate:\n{}", text);

    try
    {
        const auto folder = Util::DllPath().remove_filename() / "dlssnr-recordings";
        std::error_code error;
        std::filesystem::create_directories(folder, error);
        SYSTEMTIME t {};
        GetLocalTime(&t);
        std::ofstream(folder / "costs.txt", std::ios::app)
            << std::format("{:04}-{:02}-{:02} {:02}:{:02}  Calibrate\n{}\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, text);
    }
    catch (...)
    {
    }
}

// A game that hardly moves any more, for want of video memory most often: nothing can be measured there, and the menu can hardly be
// reached to stop it. True: it has stopped, and yours are back.
bool CalGivesUp(Config& cfg, double now)
{
    const double span = now - g_cal.seen;
    g_cal.seen = now;

    DWORD foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
    const int step = g_measure.active ? g_measure.At() : 1000 + (int) g_cal.stage + 10 * g_cal.round;

    // In the background many games slow themselves down.
    if (foreground != GetCurrentProcessId() || step != g_cal.step || span > 20.0)
    {
        g_cal.step = step;
        g_cal.stepAt = now;
    }

    if (foreground != GetCurrentProcessId())
    {
        g_cal.slow = 0;
        return false;
    }

    g_cal.slow = span > 0.2 && span <= 20.0 ? g_cal.slow + 1 : 0;

    if (g_cal.slow < 6 && now - g_cal.stepAt < 110.0)
        return false;

    const std::string at = g_measure.active ? g_measure.Doing() : std::string("the choice");
    LOG_WARN("DLSS-NR Calibrate: stopped by itself on \"{}\", {} slow frames, {:.0f} s on it, {}x{}, {:.1f} of {:.1f} GB", at, g_cal.slow,
             now - g_cal.stepAt, g_nr.width, g_nr.height, g_memoryRead.usedGb, g_memoryRead.totalGb);
    char text[400];
    snprintf(text, sizeof(text),
             Lang::T("Stopped by itself: the game hardly moved any more while trying \"%s\", and your settings are back. At %u x %u this is too"
                     " much for the graphics card: lower the game's resolution, or its textures."),
             Lang::T(at.c_str()), g_nr.width, g_nr.height);
    g_calProblem = text;
    g_measureFilmStop = true;
    MeasureEnd(cfg, "Stopped: your settings are back");
    return true;
}

// It is settled what becomes of it: in words, for the menu and for costs.txt.
void CalSettle(Config& cfg, double now)
{
    using namespace DlssNrCalibrate;
    const Search::Try* best = g_cal.search.Best();
    g_cal.stage = CalStage::Ready;
    g_cal.kept = g_cal.kept || best == nullptr || best->mine;

    if (g_cal.kept)
    {
        g_cal.words = Lang::T("Your settings are kept.");
        const auto& r = g_cal.mine.read;
        g_cal.verdict = best == nullptr && !g_cal.mineKnown ? std::string(Lang::T("Nothing could be measured here."))
                        : g_cal.search.Elsewhere() ? Verdict(g_cal.search, g_cal.goal, 0.0)
                        : g_cal.mine.holds ? Said("They are smooth here, and nothing with a plainly better picture is: %.1f frames drawn a second, %.1f%% of them late, GPU at %.0f%%.", r.fps, r.late, std::max(r.load, 0.0))
                                           : Said("Nothing here is smoother: %.1f frames drawn a second of the %.0f wanted, %.1f%% of them late. Lower the game's own settings, or aim for fewer frames.", r.fps, g_cal.goal.fps, r.late);
    }
    else
    {
        g_cal.chosen = best->set;
        g_cal.words = Words(g_cal.chosen, true);
        g_cal.verdict = Verdict(g_cal.search, g_cal.goal, g_cal.known.passLess);
    }

    if (g_memoryRead.totalGb > 0.0 && g_memoryRead.usedGb > g_memoryRead.totalGb - 0.35)
        g_cal.verdict += Said(" Video memory is nearly full (%.1f of %.1f GB), and that alone makes a game stutter: lower its textures.", g_memoryRead.usedGb,
                              g_memoryRead.totalGb);

    if (!g_cal.pictures)
        g_cal.verdict += Lang::T(" No pictures could be taken: how much each setting changes this game's picture is taken from the games the fork was made with.");
    else if (g_cal.missing.missing > 0)
        g_cal.verdict += Said(" %d of %d pictures could not be compared here: for those, it goes by the games the fork was made with.", g_cal.missing.missing,
                              g_cal.missing.all);
    else if (g_cal.missing.weight < 0.6)
        g_cal.verdict += Said(" The light of this scene comes and goes, and its pictures say little (give or take %.0f%%): it goes by the games the fork was"
                              " made with as well. Calibrate in another place to do without them.", g_cal.known.noise);

    const int floor = DlssNrAuto::SizeController::FloorFor((float) g_cal.chosen.scale * 0.01f);
    const int smaller = floor > 0 && ResizeKnown() && !EffPreSr(cfg) ? (int) std::lround(g_cal.chosen.scale * DlssNrAuto::SizeController::kPart[floor]) : 0; // 0: it does not

    if (!g_cal.held)
        g_cal.verdict += Said(" Nothing holds the game at %.0f drawn frames a second: set a limit, or the GPU will be full all the same.", g_cal.goal.fps);
    else if (!g_cal.kept && g_cal.chosen.pace < g_cal.goal.maxPace)
        g_cal.verdict += smaller > 0 ? Said(" In a heavier scene the size goes down by itself, from %d%% to %d%% at most, then Speed goes up; both come back.", g_cal.chosen.scale, smaller)
                                     : Said(" In a heavier scene Speed goes up by itself, from x%d to x%d at most, and comes back.", g_cal.chosen.pace, g_cal.goal.maxPace);
    else if (!g_cal.kept && smaller > 0)
        g_cal.verdict += Said(" In a heavier scene the size goes down by itself, from %d%% to %d%% at most, and comes back.", g_cal.chosen.scale, smaller);

    // Nothing is left for a heavier scene.
    if (!g_cal.kept && (!g_cal.held || smaller == 0) && g_cal.chosen.pace >= DlssNrAuto::Controller::kMost)
        g_cal.verdict += Lang::T(" Speed is at its highest already, with nothing in reserve for a heavier scene: something lighter is safer, a pass less or a smaller size.");
    else if (!g_cal.kept && g_cal.chosen.pace > g_cal.goal.wish)
        g_cal.verdict += Said(" Nothing was smooth up to the x%d you aim for.", g_cal.goal.wish);

    const auto& k = g_cal.known;
    std::string text = std::format("  at {}x{}\n  wanted: {} passes, {:.0f} frames a second, {:.0f}% of the GPU free; the game takes {:.1f} ms of {:.1f}, {:.1f} where it was heavy\n", g_nr.width, g_nr.height,
                                   g_cal.goal.passes, g_cal.goal.fps, g_cal.goal.spare * 100.0, k.game, g_cal.goal.Budget(), g_cal.goal.heavy);

    if (g_cal.mineKnown)
        text += std::format("  yours: {:.1f} fps, {:.1f}% late, GPU {:.0f}%, {:.2f} ms, longest {:.2f}: {}; Speed x{}, picture {:.0f}%, fault {:.1f}\n", g_cal.mine.read.fps, g_cal.mine.read.late,
                            g_cal.mine.read.load, g_cal.mine.mean, g_cal.mine.longest, g_cal.mine.holds ? "smooth" : "not smooth", g_cal.minePace, k.mine.picture, g_cal.mine.harm);

    text += std::format("  from: {}, {:.2f} ms, longest {:.2f}; pictures of {}\n", Words(g_cal.base), k.mean, k.longest, g_cal.same ? "the same moment, played again" : "different moments");

    for (const auto& t : g_measure.tried)
        if (t.what != DlssNrCosts::What::Yours)
            text += std::format("  {:<34} {:+6.2f} ms, longest {:+6.2f}, picture {:.0f}%, detail {:.0f}%\n",
                                t.what == DlssNrCosts::What::Mine ? std::string("yours") : g_measure.Doing({ t.what, t.value }), t.mean - t.yoursMean, t.longest - t.yoursLongest, t.picture, t.detail);

    text += std::format("  that one: picture {:.0f}% give or take {:.1f}, detail {:.0f}%; {} of {} not compared, the usual taken for them; weight {:.2f}; freed {} times\n",
                        g_cal.basePicture, k.noise, g_cal.baseDetail, g_cal.missing.missing, g_cal.missing.all, g_cal.missing.weight, g_cal.frees);

    if (!g_cal.compared.empty())
        text += "  compared: " + g_cal.compared + "\n";

    text += "  the GPU's work for a frame, and the video memory: " + g_cal.readings + "\n";
    int shown = 0;

    for (const auto& t : g_cal.search.Tries())
        if (++shown <= 12)
            text += std::format("  {:>2}. fault {:5.1f}  {:5.1f} ms  {}{}\n", shown, t.harm, t.mean, t.mine ? std::string("yours") : Words(t.set), !t.done ? "" : t.holds ? "  <- smooth" : "  <- not smooth");

    text += "  tried for real:\n" + g_cal.tries;
    text += std::format("  chosen: {}\n  {}\n", g_cal.kept ? std::string("yours are kept") : Words(g_cal.chosen), g_cal.verdict);
    CalWrite(text);
}

// Under g_costMutex.
void MeasureBegin(const DlssNrCosts::Measurer::Yours& y, const std::string& notes, bool keepFilm)
{
    g_measuring = true;
    g_costWatch.Forget();
    g_measure.Start(y, SmoothClock());
    g_measureAsk = -1;
    g_measurePicturing = false;
    g_measureFilmStop = false;
    g_measureFilmed = false;
    g_measureNames = g_measure.Names();
    g_measureNotes = notes;
    g_measureBest = g_measure.Best();
    g_measureKeepFilm = keepFilm;
    g_measureFilmFor = g_measure.Pictures();

    // Nothing of an earlier one.
    std::vector<double> old, older;
    DlssNrFilm_Dx12::TakeLook(old, older);
}

// The settings one by one. Under g_costMutex.
void CalBegin(double now)
{
    DlssNrCosts::Measurer::Yours y;
    y.pictures = true;
    y.passes = g_cal.goal.passes;
    y.pace = g_cal.base.pace;
    y.cut = g_cal.base.cut;
    y.calibrate = g_cal.goal.maxPace;
    y.sizes = g_cal.goal.sizes;
    y.scale = g_cal.base.scale;
    y.scalePossible = !EffPreSr(*Config::Instance());
    // Not tried: seen in play, the colour of a jacket came and went with the view, by a whole stop. It can still be put on by hand.
    y.sharePossible = false;
    y.same = g_cal.same = g_replay.Ready();
    g_cal.stage = CalStage::Trying;
    g_cal.recording = false;
    g_cal.at = now;
    MeasureBegin(y, g_cal.notes, false);
}

void CalTick(Config& cfg, double now, int turn, bool building)
{
    using namespace DlssNrCalibrate;

    if (CalGivesUp(cfg, now))
        return;

    // Every frame as it comes, whatever is on.
    g_cal.flow.Add((now - g_cal.flowAt) * 1000.0, g_loadRead);
    g_cal.flowAt = now;

    switch (g_cal.stage)
    {
    case CalStage::Yours:
    {
        if (g_cal.recording)
        {
            // Half a second of the game, kept to be played again.
            if (g_replay.Recording() && now - g_cal.at < 4.0)
                break;

            if (g_replay.Recording())
                g_replay.LetGo();

            CalBegin(now);
            break;
        }

        if (!g_cal.looking)
        {
            if (building)
                g_cal.at = now;

            if (now - g_cal.at >= 1.0)
            {
                g_cal.flow.Clear();
                g_costStream.Clear();
                g_cal.looking = true;
                g_cal.at = now;
            }

            break;
        }

        const auto read = g_cal.flow.Get();
        g_cal.held = read.fps < g_cal.goal.fps * 1.05;
        const Hold hold = Holds(read, g_cal.goal, g_cal.held);

        if (hold == Hold::Unsure && now - g_cal.at < 20.0)
            break;

        const auto window = g_costStream.Read(turn);

        if (!window.valid && now - g_cal.at < 20.0)
            break;

        if (window.valid && read.fps > 1.0)
        {
            g_cal.mineKnown = true;
            g_cal.mine.mine = g_cal.mine.done = true;
            g_cal.mine.holds = hold == Hold::Yes;
            g_cal.mine.read = read;
            g_cal.mine.mean = window.mean, g_cal.mine.longest = window.longest;

            // With yours on, and nothing else going on: the best there is of what the game itself takes.
            if (read.load >= 0.0)
                g_cal.game = std::max(read.load * 0.01 * 1000.0 / read.fps - window.mean, 0.0);
        }

        g_cal.minePace = turn, g_cal.mineCut = EffCut(cfg), g_cal.minePasses = (int) EffPasses(cfg);

        // With passes that share their work they are no answer, nor of other sizes than those that were chosen.
        if (EffShare(cfg) > 0)
            g_cal.minePasses = 0;

        if (g_cal.goal.sizes)
        {
            const double first = !cfg.DlssNrFirstPassSmall.value_or_default()        ? 100.0
                                 : cfg.DlssNrFirstPassRatio.value_or_default() > 0.0f ? cfg.DlssNrFirstPassRatio.value_or_default() * 100.0
                                 : cfg.DlssNrFirstPassHalf.value_or_default()        ? 50.0
                                                                                     : 66.7;

            if (std::fabs(cfg.DlssNrWorkingScale.value_or_default() * 100.0 - g_cal.goal.scale) > 0.6 ||
                (g_cal.goal.passes >= 2 && std::fabs(first - (g_cal.base.first > 0 ? g_cal.base.firstAt : 100)) > 1.1))
                g_cal.minePasses = 0;
        }
        LOG_INFO("DLSS-NR Calibrate: yours {}: {:.1f} fps, {:.1f}% late, GPU {:.0f}%, {:.1f} ms of DLSS 5, the game {:.1f}", hold == Hold::Yes ? "are smooth" : "are not smooth",
                 read.fps, read.late, read.load, window.mean, g_cal.game);

        // Not where the pass runs before the upscaler: what it is given there is not what is played.
        if (!EffPreSr(cfg) && g_replay.Record())
        {
            g_cal.recording = true;
            g_cal.at = now;
            break;
        }

        CalBegin(now);
        break;
    }
    case CalStage::Trying:
    {
        if (g_cal.freeing)
        {
            // Not ticked meanwhile: the step begins again by itself afterwards, as when the game was away.
            const bool free = g_loadRead >= 0.0 && g_loadRead < 95.0 && g_meterRead.valid && g_meterRead.fps >= g_cal.goal.fps * 0.9;

            if ((free && now - g_cal.freeAt >= 4.0) || now - g_cal.freeAt >= 20.0)
            {
                LOG_INFO("DLSS-NR Calibrate: {} after {:.0f} s at x8, GPU {:.0f}%, {:.1f} fps", free ? "free again" : "still full", now - g_cal.freeAt, g_loadRead,
                         g_meterRead.fps);
                g_cal.freeing = false;
            }

            break;
        }

        // Known before the first try, and a third over it: what a frame takes on the GPU, the heaviest settings included.
        if (const auto window = g_costStream.Read(turn); window.valid && g_cal.game > 0.0 && g_measure.Still(now) >= 3.2 && !building && g_loadRead >= 97.0 &&
            g_meterRead.valid && g_meterRead.fps > 1.0 && g_cal.frees < 6 && g_cal.freedStep != (int) g_measure.At() &&
            1000.0 / g_meterRead.fps > 1.6 * (g_cal.game + window.mean) && g_meterRead.fps < g_cal.goal.fps * 0.8)
        {
            LOG_WARN("DLSS-NR Calibrate: the GPU is stuck on \"{}\": {:.0f} ms a frame, {:.0f} of the game and {:.0f} of DLSS 5, {:.1f} GB, {} moved out of it", g_measure.Doing(),
                     1000.0 / g_meterRead.fps, g_cal.game, window.mean, g_memoryRead.usedGb, g_memoryRead.evictions - g_cal.evictions);
            CalLightest(cfg);
            g_cal.freeing = true, g_cal.freeAt = now, g_cal.freedStep = (int) g_measure.At();
            ++g_cal.frees;
            break;
        }

        if (g_measure.Tick(now, turn, building, g_memoryRead.usedGb, g_costStream, g_measurePicturing))
            MeasureApply(cfg, g_measure.Now());

        if (g_measure.active)
        {
            if (g_measure.TakePictures())
            {
                g_measureAsk = g_measure.At() - 1;
                g_measurePicturing = true;
            }

            break;
        }

        CalApply(cfg, g_cal.base);
        g_measure.rows.clear(); // against what it starts from, not against yours
        g_measureFilmStop = true;
        g_cal.stage = CalStage::Looking;
        g_cal.at = now;
        break;
    }
    case CalStage::Looking:
    {
        std::vector<double> differs, details;
        std::vector<DlssNrLook::Why> why;
        g_cal.pictures = DlssNrFilm_Dx12::TakeLook(differs, details, &why);

        // Without them it goes by what they usually say.
        if (!g_cal.pictures && now - g_cal.at < (g_measureFilmed ? 40.0 : 1.0))
            break;

        if (g_cal.pictures)
            g_measure.Pictures(differs, details);

        g_replayStop = true;
        g_cal.known = Sort(g_cal.goal, g_cal.base, g_cal.mineKnown && g_cal.game > 0.0 ? g_cal.game : Game(g_cal.busy, g_measure.tried, g_cal.game, g_cal.goal.Budget()),
                           g_measure.tried);
        g_cal.basePicture = g_cal.known.picture, g_cal.baseDetail = g_cal.known.detail;
        const auto mine = g_cal.known.mine;
        g_cal.missing = Fill(g_cal.known);
        Derive(g_cal.known);
        g_cal.known.passLess = Round(g_cal.known) / g_cal.known.base.pace / std::max(g_cal.goal.passes, 1);

        // For whoever wants to know why one could not be compared.
        for (const auto& t : g_measure.tried)
            if ((size_t) t.step < why.size() && why[(size_t) t.step].kept >= 0.0)
            {
                const auto& w = why[(size_t) t.step];
                g_cal.compared += std::format("{}{}: {:.0f}% of it (other light {:.0f}, DLSS 5 itself {:.0f}, out of sight {:.0f}, view {:.1f}, whole {:+.2f}, way {})",
                                              g_cal.compared.empty() ? "" : "; ", g_measure.Doing({ t.what, t.value }), w.kept, w.light, w.own, w.out,
                                              w.shift, w.whole, w.way);
            }

        // Yours are one of them, with a picture of their own.
        if (g_cal.mineKnown)
        {
            const auto& k = g_cal.known;
            const double more = mine.picture >= 0.0 && k.picture >= 0.0 ? std::max(mine.picture - k.picture, 0.0) : 15.0;
            const double less = mine.detail >= 0.0 && k.detail >= 0.0 ? std::max(k.detail - mine.detail, 0.0) : 0.0;
            g_cal.mine.harm = Harm(more, less, Trail(g_cal.minePace, g_cal.mineCut), g_cal.goal.Budget()) + 0.02 * g_cal.mine.mean + DlssNrCalibrate::Above(g_cal.minePace, g_cal.goal);
        }

        // Other passes than yours were asked for: then yours are not an answer.
        const bool mineCounts = g_cal.mineKnown && g_cal.minePasses == g_cal.goal.passes;
        g_cal.search.Start(g_cal.known, g_cal.known.game, mineCounts ? &g_cal.mine : nullptr);

        if (!CalNext(cfg, now))
            CalSettle(cfg, now);
        else if (g_cal.frees > 0 || g_loadRead >= 97.0)
            CalFreeFirst(cfg, now);

        break;
    }
    case CalStage::Checking:
    {
        if (!g_cal.looking)
        {
            if (building)
                g_cal.at = now;

            if (now - g_cal.at >= DlssNrCosts::Measurer::kSettleBuilt)
            {
                g_costStream.Clear();
                g_cal.flow.Clear();
                g_cal.looking = true;
                g_cal.at = now;
            }

            break;
        }

        // Full, and slower than wanted. With frame generation it can be stuck there: A Plague Tale, once late after the heavy
        // settings, stayed at 24 frames a second and a full GPU with ones that hold 30 with room to spare, until Speed was at x8
        // for a moment. So that comes first, and only a choice that is full again after it does not fit.
        const bool full = g_loadRead >= 98.0 && g_meterRead.valid && g_meterRead.fps < g_cal.goal.fps * 0.97;

        if (g_cal.relief)
        {
            const bool free = g_loadRead >= 0.0 && g_loadRead < 95.0 && g_meterRead.valid && g_meterRead.fps >= g_cal.goal.fps * 0.97;

            if ((free && now - g_cal.at >= 5.0) || now - g_cal.at >= 20.0)
            {
                LOG_INFO("DLSS-NR Calibrate: {} after {:.0f} s at x8, GPU {:.0f}%, {:.1f} fps", free ? "free again" : "still full", now - g_cal.at,
                         g_loadRead, g_meterRead.fps);

                if (g_cal.again)
                    MeasureRestore(cfg);
                else
                    CalApply(cfg, g_cal.chosen);

                g_cal.relief = false, g_cal.relieved = !g_cal.before, g_cal.before = false;
                g_cal.looking = false;
                g_cal.at = now;
            }

            break;
        }

        // Not where it is no wonder: only when it should have fitted, as reckoned.
        const double reckoned = g_cal.known.game + (g_cal.again ? g_cal.mine.mean : Work(g_cal.known, g_cal.chosen).mean);

        if (full && !g_cal.relieved && (g_cal.again || g_cal.chosen.pace < 8) && g_cal.reliefs < 8 && reckoned < g_cal.goal.Budget() * 0.97)
        {
            if (now - g_cal.at >= 4.0)
            {
                LOG_INFO("DLSS-NR Calibrate: GPU {:.0f}%, {:.1f} fps: the lightest for a moment", g_loadRead, g_meterRead.fps);
                CalLightest(cfg);
                g_cal.relief = true;
                ++g_cal.reliefs;
                g_cal.at = now;
            }

            break;
        }

        const auto read = g_cal.flow.Get();
        const Hold hold = Holds(read, g_cal.goal, g_cal.held);

        if (hold == Hold::Unsure && now - g_cal.at < 25.0)
            break;

        const auto window = g_costStream.Read(turn);
        const bool holds = hold == Hold::Yes;
        g_cal.tries += std::format("  {}: {:.1f} fps, {:.1f}% late, GPU {:.0f}%, {:.2f} ms, longest {:.2f}, over {:.0f} s: {}\n",
                                   g_cal.again ? std::string("yours once more") : Words(g_cal.chosen), read.fps, read.late, read.load, window.mean, window.longest,
                                   read.seconds, holds ? "smooth" : "not smooth");
        LOG_INFO("DLSS-NR Calibrate: {:.1f} fps, {:.1f}% late, GPU {:.0f}%: {}", read.fps, read.late, read.load, holds ? "smooth" : "not smooth");

        if (g_cal.again)
        {
            // The scene has become lighter since the beginning, and what was found instead owes it to that.
            g_cal.kept = holds;

            if (holds)
                g_cal.mine.read = read, g_cal.mine.holds = true;

            CalSettle(cfg, now);
            break;
        }

        // Far slower than its work takes, on a full GPU: stuck. It did not hold, but how slow it was says nothing of the lighter ones.
        const double takes = window.valid && g_cal.known.game > 0.0 ? g_cal.known.game + window.mean : 0.0;
        const bool stuck = !holds && takes > 0.0 && read.load >= 95.0 && read.fps > 1.0 && 1000.0 / read.fps > 1.25 * takes;

        if (stuck)
            LOG_INFO("DLSS-NR Calibrate: stuck, its own work leaves room for {:.1f} fps", 1000.0 / takes);

        if (!g_cal.search.Went(read, holds, window.valid ? window.mean : 0.0, window.longest, stuck ? std::min(1000.0 / takes, g_cal.goal.fps) : -1.0) &&
            CalNext(cfg, now))
        {
            if (read.load >= 95.0)
                CalFreeFirst(cfg, now);

            break;
        }

        // Yours had a better picture and only just did not hold: once more, before they are given up.
        const auto* best = g_cal.search.Best();

        if (best != nullptr && best->holds && !best->mine && g_cal.mineKnown && g_cal.minePasses == g_cal.goal.passes && !g_cal.mine.holds &&
            g_cal.mine.harm < best->harm && g_cal.mine.read.fps > g_cal.goal.fps * 0.9 && g_cal.mine.read.late < 12.0)
        {
            g_cal.again = true;
            MeasureRestore(cfg);
            g_cal.looking = false, g_cal.relief = g_cal.relieved = false;
            g_cal.at = now;
            break;
        }

        CalSettle(cfg, now);
        break;
    }
    default: break;
    }
}

// ---- DLSS 5 Lab ----------------------------------------------------------------------------------------------------------
// Under g_costMutex. Nothing but the model: on every frame, without Periphery, without what is carried or corrected.
void LabApply(Config& cfg)
{
    const auto& step = g_labNow.sizes[g_labNow.at];
    DlssNrCalibrate::Set s;
    s.passes = step.passes > 0 ? step.passes : g_labNow.passes, s.pace = 1;
    CalApply(cfg, s);
    cfg.DlssNrWorkingScale.set_volatile_value(step.size == 0 ? 1.0f : (float) step.size * 0.01f);
    cfg.DlssNrCleanOutlines.set_volatile_value(0.0f);
    g_labFirst = step.size > 0 && step.first < step.size ? (float) step.first / (float) step.size : 0.0f;
}

void LabEnd(Config& cfg, bool complete, const std::string& said)
{
    TheLab().End(complete);
    g_labSaid = said;
    g_labRunsRead = false;
    MeasureEnd(cfg, said);
}

// One pass at the whole size and at half of it are measured: what everything else costs follows, and what of it fits.
bool LabCombos(double whole, double half)
{
    Lab& l = g_labNow;
    const auto cost = DlssNrChoose::Cost::From(whole, half, FullPicture());
    l.room.Measured(l.ran, cost, l.ranPace, l.ranMean);
    l.combos = DlssNrChoose::Combos(cost, l.room, l.thorough);
    g_labCost = cost, g_labRoom = l.room;
    LOG_INFO("DLSS 5 Lab, to choose from: one pass {:.2f} ms whole, {:.2f} at half; the game {:.1f} of {:.1f} ms, Speed up to x{}: {} fit; what ran took {:.1f} ms at x{}, carrying {:.2f} of what is reckoned", whole, half,
             l.room.game, l.room.frame, l.room.pace, l.combos.size(), l.ranMean, l.ranPace, l.room.around);

    for (const auto& c : l.combos)
    {
        LOG_INFO("  passes {}, first {}%, last {}%: {:.1f} ms", c.passes, c.first, c.size, c.ms);

        // The two that were measured have theirs.
        if (c.passes > 1 || (c.size != 100 && c.size != 50))
            if (l.sizes.size() < kChoosePictures)
                l.sizes.push_back(LabStep(c));
    }

    TheLab().Steps(l.sizes);
    return !l.combos.empty();
}

void LabNext(Config& cfg, double now)
{
    Lab& l = g_labNow;

    if (++l.at >= l.sizes.size())
    {
        if (!l.choose)
        {
            LabEnd(cfg, true, "Done: the results are in DLSS 5 Lab");
            return;
        }

        // Of those that did come.
        const auto there = TheLab().Pictures();
        g_labCombos[g_labPlace].clear();

        for (const auto& c : l.combos)
        {
            const auto s = LabStep(c);

            if (std::any_of(there.begin(), there.end(), [&](const auto& t) { return t.passes == s.passes && t.size == s.size && t.first == s.first; }))
                g_labCombos[g_labPlace].push_back(c);
        }

        LabEnd(cfg, false, g_labCombos[g_labPlace].size() < 2 ? "Nothing to choose from: only one of them fits. Allow a higher Speed, or lower the FPS wanted." : "");

        if (g_labCombos[g_labPlace].size() < 2)
            g_labCombos[g_labPlace].clear(), g_labNoFit = true;

        return;
    }

    // Without DLSS 5 and the whole size are the same model.
    LabApply(cfg);
    l.stage = LabStage::Build;
    l.since = l.stepSince = now;
}

// ---- the style: the same moment with one look after the other ----

void StyleApply(Config& cfg, const DlssNrStyle::Look& look)
{
    LabApply(cfg);
    cfg.DlssNrStyle.set_volatile_value((uint32_t) std::clamp(look.style, 0, 2));
    cfg.DlssNrPassStyles.set_volatile_value(look.passes);
    cfg.DlssNrTransferStrength.set_volatile_value(look.strength);
    cfg.DlssNrLocalTone.set_volatile_value(look.tone);
    cfg.DlssNrColourStrength.set_volatile_value(look.colour);
    cfg.DlssNrLocalStructure.set_volatile_value(look.structure);
    cfg.DlssNrSkinStructure.set_volatile_value(look.skin < 0.0f ? -1.0f : look.skin);
    cfg.DlssNrCleanOutlines.set_volatile_value(look.outlines);
    cfg.DlssNrSkinStrength.set_volatile_value(look.skinStrength);
    cfg.DlssNrSkinColour.set_volatile_value(look.skinColour);
    cfg.DlssNrSkinSoftness.set_volatile_value(look.skinSoft);
}

void StyleTick(Config& cfg, double now, bool building)
{
    Lab& l = g_labNow;
    auto wanted = [&](const DlssNrStyle::Look& look) { return std::find(l.wants.begin(), l.wants.end(), look) != l.wants.end(); };

    switch (l.stage)
    {
    case LabStage::Idle:
    {
        const DlssNrStyle::Look* next = nullptr;

        for (const auto& w : l.wants)
            if (std::none_of(l.looks.begin(), l.looks.end(), [&](const auto& have) { return have.has_value() && *have == w; }))
            {
                next = &w;
                break;
            }

        if (next == nullptr)
            break;

        // Where there is nothing, or nothing that is wanted.
        size_t at = l.looks.size();

        for (size_t i = 0; i < l.looks.size(); ++i)
            if (!l.looks[i].has_value() || !wanted(*l.looks[i]))
            {
                at = i;

                if (!l.looks[i].has_value())
                    break;
            }

        if (at == l.looks.size())
            break;

        TheLab().Anew((int) at);
        l.builds = !l.on.has_value() || l.on->Builds(*next);
        l.looks[at] = l.on = *next;
        l.sure[at] = 0;
        l.takes = 0;
        l.at = at;
        StyleApply(cfg, *next);
        l.stage = LabStage::Build;
        l.since = l.stepSince = now;
        break;
    }

    case LabStage::Build:
        if (building)
            l.since = now;

        // Not wanted any more, before it was made.
        if (!wanted(*l.looks[l.at]))
        {
            l.looks[l.at].reset();
            l.stage = LabStage::Idle;
            break;
        }

        if (const auto& s = l.sizes[l.at]; now - l.since < (l.builds ? 1.2 : 0.3) || !TuningMatchesFeature(cfg) || (s.first < s.size) != g_nr.firstWasSmall ||
                                                 (int) g_nr.passesRun != std::max(s.passes, 1))
        {
            if (now - l.stepSince > 30.0)
                LabEnd(cfg, false, "Stopped: DLSS 5 did not take the settings that were to be compared");

            break;
        }

        TheLab().Want((int) l.at);
        g_replay.Play();
        l.stage = LabStage::Picture;
        l.since = now;
        break;

    case LabStage::Picture:
        if (TheLab().Busy())
        {
            if (!g_replay.Playing() && now - l.since > 4.0 && TheLab().Wanting())
                g_replay.Play(), l.since = now;

            if (now - l.stepSince > 60.0)
                LabEnd(cfg, false, "Stopped by itself: the game hardly moved any more");

            break;
        }

        // Once more, and only when it comes out the same is it shown. One that was taken while something was still finding its feet would
        // be liked, or not, for what it is not.
        ++l.takes;

        if (const double off = TheLab().Disagree(); l.takes == 1 || (l.takes < 5 && off > 2.0))
        {
            if (l.takes > 1)
                LOG_INFO("DLSS 5 style: picture {}, taken {} times: not the same on {:.2f}% of it, {} pass(es)", l.at, l.takes, off, g_nr.passesRun);

            TheLab().Want((int) l.at);
            g_replay.Play();
            l.since = now;
            break;
        }
        else
            LOG_INFO("DLSS 5 style: picture {}, taken {} times: not the same on {:.2f}% of it", l.at, l.takes, off);

        l.sure[l.at] = 1;
        LOG_INFO("DLSS 5 style: picture {} after {:.1f} s: style {} [{}], strength {:.2f}, tone {:.2f}, colour {:.2f}, structure {:.2f}, skin {:.2f}, outlines {:.2f}", l.at,
                 now - l.stepSince, l.on->style, l.on->passes, l.on->strength, l.on->tone, l.on->colour, l.on->structure, l.on->skin, l.on->outlines);
        l.stage = LabStage::Idle;
        break;

    default: break;
    }
}

void LabTick(Config& cfg, double now, int turn, bool building)
{
    Lab& l = g_labNow;
    const double span = now - l.seen;
    l.seen = now;

    // It is looked at for as long as one likes.
    if (l.stage == LabStage::Live)
    {
        if (building)
            l.since = now;

        return;
    }

    // The game was away: this one from its beginning.
    if (span > 1.0 && l.stage != LabStage::Moment)
        l.since = l.stepSince = now, l.stage = l.stage == LabStage::Cost ? LabStage::Build : l.stage;

    // DLSS 5 has just been put right (WatchColours): what was taken meanwhile may be of that. Once more, and the one before too where this one
    // had only just begun.
    if (g_watchPicture.exchange(false) && l.begun && l.stage != LabStage::Moment)
    {
        LOG_WARN("DLSS 5 Lab: picture {} once more", l.at);
        TheLab().Want(-1);
        l.since = l.stepSince = now;

        if (l.style)
        {
            if (l.at < l.looks.size())
                l.looks[l.at].reset();

            l.stage = LabStage::Idle;
        }
        else
        {
            if (l.stage == LabStage::Build && l.at > 0)
                --l.at, LabApply(cfg);

            l.stage = LabStage::Build;
        }

        return;
    }

    if (TheLab().Failed() && l.begun)
    {
        LabEnd(cfg, false, "Stopped: the game changed its resolution");
        return;
    }

    if (l.style && l.stage != LabStage::Moment)
    {
        StyleTick(cfg, now, building);
        return;
    }

    // To choose from: one that will not come is left out, once there is something to choose from.
    if (l.choose && l.stage != LabStage::Moment && l.at >= 2 && now - l.stepSince > 25.0)
    {
        LOG_WARN("DLSS 5 Lab: {} passes at {}%, first {}%, did not come", l.sizes[l.at].passes, l.sizes[l.at].size, l.sizes[l.at].first);
        TheLab().Want(-1);
        LabNext(cfg, now);
        return;
    }

    if (now - l.stepSince > 90.0)
    {
        LabEnd(cfg, false, "Stopped by itself: the game hardly moved any more");
        return;
    }

    switch (l.stage)
    {
    case LabStage::Moment:
        if (g_labAsked)
            break;

        if (g_replay.Recording())
        {
            if (now - l.since > 15.0)
                LabEnd(cfg, false, "Stopped: this game's pictures cannot be kept");

            break;
        }

        if (!g_replay.Ready() || !l.begun)
        {
            if (g_replay.Failed() || TheLab().Failed())
                LabEnd(cfg, false,
                       (g_replay.Failed() && g_replay.Unreadable()) || TheLab().Unreadable() ? "Stopped: this game's pictures cannot be kept"
                                                                                          : "Stopped: too little of the computer's memory is free");

            break;
        }

        if (l.style)
        {
            TheLab().Points();
            l.stage = LabStage::Idle;
            l.since = l.stepSince = now;
            break;
        }

        LabApply(cfg);
        l.stage = LabStage::Build;
        l.since = l.stepSince = now;
        break;

    case LabStage::Build:
        if (building)
            l.since = now;

        // The moment that is played starts it anew: only what is measured has to settle.
        if (const bool measured = !l.choose || (l.combos.empty() && l.at < 2); !measured)
        {
            const auto& s = l.sizes[l.at];

            if (now - l.since < 1.2 || (s.first < s.size) != g_nr.firstWasSmall || (s.passes > 0 && (int) g_nr.passesRun != s.passes))
                break;

            TheLab().Want((int) l.at);
            g_replay.Play();
            l.stage = LabStage::Picture;
            l.since = now;
            break;
        }

        // The first pass does not run at the size it was asked to: a picture of it would be of something else.
        if (const auto& s = l.sizes[l.at]; now - l.since >= DlssNrCosts::Measurer::kSettleBuilt && s.size > 0 && (s.first < s.size) != g_nr.firstWasSmall)
        {
            if (now - l.stepSince > 25.0)
                LabEnd(cfg, false, "Stopped: the first pass could not be made at another size");

            break;
        }

        if (now - l.since >= DlssNrCosts::Measurer::kSettleBuilt)
        {
            g_costStream.Clear();
            l.stage = LabStage::Cost;
            l.since = now;
        }

        break;

    case LabStage::Cost:
    {
        const auto window = g_costStream.Read(turn);

        if ((!window.valid || now - l.since < 2.5) && now - l.since < 15.0)
            break;

        if (window.valid && l.choose && l.at < 2)
            l.measured[l.at] = window.mean;

        if (window.valid && l.sizes[l.at].size != 0)
            TheLab().Cost((int) l.at, window.mean, g_memoryRead.usedGb);

        TheLab().Want((int) l.at);
        g_replay.Play();
        l.stage = LabStage::Picture;
        l.since = now;
        break;
    }
    case LabStage::Picture:
        if (TheLab().Busy())
        {
            // A frame of it went by without the pass: once more.
            if (!g_replay.Playing() && now - l.since > 4.0 && TheLab().Wanting())
                g_replay.Play(), l.since = now;

            break;
        }

        if (l.choose && l.combos.empty() && l.at == 1 && (l.measured[0] <= 0.0 || l.measured[1] <= 0.0 || !LabCombos(l.measured[0], l.measured[1])))
        {
            LabEnd(cfg, false, l.measured[0] <= 0.0 || l.measured[1] <= 0.0
                                   ? "Stopped: what DLSS 5 costs could not be measured"
                                   : "Nothing to choose from: DLSS 5 does not fit. Allow a higher Speed, or lower the FPS wanted.");
            g_labNoFit = l.measured[0] > 0.0 && l.measured[1] > 0.0;
            break;
        }

        LabNext(cfg, now);
        break;

    default: break;
    }
}

void CostTick()
{
    Config& cfg = *Config::Instance();
    std::lock_guard<std::mutex> lock(g_costMutex);
    const double now = SmoothClock();
    const int turn = CostTurn(cfg);
    const bool building = g_ownBuild > 0 || g_cacheHeld;

    if (turn != g_costTurn)
        g_costLately.Clear();

    if (g_labNow.stage != LabStage::Off)
        LabTick(cfg, now, turn, building);
    else if (g_cal.stage != CalStage::Off)
        CalTick(cfg, now, turn, building);
    else if (g_measure.active)
    {
        if (g_measure.Tick(now, turn, building, g_memoryRead.usedGb, g_costStream, g_measurePicturing))
        {
            MeasureApply(cfg, g_measure.Now());

            if (g_measure.Now().what == DlssNrCosts::What::Alone)
            {
                DlssNrEffects::gpuClock.wanted = true;
                DlssNrEffects::gpuClock.StartAlone();
            }
            else
                DlssNrEffects::gpuClock.alone = false;
        }

        if (g_measure.active && g_measure.TakePictures())
        {
            g_measureAsk = g_measure.At() - 1;
            g_measurePicturing = true;
        }

        if (!g_measure.active)
        {
            const double budget = DlssNrCosts::Budget(g_costFrame, DlssNr::SideReader::Get().refresh);
            MeasureEnd(cfg, "Measured: the results are in the menu");
            g_measureAdvice = DlssNrCosts::Advice(g_measure.rows, g_measure.yours, std::max(g_costGame, 0.0),
                                                  g_costGame >= 0.0 ? budget : 0.0, CostTurn(cfg),
                                                  g_meterRead.valid && g_meterRead.uneven == 0 && budget > 0.0 && g_meterRead.fps > 970.0 / budget);
            g_shareVerdict = DlssNrCosts::ShareVerdict(g_measure.rows, g_costGame, budget, DlssNr::SideReader::Get().refresh,
                                                       CostTurn(cfg), (int) EffPasses(cfg));
            g_steps.Ask(now + 2.0);

            // Beside the recordings, to be sent or compared later.
            const std::string table = DlssNrCosts::Table(g_measure.rows, g_measure.yours, g_measureAdvice) +
                                      (g_shareVerdict.text.empty() ? "" : "  Shared passes: " + g_shareVerdict.text + "\n") +
                                      "  Each step by itself: " + DlssNrEffects::Clock::Words(DlssNrEffects::gpuClock.stepsAlone) + "\n";
            LOG_INFO("DLSS-NR costs:\n{}", table);

            try
            {
                const auto folder = Util::DllPath().remove_filename() / "dlssnr-recordings";
                std::error_code error;
                std::filesystem::create_directories(folder, error);
                SYSTEMTIME t {};
                GetLocalTime(&t);
                std::ofstream(folder / "costs.txt", std::ios::app)
                    << std::format("{:04}-{:02}-{:02} {:02}:{:02}  Speed x{}, game {:.1f} ms, a frame may take {:.1f} ms\n{}\n", t.wYear,
                                   t.wMonth, t.wDay, t.wHour, t.wMinute, CostTurn(cfg), g_costGame, budget, table);
            }
            catch (...)
            {
            }
        }
    }
    else if (g_benchCompare < 0 && ActiveCompare() == 0)
    {
        const bool automatic = cfg.DlssNrAuto.value_or_default();

        // Auto went to another Speed: nothing to compare with any more.
        if (automatic && turn != g_costTurn)
            g_costWatch.Forget();

        const std::vector<DlssNrCosts::Watched> watched = {
            { "Periphery", cfg.DlssNrPeriphery.value_or_default() ? 1.0f : 0.0f },
            { "Periphery, full quality area", cfg.DlssNrPeripheryCenter.value_or_default() + 3.0f * cfg.DlssNrPeripheryCenterY.value_or_default() },
            { "Periphery, coverage", cfg.DlssNrCoverage.value_or_default() + 3.0f * cfg.DlssNrCoverageY.value_or_default() },
            { "Periphery, edge quality", cfg.DlssNrEdgeQuality.value_or_default() + 3.0f * cfg.DlssNrEdgeQualityY.value_or_default() },
            { "First pass", !cfg.DlssNrFirstPassSmall.value_or_default() ? 0.0f : cfg.DlssNrFirstPassHalf.value_or_default() ? 2.0f : 1.0f },
            { "Shared between passes", (float) std::clamp(cfg.DlssNrSharePasses.value_or_default(), 0, 3) },
            { "Passes cut in two", cfg.DlssNrCutPasses.value_or_default() ? 1.0f : 0.0f },
            { "Passes", (float) EffPasses(cfg) },
            { "Clean outlines", cfg.DlssNrCleanOutlines.value_or_default() > 0.0f ? 1.0f : 0.0f },
            { "Model resolution", cfg.DlssNrWorkingScale.value_or_default() },
            { "Speed", automatic ? 0.0f : (float) turn },
            { "Auto", automatic ? 1.0f : 0.0f },
        };

        if (g_costWatch.Tick(now, watched, turn, building, g_costStream))
        {
            g_costChange = g_costWatch.said;
            g_costChangeAt = now;
            LOG_INFO("DLSS-NR costs: {}", g_costChange);
        }
    }

    // The pictures of the last measure have been looked at, a few seconds after its end.
    if (std::vector<double> differs, details; !g_measure.active && g_cal.stage == CalStage::Off && DlssNrFilm_Dx12::TakeLook(differs, details))
    {
        g_measure.Pictures(differs, details);
        const std::string table = DlssNrCosts::PictureTable(g_measure.rows, g_measure.pictureYours, g_measure.pictureSpread);
        g_pictureChosen = false;
        g_picture = g_measure.pictureYours, g_pictureReckoned = false, g_pictureNoise = g_measure.pictureSpread * 0.5;
        LOG_INFO("DLSS-NR costs:\n{}", table);

        try
        {
            if (!table.empty())
                std::ofstream(Util::DllPath().remove_filename() / "dlssnr-recordings" / "costs.txt", std::ios::app) << table << "\n";
        }
        catch (...)
        {
        }
    }

    g_costTurn = turn;

    if (now - g_costReadAt < 0.5)
        return;

    g_costReadAt = now;

    if (const auto read = g_costLately.Read(turn, 300); read.valid)
    {
        g_costNow = read;
        g_costMean = read.mean, g_costLong = read.longest;
    }

    // While the settings are tried, only what Calibrate starts from says something, once the readings are all of it.
    if (g_measure.active || g_cal.stage != CalStage::Off || now < g_costQuiet)
    {
        if (g_cal.stage == CalStage::Trying && g_measure.Still(now) >= 3.2 && g_meterRead.valid && g_meterRead.fps > 1.0 && g_loadRead >= 0.0)
        {
            const double busy = g_loadRead * 0.01 * 1000.0 / g_meterRead.fps;

            if (g_measure.Now().what == DlssNrCosts::What::Yours)
                g_cal.busy.push_back(busy);

            if (g_cal.readingOf != (int) g_measure.At())
            {
                g_cal.readingOf = (int) g_measure.At();
                g_cal.readings += std::format("{}{} {:.1f} ms {:.0f}% {:.1f} GB +{}", g_cal.readings.empty() ? "" : ", ",
                                              g_measure.Now().what == DlssNrCosts::What::Yours ? std::string("base") : g_measure.Doing(), busy, g_loadRead, g_memoryRead.usedGb,
                                              g_memoryRead.evictions - g_cal.evictions);
                g_cal.evictions = g_memoryRead.evictions;
            }
        }

        return;
    }

    if (g_meterRead.valid && g_meterRead.fps > 1.0)
    {
        g_costFrame = 1000.0 / g_meterRead.fps;
        g_costMay = DlssNrCosts::Budget(g_costFrame, DlssNr::SideReader::Get().refresh);

        if (g_loadRead >= 0.0 && g_costNow.valid)
        {
            // The driver's load is over the last second or so: taken slowly.
            const double game = std::max(g_loadRead * 0.01 * g_costFrame - g_costNow.mean, 0.0);
            g_costGame = g_costGame < 0.0 ? game : g_costGame * 0.8 + game * 0.2;

            // Another resolution is another game.
            static unsigned long long size = 0;

            if (const auto is = (unsigned long long) FullPicture().w << 32 | FullPicture().h; std::exchange(size, is) != is)
                g_costHeavy.Clear();

            if (!g_choking)
                g_costHeavy.Add(now, g_costGame);

        }
    }
}

// Once per frame, after CostTick: what Calibrate has chosen becomes the settings, and they are saved. The ones from before are kept
// for Undo.
void CalFinish()
{
    Config& cfg = *Config::Instance();
    DlssNrCalibrate::Set s;
    std::optional<CalibrationUndo> undo;
    std::string words, verdict;
    double picture = -1.0, noise = 0.0;
    bool held = false, kept = false;

    {
        std::lock_guard<std::mutex> lock(g_costMutex);

        if (g_cal.stage != CalStage::Ready)
            return;

        s = g_cal.chosen, held = g_cal.held, words = g_cal.words, verdict = g_cal.verdict;
        const auto* best = g_cal.search.Best();
        g_calGood = g_cal.kept && (best == nullptr || best->mine) ? g_cal.mineKnown && g_cal.mine.holds : best != nullptr && best->holds;
        ++g_calDone;

        if (g_cal.kept)
        {
            // Nothing to put on and nothing to undo.
            g_calWords = words, g_calVerdict = verdict;
            g_pictureChosen = g_cal.goal.sizes;
            g_picture = g_cal.pictures ? g_cal.known.mine.picture : -1.0, g_pictureReckoned = false, g_pictureNoise = g_cal.known.noise;
            g_measure.pictureYours = -1.0;
            g_measureFilmStop = true;
            MeasureEnd(cfg, "Calibrated: your settings are kept");
            kept = true;
        }
        else
        {
            if (g_cal.pictures && g_cal.basePicture >= 0.0 && g_cal.missing.missing == 0)
                picture = std::min(g_cal.known.picture + DlssNrCalibrate::Work(g_cal.known, s).picture, 100.0);

            noise = g_cal.known.noise;
            g_measureFilmStop = true;
            MeasureEnd(cfg, "Calibrated: the settings are on, and saved");
        }
    }

    // They were chosen in "Help me choose" a moment before, more often than not, and are nowhere but here until now.
    if (kept)
    {
        {
            std::lock_guard<std::mutex> lock(g_autoMutex);
            AutoRestore(cfg);
        }

        DlssNr::CalibrateDone(&cfg);
        cfg.SaveIni();
        DlssNr::ProfileKeeps(&cfg);
        return;
    }

    {
        // What Auto had put over yours goes first.
        std::lock_guard<std::mutex> lock(g_autoMutex);
        AutoRestore(cfg);
        undo.emplace(CalibrationUndo { MeasureCopy(cfg), cfg.DlssNrAuto, cfg.DlssNrAutoMinPace, cfg.DlssNrAutoSize });
        cfg.DlssNrPasses = (uint32_t) s.passes;
        cfg.DlssNrSharePasses = s.share ? 3 : 0;
        cfg.DlssNrSpreadPasses = true;
        cfg.DlssNrCutPasses = s.cut;
        cfg.DlssNrFirstPassSmall = s.first > 0;
        cfg.DlssNrFirstPassHalf = s.first == 2;
        cfg.DlssNrFirstPassRatio = s.first == 3 ? (float) s.firstAt * 0.01f : 0.0f;
        cfg.DlssNrWorkingScale = (float) s.scale * 0.01f;
        cfg.DlssNrPeriphery = s.periphery > 0;

        if (s.periphery > 0)
        {
            const auto& p = DlssNrPeriphery_Dx12::kPresets[s.periphery - 1];
            cfg.DlssNrPeripheryCenter = p.full, cfg.DlssNrPeripheryCenterY = p.full;
            cfg.DlssNrCoverage = p.coverage, cfg.DlssNrCoverageY = p.coverage;
            cfg.DlssNrEdgeQuality = p.edge, cfg.DlssNrEdgeQualityY = p.edge;
        }

        cfg.DlssNrPace = (float) s.pace;
        cfg.DlssNrCacheEnabled = s.pace > 1;
        cfg.DlssNrCacheInterval = (uint32_t) std::max(s.pace, 1);
        cfg.DlssNrCacheAdaptive = false;
        cfg.DlssNrCacheBudgetMs = 0.0f;
        cfg.DlssNrCacheAsync = false;
        // Up from this Speed in the scenes that are heavier still, never under it. With nothing that limits the frame rate the GPU
        // is always full, and it would only go up.
        // Above what is aimed for it was for want of better here: where the game is lighter it comes down again.
        cfg.DlssNrAutoMinPace = (float) std::min(s.pace, g_cal.goal.wish);
        cfg.DlssNrAuto = held;
        // In a heavier scene smaller, and back to this size: that hurts the picture less than a higher Speed, and makes the longest frames shorter.
        cfg.DlssNrAutoSize = held && ResizeKnown() && DlssNrAuto::SizeController::FloorFor((float) s.scale * 0.01f) > 0;
    }

    {
        std::lock_guard<std::mutex> lock(g_costMutex);
        g_calUndo = undo;
        g_calWords = words, g_calVerdict = verdict;
        g_picture = picture, g_pictureReckoned = true, g_pictureNoise = noise;
        g_pictureChosen = g_cal.goal.sizes;
        g_measure.pictureYours = -1.0; // that was of the settings it began with
    }

    DlssNr::CalibrateDone(&cfg);
    cfg.SaveIni();
    DlssNr::ProfileKeeps(&cfg);
    DlssNr::RequestSettleReset();
}

} // namespace

// ---------------------------------------------------------------------------------------------
// The pass itself. Everything above is what it is made of; everything below is the shape the rest
// of OptiScaler sees.
// ---------------------------------------------------------------------------------------------

DlssNr_Dx12::DlssNr_Dx12(std::string InName, ID3D12Device* InDevice)
    : Shader_Dx12(InName, InDevice)
{
    if (InDevice == nullptr)
    {
        LOG_ERROR("InDevice is nullptr!");
        return;
    }

    LOG_DEBUG("{0} start!", _name);

    // Five inputs, two outputs, one constant buffer, and a clamped linear sampler.
    //
    // The sampler exists because the model may be run below full resolution, in which case its answer
    // has to be read back at a different size from the frame it is being transferred onto.
    D3D12_STATIC_SAMPLER_DESC sampler {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    if (!SetupRootSignature(InDevice, kSrvCount, kUavCount, 1, 0, 0, 1, &sampler))
    {
        LOG_ERROR("[{0}] Failed to setup root signature", _name);
        return;
    }

    D3D12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(DlssNrConstants));
    auto heapProps = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);

    for (uint32_t i = 0; i < DLSSNR_NUM_OF_HEAPS; ++i)
    {
        auto result = InDevice->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        IID_PPV_ARGS(&_constantBuffers[i]));

        if (result != S_OK)
        {
            LOG_ERROR("[{0}] CreateCommittedResource error {1:x}", _name, (unsigned int) result);
            return;
        }
    }

    // Precompiled, with no source fallback. The shader used to be compiled at runtime from a string,
    // which would have meant no shader at all for anyone leaving UsePrecompiledShaders at its
    // default.
    if (!CreateComputePipeline(InDevice, &_pipelineState, DlssNr_cso, sizeof(DlssNr_cso), nullptr))
    {
        LOG_ERROR("[{0}] Failed to create the compute pipeline", _name);
        return;
    }

    _init = InitHeaps(InDevice, _frameHeaps, DLSSNR_NUM_OF_HEAPS) && InitHeaps(InDevice, &_nothing, 1);

    if (!_init)
        return;

    D3D12_SHADER_RESOURCE_VIEW_DESC srv {};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav {};
    uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv {};

    for (UINT i = 0; i < kSrvCount; ++i)
        InDevice->CreateShaderResourceView(nullptr, &srv, _nothing.GetSrvCPU(i));

    for (UINT i = 0; i < kUavCount; ++i)
        InDevice->CreateUnorderedAccessView(nullptr, nullptr, &uav, _nothing.GetUavCPU(i));

    InDevice->CreateConstantBufferView(&cbv, _nothing.GetCbvCPU(0));
}

bool DlssNr_Dx12::DispatchPass(ID3D12GraphicsCommandList* InCmdList, const DlssNrConstants& InConstants,
                                  ID3D12Resource* InSource, ID3D12Resource* InModel,
                                  ID3D12Resource* InOriginal, ID3D12Resource* InMotion,
                                  ID3D12Resource* InPrevEdit, ID3D12Resource* OutTarget,
                                  ID3D12Resource* OutKeep)
{
    if (!_init || InCmdList == nullptr || _device == nullptr || InSource == nullptr || OutTarget == nullptr)
        return false;

    const uint32_t slot = _heapIndex;
    _heapIndex = (_heapIndex + 1) % DLSSNR_NUM_OF_HEAPS;

    FrameDescriptorHeap& currentHeap = _frameHeaps[slot];

    // Every slot in the table gets a view, whether the mode reads it or not. An unbound descriptor is
    // not an empty read; it is a read from nothing, and the source stands in wherever a mode has
    // nothing of its own to put there.
    ID3D12Resource* const srvs[kSrvCount] = {
        InSource,
        InModel != nullptr ? InModel : InSource,
        InOriginal != nullptr ? InOriginal : InSource,
        InMotion != nullptr ? InMotion : InSource,
        InPrevEdit != nullptr ? InPrevEdit : InSource,
    };

    for (uint32_t i = 0; i < kSrvCount; ++i)
    {
        // A depth texture (the region mask reads one) is viewed in its readable format. The generic translation
        // turns R32_FLOAT_X8X24 into D32_FLOAT_S8X24_UINT -- a depth-stencil format, invalid for a shader view --
        // and the device was removed the moment the mask came on in The Witcher 3 (depth with stencil).
        DXGI_FORMAT depthView = DXGI_FORMAT_UNKNOWN;

        switch (srvs[i]->GetDesc().Format)
        {
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
            depthView = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            break;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            depthView = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            break;
        case DXGI_FORMAT_D32_FLOAT:
            depthView = DXGI_FORMAT_R32_FLOAT;
            break;
        case DXGI_FORMAT_D16_UNORM:
            depthView = DXGI_FORMAT_R16_UNORM;
            break;
        default:
            break;
        }

        if (depthView != DXGI_FORMAT_UNKNOWN)
            CreateShaderResourceView(_device, srvs[i], currentHeap.GetSrvCPU(i), depthView, false);
        else
            CreateShaderResourceView(_device, srvs[i], currentHeap.GetSrvCPU(i));
    }

    ID3D12Resource* const uavs[kUavCount] = {
        OutTarget,
        OutKeep != nullptr ? OutKeep : OutTarget,
    };

    for (uint32_t i = 0; i < kUavCount; ++i)
        CreateUnorderedAccessView(_device, uavs[i], currentHeap.GetUavCPU(i), 0);

    if (!CreateConstantsBuffer(_device, _constantBuffers[slot], InConstants, currentHeap.GetCbvCPU(0)))
    {
        LOG_ERROR("[{0}] Failed to create a constants buffer", _name);
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(_pipelineState);
    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());

    // Sized from the constants rather than from a resource, because the pass that shrinks the proxy
    // writes fewer pixels than its source has.
    const UINT dispatchWidth = (InConstants.Width + _numThreadsX - 1) / _numThreadsX;
    const UINT dispatchHeight = (InConstants.Height + _numThreadsY - 1) / _numThreadsY;
    const DlssNrEffects::Timed step_(InCmdList, DlssNrEffects::Step_Picture, (int) std::min((unsigned int) InConstants.Mode, 31u));
    InCmdList->Dispatch(dispatchWidth, dispatchHeight, 1);

    return true;
}

void DlssNr_Dx12::LeaveAsUsual(ID3D12GraphicsCommandList* InCmdList)
{
    if (!_init || InCmdList == nullptr)
        return;

    // Not the table of the last pass itself: what it read has gone back to being written since, and may not be bound as read.
    ID3D12DescriptorHeap* heaps[] = { _nothing.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(_pipelineState);
    InCmdList->SetComputeRootDescriptorTable(0, _nothing.GetTableGPUStart());
}

DlssNr_Dx12::~DlssNr_Dx12()
{
    for (auto& buffer : _constantBuffers)
    {
        if (buffer != nullptr)
        {
            buffer->Release();
            buffer = nullptr;
        }
    }
}

void DlssNr_Dx12::Dispatch(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* colour,
                           ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* output,
                           const DlssNrFrameInfo& frame, ID3D12CommandQueue* timingQueue)
{
    std::lock_guard<std::mutex> nrLock(g_nrMutex);
    const Config& cfg = *Config::Instance();

    // What was let go goes, whether or not the model runs on this frame: waiting for a run that never came, models piled up
    // until the video memory was full.
    OurPart("letting go of old surfaces");
    TickNrRetired();
    OurPart("the set-up");

    // Nothing drawn for some seconds: a loading screen, or the game was left.
    static double drawnAt = RecordClock();
    const double away = RecordClock() - drawnAt;
    drawnAt = RecordClock();
    static int unseenFor = 0;
    unseenFor = away > 4.0 || (away > 1.0 && frame.Reset) ? 3 : std::max(unseenFor - 1, 0);
    const bool unseen = unseenFor > 0;
    g_unseen = unseen;

    if (Stopped() || cmdList == nullptr || colour == nullptr || depth == nullptr ||
        motion == nullptr || output == nullptr)
    {
        ReportSkipOnce(g_nr.failed ? "it already failed this session" : "a resource was missing");
        return;
    }

    // Before anything reads the settings it drives.
    AutoTick();
    CostTick();
    CalFinish();

    if (ID3D12Device* own = nullptr; output->GetDevice(IID_PPV_ARGS(&own)) == S_OK && own != nullptr)
    {
        DlssNr::GpuTrace::Watch(own);
        own->Release();
    }

    if (StandAside(cfg))
        return;

    // Closed on every way out.
    struct Marks
    {
        ID3D12GraphicsCommandList* list;
        explicit Marks(ID3D12GraphicsCommandList* l) : list(l) { DlssNr::GpuTrace::Mark(list, L"DLSS 5 begins"); }
        ~Marks() { DlssNr::GpuTrace::Mark(list, L"DLSS 5 ends"); }
    } marks(cmdList);

    ID3D12Resource* target = output;

    // The state the upscaler left the output in. Every upscaler in this tree ends Evaluate by moving
    // the output to OutputResourceBarrier when the user set it (FFXFeature_Dx12.cpp:606 and the FSR2 /
    // XeSS equivalents), and leaves it in UNORDERED_ACCESS -- what its own compute wrote -- when they
    // did not. This pass then reads and writes the output as a UAV, so it normalises to that here and
    // restores the arrival state before every exit. When the config is unset the two states are equal
    // and Barrier() skips the no-op, so the default path is byte-identical.
    //
    // Pre-SR hands the pass its own copy of the colour instead, which arrives as a UAV.
    const D3D12_RESOURCE_STATES outputArrival =
        g_preSrDispatch || g_small.target != nullptr ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : OutputRestState();

    Barrier(cmdList, target, outputArrival, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    // On every way out before the pass begins, the output goes back as it came: from there on each exit sees to it itself.
    struct Rest
    {
        ID3D12GraphicsCommandList* list;
        ID3D12Resource* output;
        D3D12_RESOURCE_STATES arrival;

        ~Rest()
        {
            if (list != nullptr)
                Barrier(list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, arrival);
        }
    } rest_ { cmdList, target, outputArrival };

    ID3D12Device* device = nullptr;

    if (FAILED(target->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
    {
        ReportSkipOnce("the output texture belongs to no D3D12 device");
        return;
    }

    const D3D12_RESOURCE_DESC desc = target->GetDesc();
    const auto width = (unsigned int) desc.Width;
    const auto height = desc.Height;

    // Depth and motion vectors are the upscaler's inputs and so are at render resolution, while colour
    // and output are at display resolution. The model takes that as a subrect per resource rather than
    // needing them resampled, which is why nothing here rescales anything.
    // The guides are the upscaler's inputs and so are at render resolution, while colour and output
    // are at display resolution. Their sizes come from the resources rather than from the caller:
    // one less thing a call site can get wrong, and the model takes the difference as a subrect per
    // resource rather than needing anything resampled.
    const D3D12_RESOURCE_DESC guideDesc = depth->GetDesc();
    unsigned int guideWidth = (unsigned int) guideDesc.Width;
    unsigned int guideHeight = guideDesc.Height;

    if (guideWidth == 0 || guideHeight == 0)
    {
        guideWidth = width;
        guideHeight = height;
    }

    // What the game rendered wins over how big the texture is.
    //
    // The comment above says the sizes come from the resources so there is one less thing a call site
    // can get wrong, and that was right about call sites and wrong about the game. A dynamic
    // resolution title allocates its depth once at the maximum it will ever need and renders into
    // the corner; the resource then describes the allocation, not the picture, and the model gets
    // handed the stale margin as though it were scene.
    //
    // Bounded by the resource because a subrect larger than the texture is a game bug that would
    // otherwise become a read off the end of it.
    if (frame.RenderSubrectWidth != 0 && frame.RenderSubrectHeight != 0)
    {
        const unsigned int subW = std::min(frame.RenderSubrectWidth, guideWidth);
        const unsigned int subH = std::min(frame.RenderSubrectHeight, guideHeight);

        if (subW != guideWidth || subH != guideHeight)
        {
            static unsigned int saidW = 0, saidH = 0;

            if (saidW != subW || saidH != subH)
            {
                saidW = subW;
                saidH = subH;
                LOG_INFO("DLSS-NR guides: the game renders {}x{} into a {}x{} texture, so the model is "
                         "told the smaller number",
                         subW, subH, guideWidth, guideHeight);
            }
        }

        guideWidth = subW;
        guideHeight = subH;
    }

    g_nr.guideWidth = guideWidth;
    g_nr.guideHeight = guideHeight;
    g_nr.guideDepthInverted = frame.DepthInverted;

    // The game's own encoding, passed through. Every resource already carries a subrect saying how
    // big it is, so scaling by the resolution ratio on top of that counts it twice -- vectors come
    // out too long and the model warps its history past where the surface went.
    g_nr.guideMvScaleX = frame.MvScaleX;
    g_nr.guideMvScaleY = frame.MvScaleY;

    if (frame.Reset)
    {
        g_nr.reset = true;
        g_ourReset = g_frames;

        static unsigned long long resets = 0;
        ++resets;

        if (resets <= 3 || resets % 100 == 0)
            LOG_INFO("DLSS-NR: the game asked for a history reset ({} so far)", resets);
    }

    // Logged whenever it changes, not once per session.
    //
    // A guide size change does not rebuild the feature -- the guides are handed over as subrects and
    // the output size is what the model is built for -- so a once-only line goes stale the moment the
    // player moves the quality slider, and every later line in the log is then read against numbers
    // that stopped being true. In Nioh 3 the session opened at DLAA, moved to 66% and ended at 33%,
    // and the log claimed 1920x1080 guides throughout.
    struct GuideReport
    {
        bool valid;
        bool depthInverted;
        float mvScaleX;
        float mvScaleY;
        unsigned int guideW;
        unsigned int guideH;
        unsigned int frameW;
        unsigned int frameH;
    };

    static GuideReport loggedGuides {};

    const GuideReport guidesNow { true,       g_nr.guideDepthInverted, g_nr.guideMvScaleX,
                                  g_nr.guideMvScaleY, guideWidth,      guideHeight,
                                  width,      (unsigned int) height };

    if (!loggedGuides.valid || loggedGuides.depthInverted != guidesNow.depthInverted ||
        loggedGuides.mvScaleX != guidesNow.mvScaleX || loggedGuides.mvScaleY != guidesNow.mvScaleY ||
        loggedGuides.guideW != guidesNow.guideW || loggedGuides.guideH != guidesNow.guideH ||
        loggedGuides.frameW != guidesNow.frameW || loggedGuides.frameH != guidesNow.frameH)
    {
        loggedGuides = guidesNow;
        LOG_INFO("DLSS-NR guides: depth {}, motion vector scale {} x {}, guides {}x{} for a {}x{} frame",
                 g_nr.guideDepthInverted ? "inverted" : "not inverted", g_nr.guideMvScaleX,
                 g_nr.guideMvScaleY, guideWidth, guideHeight, width, height);
    }

    if (cfg.DlssNrProxyProbe.value_or_default())
        ProbeProxyDispatch(cmdList);

    if (!EnsureForwarder() || !EnsureCapabilityParams(device))
    {
        StopHere(g_nr.reason, g_nr.create != nullptr); // with its files there, NGX may answer later
        device->Release();
        return;
    }

    // What the model works at. The frame and its edit stay full resolution; only the model's input and
    // answer change size, and the resolve enlarges (or minifies) the answer while compositing. Below 1
    // the model runs reduced and cheaper; above 1 it SUPERSAMPLES -- the proxy is upscaled to a larger
    // working size so the model denoises a super-native input, which the resolve then samples back down.
    // Capped at 2x: cost grows with the area and NGX acceptance above native is what this probe tests.
    //
    // Pre-SR runs at the render resolution, which the upscaler already made small: the model takes it
    // whole -- unless PreSrReduced asks for the working scale there too, for the cheapest frame with the model
    // (long intervals: faster, and steadier frame times). The comparison key's vanilla mode is the model at
    // full size.
    float workScale = g_preSrDispatch && !cfg.DlssNrPreSrReduced.value_or_default() ? 1.0f : EffWorkScale(cfg);

    // Of the picture as the game has it, and this may be a smaller copy of it.
    if (g_small.target != nullptr && workScale <= 1.0f)
        workScale = workScale / g_small.part > 0.99f ? 1.0f : workScale / g_small.part;

    workScale = workScale < 0.25f ? 0.25f : (workScale > 2.0f ? 2.0f : workScale);
    auto workSize = DlssNrSizes::Of({ width, height }, workScale);

    // Before anything asks whether the edit cache is on.
    SafeStartTick(cfg, width, height);

    // CacheAsync: the run recorded on the last frame goes to our queue now (AsyncSubmit); one whose frame no
    // longer matches this one is let go first.
    const bool asyncWanted =
        AsyncWanted(cfg, workScale) && AsyncReady(device, timingQueue, desc.Format, width, height);
    AsyncReadStamps();

    if (g_async.phase != 0 &&
        (!asyncWanted || frame.Reset || desc.Format != g_async.format || width != g_async.width ||
         height != g_async.height || workSize.w != g_async.workW || workSize.h != g_async.workH ||
         !TuningMatchesFeature(cfg)))
        AsyncAbandon(cmdList);

    if (g_async.phase == 1)
        AsyncSubmit();

    if (!asyncWanted && g_async.phase == 0)
        AsyncTrim();

    ReleaseSurfacesIfFormatChanged(desc.Format);

    // Periphery compression: the model and its surfaces take the packed size. Not with the background
    // model or the proxy path, which keep the full working size.
    bool periphery = cfg.DlssNrPeriphery.value_or_default() && !asyncWanted &&
                           !cfg.DlssNrUseProxy.value_or_default();
    const auto periX = DlssNrPeriphery_Dx12::Resolve(cfg.DlssNrPeripheryCenter.value_or_default(),
                                                     cfg.DlssNrCoverage.value_or_default(),
                                                     cfg.DlssNrEdgeQuality.value_or_default());
    const auto periY = DlssNrPeriphery_Dx12::Resolve(cfg.DlssNrPeripheryCenterY.value_or_default(),
                                                     cfg.DlssNrCoverageY.value_or_default(),
                                                     cfg.DlssNrEdgeQualityY.value_or_default());
    DlssNrPeriphery_Dx12::Setup periSetup {
        periX.zone,   periY.zone,
        periX.center, periY.center,
        periX.work,   periY.work,
        std::clamp(cfg.DlssNrCentreFade.value_or_default(), 0.05f, 0.5f),
        std::clamp(cfg.DlssNrEdgeMatch.value_or_default(), 0.0f, 1.0f)
    };

    auto modelSize = periphery ? DlssNrPeriphery_Dx12::PackedSize(workSize.w, workSize.h, periSetup) : workSize;
    const bool tuningChanged = !TuningMatchesFeature(cfg);
    const NrState::Shape wanted { workScale, workSize, modelSize, periphery, periSetup };
    static double askedAt = -1.0;
    static int waited = 0; // frames
    bool resize = false, midway = false;

    // Only the size of the model's own picture, and no larger than those it was made for: it stays as it is and works at the other one.
    // Nothing is loaded and no frame goes without it. What that size takes is made beside the game first, and it is changed between two
    // rounds of the passes; until then all goes on as it was.
    if (g_nr.feature != nullptr && g_nr.output != nullptr && !tuningChanged && !asyncWanted && !g_nr.featureOnCompute && g_nr.width == width &&
        g_nr.height == height && workScale <= 1.0f && g_nr.shape.scale <= 1.0f && !wanted.Alike(g_nr.shape) && CanResize(modelSize))
    {
        const double now = RecordClock();

        if (askedAt < 0.0)
            askedAt = now, waited = 0;

        ++waited;

        midway = g_spreadKeptPasses != 0 || g_cut.at != 0;
        // A size that changes on every frame: those of before are let go first.
        resize = SizeReady(device, cfg, desc.Format, { width, height }, { guideWidth, guideHeight }, wanted) && (!midway || (now - askedAt > 1.0 && waited > 30)) &&
                 g_nrRetired.size() <= 60;

        if (!resize)
            workScale = g_nr.shape.scale, workSize = g_nr.shape.work, modelSize = g_nr.shape.model, periphery = g_nr.shape.periphery,
            periSetup = g_nr.shape.setup;
    }
    else
        askedAt = -1.0;

    const unsigned int workWidth = workSize.w, workHeight = workSize.h;
    const unsigned int modelWidth = modelSize.w, modelHeight = modelSize.h;
    const bool reduced = workWidth != width || workHeight != height;

    static unsigned int builtModelWidth = 0, builtModelHeight = 0;
    bool resolutionChanged = g_nr.width != width || g_nr.height != height ||
                             g_nr.workWidth != workWidth || g_nr.workHeight != workHeight ||
                             builtModelWidth != modelWidth || builtModelHeight != modelHeight;

    // The model reads its tuning once, while the feature is built, so a changed setting only takes
    // effect when the feature is rebuilt. TuningMatchesFeature was written to notice that and then
    // never called, which is why every one of these controls appeared to do nothing until something
    // else -- a resolution change -- happened to force a rebuild by accident.

    // While the edge of a window is dragged every frame has a size of its own: the model waits for one that stays.
    static unsigned int lastWidth = 0, lastHeight = 0, stays = 0;
    stays = width == lastWidth && height == lastHeight ? stays + 1 : 0;
    lastWidth = width, lastHeight = height;

    if (stays < 3 && (g_nr.feature == nullptr || g_nr.width != width || g_nr.height != height))
    {
        ReportSkipOnce("the size of the picture has just changed");
        device->Release();
        return;
    }

    // Too many of them let go just now: this one is kept while it still fits, or the frame is left as it is until they are gone.
    if (g_nr.feature == nullptr ? ParkedModels() > std::max(ParkedMost() - 1, 0) : (resolutionChanged || tuningChanged) && ParkedModels() >= kMostParked)
    {
        if (g_nr.feature == nullptr || resolutionChanged)
        {
            ReportSkipOnce("the models of before are still being freed");
            device->Release();
            return;
        }
    }

    // CacheAsync: the feature lives on our queue while the model runs in the background, on the game's list
    // otherwise; never evaluated on the other one, it is rebuilt when that changes.
    const bool queueChanged = g_nr.feature != nullptr && g_nr.featureOnCompute != asyncWanted;

    if (resize)
    {
        const bool several = g_nr.passIn != nullptr;
        ParkNrResource(g_nr.output);
        ParkNrResource(g_nr.passIn);
        ParkNrResource(g_nr.passMix);
        ParkNrResource(g_nr.colorSmall);
        g_nr.output = CreateScratch(device, desc.Format, workWidth, workHeight);

        if (several)
            g_nr.passIn = CreateScratch(device, desc.Format, modelWidth, modelHeight);

        if (g_nr.output != nullptr)
        {
            g_journal.Event("model at %ux%u instead of %ux%u, as it is (made for %ux%u)", modelWidth, modelHeight, builtModelWidth, builtModelHeight,
                            g_nr.madeFor.w, g_nr.madeFor.h);
            LOG_INFO("DLSS-NR: the model at {}x{} instead of {}x{}, without being made again; it was made ready in {:.0f} ms, {} frames{}", modelWidth, modelHeight,
                     builtModelWidth, builtModelHeight, (RecordClock() - askedAt) * 1000.0, waited, midway ? ", between two passes" : "");
            g_nr.workWidth = workWidth, g_nr.workHeight = workHeight;
            g_nr.shape = wanted;
            builtModelWidth = modelWidth, builtModelHeight = modelHeight;
            g_nr.resizedAt = RecordClock();
            askedAt = -1.0;
            g_resizeWatch = 12;

            // Each pass forgets what it remembers of the other size when it next runs. What is on the screen is carried on meanwhile.
            for (bool& again : g_nr.passReset)
                again = true;

            g_nr.resizedPass = true;
            g_nr.reset = g_nr.reset || midway;

            if (periphery && g_peripheryAhead != nullptr && g_peripheryAhead->done && g_peripheryAhead->good &&
                g_peripheryAhead->made.Matches(desc.Format, workWidth, workHeight, guideWidth, guideHeight, periSetup))
            {
                ParkEffect(g_periphery);
                g_periphery = std::shared_ptr<DlssNrPeriphery_Dx12>(g_peripheryAhead, &g_peripheryAhead->made);
            }

            g_peripheryAhead.reset();
            resolutionChanged = false;
        }
    }
    // Made for more than it works at, and the video memory is short: that much is given back where nobody sees it.
    else if (!resolutionChanged && g_nr.feature != nullptr && GiveRoomBack(modelSize, unseen))
        resolutionChanged = true;

    if (g_nr.feature != nullptr && (resolutionChanged || (tuningChanged && ParkedModels() < kMostParked) || queueChanged))
    {
        // Parked rather than released: with frame generation the GPU can still be several frames
        // deep in work that references all of it.
        ParkNrFeature(g_nr.feature);

        for (void*& f : g_nr.passFeature)
            ParkNrFeature(f);

        ParkFirstSmall();
        const bool goFirst = ParkedMost() == 0;

        // Only a resolution change invalidates the scratch textures. Tuning does not, and throwing
        // them away for it would mean a reallocation every time a slider moves.
        if (resolutionChanged)
        {
            ParkNrResource(g_nr.output);
            ParkNrResource(g_nr.passIn);
            ParkNrResource(g_nr.passMix);
            ParkNrResource(g_nr.colorCopy);
            ParkNrResource(g_nr.hdrCopy);
            ParkNrResource(g_nr.colorSmall);
            ParkNrResource(g_nr.outputNative);
        }

        if (goFirst)
        {
            LOG_INFO("DLSS-NR: the video memory is nearly full: the models of before go first");
            device->Release();
            return;
        }
    }

    if (g_nr.output == nullptr)
    {
        g_nr.output = CreateScratch(device, desc.Format, workWidth, workHeight);
        g_nr.colorCopy = CreateScratch(device, desc.Format, width, height);
        g_nr.workWidth = workWidth;
        g_nr.workHeight = workHeight;
        g_nr.shape = wanted;
        builtModelWidth = modelWidth;
        builtModelHeight = modelHeight;
    }

    // The frame as the game drew it. Where the pass works on a smaller copy of it that is there already, kept to be laid on the whole one
    // afterwards: one picture for both, each step writes the same into it.
    if (ID3D12Resource* const kept = g_small.target != nullptr ? g_small.before : nullptr; kept != nullptr && kept != g_nr.hdrCopy)
    {
        const D3D12_RESOURCE_DESC have = kept->GetDesc();

        if (have.Width == width && have.Height == height && have.Format == desc.Format)
        {
            ParkNrResource(g_nr.hdrCopy);
            kept->AddRef();
            g_nr.hdrCopy = kept;
        }
    }

    if (g_nr.hdrCopy == nullptr)
        g_nr.hdrCopy = CreateScratch(device, desc.Format, width, height);

    if (reduced && g_nr.colorSmall == nullptr)
        g_nr.colorSmall = CreateScratch(device, desc.Format, workWidth, workHeight);

    // The down-leg target is native (the answer is brought back to frame size before the resolve).
    if (workScale > 1.0f && g_nr.outputNative == nullptr)
        g_nr.outputNative = CreateScratch(device, desc.Format, width, height);

    if (g_nr.meter == nullptr)
    {
        g_nr.meter = CreateScratch(device, DXGI_FORMAT_R32_FLOAT, kDlssNrMeterGrid, kDlssNrMeterGrid);

        D3D12_HEAP_PROPERTIES readback {};
        readback.Type = D3D12_HEAP_TYPE_READBACK;

        D3D12_RESOURCE_DESC bufferDesc {};
        bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufferDesc.Width = kMeterBytes;
        bufferDesc.Height = 1;
        bufferDesc.DepthOrArraySize = 1;
        bufferDesc.MipLevels = 1;
        bufferDesc.Format = DXGI_FORMAT_UNKNOWN;
        bufferDesc.SampleDesc.Count = 1;
        bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        for (auto& rb : g_nr.meterReadback)
        {
            if (FAILED(device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                       IID_PPV_ARGS(&rb))))
            {
                rb = nullptr;
                LOG_WARN("DLSS-NR: the white point meter could not allocate its readback; falling back "
                         "to the paper white slider");
            }
        }

        if (g_nr.meter != nullptr)
            LOG_INFO("DLSS-NR: white point meter up, {}x{} tiles", kDlssNrMeterGrid, kDlssNrMeterGrid);
    }

    if (g_nr.feature == nullptr && g_nr.output != nullptr && g_nr.colorCopy != nullptr &&
        g_nr.hdrCopy != nullptr)
    {
        auto snippet = Util::FindFilePath(g_dllDir, "nvngx_dlssnr.dll");

        if (!snippet.has_value())
            snippet = Util::FindFilePath(Util::ExePath().remove_filename(), "nvngx_dlssnr.dll");

        if (!snippet.has_value())
        {
            StopHere("nvngx_dlssnr.dll was not found beside OptiScaler or the game", false);
            device->Release();
            return;
        }

        // CacheAsync: on our compute queue, where it will run.
        if (asyncWanted)
        {
            bool busy = false;
            g_nr.feature = AsyncBuildMain(device, cfg, snippet->wstring().c_str(), workWidth, workHeight, busy);

            if (g_nr.feature == nullptr)
            {
                // Not now, or not at all: the background then stands aside and the next frame builds the
                // feature on the game's list, as without it.
                if (!busy)
                {
                    g_async.broken = true;
                    g_async.why = "the model could not be built on a compute queue";
                    LOG_ERROR("DLSS-NR async: {}; the model runs in step", g_async.why);
                }

                device->Release();
                return;
            }

            g_nr.featureOnCompute = true;
            g_nr.width = width;
            g_nr.height = height;
            g_nr.madeFor = workSize;
            g_nr.resizedAt = -1.0;
            g_nr.reset = true;
            RecordBuiltTuning(cfg);
            LOG_INFO("DLSS-NR running at {}x{}, guides {}x{} (preset {}, intensity {}, style {}), the model on its "
                     "own compute queue",
                     width, height, guideWidth, guideHeight, g_nr.builtPreset, g_nr.builtIntensity,
                     g_nr.builtStyle);
            device->Release();
            return;
        }

        SetExtras(cfg, nullptr, nullptr, 0, 0, 0, 0);
        g_nr.featureOnCompute = false;

        // PrivateCreate: recorded into a list of ours and finished before the game's frame goes on.
        ID3D12GraphicsCommandList* createList =
            cfg.DlssNrPrivateCreate.value_or_default() ? PrivateCreateBegin(device) : nullptr;
        const bool privateCreate = createList != nullptr;

        // On the game's list the driver puts its own on it as well: under the same protection as the pass, or not on this frame.
        std::optional<ScopedNrStateEnvelope> creating;

        if (!privateCreate)
        {
            if ((cfg.RestoreComputeSignature.value_or_default() || cfg.RestoreGraphicSignature.value_or_default()) &&
                !D3D12Hooks::CanRestoreRootSignature(cmdList))
            {
                ReportSkipOnce("the model waits for a frame whose state can be put back");
                device->Release();
                return;
            }

            creating.emplace(cmdList);
        }

        g_nr.feature =
            g_nr.create(snippet->wstring().c_str(), State::Instance().NVNGX_ApplicationDataPath.c_str(),
                        device, privateCreate ? createList : cmdList, g_nr.capabilityParams, modelWidth, modelHeight,
                        (int) cfg.DlssNrPreset.value_or_default(),
                        cfg.DlssNrIntensity.value_or_default(), (int) EffStyle(cfg),
                        cfg.DlssNrLocalStructure.value_or_default(), cfg.DlssNrLocalTone.value_or_default(),
                        cfg.DlssNrSkinStructure.value_or_default(),
                        cfg.DlssNrAutoMask.value_or_default() ? 1 : 0,
                        // UI correction at the model's own default: with no UI layer fed to it there
                        // is nothing for it to correct.
                        1);

        if (privateCreate && !PrivateCreateEnd())
            LOG_WARN("DLSS-NR: the model's creation on our queue could not be confirmed");

        if (g_nr.feature == nullptr)
        {
            StopHere("the model would not initialise", true);
            const auto initResult = (unsigned int) (g_nr.lastInit != nullptr ? *g_nr.lastInit : 0);
            const auto createResult = (unsigned int) (g_nr.lastCreate != nullptr ? *g_nr.lastCreate : 0);

            // Cast before formatting. These are ints, and "0x{:X}" on a negative int prints
            // 0x-452FFFFF, which no one can decode back to 0xBAD00001.
            LOG_ERROR("DLSS-NR create failed: init 0x{:X} ({}), create 0x{:X} ({})", initResult,
                      NgxResultName(initResult), createResult, NgxResultName(createResult));
            device->Release();
            return;
        }

        g_nr.width = width;
        g_nr.height = height;
        g_nr.madeFor = modelSize;
        g_nr.resizedAt = -1.0;
        g_nr.reset = true;
        RecordBuiltTuning(cfg);
        LOG_INFO("DLSS-NR running at {}x{}, guides {}x{} (preset {}, intensity {}, style {})", width,
                 height, guideWidth, guideHeight, g_nr.builtPreset, g_nr.builtIntensity, g_nr.builtStyle);
        g_smoothBuilt = true;
        g_ownBuild = 3;
        g_journal.Event("model built at %ux%u, frame %ux%u, game %ux%u, on %s", modelWidth, modelHeight, width, height,
                        guideWidth, guideHeight, privateCreate ? "our queue" : "the game's frame");

        // Creating and evaluating a feature in the same command list is the dice-roll that hung the
        // GPU (every crash died on a creation frame). The creation goes through the game's own submit
        // first; the first evaluate happens next frame. One frame without the model is invisible.
        device->Release();
        return;
    }

    if (g_nr.feature == nullptr)
    {
        device->Release();
        return;
    }

    // The upscaler has just written this, so it is a UAV. The model needs it readable.
    // Whether the buffer the upscaler just wrote is linear HDR or an already tone-mapped picture is not
    // something to assume: the game says so, in the flags it created its own DLSS feature with. Running
    // the colour transform over a frame that has already been through a tonemapper is pure damage, and
    // skipping it on one that has not leaves the model reading ordinary values as enormously bright.
    // Both have to agree: the caller says what the game intends, the format says what the surface can
    // actually hold. A game that claims HDR while rendering into eight bits gets its frame encoded
    // twice otherwise.
    const bool gameSaysHdr = frame.ColourIsLinearHdr;
    const bool isHdrBuffer = gameSaysHdr && FormatCanHoldLinearHdr(desc.Format);

    static bool reportedHdr = false;

    if (!reportedHdr)
    {
        reportedHdr = true;
        LOG_INFO("DLSS-NR: the game's DLSS buffer is {} so the colour transform is {}",
                 isHdrBuffer ? "linear HDR" : "already tone-mapped",
                 isHdrBuffer ? "on" : "off");
    }

    const bool haveCodec = IsInit();

    if (!haveCodec)
    {
        StopHere("the colour codec would not compile", false);
        device->Release();
        return;
    }

    // What the upscaler produces is linear HDR with an open-ended range; the model was trained on
    // finished, sRGB-encoded frames. The white point is what maps one to the other, and it is a property
    // of the game's exposure rather than a number worth asking anyone to guess: measured means of 0.065,
    // 1.8 and 185 have all been seen in this one game.
    ++g_frames;

    // RequestSettleReset: the histories go now that the switch has landed.
    for (unsigned long long& at : g_settleResetAt)
    {
        if (at != 0 && g_frames >= at)
        {
            at = 0;
            g_nr.reset = true;

            if (g_cache != nullptr)
                g_cache->Invalidate();

            g_upscalerResetWanted = true;
            LOG_INFO("DLSS-NR: settings settled, every temporal history flushed (cache, model, upscaler)");
        }
    }

    if (g_captureWriteAtFrame != 0 && g_frames >= g_captureWriteAtFrame)
    {
        g_captureWriteAtFrame = 0;
        const auto captureDir = Util::DllPath().remove_filename() / "dlssnr-capture";
        const auto written = g_capture.write(captureDir);

        if (!written.empty())
            LOG_INFO("DLSS-NR wrote matched before/after frames to {}", written);
    }

    // Paper white, and nothing else. The frame is divided by this and encoded, and the soft knee
    // above 0.75 takes whatever is left over.
    //
    // It used to be divided by a white point measured from the frame -- around 3 in Cyberpunk -- which
    // was right for the old composition, where the encode had to be inverted and highlights therefore
    // had to survive it. Under the composition this now uses it is actively wrong twice over: the
    // model is handed a picture three times darker than it should see, and the highlight branch is
    // defeated. That branch hands back `originalLuma - proxyLuma`, the headroom the proxy could not
    // represent -- it exists precisely because the proxy is meant to clip. Normalising the highlights
    // away first leaves it nothing to give back.

    // On an engine that needs its compute state put back -- the bindless quirks -- the envelope can
    // only restore what was captured. If nothing was captured for this list, the upscaler decided
    // touching state was unsafe this frame, and binding the pass now would leave state the envelope
    // cannot clean up. So on those games, skip the frame rather than corrupt it. Ordinary games do
    // not require restore, so they are unaffected and the pass runs as before.
    const bool restoreRequired = cfg.RestoreComputeSignature.value_or_default() ||
                                 cfg.RestoreGraphicSignature.value_or_default();

    if (restoreRequired && !D3D12Hooks::CanRestoreRootSignature(cmdList))
    {
        ReportSkipOnce("the upscaler could not restore state this frame");

        // The device reference taken at the top of this function is released on every other path out.
        // It was not released here, and this is the one path a bindless game takes every single frame
        // -- so the game that most needed this skip was also leaking a device reference per frame.
        device->Release();
        return;
    }

    // From here on the pass binds its own root signature, heaps and pipeline. Everything below runs
    // inside the envelope so the game's compute state is restored no matter which way this returns.
    rest_.list = nullptr;
    ScopedNrStateEnvelope stateEnvelope(cmdList);

    if (g_gpuTime == nullptr)
        g_gpuTime = std::make_unique<GpuTime_Dx12>(device);

    if (g_ngxTime == nullptr)
        g_ngxTime = std::make_unique<GpuTime_Dx12>(device);

    if (g_gpuTime != nullptr)
    {
        g_gpuTime->Start(cmdList);
    }

    g_frameKind = 0;

    // Fetch the game's exposure, where the game supplies one and the user asked for it.
    //
    // This used to measure the white point off the frame as well, over a 64x64 grid of tile
    // luminances. That is gone: the pass writes the frame it was measuring, so the divisor chased its
    // own output -- one Enshrouded session walked it from 0.010 to 97.910, and toggling NR at a fixed
    // spot read 41.31 off against 0.46 on. What remains dispatches a single thread to copy the game's
    // 1x1 exposure texture into tile 0. That is a courier, not a measurement, and cannot feed back.
    // Gated on the source the menu actually writes. This read the retired WhitePointFromExposure
    // flag while consumption keyed on WhitePointSource == 1, so choosing "the game's own exposure"
    // never dispatched the meter and the white point silently fell back to the slider.
    const bool exposureSettingOn = EffectiveWhitePointSource(cfg) == 1;

    // Nothing held from before the option was switched off may survive switching it back on. See
    // InvalidateExposureMeter for what froze and why it read as a colour cast.
    if (exposureSettingOn && !g_nr.exposureSettingWasOn)
    {
        InvalidateExposureMeter();
        LOG_INFO("DLSS-NR exposure: option switched on, held reading discarded");
    }

    g_nr.exposureSettingWasOn = exposureSettingOn;

    const bool wantExposure = exposureSettingOn && frame.ExposureTexture != nullptr;

    if (g_nr.meter != nullptr && wantExposure)
    {
        DlssNrConstants meterParams {};
        meterParams.Mode = DlssNrMode_Meter;

        // One pixel. Only tile (0,0) is read back, and the tile-mean branch below it in the shader is
        // dead code the dispatch simply never reaches.
        meterParams.Width = 1;
        meterParams.Height = 1;

        Barrier(cmdList, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        DispatchPass(cmdList, meterParams, target, nullptr, nullptr,
                     (ID3D12Resource*) frame.ExposureTexture, nullptr, g_nr.meter, nullptr);
        Barrier(cmdList, target, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        CopyMeterToReadback(cmdList, device, true);
        ConsumeMeterReadback();
    }

    // The automatic white point measures the frame as the upscaler wrote it, every frame, on the full
    // 64 x 64 grid. Exclusive with the exposure courier above: they share the meter and its readback.
    if (g_nr.meter != nullptr && EffectiveWhitePointSource(cfg) == 3 && !wantExposure)
    {
        DlssNrConstants meterParams {};
        meterParams.Mode = DlssNrMode_Meter;
        meterParams.Width = kDlssNrMeterGrid;
        meterParams.Height = kDlssNrMeterGrid;
        meterParams.UseLocalMap = 1; // every tile a tile mean, including (0,0)

        Barrier(cmdList, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        DispatchPass(cmdList, meterParams, target, nullptr, nullptr, nullptr, nullptr, g_nr.meter, nullptr);
        Barrier(cmdList, target, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        CopyMeterToReadback(cmdList, device, false);

        // A cut or a reset starts from the new scene rather than easing in from the old one.
        ConsumeAutoWhite(frame.Reset);
    }
    else
    {
        g_nr.autoWhiteSnap = true;
    }

    g_nr.gamePreExposure = frame.PreExposure;

    float whitePoint = ResolveWhitePoint(cfg, isHdrBuffer);
    g_small.dark = whitePoint / 512.0f;

    // Zero-latency exposure (D3D12, source 1): when the game hands us a live exposure texture, the
    // white point is recomputed in-shader every frame from it (ExposurePreMul / exposure) instead of
    // the 3-4 frame CPU meter readback. whitePoint above still rides along in gWhitePoint as the
    // fallback the shader uses if the live sample is missing or absurd. Bound at t4 (InPrevEdit) below.
    ID3D12Resource* exposureTex = nullptr;
    uint32_t useGameExposure = 0;
    float exposurePreMul = 0.0f;

    if (EffectiveWhitePointSource(cfg) == 1 && frame.ExposureTexture != nullptr && !g_nr.exposure.Lost())
    {
        exposureTex = (ID3D12Resource*) frame.ExposureTexture;
        useGameExposure = 1;
        const float trim = std::clamp(cfg.DlssNrWhitePointTrim.value_or_default(), 0.25f, 4.0f);
        exposurePreMul = g_nr.gamePreExposure * trim;
    }

    // Frame hold. Freeze the encode's input so a live setting change re-renders the same frame. This
    // is self-contained on purpose: it copies the output aside on hold-on and copies it BACK over the
    // live output before the encode reads it while held, so the encode's own path and barriers below
    // are untouched and the default (hold off) is byte-identical. See design/frame-hold.md.
    //
    // `target` is UAV here (normalised at entry, restored by the meter block above). The held copy is
    // left in COPY_SOURCE after capture and stays there for every restore.
    {
        const bool hold = cfg.DlssNrHoldFrame.value_or_default();

        if (hold)
        {
            const D3D12_RESOURCE_DESC td = target->GetDesc();
            const bool needCapture = !g_nr.heldActive || g_nr.heldColor == nullptr ||
                                     (unsigned int) td.Width != g_nr.heldWidth ||
                                     td.Height != g_nr.heldHeight || td.Format != g_nr.heldFormat;

            if (needCapture)
            {
                // Hold-on (or the output changed shape under a hold): capture THIS frame, do not
                // restore -- target already holds the frame to freeze, and the pass runs on it.
                if (g_nr.heldColor != nullptr)
                    ParkNrResource(g_nr.heldColor);

                g_nr.heldColor = CreateScratch(device, td.Format, (unsigned int) td.Width, td.Height);

                if (g_nr.heldColor != nullptr)
                {
                    Barrier(cmdList, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_COPY_SOURCE);
                    Barrier(cmdList, g_nr.heldColor, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_COPY_DEST);
                    cmdList->CopyResource(g_nr.heldColor, target);
                    Barrier(cmdList, g_nr.heldColor, D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_STATE_COPY_SOURCE);
                    Barrier(cmdList, target, D3D12_RESOURCE_STATE_COPY_SOURCE,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                    g_nr.heldActive = true;
                    g_nr.heldWidth = (unsigned int) td.Width;
                    g_nr.heldHeight = td.Height;
                    g_nr.heldFormat = td.Format;
                    g_nr.heldWhitePoint = whitePoint;
                }
            }
            else
            {
                // Held: restore the frozen frame onto the live output before the encode reads it.
                Barrier(cmdList, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COPY_DEST);
                cmdList->CopyResource(target, g_nr.heldColor);
                Barrier(cmdList, target, D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }

            // Suspend white-point measurement while held: use the snapshot so it cannot drift and
            // confound the comparison. (No-op on the capture frame, where the snapshot IS whitePoint.)
            if (g_nr.heldActive)
                whitePoint = g_nr.heldWhitePoint;
        }
        else if (g_nr.heldActive)
        {
            // Released: let go of the frozen frame and resume live input next frame.
            if (g_nr.heldColor != nullptr)
                ParkNrResource(g_nr.heldColor);
            g_nr.heldActive = false;
        }
    }

    // The temporal edit cache. Off -- the default -- reaches none of this, and the pass below runs
    // exactly as it always has.
    //
    // It stands aside whenever something else wants to see the model's own output on this frame: a
    // held frame, a comparison, a debug view, the proxy path, a capture. Those are instruments, and an
    // instrument reading a carried edit would be measuring the cache rather than the model.
    const bool cacheWanted = EffCache(cfg) && !cfg.DlssNrHoldFrame.value_or_default() &&
                             cfg.DlssNrCompare.value_or_default() == 0 && cfg.DlssNrDebugView.value_or_default() == 0 &&
                             !cfg.DlssNrUseProxy.value_or_default() && !g_capture.isActive();
    bool cacheActive = false;
    bool cacheRefresh = true;
    bool asyncOn = false;

    if (cacheWanted)
    {
        if (g_cache == nullptr)
            g_cache = std::make_unique<DlssNrEditCache_Dx12>(device);

        if (g_cache != nullptr && g_cache->IsInit())
        {
            cacheActive = true;

            // CacheAsync: the model in the background, on the feature built for it.
            asyncOn = asyncWanted && g_nr.featureOnCompute;

            if (!asyncOn && g_async.phase != 0)
                AsyncAbandon(cmdList);

            g_cache->SetFrameCosts(asyncOn ? AsyncRefreshCost() : g_costRefresh, g_costCached);
            g_cache->LateAnswers(EffCut(cfg));
            cacheRefresh = g_cache->BeginFrame(cfg, device, width, height, desc.Format, frame.Reset || g_nr.reset,
                                               g_preSrDispatch, asyncOn, g_async.phase != 0);
            g_frameKind = cacheRefresh ? 1 : 2;
        }
        else
        {
            ReportSkipOnce("the edit cache could not be created, so the model runs every frame");
        }
    }
    else if (g_cache != nullptr)
    {
        // Whatever it holds is from before it stood aside; switching back on starts from a refresh.
        g_cache->Invalidate();
    }

    if (!cacheActive && g_async.phase != 0)
        AsyncAbandon(cmdList);

    g_async.active = asyncOn;

    // Pre-SR: the frame is the game's jittered render, a different sub-pixel sample of the scene every
    // frame, and the game's motion vectors leave the jitter out. A carried edit is moved by the change
    // of jitter as well, or its fine detail lands up to a pixel off every frame and the upscaler averages
    // it away (measured in Control: detail x1.05 with the cache against x1.12 without it).
    float jitterDeltaX = 0.0f;
    float jitterDeltaY = 0.0f;

    if (g_preSrDispatch)
    {
        if (g_jitterValid && !frame.Reset)
        {
            jitterDeltaX = (float) g_jitterSign * (frame.JitterX - g_lastJitterX) / (float) std::max(width, 1u);
            jitterDeltaY = (float) g_jitterSign * (frame.JitterY - g_lastJitterY) / (float) std::max(height, 1u);
        }

        g_lastJitterX = frame.JitterX;
        g_lastJitterY = frame.JitterY;
        g_jitterValid = true;
    }
    else
    {
        g_jitterValid = false;
    }

    // The far scenery as one surface (DlssNr_FarDepth_Dx12.h), once a frame, for the cache and for Spread passes.
    // Not with the background model, which compares with the game's own depth kept from its launch frame.
    ++g_farFrame;
    ID3D12Resource* farDepth = nullptr;
    bool farTried = false;

    // Which way the depth really runs (DlssNr_DepthSense_Dx12.h): four times a second until it is certain.
    auto senseDepth = [&](ID3D12Resource* depthReadable)
    {
        static unsigned int count = 0;
        static unsigned long long at = 0;
        static bool dead = false;

        if (dead || depthReadable == nullptr || at == g_frames || !DlssNr::DepthSenseWanted())
            return;

        at = g_frames;

        if (++count % 15 != 0)
            return;

        if (g_depthSense == nullptr)
        {
            g_depthSense = std::make_unique<DlssNrDepthSense_Dx12>();

            if (!g_depthSense->Init(device))
            {
                LOG_WARN("DLSS-NR: the depth direction could not be looked at");
                dead = true;
                return;
            }
        }

        DlssNrDepth::Reading r {};

        if (g_depthSense->Ready() && g_depthSense->Run(cmdList, depthReadable, guideWidth, guideHeight, r))
            if (const auto v = g_depthJudge.Add(r); v != DlssNrDepth::Judge::Verdict::Unknown)
                DlssNr::DepthSeen(v == DlssNrDepth::Judge::Verdict::Reversed, g_nr.guideDepthInverted);
    };

    auto farMerged = [&](ID3D12Resource* depthReadable)
    {
        senseDepth(depthReadable);
        const float merge = std::clamp(cfg.DlssNrCacheFarMerge.value_or_default(), 0.0f, 1.0f);

        if (farTried || merge <= 0.0f || asyncOn || depthReadable == nullptr)
            return farDepth;

        farTried = true;

        if (g_farDepth == nullptr)
        {
            g_farDepth = std::make_unique<DlssNrFarDepth_Dx12>();

            if (!g_farDepth->Init(device))
                LOG_WARN("DLSS-NR: the far scenery's depth could not be set up; the game's own is used");
        }

        const D3D12_RESOURCE_DESC dd = depthReadable->GetDesc();

        if (!g_farDepth->Ready() || !g_farDepth->Ensure((unsigned int) dd.Width, dd.Height,
                                                        [](ID3D12Resource*& r) { ParkNrResource(r); }))
            return farDepth;

        farDepth = g_farDepth->Run(cmdList, depthReadable, guideWidth, guideHeight, g_nr.guideDepthInverted, merge,
                                   frame.Reset || g_farAt + 1 != g_farFrame);
        g_farAt = g_farFrame;
        return farDepth;
    };

    // Clean turns (DlssNr_Turn_Dx12.h): what turned since last frame, measured once a frame.
    DlssNrTurn_Dx12* turnMap = nullptr;
    bool turnTried = false;

    auto turnMeasured = [&](const DlssNrCacheInputs& in)
    {
        if (turnTried || !cfg.DlssNrCleanTurns.value_or_default() || !cacheActive || asyncOn || in.depth == nullptr ||
            in.motion == nullptr)
            return turnMap;

        turnTried = true;

        if (g_turn == nullptr)
        {
            g_turn = std::make_unique<DlssNrTurn_Dx12>();

            if (!g_turn->Init(device))
                LOG_WARN("DLSS-NR: Clean turns could not be set up");
        }

        const D3D12_RESOURCE_DESC dd = in.depth->GetDesc();

        if (!g_turn->Ready() || !g_turn->Ensure((unsigned int) dd.Width, dd.Height,
                                                [](ID3D12Resource*& r) { ParkNrResource(r); }))
            return turnMap;

        DlssNrTurn_Dx12::Guides g {};
        g.depth = in.depth;
        g.motion = in.motion;
        g.guideWidth = (float) in.depthWidth;
        g.guideHeight = (float) in.depthHeight;
        g.motionWidth = (float) in.motionWidth;
        g.motionHeight = (float) in.motionHeight;
        g.mvToUvX = in.mvScaleX / (float) std::max(in.motionWidth, 1u);
        g.mvToUvY = in.mvScaleY / (float) std::max(in.motionHeight, 1u);
        g.depthInverted = in.depthInverted;
        g.detect = std::clamp(cfg.DlssNrOutlineDetection.value_or_default(), 0.0f, 1.0f);
        g.pan = g_cache != nullptr ? g_cache->Pan() : 0.0f;
        g_turn->Plan(g, frame.Reset || g_turnRan || g_turnAt + 1 != g_farFrame);
        g_turnAt = g_farFrame;
        g_turnRan = cacheRefresh;
        turnMap = g_turn.get();
        return turnMap;
    };

    // What the cache needs to know about this frame's guides, once they have been made readable.
    auto cacheInputs = [&](ID3D12Resource* depthReadable, ID3D12Resource* motionReadable)
    {
        DlssNrCacheInputs in {};
        in.depth = depthReadable;
        in.motion = motionReadable;
        in.depthWidth = guideWidth;
        in.depthHeight = guideHeight;

        // The motion texture may be at render or display resolution. Its own size is its valid region,
        // unless it is the same allocation size as depth, in which case the game's subrect covers both.
        const D3D12_RESOURCE_DESC md = motion->GetDesc();
        in.motionWidth = (unsigned int) md.Width;
        in.motionHeight = md.Height;

        if (md.Width == guideDesc.Width && md.Height == guideDesc.Height)
        {
            in.motionWidth = guideWidth;
            in.motionHeight = guideHeight;
        }

        in.mvScaleX = g_nr.guideMvScaleX;
        in.mvScaleY = g_nr.guideMvScaleY;
        in.depthInverted = g_nr.guideDepthInverted;
        in.whitePoint = whitePoint;
        in.passthrough = !isHdrBuffer;
        in.exposure = exposureTex;
        in.useGameExposure = useGameExposure != 0;
        in.exposurePreMul = exposurePreMul;
        in.maxRatio = cfg.DlssNrMaxRatio.value_or_default();
        in.jitterDeltaX = jitterDeltaX;
        in.jitterDeltaY = jitterDeltaY;

        g_guideSizes[0] = in.depthWidth, g_guideSizes[1] = in.depthHeight;
        g_guideSizes[2] = in.motionWidth, g_guideSizes[3] = in.motionHeight;
        in.turn = turnMeasured(in); // on the game's own depth, before the far scenery is merged

        // Fill new scenery (DlssNr_Fill_Dx12.h). Without it, still what somebody's legs leave behind them.
        in.fillAll = cfg.DlssNrFillNewScenery.value_or_default();

        if (cacheActive && (in.fillAll || (in.turn != nullptr && in.turn->Uncovers())))
        {
            if (g_fill == nullptr)
            {
                g_fill = std::make_unique<DlssNrFill_Dx12>();

                if (!g_fill->Init(device))
                    LOG_WARN("DLSS-NR: Fill new scenery could not be set up");
            }

            in.fill = g_fill->Ready() ? g_fill.get() : nullptr;
        }

        // Follow the first pass (DlssNr_Listen_Dx12.h).
        if (cacheActive && in.fill != nullptr && in.fillAll && cfg.DlssNrFollowFirstPass.value_or_default() &&
            EffSpread(cfg) && EffPasses(cfg) > 1)
        {
            if (g_listen == nullptr)
            {
                g_listen = std::make_unique<DlssNrListen_Dx12>();

                if (!g_listen->Init(device))
                    LOG_WARN("DLSS-NR: Follow the first pass could not be set up");
            }

            in.listen = g_listen->Ready() ? g_listen.get() : nullptr;
        }

        if (ID3D12Resource* merged = farMerged(depthReadable); merged != nullptr)
        {
            in.gameDepth = in.depth;
            in.gameDepthInverted = in.depthInverted;
            in.depth = merged;
            in.depthInverted = true; // as it is written, whatever the game's is
        }

        // The film takes the game's own distances, once a frame.
        const bool measured = g_measureFilm != nullptr && g_measureFilm->Filming();

        if (measured || (g_film != nullptr && g_film->Filming()))
        {
            DlssNrFilm_Dx12::Places at;
            at.depth = in.gameDepth != nullptr ? in.gameDepth : in.depth;
            at.depthReversed = in.gameDepth != nullptr ? in.gameDepthInverted : in.depthInverted;
            at.motion = in.motion;
            at.depthSize[0] = in.depthWidth, at.depthSize[1] = in.depthHeight;
            at.motionSize[0] = in.motionWidth, at.motionSize[1] = in.motionHeight;
            at.mvToUv[0] = in.mvScaleX / (float) std::max(in.motionWidth, 1u);
            at.mvToUv[1] = in.mvScaleY / (float) std::max(in.motionHeight, 1u);

            if (g_film != nullptr)
                g_film->Place(cmdList, at);

            if (measured)
                g_measureFilm->Place(cmdList, at);
        }

        return in;
    };

    // The composition's constants: the model path's, and CacheAsync's landing with the launch frame's white point.
    auto composeParams = [&](float wp)
    {
        DlssNrConstants p {};
        p.Mode = DlssNrMode_Resolve;
        p.WhitePoint = wp;
        p.UseGameExposure = useGameExposure;
        p.ExposurePreMul = exposurePreMul;
        p.Width = width;
        p.Height = height;
        p.TransferStrength = cfg.DlssNrTransferStrength.value_or_default();
        p.ColourStrength = cfg.DlssNrColourStrength.value_or_default();
        p.Light = std::clamp(cfg.DlssNrLight.value_or_default(), 0.0f, 2.0f);
        p.Shadows = std::clamp(cfg.DlssNrShadows.value_or_default(), 0.0f, 2.0f);
        p.Warmth = std::clamp(cfg.DlssNrWarmth.value_or_default(), -1.0f, 1.0f);
        p.DebugView = cfg.DlssNrDebugView.value_or_default();
        p.MaxRatio = cfg.DlssNrMaxRatio.value_or_default();
        p.Transfer = cfg.DlssNrTransfer.value_or_default();
        p.DebugScale = cfg.DlssNrWhitePointScale.value_or_default();
        p.Passthrough = isHdrBuffer ? 0u : 1u;
        p.ReversibleMode = cfg.DlssNrReversibleMode.value_or_default();
        p.ApplyModel = cfg.DlssNrApplyModel.value_or_default() ? 1u : 0u;
        p.CompareMode = cfg.DlssNrCompare.value_or_default();
        p.CompareSplit = cfg.DlssNrCompareSplit.value_or_default();
        p.CompareZoom = std::max(1.0f, cfg.DlssNrCompareZoom.value_or_default());
        p.CompareSwap = cfg.DlssNrCompareSwap.value_or_default() ? 1u : 0u;
        return p;
    };

    // RegionMask: part of the frame given back as the game drew it, chosen by depth -- the scenery edited and the
    // character left alone, or the other way round. The model has already seen and edited the whole frame; this
    // only decides what of its edit reaches the screen, so nothing upstream changes, the cache included (it keeps
    // the whole edit, and a character walking out of the near band gets it back at once). Off -- the default --
    // reaches none of this. It stands aside for the instruments, as the cache does: side by side (whose layout is
    // not the frame's), a debug view, a capture.
    auto regionMask = [&](ID3D12Resource* original, D3D12_RESOURCE_STATES originalState, ID3D12Resource* depthReadable,
                          ID3D12Resource* motionReadable)
    {
        uint32_t mode = cfg.DlssNrRegionMask.value_or_default();

        if (mode > 2)
            mode = 0;

        // Steady in motion rides the same pass; it needs the motion vectors.
        const float motionFade = motionReadable != nullptr ? std::clamp(cfg.DlssNrMotionFade.value_or_default(), 0.0f, 1.0f)
                                                           : 0.0f;

        if ((mode == 0 && motionFade <= 0.0f) || original == nullptr || depthReadable == nullptr ||
            cfg.DlssNrCompare.value_or_default() == 1 || cfg.DlssNrDebugView.value_or_default() != 0 ||
            g_capture.isActive())
            return;

        const D3D12_RESOURCE_DESC td = target->GetDesc();

        if (g_nr.maskEdited != nullptr)
        {
            const D3D12_RESOURCE_DESC have = g_nr.maskEdited->GetDesc();

            // Retired, not released: last frame's mask may still be reading it.
            if (have.Width != td.Width || have.Height != td.Height || have.Format != td.Format)
                ParkNrResource(g_nr.maskEdited);
        }

        if (g_nr.maskEdited == nullptr)
        {
            g_nr.maskEdited = CreateScratch(device, td.Format, (unsigned int) td.Width, td.Height);

            if (g_nr.maskEdited == nullptr)
            {
                ReportSkipOnce("the region mask could not get a texture, so the whole frame is edited");
                return;
            }
        }

        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        Barrier(cmdList, g_nr.maskEdited, rest, D3D12_RESOURCE_STATE_COPY_DEST);
        Barrier(cmdList, target, rest, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmdList->CopyResource(g_nr.maskEdited, target);
        Barrier(cmdList, target, D3D12_RESOURCE_STATE_COPY_SOURCE, rest);
        Barrier(cmdList, g_nr.maskEdited, D3D12_RESOURCE_STATE_COPY_DEST, read);
        Barrier(cmdList, original, originalState, read);

        DlssNrConstants p {};
        p.Mode = DlssNrMode_RegionMask;
        p.Width = width;
        p.Height = height;
        p.MaskMode = mode;
        p.MaskDistance = std::max(cfg.DlssNrRegionMaskDistance.value_or_default(), 0.01f);
        p.MaskSoftness = std::max(cfg.DlssNrRegionMaskSoftness.value_or_default(), 0.01f);
        p.MaskStrength = std::clamp(cfg.DlssNrRegionMaskStrength.value_or_default(), 0.0f, 1.0f);
        p.MaskIgnoreFloor = cfg.DlssNrRegionMaskIgnoreFloor.value_or_default() ? 1u : 0u;
        p.MaskShow = cfg.DlssNrRegionMaskShow.value_or_default() ? 1u : 0u;
        p.MaskDepthInverted = g_nr.guideDepthInverted ? 1u : 0u;
        p.MaskDepthWidth = guideWidth;
        p.MaskDepthHeight = guideHeight;
        p.MotionFade = motionFade;
        p.MotionFadeStart = std::max(cfg.DlssNrMotionFadeStart.value_or_default(), 0.0f);
        p.MotionFadeEnd = std::max(cfg.DlssNrMotionFadeEnd.value_or_default(), p.MotionFadeStart + 0.5f);
        p.MvScaleX = g_nr.guideMvScaleX;
        p.MvScaleY = g_nr.guideMvScaleY;
        p.GuideWidth = guideWidth;
        p.GuideHeight = guideHeight;
        DispatchPass(cmdList, p, g_nr.maskEdited, depthReadable, original, motionFade > 0.0f ? motionReadable : nullptr,
                     nullptr, target, nullptr);

        Barrier(cmdList, original, read, originalState);
        Barrier(cmdList, g_nr.maskEdited, read, rest);
    };

    // One's face does not change colour because the view goes round it (DlssNr_Hold_Dx12.h). Every way the picture is made, at its very end:
    // nothing of it goes back into what is carried on. original in originalState; depth, one frame's motion: readable.
    auto holdColours = [&](ID3D12Resource* original, D3D12_RESOURCE_STATES originalState, ID3D12Resource* depthReadable, ID3D12Resource* motionReadable)
    {
        // Not while pictures are made to choose from, or settings are compared: each is to be seen as it is.
        const auto stage = g_labNow.stage;

        if (!cfg.DlssNrHoldColours.value_or_default() || g_preSrDispatch || ActiveCompare() == 1 || original == nullptr || depthReadable == nullptr || motionReadable == nullptr ||
            cfg.DlssNrHoldFrame.value_or_default() || cfg.DlssNrCompare.value_or_default() != 0 || cfg.DlssNrDebugView.value_or_default() != 0 || g_capture.isActive() ||
            (stage != LabStage::Off && stage != LabStage::Live) || g_replay.Recording() || g_replay.Playing())
            return;

        if (g_hold == nullptr)
        {
            g_hold = std::make_unique<DlssNrHold_Dx12>();

            if (!g_hold->Init(device))
                LOG_WARN("DLSS-NR: the colours could not be held");
        }

        const D3D12_RESOURCE_DESC td = target->GetDesc(), md = motionReadable->GetDesc(), dd = depthReadable->GetDesc();

        if (!g_hold->Ready() || !g_hold->Ensure(width, height, [](ID3D12Resource*& r) { ParkNrResource(r); }))
            return;

        // The same copy the outlines and the region mask take.
        if (g_nr.maskEdited != nullptr)
            if (const D3D12_RESOURCE_DESC have = g_nr.maskEdited->GetDesc(); have.Width != td.Width || have.Height != td.Height || have.Format != td.Format)
                ParkNrResource(g_nr.maskEdited);

        if (g_nr.maskEdited == nullptr)
            g_nr.maskEdited = CreateScratch(device, td.Format, (unsigned int) td.Width, td.Height);

        if (g_nr.maskEdited == nullptr)
            return;

        // Another setting is to be seen at once.
        size_t set = 0;

        for (const double v : { (double) EffStyle(cfg), (double) EffPasses(cfg), (double) cfg.DlssNrTransferStrength.value_or_default(), (double) cfg.DlssNrColourStrength.value_or_default(),
                                (double) cfg.DlssNrLocalTone.value_or_default(), (double) cfg.DlssNrLocalStructure.value_or_default(), (double) cfg.DlssNrSkinStructure.value_or_default(),
                                (double) cfg.DlssNrIntensity.value_or_default(), (double) cfg.DlssNrWarmth.value_or_default(), (double) cfg.DlssNrLight.value_or_default(),
                                (double) cfg.DlssNrShadows.value_or_default(), g_measuring ? (double) cfg.DlssNrWorkingScale.value_or_default() : 0.0 })
            set = set * 1000003u ^ std::hash<double> {}(v);

        const DlssNrEffects::Timed timed(cmdList, DlssNrEffects::Cost_Smooth);
        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        Barrier(cmdList, g_nr.maskEdited, rest, D3D12_RESOURCE_STATE_COPY_DEST);
        Barrier(cmdList, target, rest, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmdList->CopyResource(g_nr.maskEdited, target);
        Barrier(cmdList, target, D3D12_RESOURCE_STATE_COPY_SOURCE, rest);
        Barrier(cmdList, g_nr.maskEdited, D3D12_RESOURCE_STATE_COPY_DEST, read);

        if (originalState != read)
            Barrier(cmdList, original, originalState, read);

        static double before = 0.0;
        static size_t setBefore = 0;
        const double now = SmoothClock();
        DlssNrHold_Dx12::Frame f {};
        f.edited = g_nr.maskEdited, f.game = original, f.depth = depthReadable, f.motion = motionReadable, f.target = target;
        f.depthWidth = guideWidth, f.depthHeight = guideHeight;
        const bool asDepth = md.Width == dd.Width && md.Height == dd.Height;
        f.motionWidth = asDepth ? guideWidth : (unsigned int) md.Width, f.motionHeight = asDepth ? guideHeight : md.Height;
        f.mvToUvX = g_nr.guideMvScaleX / (float) std::max(f.motionWidth, 1u), f.mvToUvY = g_nr.guideMvScaleY / (float) std::max(f.motionHeight, 1u);
        f.depthInverted = g_nr.guideDepthInverted;
        f.restart = frame.Reset || g_holdAt + 1 != g_frames || set != setBefore;
        f.dark = whitePoint / 512.0f;
        f.seconds = (float) std::clamp(now - before, 0.002, 0.2);
        before = now, setBefore = set;
        g_holdAt = g_frames;

        // How long it goes on without a new start says whether it does anything here.
        static int kept = 0;
        kept = f.restart ? 0 : kept + 1;

        if (kept == 90)
            LOG_INFO("DLSS-NR: the colours of what is on the screen are held, {}x{}", width, height);

        OurPart("holding the colours");
        g_hold->Run(cmdList, f);
        OurPart("after the model");

        if (originalState != read)
            Barrier(cmdList, original, read, originalState);

        Barrier(cmdList, g_nr.maskEdited, read, rest);
    };

    // The skin apart from the rest (DlssNr_Skin_Dx12.h). It is read in the model's run of this very frame already, so all is made ready here.
    const bool skinShow = cfg.DlssNrSkinShow.value_or_default() && !g_measuring;
    const float skinStrength = std::clamp(cfg.DlssNrSkinStrength.value_or_default(), 0.0f, 2.0f), skinColour = std::clamp(cfg.DlssNrSkinColour.value_or_default(), 0.0f, 2.0f);
    const float skinSoft = std::clamp(cfg.DlssNrSkinSoftness.value_or_default(), 0.0f, 1.0f);
    const bool skinWanted = skinShow || std::fabs(skinStrength - 1.0f) > 0.005f || std::fabs(skinColour - 1.0f) > 0.005f || skinSoft > 0.005f;
    // NVIDIA's own file and those that were made over for other cards need weights of their own: with the others clothes were taken for skin.
    const auto file = skinWanted ? DlssNr::ModelFile::Which() : DlssNr::ModelFile::Kind::NotYet;
    g_skinMadeOver = file == DlssNr::ModelFile::Kind::MadeOver;
    g_skinOn = skinWanted && !periphery && !g_preSrDispatch && file != DlssNr::ModelFile::Kind::NotYet;
    g_skinFrame = (unsigned int) g_frames;

    if (g_skinOn && g_skin == nullptr)
    {
        g_skin = std::make_unique<DlssNrSkin_Dx12>();

        if (!g_skin->Init(device))
            LOG_WARN("DLSS-NR: the skin cannot be treated apart here");
    }

    g_skinSays = !skinWanted ? DlssNr::SkinState_Off : periphery ? DlssNr::SkinState_Periphery : file == DlssNr::ModelFile::Kind::NotYet ? DlssNr::SkinState_Waits : g_preSrDispatch || !g_skin->Ready() ? DlssNr::SkinState_Not :
                 g_skin->Known((unsigned int) g_frames) ? DlssNr::SkinState_On : g_skinReader.Uneven() ? DlssNr::SkinState_Size : g_skinReader.Odd() || g_skinNotKnown ? DlssNr::SkinState_Unknown : DlssNr::SkinState_Waits;

    // original in originalState; one frame's motion: readable.
    auto skinApart = [&](ID3D12Resource* original, D3D12_RESOURCE_STATES originalState, ID3D12Resource* motionReadable)
    {
        if (!g_skinOn || ActiveCompare() == 1 || original == nullptr || motionReadable == nullptr || cfg.DlssNrCompare.value_or_default() != 0 ||
            cfg.DlssNrDebugView.value_or_default() != 0 || g_capture.isActive() || !g_skin->Ready() || !g_skin->Known((unsigned int) g_frames) ||
            !g_skin->Ensure(width, height, [](ID3D12Resource*& r) { ParkNrResource(r); }))
            return;

        // The same copy the outlines and the region mask take.
        const D3D12_RESOURCE_DESC td = target->GetDesc(), md = motionReadable->GetDesc();

        if (g_nr.maskEdited != nullptr)
            if (const D3D12_RESOURCE_DESC have = g_nr.maskEdited->GetDesc(); have.Width != td.Width || have.Height != td.Height || have.Format != td.Format)
                ParkNrResource(g_nr.maskEdited);

        if (g_nr.maskEdited == nullptr)
            g_nr.maskEdited = CreateScratch(device, td.Format, (unsigned int) td.Width, td.Height);

        if (g_nr.maskEdited == nullptr)
            return;

        const DlssNrEffects::Timed timed(cmdList, DlssNrEffects::Cost_Smooth);
        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        Barrier(cmdList, g_nr.maskEdited, rest, D3D12_RESOURCE_STATE_COPY_DEST);
        Barrier(cmdList, target, rest, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmdList->CopyResource(g_nr.maskEdited, target);
        Barrier(cmdList, target, D3D12_RESOURCE_STATE_COPY_SOURCE, rest);
        Barrier(cmdList, g_nr.maskEdited, D3D12_RESOURCE_STATE_COPY_DEST, read);

        if (originalState != read)
            Barrier(cmdList, original, originalState, read);

        const D3D12_RESOURCE_DESC dd = depth->GetDesc();
        const bool asDepth = md.Width == dd.Width && md.Height == dd.Height;
        DlssNrSkin_Dx12::Frame f {};
        f.edited = g_nr.maskEdited, f.game = original, f.motion = motionReadable, f.target = target;
        f.motionWidth = asDepth ? guideWidth : (unsigned int) md.Width, f.motionHeight = asDepth ? guideHeight : md.Height;
        f.mvToUvX = g_nr.guideMvScaleX / (float) std::max(f.motionWidth, 1u), f.mvToUvY = g_nr.guideMvScaleY / (float) std::max(f.motionHeight, 1u);
        f.restart = frame.Reset || g_skinAt + 1 != g_frames;
        f.show = skinShow;
        f.white = isHdrBuffer ? std::max(whitePoint, 1e-4f) : 0.0f;
        f.dark = whitePoint / 512.0f;
        f.strength = skinStrength, f.colour = skinColour, f.soft = skinSoft;
        f.frame = (unsigned int) g_frames;
        g_skinAt = g_frames;
        static bool said = false;

        if (!said)
            LOG_INFO("DLSS-NR: the skin is treated apart, {}x{}", width, height);

        said = true;
        OurPart("the skin");

        if (skinShow && cfg.DlssNrSkinDump.value_or_default())
            g_skin->Dump(Util::DllPath().remove_filename() / "dlssnr-recordings", SmoothClock());

        g_skin->Run(cmdList, f);
        OurPart("after the model");

        if (originalState != read)
            Barrier(cmdList, original, read, originalState);

        Barrier(cmdList, g_nr.maskEdited, read, rest);
    };

    // Speed 1: what the model changes its mind about from frame to frame (DlssNr_Steady_Dx12.h). original, depth, motion: readable.
    auto steadyLight = [&](ID3D12Resource* original, ID3D12Resource* depthReadable, ID3D12Resource* motionReadable)
    {
        if (!cfg.DlssNrSteadyLight.value_or_default() || cacheActive || g_preSrDispatch || ActiveCompare() == 1 || original == nullptr || depthReadable == nullptr ||
            motionReadable == nullptr || cfg.DlssNrHoldFrame.value_or_default() || cfg.DlssNrCompare.value_or_default() != 0 ||
            cfg.DlssNrDebugView.value_or_default() != 0 || g_capture.isActive())
            return;

        if (g_steady == nullptr)
        {
            g_steady = std::make_unique<DlssNrSteady_Dx12>();

            if (!g_steady->Init(device))
                LOG_WARN("DLSS-NR: the light could not be steadied at Speed 1");
        }

        const D3D12_RESOURCE_DESC td = target->GetDesc(), md = motionReadable->GetDesc(), dd = depthReadable->GetDesc();

        if (!g_steady->Ready() || !g_steady->Ensure(width, height, [](ID3D12Resource*& r) { ParkNrResource(r); }))
            return;

        // The same copy the outlines and the region mask take.
        if (g_nr.maskEdited != nullptr)
            if (const D3D12_RESOURCE_DESC have = g_nr.maskEdited->GetDesc(); have.Width != td.Width || have.Height != td.Height || have.Format != td.Format)
                ParkNrResource(g_nr.maskEdited);

        if (g_nr.maskEdited == nullptr)
            g_nr.maskEdited = CreateScratch(device, td.Format, (unsigned int) td.Width, td.Height);

        if (g_nr.maskEdited == nullptr)
            return;

        const DlssNrEffects::Timed timed(cmdList, DlssNrEffects::Cost_Smooth);
        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        Barrier(cmdList, g_nr.maskEdited, rest, D3D12_RESOURCE_STATE_COPY_DEST);
        Barrier(cmdList, target, rest, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmdList->CopyResource(g_nr.maskEdited, target);
        Barrier(cmdList, target, D3D12_RESOURCE_STATE_COPY_SOURCE, rest);
        Barrier(cmdList, g_nr.maskEdited, D3D12_RESOURCE_STATE_COPY_DEST, read);

        static double before = 0.0;
        const double now = SmoothClock();
        DlssNrSteady_Dx12::Frame f {};
        f.edited = g_nr.maskEdited, f.game = original, f.depth = depthReadable, f.motion = motionReadable, f.target = target;
        f.depthWidth = guideWidth, f.depthHeight = guideHeight;
        const bool asDepth = md.Width == dd.Width && md.Height == dd.Height;
        f.motionWidth = asDepth ? guideWidth : (unsigned int) md.Width, f.motionHeight = asDepth ? guideHeight : md.Height;
        f.mvToUvX = g_nr.guideMvScaleX / (float) std::max(f.motionWidth, 1u), f.mvToUvY = g_nr.guideMvScaleY / (float) std::max(f.motionHeight, 1u);
        f.depthInverted = g_nr.guideDepthInverted;
        f.restart = frame.Reset || g_steadyAt + 1 != g_frames;
        f.dark = whitePoint / 512.0f;
        f.seconds = (float) std::clamp(now - before, 0.002, 0.2);
        before = now;
        g_steadyAt = g_frames;
        g_steady->Run(cmdList, f);
        Barrier(cmdList, g_nr.maskEdited, read, rest);
    };

    auto outlineReady = [&]()
    {
        if (g_outline == nullptr)
        {
            auto outline = std::make_unique<DlssNrOutline_Dx12>();

            if (!outline->Init(device))
                LOG_WARN("DLSS-NR: Clean outlines could not be set up");

            g_outline = std::move(outline);
        }

        return g_outline->Ready();
    };

    // Clean outlines (DlssNr_Outline_Dx12.h): after each pass its rim is taken off.
    // answer is in UNORDERED_ACCESS and left so; game, the picture before any pass, is readable, like the guides, and as
    // large. given: what this pass was given, null for the first. motionReadable, one frame's, may be null.
    bool outlinesKept = false;

    auto keepOutlines = [&](ID3D12Resource* answer, ID3D12Resource* game, ID3D12Resource* given,
                            ID3D12Resource* depthReadable, ID3D12Resource* motionReadable, unsigned int guideW,
                            unsigned int guideH, unsigned int pass, bool last)
    {
        // A recording keeps what each pass was given and what it made of it.
        if (g_cache != nullptr && g_cache->DumpObserves())
        {
            constexpr auto readable = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            const std::string name = std::format("pass{}{}", pass + 1, last ? "last" : "");
            g_cache->DumpExtra(cmdList, device, game, readable, (name + "_game").c_str());

            if (given != nullptr)
                g_cache->DumpExtra(cmdList, device, given, readable, (name + "_given").c_str());

            g_cache->DumpExtra(cmdList, device, answer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (name + "_answer").c_str());
        }

        const float strength = std::clamp(cfg.DlssNrCleanOutlines.value_or_default(), 0.0f, 1.0f);
        const bool show = last && cfg.DlssNrCleanOutlinesShow.value_or_default();

        if ((strength <= 0.0f && !show) || answer == nullptr || game == nullptr || depthReadable == nullptr ||
            cfg.DlssNrCompare.value_or_default() == 1 || cfg.DlssNrDebugView.value_or_default() != 0 ||
            g_capture.isActive() || !outlineReady())
            return;

        // The copy goes into Clean outlines' other texture where that one fits: it holds nothing now.
        const D3D12_RESOURCE_DESC ad = answer->GetDesc();
        auto fits = [&ad](ID3D12Resource* r)
        {
            if (r == nullptr)
                return false;

            const D3D12_RESOURCE_DESC have = r->GetDesc();
            return have.Width == ad.Width && have.Height == ad.Height && have.Format == ad.Format;
        };

        ID3D12Resource* copy = fits(g_nr.maskEdited) ? g_nr.maskEdited : nullptr;

        if (copy == nullptr)
        {
            if (g_nr.passMix != nullptr && !fits(g_nr.passMix))
                ParkNrResource(g_nr.passMix);

            if (g_nr.passMix == nullptr)
                g_nr.passMix = CreateScratch(device, ad.Format, (unsigned int) ad.Width, ad.Height);

            copy = g_nr.passMix;
        }

        if (copy == nullptr)
            return;

        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        Barrier(cmdList, copy, rest, D3D12_RESOURCE_STATE_COPY_DEST);
        Barrier(cmdList, answer, rest, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmdList->CopyResource(copy, answer);
        Barrier(cmdList, answer, D3D12_RESOURCE_STATE_COPY_SOURCE, rest);
        Barrier(cmdList, copy, D3D12_RESOURCE_STATE_COPY_DEST, read);

        DlssNrOutline_Dx12::Constants c {};
        c.guide[0] = (float) guideW;
        c.guide[1] = (float) guideH;
        c.strength = strength;
        c.depthInverted = g_nr.guideDepthInverted ? 1.0f : 0.0f;
        c.show = show ? 1.0f : 0.0f;
        c.detect = std::clamp(cfg.DlssNrOutlineDetection.value_or_default(), 0.0f, 1.0f);
        c.edgeWidth = DlssNrEffects::edgeWidth;
        c.reach = DlssNrEffects::reach;
        c.edgeDetail = DlssNrEffects::edgeDetail;

        if (motionReadable != nullptr)
        {
            const D3D12_RESOURCE_DESC md = motionReadable->GetDesc();
            const bool asDepth = md.Width == guideDesc.Width && md.Height == guideDesc.Height;
            c.motion[0] = asDepth ? (float) guideW : (float) md.Width;
            c.motion[1] = asDepth ? (float) guideH : (float) md.Height;
            c.mvToPx[0] = g_nr.guideMvScaleX / std::max(c.motion[0], 1.0f) * (float) ad.Width;
            c.mvToPx[1] = g_nr.guideMvScaleY / std::max(c.motion[1], 1.0f) * (float) ad.Height;
        }

        DlssNr::GpuTrace::Mark(cmdList, L"outline");
        g_outline->Run(cmdList, copy, game, depthReadable, motionReadable, answer, c, true, given);
        Barrier(cmdList, copy, read, rest);
        outlinesKept = outlinesKept || last;
    };

    // Clean outlines (DlssNr_Outline_Dx12.h): on every model run, before the edit cache stores the answer, the light
    // rim the model leaves on the scenery just behind a close object is taken out of it.
    auto cleanOutlines = [&](ID3D12Resource* original, ID3D12Resource* depthReadable, ID3D12Resource* motionReadable)
    {
        senseDepth(depthReadable);

        // Done already, after each pass.
        if (outlinesKept)
            return;

        const float strength = std::clamp(cfg.DlssNrCleanOutlines.value_or_default(), 0.0f, 1.0f);
        const bool show = cfg.DlssNrCleanOutlinesShow.value_or_default();

        if ((strength <= 0.0f && !show) || original == nullptr || depthReadable == nullptr ||
            cfg.DlssNrCompare.value_or_default() == 1 || cfg.DlssNrDebugView.value_or_default() != 0 ||
            g_capture.isActive())
            return;

        const bool ready = outlineReady();
        const D3D12_RESOURCE_DESC td = target->GetDesc();

        if (g_nr.maskEdited != nullptr)
        {
            const D3D12_RESOURCE_DESC have = g_nr.maskEdited->GetDesc();

            if (have.Width != td.Width || have.Height != td.Height || have.Format != td.Format)
                ParkNrResource(g_nr.maskEdited);
        }

        if (g_nr.maskEdited == nullptr)
            g_nr.maskEdited = CreateScratch(device, td.Format, (unsigned int) td.Width, td.Height);

        if (g_nr.maskEdited == nullptr || !ready)
            return;

        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        Barrier(cmdList, g_nr.maskEdited, rest, D3D12_RESOURCE_STATE_COPY_DEST);
        Barrier(cmdList, target, rest, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmdList->CopyResource(g_nr.maskEdited, target);
        Barrier(cmdList, target, D3D12_RESOURCE_STATE_COPY_SOURCE, rest);
        Barrier(cmdList, g_nr.maskEdited, D3D12_RESOURCE_STATE_COPY_DEST, read);

        DlssNrOutline_Dx12::Constants c {};
        c.guide[0] = (float) guideWidth;
        c.guide[1] = (float) guideHeight;
        c.strength = strength;
        c.depthInverted = g_nr.guideDepthInverted ? 1.0f : 0.0f;
        c.show = show ? 1.0f : 0.0f;
        c.detect = std::clamp(cfg.DlssNrOutlineDetection.value_or_default(), 0.0f, 1.0f);

        if (motionReadable != nullptr)
        {
            const D3D12_RESOURCE_DESC md = motionReadable->GetDesc();
            const bool asDepth = md.Width == guideDesc.Width && md.Height == guideDesc.Height;
            c.motion[0] = asDepth ? (float) guideWidth : (float) md.Width;
            c.motion[1] = asDepth ? (float) guideHeight : (float) md.Height;
            c.mvToPx[0] = g_nr.guideMvScaleX / std::max(c.motion[0], 1.0f) * (float) td.Width;
            c.mvToPx[1] = g_nr.guideMvScaleY / std::max(c.motion[1], 1.0f) * (float) td.Height;
        }

        g_outline->Run(cmdList, g_nr.maskEdited, original, depthReadable, motionReadable, target, c);

        Barrier(cmdList, g_nr.maskEdited, read, rest);
    };

    auto& peri = g_periphery;

    // Spread passes: two or three passes, each on a frame of its own. Anything it does not cover -- the background
    // model, pre-SR (every frame is another sample of the scene), supersampling, a pass not built yet or of another
    // style, Speed under the number of passes -- runs the passes together, as without it.
    ++g_spreadClock;
    const unsigned int spreadPasses = EffPasses(cfg);

    // Another choice, or a model made again: it is tried anew.
    {
        static int choice = -1;
        static bool wasBuilt = false;
        const bool built = g_ownBuild > 0;
        const int now = cfg.DlssNrSharePasses.value_or_default() * 8 + (int) spreadPasses + (cfg.DlssNrCutPasses.value_or_default() ? 64 : 0);

        if (now != choice || (built && !wasBuilt))
        {
            NrPassBorrow::Reset();
            g_shareRefused = g_shareWorking = false;
            g_cutBroken = false;
        }

        choice = now;
        wasBuilt = built;
    }

    const bool spreadable = spreadPasses == 2 || spreadPasses == 3;
    // The first of them on a smaller picture: of the packed one with Periphery on, made larger again before it is unpacked.
    // With a working size of its own it is made smaller once more.
    const float labFirst = spreadPasses > 1 && !cacheActive && !g_preSrDispatch && workScale <= 1.0f ? g_labFirst.load() : 0.0f;
    // Then the whole model is not run by the first pass, and is the second one. Whatever Speed is: it is not made again for that.
    const bool secondAsMain = spreadable && !asyncWanted && !g_preSrDispatch && workScale <= 1.0f &&
                              SecondAsMain(cfg, labFirst > 0.0f || (cfg.DlssNrFirstPassSmall.value_or_default() && EffSpread(cfg)));

    if (!secondAsMain)
        MainIsFirst();
    else if (!g_nr.mainSecond && g_nr.firstSmall != nullptr && g_nr.firstSmallIn != nullptr && g_nr.firstSmallOut != nullptr && g_spreadKeptPasses == 0 &&
             g_cut.at == 0)
    {
        g_nr.mainSecond = true;
        g_nr.passReset[1] = true, g_nr.resizedPass = false;
        g_nr.passStyle[1] = EffStyle(cfg);

        if (g_nr.passFeature[1] != nullptr)
            ParkNrFeature(g_nr.passFeature[1]);

        g_journal.Event("the whole model is the second pass");
        LOG_INFO("DLSS-NR: the first pass has a model of its own, the whole one is the second pass: one less in the video memory");
    }

    auto passBuilt = [&](unsigned int p)
    { return p == 1 && g_nr.mainSecond ? g_nr.feature != nullptr : g_nr.passFeature[p] != nullptr && g_nr.passStyle[p] == EffPassStyle(cfg, p + 1); };
    const bool spreadOn = EffSpread(cfg) && !g_spreadBroken && spreadable &&
                          cacheActive && !asyncWanted && !g_preSrDispatch && workScale <= 1.0f &&
                          !g_cache->RecordsReference() && // every pass on every frame
                          g_cache->SpreadPace(spreadPasses) && passBuilt(1) && (spreadPasses < 3 || passBuilt(2));
    // A size of its own, against that of the others; 0: two thirds, or half.
    const float ownFirst = labFirst > 0.0f                                               ? labFirst
                           : cfg.DlssNrFirstPassRatio.value_or_default() > 0.0f ? std::clamp(cfg.DlssNrFirstPassRatio.value_or_default(), 0.3f, 1.0f)
                                                                                : 0.0f;
    const bool firstSmallWanted = (cfg.DlssNrFirstPassSmall.value_or_default() && spreadOn) || labFirst > 0.0f || secondAsMain;

    if (g_nr.firstSmall != nullptr &&
        labFirst <= 0.0f && (!cfg.DlssNrFirstPassSmall.value_or_default() || !EffSpread(cfg) || workScale > 1.0f || spreadPasses < 2))
        ParkFirstSmall();

    const auto firstSize = FirstSize(cfg, modelSize, ownFirst);

    // Another size than it has: as it is where it can, made again below otherwise. Between two rounds of the passes, and once its pictures are
    // there; until then it goes on at the one it has.
    if (g_nr.firstSmall != nullptr && (g_nr.firstSmallSize[0] != firstSize.w || g_nr.firstSmallSize[1] != firstSize.h))
    {
        if (!DlssNrSizes::Holds(g_nr.firstMadeFor, firstSize) || !CanResize(modelSize))
            ParkFirstSmall();
        else if (resize || (g_spreadKeptPasses == 0 && g_cut.at == 0 && askedAt < 0.0 &&
                            DlssNr::Ahead::The().Ready(device, { { desc.Format, firstSize.w, firstSize.h }, { desc.Format, firstSize.w, firstSize.h } })))
        {
            ParkNrResource(g_nr.firstSmallIn);
            ParkNrResource(g_nr.firstSmallOut);
            g_nr.firstSmallIn = CreateScratch(device, desc.Format, firstSize.w, firstSize.h);
            g_nr.firstSmallOut = CreateScratch(device, desc.Format, firstSize.w, firstSize.h);
            g_nr.firstSmallSize[0] = firstSize.w, g_nr.firstSmallSize[1] = firstSize.h;
            g_nr.firstWasSmall = false; // what it remembers has another size
            g_nr.resizedAt = RecordClock();
            g_journal.Event("small first pass at %ux%u, as it is", firstSize.w, firstSize.h);

            if (g_nr.firstSmallIn == nullptr || g_nr.firstSmallOut == nullptr)
                ParkFirstSmall();
        }
    }

    // Cut in two: where Speed leaves two frames for every pass. A first half waits for the frame right after it.
    const bool cutOn = spreadOn && EffCut(cfg) && g_cache->Pace() >= 2.0f * (float) spreadPasses - 0.001f;
    // It can have been let go or made again since: a box unticked, another style.
    const void* const cutBy = g_cut.lesser      ? (g_nr.firstSmallIn != nullptr && g_nr.firstSmallOut != nullptr ? g_nr.firstSmall : nullptr)
                              : ModelOf(g_cut.pass);
    const bool cutDue = g_cut.at != 0 && cutBy != nullptr && cutBy == g_cut.feature && g_cut.frame[0] == width &&
                        g_cut.frame[1] == height && g_cut.at + 1 == g_spreadClock && spreadOn && !cacheRefresh && !frame.Reset && !g_nr.reset &&
                        g_spread != nullptr && g_cut.size[0] == modelWidth && g_cut.size[1] == modelHeight &&
                        g_cut.packed == (periphery ? (const void*) peri.get() : nullptr) && g_cut.pass < (int) spreadPasses &&
                        g_cut.last == (g_cut.pass + 1 == (int) spreadPasses) && g_nr.output != nullptr && g_nr.passIn != nullptr;

    if (!cutDue)
        CutDrop(cmdList, peri.get());

    if (!cutOn && !cutDue && !EffCut(cfg))
        CutPark();

    // Half of a pass, [from, to) of its steps. The other passes have nothing to do with it.
    auto evaluateHalf = [&](int pass, bool lesser, bool second, unsigned int cutAt, ID3D12Resource* colour, ID3D12Resource* depthTo,
                            ID3D12Resource* motionTo, ID3D12Resource* out, unsigned int w, unsigned int h, unsigned int guideW,
                            unsigned int guideH, bool resetTo, float mvX, float mvY, unsigned int& steps)
    {
        D3D12_RESOURCE_BARRIER written {};
        written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        cmdList->ResourceBarrier(1, &written);
        SetExtras(cfg, nullptr, nullptr, 0, 0, 0, 0);
        DlssNr::GpuTrace::Mark(cmdList, second ? L"model, second half" : L"model, first half");
        NrPassBorrow::BeginHalf(lesser ? 3u : (unsigned int) pass, second ? cutAt : 0u, second ? UINT_MAX : cutAt);
        std::optional<SkinTap> skinTap;
        skinTap.emplace(cmdList, pass, w, h);
        OurPart(second ? "the model's second half" : "the model's first half");
        const int result = g_nr.evaluate(
            cmdList, lesser ? g_nr.firstSmall : ModelOf(pass), g_nr.capabilityParams, colour, depthTo,
            motionTo, out, w, h, guideW, guideH, g_nr.guideDepthInverted ? 1 : 0, resetTo ? 1 : 0,
            cfg.DlssNrIntensity.value_or_default(), (int) (pass > 0 ? g_nr.passStyle[pass] : EffStyle(cfg)),
            cfg.DlssNrLocalStructure.value_or_default(), cfg.DlssNrLocalTone.value_or_default(),
            cfg.DlssNrSkinStructure.value_or_default(), cfg.DlssNrAutoMask.value_or_default() ? 1 : 0, mvX, mvY);
        skinTap.reset();
        OurPart("after the model");
        steps = NrPassBorrow::EndHalf();
        cmdList->ResourceBarrier(1, &written);
        return result;
    };

    // It cannot be done here: the passes run whole from now on.
    auto cutFailed = [&](const char* why, int result, unsigned int steps)
    {
        g_cutBroken = true;
        LOG_WARN("DLSS-NR: passes cannot be cut in two here ({}, 0x{:X}, {} steps)", why, (uint32_t) result, steps);
        CutDrop(cmdList, peri.get());
        g_nr.reset = true;
    };

    // What the second half needs of this frame, before the next one is written over it. All shader-readable.
    auto cutHold = [&](const DlssNrCacheInputs& in, ID3D12Resource* depthReadable, ID3D12Resource* motionReadable, ID3D12Resource* given,
                       const void* by)
    {
        g_cut.ownMerged = in.depth != depthReadable;
        g_cut.ownGiven = !periphery && given != motionReadable;

        if (!AsyncSnapshot(cmdList, device, depthReadable, g_cut.depth) || !AsyncSnapshot(cmdList, device, motionReadable, g_cut.motion) ||
            (g_cut.ownMerged && !AsyncSnapshot(cmdList, device, in.depth, g_cut.merged)) ||
            (g_cut.ownGiven && !AsyncSnapshot(cmdList, device, given, g_cut.given)))
            return false;

        g_cut.in = in;
        g_cut.in.depth = g_cut.ownMerged ? g_cut.merged : g_cut.depth;
        g_cut.in.motion = g_cut.motion;
        g_cut.in.ahead = nullptr;
        g_cut.packed = periphery ? (const void*) peri.get() : nullptr;
        g_cut.size[0] = modelWidth, g_cut.size[1] = modelHeight;
        g_cut.frame[0] = width, g_cut.frame[1] = height;
        g_cut.whitePoint = whitePoint;
        g_cut.feature = by;
        g_cut.at = g_spreadClock;
        return true;
    };

    const bool lastOnly = spreadOn && cacheRefresh && g_spread != nullptr && g_spreadKeptAt != 0 &&
                          g_spreadKeptPasses + 1 == spreadPasses && g_spreadChainAt + 1 == g_spreadClock &&
                          g_spread->Holds((int) spreadPasses - 2) &&
                          !frame.Reset && !g_nr.reset && (!g_nr.passReset[spreadPasses - 1] || g_nr.resizedPass) && g_nr.passIn != nullptr;

    if (g_spread != nullptr && (!EffSpread(cfg) || !spreadable))
        g_spread->Free([](ID3D12Resource*& r) { ParkNrResource(r); });

    // The game's own guides of this frame, before the cache swaps the motion for the accumulated one.
    auto spreadGuides = [&](ID3D12Resource* depthReadable, ID3D12Resource* motionReadable)
    {
        const DlssNrCacheInputs in = cacheInputs(depthReadable, motionReadable);
        DlssNrSpread_Dx12::Guides g {};
        g.depth = in.depth;
        g.motion = motionReadable;
        g.guideWidth = (float) guideWidth;
        g.guideHeight = (float) guideHeight;
        g.motionWidth = (float) in.motionWidth;
        g.motionHeight = (float) in.motionHeight;
        // The scale gives pixels of the motion texture, which may be smaller than the frame -- as the cache reads it.
        g.mvToUvX = in.mvScaleX / (float) std::max(in.motionWidth, 1u);
        g.mvToUvY = in.mvScaleY / (float) std::max(in.motionHeight, 1u);
        g.depthInverted = in.depthInverted;

        if (in.turn != nullptr)
            in.turn->Finish(cmdList);

        g.turn = in.turn != nullptr ? in.turn->Map() : nullptr;
        return g;
    };

    // Ready to work this frame: made, of the right size, and this frame's motion added to what the first pass missed.
    auto spreadPrepare = [&](const DlssNrSpread_Dx12::Guides& g)
    {
        if (g_spread == nullptr)
        {
            g_spread = std::make_unique<DlssNrSpread_Dx12>();

            if (!g_spread->Init(device))
                g_spreadBroken = true;
        }

        if (!g_spreadBroken &&
            !g_spread->Ensure(desc.Format, workWidth, workHeight, (unsigned int) g.motion->GetDesc().Width,
                              g.motion->GetDesc().Height, spreadPasses - 1,
                              [](ID3D12Resource*& r) { ParkNrResource(r); }))
            g_spreadBroken = true;

        if (g_spreadBroken)
        {
            LOG_WARN("DLSS-NR: Spread passes could not be set up; the passes run together");
            return false;
        }

        if (g_spreadChainAt + 1 != g_spreadClock)
        {
            g_spread->Break(0);
            g_spread->Break(1);
        }

        g_spread->Chain(cmdList, g);
        g_spreadChainAt = g_spreadClock;
        return true;
    };

    // What the passes so far have changed, laid on this frame. After one frame, along its motion; after several, along all
    // of it since. Readable until EndLay.
    auto spreadLay = [&](ID3D12Resource* proxy, const DlssNrSpread_Dx12::Guides& g)
    {
        const int track = (int) g_spreadKeptPasses - 1;

        if (g_spreadKeptAt + 1 == g_spreadClock || !g_spread->Chained(track))
            return g_spread->Lay(cmdList, proxy, g);

        DlssNrSpread_Dx12::Guides since = g;
        since.motion = g_spread->BeginMotion(cmdList, track);
        ID3D12Resource* laid = g_spread->Lay(cmdList, proxy, since);
        g_spread->EndMotion(cmdList, track);
        return laid;
    };

    // This frame with the answer of the pass that ran ahead, composed as on a full run but not shown: Fill new scenery
    // takes from it what the carried edit has nothing for. Readable while it is set.
    ID3D12Resource* aheadComposed = nullptr;

    auto composeAhead = [&](ID3D12Resource* proxy, ID3D12Resource* answer, ID3D12Resource* motionReadable)
    {
        if (!cfg.DlssNrFillNewScenery.value_or_default() || !cfg.DlssNrApplyModel.value_or_default() ||
            cfg.DlssNrCompare.value_or_default() != 0 || cfg.DlssNrDebugView.value_or_default() != 0 ||
            g_capture.isActive())
            return;

        // Clean outlines' copy of the frame: that runs on the model's turn only, and leaves nothing in it.
        const D3D12_RESOURCE_DESC td = target->GetDesc();

        if (g_nr.maskEdited != nullptr)
        {
            const D3D12_RESOURCE_DESC have = g_nr.maskEdited->GetDesc();

            if (have.Width != td.Width || have.Height != td.Height || have.Format != td.Format)
                ParkNrResource(g_nr.maskEdited);
        }

        if (g_nr.maskEdited == nullptr)
            g_nr.maskEdited = CreateScratch(device, td.Format, (unsigned int) td.Width, td.Height);

        if (g_nr.maskEdited == nullptr)
            return;

        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        bool jbuOk = false;

        if (reduced && EffJbu(cfg))
        {
            if (ID3D12Resource* up = g_cache->UpsampleModel(cmdList, device, g_nr.colorCopy, proxy, answer,
                                                            !isHdrBuffer, cfg.DlssNrJbuSigma.value_or_default()))
            {
                proxy = g_nr.colorCopy;
                answer = up;
                jbuOk = true;
            }
        }

        Barrier(cmdList, g_nr.hdrCopy, rest, read);
        DispatchPass(cmdList, composeParams(whitePoint), proxy, answer, g_nr.hdrCopy, motionReadable, exposureTex,
                     g_nr.maskEdited, nullptr);
        Barrier(cmdList, g_nr.hdrCopy, read, rest);

        if (jbuOk)
            g_cache->FinishUpsample(cmdList);

        Barrier(cmdList, g_nr.maskEdited, rest, read);
        aheadComposed = g_nr.maskEdited;
    };

    bool cutLanded = false; // this frame had the second half of the last pass
    static bool aheadSeen = false; // the frames before the model's turn have looked at the passes ahead already

    // The second half of a pass that is not the last, on the picture of the frame before, then as after a whole one: what it
    // changed is kept, as of that frame. And laid on this one, for Fill new scenery and Follow the first pass.
    auto cutAhead = [&](const DlssNrSpread_Dx12::Guides& g, ID3D12Resource* motionReadable)
    {
        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const CutHeld h = g_cut;
        const int pass = h.pass;
        ID3D12Resource* const shown = reduced ? g_nr.colorSmall : g_nr.colorCopy;

        Barrier(cmdList, g_nr.colorCopy, rest, read);

        if (reduced)
            Barrier(cmdList, g_nr.colorSmall, rest, read);

        if (h.lesser)
            Barrier(cmdList, g_nr.firstSmallIn, rest, read);

        ID3D12Resource* const laid = h.laid ? g_spread->BeginLaid(cmdList) : nullptr;

        if (periphery && h.laid)
            Barrier(cmdList, g_nr.passIn, rest, read);

        ID3D12Resource* const whole = periphery ? peri->Colour() : shown;
        ID3D12Resource* const wholeAnswer = periphery ? peri->Output() : g_nr.output;
        ID3D12Resource* const inColour = h.lesser ? g_nr.firstSmallIn : !h.laid ? whole : periphery ? g_nr.passIn : laid;
        unsigned int steps = 0;
        int result = evaluateHalf(pass, h.lesser, true, h.to, inColour, periphery ? peri->Depth() : h.depth,
                                  periphery ? peri->Motion() : h.ownGiven ? h.given : h.motion, h.lesser ? g_nr.firstSmallOut : wholeAnswer,
                                  h.lesser ? g_nr.firstSmallSize[0] : modelWidth, h.lesser ? g_nr.firstSmallSize[1] : modelHeight, h.guide[0],
                                  h.guide[1], h.reset, h.mv[0], h.mv[1], steps);
        bool good = result == NVSDK_NGX_Result_Success && steps == h.steps;

        if (pass == 0)
            g_nr.firstWasSmall = h.lesser;

        if (h.lesser)
        {
            Barrier(cmdList, g_nr.firstSmallOut, rest, read);
            ID3D12Resource* up = good ? g_cache->UpsampleModel(cmdList, device, whole, g_nr.firstSmallIn, g_nr.firstSmallOut, !isHdrBuffer,
                                                               cfg.DlssNrJbuSigma.value_or_default())
                                      : nullptr;

            if (up != nullptr)
            {
                Barrier(cmdList, up, read, D3D12_RESOURCE_STATE_COPY_SOURCE);
                Barrier(cmdList, wholeAnswer, rest, D3D12_RESOURCE_STATE_COPY_DEST);
                cmdList->CopyResource(wholeAnswer, up);
                Barrier(cmdList, wholeAnswer, D3D12_RESOURCE_STATE_COPY_DEST, rest);
                Barrier(cmdList, up, D3D12_RESOURCE_STATE_COPY_SOURCE, read);
                g_cache->FinishUpsample(cmdList);
            }

            good = good && up != nullptr;
            Barrier(cmdList, g_nr.firstSmallOut, read, rest);
            Barrier(cmdList, g_nr.firstSmallIn, read, rest);
        }

        if (periphery)
            peri->Unpack(cmdList, shown, g_nr.output);

        if (periphery && h.laid)
            Barrier(cmdList, g_nr.passIn, read, rest);

        if (good)
            keepOutlines(g_nr.output, shown, laid, h.depth, h.motion, guideWidth, guideHeight, (unsigned int) pass, false);

        if (laid != nullptr)
            g_spread->EndLay(cmdList);

        if (good)
        {
            Barrier(cmdList, g_nr.output, rest, read);
            g_spread->Keep(cmdList, g_nr.output, shown, h.guides);
            Barrier(cmdList, g_nr.output, read, rest);
        }

        if (reduced)
            Barrier(cmdList, g_nr.colorSmall, read, rest);

        Barrier(cmdList, g_nr.colorCopy, read, rest);
        g_cut.at = 0;

        if (!good)
        {
            g_spread->Break(pass);
            cutFailed("second half", result, steps);
            return;
        }

        g_spreadKeptAt = h.at;
        g_spreadKeptPasses = (unsigned int) pass + 1;
        g_frameKind = pass > 0 ? 9 : 7;
        aheadSeen = false;

        // The model's turn is the next frame: it lays it on its own picture anyway, and is time enough to look at it.
        if (!cfg.DlssNrFillNewScenery.value_or_default() || g_cache->RunsWithin(1))
            return;

        // This frame's own picture with it.
        DlssNrConstants encode {};
        encode.Mode = DlssNrMode_Encode;
        encode.Passthrough = isHdrBuffer ? 0u : 1u;
        encode.WhitePoint = whitePoint;
        encode.UseGameExposure = useGameExposure;
        encode.ExposurePreMul = exposurePreMul;
        encode.ReversibleMode = cfg.DlssNrReversibleMode.value_or_default();
        encode.Width = width;
        encode.Height = height;
        Barrier(cmdList, target, rest, read);
        DispatchPass(cmdList, encode, target, nullptr, nullptr, nullptr, exposureTex, g_nr.colorCopy, g_nr.hdrCopy);
        Barrier(cmdList, target, read, rest);
        Barrier(cmdList, g_nr.colorCopy, rest, read);

        if (reduced)
        {
            DlssNrConstants down {};
            down.Mode = DlssNrMode_Downsample;
            down.Width = workWidth;
            down.Height = workHeight;
            DispatchPass(cmdList, down, g_nr.colorCopy, nullptr, nullptr, nullptr, nullptr, g_nr.colorSmall, nullptr);
            Barrier(cmdList, g_nr.colorSmall, rest, read);
        }

        composeAhead(shown, spreadLay(shown, g), motionReadable);
        aheadSeen = aheadComposed != nullptr && pass + 2 == (int) spreadPasses;
        g_spread->EndLay(cmdList);

        if (reduced)
            Barrier(cmdList, g_nr.colorSmall, read, rest);

        Barrier(cmdList, g_nr.colorCopy, read, rest);
        D3D12_RESOURCE_BARRIER written {};
        written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        written.UAV.pResource = g_nr.hdrCopy;
        cmdList->ResourceBarrier(1, &written);
    };

    // The second half of the last pass, on the picture of the model's turn, the frame before. Its answer is stored as of that
    // frame, and this one is then shown like any other between two answers. Before anything of this frame is looked at: Clean
    // turns' map, too, is still that frame's.
    auto cutLast = [&]
    {
        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const CutHeld h = g_cut;
        ID3D12Resource* const shown = reduced ? g_nr.colorSmall : g_nr.colorCopy;

        for (ID3D12Resource* r : { g_nr.colorCopy, g_nr.hdrCopy, reduced ? g_nr.colorSmall : nullptr })
            if (r != nullptr)
                Barrier(cmdList, r, rest, read);

        ID3D12Resource* const laid = g_spread->BeginLaid(cmdList);

        if (periphery)
            Barrier(cmdList, g_nr.passIn, rest, read);

        ID3D12Resource* const answer = periphery ? peri->Output() : g_nr.output;
        ID3D12Resource* const colour = periphery ? peri->Colour() : shown;
        ID3D12Resource* const given = periphery ? g_nr.passIn : laid;
        ID3D12Resource* const depthTo = periphery ? peri->Depth() : h.depth;
        unsigned int steps = 0;
        const int result = evaluateHalf(h.pass, false, true, h.to, given, depthTo, periphery ? peri->Motion() : h.ownGiven ? h.given : h.motion,
                                        answer, modelWidth, modelHeight, h.guide[0], h.guide[1], h.reset, h.mv[0], h.mv[1], steps);
        const bool good = result == NVSDK_NGX_Result_Success && steps == h.steps;

        if (good)
            keepOutlines(answer, colour, given, depthTo, periphery ? nullptr : h.motion, h.guide[0], h.guide[1], (unsigned int) h.pass, true);

        if (periphery)
        {
            Barrier(cmdList, g_nr.passIn, read, rest);
            peri->Unpack(cmdList, shown, g_nr.output);
        }

        g_spread->EndLay(cmdList);
        const D3D12_RESOURCE_DESC td = target->GetDesc();

        if (g_cut.composed != nullptr)
        {
            const D3D12_RESOURCE_DESC have = g_cut.composed->GetDesc();

            if (have.Width != td.Width || have.Height != td.Height || have.Format != td.Format)
                ParkNrResource(g_cut.composed);
        }

        if (g_cut.composed == nullptr)
            g_cut.composed = CreateScratch(device, td.Format, (unsigned int) td.Width, td.Height);

        bool stored = false;

        if (good && g_cut.composed != nullptr)
        {
            Barrier(cmdList, g_nr.output, rest, read);
            ID3D12Resource* proxy = shown;
            ID3D12Resource* made = g_nr.output;
            bool jbuOk = false;

            if (reduced && EffJbu(cfg))
            {
                if (ID3D12Resource* up = g_cache->UpsampleModel(cmdList, device, g_nr.colorCopy, shown, g_nr.output, !isHdrBuffer,
                                                                cfg.DlssNrJbuSigma.value_or_default()))
                {
                    proxy = g_nr.colorCopy;
                    made = up;
                    jbuOk = true;
                }
            }

            DispatchPass(cmdList, composeParams(h.whitePoint), proxy, made, g_nr.hdrCopy, h.motion, exposureTex, g_cut.composed, nullptr);
            Barrier(cmdList, g_nr.output, read, rest);

            if (jbuOk)
                g_cache->FinishUpsample(cmdList);

            DlssNrCacheInputs in = h.in;
            // The game's exposure may be in another texture now; from one frame to the next it hardly moves.
            in.exposure = exposureTex;
            in.useGameExposure = useGameExposure != 0;
            in.exposurePreMul = exposurePreMul;
            stored = g_cache->CaptureBefore(cmdList, device, g_cut.composed, g_nr.hdrCopy, in);
        }

        for (ID3D12Resource* r : { g_nr.colorCopy, g_nr.hdrCopy, reduced ? g_nr.colorSmall : nullptr })
            if (r != nullptr)
                Barrier(cmdList, r, read, rest);

        g_cut.at = 0;
        outlinesKept = false;

        if (!good)
        {
            g_nr.passReset[h.pass] = true, g_nr.resizedPass = false;
            cutFailed("last pass, second half", result, steps);
            return;
        }

        cutLanded = true;
        g_frameKind = 5;
        g_spreadSecondAt = g_spreadClock;

        if (stored)
        {
            g_cutWorked = g_spreadClock;
            ++g_modelRuns;
        }
    };

    // The passes before the last, on the frames before the model's turn, each on the answer of the one before. As far apart
    // as Speed allows -- two passes at Speed 4 are two frames apart, three at Speed 8 two or three -- and closer in a fast
    // turn, where what they changed would have to cross too much new scenery. Nothing of them is shown: these frames get
    // the carried edit like any other between two runs. Called with the frame untouched; leaves every surface as it found it.
    auto passAhead = [&](ID3D12Resource* depthReadable, ID3D12Resource* motionReadable)
    {
        const DlssNrSpread_Dx12::Guides g = spreadGuides(depthReadable, motionReadable);

        if (!spreadPrepare(g))
            return;

        // One half a frame: this one had the second half of the last pass, or has that of another.
        if (cutLanded)
            return;

        if (cutDue)
        {
            cutAhead(g, motionReadable);
            return;
        }

        // The passes done since the model's turn, unless what they changed was lost on the way.
        if (g_spreadKeptAt == 0 || g_spreadKeptPasses == 0 || !g_spread->Holds((int) g_spreadKeptPasses - 1))
        {
            g_spreadKeptAt = 0;
            g_spreadKeptPasses = 0;
        }

        // The next one, from 0; the last is not run here. It is due when no more frames are left than its share, and
        // never so late that the ones after it have none.
        int pass = (int) g_spreadKeptPasses;
        const int after = (int) spreadPasses - 1 - pass; // passes still to come once it has run

        if (after > 0)
        {
            // The mean over the picture, and it counts 32 pixels at most: from 20 on it is a fast turn.
            const float apart = std::min(g_cache->Pace() / (float) spreadPasses, g_cache->Speed() >= 20.0f ? 2.0f : 8.0f);
            const int room = cutOn ? 2 : 1; // frames a pass takes
            const int due = std::max((int) ((float) after * apart + 0.001f), after * room);

            if (!g_cache->RunsWithin(due) || (after * room > 1 && g_cache->RunsWithin(after * room - 1)))
                pass = -1;
        }
        else
            pass = -1;

        // Nothing on a frame between two of them. What they had so far was carried on for the new scenery, but a face that
        // comes out from behind hair was given the wall's: as far away, to the few percent the distances tell.
        if (pass < 0 || (pass > 0 && g_nr.passIn == nullptr))
            return;

        // The packed surfaces are made on a full run.
        if (periphery && (peri == nullptr || !peri->Matches(desc.Format, workWidth, workHeight, guideWidth,
                                                            guideHeight, periSetup)))
            return;

        if (g_nr.output == nullptr || (reduced && g_nr.colorSmall == nullptr))
            return;

        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        // The model's view of the frame, as on a full run.
        DlssNrConstants encode {};
        encode.Mode = DlssNrMode_Encode;
        encode.Passthrough = isHdrBuffer ? 0u : 1u;
        encode.WhitePoint = whitePoint;
        encode.UseGameExposure = useGameExposure;
        encode.ExposurePreMul = exposurePreMul;
        encode.ReversibleMode = cfg.DlssNrReversibleMode.value_or_default();
        encode.Width = width;
        encode.Height = height;
        Barrier(cmdList, target, rest, read);
        DispatchPass(cmdList, encode, target, nullptr, nullptr, nullptr, exposureTex, g_nr.colorCopy, g_nr.hdrCopy);
        Barrier(cmdList, target, read, rest);
        Barrier(cmdList, g_nr.colorCopy, rest, read);

        ID3D12Resource* shown = g_nr.colorCopy;

        if (reduced)
        {
            DlssNrConstants down {};
            down.Mode = DlssNrMode_Downsample;
            down.Width = workWidth;
            down.Height = workHeight;
            DispatchPass(cmdList, down, shown, nullptr, nullptr, nullptr, nullptr, g_nr.colorSmall, nullptr);
            Barrier(cmdList, g_nr.colorSmall, rest, read);
            shown = g_nr.colorSmall;
        }

        // Every surface as it was found.
        auto putBack = [&]
        {
            if (reduced)
                Barrier(cmdList, g_nr.colorSmall, read, rest);

            Barrier(cmdList, g_nr.colorCopy, read, rest);
            // hdrCopy was written and is written again by the cache.
            D3D12_RESOURCE_BARRIER written {};
            written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            written.UAV.pResource = g_nr.hdrCopy;
            cmdList->ResourceBarrier(1, &written);
        };

        // Its history is moved by the motion since it last ran -- its own count, a frame or two off the last pass's.
        const uint32_t historyMode = cfg.DlssNrCacheModelHistory.value_or_default();
        const bool followed = g_spread->Chained(pass);
        const bool smallFirst = pass == 0 && firstSmallWanted && g_nr.firstSmall != nullptr && g_nr.firstSmallIn != nullptr &&
                           g_nr.firstSmallOut != nullptr;
        const bool resetPass = historyMode == 2 || !followed || g_nr.passReset[pass] ||
                               (pass == 0 && smallFirst != g_nr.firstWasSmall) || (!smallFirst && ModelForgets(pass));
        ID3D12Resource* since = historyMode == 1 && followed ? g_spread->BeginMotion(cmdList, pass) : nullptr;
        ID3D12Resource* moved = since != nullptr ? since : motionReadable;

        const float toWorkX = width != 0 ? (float) workWidth / (float) width : 1.0f, toWorkY = height != 0 ? (float) workHeight / (float) height : 1.0f;
        // What the first pass changed on a frame before, laid on this one.
        ID3D12Resource* laid = pass > 0 ? spreadLay(shown, g) : nullptr;
        ID3D12Resource* inColour = laid != nullptr ? laid : shown;
        ID3D12Resource* inDepth = depthReadable;
        ID3D12Resource* inMotion = moved;
        ID3D12Resource* out = g_nr.output;
        unsigned int guideW = guideWidth, guideH = guideHeight;
        float mvX = g_nr.guideMvScaleX * toWorkX, mvY = g_nr.guideMvScaleY * toWorkY;

        if (periphery)
        {
            peri->SetBlend(periSetup.fade, periSetup.match);
            peri->Pack(cmdList, shown, depthReadable, moved, mvX, mvY);
            inColour = peri->Colour();

            if (laid != nullptr)
            {
                peri->PackColour(cmdList, laid, g_nr.passIn);
                Barrier(cmdList, g_nr.passIn, rest, read);
                inColour = g_nr.passIn;
            }

            inDepth = peri->Depth();
            inMotion = peri->Motion();
            out = peri->Output();
            guideW = peri->PackedGuideWidth();
            guideH = peri->PackedGuideHeight();
            mvX = mvY = 1.0f;
        }

        unsigned int passWidth = modelWidth, passHeight = modelHeight;
        // What it is shown whole, and where its answer belongs.
        ID3D12Resource* const whole = periphery ? peri->Colour() : shown;
        ID3D12Resource* const wholeAnswer = periphery ? peri->Output() : g_nr.output;

        if (smallFirst)
        {
            passWidth = g_nr.firstSmallSize[0];
            passHeight = g_nr.firstSmallSize[1];
            DlssNrConstants down {};
            down.Mode = DlssNrMode_Downsample;
            down.Width = passWidth;
            down.Height = passHeight;
            DispatchPass(cmdList, down, whole, nullptr, nullptr, nullptr, nullptr, g_nr.firstSmallIn, nullptr);
            Barrier(cmdList, g_nr.firstSmallIn, rest, read);
            inColour = g_nr.firstSmallIn;
            out = g_nr.firstSmallOut;
            mvX *= (float) passWidth / (float) modelWidth;
            mvY *= (float) passHeight / (float) modelHeight;
        }

        if (cutOn)
        {
            // Its first half. The second one comes on the next frame, and is what makes an answer of it.
            const int place = pass == 0 ? 0 : 1;
            const unsigned int cutAt = CutAt(place, g_cut.steps);
            unsigned int steps = 0;
            const int first = evaluateHalf(pass, smallFirst, false, cutAt, inColour, inDepth, inMotion, out, passWidth, passHeight, guideW,
                                           guideH, resetPass, mvX, mvY, steps);
            const bool ran = first == NVSDK_NGX_Result_Success && steps > cutAt;

            if (!smallFirst)
                ModelRan(pass);

            const bool held = ran && cutHold(cacheInputs(depthReadable, motionReadable), depthReadable, motionReadable, moved,
                                             smallFirst ? g_nr.firstSmall : ModelOf(pass));

            if (smallFirst)
                Barrier(cmdList, g_nr.firstSmallIn, read, rest);

            if (periphery && laid != nullptr)
                Barrier(cmdList, g_nr.passIn, read, rest);

            if (laid != nullptr)
                g_spread->EndLay(cmdList);

            if (since != nullptr)
                g_spread->EndMotion(cmdList, pass);

            if (held)
            {
                g_cut.pass = pass;
                g_cut.last = false;
                g_cut.reset = resetPass;
                g_cut.lesser = smallFirst;
                g_cut.laid = laid != nullptr;
                g_cut.to = cutAt, g_cut.steps = steps;
                g_cut.guides = g;
                g_cut.guides.depth = g_cut.in.depth;
                g_cut.guides.motion = g_cut.motion;
                g_cut.guides.turn = nullptr;
                g_cut.guide[0] = guideW, g_cut.guide[1] = guideH;
                g_cut.mv[0] = mvX, g_cut.mv[1] = mvY;
                g_spread->Restart(pass);
                g_frameKind = pass > 0 ? 6 : 4;

                g_nr.passReset[pass] = false;
            }
            else
            {
                if (periphery)
                    peri->Abandon(cmdList);

                g_spread->Break(pass);
                cutFailed("first half", first, steps);
            }

            g_spreadAhead = true;
            putBack();
            return;
        }

        SetExtras(cfg, nullptr, nullptr, 0, 0, 0, 0);
        DlssNr::GpuTrace::Mark(cmdList, L"model, pass ahead");
        g_steps.Begin(cmdList, pass);
        OurPart("the model, one pass");
        std::optional<SkinTap> skinTap;
        skinTap.emplace(cmdList, pass, passWidth, passHeight);
        int result = g_nr.evaluate(
            cmdList, smallFirst ? g_nr.firstSmall : ModelOf(pass), g_nr.capabilityParams, inColour, inDepth, inMotion,
            out, passWidth, passHeight, guideW, guideH, g_nr.guideDepthInverted ? 1 : 0, resetPass ? 1 : 0,
            cfg.DlssNrIntensity.value_or_default(), (int) (pass > 0 ? g_nr.passStyle[pass] : EffStyle(cfg)), cfg.DlssNrLocalStructure.value_or_default(),
            cfg.DlssNrLocalTone.value_or_default(), cfg.DlssNrSkinStructure.value_or_default(),
            cfg.DlssNrAutoMask.value_or_default() ? 1 : 0, mvX, mvY);
        skinTap.reset();
        OurPart("after the model");
        g_steps.End();

        ResizeAnswered(result);

        if (pass == 0)
            g_nr.firstWasSmall = smallFirst;

        if (!smallFirst)
            ModelRan(pass);

        // Its answer at the size of the others: what it changed, laid along the edges of the whole picture.
        if (smallFirst)
        {
            Barrier(cmdList, g_nr.firstSmallOut, rest, read);
            ID3D12Resource* up = result == NVSDK_NGX_Result_Success
                                     ? g_cache->UpsampleModel(cmdList, device, whole, g_nr.firstSmallIn, g_nr.firstSmallOut,
                                                              !isHdrBuffer, cfg.DlssNrJbuSigma.value_or_default())
                                     : nullptr;

            if (up != nullptr)
            {
                Barrier(cmdList, up, read, D3D12_RESOURCE_STATE_COPY_SOURCE);
                Barrier(cmdList, wholeAnswer, rest, D3D12_RESOURCE_STATE_COPY_DEST);
                cmdList->CopyResource(wholeAnswer, up);
                Barrier(cmdList, wholeAnswer, D3D12_RESOURCE_STATE_COPY_DEST, rest);
                Barrier(cmdList, up, D3D12_RESOURCE_STATE_COPY_SOURCE, read);
                g_cache->FinishUpsample(cmdList);
            }
            else if (result == NVSDK_NGX_Result_Success)
            {
                result = (int) NVSDK_NGX_Result_Fail;
            }

            Barrier(cmdList, g_nr.firstSmallOut, read, rest);
            Barrier(cmdList, g_nr.firstSmallIn, read, rest);
        }

        if (periphery)
            peri->Unpack(cmdList, shown, g_nr.output);

        if (periphery && laid != nullptr)
            Barrier(cmdList, g_nr.passIn, read, rest);

        if (result == NVSDK_NGX_Result_Success)
            keepOutlines(g_nr.output, shown, laid, depthReadable, motionReadable, guideWidth, guideHeight,
                         (unsigned int) pass, false);

        if (laid != nullptr)
            g_spread->EndLay(cmdList);

        if (since != nullptr)
            g_spread->EndMotion(cmdList, pass);

        if (result == NVSDK_NGX_Result_Success)
        {
            // Against the untouched proxy: what is kept is the change of every pass so far.
            Barrier(cmdList, g_nr.output, rest, read);
            g_spread->Keep(cmdList, g_nr.output, shown, g);
            composeAhead(shown, g_nr.output, motionReadable);
            Barrier(cmdList, g_nr.output, read, rest);
            g_spread->Restart(pass);
            g_spreadKeptAt = g_spreadClock;
            g_spreadKeptPasses = (unsigned int) pass + 1;
            g_frameKind = pass > 0 ? 6 : 4;

            g_nr.passReset[pass] = false;
        }
        else
        {
            // The full run that follows says what is wrong, if it still is.
            g_spread->Break(pass);
            LOG_WARN("DLSS-NR: pass {} could not run ahead (0x{:X})", pass + 1, (uint32_t) result);
        }

        g_spreadAhead = true;
        putBack();
    };

    if (cacheActive && !cacheRefresh)
    {
        // A cached frame: no encode, no model, no resolve. The carried edit is laid on the frame the
        // upscaler just wrote, which stays the game's own.
        DlssNr::ExposureScan::Tick(device, cmdList);

        if (cutDue && g_cut.last)
            cutLast();

        ID3D12Resource* depthIn = ReadableGuide(device, cmdList, depth, &g_nr.depthClone);
        ID3D12Resource* motionIn = ReadableGuide(device, cmdList, motion, &g_nr.motionClone);

        if (asyncOn && g_async.phase == 2 && g_frames >= g_async.launchFrame + kAsyncLatency)
        {
            // CacheAsync: the answer of the run launched two frames ago lands here. The game's queue waits for it
            // first; it has normally long finished, having run alongside the frame between.
            g_frameKind = 3;
            g_async.gameQueue->Wait(g_async.modelDone, g_async.job);

            if (g_skin != nullptr)
                g_skin->Landed();

            bool landed = false;

            if (depthIn != nullptr && motionIn != nullptr)
            {
                // The launch frame composed with the answer, exactly as on a frame the model runs, into a texture
                // of ours; the edit cache carries it to this frame.
                constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                ID3D12Resource* proxy = g_async.heldInput;
                ID3D12Resource* answer = g_async.output;
                bool jbuOk = false;

                Barrier(cmdList, g_async.output, rest, read);

                if (g_async.reduced && EffJbu(cfg))
                {
                    if (ID3D12Resource* up = g_cache->UpsampleModel(cmdList, device, g_nr.colorCopy, g_async.heldInput,
                                                                    g_async.output, !isHdrBuffer,
                                                                    cfg.DlssNrJbuSigma.value_or_default()))
                    {
                        proxy = g_nr.colorCopy;
                        answer = up;
                        jbuOk = true;
                    }
                }

                DispatchPass(cmdList, composeParams(g_async.whitePoint), proxy, answer, g_nr.hdrCopy, motionIn,
                             exposureTex, g_async.composed, nullptr);
                Barrier(cmdList, g_async.output, read, rest);

                if (jbuOk)
                    g_cache->FinishUpsample(cmdList);

                Barrier(cmdList, g_async.composed, rest, read);
                landed = g_cache->ConsumeAsync(cmdList, device, target, g_async.keep, g_async.composed, g_nr.hdrCopy,
                                               g_async.depth, cacheInputs(depthIn, motionIn));
                Barrier(cmdList, g_async.composed, read, rest);

                if (landed)
                    holdColours(g_async.keep, rest, depthIn, motionIn), skinApart(g_async.keep, rest, motionIn), regionMask(g_async.keep, rest, depthIn, motionIn);
            }

            AsyncRelease(cmdList);

            if (landed)
                ++g_async.landed;
        }
        else if (depthIn != nullptr && motionIn != nullptr)
        {
            if (spreadOn)
                passAhead(depthIn, motionIn);

            // CacheAsync holds the launch frame in hdrCopy until its answer lands; the cache keeps its own copy.
            ID3D12Resource* keep = asyncOn ? g_async.keep : g_nr.hdrCopy;

            DlssNrCacheInputs in = cacheInputs(depthIn, motionIn);
            in.ahead = aheadComposed;
            in.aheadFresh = aheadComposed != nullptr; // made on this frame
            in.aheadLast = g_spreadKeptPasses + 1 == spreadPasses;
            const bool applied = g_cache->RunCached(cmdList, device, target, keep, in);

            if (aheadComposed != nullptr)
                Barrier(cmdList, aheadComposed, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            if (applied)
                holdColours(keep, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, depthIn, motionIn), skinApart(keep, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, motionIn), regionMask(keep, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, depthIn, motionIn);
        }

        g_cache->EndFrame(cmdList);
        FinishPassTiming(cmdList, timingQueue);

        // The same hand-back as the end of the model path.
        if (g_nr.depthClone != nullptr)
            Barrier(cmdList, g_nr.depthClone, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COPY_DEST);

        if (g_nr.motionClone != nullptr)
            Barrier(cmdList, g_nr.motionClone, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COPY_DEST);

        Barrier(cmdList, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, outputArrival);
        device->Release();
        return;
    }

    DlssNrConstants encodeParams {};
    encodeParams.Mode = DlssNrMode_Encode;
    // A frame that is already display-referred is handed over untouched: the encode becomes a copy and
    // the resolve adds the model's edit back at full scale.
    encodeParams.Passthrough = isHdrBuffer ? 0u : 1u;
    encodeParams.WhitePoint = whitePoint;
    encodeParams.UseGameExposure = useGameExposure;
    encodeParams.ExposurePreMul = exposurePreMul;
    encodeParams.ReversibleMode = cfg.DlssNrReversibleMode.value_or_default();
    // Match only takes effect once a fit exists; until then the table is empty and the shader would
    // read a curve of zeros, so it falls back to the plain proxy.
    encodeParams.Width = width;
    encodeParams.Height = height;

    Barrier(cmdList, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    DispatchPass(cmdList, encodeParams, target, nullptr, nullptr, nullptr, exposureTex, g_nr.colorCopy, g_nr.hdrCopy);

    Barrier(cmdList, target, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // The transitions double as the wait for the encode's writes.
    Barrier(cmdList, g_nr.colorCopy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // Measure the buffer's scale from the copy the encode just kept -- untouched, so there is no path
    // (Calibration pass removed: it produced only a menu suggestion nothing consumed, at the cost
    // of a 4096-thread dispatch, a readback and an nth_element every frame.)

    Barrier(cmdList, g_nr.hdrCopy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    // Below full resolution the model is shown a filtered shrink of the proxy; the edit it returns is
    // enlarged during the resolve while the frame underneath stays full size and untouched.
    ID3D12Resource* modelInput = g_nr.colorCopy;

    if (reduced && g_nr.colorSmall != nullptr)
    {
        bool built = false;

        if (workScale > 1.0f)
        {
            // Supersample: enlarge the proxy to the larger working size with a real upscaling filter
            // (the Output Scaling upsampler) so the model sees a clean super-native input, rather than
            // the box minifier which only makes sense going down. colorCopy is NON_PIXEL_SHADER_RESOURCE
            // from the encode (SRV-ready); colorSmall is UNORDERED_ACCESS from last frame's resolve.
            // (Re)build the supersample scalers when missing or when the NR downscaler changed (the
            // filter is baked at construction). Both use NR's own DlssNrScalingDownscaler, independent
            // of Output Scaling, so the two can run different filters at once. superDown is built here
            // and used after the model (the down-leg below).
            const Scaler nrScaler = cfg.DlssNrScalingDownscaler.value_or_default();
            if (g_nr.nrScaler != nrScaler)
            {
                if (g_nr.superUp != nullptr)   { delete g_nr.superUp;   g_nr.superUp = nullptr; }
                if (g_nr.superDown != nullptr) { delete g_nr.superDown; g_nr.superDown = nullptr; }
                g_nr.nrScaler = nrScaler;
            }
            if (g_nr.superUp == nullptr)
                g_nr.superUp = new OS_Dx12("DLSS-NR supersample up", device, true, nrScaler);
            if (g_nr.superDown == nullptr)
                g_nr.superDown = new OS_Dx12("DLSS-NR supersample down", device, false, nrScaler);

            if (g_nr.superUp != nullptr &&
                g_nr.superUp->Dispatch(cmdList, g_nr.colorCopy, g_nr.colorSmall))
            {
                Barrier(cmdList, g_nr.colorSmall, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                built = true;
            }
        }

        if (!built)
        {
            if (workScale > 1.0f)
            {
                // Wanted to supersample but the upscaler was not available -- warn once; the box path
                // below can only enlarge blockily, so the user should know the clean path is off.
                static bool warnedSuper = false;
                if (!warnedSuper)
                {
                    warnedSuper = true;
                    LOG_WARN("DLSS-NR supersample: upscaler unavailable, falling back to a blocky enlarge.");
                }
            }

            // Sub-native (or the upsampler could not be built): box-resample the proxy to the work size.
            DlssNrConstants down {};
            down.Mode = DlssNrMode_Downsample;
            down.Width = workWidth;
            down.Height = workHeight;
            DispatchPass(cmdList, down, modelInput, nullptr, nullptr, nullptr, nullptr,
                                g_nr.colorSmall, nullptr);
            Barrier(cmdList, g_nr.colorSmall, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }

        modelInput = g_nr.colorSmall;
    }

    // Read the exposure scan's candidates on the pass's own command list, once a frame.
    DlssNr::ExposureScan::Tick(device, cmdList);

    ID3D12Resource* depthIn = ReadableGuide(device, cmdList, depth, &g_nr.depthClone);
    ID3D12Resource* motionIn = ReadableGuide(device, cmdList, motion, &g_nr.motionClone);

    if (depthIn == nullptr || motionIn == nullptr)
    {
        StopHere("the game's depth or motion vectors could not be made readable", true);
        Barrier(cmdList, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, outputArrival);
        device->Release();
        return;
    }

    // On a refresh with the cache on, the model has not seen the frames since it last ran. Its own
    // history is reprojected by the vectors it is handed, so it is handed the motion accumulated over
    // all of them (same units, same scale) -- or told to reset, as configured. The cache itself keeps
    // the game's own one-frame vectors.
    DlssNrCacheInputs cacheIn {};
    bool resetModel = false;

    // Spread passes: this frame's motion joins what the passes ahead have missed, and the change they made on the frame
    // before is laid on this one. Before the cache swaps the motion for the accumulated one.
    ID3D12Resource* firstLaid = nullptr;

    if (lastOnly)
    {
        const DlssNrSpread_Dx12::Guides g = spreadGuides(depthIn, motionIn);

        if (spreadPrepare(g) && g_spread->Holds((int) spreadPasses - 2))
            firstLaid = spreadLay(modelInput, g);
    }

    // The passes together after some ran ahead: their histories no longer agree on what they last saw.
    if (firstLaid == nullptr && g_spreadAhead)
        g_nr.reset = true;

    ID3D12Resource* const frameMotion = motionIn;

    if (cacheActive)
    {
        cacheIn = cacheInputs(depthIn, motionIn);

        if (ID3D12Resource* accumulated = g_cache->ModelMotion(cmdList, device, cacheIn, resetModel))
            motionIn = accumulated;

        if (resetModel)
            g_nr.reset = true;
    }

    // The vectors were scaled to full-frame pixels; the image the model reprojects is the working size.
    // The vectors were scaled to full-frame pixels; the image the model reprojects is the
    // working size.
    const float mvToWorkX = width != 0 ? (float) workWidth / (float) width : 1.0f, mvToWorkY = height != 0 ? (float) workHeight / (float) height : 1.0f;

    SetExtras(cfg, nullptr, nullptr, 0, 0, 0, 0);

    // CacheAsync: this frame launches the model on our queue instead of running it here, and shows the carried
    // edit as a cached frame does; the answer lands two frames on. A feature built for our queue never runs on the
    // game's list: when it cannot launch, the frame is shown from the cache and the model runs at the next.
    if (asyncOn || g_nr.featureOnCompute)
    {
        const bool launched =
            asyncOn && g_async.phase == 0 &&
            AsyncLaunch(cmdList, device, cfg, modelInput, depthIn, motionIn, desc.Format, width, height, workWidth,
                        workHeight, guideWidth, guideHeight, g_nr.guideMvScaleX * mvToWorkX,
                        g_nr.guideMvScaleY * mvToWorkY, reduced, g_nr.reset);

        if (launched)
        {
            g_async.whitePoint = whitePoint;
            g_nr.reset = false;
        }
        else
        {
            // Not this frame (our queue is behind, or the cache stood aside): the feature runs only on our queue,
            // so the frame is shown as a cached one, and the model runs at the next.
            ReportSkipOnce("the model's queue could not take a run; the frame was shown from the cache");
            g_nr.reset = true;

            if (cacheActive)
                g_cache->RefreshNext();

            constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            Barrier(cmdList, g_nr.colorCopy, read, rest);
            Barrier(cmdList, g_nr.hdrCopy, read, rest);

            if (reduced && g_nr.colorSmall != nullptr)
                Barrier(cmdList, g_nr.colorSmall, read, rest);
        }

        // The motion since the model's last run was just taken for it; this frame's is not chained again.
        if (cacheActive && g_async.keep != nullptr &&
            g_cache->RunCached(cmdList, device, target, g_async.keep, cacheIn, false))
            holdColours(g_async.keep, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, depthIn, motionIn), skinApart(g_async.keep, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, motionIn), regionMask(g_async.keep, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, depthIn, motionIn);

        if (cacheActive)
            g_cache->EndFrame(cmdList);

        FinishPassTiming(cmdList, timingQueue);

        // The guide clones as at the end of the model path. On a launch the proxy and the frame stay readable until
        // the landing: the model reads one on our queue, the landing reads both.
        if (g_nr.depthClone != nullptr)
            Barrier(cmdList, g_nr.depthClone, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COPY_DEST);

        if (g_nr.motionClone != nullptr)
            Barrier(cmdList, g_nr.motionClone, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COPY_DEST);

        Barrier(cmdList, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, outputArrival);
        device->Release();
        return;
    }

    // The proxy path, when asked for. Same inputs, same model -- the difference is who calls it.
    //
    // Nothing falls back automatically. A silent fallback would mean never finding out the proxy
    // path was broken: the picture would look right either way, because the forwarder would be
    // quietly doing the work.
    if (cfg.DlssNrUseProxy.value_or_default())
    {
        const unsigned int proxyResult = DlssNr::Proxy::Run(
            cmdList, device, modelInput, depthIn, motionIn, g_nr.output, workWidth, workHeight,
            guideWidth, guideHeight, g_nr.guideDepthInverted, g_nr.reset,
            g_nr.guideMvScaleX * mvToWorkX, g_nr.guideMvScaleY * mvToWorkY);

        g_nr.reset = false;

        if (proxyResult != 1)
        {
            StopHere("the proxy path could not run the model", false);
            LOG_ERROR("DLSS-NR (proxy): evaluate returned 0x{:X} ({}), disabling for this session",
                      proxyResult, NgxResultName(proxyResult));
        }

        Barrier(cmdList, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, outputArrival);
        device->Release();
        return;
    }

    if (g_ngxTime != nullptr)
        g_ngxTime->Start(cmdList);

    // Multi-pass (DlssNrPasses, 1 to 3), as RenoDX and the other forks do it: each extra pass runs the
    // model again on the previous pass's answer, on a feature of its own with its own temporal history,
    // and the composition below happens once, against the untouched proxy -- detail builds up from
    // pass to pass while colour and tone are composed a single time.
    //
    // It was removed from this fork because each pass's feature was created and evaluated on the same
    // command list in the same frame, which is the GPU hang the main feature already avoids. Here a pass
    // feature is built on one frame and first evaluated on the next, one at a time, exactly like the
    // main feature; until it is ready the frame simply runs the passes that are.
    const unsigned int passesWanted = EffPasses(cfg);

    // Safe start holds the later passes back too, without letting go of those already built.
    const bool passesHeld = g_cacheHeld;

    if (passesWanted <= 1)
        g_passFails = 0;

    for (unsigned int p = passesWanted; p < kMaxPasses; ++p)
    {
        if (p > 0 && g_nr.passFeature[p] != nullptr)
        {
            LOG_INFO("DLSS-NR: pass {} released", p + 1);
            ParkNrFeature(g_nr.passFeature[p]);
        }
    }

    // A pass whose style was changed goes, and is built again below with the new one.
    for (unsigned int p = 1; p < passesWanted; ++p)
    {
        if (g_nr.passFeature[p] != nullptr && g_nr.passStyle[p] != EffPassStyle(cfg, p + 1))
        {
            LOG_INFO("DLSS-NR: pass {} style changed, rebuilt", p + 1);
            ParkNrFeature(g_nr.passFeature[p]);
        }
    }

    unsigned int passesReady = 1;

    for (unsigned int p = 1; p < passesWanted; ++p)
    {
        if (passesHeld)
        {
            g_nr.passReset[p] = true, g_nr.resizedPass = false; // what it remembers is from before
            continue;
        }

        if (g_nr.passFeature[p] != nullptr || (p == 1 && g_nr.mainSecond))
        {
            passesReady = p + 1;
            continue;
        }

        // Not one more for it: the small first pass is made below, and the whole model takes this place.
        if (p == 1 && secondAsMain)
            break;

        if (g_passFails > 0 && RecordClock() < g_passRetryAt)
            break;

        // One of another style takes the place of the one before it.
        if (ParkedModels() > 0 && ParkedMost() == 0)
            break;

        auto snip = Util::FindFilePath(g_dllDir, "nvngx_dlssnr.dll");

        if (!snip.has_value())
            snip = Util::FindFilePath(Util::ExePath().remove_filename(), "nvngx_dlssnr.dll");

        if (snip.has_value())
        {
            // The first pass's tuning, and the pass's own style: inherited by default, so a later pass refines
            // the same look (RenoDX's default), or chosen per pass to stack looks (Natural + Default + Cinematic).
            const uint32_t style = EffPassStyle(cfg, p + 1);

            // PrivateCreate, as for the main feature: finished before the game's frame goes on. This one was still
            // recorded into the game's list, beside the first pass's evaluate -- the known hang, met at launch and
            // whenever the model was rebuilt (a Periphery change) with two passes and frame generation.
            ID3D12GraphicsCommandList* createList =
                cfg.DlssNrPrivateCreate.value_or_default() ? PrivateCreateBegin(device) : nullptr;
            const bool privateCreate = createList != nullptr;

            // For as much as the first pass can do, and not for the size of just now: or the next larger one would load all of them again
            // (the guide in A Plague Tale, a second pass at 65 % and then 100 %). Not where the memory for it is not there.
            DlssNrSizes::Size made = modelSize;

            if (DlssNrSizes::Holds(g_nr.madeFor, modelSize) && CanResize(modelSize))
            {
                auto pixels = [](DlssNrSizes::Size s) { const auto at = DlssNrSizes::Padded(s); return (double) at.w * at.h; };
                const double left = g_memoryLeft, more = 90.0 * (pixels(g_nr.madeFor) - pixels(modelSize)) / 1073741824.0;

                if (left < 0.0 || left > more + 0.1)
                    made = g_nr.madeFor;
            }

            g_nr.passFeature[p] =
                g_nr.create(snip->wstring().c_str(), State::Instance().NVNGX_ApplicationDataPath.c_str(), device,
                            privateCreate ? createList : cmdList, g_nr.capabilityParams, made.w, made.h,
                            (int) cfg.DlssNrPreset.value_or_default(), cfg.DlssNrIntensity.value_or_default(),
                            (int) style, cfg.DlssNrLocalStructure.value_or_default(),
                            cfg.DlssNrLocalTone.value_or_default(), cfg.DlssNrSkinStructure.value_or_default(),
                            cfg.DlssNrAutoMask.value_or_default() ? 1 : 0, 1);

            if (privateCreate && !PrivateCreateEnd())
                LOG_WARN("DLSS-NR: pass {}'s creation on our queue could not be confirmed", p + 1);

            g_nr.passReset[p] = true, g_nr.resizedPass = false;
            g_nr.passMadeFor[p] = made;
            g_nr.passStyle[p] = style;
            g_smoothBuilt = true;
            g_ownBuild = 3;
            g_journal.Event("pass %u %s at %ux%u, on %s", p + 1, g_nr.passFeature[p] != nullptr ? "built" : "NOT built",
                            made.w, made.h, privateCreate ? "our queue" : "the game's frame");

            static const char* names[] = { "Default", "Natural", "Cinematic" };
            LOG_INFO("DLSS-NR: pass {} {} at {}x{}, for up to {}x{} ({}), first evaluated next frame", p + 1,
                     g_nr.passFeature[p] != nullptr ? "built" : "FAILED to build", modelWidth, modelHeight, made.w, made.h,
                     names[std::min(style, 2u)]);
        }

        if (g_nr.passFeature[p] != nullptr)
            g_passFails = 0;
        else
        {
            g_passRetryAt = RecordClock() + (double) (10 << std::min(g_passFails, 5));

            if (++g_passFails == 1)
            {
                ImGuiToast toast { ImGuiToastType::Warning, 15000 };
                toast.setTitle("%s", Lang::T("DLSS 5 works with fewer passes"));
                toast.setContent("%s", Lang::T("The next one could not be made, most often for want of video memory."));
                ImGui::InsertNotification(toast);
            }
        }

        // One build per frame, and never evaluated on the frame it was built.
        break;
    }

    if (firstSmallWanted && !passesHeld && g_nr.firstSmall == nullptr && (passesReady == passesWanted || (secondAsMain && passesReady == 1)))
    {
        auto snip = Util::FindFilePath(g_dllDir, "nvngx_dlssnr.dll");

        if (!snip.has_value())
            snip = Util::FindFilePath(Util::ExePath().remove_filename(), "nvngx_dlssnr.dll");

        const unsigned int w = firstSize.w, h = firstSize.h;
        // For as much as it can be asked for while the others stay as they are made: not loaded again when the size goes back up.
        g_nr.firstMadeFor = firstSize;

        if (const auto most = FirstSize(cfg, g_nr.madeFor, ownFirst); CanResize(modelSize) && DlssNrSizes::Holds(most, firstSize))
            g_nr.firstMadeFor = most;
        g_nr.firstSmallIn = CreateScratch(device, desc.Format, w, h);
        g_nr.firstSmallOut = CreateScratch(device, desc.Format, w, h);

        if (snip.has_value() && g_nr.firstSmallIn != nullptr && g_nr.firstSmallOut != nullptr)
        {
            ID3D12GraphicsCommandList* createList =
                cfg.DlssNrPrivateCreate.value_or_default() ? PrivateCreateBegin(device) : nullptr;
            const bool privateCreate = createList != nullptr;

            g_nr.firstSmall =
                g_nr.create(snip->wstring().c_str(), State::Instance().NVNGX_ApplicationDataPath.c_str(), device,
                            privateCreate ? createList : cmdList, g_nr.capabilityParams, g_nr.firstMadeFor.w, g_nr.firstMadeFor.h,
                            (int) cfg.DlssNrPreset.value_or_default(), cfg.DlssNrIntensity.value_or_default(),
                            (int) EffStyle(cfg), cfg.DlssNrLocalStructure.value_or_default(),
                            cfg.DlssNrLocalTone.value_or_default(), cfg.DlssNrSkinStructure.value_or_default(),
                            cfg.DlssNrAutoMask.value_or_default() ? 1 : 0, 1);

            if (privateCreate && !PrivateCreateEnd())
                LOG_WARN("DLSS-NR: the small first pass's creation on our queue could not be confirmed");
        }

        g_nr.firstSmallSize[0] = w;
        g_nr.firstSmallSize[1] = h;
        g_nr.firstWasSmall = false;
        g_smoothBuilt = true;
        g_ownBuild = 3;
        g_journal.Event("small first pass %s at %ux%u", g_nr.firstSmall != nullptr ? "built" : "NOT built", w, h);

        if (g_nr.firstSmall == nullptr)
        {
            // Not tried again until the box is ticked anew.
            ParkFirstSmall();
            g_labFirst = 0.0f;
            Config::Instance()->DlssNrFirstPassSmall.set_volatile_value(false);
            LOG_WARN("DLSS-NR: the small first pass could not be built, the first pass stays whole");
        }
    }

    if (passesReady > 1 && g_nr.passIn == nullptr)
    {
        g_nr.passIn = CreateScratch(device, desc.Format, modelWidth, modelHeight);

        if (g_nr.passIn == nullptr)
            passesReady = 1;
    }

    // What the model is shown: the frame as is, or with its periphery compressed.
    ID3D12Resource* evalColour = modelInput;
    ID3D12Resource* evalDepth = depthIn;
    ID3D12Resource* evalMotion = motionIn;
    ID3D12Resource* evalOutput = g_nr.output;
    unsigned int evalGuideW = guideWidth, evalGuideH = guideHeight;
    float evalMvX = g_nr.guideMvScaleX * mvToWorkX, evalMvY = g_nr.guideMvScaleY * mvToWorkY;

    if (periphery)
    {
        if (peri == nullptr ||
            !peri->Matches(desc.Format, workWidth, workHeight, guideWidth, guideHeight, periSetup))
        {
            ParkEffect(peri); // the GPU may still be using it
            peri = std::make_shared<DlssNrPeriphery_Dx12>();

            if (!peri->Init(device, desc.Format, workWidth, workHeight, guideWidth, guideHeight, periSetup))
            {
                peri.reset();
                StopHere("the periphery compression could not be set up", true);
                Barrier(cmdList, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, outputArrival);
                device->Release();
                return;
            }

            g_nr.reset = true;
            LOG_INFO("DLSS-NR periphery: model at {}x{} instead of {}x{}", modelWidth, modelHeight, workWidth,
                     workHeight);
        }

        peri->SetBlend(periSetup.fade, periSetup.match);
        peri->Pack(cmdList, modelInput, depthIn, motionIn, evalMvX, evalMvY);
        evalColour = peri->Colour();
        evalDepth = peri->Depth();
        evalMotion = peri->Motion();
        evalOutput = peri->Output();
        evalGuideW = peri->PackedGuideWidth();
        evalGuideH = peri->PackedGuideHeight();
        evalMvX = evalMvY = 1.0f; // already in packed pixels
    }
    else
    {
        TileProbeTick(cmdList, device, cfg, modelInput, depthIn, motionIn, desc.Format, workWidth, workHeight,
                      guideWidth, guideHeight, evalMvX, evalMvY);
    }

    DlssNr::GpuTrace::Mark(cmdList, L"model");

    // Passes that share their work: the first one runs whole, the others leave out its inner levels and take what it had
    // there. A reference has every pass whole.
    const int shareLevel = firstLaid == nullptr && passesReady > 1 && !asyncWanted &&
                                   !(g_cache != nullptr && g_cache->RecordsReference())
                               ? EffShare(cfg)
                               : 0;
    const bool sharing = shareLevel > 0;

    // Passes cut in two: only the first half of the last one here. The frame is shown with the edit carried to it, and the
    // answer comes on the next one.
    if (cutOn && firstLaid != nullptr && passesReady == spreadPasses)
    {
        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const int p = (int) spreadPasses - 1;
        const bool resetPass = g_nr.reset || g_nr.passReset[p] || ModelForgets(p);

        if (periphery)
        {
            peri->PackColour(cmdList, firstLaid, g_nr.passIn);
            Barrier(cmdList, g_nr.passIn, rest, read);
        }

        const unsigned int cutAt = CutAt(2, g_cut.steps);
        unsigned int steps = 0;
        const int first = evaluateHalf(p, false, false, cutAt, periphery ? g_nr.passIn : firstLaid, evalDepth, evalMotion, evalOutput,
                                       modelWidth, modelHeight, evalGuideW, evalGuideH, resetPass, evalMvX, evalMvY, steps);
        ModelRan(p);
        const bool held = first == NVSDK_NGX_Result_Success && steps > cutAt && cutHold(cacheIn, depthIn, frameMotion, motionIn, ModelOf(p));

        if (periphery)
            Barrier(cmdList, g_nr.passIn, read, rest);

        // What the passes ahead made of this picture, for Fill new scenery and Follow the first pass.
        Barrier(cmdList, g_nr.hdrCopy, read, rest);

        if (held && !aheadSeen)
            composeAhead(modelInput, firstLaid, frameMotion);

        g_spread->EndLay(cmdList);

        if (held)
        {
            g_cut.pass = p;
            g_cut.last = true;
            g_cut.reset = resetPass;
            g_cut.lesser = false;
            g_cut.laid = true;
            g_cut.to = cutAt, g_cut.steps = steps;
            g_cut.guide[0] = evalGuideW, g_cut.guide[1] = evalGuideH;
            g_cut.mv[0] = evalMvX, g_cut.mv[1] = evalMvY;
            g_nr.passReset[p] = false, g_nr.resizedPass = false;
            g_nr.reset = false;
            g_frameKind = 8;
        }
        else
        {
            if (periphery)
                peri->Abandon(cmdList);

            cutFailed("last pass, first half", first, steps);
            g_cache->RefreshNext();
        }

        cacheIn.ahead = aheadComposed;
        cacheIn.aheadFresh = aheadComposed != nullptr;
        cacheIn.aheadLast = true;
        aheadSeen = false;
        g_spreadSecondAt = g_spreadClock;
        g_spreadKeptAt = 0;
        g_spreadKeptPasses = 0;
        g_nr.passesRun = passesReady;

        if (g_ngxTime != nullptr)
            g_ngxTime->End(cmdList);

        g_cache->CarryOn();

        // The motion since the model's last run was taken for it already.
        const bool applied = g_cache->RunCached(cmdList, device, target, g_nr.hdrCopy, cacheIn, false);

        if (aheadComposed != nullptr)
            Barrier(cmdList, aheadComposed, read, rest);

        if (applied)
            holdColours(g_nr.hdrCopy, rest, depthIn, frameMotion), skinApart(g_nr.hdrCopy, rest, frameMotion), regionMask(g_nr.hdrCopy, rest, depthIn, frameMotion);

        g_cache->EndFrame(cmdList);
        FinishPassTiming(cmdList, timingQueue);

        if (g_nr.depthClone != nullptr)
            Barrier(cmdList, g_nr.depthClone, read, D3D12_RESOURCE_STATE_COPY_DEST);

        if (g_nr.motionClone != nullptr)
            Barrier(cmdList, g_nr.motionClone, read, D3D12_RESOURCE_STATE_COPY_DEST);

        if (reduced && g_nr.colorSmall != nullptr)
            Barrier(cmdList, g_nr.colorSmall, read, rest);

        Barrier(cmdList, g_nr.colorCopy, read, rest);
        Barrier(cmdList, target, rest, outputArrival);
        device->Release();
        return;
    }

    if (sharing)
    {
        using NrPassBorrow::Cut;
        const Cut cut = shareLevel == 1 ? Cut::Below16 : shareLevel == 2 ? Cut::Below8 : Cut::Below4;
        Cut cuts[kMaxPasses] = {};

        for (unsigned int p = 1; p < passesReady; ++p)
            cuts[p] = cut;

        NrPassBorrow::BeginFrame(cmdList, cuts, passesReady);
        NrPassBorrow::BeginEvaluation(0);
    }

    if (firstLaid == nullptr)
        g_steps.Begin(cmdList, 0);

    // DLSS 5 Lab: the first pass at a size of its own, with the others right behind it on this very frame.
    // And so wherever the whole model is the second pass.
    const bool labSmall = firstLaid == nullptr && ((labFirst > 0.0f && !periphery && !sharing) || g_nr.mainSecond) && passesReady > 1 && g_nr.firstSmall != nullptr &&
                          g_nr.firstSmallIn != nullptr && g_nr.firstSmallOut != nullptr;

    auto evaluateLab = [&]() -> int
    {
        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        if (g_cache == nullptr)
            g_cache = std::make_unique<DlssNrEditCache_Dx12>(device);

        DlssNrConstants down {};
        down.Mode = DlssNrMode_Downsample;
        down.Width = g_nr.firstSmallSize[0];
        down.Height = g_nr.firstSmallSize[1];
        DispatchPass(cmdList, down, evalColour, nullptr, nullptr, nullptr, nullptr, g_nr.firstSmallIn, nullptr);
        Barrier(cmdList, g_nr.firstSmallIn, rest, read);
        std::optional<SkinTap> skinTap;
        skinTap.emplace(cmdList, 0, g_nr.firstSmallSize[0], g_nr.firstSmallSize[1]);
        int answer = g_nr.evaluate(
            cmdList, g_nr.firstSmall, g_nr.capabilityParams, g_nr.firstSmallIn, evalDepth, evalMotion, g_nr.firstSmallOut, g_nr.firstSmallSize[0],
            g_nr.firstSmallSize[1], evalGuideW, evalGuideH, g_nr.guideDepthInverted ? 1 : 0, g_nr.reset || g_nr.passReset[0] || !g_nr.firstWasSmall ? 1 : 0,
            cfg.DlssNrIntensity.value_or_default(), (int) EffStyle(cfg), cfg.DlssNrLocalStructure.value_or_default(), cfg.DlssNrLocalTone.value_or_default(),
            cfg.DlssNrSkinStructure.value_or_default(), cfg.DlssNrAutoMask.value_or_default() ? 1 : 0,
            evalMvX * (float) g_nr.firstSmallSize[0] / (float) modelWidth, evalMvY * (float) g_nr.firstSmallSize[1] / (float) modelHeight);
        skinTap.reset();
        Barrier(cmdList, g_nr.firstSmallOut, rest, read);
        ID3D12Resource* up = answer == NVSDK_NGX_Result_Success && g_cache->IsInit()
                                 ? g_cache->UpsampleModel(cmdList, device, evalColour, g_nr.firstSmallIn, g_nr.firstSmallOut, !isHdrBuffer,
                                                          cfg.DlssNrJbuSigma.value_or_default())
                                 : nullptr;

        if (up != nullptr)
        {
            Barrier(cmdList, up, read, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Barrier(cmdList, evalOutput, rest, D3D12_RESOURCE_STATE_COPY_DEST);
            cmdList->CopyResource(evalOutput, up);
            Barrier(cmdList, evalOutput, D3D12_RESOURCE_STATE_COPY_DEST, rest);
            Barrier(cmdList, up, D3D12_RESOURCE_STATE_COPY_SOURCE, read);
            g_cache->FinishUpsample(cmdList);
        }
        else if (answer == NVSDK_NGX_Result_Success)
            answer = (int) NVSDK_NGX_Result_Fail;

        Barrier(cmdList, g_nr.firstSmallOut, read, rest);
        Barrier(cmdList, g_nr.firstSmallIn, read, rest);
        return answer;
    };

    OurPart("the model");
    std::optional<SkinTap> skinTap;

    if (firstLaid == nullptr && !labSmall)
        skinTap.emplace(cmdList, 0, modelWidth, modelHeight);

    int result = firstLaid != nullptr ? (int) NVSDK_NGX_Result_Success : labSmall ? evaluateLab() : g_nr.evaluate(
        cmdList, g_nr.feature, g_nr.capabilityParams, evalColour, evalDepth, evalMotion, evalOutput,
        modelWidth, modelHeight, evalGuideW, evalGuideH, g_nr.guideDepthInverted ? 1 : 0,
        g_nr.reset || g_nr.passReset[0] || g_nr.firstWasSmall || ModelForgets(0) ? 1 : 0, cfg.DlssNrIntensity.value_or_default(),
        (int) EffStyle(cfg), cfg.DlssNrLocalStructure.value_or_default(),
        cfg.DlssNrLocalTone.value_or_default(), cfg.DlssNrSkinStructure.value_or_default(),
        cfg.DlssNrAutoMask.value_or_default() ? 1 : 0, evalMvX,
        evalMvY);
    skinTap.reset();
    OurPart("after the model");

    g_steps.End();

    if (sharing)
        NrPassBorrow::EndEvaluation();

    bool shareDropped = false, shareWorked = false;
    ResizeAnswered(result);

    if (firstLaid == nullptr)
    {
        g_nr.firstWasSmall = labSmall;

        if (!labSmall)
            ModelRan(0);

        if (result == NVSDK_NGX_Result_Success)
            g_nr.passReset[0] = false;
    }

    if (firstLaid == nullptr && result == NVSDK_NGX_Result_Success)
        keepOutlines(evalOutput, evalColour, nullptr, evalDepth, periphery ? nullptr : frameMotion, evalGuideW, evalGuideH, 0,
                     passesReady <= 1);

    // A reference recording keeps what every pass made of the frame. With the periphery packed they are in another shape,
    // which it is told.
    const float packed[6] = { periSetup.centerX, periSetup.centerY, periSetup.workX, periSetup.workY, periSetup.zoneX, periSetup.zoneY };

    auto recordPass = [&](unsigned int p)
    {
        if (g_cache != nullptr && cacheActive && p + 1 < passesReady)
            g_cache->RecordReferencePass(cmdList, evalColour, evalOutput, p, periphery ? packed : nullptr);
    };

    if (firstLaid == nullptr && result == NVSDK_NGX_Result_Success)
        recordPass(0);

    for (unsigned int p = firstLaid != nullptr ? spreadPasses - 1 : 1; p < passesReady && result == NVSDK_NGX_Result_Success; ++p)
    {
        // The previous pass's answer becomes this pass's input; the proxy the resolve compares
        // against is left untouched.
        ID3D12Resource* passColour = g_nr.passIn;

        if (firstLaid != nullptr && !periphery)
        {
            // Spread passes: the others ran on the frames before; their change is already on this one.
            passColour = firstLaid;
            Barrier(cmdList, g_nr.passIn, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        else if (firstLaid != nullptr)
        {
            peri->PackColour(cmdList, firstLaid, g_nr.passIn);
            Barrier(cmdList, g_nr.passIn, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        else
        {
            Barrier(cmdList, evalOutput, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Barrier(cmdList, g_nr.passIn, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
            cmdList->CopyResource(g_nr.passIn, evalOutput);
            Barrier(cmdList, g_nr.passIn, D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Barrier(cmdList, evalOutput, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }

        DlssNr::GpuTrace::Mark(cmdList, L"model, later pass");

        if (sharing)
            NrPassBorrow::BeginEvaluation(p);

        g_steps.Begin(cmdList, p);
        std::optional<SkinTap> laterTap;

        // A pass that takes a part from another one has not what is looked for.
        if (!sharing)
            laterTap.emplace(cmdList, (int) p, modelWidth, modelHeight);

        result = g_nr.evaluate(
            cmdList, ModelOf((int) p), g_nr.capabilityParams, passColour, evalDepth, evalMotion, evalOutput,
            modelWidth, modelHeight, evalGuideW, evalGuideH, g_nr.guideDepthInverted ? 1 : 0,
            (g_nr.reset || g_nr.passReset[p] || ModelForgets((int) p)) ? 1 : 0, cfg.DlssNrIntensity.value_or_default(),
            (int) g_nr.passStyle[p], cfg.DlssNrLocalStructure.value_or_default(),
            cfg.DlssNrLocalTone.value_or_default(), cfg.DlssNrSkinStructure.value_or_default(),
            cfg.DlssNrAutoMask.value_or_default() ? 1 : 0, evalMvX,
            evalMvY);
        laterTap.reset();

        g_steps.End();
        ModelRan((int) p);
        g_nr.passReset[p] = false;

        if (p + 1 >= passesReady)
            g_nr.resizedPass = false;

        if (sharing)
        {
            const auto outcome = NrPassBorrow::EndEvaluation();
            shareWorked = shareWorked || outcome == NrPassBorrow::Outcome::Borrowed;

            // It broke off half way: what this pass was given stands for its answer. From here on they run whole.
            if (outcome == NrPassBorrow::Outcome::Dropped)
            {
                shareDropped = true;
                Barrier(cmdList, g_nr.passIn, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
                Barrier(cmdList, evalOutput, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                cmdList->CopyResource(evalOutput, g_nr.passIn);
                Barrier(cmdList, evalOutput, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                Barrier(cmdList, g_nr.passIn, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
        }

        // Packed motion vectors are in other units: with the periphery packed, distance alone tells the outline.
        if (result == NVSDK_NGX_Result_Success)
        {
            keepOutlines(evalOutput, evalColour, passColour, evalDepth, periphery ? nullptr : frameMotion, evalGuideW,
                         evalGuideH, p, p + 1 == passesReady);
            recordPass(p);
        }

        Barrier(cmdList, g_nr.passIn, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    if (sharing)
    {
        NrPassBorrow::EndFrame();
        ShareAfter(shareWorked);
    }

    if (periphery)
        peri->Unpack(cmdList, modelInput, g_nr.output);

    g_nr.passesRun = passesReady;

    if (firstLaid != nullptr)
    {
        g_spread->EndLay(cmdList);
        g_spreadSecondAt = g_spreadClock;
        g_frameKind = 5;
    }
    else
    {
        // Every pass ran on this frame: what they miss is counted from here.
        g_spreadAhead = false;

        if (g_spread != nullptr)
        {
            g_spread->Restart(0);
            g_spread->Restart(1);
            g_spreadChainAt = g_spreadClock;
        }
    }

    g_spreadKeptAt = 0;
    g_spreadKeptPasses = 0;

    if (g_ngxTime != nullptr)
        g_ngxTime->End(cmdList);

    g_nr.reset = false;

    // A pass that broke off half way remembers half of it.
    if (shareDropped)
        for (unsigned int p = 1; p < kMaxPasses; ++p)
            g_nr.passReset[p] = true, g_nr.resizedPass = false;

    if (g_asyncProbeWanted)
        RunAsyncProbe(device, cfg, desc.Format, workWidth, workHeight, guideWidth, guideHeight);

    // Supersampling probe: report the model working ABOVE native so a test log tells us whether NGX even
    // accepts a super-native evaluate and what it returns. Once per working-size change, or on any error.
    if (workWidth > width || workHeight > height)
    {
        static unsigned int lastSuper = 0;
        if (lastSuper != workWidth || result != 1)
        {
            lastSuper = workWidth;
            LOG_INFO("DLSS-NR SUPERSAMPLE: model at {}x{} = {:.2f}x native {}x{}, evaluate result {} ({})",
                     workWidth, workHeight, (float) workWidth / (float) width, width, height, result,
                     NgxResultName((unsigned int) result));
        }
    }

    // Once, a few seconds in, so it lands after the values have been written at least once.
    static bool tuningReported = false;

    if (!tuningReported && g_frames > 240)
    {
        tuningReported = true;

        // At INFO, because whether the model actually took a value is the only way to tell a
        // control that does nothing from one that is not being written.
        auto report = [](const char* name, float wrote)
        {
            float value = 0.0f;
            const NVSDK_NGX_Result r = g_nr.capabilityParams->Get(name, &value);
            LOG_INFO("DLSS-NR readback {} -> {} (we wrote {}, result 0x{:X})", name, value, wrote,
                     (uint32_t) r);
        };

        const Config& rcfg = *Config::Instance();
        report("DLSSNR.Intensity", rcfg.DlssNrIntensity.value_or_default());
        report("DLSSNR.LocalStructureStrength", rcfg.DlssNrLocalStructure.value_or_default());
        report("DLSSNR.LocalToneStrength", rcfg.DlssNrLocalTone.value_or_default());
        report("DLSSNR.SkinStructureStrength", rcfg.DlssNrSkinStructure.value_or_default());

        unsigned int style = 0;
        const NVSDK_NGX_Result styleResult = g_nr.capabilityParams->Get("DLSSNR.Style", &style);
        LOG_DEBUG("DLSS-NR readback DLSSNR.Style -> {} (result 0x{:X})", style, (uint32_t) styleResult);

        // The preset is the last control whose arrival has never been checked, and three of them look
        // identical in play. Either it is not landing or the presets really are alike.
        unsigned int preset = 0;
        const NVSDK_NGX_Result presetResult =
            g_nr.capabilityParams->Get("DLSSNR.Hint.Render.Preset", &preset);
        LOG_DEBUG("DLSS-NR readback DLSSNR.Hint.Render.Preset -> {} (result 0x{:X}, we wrote {})", preset,
                 (uint32_t) presetResult, cfg.DlssNrPreset.value_or_default());

        LOG_DEBUG("DLSS-NR wrote intensity {}, local structure {}, local tone {}, skin {}, style {}",
                 cfg.DlssNrIntensity.value_or_default(), cfg.DlssNrLocalStructure.value_or_default(),
                 cfg.DlssNrLocalTone.value_or_default(), cfg.DlssNrSkinStructure.value_or_default(),
                 cfg.DlssNrStyle.value_or_default());
    }

    if (result == NVSDK_NGX_Result_Success)
    {
        ++g_modelRuns;

        // Resolve takes the difference between what the model returned and what it was shown, and adds
        // that back to the frame. At strength zero the result is what the upscaler produced, exactly, and
        // anything the model left alone is untouched rather than round-tripped through the curve.
        const DlssNrConstants resolveParams = composeParams(whitePoint);

        // The numbers the composition actually ran with, logged when any of them changes.
        //
        // A colour report without these cannot be read. Paper white alone decides whether the model
        // was shown a sensible picture or a blown one, and it was absent from every log in the first
        // round of reports -- one tester's "much better at 16" had to be taken on trust because
        // nothing in the file said what the value was. Debug view and compare mode are here for the
        // same reason from the other direction: both change what is on screen, and a screenshot with
        // one left on is indistinguishable from a bug.
        struct ComposeReport
        {
            bool valid;
            float whitePoint;
            float transfer;
            float colour;
            float maxRatio;
            unsigned int passthrough;
            unsigned int debugView;
            unsigned int compareMode;
            unsigned int residual;
            unsigned int workW;
            unsigned int workH;
        };

        static ComposeReport loggedCompose {};

        // Quantised to the precision it is printed at. Comparing raw floats logged 2376 lines in one
        // Enshrouded session, because a measured white point drifts continuously and every drift was a
        // change. A line per meaningful change is the point; a line per frame is a different problem.
        const ComposeReport composeNow { true,
                                         // 5% steps in log space: the automatic source moves every frame.
                                         // With the game's live exposure this one is not used (GetWhitePoint in dlssnr.hlsl).
                                         resolveParams.UseGameExposure != 0
                                             ? 0.0f
                                             : std::exp2(std::round(std::log2(std::max(resolveParams.WhitePoint, 1e-4f)) * 14.0f) / 14.0f),
                                         resolveParams.TransferStrength,
                                         resolveParams.ColourStrength,
                                         resolveParams.MaxRatio,
                                         resolveParams.Passthrough,
                                         resolveParams.DebugView,
                                         resolveParams.CompareMode,
                                         resolveParams.Transfer,
                                         g_nr.workWidth,
                                         g_nr.workHeight };

        if (!loggedCompose.valid || loggedCompose.whitePoint != composeNow.whitePoint ||
            loggedCompose.transfer != composeNow.transfer || loggedCompose.colour != composeNow.colour ||
            loggedCompose.maxRatio != composeNow.maxRatio ||
            loggedCompose.passthrough != composeNow.passthrough ||
            loggedCompose.debugView != composeNow.debugView ||
            loggedCompose.compareMode != composeNow.compareMode ||
            loggedCompose.residual != composeNow.residual || loggedCompose.workW != composeNow.workW ||
            loggedCompose.workH != composeNow.workH)
        {
            loggedCompose = composeNow;
            LOG_INFO("DLSS-NR composition: paper white {:.2f}x (0: live, from the game's exposure), detail {:.2f}, colour {:.2f}, guard "
                     "{:.1f}x, colour transform {}, transfer {}, model {}x{}, debug view {}, compare {}",
                     composeNow.whitePoint, composeNow.transfer, composeNow.colour, composeNow.maxRatio,
                     composeNow.passthrough != 0 ? "off (frame already tone mapped)" : "on (linear HDR)",
                     composeNow.residual == 1 ? "matched residual" : "classic", composeNow.workW,
                     composeNow.workH, composeNow.debugView, composeNow.compareMode);
        }

        Barrier(cmdList, g_nr.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        // Supersampling down-leg. Average the Nx model answer back to native with the chosen filter, so
        // the resolve composites a native answer against the native proxy 1:1 -- a real area resample,
        // not the single bilinear tap the Nx answer would otherwise get in the resolve (which aliases
        // the model's detail into noise, the "noisier above 100%" the probe showed). On success the
        // resolve reads the native proxy (colorCopy) and native answer (outputNative); on failure it
        // falls back to the Nx pair. g_nr.output is NPSR here; outputNative is UAV from last frame.
        bool superDownOk = false;
        if (workScale > 1.0f && g_nr.superDown != nullptr && g_nr.outputNative != nullptr &&
            g_nr.superDown->Dispatch(cmdList, g_nr.output, g_nr.outputNative))
        {
            Barrier(cmdList, g_nr.outputNative, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            superDownOk = true;
        }

        ID3D12Resource* resolveProxy = superDownOk ? g_nr.colorCopy : modelInput;
        ID3D12Resource* resolveAnswer = superDownOk ? g_nr.outputNative : g_nr.output;

        // Joint bilateral enlargement, when asked for and the model ran below the frame: the model's
        // residual is brought to full size guided by the full-size proxy, and the resolve then sees
        // two full-size pictures -- its classic path, with nothing left to enlarge. Off leaves the
        // resolve exactly as it was.
        bool jbuOk = false;

        if (!superDownOk && reduced && workScale < 1.0f && EffJbu(cfg))
        {
            if (g_cache == nullptr)
                g_cache = std::make_unique<DlssNrEditCache_Dx12>(device);

            if (g_cache != nullptr && g_cache->IsInit())
            {
                if (ID3D12Resource* up = g_cache->UpsampleModel(cmdList, device, g_nr.colorCopy, modelInput, g_nr.output,
                                                                !isHdrBuffer, cfg.DlssNrJbuSigma.value_or_default()))
                {
                    resolveProxy = g_nr.colorCopy;
                    resolveAnswer = up;
                    jbuOk = true;
                }
            }
        }

        DispatchPass(cmdList, resolveParams, resolveProxy, resolveAnswer, g_nr.hdrCopy, motionIn, exposureTex, target,
                     nullptr);
        Barrier(cmdList, g_nr.output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        if (jbuOk)
            g_cache->FinishUpsample(cmdList);

        if (superDownOk)
            Barrier(cmdList, g_nr.outputNative, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        // hdrCopy is shader-readable here, as the resolve just read it.
        cleanOutlines(g_nr.hdrCopy, depthIn, motionIn);
        steadyLight(g_nr.hdrCopy, depthIn, motionIn);

        // A refresh: store what the model just did, so the frames until the next one can carry it.
        if (cacheActive)
            g_cache->CaptureRefresh(cmdList, device, target, g_nr.hdrCopy, cacheIn);

        holdColours(g_nr.hdrCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, depthIn, motionIn);
        skinApart(g_nr.hdrCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, motionIn);
        regionMask(g_nr.hdrCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, depthIn, motionIn);

        // On-demand capture works in this path too: the staging copy still holds the frame as the
        // upscaler produced it, and the edited frame is the output itself. The write happens a few
        // frames later, once the GPU is certainly past these copies -- this path has no fence of its
        // own.
        if (g_capture.isActive())
        {
            g_capture.record(cmdList, device, g_nr.colorCopy,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, target,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            if (g_capture.readyToWrite() && g_captureWriteAtFrame == 0)
                g_captureWriteAtFrame = g_frames + 8;
        }
    }
    else
    {
        // At a size it was not made for: another one, on the next frame, and nothing is wrong with it.
        const bool size = g_resizeRefused && g_nr.resizedAt >= 0.0;

        if (!size)
            StopHere("the model refused to run", true);

        // Another one, then, when it is tried again.
        ParkNrFeature(g_nr.feature);

        for (void*& f : g_nr.passFeature)
            ParkNrFeature(f);

        ParkFirstSmall();

        if (!size)
            LOG_ERROR("DLSS-NR evaluate returned 0x{:X} ({}), disabling for this session", (uint32_t) result,
                      NgxResultName((unsigned int) result));
    }

    Barrier(cmdList, g_nr.hdrCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    if (cacheActive)
        g_cache->EndFrame(cmdList);

    FinishPassTiming(cmdList, timingQueue);

    // Put any guide clones back where the next frame's copy expects to find them.
    // A clone left in NON_PIXEL_SHADER_RESOURCE by a frozen frame was never transitioned back to
    // COPY_DEST, because a frozen frame does not copy. Putting it back unconditionally would be a
    // barrier from a state it is not in, so the frozen case is skipped here and picked up by the
    // first live frame after the toggle goes off -- which is a copy, and copies transition it.
    if (g_nr.depthClone != nullptr)
        Barrier(cmdList, g_nr.depthClone, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST);

    if (g_nr.motionClone != nullptr)
        Barrier(cmdList, g_nr.motionClone, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST);

    if (reduced && g_nr.colorSmall != nullptr)
        Barrier(cmdList, g_nr.colorSmall, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    // Leave the staging copy as the next frame expects to find it.
    Barrier(cmdList, g_nr.colorCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    // Hand the output back in the state the upscaler and the game expect.
    Barrier(cmdList, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, outputArrival);

    device->Release();
}

namespace
{
// One line a frame, for the journal. Written once the frame is recorded, so a frame that hangs the GPU is in it.
void NoteFrame(const Config& cfg)
{
    static LARGE_INTEGER last {};
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    const double ms = last.QuadPart != 0 ? 1000.0 * (double) (now.QuadPart - last.QuadPart) / (double) frequency.QuadPart : 0.0;
    last = now;

    static const char* const kinds[] = { "model, no cache", "model", "carried", "background", "carried + first pass",
                                         "last pass", "carried + middle pass", "carried + first pass, 2nd half",
                                         "carried + last pass, 1st half", "carried + middle pass, 2nd half" };
    char text[112];
    snprintf(text, sizeof(text), "%7.1f ms  %s, %u pass(es), %ux%u%s%s%s%s%s", ms, kinds[std::clamp(g_frameKind, 0, 9)],
             g_nr.passesRun, g_nr.width, g_nr.height, g_cacheHeld ? ", waiting" : "",
             cfg.DlssNrPeriphery.value_or_default() ? ", periphery" : "",
             cfg.DlssNrCleanTurns.value_or_default() ? ", turns" : "",
             cfg.DlssNrCacheFarMerge.value_or_default() > 0.0f ? ", far" : "", g_fill != nullptr ? ", fill" : "");
    g_journal.Frame(text);
}

// What the pass did to the small copy, on the frame itself. The copy is in UNORDERED_ACCESS and left so.
void LayOnWhole(ID3D12GraphicsCommandList* cmdList)
{
    if (g_small.target == nullptr)
        return;

    const DlssNrEffects::Timed timed(cmdList, DlssNrEffects::Cost_Apply);
    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const auto usual = OutputRestState();
    Barrier(cmdList, g_small.target, usual, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(cmdList, g_small.whole, rest, D3D12_RESOURCE_STATE_COPY_DEST);
    cmdList->CopyResource(g_small.whole, g_small.target);
    Barrier(cmdList, g_small.whole, D3D12_RESOURCE_STATE_COPY_DEST, read);
    Barrier(cmdList, g_small.target, D3D12_RESOURCE_STATE_COPY_SOURCE, rest);
    Barrier(cmdList, g_small.tex, rest, read);
    Barrier(cmdList, g_small.before, rest, read);
    g_small.shader->Lay(cmdList, g_small.whole, g_small.tex, g_small.before, g_small.target, g_small.dark);
    Barrier(cmdList, g_small.before, read, rest);
    Barrier(cmdList, g_small.tex, read, rest);
    Barrier(cmdList, g_small.whole, read, rest);
    Barrier(cmdList, g_small.target, rest, usual);
}

// The end of the pass's GPU timing, shared by the model path and the edit cache's cached frames.
void FinishPassTiming(ID3D12GraphicsCommandList* cmdList, ID3D12CommandQueue* timingQueue)
{
    g_watchApplied = true;
    LayOnWhole(cmdList);
    NoteFrame(*Config::Instance());

    if (g_turn != nullptr)
        g_turn->Drop();

    if (g_gpuTime != nullptr)
    {
        g_gpuTime->SetKind(g_frameKind);
        g_gpuTime->End(cmdList);

        // This path records into the game's own list, so there is no queue of ours to read from.
        // A caller that knows which queue the list goes to says so; otherwise the one the upscaler was
        // invoked on serves. The bridges have to say, because they run on a queue of their own that
        // State never learns about -- a Vulkan game creates no D3D12 swapchain, so nothing ever sets
        // currentCommandQueue and the cost went unreported.
        auto* queue = timingQueue != nullptr ? timingQueue
                                             : (ID3D12CommandQueue*) State::Instance().currentCommandQueue;

        DlssNrEffects::gpuClock.Frame(cmdList, queue);

        if (g_steps.Busy())
        {
            const Config& cfg = *Config::Instance();
            g_steps.Frame(SmoothClock(), cmdList, queue, (int) EffPasses(cfg),
                          Util::DllPath().remove_filename() / "dlssnr-recordings" / "steps.txt",
                          std::format("Speed x{}, {} passes, share {}, {}x{}, Periphery {}, history {}", CostTurn(cfg),
                                      EffPasses(cfg), EffShare(cfg), g_nr.width, g_nr.height,
                                      cfg.DlssNrPeriphery.value_or_default() ? "on" : "off",
                                      cfg.DlssNrCacheModelHistory.value_or_default()));
        }

        if (queue != nullptr)
        {
            // Each frame's time, with what that frame did: it comes a frame or several later, as the GPU gets to it.
            int kind = 0;

            while (const auto ms = g_gpuTime->ReadFinished(queue, kind))
            {
                g_lastGpuTime = ms;
                g_avgGpuTime = g_avgGpuTime <= 0.0 ? ms.value() : g_avgGpuTime * 0.95 + ms.value() * 0.05;

                {
                    std::lock_guard<std::mutex> lock(g_costMutex);
                    g_costStream.Add(ms.value(), kind);
                    g_costLately.Add(ms.value(), kind);
                }
                double& cost = kind == 1   ? g_costRefresh
                               : kind == 3 ? g_costLand
                               : kind == 4 ? g_costFirst
                               : kind == 5 ? g_costSecond
                               : kind == 6 ? g_costMiddle
                               : kind >= 7 ? g_costHalf[std::min(kind, 9) - 7]
                                           : g_costCached;

                if (kind >= 4 && CutLive())
                    CutTune(kind, ms.value());

                if (&cost == &g_costCached && kind != 0)
                    g_costCachedAt = g_spreadClock;

                if (kind != 0)
                    cost = cost <= 0.0 ? ms.value() : cost * 0.9 + ms.value() * 0.1;
            }

            if (g_ngxTime != nullptr)
            {
                if (auto ngx = g_ngxTime->ReadGpuTime(queue); ngx.has_value())
                    g_lastNgxTime = ngx;
            }

            // The split, once every few hundred frames. What is worth reading is not the total but the
            // remainder: the model's cost is NVIDIA's to set, and everything else is ours.
            static unsigned long long lastSplitLog = 0;

            // Skipped with the edit cache on: the model's timer then belongs to some earlier frame
            // while the total belongs to this one, and the difference means nothing.
            if (g_lastGpuTime.has_value() && g_lastNgxTime.has_value() && g_frames - lastSplitLog > 600 &&
                !EffCache(*Config::Instance()))
            {
                lastSplitLog = g_frames;
                const double total = g_lastGpuTime.value();
                const double ngx = g_lastNgxTime.value();
                LOG_INFO("DLSS-NR cost: {:.2f} ms total = {:.2f} ms model + {:.2f} ms ours ({:.0f}% ours)",
                         total, ngx, total - ngx, total > 0.0 ? 100.0 * (total - ngx) / total : 0.0);
            }
        }
    }
}
} // namespace

// ---------------------------------------------------------------------------------------------
// The A/B benchmark: the same scene with Neural Rendering off, as OptiScaler ships it (the model every
// frame, full size), with the user's settings and -- when asked -- with those settings run before the
// upscaler (pre-SR), one after the other and measured the same way. Each phase ends with a short
// capture: a picture of the frame and how much it flickers from one frame to the next. The result is a
// page beside OptiScaler, pictures included.
//
// Frame time is the interval between upscaler evaluates -- the frames the game actually renders. With
// frame generation the screen shows more than that, but generated frames cost nothing here and would
// only hide the difference being measured.
//
// No setting is written: each phase is a comparison override (see ActiveCompare), so the "your
// settings" phases run exactly what the user has, and cancelling leaves nothing behind.
// ---------------------------------------------------------------------------------------------
namespace
{
struct BenchState
{
    bool active = false;
    bool captures = true;
    std::vector<int> plan; // the phases to run, in order
    size_t step = 0;
    int phase = 0;
    bool capturing = false;
    LARGE_INTEGER phaseStart {};
    LARGE_INTEGER last {};
    std::vector<float> frames;
    double gpuSum = 0.0;
    unsigned int gpuCount = 0;

    DlssNr::BenchmarkResult results[DlssNr::kBenchmarkPhases];
    std::vector<float> series[DlssNr::kBenchmarkPhases];

    std::filesystem::path folder;
    std::string report;
    std::string settings;
    unsigned int renderWidth = 0;
    unsigned int renderHeight = 0;

    // Counters at the start of the phase: where the pass ran, and the edit cache's runs.
    unsigned long long passBefore0 = 0;
    unsigned long long passAfter0 = 0;
    unsigned long long refreshes0 = 0;
    unsigned long long cached0 = 0;
};

BenchState g_bench;

constexpr double kBenchWarmup = 3.0;  // seconds: model rebuilds, history settles
constexpr double kBenchMeasure = 8.0; // seconds measured per phase
constexpr unsigned int kBenchShotFrames = 10;

double Seconds(LARGE_INTEGER a, LARGE_INTEGER b)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return (double) (b.QuadPart - a.QuadPart) / (double) f.QuadPart;
}

int ComparisonFor(int phase)
{
    switch (phase)
    {
    case 0: return (int) DlssNr::CompareMode::Off;
    case 1: return (int) DlssNr::CompareMode::Vanilla;
    case 3: return kCompareOtherPlacement;
    default: return (int) DlssNr::CompareMode::Yours; // 2, and the style and pass phases 4 to 7
    }
}

// The other pass count the pass phase measures: 2 if yours run one, else 1.
int OtherPasses() { return Config::Instance()->DlssNrPasses.value_or_default() > 1 ? 1 : 2; }

std::string PictureName(int phase) { return std::format("mode{}.png", phase); }

// The names on the page, in French: the page is read by the person who plays, not by the code.
const char* PageName(int phase)
{
    switch (phase)
    {
    case 0: return "DLSS 5 d&eacute;sactiv&eacute;";
    case 1: return "DLSS 5 d'origine (OptiScaler)";
    case 2: return "DLSS 5 optimis&eacute; (tes r&eacute;glages)";
    case 3:
        return Config::Instance()->DlssNrPreSr.value_or_default() ? "DLSS 5 optimis&eacute;, apr&egrave;s l'upscaler"
                                                                   : "DLSS 5 optimis&eacute; + pre-SR";
    case 4: return "Style Default";
    case 5: return "Style Natural";
    case 6: return "Style Cin&eacute;matique";
    case 7: return OtherPasses() > 1 ? "Multi-pass : 2 passes" : "Multi-pass : 1 passe";
    default: return "?";
    }
}

const char* PageColour(int phase)
{
    switch (phase)
    {
    case 0: return "#8b949e";
    case 1: return "#f0883e";
    case 2: return "#3fb950";
    case 3: return "#58a6ff";
    case 4: return "#d2a8ff";
    case 5: return "#79c0ff";
    case 6: return "#ffa657";
    default: return "#f778ba";
    }
}

void BenchApplyPhase()
{
    g_bench.phase = g_bench.plan[g_bench.step];
    g_bench.capturing = false;
    g_benchCompare = ComparisonFor(g_bench.phase);
    g_benchStyle = (g_bench.phase >= 4 && g_bench.phase <= 6) ? g_bench.phase - 4 : -1;
    g_benchPasses = g_bench.phase == 7 ? OtherPasses() : -1;
    g_bench.frames.clear();
    g_bench.gpuSum = 0.0;
    g_bench.gpuCount = 0;
    g_bench.passBefore0 = g_passBefore;
    g_bench.passAfter0 = g_passAfter;
    g_bench.refreshes0 = g_cache != nullptr ? g_cache->GetStatus().refreshes : 0;
    g_bench.cached0 = g_cache != nullptr ? g_cache->GetStatus().cached : 0;
    QueryPerformanceCounter(&g_bench.phaseStart);
    g_bench.last = g_bench.phaseStart;
}

void BenchFinishPhase()
{
    auto& r = g_bench.results[g_bench.phase];
    r = {};

    if (g_bench.frames.size() >= 10)
    {
        std::vector<float> sorted = g_bench.frames;
        std::sort(sorted.begin(), sorted.end());
        double sum = 0.0;

        for (float f : sorted)
            sum += f;

        const double avg = sum / sorted.size();

        // 1% low: the frame rate of the slowest 1% of frames, the number that says whether it stutters.
        const size_t from = (size_t) (sorted.size() * 0.99);
        double slow = 0.0;

        for (size_t i = from; i < sorted.size(); ++i)
            slow += sorted[i];

        slow /= std::max<size_t>(1, sorted.size() - from);

        r.valid = true;
        r.fps = avg > 0.0 ? 1000.0 / avg : 0.0;
        r.low1 = slow > 0.0 ? 1000.0 / slow : 0.0;
        r.frameMs = avg;
        r.nrMs = g_bench.gpuCount > 0 ? g_bench.gpuSum / g_bench.gpuCount : 0.0;
        r.frames = (unsigned int) sorted.size();

        // Pacing, in the order the frames came: the step from each frame time to the next.
        std::vector<float> steps;
        steps.reserve(g_bench.frames.size());

        for (size_t i = 1; i < g_bench.frames.size(); ++i)
            steps.push_back(std::abs(g_bench.frames[i] - g_bench.frames[i - 1]));

        if (!steps.empty())
        {
            double stepSum = 0.0;

            for (float v : steps)
                stepSum += v;

            r.pacingMs = stepSum / steps.size();
            std::sort(steps.begin(), steps.end());
            r.pacingP99 = steps[std::min(steps.size() - 1, (size_t) (steps.size() * 0.99))];
        }
    }

    // Where the pass really ran, and whether pre-SR, asked for, fell back after the upscaler (the game
    // calls Ray Reconstruction, which has no image before its upscale to work on).
    {
        const unsigned long long before = g_passBefore - g_bench.passBefore0;
        const unsigned long long after = g_passAfter - g_bench.passAfter0;
        const Config& cfg = *Config::Instance();
        r.placement = (before == 0 && after == 0) || g_bench.phase == 0 ? 0 : (before >= after ? 2 : 1);
        r.preSrFellBack = r.placement == 1 && EffEnabled(cfg) && EffPreSr(cfg);

        if (g_cache != nullptr && EffCache(cfg) && g_bench.phase != 0)
        {
            const auto cs = g_cache->GetStatus();
            const unsigned long long runs = cs.refreshes - g_bench.refreshes0;
            const unsigned long long carried = cs.cached - g_bench.cached0;

            if (runs + carried > 0)
                r.modelShare = (float) runs / (float) (runs + carried);

            r.rejected = cs.lastRejected + cs.printRejected;
        }
    }

    g_bench.series[g_bench.phase] = g_bench.frames;

    if (g_bench.phase != 0 && g_nr.guideWidth != 0)
    {
        g_bench.renderWidth = g_nr.guideWidth;
        g_bench.renderHeight = g_nr.guideHeight;
    }

    LOG_INFO("DLSS-NR benchmark: {} -> {:.1f} fps, 1% low {:.1f}, frame {:.2f} ms, NR pass {:.2f} ms ({} frames), "
             "pacing {:.2f} ms (p99 {:.2f}), placement {}{}, model on {:.0f}% of frames{}",
             DlssNr::BenchmarkPhaseName(g_bench.phase), r.fps, r.low1, r.frameMs, r.nrMs, r.frames, r.pacingMs,
             r.pacingP99, r.placement == 2 ? "before the upscaler" : r.placement == 1 ? "after the upscaler" : "none",
             r.preSrFellBack ? " (pre-SR fell back)" : "", r.modelShare < 0.0f ? 100.0f : 100.0f * r.modelShare,
             g_async.active ? std::format(", in the background ({:.2f} ms on our queue)", g_async.modelMs)
                            : std::string());
}

// The frame times of one phase as an SVG polyline, averaged down to at most `points` points.
std::string Polyline(const std::vector<float>& series, double maxMs, double width, double height, size_t points)
{
    if (series.empty() || maxMs <= 0.0)
        return {};

    const size_t n = std::min(points, series.size());
    std::string out;

    for (size_t i = 0; i < n; ++i)
    {
        const size_t a = i * series.size() / n;
        const size_t b = std::max(a + 1, (i + 1) * series.size() / n);
        double sum = 0.0;

        for (size_t k = a; k < b; ++k)
            sum += series[k];

        const double v = sum / (double) (b - a);
        const double x = n > 1 ? width * (double) i / (double) (n - 1) : 0.0;
        const double y = height - std::min(v / maxMs, 1.0) * height;
        out += std::format("{:.1f},{:.1f} ", x, y);
    }

    return out;
}

void WriteReport()
{
    const auto& vanilla = g_bench.results[1];
    const auto& yours = g_bench.results[2];

    std::time_t t = std::time(nullptr);
    std::tm local {};
    localtime_s(&local, &t);
    char when[64];
    std::strftime(when, sizeof(when), "%d/%m/%Y %H:%M", &local);

    unsigned int outW = 0, outH = 0;

    for (int p : g_bench.plan)
    {
        if (g_bench.results[p].shotWidth != 0)
        {
            outW = g_bench.results[p].shotWidth;
            outH = g_bench.results[p].shotHeight;
            break;
        }
    }

    std::string game = Util::ExePath().filename().string();
    std::string h;
    h.reserve(64 * 1024);

    h += "<!doctype html><html lang=\"fr\"><head><meta charset=\"utf-8\">"
         "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
         "<title>Benchmark DLSS 5</title><style>"
         ":root{--bg:#0d1117;--card:#161b22;--line:#30363d;--text:#e6edf3;--dim:#8b949e;--good:#3fb950;--bad:#f85149}"
         "@media (prefers-color-scheme: light){:root{--bg:#f6f8fa;--card:#fff;--line:#d0d7de;--text:#1f2328;--dim:#59636e}}"
         "*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--text);"
         "font:15px/1.5 system-ui,-apple-system,'Segoe UI',sans-serif}"
         "main{max-width:1180px;margin:0 auto;padding:28px 16px 60px}"
         "h1{font-size:26px;margin:0 0 4px}h2{font-size:18px;margin:34px 0 12px}"
         ".dim{color:var(--dim)}.card{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:16px}"
         ".hero{display:grid;grid-template-columns:repeat(auto-fit,minmax(220px,1fr));gap:12px;margin-top:20px}"
         ".big{font-size:34px;font-weight:700;line-height:1.1}.good{color:var(--good)}.bad{color:var(--bad)}"
         "table{width:100%;border-collapse:collapse;font-variant-numeric:tabular-nums}"
         "th,td{padding:9px 10px;border-bottom:1px solid var(--line);text-align:right;white-space:nowrap}"
         "th:first-child,td:first-child{text-align:left}th{color:var(--dim);font-weight:600;font-size:13px}"
         ".scroll{overflow-x:auto}.bar{height:22px;border-radius:5px;min-width:2px}"
         ".bars div.row{display:grid;grid-template-columns:260px 1fr 70px;gap:10px;align-items:center;margin:8px 0}"
         ".shots{display:grid;grid-template-columns:repeat(auto-fit,minmax(340px,1fr));gap:14px}"
         ".shots img{width:100%;border-radius:8px;display:block;border:1px solid var(--line)}"
         ".dot{display:inline-block;width:10px;height:10px;border-radius:50%;margin-right:7px}"
         "svg{width:100%;height:auto;display:block}.note{border-left:3px solid #58a6ff;padding:10px 14px;margin-top:16px}"
         "@media (max-width:640px){.bars div.row{grid-template-columns:1fr 60px}.bars div.row>span:first-child{grid-column:1/-1}}"
         "</style></head><body><main>";

    h += std::format("<h1>Benchmark DLSS 5</h1><div class=\"dim\">{} &middot; {}", game, when);

    if (outW != 0)
        h += std::format(" &middot; sortie {}x{}", outW, outH);

    if (g_bench.renderWidth != 0)
        h += std::format(" &middot; rendu {}x{}", g_bench.renderWidth, g_bench.renderHeight);

    h += "</div>";

    // The answer first.
    h += "<div class=\"hero\">";

    for (int p : g_bench.plan)
    {
        const auto& r = g_bench.results[p];

        if (!r.valid)
            continue;

        std::string delta;

        if (p != 1 && vanilla.valid && vanilla.fps > 0.0)
        {
            const double pct = 100.0 * (r.fps / vanilla.fps - 1.0);
            delta = std::format("<div class=\"{}\">{:+.0f}% vs d'origine</div>", pct >= 0.0 ? "good" : "bad", pct);
        }
        else if (p == 1)
        {
            delta = "<div class=\"dim\">r&eacute;f&eacute;rence</div>";
        }

        h += std::format("<div class=\"card\"><div class=\"dim\"><span class=\"dot\" style=\"background:{}\"></span>{}</div>"
                         "<div class=\"big\">{:.1f} <span class=\"dim\" style=\"font-size:16px\">FPS</span></div>{}</div>",
                         PageColour(p), PageName(p), r.fps, delta);
    }

    h += "</div>";

    h += "<div class=\"card note\"><b>Pourquoi le compteur du jeu ne montre pas toujours la diff&eacute;rence&nbsp;:</b> "
         "ces chiffres sont les images que le jeu <i>calcule</i>. Avec la g&eacute;n&eacute;ration d'images (MFG x2 &agrave; x6), "
         "le compteur affich&eacute; multiplie ce nombre puis plafonne &agrave; la fr&eacute;quence de l'&eacute;cran "
         "(Reflex / V-Sync). Exemple en x6 sur un &eacute;cran 240&nbsp;Hz&nbsp;: 31&nbsp;FPS de base donnent 186, 48 en "
         "donneraient 288 mais l'&eacute;cran coupe vers 225&nbsp;: les deux semblent proches alors que l'un calcule 55% "
         "d'images r&eacute;elles en plus. Le gain se voit dans la latence, la fluidit&eacute; de base et le ghosting "
         "du MFG (moins d'images invent&eacute;es entre deux vraies). Pour le voir en jeu&nbsp;: la touche de comparaison "
         "(F6 par d&eacute;faut) bascule optimis&eacute; / d'origine / d&eacute;sactiv&eacute; et affiche ces FPS "
         "r&eacute;els.</div>";

    // The numbers.
    h += "<h2>Mesures</h2><div class=\"card scroll\"><table><tr><th>Mode</th><th>FPS</th><th>1% low</th>"
         "<th>Temps d'image</th><th>Co&ucirc;t DLSS 5</th><th>vs d'origine</th><th>Scintillement moyen</th>"
         "<th>Scintillement p90</th><th>R&eacute;gularit&eacute;</th><th>Mod&egrave;le</th><th>Placement</th></tr>";

    for (int p : g_bench.plan)
    {
        const auto& r = g_bench.results[p];

        if (!r.valid)
            continue;

        std::string versus = "&mdash;";

        if (p != 1 && vanilla.valid && vanilla.fps > 0.0)
        {
            const double pct = 100.0 * (r.fps / vanilla.fps - 1.0);
            versus = std::format("<span class=\"{}\">{:+.0f}%</span>", pct >= 0.0 ? "good" : "bad", pct);
        }

        const std::string model = p == 0 ? std::string("&mdash;")
                                  : r.modelShare < 0.0f ? std::string("100%")
                                                        : std::format("{:.0f}%", 100.0f * r.modelShare);
        const std::string placement = r.placement == 2   ? std::string("avant l'upscaler")
                                      : r.placement == 1 ? std::string(r.preSrFellBack ? "apr&egrave;s (repli)"
                                                                                       : "apr&egrave;s l'upscaler")
                                                         : std::string("&mdash;");

        h += std::format("<tr><td><span class=\"dot\" style=\"background:{}\"></span>{}</td><td><b>{:.1f}</b></td>"
                         "<td>{:.1f}</td><td>{:.2f} ms</td><td>{}</td><td>{}</td><td>{}</td><td>{}</td>"
                         "<td>{:.2f} ms</td><td>{}</td><td>{}</td></tr>",
                         PageColour(p), PageName(p), r.fps, r.low1, r.frameMs,
                         p == 0 ? std::string("&mdash;") : std::format("{:.2f} ms", r.nrMs), versus,
                         r.flickerValid ? std::format("{:.2f}%", r.flickerMean) : std::string("&mdash;"),
                         r.flickerValid ? std::format("{:.2f}%", r.flickerP95) : std::string("&mdash;"), r.pacingMs,
                         model, placement);
    }

    bool fellBack = false;

    for (int p : g_bench.plan)
        fellBack = fellBack || (g_bench.results[p].valid && g_bench.results[p].preSrFellBack);

    h += "</table></div><p class=\"dim\">FPS et 1% low&nbsp;: images calcul&eacute;es par le jeu pendant 8&nbsp;s apr&egrave;s "
         "3&nbsp;s de stabilisation, sans la g&eacute;n&eacute;ration d'images. Co&ucirc;t DLSS 5&nbsp;: la passe enti&egrave;re "
         "sur le GPU, en moyenne. Scintillement&nbsp;: variation de luminosit&eacute; d'une image &agrave; la suivante sur 10 "
         "images cons&eacute;cutives, cam&eacute;ra immobile, sans les 5% de pixels qui bougent le plus (objets anim&eacute;s, "
         "particules)&nbsp;; plus bas = plus stable, le mode d&eacute;sactiv&eacute; donne le bruit propre au jeu. "
         "R&eacute;gularit&eacute;&nbsp;: de combien le temps d'image change en moyenne d'une image &agrave; la suivante "
         "(un mod&egrave;le lanc&eacute; une image sur deux se voit ici, pas dans la moyenne)&nbsp;; plus bas = plus "
         "fluide. Mod&egrave;le&nbsp;: part des images o&ugrave; le mod&egrave;le a vraiment tourn&eacute;. "
         "Placement&nbsp;: o&ugrave; la passe a r&eacute;ellement tourn&eacute;.</p>";

    if (fellBack)
        h += "<div class=\"card note\"><b>Pre-SR en repli&nbsp;:</b> le pre-SR &eacute;tait demand&eacute; mais le jeu "
             "n'appelle pas DLSS Super Resolution (Ray Reconstruction activ&eacute;, le plus souvent)&nbsp;: la passe a "
             "tourn&eacute; apr&egrave;s l'upscaler. Pour mesurer le pre-SR, d&eacute;sactive Ray Reconstruction dans le "
             "jeu.</div>";

    // Bars.
    double best = 0.0;

    for (int p : g_bench.plan)
        best = std::max(best, g_bench.results[p].fps);

    h += "<h2>Images calcul&eacute;es par seconde</h2><div class=\"card bars\">";

    for (int p : g_bench.plan)
    {
        const auto& r = g_bench.results[p];

        if (!r.valid || best <= 0.0)
            continue;

        h += std::format("<div class=\"row\"><span>{}</span><div class=\"bar\" style=\"width:{:.1f}%;background:{}\"></div>"
                         "<span><b>{:.1f}</b></span></div>",
                         PageName(p), 100.0 * r.fps / best, PageColour(p), r.fps);
    }

    h += "</div>";

    // Frame times.
    std::vector<float> all;

    for (int p : g_bench.plan)
        all.insert(all.end(), g_bench.series[p].begin(), g_bench.series[p].end());

    if (!all.empty())
    {
        std::sort(all.begin(), all.end());
        const double top = std::max(10.0, std::ceil(all[(size_t) (all.size() * 0.995)] * 1.15 / 5.0) * 5.0);
        const double W = 1000.0, H = 260.0;

        h += "<h2>Temps de chaque image (plus bas = plus rapide, plus plat = plus r&eacute;gulier)</h2><div class=\"card\">";
        h += std::format("<svg viewBox=\"-40 -10 {} {}\" role=\"img\" aria-label=\"temps d'image\">", W + 50, H + 34);

        for (int g = 0; g <= 4; ++g)
        {
            const double y = H * g / 4.0;
            h += std::format("<line x1=\"0\" x2=\"{}\" y1=\"{:.1f}\" y2=\"{:.1f}\" stroke=\"currentColor\" opacity=\"0.12\"/>"
                             "<text x=\"-6\" y=\"{:.1f}\" font-size=\"12\" text-anchor=\"end\" fill=\"currentColor\" "
                             "opacity=\"0.6\">{:.0f} ms</text>",
                             W, y, y, y + 4, top * (1.0 - g / 4.0));
        }

        for (int p : g_bench.plan)
        {
            const std::string pts = Polyline(g_bench.series[p], top, W, H, 400);

            if (!pts.empty())
                h += std::format("<polyline fill=\"none\" stroke=\"{}\" stroke-width=\"2\" points=\"{}\"/>", PageColour(p), pts);
        }

        h += std::format("<text x=\"{}\" y=\"{}\" font-size=\"12\" text-anchor=\"end\" fill=\"currentColor\" opacity=\"0.6\">"
                         "8 secondes de mesure par mode</text></svg></div>",
                         W, H + 26);
    }

    // Pictures.
    bool anyPicture = false;

    for (int p : g_bench.plan)
        anyPicture = anyPicture || g_bench.results[p].picture;

    if (anyPicture)
    {
        h += "<h2>Captures (m&ecirc;me sc&egrave;ne, apr&egrave;s chaque mesure)</h2><div class=\"shots\">";

        for (int p : g_bench.plan)
        {
            const auto& r = g_bench.results[p];

            if (!r.picture)
                continue;

            const std::string file = PictureName(p);
            h += std::format("<figure class=\"card\" style=\"margin:0\"><a href=\"{0}\" target=\"_blank\"><img src=\"{0}\" "
                             "alt=\"{1}\" loading=\"lazy\"></a><figcaption style=\"margin-top:8px\"><span class=\"dot\" "
                             "style=\"background:{2}\"></span><b>{1}</b> &middot; {3:.1f} FPS</figcaption></figure>",
                             file, PageName(p), PageColour(p), r.fps);
        }

        h += "</div><p class=\"dim\">Image de sortie de l'upscaler apr&egrave;s DLSS&nbsp;5, avant l'interface, "
             "d&eacute;velopp&eacute;e avec la m&ecirc;me exposition pour tous les modes (les couleurs peuvent diff&eacute;rer "
             "un peu du rendu final du jeu). Clique pour la taille r&eacute;elle.</p>";
    }

    if (!g_bench.settings.empty())
        h += std::format("<h2>R&eacute;glages test&eacute;s</h2><div class=\"card dim\">{}</div>", g_bench.settings);

    if (vanilla.valid && yours.valid)
        h += std::format("<p class=\"dim\" style=\"margin-top:30px\">En r&eacute;sum&eacute;&nbsp;: {:.1f} &rarr; {:.1f} FPS "
                         "calcul&eacute;s ({:+.0f}%), co&ucirc;t de DLSS&nbsp;5 {:.1f} &rarr; {:.1f} ms par image.</p>",
                         vanilla.fps, yours.fps, 100.0 * (yours.fps / vanilla.fps - 1.0), vanilla.nrMs, yours.nrMs);

    h += "</main></body></html>";

    std::error_code ec;
    std::filesystem::create_directories(g_bench.folder, ec);
    const auto page = g_bench.folder / "rapport.html";
    FILE* f = _wfopen(page.wstring().c_str(), L"wb");

    if (f != nullptr)
    {
        fwrite(h.data(), 1, h.size(), f);
        fclose(f);
        g_bench.report = page.string();

        // And a fixed name for the latest one, beside OptiScaler.
        const auto latest = Util::DllPath().remove_filename() / "dlssnr-benchmark.html";
        const std::string rel = std::filesystem::relative(page, latest.parent_path(), ec).generic_string();
        FILE* l = _wfopen(latest.wstring().c_str(), L"wb");

        if (l != nullptr)
        {
            const std::string redirect = std::format(
                "<!doctype html><meta charset=\"utf-8\"><meta http-equiv=\"refresh\" content=\"0; url={0}\">"
                "<title>Benchmark DLSS 5</title><a href=\"{0}\">Dernier rapport</a>",
                rel.empty() ? page.generic_string() : rel);
            fwrite(redirect.data(), 1, redirect.size(), l);
            fclose(l);
        }

        LOG_INFO("DLSS-NR benchmark report written to {}", g_bench.report);
    }
}

void BenchEnd()
{
    g_benchCompare = -1;
    g_benchStyle = -1;
    g_benchPasses = -1;
    g_bench.active = false;
    g_bench.capturing = false;

    // A copy on disk, so a result can be compared with the next build's.
    const auto path = Util::DllPath().remove_filename() / "dlssnr-benchmark.txt";
    FILE* f = _wfopen(path.wstring().c_str(), L"a");

    if (f != nullptr)
    {
        fprintf(f, "--- DLSS-NR benchmark (rendered frames, frame generation excluded)\n");

        for (int p : g_bench.plan)
        {
            const auto& r = g_bench.results[p];

            if (r.valid)
                fprintf(f, "%-44s %7.1f fps  1%% low %7.1f  frame %6.2f ms  NR pass %6.2f ms  flicker %5.2f%%\n",
                        DlssNr::BenchmarkPhaseName(p), r.fps, r.low1, r.frameMs, r.nrMs,
                        r.flickerValid ? r.flickerMean : 0.0f);
        }

        fclose(f);
    }

    WriteReport();
}

void BenchAdvance()
{
    if (++g_bench.step >= g_bench.plan.size())
    {
        BenchEnd();
        return;
    }

    BenchApplyPhase();
}

void BenchTick()
{
    if (!g_bench.active)
        return;

    // The capture after a phase: wait for it, picture written and all, before the next phase starts.
    if (g_bench.capturing)
    {
        if (DlssNrShot::Busy())
            return;

        const auto shot = DlssNrShot::Get(g_bench.phase);
        auto& r = g_bench.results[g_bench.phase];
        r.flickerValid = shot.valid;
        r.flickerMean = shot.flickerMean;
        r.flickerP95 = shot.flickerP95;
        r.picture = shot.picture;
        r.shotWidth = shot.width;
        r.shotHeight = shot.height;
        BenchAdvance();
        return;
    }

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    const double sincePhase = Seconds(g_bench.phaseStart, now);
    const double frameMs = Seconds(g_bench.last, now) * 1000.0;
    g_bench.last = now;

    if (sincePhase > kBenchWarmup && frameMs > 0.0 && frameMs < 1000.0)
    {
        g_bench.frames.push_back((float) frameMs);

        if (g_bench.phase != 0 && g_lastGpuTime.has_value())
        {
            g_bench.gpuSum += g_lastGpuTime.value();
            g_bench.gpuCount++;
        }
    }

    if (sincePhase >= kBenchWarmup + kBenchMeasure)
    {
        BenchFinishPhase();

        if (g_bench.captures)
        {
            DlssNrShot::Request(g_bench.phase, kBenchShotFrames, g_bench.folder / PictureName(g_bench.phase));
            g_bench.capturing = true;
            return;
        }

        BenchAdvance();
    }
}

// The frames the game renders per second, for the line on screen: a ring of recent frame times.
struct LiveState
{
    LARGE_INTEGER last {};
    float ring[120] = {};
    unsigned int count = 0;
    unsigned int head = 0;
    LARGE_INTEGER lastSwitch {};
};

LiveState g_live;

void LiveTick()
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    if (g_live.last.QuadPart != 0)
    {
        const double ms = Seconds(g_live.last, now) * 1000.0;

        if (ms > 0.0 && ms < 500.0)
        {
            g_live.ring[g_live.head] = (float) ms;
            g_live.head = (g_live.head + 1) % 120;
            g_live.count = std::min(g_live.count + 1, 120u);
        }
    }

    g_live.last = now;
}
} // namespace

namespace DlssNr
{
const char* BenchmarkPhaseName(int phase)
{
    switch (phase)
    {
    case 0: return "Neural Rendering off";
    case 1: return "DLSS 5 as OptiScaler ships it";
    case 2: return "DLSS 5, your settings";
    case 3:
        return Config::Instance()->DlssNrPreSr.value_or_default() ? "DLSS 5, your settings, after the upscaler"
                                                                   : "DLSS 5, your settings, pre-SR";
    case 4: return "DLSS 5, your settings, style Default";
    case 5: return "DLSS 5, your settings, style Natural";
    case 6: return "DLSS 5, your settings, style Cinematic";
    case 7: return OtherPasses() > 1 ? "DLSS 5, your settings, 2 passes" : "DLSS 5, your settings, 1 pass";
    default: return "?";
    }
}

void StartBenchmark(bool includeOff, bool includeOtherPlacement, bool captures, bool includeStyles,
                    bool includePasses)
{
    if (g_bench.active)
        return;

    const Config& cfg = *Config::Instance();

    for (auto& r : g_bench.results)
        r = {};

    for (auto& s : g_bench.series)
        s.clear();

    g_bench.plan.clear();

    if (includeOff)
        g_bench.plan.push_back(0);

    g_bench.plan.push_back(1);
    g_bench.plan.push_back(2);

    // The same settings at the other placement: before the upscaler if yours run after it, and after
    // it if yours run before -- so the page always shows what the placement is worth.
    if (includeOtherPlacement)
        g_bench.plan.push_back(3);

    // The three looks of the model, on your settings: each rebuilds the model, which the warm-up covers.
    if (includeStyles)
    {
        g_bench.plan.push_back(4);
        g_bench.plan.push_back(5);
        g_bench.plan.push_back(6);
    }

    if (includePasses)
        g_bench.plan.push_back(7);

    std::time_t t = std::time(nullptr);
    std::tm local {};
    localtime_s(&local, &t);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", &local);

    g_bench.folder = Util::DllPath().remove_filename() / "dlssnr-benchmark" / stamp;
    g_bench.report.clear();
    g_bench.captures = captures;
    g_bench.renderWidth = g_bench.renderHeight = 0;

    // What "your settings" is, written on the page so a result says what it measured.
    static const char* kStyleNames[] = { "Default", "Natural", "Cin&eacute;matique" };
    g_bench.settings = std::format(
        "Style {} &middot; {} passe(s) &middot; mod&egrave;le {:.0f}%{} &middot; {} &middot; cache {} &middot; point blanc {}",
        kStyleNames[std::min(cfg.DlssNrStyle.value_or_default(), 2u)], std::clamp(cfg.DlssNrPasses.value_or_default(), 1u, (unsigned int) kMaxPasses),
        cfg.DlssNrWorkingScale.value_or_default() * 100.0f,
        cfg.DlssNrJbuUpsample.value_or_default() ? " + agrandissement guid&eacute;" : "",
        cfg.DlssNrPreSr.value_or_default() ? "avant l'upscaler (pre-SR)" : "apr&egrave;s l'upscaler",
        cfg.DlssNrCacheEnabled.value_or_default()
            ? std::format("1 image sur {}{}{}", cfg.DlssNrCacheInterval.value_or_default(),
                          cfg.DlssNrCacheAdaptive.value_or_default() ? ", adaptatif" : "",
                          cfg.DlssNrCacheCrossfade.value_or_default() ? ", transitions douces" : "")
            : std::string("d&eacute;sactiv&eacute; (mod&egrave;le &agrave; chaque image)"),
        cfg.DlssNrWhitePointSource.value_or_default() == 3 ? "automatique" : "manuel");

    DlssNrShot::Reset();

    g_bench.step = 0;
    g_bench.active = true;
    BenchApplyPhase();
    LOG_INFO("DLSS-NR benchmark started ({} phases, captures {})", g_bench.plan.size(), captures ? "on" : "off");
}

void CancelBenchmark()
{
    g_benchCompare = -1;
    g_benchStyle = -1;
    g_benchPasses = -1;
    g_bench.active = false;
    g_bench.capturing = false;
}

BenchmarkStatus GetBenchmarkStatus()
{
    BenchmarkStatus s {};
    s.active = g_bench.active;
    s.phase = g_bench.phase;
    s.capturing = g_bench.capturing;
    s.step = (int) g_bench.step;
    s.steps = (int) g_bench.plan.size();

    if (g_bench.active && !g_bench.capturing)
    {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        const double total = kBenchWarmup + kBenchMeasure;
        s.phaseProgress = (float) std::clamp(Seconds(g_bench.phaseStart, now) / total, 0.0, 1.0);
        s.warmingUp = Seconds(g_bench.phaseStart, now) < kBenchWarmup;
    }

    for (int p = 0; p < kBenchmarkPhases; ++p)
        s.results[p] = g_bench.results[p];

    s.report = g_bench.report;
    return s;
}

static void SmoothSay(const std::string& text)
{
    std::lock_guard<std::mutex> lock(g_smoothMutex);
    g_smoothSaid = text;
    g_smoothSaidAt = SmoothClock();
}

void StartSmooth(double delay, double minutes, const std::string& notes)
{
    if (g_smoothState != SmoothState::Idle)
        return;

    {
        std::lock_guard<std::mutex> lock(g_smoothMutex);
        g_smoothNotes = notes;
        g_smoothSaid.clear();
        g_smoothAt = SmoothClock() + delay;
        g_smoothSeconds = std::clamp(minutes, 0.5, 30.0) * 60.0;
    }

    g_smoothState = SmoothState::Waiting;
}

// Asked again while it runs: it ends there, with what it has.
void StopSmooth()
{
    if (g_smoothState == SmoothState::Waiting)
        g_smoothState = SmoothState::Idle;
    else if (g_smoothState == SmoothState::Running)
        g_smoothSeconds = 0.0;
}

bool SmoothRunning() { return g_smoothState == SmoothState::Running || g_smoothState == SmoothState::Waiting; }

SmoothStatus GetSmoothStatus()
{
    std::lock_guard<std::mutex> lock(g_smoothMutex);
    SmoothStatus s {};
    const auto state = g_smoothState.load();
    const double now = SmoothClock();
    s.waiting = state == SmoothState::Waiting;
    s.running = state == SmoothState::Running;
    s.writing = state == SmoothState::Writing;
    s.seconds = s.waiting ? std::max(0.0, g_smoothAt - now) : s.running ? std::max(0.0, g_smoothAt + g_smoothSeconds - now) : 0.0;
    s.justStarted = s.running && now - g_smoothAt < 3.0;
    s.justSaid = !g_smoothSaid.empty() && now - g_smoothSaidAt < 6.0;
    s.said = g_smoothSaid;
    s.text = g_smoothText;
    return s;
}

// A frame handed to the screen, on whatever thread does it.
// The one that is handed over right now, by this thread: when, and whether it waits for a refresh.
thread_local double g_handedAt = 0.0;
thread_local bool g_handedSynced = false;

void SmoothShown(const void* swapChain, bool synced)
{
    if (g_smoothState != SmoothState::Running)
        return;

    g_handedAt = SmoothClock(), g_handedSynced = synced;
    g_smooth.Shown(g_handedAt - g_smoothAt, swapChain, synced);
}

// The first refresh of the screen after that moment, by its number. 0: Windows does not say.
static uint32_t RefreshAfter(double at)
{
    using Timing = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);
    static const auto timing = []
    {
        const HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return dwm == nullptr ? nullptr : (Timing) GetProcAddress(dwm, "DwmGetCompositionTimingInfo");
    }();
    static const double ticks = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return (double) f.QuadPart; }();
    DWM_TIMING_INFO info {};
    info.cbSize = sizeof(info);

    if (timing == nullptr || timing(nullptr, &info) != S_OK || info.qpcRefreshPeriod == 0 || info.qpcVBlank == 0)
        return 0;

    const double period = (double) info.qpcRefreshPeriod / ticks, blank = (double) info.qpcVBlank / ticks;
    return period > 0.002 && period < 0.1 ? (uint32_t) ((long long) info.cRefresh + (long long) std::floor((at - blank) / period) + 1) : 0;
}

void SmoothScreen(IDXGISwapChain* swapChain)
{
    if (g_smoothState != SmoothState::Running || swapChain == nullptr)
        return;

    if (DXGI_FRAME_STATISTICS stats {}; swapChain->GetFrameStatistics(&stats) == S_OK && stats.SyncQPCTime.QuadPart != 0)
        g_smooth.Screen(SmoothClock() - g_smoothAt, swapChain, stats.PresentCount, stats.PresentRefreshCount);
    else if (g_handedSynced)
        if (const uint32_t next = RefreshAfter(g_handedAt); next > 1)
            g_smooth.Reckon(g_handedAt - g_smoothAt, swapChain, next);
}

static void SmoothWrite()
{
    // A frame may still be on its way to the screen, on another thread.
    Sleep(300);
    std::string said = "Smoothness: could not be written";

    try
    {
        std::string notes;
        {
            std::lock_guard<std::mutex> lock(g_smoothMutex);
            notes = g_smoothNotes;
        }

        const std::string text = "Smoothness report\n" + g_smooth.Report() + "\n" + notes;
        const auto folder = Util::DllPath().remove_filename() / "dlssnr-recordings";
        std::error_code error;
        std::filesystem::create_directories(folder, error);
        int n = 1;

        while (n < 999 && std::filesystem::exists(folder / std::format("smoothness-{:02}.txt", n), error))
            ++n;

        std::ofstream(folder / std::format("smoothness-{:02}.txt", n)) << text;
        std::ofstream(folder / std::format("smoothness-{:02}.csv", n)) << g_smooth.Table();
        said = std::format("Smoothness: saved as smoothness-{:02}", n);
        std::lock_guard<std::mutex> lock(g_smoothMutex);
        g_smoothText = text;
    }
    catch (...)
    {
    }

    SmoothSay(said);
    MessageBeep(MB_ICONASTERISK);
    g_smoothState = SmoothState::Idle;
}

// The game's render thread, at the start of every frame's upscaling, DLSS 5 on or off.
void SmoothFrame()
{
    static double last = 0.0;
    static ULONGLONG readBefore = 0;
    static float paceBefore = -1.0f;
    const double now = SmoothClock();
    const double since = now - last;

    // Some games upscale twice for one frame.
    if (since < 0.002)
        return;

    last = now;
    const double ours = std::exchange(g_ourMs, 0.0);

    // Eight milliseconds is a stutter by itself where the graphics card is busy.
    static double saidHeld = -10.0;

    if (ours > 8.0 && now - saidHeld > 1.0)
    {
        saidHeld = now;
        LOG_INFO("DLSS-NR: our own code held a frame of {:.0f} ms for {:.1f} ms: {:.1f} of them in \"{}\", at work for {:.0f}% of that; {} frames after a new start, {} after "
                 "another Speed, video memory {:.2f} of {:.2f} GB given",
                 since * 1000.0, ours, g_ourParts.ms, g_ourParts.longest != nullptr ? g_ourParts.longest : "?", g_ourParts.worked * 100.0, g_frames - g_ourReset, g_frames - g_ourPaced, g_memoryRead.taken,
                 g_memoryRead.given);
    }

    // What another size did to the frames around it: said in the log, as nobody can tell two hundredths of a second from none by eye.
    static double usual = 0.0, longest = 0.0, oursMost = 0.0;
    static std::string oursIn;

    if (const int left = g_resizeWatch.load(); left > 0)
    {
        longest = std::max(longest, since * 1000.0);

        if (ours > oursMost)
            oursMost = ours, oursIn = std::format("{:.1f} of them in \"{}\"", g_ourParts.ms, g_ourParts.longest != nullptr ? g_ourParts.longest : "?");

        if (g_resizeWatch.fetch_sub(1) == 1)
        {
            LOG_INFO("DLSS-NR: another size of the model: the longest of the 12 frames since took {:.1f} ms, {:.1f} before; our own code {:.1f} ms at most, {}", longest, usual,
                     oursMost, oursIn);
            longest = oursMost = 0.0;
        }
    }
    else
        usual += (std::min(since * 1000.0, 200.0) - usual) * 0.05;

    g_ourParts.Forget();

    const auto state = g_smoothState.load();

    if (state == SmoothState::Waiting && now >= g_smoothAt)
    {
        g_smooth.Start(g_smoothSeconds);
        g_smoothAt = now;
        readBefore = 0;
        paceBefore = -1.0f;
        g_smoothBuilt = false;
        g_smoothState = SmoothState::Running;
        MessageBeep(MB_OK);
        return;
    }

    if (state != SmoothState::Running)
        return;

    const Config& cfg = *Config::Instance();
    const bool on = EffEnabled(cfg);
    Smoothness::Frame f {};
    f.at = now - g_smoothAt;
    f.ms = (float) (since * 1000.0);
    f.ours = (float) ours;
    f.gpu = on && g_lastGpuTime.has_value() ? (float) g_lastGpuTime.value() : 0.0f;
    f.speed = on && g_cache != nullptr ? g_cache->Speed() : 0.0f;
    f.pace = !on ? 0.0f : EffCache(cfg) ? cfg.DlssNrPace.value_or_default() : 1.0f;
    f.kind = !on ? 0 : g_frameKind == 0 ? 1 : (uint8_t) g_frameKind;

    if (on && g_frameKind == 3)
        f.kind = 1;

    IO_COUNTERS io {};

    if (GetProcessIoCounters(GetCurrentProcess(), &io))
    {
        f.readMb = readBefore != 0 ? (float) ((double) (io.ReadTransferCount - readBefore) / 1048576.0) : 0.0f;
        readBefore = io.ReadTransferCount;
    }

    const auto side = SideReader::Get();
    f.load = (float) side.load;
    f.video = (float) side.memory.usedGb;
    f.flags = (uint16_t) ((MenuOverlayBase::IsVisible() ? Smoothness::Menu : 0) |
                          (g_smoothBuilt.exchange(false) ? Smoothness::Built : 0) |
                          (paceBefore >= 0.0f && paceBefore != f.pace ? Smoothness::Paced : 0) |
                          (side.memory.Full() ? Smoothness::VideoFull : 0) | (g_cacheHeld ? Smoothness::Held : 0));
    paceBefore = f.pace;

    if (!g_smooth.Add(f) || f.at >= g_smoothSeconds)
    {
        g_smooth.Stop();
        // The settings as they are now, at work: at the start the menu was open.
        const std::string notes = ReportNow();
        {
            std::lock_guard<std::mutex> lock(g_smoothMutex);
            g_smoothNotes = notes;
        }

        g_smoothState = SmoothState::Writing;
        std::thread(SmoothWrite).detach();
    }
}

CompareMode GetCompareMode() { return (CompareMode) g_userCompare; }

void SetWanted(double drawn) { g_wantedFps = drawn; }

DlssNrGains::Gains GetGains()
{
    const Config& cfg = *Config::Instance();
    DlssNrGains::Now n;
    std::lock_guard<std::mutex> lock(g_autoMutex);

    if (g_nr.feature == nullptr || g_nr.failed || g_cacheHeld || g_measuring || EffPreSr(cfg) || ActiveCompare() != 0 || g_costMean <= 0.0)
        return {};

    n.carried = g_costCached;
    n.count = (int) EffPasses(cfg);
    n.pace = cfg.DlssNrCacheEnabled.value_or_default() ? std::max((int) std::lround(cfg.DlssNrPace.value_or_default()), 1) : 1;
    // On every frame there is none without them to tell them from.
    n.passes = n.pace > 1 ? PassesCost(cfg) : g_costMean.load();
    n.full = FullPicture();
    n.work = g_nr.shape.work, n.model = g_nr.shape.model;

    if (g_nr.firstWasSmall)
        n.first = { g_nr.firstSmallSize[0], g_nr.firstSmallSize[1] };

    n.small_ = g_small.part;
    n.could = DlssNrSmall_Dx12::PartFor(cfg.DlssNrWorkingScale.value_or_default());

    for (const auto& ms : DlssNrEffects::gpuClock.ms)
        n.ours += ms.load();

    return DlssNrGains::Work(n);
}

CostStatus GetCosts()
{
    std::lock_guard<std::mutex> lock(g_costMutex);
    CostStatus s;
    const double now = SmoothClock();
    s.valid = g_costNow.valid && now - g_costReadAt < 3.0;
    s.mean = g_costNow.mean;
    s.longest = g_costNow.longest;
    s.game = g_costGame;
    s.heavy = s.game < 0.0 ? s.game : g_costHeavy.Get(now, s.game);
    s.budget = DlssNrCosts::Budget(g_costFrame, DlssNr::SideReader::Get().refresh);
    s.even = g_meterRead.valid && g_meterRead.uneven == 0 && s.budget > 0.0 && g_meterRead.fps > 970.0 / s.budget;
    s.change = g_costChange;
    s.changeNew = now < g_costChangeAt + 8.0;
    s.looking = g_costWatch.Busy() && !g_measure.active;
    s.measuring = g_measure.active || g_cal.stage != CalStage::Off || g_labNow.stage != LabStage::Off;
    s.calibrating = g_cal.stage != CalStage::Off;
    s.chosen = g_calWords, s.verdict = g_calVerdict;
    s.calibrated = g_calDone, s.good = g_calGood;
    s.undo = g_calUndo.has_value();
    s.problem = g_calProblem;
    s.width = FullPicture().w, s.height = FullPicture().h;
    s.pictureChosen = g_pictureChosen;
    s.picture = g_picture, s.pictureReckoned = g_pictureReckoned, s.pictureNoise = g_pictureNoise;

    if (g_labNow.stage != LabStage::Off)
    {
        const auto& step = g_labNow.sizes[std::min(g_labNow.at, g_labNow.sizes.size() - 1)];
        s.step = (int) g_labNow.at + 1, s.steps = (int) (g_labNow.choose && g_labNow.combos.empty() ? kChoosePictures : g_labNow.sizes.size());
        s.doing = g_labNow.choose             ? std::string("the pictures to choose from")
                  : step.size == 0         ? std::string("the picture without DLSS 5")
                  : step.first < step.size ? std::format("DLSS 5 at {}%, first pass at {}%", step.size, step.first)
                                           : std::format("DLSS 5 at {}%", step.size);
    }
    else if (s.measuring)
    {
        if (g_measure.Steps() > 0)
            s.step = g_measure.At(), s.steps = g_measure.Steps(), s.doing = g_measure.Doing();

        // After the settings one by one: the pictures, then the choice.
        if (s.calibrating)
        {
            s.steps += 2;

            if (g_cal.stage == CalStage::Yours)
                s.step = 1, s.steps = 20, s.doing = "how smooth it is now";
            else if (g_cal.stage == CalStage::Looking)
                s.step = s.steps - 1, s.doing = "comparing the pictures";
            else if (g_cal.stage == CalStage::Checking)
                s.step = s.steps, s.doing = g_cal.relief ? "waiting for the GPU to come free" : "trying the choice";
            else if (g_cal.freeing)
                s.doing = "waiting for the GPU to come free";
        }
    }
    else
        s.pictureYours = g_measure.pictureYours, s.pictureSpread = g_measure.pictureSpread, s.rows = g_measure.rows, s.yours = g_measure.yours, s.advice = g_measureAdvice, s.share = g_shareVerdict;

    s.said = g_measureSaid;
    s.saidNew = now < g_measureSaidAt + 6.0;
    return s;
}

// Under g_costMutex. Yours are put aside. False: there is nothing to measure now.
static bool MeasureKeep(Config& cfg)
{
    if (g_measure.active || g_cal.stage != CalStage::Off || g_labNow.stage != LabStage::Off || g_benchCompare >= 0 || ActiveCompare() != 0 ||
        !EffEnabled(cfg) || !g_costNow.valid ||
        SmoothClock() - g_costReadAt > 3.0 || g_cacheHeld)
        return false;

    g_measureKept.emplace(MeasureCopy(cfg));
    return true;
}

bool Calibrating()
{
    std::lock_guard<std::mutex> lock(g_costMutex);
    return g_cal.stage != CalStage::Off || g_labNow.stage != LabStage::Off;
}

// What was chosen, in the game itself and as long as it is looked at: your own settings are kept meanwhile.
void ApplyLive(Config& cfg, const DlssNrChoose::Combo& c, int pace)
{
    DlssNrCalibrate::Set s;
    s.passes = c.passes, s.pace = pace, s.scale = c.size;
    s.first = c.passes > 1 && c.first < c.size ? 3 : 0;
    s.firstAt = s.first > 0 ? (int) std::lround(100.0 * c.first / c.size) : 0;
    s.cut = c.passes >= 2; // where there are frames enough for it: nothing is built anew from one Speed to the other
    CalApply(cfg, s);
}

void HeavyAnew()
{
    std::lock_guard<std::mutex> lock(g_costMutex);
    g_costHeavy.Clear();
}

bool LabLive(const DlssNrChoose::Combo& c, int pace)
{
    Config& cfg = *Config::Instance();
    std::lock_guard<std::mutex> lock(g_costMutex);

    if (g_labNow.stage != LabStage::Live)
    {
        g_labSaid.clear();

        if (!MeasureKeep(cfg))
        {
            g_labSaid = "Not now: DLSS 5 has to be running, and nothing else being measured.";
            return false;
        }

        g_labNow = {};
        g_labNow.sizes.assign(1, LabStep(c));
        g_labNow.stage = LabStage::Live;
        g_labNow.since = g_labNow.seen = SmoothClock();
        g_measuring = true;
        g_measureFilmStop = false;
        g_costWatch.Forget();
    }

    // Another one has to be built.
    if (const auto step = LabStep(c); step.passes != g_labNow.sizes[0].passes || step.size != g_labNow.sizes[0].size || step.first != g_labNow.sizes[0].first)
        g_labNow.sizes.assign(1, step), g_labNow.since = SmoothClock();

    LOG_INFO("DLSS 5 Lab: live, passes {}, last {}%, first {}%, Speed x{}", c.passes, c.size, c.first, pace);
    ApplyLive(cfg, c, pace);
    return true;
}

void EndLabLive()
{
    std::lock_guard<std::mutex> lock(g_costMutex);

    if (g_labNow.stage == LabStage::Live)
        MeasureEnd(*Config::Instance(), "");
}

bool StartLabChoose(int pace, double fps, bool thorough, const std::vector<DlssNrChoose::Combo>& only)
{
    Config& cfg = *Config::Instance();
    std::lock_guard<std::mutex> lock(g_costMutex);
    g_labSaid.clear();
    TheLab().Show(-1);
    g_labPlace = only.empty() ? 0 : 1;
    g_labCombos[g_labPlace].clear();

    if (EffPreSr(cfg))
    {
        g_labSaid = "Not possible while DLSS 5 runs before the upscaler.";
        return false;
    }

    if (g_costGame < 0.0 || !g_costNow.valid)
    {
        g_labSaid = "Not yet: how heavy the game is is not known. Close the menu, wait a few seconds and try again.";
        return false;
    }

    const int ranPace = CostTurn(cfg);
    DlssNrChoose::Combo ran;
    ran.passes = std::clamp((int) EffPasses(cfg), 1, 3);
    ran.size = ran.first = std::clamp((int) std::lround(cfg.DlssNrWorkingScale.value_or_default() * 100.0f), 25, 100);

    // Of the size of the others, and only where it has a frame of its own.
    if (ran.passes > 1 && cfg.DlssNrFirstPassSmall.value_or_default() && EffSpread(cfg) && EffShare(cfg) == 0 && ranPace >= ran.passes)
        ran.first = (int) std::lround(ran.size * (cfg.DlssNrFirstPassRatio.value_or_default() > 0.0f ? cfg.DlssNrFirstPassRatio.value_or_default()
                                                  : cfg.DlssNrFirstPassHalf.value_or_default()       ? 0.5f
                                                                                                     : 2.0f / 3.0f));

    // With Periphery a pass is cheaper than the ones that are measured here.
    const double ranMean = cfg.DlssNrPeriphery.value_or_default() ? -1.0 : g_costNow.mean;

    if (!MeasureKeep(cfg))
    {
        g_labSaid = "Not now: DLSS 5 has to be running, and nothing else being measured.";
        return false;
    }

    g_labAbout = {};
    g_labNow = {};
    g_labNow.choose = true;
    g_labNoFit = false;
    g_labNow.ran = ran, g_labNow.ranPace = ranPace, g_labNow.ranMean = ranMean;
    g_labNow.room.whole = 1000.0 / std::clamp(fps, 10.0, 500.0);
    g_labNow.thorough = thorough;
    g_labNow.passes = 1;
    g_labNow.combos = only;
    g_labNow.room.game = g_costHeavy.Get(SmoothClock(), g_costGame);
    g_labNow.room.frame = 1000.0 / std::clamp(fps, 10.0, 500.0) * std::clamp(cfg.DlssNrAutoMaxLoad.value_or_default() * 0.01, 0.5, 0.99);
    g_labNow.room.pace = std::clamp(pace, 1, DlssNrAuto::Controller::kMost);
    g_labNow.room.lighter = cfg.DlssNrLighter.value_or_default();

    if (only.empty())
        g_labNow.sizes = { { 100, 100, false, 1 }, { 50, 50, false, 1 } };
    else
        for (const auto& c : only)
            g_labNow.sizes.push_back(LabStep(c));

    g_labNow.since = g_labNow.stepSince = g_labNow.seen = SmoothClock();
    g_labNow.stage = LabStage::Moment;
    g_labAsked = true;
    g_measuring = true;
    g_measureFilmStop = false;
    g_costWatch.Forget();
    LOG_INFO("DLSS 5 Lab: to choose from, {}, {:.0f} frames a second, the game {:.1f} ms, {:.1f} now", only.empty() ? "everything that fits" : "the two that were left", fps, g_labNow.room.game, g_costGame);
    return true;
}

bool StartLabStyle(const DlssNrChoose::Combo& sizes, const std::vector<DlssNrStyle::Look>& wants)
{
    Config& cfg = *Config::Instance();
    std::lock_guard<std::mutex> lock(g_costMutex);
    g_labSaid.clear();
    TheLab().Show(-1);

    if (EffPreSr(cfg))
    {
        g_labSaid = "Not possible while DLSS 5 runs before the upscaler.";
        return false;
    }

    if (!MeasureKeep(cfg))
    {
        g_labSaid = "Not now: DLSS 5 has to be running, and nothing else being measured.";
        return false;
    }

    g_looksKept.emplace(LooksKept { cfg.DlssNrStyle, cfg.DlssNrPassStyles, cfg.DlssNrTransferStrength, cfg.DlssNrLocalTone, cfg.DlssNrColourStrength,
                                    cfg.DlssNrLocalStructure, cfg.DlssNrSkinStructure, cfg.DlssNrSkinStrength, cfg.DlssNrSkinColour, cfg.DlssNrSkinSoftness });
    g_labPlace = kStylePlace;
    g_labAbout = {};
    g_labNow = {};
    g_labNow.choose = g_labNow.style = true;
    g_labNow.passes = sizes.passes;
    g_labNow.combos.assign(1, sizes); // known: there is nothing to measure, and room for no more than what follows
    g_labNow.sizes.assign(DlssNrStyle::Quest::kMost, LabStep(sizes));
    g_labNow.looks.resize(DlssNrStyle::Quest::kMost);
    g_labNow.sure.assign(DlssNrStyle::Quest::kMost, 0);
    g_labNow.wants = wants;
    g_labNow.since = g_labNow.stepSince = g_labNow.seen = SmoothClock();
    g_labNow.stage = LabStage::Moment;
    g_styleLetGo = false;
    g_labAsked = true;
    g_measuring = true;
    g_measureFilmStop = false;
    g_costWatch.Forget();
    LOG_INFO("DLSS 5 style: to choose from, passes {}, last {}%, first {}%", sizes.passes, sizes.size, sizes.first);
    return true;
}

void WantLabStyle(const std::vector<DlssNrStyle::Look>& wants)
{
    std::lock_guard<std::mutex> lock(g_costMutex);

    if (g_labNow.style && g_labNow.stage != LabStage::Off)
        g_labNow.wants = wants;
}

void EndLabStyle()
{
    std::lock_guard<std::mutex> lock(g_costMutex);

    if (g_labPlace != kStylePlace)
        return;

    TheLab().Show(-1);

    if (g_labNow.stage != LabStage::Off && g_labNow.style)
        LabEnd(*Config::Instance(), false, "");

    g_styleLetGo = true;
    g_labPlace = 0;
}

// Under g_costMutex.
static int StyleSlot(const DlssNrStyle::Look& look)
{
    if (g_labPlace == kStylePlace && g_labNow.style)
        for (size_t i = 0; i < g_labNow.looks.size(); ++i)
            if (g_labNow.looks[i].has_value() && *g_labNow.looks[i] == look && g_labNow.sure[i] && TheLab().There((int) i))
                return (int) i;

    return -1;
}

bool LabStyleThere(const DlssNrStyle::Look& look)
{
    std::lock_guard<std::mutex> lock(g_costMutex);
    return StyleSlot(look) >= 0;
}

void ShowLabStyle(const DlssNrStyle::Look& look)
{
    std::lock_guard<std::mutex> lock(g_costMutex);
    TheLab().Show(StyleSlot(look));
}

SkinState GetSkinState() { return (SkinState) g_skinSays.load(); }

double LabStyleDiffers(const DlssNrStyle::Look& a, const DlssNrStyle::Look& b)
{
    std::lock_guard<std::mutex> lock(g_costMutex);
    return TheLab().Differs(StyleSlot(a), StyleSlot(b));
}

bool StartLab(int passes, int which, int other, const std::string& model)
{
    Config& cfg = *Config::Instance();
    std::lock_guard<std::mutex> lock(g_costMutex);
    g_labSaid.clear();
    TheLab().Show(-1);
    g_labPlace = 0;
    g_labCombos[g_labPlace].clear();

    if (EffPreSr(cfg))
    {
        g_labSaid = "Not possible while DLSS 5 runs before the upscaler.";
        return false;
    }

    if (!MeasureKeep(cfg))
    {
        g_labSaid = "Not now: DLSS 5 has to be running, and nothing else being measured.";
        return false;
    }

    SYSTEMTIME t {};
    GetLocalTime(&t);
    g_labAbout = {};
    g_labAbout.when = std::format("{:02}/{:02} {:02}:{:02}", t.wDay, t.wMonth, t.wHour, t.wMinute);
    g_labAbout.model = model;
    g_labAbout.passes = std::clamp(passes, 1, 3);
    g_labNow = {};
    g_labNow.passes = g_labAbout.passes;
    g_labNow.sizes = DlssNrLab::Steps(g_labNow.passes, which, other);
    g_labNow.since = g_labNow.stepSince = g_labNow.seen = SmoothClock();
    g_labNow.stage = LabStage::Moment;
    g_labAsked = true;
    g_measuring = true;
    g_measureFilmStop = false;
    g_costWatch.Forget();
    LOG_INFO("DLSS 5 Lab: {} pass(es), kind {}, the other at {}%, {}", g_labNow.passes, which, other, model);
    return true;
}

LabStatus GetLab()
{
    std::lock_guard<std::mutex> lock(g_costMutex);
    LabStatus s;
    s.on = g_labNow.stage != LabStage::Off;
    s.said = g_labSaid;

    if (!g_labRunsRead && !s.on)
        g_labRuns = DlssNrLab_Dx12::Runs(), g_labRunsRead = true;

    s.runs = g_labRuns;

    if (!s.on)
        s.pictures = TheLab().Pictures(), s.combos = g_labCombos[g_labPlace];

    s.style = s.on && g_labNow.style;
    s.live = g_labNow.stage == LabStage::Live;
    s.liveReady = s.live && SmoothClock() - g_labNow.since > 0.8;
    s.cost = g_labCost, s.room = g_labRoom, s.noFit = g_labNoFit;

    s.shown = -1;

    for (size_t i = 0; i < s.pictures.size(); ++i)
        if (TheLab().Step(i) == TheLab().Shown())
            s.shown = (int) i;

    return s;
}

void ZoomLab(int times, float x, float y) { TheLab().Zoom(times, x, y); }

void LabAt(int place)
{
    std::lock_guard<std::mutex> lock(g_costMutex);

    if (g_labNow.stage != LabStage::Off || place == g_labPlace)
        return;

    TheLab().Show(-1);
    g_labPlace = place;
}

double LabUnlike(int picture, int other) { return picture < 0 || other < 0 ? -1.0 : TheLab().Unlike(TheLab().Step((size_t) picture), TheLab().Step((size_t) other)); }

void ShowLab(int picture) { TheLab().Show(picture < 0 ? -1 : TheLab().Step((size_t) picture)); }

void LeaveOutLab(const std::string& folder, bool out)
{
    DlssNrLab_Dx12::LeaveOut(folder, out);
    std::lock_guard<std::mutex> lock(g_costMutex);
    g_labRunsRead = false;
}

void LetGoLab()
{
    TheLab().Show(-1);
    g_labLetGo = true;
}

bool StartCalibration(int passes, double fps, const std::string& notes)
{
    Config& cfg = *Config::Instance();
    std::lock_guard<std::mutex> lock(g_costMutex);

    if (g_measure.active || g_cal.stage != CalStage::Off || g_labNow.stage != LabStage::Off)
        return false;

    g_calProblem.clear();

    // The tries build the model again and again, larger ones among them: with no memory left the game goes down to a frame or two a
    // second, and they never end.
    if (g_memoryRead.totalGb > 0.0 && g_memoryRead.totalGb - g_memoryRead.usedGb < 0.2)
    {
        g_calProblem = Said("Not started: the video memory is full (%.1f of %.1f GB), and the tries need some. Lower the game's resolution or its"
                            " textures first.", g_memoryRead.usedGb, g_memoryRead.totalGb);
        LOG_WARN("DLSS-NR Calibrate: not started, {:.2f} of {:.2f} GB, {}x{}", g_memoryRead.usedGb, g_memoryRead.totalGb, g_nr.width, g_nr.height);
        return false;
    }

    if (g_meterRead.valid && g_meterRead.fps < 8.0)
    {
        g_calProblem = Said("Not started: the game draws only %.0f frames a second. Lower its resolution first, or raise Speed.", g_meterRead.fps);
        return false;
    }

    if (!MeasureKeep(cfg))
        return false;

    g_cal = {};
    g_cal.seen = g_cal.stepAt = SmoothClock();
    g_cal.evictions = g_memoryRead.evictions;
    g_cal.game = g_costGame;
    g_cal.goal.passes = std::clamp(passes, 1, 3);
    g_cal.goal.fps = std::clamp(fps, 10.0, 500.0);
    g_cal.goal.maxPace = DlssNrAuto::Controller::kMost;
    g_cal.goal.wish = DlssNrAuto::Controller::Known(std::clamp(cfg.DlssNrMaxPace.value_or_default(), 1, DlssNrAuto::Controller::kMost));
    // What the GPU is to keep free, on average.
    g_cal.goal.spare = std::clamp(1.0 - cfg.DlssNrAutoMaxLoad.value_or_default() * 0.01, 0.01, 0.5);
    g_cal.goal.heavy = g_costGame > 0.0 ? g_costHeavy.Get(SmoothClock(), g_costGame) : 0.0;

    if (const int scale = cfg.DlssNrCalibrateScale.value_or_default(); scale > 0)
    {
        g_cal.goal.sizes = true;
        g_cal.goal.scale = std::clamp(scale, 30, 100);
        g_cal.goal.firstAt = (int) std::lround(100.0 * std::clamp(cfg.DlssNrCalibrateFirst.value_or_default(), 15, g_cal.goal.scale) / g_cal.goal.scale);
    }

    g_cal.base = DlssNrCalibrate::Base(g_cal.goal);
    g_cal.notes = notes;
    g_cal.at = g_cal.flowAt = SmoothClock();
    g_cal.stage = CalStage::Yours;
    g_measuring = true;
    g_measureFilmStop = false;
    g_costWatch.Forget();
    LOG_INFO("DLSS-NR Calibrate: {} passes, {:.0f} frames a second, from {}", g_cal.goal.passes, g_cal.goal.fps, DlssNrCalibrate::Words(g_cal.base));
    return true;
}

double ScreenRate() { return DlssNr::SideReader::Get().refresh; }

void UndoCalibration()
{
    Config& cfg = *Config::Instance();
    std::optional<CalibrationUndo> back;

    {
        std::lock_guard<std::mutex> lock(g_costMutex);

        if (g_measure.active || g_cal.stage != CalStage::Off || !g_calUndo.has_value())
            return;

        back.swap(g_calUndo);
        g_calWords.clear(), g_calVerdict.clear();
        g_picture = -1.0;
        g_measureSaid = "Your settings from before are back, and saved";
        g_measureSaidAt = SmoothClock();
        g_costQuiet = g_measureSaidAt + 5.0;
    }

    {
        std::lock_guard<std::mutex> lock(g_autoMutex);
        AutoRestore(cfg);
        MeasurePut(cfg, back->kept);
        cfg.DlssNrAuto = back->automatic;
        cfg.DlssNrAutoMinPace = back->minPace;
        cfg.DlssNrAutoSize = back->autoSize;
    }

    cfg.SaveIni();
    ProfileKeeps(&cfg);
    RequestSettleReset();
}

bool StartMeasure(const std::string& notes)
{
    Config& cfg = *Config::Instance();
    std::lock_guard<std::mutex> lock(g_costMutex);

    if (!MeasureKeep(cfg))
        return false;

    DlssNrCosts::Measurer::Yours y;
    y.pictures = cfg.DlssNrMeasurePictures.value_or_default();

    if (cfg.DlssNrPeriphery.value_or_default())
    {
        auto same = [](const CustomOptional<float>& a, const CustomOptional<float>& b, float v)
        { return std::fabs(a.value_or_default() - v) < 0.005f && std::fabs(b.value_or_default() - v) < 0.005f; };
        y.periphery = 4;

        for (int i = 0; i < 3; ++i)
        {
            const auto& p = DlssNrPeriphery_Dx12::kPresets[i];

            if (same(cfg.DlssNrPeripheryCenter, cfg.DlssNrPeripheryCenterY, p.full) && same(cfg.DlssNrCoverage, cfg.DlssNrCoverageY, p.coverage) &&
                same(cfg.DlssNrEdgeQuality, cfg.DlssNrEdgeQualityY, p.edge))
                y.periphery = i + 1;
        }
    }

    y.firstSize = !cfg.DlssNrFirstPassSmall.value_or_default()         ? 0
                  : cfg.DlssNrFirstPassRatio.value_or_default() > 0.0f ? 3
                  : cfg.DlssNrFirstPassHalf.value_or_default()         ? 2
                                                                       : 1;
    y.share = EffShare(cfg);
    y.sharePossible = !g_shareRefused;
    y.passes = (int) EffPasses(cfg);
    y.cut = EffCut(cfg);
    y.cutPossible = !g_cutBroken && y.share == 0 && SpreadLive() && y.passes >= 2 && CostTurn(cfg) >= 2 * y.passes;
    y.pace = CostTurn(cfg);
    // As the pass itself wants it: each pass on a frame of its own, and a model of full size.
    y.firstSmallPossible = SpreadLive() && cfg.DlssNrWorkingScale.value_or_default() <= 1.0f;
    y.scale = (int) std::lround(cfg.DlssNrWorkingScale.value_or_default() * 100.0f);
    y.scalePossible = y.scale <= 100 && !EffPreSr(cfg);
    y.outlines = cfg.DlssNrCleanOutlines.value_or_default();
    MeasureBegin(y, notes, true);
    return true;
}

ShareStatus GetShareStatus()
{
    const Config& cfg = *Config::Instance();
    ShareStatus s;
    s.wanted = EffPasses(cfg) > 1 && cfg.DlssNrSharePasses.value_or_default() > 0;
    s.refused = s.wanted && g_shareRefused;
    s.working = s.wanted && !s.refused && g_shareWorking;

    if (s.wanted)
    {
        char text[160] = {};
        NrPassBorrow::Status(text, sizeof(text));
        s.text = text;
    }

    return s;
}

CutStatus GetCutStatus()
{
    const Config& cfg = *Config::Instance();
    CutStatus s;
    s.wanted = EffPasses(cfg) > 1 && cfg.DlssNrCutPasses.value_or_default() && EffShare(cfg) == 0;
    s.refused = s.wanted && g_cutBroken;
    s.working = s.wanted && !s.refused && CutLive();

    if (s.working)
        s.text = EffPasses(cfg) == 3 ? std::format("{:.1f} + {:.1f}, {:.1f} + {:.1f}, {:.1f} + {:.1f} ms", g_costFirst, g_costHalf[0],
                                                   g_costMiddle, g_costHalf[2], g_costHalf[1], g_costSecond)
                                     : std::format("{:.1f} + {:.1f}, {:.1f} + {:.1f} ms", g_costFirst, g_costHalf[0], g_costHalf[1],
                                                   g_costSecond);

    return s;
}

void CancelMeasure()
{
    std::lock_guard<std::mutex> lock(g_costMutex);

    if (g_labNow.stage != LabStage::Off)
        LabEnd(*Config::Instance(), false, "Stopped: your settings are back");
    else if (g_measure.active || g_cal.stage != CalStage::Off)
    {
        g_measureFilmStop = true;
        MeasureEnd(*Config::Instance(), "Stopped: your settings are back");
    }
}

AutoStatus GetAutoStatus()
{
    std::lock_guard<std::mutex> lock(g_autoMutex);
    AutoStatus s {};

    // Nothing from a pass that stopped running.
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);

    if (g_auto.last.QuadPart == 0 || now.QuadPart - g_auto.last.QuadPart > 3 * frequency.QuadPart)
        return s;

    s.active = g_auto.active;
    s.starting = g_cacheHeld;
    s.inMenu = g_cacheHeld && g_heldForLoad;
    s.load = g_loadRead;
    s.frames = g_meterRead;
    s.memory = g_memoryRead;
    s.gpuName = DlssNr::SideReader::Get().name;
    s.spread = SpreadLive();
    s.firstPassMs = g_costFirst;
    s.secondPassMs = g_costSecond;
    s.middlePassMs = EffPasses(*Config::Instance()) == 3 ? g_costMiddle : 0.0;
    s.firstSmall[0] = g_nr.firstWasSmall ? g_nr.firstSmallSize[0] : 0;
    s.firstSmall[1] = g_nr.firstWasSmall ? g_nr.firstSmallSize[1] : 0;
    s.guide[0] = g_guideSizes[0], s.guide[1] = g_guideSizes[1];
    s.motion[0] = g_guideSizes[2], s.motion[1] = g_guideSizes[3];
    s.modelFrameMs = g_costRefresh;
    s.otherFrameMs = g_costCached;
    s.otherFrameOld = g_costCachedAt + 300 < g_spreadClock;

    s.fewer = g_shedPasses, s.smaller = g_shedSmall;

    if (const auto& cfg = *Config::Instance(); g_shedSmall)
        s.size = (int) std::lround(EffWorkScale(cfg) * 100.0f);
    else if (AutoSizeCan(cfg))
        s.size = (int) std::lround(cfg.DlssNrWorkingScale.value_or_default() * g_sizePart.load() * 100.0f);

    if (const auto& cfg = *Config::Instance(); !EffPreSr(cfg))
        s.works = s.size > 0 ? s.size : (int) std::lround(cfg.DlssNrWorkingScale.value_or_default() * 100.0f);

    s.passes = (int) EffPasses(*Config::Instance());

    if (s.active)
    {
        s.pace = g_auto.controller.Pace();
        s.expected = g_auto.controller.Expected();
        s.slower = g_auto.controller.Slower();
        s.state = g_auto.controller.Now();
    }

    return s;
}

// Silent Hill 2 lost the GPU on the way from its menu into a level, about one time in two when a game was loaded within
// some twenty seconds: first with the edit cache and the second pass at work in the menu, then with the model alone, and each
// time DLSS 5 was standing aside when it happened and FSR frame generation had work waiting. So neither of them does anything
// there. Both come in some seconds after the level's upscaler was made, one after the other.
namespace
{
std::mutex g_levelMutex;
double g_levelAt = 0.0;               // when the game last made or let go its upscaler
std::atomic<bool> g_levelModel = false; // DLSS 5 waits
bool g_levelFg = false;               // frame generation was switched off here
std::optional<bool> g_levelFgWas;     // and what it was set to
} // namespace

bool HeldForLevel() { return g_levelModel; }

void LevelHoldTick()
{
    static const bool concerned = DlssNr::GpuTrace::IsSilentHill2();

    if (!concerned)
        return;

    std::lock_guard<std::mutex> lock(g_levelMutex);
    Config& cfg = *Config::Instance();
    const bool on = cfg.DlssNrSafeStart.value_or_default();
    const double since = RecordClock() - g_levelAt;
    const bool model = on && (!g_gameRemade || since < 2.0);
    const bool fg = on && (!g_gameRemade || since < 5.0);

    if (model != g_levelModel)
    {
        g_levelModel = model;
        g_journal.Event(model ? "DLSS 5 waits for a level" : "a level is loaded: DLSS 5 may start");
    }

    if (fg && !g_levelFg && cfg.FGEnabled.value_or_default())
    {
        // Not saved: the setting in the file stays the user's.
        g_levelFgWas = static_cast<const std::optional<bool>&>(cfg.FGEnabled);
        cfg.FGEnabled.set_volatile_value(false);
        g_levelFg = true;
        g_journal.Event("frame generation waits for a level");
    }
    else if (!fg && g_levelFg)
    {
        g_levelFg = false;

        // Unless it was switched on by hand in the meantime.
        if (!cfg.FGEnabled.value_or_default())
        {
            cfg.FGEnabled = g_levelFgWas;
            State::Instance().fgChanged = true;
        }

        g_journal.Event("frame generation may start");
    }
}

void NoteGameFeature(bool made, unsigned int feature)
{
    g_gameChanged = true;

    {
        std::lock_guard<std::mutex> lock(g_levelMutex);
        g_levelAt = RecordClock();
    }

    if (made)
        g_gameMade = true;

    // Super resolution (1) or ray reconstruction (13), again and not in the same breath as the first time.
    if (made && (feature == 1 || feature == 13))
    {
        static LARGE_INTEGER first {};
        LARGE_INTEGER now, frequency;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&frequency);

        if (first.QuadPart == 0)
            first = now;
        else if (now.QuadPart - first.QuadPart > 3 * frequency.QuadPart)
            g_gameRemade = true;
    }

    g_journal.Event("the game %s its DLSS feature %u", made ? "made" : "let go", feature);
    LevelHoldTick();
}

// ---- The depth direction, when what the game says is wrong ---------------------------------------------------------

namespace
{
std::atomic<int> g_depthFix = 0; // 0 nothing to put right, 1 to reversed, 2 to normal
std::atomic<bool> g_depthDone = false;

std::filesystem::path DepthPath()
{
    const auto beside = RemadePath();
    return beside.empty() ? beside : beside.parent_path() / (L"depth" + beside.filename().wstring().substr(5));
}

void KeepDepth(const char* what)
{
    if (const auto path = DepthPath(); !path.empty())
    {
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        std::ofstream(path) << what << "\n";
    }
}

void RemakeUpscaler()
{
    auto& state = State::Instance();
    state.newBackend = Upscaler::Reset;

    for (auto& [handle, change] : state.changeBackend)
        change = true;

    g_nr.reset = true;
}
} // namespace

void ApplyKnownDepth()
{
    static std::once_flag once;
    std::call_once(once,
                   []
                   {
                       auto& cfg = *Config::Instance();

                       if (cfg.DepthInverted.has_value() || !cfg.DlssNrDepthCheck.value_or_default())
                       {
                           g_depthDone = true;
                           return;
                       }

                       std::string word;

                       if (const auto path = DepthPath(); !path.empty())
                           std::ifstream(path) >> word;

                       if (word == "leave")
                           g_depthDone = true;
                       else if (word == "reversed" || word == "normal")
                       {
                           cfg.DepthInverted.set_volatile_value(word == "reversed");
                           g_depthFix = word == "reversed" ? 1 : 2;
                           LOG_WARN("The depth of this game was found to be {}: told so to the upscaler", word);
                       }
                   });
}

bool DepthSenseWanted() { return !g_depthDone && Config::Instance()->DlssNrDepthCheck.value_or_default(); }

void DepthSeen(bool reversed, bool told)
{
    g_depthDone = true;

    if (reversed == told)
    {
        LOG_INFO("DLSS-NR: the depth is {}, as told", reversed ? "reversed" : "normal");
        return;
    }

    auto& cfg = *Config::Instance();
    LOG_WARN("DLSS-NR: the depth is {} and not {}: put right", reversed ? "reversed" : "normal",
             told ? "reversed" : "normal");
    g_journal.Event("the depth is %s, not %s as told: put right", reversed ? "reversed" : "normal",
                    told ? "reversed" : "normal");
    cfg.DepthInverted.set_volatile_value(reversed);
    g_depthFix = reversed ? 1 : 2;
    KeepDepth(reversed ? "reversed" : "normal");
    RemakeUpscaler();
}

int DepthFix() { return g_depthFix; }

void UndoDepthFix()
{
    if (g_depthFix == 0)
        return;

    g_depthFix = 0;
    g_depthDone = true;
    KeepDepth("leave");
    Config::Instance()->DepthInverted = std::optional<bool>();
    RemakeUpscaler();
}

std::string LastRun() { return g_journal.Previous(); }

WhiteReading GameWhite()
{
    WhiteReading w;

    if (g_nr.gameExposure > 1e-6f)
    {
        const float trim = std::clamp(Config::Instance()->DlssNrWhitePointTrim.value_or_default(), 0.25f, 4.0f);
        w.game = g_nr.gamePreExposure / g_nr.gameExposure * trim;
        w.used = std::clamp(w.game, 0.01f, 4096.0f);
    }

    return w;
}

void PauseAuto(::Config* config)
{
    std::lock_guard<std::mutex> lock(g_autoMutex);
    AutoRestore(*config);
}

void StopAuto(::Config* config)
{
    std::lock_guard<std::mutex> lock(g_autoMutex);
    config->DlssNrAuto = false;
    AutoRestore(*config);
}

void RequestSettleReset()
{
    g_settleResetAt[0] = g_frames + 12;
    g_settleResetAt[1] = g_frames + 60;
}

bool ConsumeUpscalerReset()
{
    const bool wanted = g_upscalerResetWanted;
    g_upscalerResetWanted = false;
    return wanted;
}

void SetCompareMode(CompareMode m)
{
    g_userCompare = std::clamp((int) m, 0, 2);
    QueryPerformanceCounter(&g_live.lastSwitch);
    LOG_INFO("DLSS-NR comparison: {}", CompareModeName((CompareMode) g_userCompare));
}

void CycleCompareMode() { SetCompareMode((CompareMode) ((g_userCompare + 1) % 3)); }

const char* CompareModeName(CompareMode m)
{
    switch (m)
    {
    case CompareMode::Vanilla: return "Vanilla (as OptiScaler ships it)";
    case CompareMode::Off: return "Off";
    default: return "Optimised (your settings)";
    }
}

double SecondsSinceCompareSwitch()
{
    if (g_live.lastSwitch.QuadPart == 0)
        return 1e9;

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return Seconds(g_live.lastSwitch, now);
}

LiveStats GetLiveStats()
{
    const Config& cfg = *Config::Instance();
    LiveStats s {};

    if (g_live.count > 0)
    {
        double sum = 0.0;

        for (unsigned int i = 0; i < g_live.count; ++i)
            sum += g_live.ring[i];

        s.renderedFps = sum > 0.0 ? 1000.0 * g_live.count / sum : 0.0;
    }

    s.valid = g_live.count > 0;
    s.enabled = EffEnabled(cfg);
    s.preSr = s.enabled && EffPreSr(cfg);
    s.cache = s.enabled && EffCache(cfg);
    s.nrMs = s.enabled && g_nr.feature != nullptr ? g_avgGpuTime : 0.0;
    s.modelWidth = g_nr.workWidth;
    s.passes = s.enabled ? g_nr.passesRun : 0;
    s.style = EffStyle(cfg);
    s.modelHeight = g_nr.workHeight;
    s.benchmark = g_bench.active;
    s.mode = g_bench.active ? BenchmarkPhaseName(g_bench.phase) : CompareModeName((CompareMode) g_userCompare);
    s.compare = (CompareMode) g_userCompare;
    return s;
}
} // namespace DlssNr

namespace DlssNr
{
void RetryAfterFailure()
{
    g_stops = 0;
    g_nr.failed = false;
    g_nr.reason = "";
    g_nr.reset = true;

}

// What the game says about this frame, from its parameter block: the depth convention, HDR, a reset,
// the real render size, the motion vector scale and its exposure. The same for either placement.
static void ReadFrameInfo(NVSDK_NGX_Parameter* params, DlssNrFrameInfo& frame)
{
    unsigned int createFlags = 0;
    params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &createFlags);

    frame.DepthInverted = (createFlags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0;

    // Set by hand (InitFlags), or found to be otherwise (DepthSeen).
    if (Config::Instance()->DepthInverted.has_value())
        frame.DepthInverted = Config::Instance()->DepthInverted.value();

    frame.ColourIsLinearHdr = (createFlags & NVSDK_NGX_DLSS_Feature_Flags_IsHDR) != 0;

    // The game telling the upscaler to forget everything it has accumulated: a cut, a teleport, a
    // load. Every upscaler in this tree reads it and this pass did not, so the model's history was
    // only ever reset by things that happened to us -- a resize, a rebuild, a recovery from failure
    // -- and never by anything that happened in the game. Across a cut the model was reprojecting
    // the previous scene onto the new one and being asked to reconcile them.
    //
    // Read the same way FFXFeature_Dx12 reads it, including leaving it alone when the parameter is
    // absent: a game that never sets it is not asking for a reset every frame.
    {
        unsigned int gameReset = 0;

        if (params->Get(NVSDK_NGX_Parameter_Reset, &gameReset) == NVSDK_NGX_Result_Success)
            frame.Reset = gameReset != 0;
    }

    // How much of the guides is real. See DlssNrFrameInfo -- zero means the game did not say.
    params->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &frame.RenderSubrectWidth);
    params->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &frame.RenderSubrectHeight);

    if (params->Get(NVSDK_NGX_Parameter_MV_Scale_X, &frame.MvScaleX) != NVSDK_NGX_Result_Success)
        frame.MvScaleX = 1.0f;

    if (params->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &frame.JitterX) != NVSDK_NGX_Result_Success)
        frame.JitterX = 0.0f;

    if (params->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &frame.JitterY) != NVSDK_NGX_Result_Success)
        frame.JitterY = 0.0f;

    if (params->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &frame.MvScaleY) != NVSDK_NGX_Result_Success)
        frame.MvScaleY = 1.0f;

    // What the game says about its own exposure. Logged, used for nothing yet.
    //
    // The white point measured from the frame turned out to be a control loop rather than a
    // measurement: the pass writes into the buffer it reads, most games adapt their exposure to the
    // finished frame, and the two chase each other -- 0.01 to 97.9 in one Enshrouded session. Any
    // statistic taken from a frame we modify has that problem.
    //
    // These do not. DLSS.Pre.Exposure is the scale the game applied before handing the buffer over,
    // and ExposureTexture is a 1x1 the game fills with the exposure it is using; both are the game's
    // own numbers, decided upstream of anything here. Whether either is close to the divisor the model
    // actually wants is unknown, which is why this only prints them.
    //
    // The auto-exposure flag decides whether the texture means anything: with it set the game is
    // telling DLSS to work exposure out for itself and may supply nothing. OptiScaler forces that flag
    // on for eighteen games, so it is logged too -- reading a value whose flag has been overridden is
    // how the debug views lied earlier tonight.
    {
        float preExposure = 0.0f;
        const bool havePre =
            params->Get(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, &preExposure) == NVSDK_NGX_Result_Success;

        void* exposureTex = nullptr;
        params->Get(NVSDK_NGX_Parameter_ExposureTexture, &exposureTex);

        frame.ExposureTexture = exposureTex;
        frame.PreExposure = havePre && preExposure > 1e-6f ? preExposure : 1.0f;

        g_nr.exposureOfferedNow = exposureTex != nullptr;
        g_nr.exposureEverOffered = g_nr.exposureEverOffered || g_nr.exposureOfferedNow;
        g_nr.exposureFrames++;

        const bool autoExposureFlag = (createFlags & NVSDK_NGX_DLSS_Feature_Flags_AutoExposure) != 0;

        struct ExposureReport
        {
            bool valid;
            float pre;
            bool havePre;
            bool haveTexture;
            bool autoFlag;
        };

        static ExposureReport logged {};
        const ExposureReport now { true, havePre ? preExposure : 0.0f, havePre, exposureTex != nullptr,
                                   autoExposureFlag };

        if (!logged.valid || logged.havePre != now.havePre || logged.haveTexture != now.haveTexture ||
            logged.autoFlag != now.autoFlag ||
            std::abs(logged.pre - now.pre) > std::max(0.01f * std::abs(now.pre), 1e-4f))
        {
            logged = now;
            LOG_INFO("DLSS-NR exposure from the game: DLSS.Pre.Exposure {}, ExposureTexture {}, "
                     "auto-exposure flag {}",
                     now.havePre ? std::to_string(now.pre) : std::string("not supplied"),
                     now.haveTexture ? "supplied" : "not supplied", now.autoFlag ? "set" : "clear");
        }

        // The value itself, once it has come back off the GPU. Separate from the line above because
        // that one says what the game offers and this one says what it actually reads -- and because
        // the reading arrives three frames after the offer.
        static float loggedExposure = -1.0f;

        if (g_nr.gameExposure > 1e-6f &&
            std::abs(loggedExposure - g_nr.gameExposure) > std::max(0.02f * g_nr.gameExposure, 1e-5f))
        {
            loggedExposure = g_nr.gameExposure;
            LOG_INFO("DLSS-NR game exposure {:.5f} (pre-exposure {:.3f}) -> white point would be {:.2f}",
                     g_nr.gameExposure, g_nr.gamePreExposure, g_nr.gamePreExposure / g_nr.gameExposure);
        }

        // The scan's number, on the same cadence, so one log carries both.
        //
        // This is the whole validation. In a game that hands over an exposure texture there is a
        // known-correct value; if the scan's candidate tracks it, the scan found the right buffer
        // rather than merely a moving one, and can be trusted where a game hands over nothing.
        // Comparing two numbers after the fact needs both written down, and until now the scan's
        // value existed only in a menu nobody can read while playing.
        {
            int which = 0;
            float low = 0.0f, high = 0.0f;
            const float scanned = DlssNr::ExposureScan::BestValue(&which, &low, &high);

            static float loggedScan = -1.0f;

            if (scanned > 0.0f && std::abs(loggedScan - scanned) > std::max(0.02f * scanned, 1e-6f))
            {
                loggedScan = scanned;

                if (g_nr.gameExposure > 1e-6f)
                    LOG_INFO("DLSS-NR exposure scan: candidate {} = {:.5f} ({:.5f}..{:.5f})  |  the "
                             "game's own exposure is {:.5f}  |  ratio {:.4f}",
                             which, scanned, low, high, g_nr.gameExposure, scanned / g_nr.gameExposure);
                else
                    LOG_INFO("DLSS-NR exposure scan: candidate {} = {:.5f} ({:.5f}..{:.5f})  |  this "
                             "game supplies no exposure to compare against",
                             which, scanned, low, high);
            }
        }
    }
}

// Reads the game's parameter block and runs the pass on what it finds.
//
// This is the call site's job, not the pass's. A caller that has the resources in hand -- a
// reprojection stage, a frame generation path, anything that is not the upscaler seam -- calls
// RunPass directly and never touches an NGX parameter block.
// The pass runs outside the upscaler's window, where HUDFix tracks every dispatch for a HUD-less frame: its own
// dispatches write a frame-sized target, HUDFix took them for one and inserted its copies in the middle of the
// pass, in states the pass never had. Hidden from it, as the upscaler hides its own work.
struct ScopedHudfixSkip
{
    bool previous = Hudfix_Dx12::GetSkipStatus();
    ScopedHudfixSkip() { Hudfix_Dx12::SetSkipStatus(true); }
    ~ScopedHudfixSkip() { Hudfix_Dx12::SetSkipStatus(previous); }
};

// The area as the user chose it, in the picture as it is here.
static DlssNrFilm_Dx12::Area FilmArea()
{
    const Config& cfg = *Config::Instance();
    DlssNrFilm_Dx12::Area a;
    a.width = std::clamp(cfg.DlssNrFilmWidth.value_or_default(), 0.03f, 1.0f);
    a.height = std::clamp(cfg.DlssNrFilmHeight.value_or_default(), 0.03f, 1.0f);
    a.x = std::clamp(cfg.DlssNrFilmX.value_or_default(), 0.0f, 1.0f - a.width);
    a.y = std::clamp(cfg.DlssNrFilmY.value_or_default(), 0.0f, 1.0f - a.height);

    // Upside down here, the right way up on the screen.
    if (UprightByGame() && uprightStatus != UprightStatus::On)
        a.y = 1.0f - a.y - a.height;

    return a;
}

static void FilmTick(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* target)
{
    std::lock_guard<std::mutex> lock(g_recordMutex);
    const double now = RecordClock();

    if (g_filmSaving && !DlssNrFilm_Dx12::Saving())
    {
        g_filmSaving = false;
        std::error_code error;
        g_filmSaid = std::filesystem::exists(g_filmPath, error) ? "Saved: dlssnr-recordings\\" + g_filmPath.filename().string()
                                                                : std::string("The film could not be written.");
        g_filmSaidAt = now;
        MessageBeep(MB_ICONASTERISK);
    }

    if (target == nullptr)
        return;

    if (g_filmAsked)
    {
        g_filmAsked = false;
        g_filmStop = false;
        const D3D12_RESOURCE_DESC d = target->GetDesc();
        const auto area = FilmArea();
        const double fps = g_meterRead.valid && g_meterRead.fps > 1.0 ? g_meterRead.fps * 1.1 : 60.0;
        const int seconds = std::clamp(Config::Instance()->DlssNrFilmSeconds.value_or_default(), 1, 15);
        const auto each = DlssNrFilm_Dx12::FrameBytes((unsigned int) d.Width, d.Height, area);
        const auto room = std::max<unsigned long long>(DlssNrFilm_Dx12::kMemory / std::max(each, 1ull), 2);
        const auto frames = (unsigned int) std::min<unsigned long long>((unsigned long long) (seconds * fps) + 1, room);

        const auto beside = Util::DllPath().remove_filename() / "dlssnr-recordings";
        std::error_code error;
        int n = 1;

        while (n < 999 && (std::filesystem::exists(beside / std::format("film-{:02}.nrclip", n), error) ||
                           std::filesystem::exists(beside / std::format("film-{:02}.nrclip.part", n), error)))
            ++n;

        g_filmPath = beside / std::format("film-{:02}.nrclip", n);
        ID3D12Device* device = nullptr;
        bool started = false;

        if (SUCCEEDED(target->GetDevice(IID_PPV_ARGS(&device))) && device != nullptr)
        {
            if (g_film == nullptr)
                g_film = std::make_unique<DlssNrFilm_Dx12>();

            started = g_film->Start(device, (unsigned int) d.Width, d.Height, area, frames, g_filmPath, g_filmNotes);
            device->Release();
        }

        g_filmBegan = 0.0;
        g_filmSaid = started ? "" : "Nothing filmed: not enough memory, or the last one is still being saved.";
        g_filmSaidAt = now;

        if (!started)
            MessageBeep(MB_ICONERROR);
    }

    if (g_film == nullptr || !g_film->Filming())
        return;

    if (g_film->Taken() > 0 && g_filmBegan <= 0.0)
    {
        g_filmBegan = now;
        MessageBeep(MB_OK);
    }

    const int seconds = std::clamp(Config::Instance()->DlssNrFilmSeconds.value_or_default(), 1, 15);

    if (g_filmStop || (g_filmBegan > 0.0 && now - g_filmBegan > seconds))
    {
        g_filmStop = false;
        g_film->Stop();
    }

    g_film->Before(cmdList, target, OutputRestState());

    if (!g_film->Filming())
        g_filmSaving = true;
}

// The pictures of Measure my settings: one film for all of it, that takes a few frames of each step when asked to.
static void MeasureFilmTick(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* target)
{
    constexpr unsigned int kSmall = 8; // small frames of each step after the whole one: as many as the slowest Speed needs to come round

    if (target == nullptr)
        return;

    auto* film = g_measureFilm.get();
    const bool on = film != nullptr && film->Filming();

    if (!g_measuring || g_measureFilmStop)
    {
        if (on)
        {
            film->Stop();
            film->Before(cmdList, target, OutputRestState());
        }

        return;
    }

    if (!on && g_measureFilmFor > 0 && DlssNrFilm_Dx12::Saving())
    {
        // The last one is still being written: as soon as it is.
        g_measureAsk = -1;
        g_measurePicturing = false;
        return;
    }

    if (!on && g_measureFilmFor > 0)
    {
        const auto steps = (unsigned int) g_measureFilmFor.exchange(0);
        const D3D12_RESOURCE_DESC d = target->GetDesc();
        DlssNrFilm_Dx12::Area all;
        all.x = all.y = 0.0f, all.width = all.height = 1.0f;
        const auto little = DlssNrFilm_Dx12::SmallBytes((unsigned int) d.Width, d.Height);
        const auto whole = DlssNrFilm_Dx12::FrameBytes((unsigned int) d.Width, d.Height, all) + little;
        const auto beside = Util::DllPath().remove_filename() / "dlssnr-recordings";
        ID3D12Device* device = nullptr;
        bool started = false;

        // What it keeps until it is saved, and the buffers it goes through. More of it at 4K, where the computer has it to spare.
        MEMORYSTATUSEX memory { sizeof(memory) };
        unsigned long long most = 2'200'000'000ull;

        if (GlobalMemoryStatusEx(&memory) && memory.ullAvailPhys > 6'000'000'000ull)
            most = std::min<unsigned long long>(memory.ullAvailPhys - 3'500'000'000ull, 4'500'000'000ull);

        if (steps * (whole + kSmall * little) + 16 * whole <= std::max(most, 2'200'000'000ull) && SUCCEEDED(target->GetDevice(IID_PPV_ARGS(&device))) &&
            device != nullptr)
        {
            std::error_code error;
            int n = 1;

            while (n < 999 && (std::filesystem::exists(beside / std::format("measure-{:02}.nrclip", n), error) ||
                               std::filesystem::exists(beside / std::format("measure-{:02}.nrclip.part", n), error)))
                ++n;

            if (g_measureFilm == nullptr)
                g_measureFilm = std::make_unique<DlssNrFilm_Dx12>();

            film = g_measureFilm.get();
            started = film->Start(device, (unsigned int) d.Width, d.Height, all, steps * (kSmall + 1),
                                  g_measureKeepFilm ? beside / std::format("measure-{:02}.nrclip", n) : std::filesystem::path(), g_measureNotes, true);
            device->Release();
            g_measureFilmed = started;
            std::vector<double> old, older;
            DlssNrFilm_Dx12::TakeLook(old, older);

            if (started)
                film->Steps(g_measureNames, g_measureBest, g_replay.Ready());
        }

        if (!started)
            LOG_WARN("DLSS-NR: measured without pictures, there is no memory for them");
    }

    if (film == nullptr || !film->Filming())
    {
        g_measureAsk = -1;
        g_measurePicturing = false;
        return;
    }

    if (const int step = g_measureAsk.exchange(-1); step >= 0)
    {
        // The same moment for every step, where there is one: it begins with the next frame, and is looked at once the pass has found
        // its feet in it.
        if (g_replay.Ready())
            g_replay.Play(), g_replayStep = step;
        else
            film->Ask(kSmall, step);
    }
    else if (g_replayStep >= 0 && (!g_replay.Playing() || g_replay.At() == (int) DlssNrReplay_Dx12::kWarm))
    {
        film->Ask(kSmall, g_replayStep);
        g_replayStep = -1;
    }

    film->Before(cmdList, target, OutputRestState());
}

void ToggleFilm(const std::string& notes)
{
    std::lock_guard<std::mutex> lock(g_recordMutex);

    if (g_film != nullptr && g_film->Filming())
    {
        g_filmStop = true;
        return;
    }

    g_filmNotes = notes;
    g_filmAsked = true;
    g_filmSaid.clear();
}

FilmStatus GetFilmStatus()
{
    std::lock_guard<std::mutex> lock(g_recordMutex);
    FilmStatus s;
    const double now = RecordClock();
    s.waiting = g_filmAsked || (g_film != nullptr && g_film->Filming() && g_filmBegan <= 0.0);
    s.filming = g_film != nullptr && g_film->Filming() && g_filmBegan > 0.0;
    s.saving = g_filmSaving;
    s.seconds = s.filming ? now - g_filmBegan : 0.0;
    s.said = g_filmSaid;
    s.justSaid = !g_filmSaid.empty() && now < g_filmSaidAt + 6.0;
    s.fps = g_meterRead.valid && g_meterRead.fps > 1.0 ? g_meterRead.fps : 60.0;
    return s;
}

double FilmLongest(unsigned int width, unsigned int height, double fps)
{
    const auto each = DlssNrFilm_Dx12::FrameBytes(width, height, FilmArea());
    return (double) DlssNrFilm_Dx12::kMemory / (double) std::max(each, 1ull) / std::max(fps, 1.0);
}

// A film is on, or asked for.
static bool FilmPending()
{
    std::lock_guard<std::mutex> lock(g_recordMutex);
    return g_filmAsked || (g_film != nullptr && g_film->Filming());
}

static void SameDevice(ID3D12DeviceChild* of);

static void LetSmallGo()
{
    for (ID3D12Resource** r : { &g_small.tex, &g_small.before, &g_small.whole })
        ParkNrResource(*r);

    g_small.part = 1.0f;
}

// The frame made small for the pass to work on, where that is asked for and loses nothing: what it is to be given then, or null. depth and
// motion go on as they are: the pass goes by parts of the picture.
static ID3D12Resource* MakeSmall(ID3D12GraphicsCommandList* cmdList, ID3D12Device* device, ID3D12Resource* target)
{
    const Config& cfg = *Config::Instance();
    const D3D12_RESOURCE_DESC td = target->GetDesc();
    static bool broken = false;
    // Where pictures are compared it is DLSS 5 itself that is looked at, from one size to the next, and nothing is to be loaded for that.
    const float wanted = g_labNow.stage != LabStage::Off ? 1.0f : g_smallStays ? DlssNrSmall_Dx12::kPart : DlssNrSmall_Dx12::PartFor(cfg.DlssNrWorkingScale.value_or_default());
    const bool on = !broken && cfg.DlssNrLighter.value_or_default() && EffEnabled(cfg) && ActiveCompare() != 1 && wanted < 1.0f && !cfg.DlssNrCacheAsync.value_or_default() &&
                    !cfg.DlssNrUseProxy.value_or_default() && td.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && td.SampleDesc.Count == 1 && td.Height >= 160;
    g_small.target = nullptr;
    std::lock_guard<std::mutex> nrLock(g_nrMutex);

    if (!on)
    {
        if (g_small.tex != nullptr)
            LetSmallGo();

        return nullptr;
    }

    if (g_small.shader == nullptr)
    {
        g_small.shader = std::make_unique<DlssNrSmall_Dx12>();
        g_small.shader->Init(device);
    }

    const DlssNrSizes::Size full { (unsigned int) td.Width, td.Height }, less = DlssNrSizes::Of(full, wanted);
    const DXGI_FORMAT format = TypedGuideFormat(td.Format);

    if (g_small.tex != nullptr)
    {
        const D3D12_RESOURCE_DESC have = g_small.tex->GetDesc();

        if (g_small.full != full || have.Width != less.w || have.Height != less.h || have.Format != format)
            LetSmallGo();
    }

    if (g_small.tex == nullptr && g_small.shader->Ready())
    {
        g_small.tex = CreateScratch(device, format, less.w, less.h);
        g_small.before = CreateScratch(device, format, less.w, less.h);
        g_small.whole = CreateScratch(device, format, full.w, full.h);
        LOG_INFO("DLSS-NR: our corrections at {}x{} of {}x{}", less.w, less.h, full.w, full.h);
    }

    if (g_small.tex == nullptr || g_small.before == nullptr || g_small.whole == nullptr)
    {
        broken = true;
        LetSmallGo();
        LOG_WARN("DLSS-NR: our corrections stay at the size of the picture, a smaller copy could not be made");
        return nullptr;
    }

    g_small.full = full;
    g_small.part = wanted;

    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const DlssNrEffects::Timed timed(cmdList, DlssNrEffects::Cost_Apply);
    Barrier(cmdList, target, OutputRestState(), read);
    g_small.shader->Shrink(cmdList, target, g_small.tex, g_small.before);
    Barrier(cmdList, target, read, OutputRestState());
    g_small.target = target;
    return g_small.tex;
}
static void WatchColours(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* target, D3D12_RESOURCE_STATES usual);

void EvaluateAfterUpscale(ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* params,
                          ID3D12CommandQueue* timingQueue)
{
    ScopedHudfixSkip skipHudfix {};
    const GamesRootStays gamesRootStays(cmdList);
    const OurTime ourTime;

    SameDevice(cmdList);

    // Every rendered frame reaches here, Neural Rendering on or off, which is what lets the benchmark
    // time the off phase the same way as the others -- and what the line on screen counts.
    BenchTick();
    LiveTick();

    if (g_measuring && (!EffEnabled(*Config::Instance()) || ActiveCompare() != 0))
        CancelMeasure();

    CheckCaptureTrigger();
    RecordTick();

    if (cmdList == nullptr || params == nullptr)
    {
        ReportSkipOnce("no command list or no parameter block");
        return;
    }

    ID3D12Resource* target = GetResource(params, NVSDK_NGX_Parameter_Output, "DLSSD.Output");
    ID3D12Resource* depth = GetResource(params, NVSDK_NGX_Parameter_Depth, "DLSSD.Depth");
    ID3D12Resource* motion = GetResource(params, NVSDK_NGX_Parameter_MotionVectors, "DLSSD.MotionVectors");
    DlssNrFrameInfo frame {};
    bool frameRead = false;

    // A moment of the game that Calibrate plays again goes in here, before anybody looks at the frame.
    if (g_replayStop.exchange(false))
        g_replay.LetGo(), g_replayStep = -1;

    if (g_labLetGo.exchange(false))
        for (auto& lab : g_labs)
            lab.LetGo();

    if (g_styleLetGo.exchange(false))
        g_labs[kStylePlace].LetGo();

    if (target != nullptr && g_labAsked.exchange(false))
    {
        std::lock_guard<std::mutex> lock(g_costMutex);
        std::error_code error;
        const auto beside = Util::DllPath().remove_filename() / "dlssnr-recordings";
        int n = 1;

        while (n < 999 && std::filesystem::exists(beside / std::format("lab-{:02}", n), error))
            ++n;

        if (g_labNow.stage != LabStage::Off)
        {
            // To choose from: how many there will be is not known yet.
            auto room = g_labNow.sizes;

            if (g_labNow.choose && g_labNow.combos.empty())
                room.resize(kChoosePictures);

            g_labNow.begun = TheLab().Begin(target, room, g_labAbout, g_labNow.choose ? std::filesystem::path() : beside / std::format("lab-{:02}", n)) && g_replay.Record();
        }
    }

    if (target != nullptr && depth != nullptr && motion != nullptr)
    {
        if (g_replay.Recording() || g_replay.Playing())
        {
            ReadFrameInfo(params, frame);
            frameRead = true;
        }

        const auto guides = Config::Instance()->DepthResourceBarrier.has_value()
                                ? (D3D12_RESOURCE_STATES) Config::Instance()->DepthResourceBarrier.value()
                                : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const bool reset = frame.Reset;
        g_replay.Frame(cmdList, target, OutputRestState(), guides, depth, motion, frame);

        // As the game drew it.
        TheLab().Take(cmdList, target, OutputRestState(), g_replay.At(), (int) DlssNrReplay_Dx12::kFrames, true);

        if (!frameRead && frame.Reset && !reset)
        {
            // The first one after it: read as it is, but from a fresh start.
            ReadFrameInfo(params, frame);
            frame.Reset = true;
            frameRead = true;
        }
    }

    // A film puts its own root signature, heap and pipeline on the list, before the pass and after it: inside the same envelope as the
    // pass, then. Outside of it they were taken for the game's own and given back to it as such, and Resident Evil Requiem, which
    // goes on from what it had set, fell over in the driver. Where a game needs its state back and there is none to give back, that
    // frame is not filmed.
    const Config& filmed = *Config::Instance();
    const bool filmSafe = !(filmed.RestoreComputeSignature.value_or_default() || filmed.RestoreGraphicSignature.value_or_default()) ||
                          D3D12Hooks::CanRestoreRootSignature(cmdList);
    auto filming = []() { return FilmPending() || (g_measureFilm != nullptr && g_measureFilm->Filming()) || g_measureFilmFor > 0; };

    if (filmSafe && filming())
    {
        ScopedNrStateEnvelope envelope(cmdList);
        FilmTick(cmdList, target);
        MeasureFilmTick(cmdList, target);
    }
    else if (!filming())
    {
        // Nothing to put on the list: what is left to do when there is no film.
        FilmTick(cmdList, target);
        MeasureFilmTick(cmdList, target);
    }

    // The benchmark's capture and the film look at the finished frame, whatever made it.
    auto lookAtResult = [&]()
    {
        if (target == nullptr)
            return;

        DlssNrShot::Tick(cmdList, target, OutputRestState());
        TheLab().Take(cmdList, target, OutputRestState(), g_replay.At(), (int) DlssNrReplay_Dx12::kFrames, false);
        for (auto& lab : g_labs)
            lab.Tick(cmdList, target, OutputRestState());

        const bool measured = g_measureFilm != nullptr && g_measureFilm->Filming();

        if (filmSafe && (measured || (g_film != nullptr && g_film->Filming())))
        {
            ScopedNrStateEnvelope envelope(cmdList);
            static double last = 0.0;
            const double now = RecordClock();
            DlssNrFilm_Dx12::Note note;
            note.kind = EffEnabled(*Config::Instance()) ? g_frameKind : -1;
            note.speed = g_cache != nullptr ? (float) g_cache->GetStatus().intervalNow : 1.0f;
            note.ms = (float) ((now - last) * 1000.0);
            last = now;

            if (g_film != nullptr)
                g_film->After(cmdList, target, OutputRestState(), note);

            if (measured)
            {
                g_measureFilm->After(cmdList, target, OutputRestState(), note);

                if (g_measureAsk < 0)
                    g_measurePicturing = g_measureFilm->Asked() || g_replayStep >= 0 || g_replay.Playing();
            }

            // A game that has not asked for its state back finds what the passes leave on any other frame.
            if (g_compose != nullptr)
                g_compose->LeaveAsUsual(cmdList);
        }
    };

    // Pre-SR already ran on this frame, before the upscaler, which then upscaled its result.
    const bool preSrRan = g_preSr.ranThisFrame;
    g_preSr.ranThisFrame = false;

    if (preSrRan)
    {
        ++g_passBefore;

        if (g_small.tex != nullptr)
        {
            std::lock_guard<std::mutex> nrLock(g_nrMutex);
            LetSmallGo();
        }

        lookAtResult();
        return;
    }

    if (HeldForLevel())
    {
        lookAtResult();
        return;
    }

    // Off for a while and not just to compare: the model leaves the video memory, some hundreds of megabytes a pass. It is
    // built again when DLSS 5 comes back, which takes a moment.
    static double offSince = 0.0;

    if (EffEnabled(*Config::Instance()))
        offSince = 0.0;
    else if (g_nr.feature != nullptr || !g_nrRetired.empty())
    {
        const double now = RecordClock();

        if (offSince <= 0.0)
            offSince = now;

        if (g_nr.feature != nullptr && now > offSince + 60.0)
        {
            g_journal.Event("DLSS 5 off for a minute: the model lets go of its video memory");
            ParkNrFeature(g_nr.feature);

            for (void*& f : g_nr.passFeature)
                ParkNrFeature(f);

            ParkFirstSmall();
        }

        if (now > offSince + 60.0)
            TickNrRetired();
    }

    if (!EffEnabled(*Config::Instance()))
    {
        ReportSkipOnce("it is switched off");
        lookAtResult();
        return;
    }

    // Which of the game's APIs this evaluate arrived through.
    //
    // Says out loud what was previously only reasoned about: an FSR or XeSS title reaches this pass
    // transitively, because those shims call OptiScaler's own NVSDK_NGX_D3D12_EvaluateFeature and
    // this pass hangs off that. Nothing needed adding to the shims -- a call there would run the
    // model twice -- but "nothing needed adding" is a claim, and this is the line that checks it.
    {
        static ApiUpscalerInput saidApi = (ApiUpscalerInput) -1;
        const ApiUpscalerInput api = State::Instance().currentInputApiName;

        if (saidApi != api)
        {
            saidApi = api;
            LOG_INFO("DLSS-NR reached through the game's {} input", ApiUpscalerInputName(api));
        }
    }

    // Without all three there is nothing to run on. This is not a failure -- some evaluates legitimately
    // carry none of it -- so it stays quiet and tries again next frame.
    if (target == nullptr || depth == nullptr || motion == nullptr)
    {
        ReportSkipOnce(target == nullptr    ? "the parameters carried no output texture"
                       : depth == nullptr   ? "the parameters carried no depth"
                                            : "the parameters carried no motion vectors");
        return;
    }

    if (!frameRead)
        ReadFrameInfo(params, frame);

    // The upscaler's inputs are at render resolution while colour and output are at display
    // resolution; the model takes that as a subrect per resource, which the pass reads from the
    // resources themselves.
    ID3D12Device* device = nullptr;

    if (FAILED(target->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
    {
        ReportSkipOnce("the output texture belongs to no D3D12 device");
        return;
    }

    // The pass is the object, so the caller holds it. Built once, on the device the frame is on.
    if (g_compose == nullptr)
        g_compose = std::make_unique<DlssNr_Dx12>("Neural Rendering", device);

    if (g_compose == nullptr)
    {
        device->Release();
        ReportSkipOnce("the pass could not be created");
        return;
    }

    ID3D12Resource* worked = nullptr;
    const float partBefore = g_small.part;

    if (filmSafe)
    {
        ScopedNrStateEnvelope envelope(cmdList);
        worked = MakeSmall(cmdList, device, target);
    }

    device->Release();

    // Nothing of what was carried is as large as the picture any more.
    if (partBefore != g_small.part)
        frame.Reset = true;

    ++g_passAfter;
    g_watchApplied = false;
    frame.Reset = frame.Reset || g_watchForget;
    // What waits for pictures of it would wait for ever.
    if (g_nr.failed && !g_stopAgain)
    {
        std::lock_guard<std::mutex> lock(g_costMutex);

        if (g_labNow.stage != LabStage::Off)
            LabEnd(*Config::Instance(), false, "Stopped: DLSS 5 is off");
    }

    g_compose->Dispatch(cmdList, worked != nullptr ? worked : target, depth, motion, worked != nullptr ? worked : target, frame, timingQueue);
    g_watchForget = g_watchForget && !g_watchApplied;
    g_small.target = nullptr;

    if (filmSafe)
        WatchColours(cmdList, worked != nullptr ? worked : target, worked != nullptr ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : OutputRestState());

    lookAtResult();
}

// Whether what DLSS 5 has made of this frame is of a colour it can be, and what is done where it is not.
static void WatchColours(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* target, D3D12_RESOURCE_STATES usual)
{
    const Config& cfg = *Config::Instance();
    DlssNrWatch::Reading read;
    int frames = 0;

    // Where the real model runs on a card that computes nothing: what it makes is anything.
    static const bool blind = getenv("DLSSNR_TEST_BLIND") != nullptr;

    if (blind)
        return;

    if (g_watch == nullptr)
        g_watch = std::make_unique<Watch_Dx12>();

    if (g_watch->Read(read, frames))
    {
        const double limit = DlssNrWatch::Limit((int) EffPasses(cfg), cfg.DlssNrTransferStrength.value_or_default(), cfg.DlssNrLocalTone.value_or_default(),
                                                cfg.DlssNrColourStrength.value_or_default(), cfg.DlssNrLocalStructure.value_or_default(), cfg.DlssNrWarmth.value_or_default());
        const auto what = g_watchJudge.Take(read, frames, limit);

        if (what == DlssNrWatch::Do::Usual)
            LOG_INFO("DLSS-NR colours: {:.0f}% of the picture is of another colour altogether, with a new model as well: it is the look, and it stays", read.Share() * 100.0);
        else if (what != DlssNrWatch::Do::Nothing)
        {
            const char* const said = what == DlssNrWatch::Do::Forget ? "it starts from nothing" : what == DlssNrWatch::Do::Anew ? "another model is made" : "it stands aside";
            LOG_WARN("DLSS-NR colours: {:.0f}% of the picture is of another colour altogether, {} of {} spots not a number; time {}: {}. {} models made, {} runs since, model {}x{}, {} passes, "
                     "Speed x{}, video memory {:.1f} of {:.1f} GB, exposure {:.5f}",
                     read.Share() * 100.0, read.broken, read.looked, g_watchJudge.Tried(), said, g_modelsMade, g_modelRuns - g_modelMadeAt, g_nr.workWidth, g_nr.workHeight, g_nr.passesRun,
                     CostTurn(cfg), g_memoryRead.usedGb, g_memoryRead.totalGb, g_nr.gameExposure);
            g_journal.Event("its colours are wrong: %s", said);
            g_watchForget = true;
            g_watchPicture = true;
        }

        if (what == DlssNrWatch::Do::Anew)
        {
            std::lock_guard<std::mutex> nrLock(g_nrMutex);
            ParkNrFeature(g_nr.feature);

            for (void*& f : g_nr.passFeature)
                ParkNrFeature(f);

            ParkFirstSmall();
        }
        else if (what == DlssNrWatch::Do::Stop)
            StopHere("its colours went wrong again and again", false);
    }

    // Not where something else than the picture is shown on purpose, nor while the frame before is that of another moment.
    if (!g_watchApplied || g_watchForget || g_nr.failed || g_async.active || ActiveCompare() != 0 || cfg.DlssNrDebugView.value_or_default() != 0 || g_nr.hdrCopy == nullptr)
        return;

    ID3D12Device* device = nullptr;

    if (FAILED(target->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
        return;

    {
        ScopedNrStateEnvelope envelope(cmdList);
        g_watch->Look(device, cmdList, g_nr.hdrCopy, target, usual);

        // Inside of it, as after a film: outside, ours was taken for the game's own, and Resident Evil Requiem went on with it and
        // fell over in the driver.
        if (g_compose != nullptr)
            g_compose->LeaveAsUsual(cmdList);
    }

    // Of the tests: the mistake itself, for GamesRootStays.
    static const bool leaves = getenv("DLSSNR_TEST_LEAVES") != nullptr;

    if (leaves && g_compose != nullptr)
        g_compose->LeaveAsUsual(cmdList);

    device->Release();
}

// Pre-SR. The game's render-resolution colour is copied into a texture of ours, the whole pass runs on
// that copy -- cache, stabiliser, white point and all -- and the game's upscaler is handed the copy in
// place of its own colour, so it upscales the enhanced frame. The model works on the render resolution
// instead of the output's: 1484x835 rather than 2560x1440 for DLSS Balanced at 1440p, 2.9 times fewer
// pixels, and the upscaler's own temporal accumulation then steadies what it adds.
//
// The game's colour is read where the upscaler would read it and never written or transitioned; the
// parameter block gets its own pointer back after the upscaler (EndBeforeUpscale).
bool EvaluateBeforeUpscale(ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* params,
                           ID3D12CommandQueue* timingQueue)
{
    ScopedHudfixSkip skipHudfix {};
    const GamesRootStays gamesRootStays(cmdList);
    const OurTime ourTime;

    const Config& cfg = *Config::Instance();
    g_preSr.swapped = false;
    g_preSr.ranThisFrame = false;

    if (cmdList == nullptr || params == nullptr || HeldForLevel() || !EffEnabled(cfg) || !EffPreSr(cfg))
    {
        if (g_preSr.wasOn)
        {
            g_preSr.wasOn = false;
            LOG_INFO("DLSS-NR: running after the upscaler again");
        }

        return false;
    }

    // Through whichever slot the game used: typed by a D3D12 game, untyped by OptiScaler's bridges.
    ID3D12Resource* colour = nullptr;
    bool typed = true;

    if (params->Get(NVSDK_NGX_Parameter_Color, &colour) != NVSDK_NGX_Result_Success || colour == nullptr)
    {
        void* untyped = nullptr;
        colour = nullptr;
        typed = false;

        if (params->Get(NVSDK_NGX_Parameter_Color, &untyped) == NVSDK_NGX_Result_Success)
            colour = (ID3D12Resource*) untyped;
    }

    SameDevice(cmdList);
    ID3D12Resource* depth = GetResource(params, NVSDK_NGX_Parameter_Depth, "DLSSD.Depth");
    ID3D12Resource* motion = GetResource(params, NVSDK_NGX_Parameter_MotionVectors, "DLSSD.MotionVectors");

    if (colour == nullptr || depth == nullptr || motion == nullptr)
    {
        ReportSkipOnce("pre-SR: the parameters carried no colour, depth or motion vectors");
        return false;
    }

    const D3D12_RESOURCE_DESC cd = colour->GetDesc();

    if (cd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || cd.SampleDesc.Count != 1)
    {
        ReportSkipOnce("pre-SR: the game's colour is not a plain 2D texture");
        return false;
    }

    DlssNrFrameInfo frame {};
    ReadFrameInfo(params, frame);

    ID3D12Device* device = nullptr;

    if (FAILED(colour->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
        return false;

    if (g_compose == nullptr)
        g_compose = std::make_unique<DlssNr_Dx12>("Neural Rendering", device);

    bool ready = false;

    {
        std::lock_guard<std::mutex> nrLock(g_nrMutex);

        // The edit cache's shader does the copy.
        if (g_cache == nullptr)
            g_cache = std::make_unique<DlssNrEditCache_Dx12>(device);

        ready = g_compose != nullptr && g_cache != nullptr && g_cache->IsInit() && !g_nr.failed;

        // Our copy: the colour's size, a typed member of its format family, with unordered access.
        const DXGI_FORMAT format = TypedGuideFormat(cd.Format);

        if (ready && g_preSr.tex != nullptr)
        {
            const D3D12_RESOURCE_DESC td = g_preSr.tex->GetDesc();

            if (td.Width != cd.Width || td.Height != cd.Height || td.Format != format)
                ParkNrResource(g_preSr.tex);
        }

        if (ready && g_preSr.tex == nullptr)
        {
            g_preSr.tex = CreateScratch(device, format, (unsigned int) cd.Width, cd.Height);
            g_preSr.texState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

            if (g_preSr.tex != nullptr)
                LOG_INFO("DLSS-NR pre-SR: running before the upscaler on its {}x{} colour (format {})",
                         (unsigned int) cd.Width, cd.Height, (int) format);
        }

        ready = ready && g_preSr.tex != nullptr;

        if (ready)
        {
            ScopedNrStateEnvelope envelope(cmdList);
            Barrier(cmdList, g_preSr.tex, g_preSr.texState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            g_preSr.texState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            ready = g_cache->CopyIn(cmdList, colour, g_preSr.tex);
        }
    }

    if (!ready)
    {
        ReportSkipOnce("pre-SR: could not prepare its copy of the colour");
        device->Release();
        return false;
    }

    // The pass, on the copy. Whatever it does or declines to do this frame, the copy holds at least the
    // game's own colour, so handing it over is always safe.
    g_preSrDispatch = true;
    g_compose->Dispatch(cmdList, g_preSr.tex, depth, motion, g_preSr.tex, frame, timingQueue);
    g_preSrDispatch = false;

    // Readable the way the upscaler reads its inputs: as a shader resource, or the state the user told
    // OptiScaler the game leaves its colour in.
    const D3D12_RESOURCE_STATES readState =
        cfg.ColorResourceBarrier.has_value()
            ? (D3D12_RESOURCE_STATES) cfg.ColorResourceBarrier.value()
            : (D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    Barrier(cmdList, g_preSr.tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, readState);
    g_preSr.texState = readState;

    g_preSr.original = colour;
    g_preSr.typed = typed;

    if (typed)
        params->Set(NVSDK_NGX_Parameter_Color, g_preSr.tex);
    else
        params->Set(NVSDK_NGX_Parameter_Color, (void*) g_preSr.tex);

    g_preSr.swapped = true;
    g_preSr.ranThisFrame = true;
    g_preSr.wasOn = true;
    device->Release();
    return true;
}

void EndBeforeUpscale(NVSDK_NGX_Parameter* params)
{
    if (!g_preSr.swapped || params == nullptr)
        return;

    if (g_preSr.typed)
        params->Set(NVSDK_NGX_Parameter_Color, g_preSr.original);
    else
        params->Set(NVSDK_NGX_Parameter_Color, (void*) g_preSr.original);

    g_preSr.swapped = false;
    g_preSr.original = nullptr;
}

// The pass. Resources in, nothing read from anywhere the caller cannot see.

void ProbeD3D11(void* d3d11Device)
{
    static bool done = false;

    if (done || d3d11Device == nullptr)
        return;

    // Every other entry point in this file takes the lock before touching g_nr; this one was reaching
    // EnsureForwarder without it.
    std::lock_guard<std::mutex> nrLock(g_nrMutex);

    // Opt in only. See the note on DlssNrProbeD3D11: this is the one call in the pass that reaches
    // into a subsystem on the game's own device rather than reading something we already hold.
    if (!Config::Instance()->DlssNrProbeD3D11.value_or_default())
        return;

    done = true;

    if (!EnsureForwarder())
        return;

    auto probe = (int (*)(const wchar_t*)) GetProcAddress(g_nr.forwarder, "dlssnr_d3d11_probe");
    auto init = (int (*)(const wchar_t*, const wchar_t*, void*, int, int*, int*)) GetProcAddress(
        g_nr.forwarder, "dlssnr_d3d11_init");

    if (probe == nullptr || init == nullptr)
    {
        LOG_INFO("DLSS-NR D3D11: this forwarder has no D3D11 probe");
        return;
    }

    auto snippet = Util::FindFilePath(g_dllDir, "nvngx_dlssnr.dll");

    if (!snippet.has_value())
        snippet = Util::FindFilePath(Util::ExePath().remove_filename(), "nvngx_dlssnr.dll");

    if (!snippet.has_value())
        return;

    // Four bits, one per entry point: init 1, create 2, evaluate 4, release 8.
    const int bits = probe(snippet->wstring().c_str());

    // And the question NGX has an API for. Asked first because it creates nothing: if the feature
    // declines D3D11 here, that is the feature's own answer rather than our reading of a failed init.
    auto requirements = (int (*)(const wchar_t*, void*, unsigned int*, unsigned int*, unsigned int*))
        GetProcAddress(g_nr.forwarder, "dlssnr_d3d11_requirements");

    if (requirements != nullptr)
    {
        // The adapter the game is actually running on. Without it the query answers
        // AdapterUnsupported, which looks like a verdict on the hardware and is really a verdict on
        // the question -- that is what the first attempt got, on a 5080.
        IDXGIAdapter* adapter = nullptr;
        IDXGIFactory1* factory = nullptr;

        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory != nullptr)
            factory->EnumAdapters(0, &adapter);

        unsigned int supported = 0xFFFFFFFFu;
        unsigned int minArch = 0;
        unsigned int minOs = 0;
        const int rc = requirements(snippet->wstring().c_str(), adapter, &supported, &minArch, &minOs);

        const char* meaning = supported == 0        ? "SUPPORTED"
                              : (supported & 16)    ? "NotImplemented -- the feature has no D3D11 path"
                              : (supported & 4)     ? "AdapterUnsupported"
                              : (supported & 2)     ? "DriverVersionUnsupported"
                              : (supported & 8)     ? "OSVersionBelowMinimum"
                              : (supported & 1)     ? "CheckNotPresent"
                                                    : "unknown";

        LOG_WARN("DLSS-NR D3D11: GetFeatureRequirements {} ({}), FeatureSupported 0x{:X} -- {}. "
                 "minimum architecture 0x{:X}, minimum OS 0x{:X}",
                 rc, NgxResultName((unsigned int) rc), supported, meaning, minArch, minOs);

        if (adapter != nullptr)
            adapter->Release();

        if (factory != nullptr)
            factory->Release();
    }

    LOG_INFO("DLSS-NR D3D11: entry points resolved {}/15 (init {}, create {}, evaluate {}, release {})",
             bits, (bits & 1) ? "yes" : "no", (bits & 2) ? "yes" : "no", (bits & 4) ? "yes" : "no",
             (bits & 8) ? "yes" : "no");

    if (bits != 15)
    {
        LOG_INFO("DLSS-NR D3D11: incomplete surface, the bridge stays the only route");
        return;
    }

    // Four ways of asking, since the feature has already said it supports this platform.
    int attempt = 0;
    int results[4] = { -9, -9, -9, -9 };

    const int result = init(snippet->wstring().c_str(), State::Instance().NVNGX_ApplicationDataPath.c_str(),
                            d3d11Device, 0x0000015, &attempt, results);

    static const char* kNames[4] = { "Init_Ext on our own copy", "Init on our own copy",
                                     "Init_Ext on the shared module", "Init on the shared module" };

    for (int i = 0; i < 4; ++i)
    {
        LOG_INFO("DLSS-NR D3D11:   {} -> {} ({})", kNames[i], results[i],
                 results[i] == -2   ? "module not loaded"
                 : results[i] == -3 ? "export missing"
                 : results[i] == -9 ? "not reached"
                                    : NgxResultName((unsigned int) results[i]));
    }

    if (result == 1)
        LOG_WARN("DLSS-NR D3D11: initialised, via {}. The feature already said this platform is "
                 "supported; now the call works too. Next is a feature create on a device context.",
                 attempt > 0 ? kNames[attempt - 1] : "?");
    else
        // Deliberately not "so the bridge is required". GetFeatureRequirements answers 0x0 SUPPORTED
        // with a minimum architecture this card meets, so the platform is not the obstacle and saying
        // otherwise here would be printing a conclusion the evidence does not carry.
        LOG_WARN("DLSS-NR D3D11: every init variant refused, last {} ({}) -- though the feature itself "
                 "reports this platform as supported, so the obstacle is in how it is being called",
                 result, NgxResultName((unsigned int) result));
}

CalibrationReading Calibration()
{
    CalibrationReading r {};
    r.suggestion = g_nr.calibSuggestion;
    r.steadiness = g_nr.calibSteadiness;
    r.samples = g_nr.calibCount;
    r.usable = g_nr.calibUsable;
    r.why = g_nr.calibWhy;
    return r;
}

bool IsRunning() { return g_nr.feature != nullptr && !g_nr.failed; }

const char* FailureReason() { return g_nr.failed ? g_nr.reason : ""; }
bool TriesAgain() { return g_nr.failed && g_stopAgain; }

static std::mutex g_viewsMutex;
static DlssNrViews::Views g_views;

DlssNrViews::Verdict LookAtPicture(unsigned int handle, unsigned int width, unsigned int height)
{
    std::lock_guard<std::mutex> lock(g_viewsMutex);
    const bool shared = g_views.Shared();
    const auto verdict = g_views.Look(handle, width, height, RecordClock());

    if (g_views.Shared() != shared)
    {
        LOG_INFO("DLSS-NR: {} pictures of {}x{} in turn: {}", shared ? "no longer" : "several", width, height,
                 shared ? "it works again" : "it leaves them all alone");
        g_journal.Event(shared ? "one picture a frame again" : "several pictures of %ux%u a frame: DLSS 5 leaves them alone", width, height);

        if (!shared && Config::Instance()->DlssNrEnabled.value_or_default())
        {
            ImGuiToast toast { ImGuiToastType::Warning, 15000 };
            toast.setTitle("%s", Lang::T("DLSS 5 is off for a moment"));
            toast.setContent("%s", Lang::T("The game draws several pictures at once, as on a split screen."));
            ImGui::InsertNotification(toast);
        }
    }

    return verdict;
}

DlssNrViews::Verdict LookAtPicture(unsigned int handle, NVSDK_NGX_Parameter* params)
{
    ID3D12Resource* target = params != nullptr ? GetResource(params, NVSDK_NGX_Parameter_Output, "DLSSD.Output") : nullptr;

    if (target == nullptr)
        return DlssNrViews::Verdict::Work; // the pass says what is missing

    const D3D12_RESOURCE_DESC desc = target->GetDesc();
    return LookAtPicture(handle, (unsigned int) desc.Width, desc.Height);
}

bool LeavesAlone()
{
    std::lock_guard<std::mutex> lock(g_viewsMutex);
    return g_views.Shared();
}

const char* PictureNote()
{
    std::lock_guard<std::mutex> lock(g_viewsMutex);
    return g_passFails > 0                ? "DLSS 5 works with fewer passes: the next one could not be made, most often for want of video memory."
           : g_views.Shared()             ? "Off for a moment: the game draws several pictures at once, as on a split screen."
           : g_views.Small(RecordClock()) ? "The game also draws a smaller picture: DLSS 5 works on the largest one only."
                                          : "";
}

// Whose everything here is. It lives for as long as something of ours is on it.
static ID3D12Device* g_onDevice = nullptr;
static std::atomic<bool> g_ngxStopped = false;

void GameStopsNgx()
{
    g_ngxStopped = true;

    // The GPU was lost, and the game may be about to start again: Windows gives it a new device only once nobody holds the old one.
    if (g_onDevice != nullptr && !State::Instance().isShuttingDown && g_onDevice->GetDeviceRemovedReason() != S_OK)
    {
        LOG_INFO("DLSS-NR: the GPU was lost, everything on it is let go");
        Shutdown();
    }
}

// Before anything of a frame is touched: is it the device everything here was made on?
static void SameDevice(ID3D12DeviceChild* of)
{
    if (g_ngxStopped.exchange(false))
    {
        // The block went with NGX. The models are not NGX's, they stay.
        std::lock_guard<std::mutex> nrLock(g_nrMutex);
        g_nr.capabilityParams = nullptr;
        g_nr.floatSlotKnown = false;
    }

    ID3D12Device* device = nullptr;

    if (of == nullptr || FAILED(of->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
        return;

    device->Release();

    if (device == g_onDevice || (g_onDevice == nullptr && !Config::Instance()->DlssNrEnabled.value_or_default()))
        return;

    if (g_onDevice != nullptr)
    {
        // Windows has one device for each card. Another pointer to the one that is there is another face of it (ReShade and
        // Streamline put theirs before it), and nothing has changed.
        const LUID here = device->GetAdapterLuid(), there = g_onDevice->GetAdapterLuid();

        if (here.LowPart == there.LowPart && here.HighPart == there.HighPart && g_onDevice->GetDeviceRemovedReason() == S_OK)
            return;

        LOG_WARN("DLSS-NR: the game draws on another device now, everything is made again");
        g_journal.Event("another device: everything is made again");

        // It has left the old one for good, and its last frames with it.
        if (g_onDevice->GetDeviceRemovedReason() == S_OK)
            Sleep(200);

        Shutdown();
    }

    g_onDevice = device;
    g_onDevice->AddRef();
}

// What the game offers by way of exposure, and what has been read from it. For the menu, so a user
// can see whether this game supplies one at all without having to read a log.
ExposureStatus GameExposureStatus()
{
    ExposureStatus s {};
    s.autoFollowing = Config::Instance()->DlssNrWhitePointSource.value_or_default() == 3 &&
                      EffectiveWhitePointSource(*Config::Instance()) == 1;
    s.seenFrames = g_nr.exposureFrames;
    s.offeredNow = g_nr.exposureOfferedNow;
    s.everOffered = g_nr.exposureEverOffered;
    s.exposure = g_nr.gameExposure;
    s.preExposure = g_nr.gamePreExposure;
    s.unreliable = g_nr.exposure.Lost();
    return s;
}

std::optional<double> LastGpuTime() { return g_lastGpuTime; }

float AutoWhitePoint() { return g_nr.autoWhiteValid ? std::exp2(g_nr.autoWhiteLog) : 0.0f; }

float AutoWhiteMeasured() { return g_nr.autoWhiteMeasured; }



void RequestCapture(unsigned int frames)
{
    ClearCaptureDirectory();
    g_capture.request(frames);
}

bool CaptureInProgress() { return g_capture.isActive(); }

CacheStatus GetCacheStatus()
{
    CacheStatus s {};
    s.averageMs = g_avgGpuTime;
    s.asyncOn = g_async.active;
    s.asyncModelMs = g_async.modelMs;
    s.asyncLanded = g_async.landed;
    s.asyncWhy = g_async.why;

    if (g_cache == nullptr)
        return s;

    const auto c = g_cache->GetStatus();
    s.exists = true;
    s.historyValid = c.active;
    s.refreshes = c.refreshes;
    s.cached = c.cached;
    s.framesSinceRefresh = c.framesSinceRefresh;
    s.lastRejected = c.lastRejected;
    s.cumulativeRejected = c.cumulativeRejected;
    s.lastRefreshReason = c.lastRefreshReason;
    s.regime = c.regime;
    s.dumpWritten = c.dumpWritten;
    s.dumpActive = c.dumpActive;
    s.ghostFlags = c.ghostFlags;
    s.intervalNow = c.intervalNow;
    s.printRejected = c.printRejected;
    s.speed = c.speed;
    s.budgetFloor = c.budgetFloor;
    s.costRefresh = c.costRefresh;
    s.costCached = c.costCached;

    static_assert(CacheStatus::kStages == DlssNrEditCache_Dx12::Status::kStages);
    static_assert(CacheStatus::kPulsePhases == DlssNrEditCache_Dx12::Status::kPulsePhases);

    s.pulsePhases = c.pulsePhases;

    for (int i = 0; i < CacheStatus::kPulsePhases; ++i)
        s.pulseStep[i] = c.pulseStep[i];

    for (int i = 0; i < CacheStatus::kStages; ++i)
    {
        s.stageMs[i] = c.stageMs[i];
        s.stageName[i] = DlssNrEditCache_Dx12::StageName(i);
    }

    return s;
}

void StartRecording(double delay, const std::string& notes, unsigned int frames, bool onMotion, bool reference)
{
    std::lock_guard<std::mutex> lock(g_recordMutex);

    if (g_recordAt > 0.0 || g_recordRunning)
        return;

    g_recordNotes = notes;
    g_recordFrames = frames;
    g_recordOnMotion = onMotion;
    g_recordReference = reference;
    g_recordSaid.clear();
    g_recordSaidAt = 0.0;
    g_recordAt = RecordClock() + std::max(delay, 0.01);
}

void StartHunt(const std::string& notes)
{
    std::lock_guard<std::mutex> lock(g_recordMutex);
    g_hunt = {};
    g_hunt.on = true;
    g_hunt.notes = notes;
    g_hunt.nextAt = RecordClock() + 10.0;
    g_huntTaken = 0;
}

void StopHunt()
{
    std::lock_guard<std::mutex> lock(g_recordMutex);
    g_hunt.on = false;
    g_huntTaken = -1;
}

int HuntTaken() { return g_huntTaken; }
int HuntMost() { return Hunt::kMost; }

RecordingStatus GetRecordingStatus()
{
    std::lock_guard<std::mutex> lock(g_recordMutex);
    RecordingStatus s;
    s.running = g_recordRunning;
    s.wait = g_recordAt > 0.0 && !g_recordRunning ? std::max(g_recordAt - RecordClock(), 0.01) : 0.0;
    s.forMotion = g_recordAt > 0.0 && !g_recordRunning && g_recordOnMotion && RecordClock() >= g_recordAt;
    s.said = g_recordSaid;

    // Set in several places: when it was said is when it is first asked for.
    if (g_recordSaid.empty())
        g_recordSaidAt = 0.0;
    else if (g_recordSaidAt <= 0.0)
        g_recordSaidAt = RecordClock();

    s.justSaid = !g_recordSaid.empty() && RecordClock() < g_recordSaidAt + 5.0;
    return s;
}

void RequestCacheDump()
{
    // The dump lives in the cache, and the cache only exists once it has been on. Asking before then
    // is answered in the log rather than silently dropped.
    if (g_cache == nullptr || !Config::Instance()->DlssNrCacheEnabled.value_or_default())
    {
        LOG_WARN("DLSS-NR edit cache dump: turn the edit cache on first");
        return;
    }

    g_cache->RequestDump(Config::Instance()->DlssNrCacheDumpFrames.value_or_default());
}

void Shutdown()
{
    std::lock_guard<std::mutex> nrLock(g_nrMutex);

    AsyncDestroy();
    g_async = AsyncState {};
    DlssNr::Ahead::The().End();
    g_peripheryAhead.reset();

    for (auto& r : g_nrRetired)
    {
        if (r.feature != nullptr && g_nr.release != nullptr)
            g_nr.release(r.feature);

        if (r.resource != nullptr)
            r.resource->Release();
    }

    g_nrRetired.clear();
    DlssNr::Weights::LetGo(true); // the models that go now hold it until they have gone

    if (g_nr.feature != nullptr && g_nr.release != nullptr)
        g_nr.release(g_nr.feature);

    g_nr.feature = nullptr;

    for (void*& f : g_nr.passFeature)
    {
        if (f != nullptr && g_nr.release != nullptr)
            g_nr.release(f);

        f = nullptr;
    }

    if (g_nr.firstSmall != nullptr && g_nr.release != nullptr)
        g_nr.release(g_nr.firstSmall);

    g_nr.firstSmall = nullptr;

    for (ID3D12Resource** r : { &g_nr.firstSmallIn, &g_nr.firstSmallOut })
    {
        if (*r != nullptr)
            (*r)->Release();

        *r = nullptr;
    }

    if (g_preSr.tex != nullptr)
    {
        g_preSr.tex->Release();
        g_preSr.tex = nullptr;
    }

    if (g_nr.passIn != nullptr)
    {
        g_nr.passIn->Release();
        g_nr.passIn = nullptr;
    }

    if (g_nr.passMix != nullptr)
    {
        g_nr.passMix->Release();
        g_nr.passMix = nullptr;
    }

    g_preSr = {};
    DlssNrShot::Shutdown();

    if (g_nr.output != nullptr)
    {
        g_nr.output->Release();
        g_nr.output = nullptr;
    }

    if (g_nr.colorCopy != nullptr)
    {
        g_nr.colorCopy->Release();
        g_nr.colorCopy = nullptr;
    }

    if (g_nr.hdrCopy != nullptr)
    {
        g_nr.hdrCopy->Release();
        g_nr.hdrCopy = nullptr;
    }

    if (g_nr.maskEdited != nullptr)
    {
        g_nr.maskEdited->Release();
        g_nr.maskEdited = nullptr;
    }

    if (g_nr.colorSmall != nullptr)
    {
        g_nr.colorSmall->Release();
        g_nr.colorSmall = nullptr;
    }

    if (g_nr.superUp != nullptr)
    {
        delete g_nr.superUp;
        g_nr.superUp = nullptr;
    }

    if (g_nr.superDown != nullptr)
    {
        delete g_nr.superDown;
        g_nr.superDown = nullptr;
    }

    if (g_nr.outputNative != nullptr)
    {
        g_nr.outputNative->Release();
        g_nr.outputNative = nullptr;
    }

    if (g_nr.heldColor != nullptr)
    {
        g_nr.heldColor->Release();
        g_nr.heldColor = nullptr;
    }
    g_nr.heldActive = false;

    if (g_nr.meter != nullptr)
    {
        g_nr.meter->Release();
        g_nr.meter = nullptr;
    }

    if (g_nr.calib != nullptr)
    {
        g_nr.calib->Release();
        g_nr.calib = nullptr;
    }

    for (auto& r : g_nr.calibReadback)
    {
        if (r != nullptr)
        {
            r->Release();
            r = nullptr;
        }
    }

    g_nr.calibFrames = 0;
    g_nr.calibCount = 0;
    g_nr.calibSuggestion = 0.0f;
    g_nr.calibSteadiness = 0.0f;
    g_nr.calibUsable = false;
    g_nr.calibWhy = "measuring...";

    for (auto& rb : g_nr.meterReadback)
    {
        if (rb != nullptr)
        {
            rb->Release();
            rb = nullptr;
        }
    }

    // The slots these flags describe have just been released, so nothing may vouch for what the next
    // buffers happen to contain. gameExposure is deliberately NOT cleared here: a recreate is a
    // transition within the same scene, and dropping to the slider for a few frames would be the
    // flicker the held value exists to prevent. The user switching the option off is the case where
    // the held value has to go, and that is handled at the edge in Dispatch.
    for (bool& valid : g_nr.meterExposureValid)
        valid = false;

    g_nr.meterFrames = 0;


    if (g_nr.depthClone != nullptr)
    {
        g_nr.depthClone->Release();
        g_nr.depthClone = nullptr;
    }



    if (g_nr.motionClone != nullptr)
    {
        g_nr.motionClone->Release();
        g_nr.motionClone = nullptr;
    }

    g_capture.release();
    g_watch.reset();
    g_watchJudge = {};
    g_cache.reset();
    g_outline.reset();
    g_effectsRetired.clear();
    DlssNrEffects::gpuClock.Release();
    g_steps.Release();
    g_farDepth.reset();
    g_steady.reset();

    for (ID3D12Resource** r : { &g_small.tex, &g_small.before, &g_small.whole })
        if (*r != nullptr)
            (*r)->Release(), *r = nullptr;

    g_small.shader.reset();
    g_small.target = nullptr;
    g_small.part = 1.0f;
    g_hold.reset();
    g_skin.reset();
    g_skinReader = {};
    g_skinFrom = 0;
    g_depthSense.reset();
    g_film.reset();
    g_measureFilm.reset();
    g_turn.reset();
    g_fill.reset();
    g_listen.reset();
    g_turnAt = 0;
    g_farAt = 0;
    g_spread.reset();
    g_cut.at = 0;
    CutPark();
    g_cutWorked = 0;
    g_spreadAhead = false;
    g_spreadBroken = false;
    g_spreadKeptAt = 0;
    g_avgGpuTime = 0.0;
    g_gpuTime.reset();
    g_ngxTime.reset();
    g_lastNgxTime.reset();
    g_lastGpuTime.reset();

    g_compose.reset();
    g_periphery.reset();
    g_replay.LetGo();

    for (auto& lab : g_labs)
        lab.LetGo();

    ExposureScan::Shutdown();
    auto& p = g_privCreate;

    for (IUnknown* made : { (IUnknown*) p.list, (IUnknown*) p.alloc, (IUnknown*) p.fence, (IUnknown*) p.queue })
        if (made != nullptr)
            made->Release();

    if (p.done != nullptr)
        CloseHandle(p.done);

    p = PrivateCreator {};

    // Nothing is left of what was here: it starts as on the first frame.
    for (auto& r : g_nrRetired)
    {
        if (r.feature != nullptr && g_nr.release != nullptr)
            g_nr.release(r.feature);

        if (r.resource != nullptr)
            r.resource->Release();
    }

    g_nrRetired.clear();
    DlssNr::Weights::LetGo(true);
    g_nr.capabilityParams = nullptr;
    g_nr.floatSlotKnown = false;
    g_nr.width = g_nr.height = g_nr.workWidth = g_nr.workHeight = 0;
    g_nr.reset = true;
    g_nr.failed = false;
    g_nr.reason = "";
    g_stops = g_passFails = 0;

    if (g_onDevice != nullptr)
        g_onDevice->Release();

    g_onDevice = nullptr;
}
} // namespace DlssNr

namespace DlssNr
{
// FGSync. Frame generation places its frames from the time of the frame it was handed. With the edit cache the
// frame the model runs on is the long one, one in N, so the generated frames around it were placed from a time
// that matched neither it nor its neighbours. Averaged over the last N frames -- N the cache's interval right
// now -- the periodic spike cancels and the time is the cycle's own. Called once per frame-generation dispatch.
float SyncFrameTime(float ms)
{
    static float ring[16] = {};
    static unsigned int head = 0;
    static unsigned int filled = 0;

    if (!Config::Instance()->DlssNrFGSync.value_or_default() || ms <= 0.0f)
    {
        filled = 0;
        return ms;
    }

    ring[head] = ms;
    head = (head + 1) % 16;
    filled = std::min(filled + 1, 16u);

    const CacheStatus cs = GetCacheStatus();
    const unsigned int n = cs.exists && cs.historyValid ? std::min(std::clamp(cs.intervalNow, 1u, 16u), filled) : 1u;

    if (n <= 1)
        return ms;

    float sum = 0.0f;

    for (unsigned int i = 0; i < n; ++i)
        sum += ring[(head + 16 - 1 - i) % 16];

    return sum / (float) n;
}
} // namespace DlssNr
