#include "pch.h"

#include "DlssNr_EditCache_Dx12.h"
#include "DlssNr_Effects.h"
#include "DlssNr_Barriers.h"
#include <optional>
#include "DlssNr_Turn_Dx12.h"
#include "DlssNr_Fill_Dx12.h"
#include <dlssnr/DlssNr_Clip.h>
#include <dlssnr/DlssNr_Made.h>
#include <atomic>
#include <memory>
#include <thread>
#include <dlssnr/DlssNr_GpuTrace.h>

#include <Config.h>
#include <State.h>
#include <Util.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <fstream>

#include "precompile/DlssNr_Cache_Shader.h"
#include "precompile/DlssNr_Cache_Steps_Shader.h"

static const char* kReferenceHlsl = R"(
// A frame of a reference recording, at half its size: the game's picture, what the model changes in it, and where
// everything is. Its own small shader, so a cache.hlsl beside OptiScaler does not get in its way.
cbuffer Params : register(b0)
{
    uint  gMode;
    uint  gWidth;
    uint  gHeight;
    uint  gDepthW;
    uint  gDepthH;
    uint  gMotionW;
    uint  gMotionH;
    float gMvScaleX;
    float gMvScaleY;
    uint  gDepthInverted;
    float gEpsilon;
    float gDepthTol;
    float gColourTol;
    float gHighDecay;
    float gRefreshBlend;
    uint  gHistValid;
    float gLowGain;
    float gHighGain;
    uint  gBilateral;
    uint  gDebugView;
    uint  gStatsSlot;
    uint  gAccReset;
    uint  gPassthrough;
    float gJbuSigma;
    uint  gSrcW;
    uint  gSrcH;
    uint  gFrameIndex;
    uint  gUseGameExposure;
    float gExposurePreMul;
};
Texture2D<float4> Colour : register(t2);
Texture2D<float4> Depth : register(t3);
Texture2D<float4> Motion : register(t4);
Texture2D<float4> Model : register(t5);
Texture2D<float4> GameDepth : register(t6);
Texture2D<float4> Exposure : register(t10);
SamplerState Smooth : register(s0);
RWTexture2D<float4> OutGame : register(u0);
RWTexture2D<float4> OutPlace : register(u1);
RWTexture2D<float4> OutChange : register(u3);

float Far(float d, uint inverted) { return inverted != 0 ? 1.0 / max(d, 1e-7) : 1.0 / max(1.0 - d, 1e-7); }

[numthreads(8, 8, 1)]
void Reference(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gWidth || id.y >= gHeight) return;
    float white = max(gEpsilon * 512.0, 1e-4);
    if (gUseGameExposure != 0)
    {
        float e = Exposure.Load(int3(0, 0, 0)).r;
        if (e > 1e-6 && e < 1e6) white = clamp(gExposurePreMul / e, 0.01, 4096.0);
    }
    float eps = white / 512.0;

    uint2 full;
    Colour.GetDimensions(full.x, full.y);
    float3 game = 0.0, model = 0.0;
    // The mean of what lies under it: four texels at half size, nine and more below.
    for (uint k = 0; k < 9; ++k)
    {
        float2 at = (float2(id.xy) + (float2(k % 3, k / 3) + 0.5) / 3.0) / float2(gWidth, gHeight);
        game += max(Colour.SampleLevel(Smooth, at, 0).rgb, 0.0) / 9.0;
        model += max(Model.SampleLevel(Smooth, at, 0).rgb, 0.0) / 9.0;
    }
    OutGame[id.xy] = float4(game, 1.0);
    OutChange[id.xy] = float4(saturate(log2((model + eps) / (game + eps)) / 8.0 + 0.5), 1.0);

    // Of one spot, not of four: a mean between two surfaces is neither.
    float2 uv = (id.xy + 0.5) / float2(gWidth, gHeight);
    int2 d = clamp(int2(uv * float2(gDepthW, gDepthH)), 0, int2(gDepthW, gDepthH) - 1);
    int2 m = clamp(int2(uv * float2(gMotionW, gMotionH)), 0, int2(gMotionW, gMotionH) - 1);
    float2 move = Motion.Load(int3(m, 0)).xy * float2(gMvScaleX, gMvScaleY) / float2(gMotionW, gMotionH);
    OutPlace[id.xy] = float4(move, log2(Far(Depth.Load(int3(d, 0)).r, gDepthInverted)), log2(Far(GameDepth.Load(int3(d, 0)).r, gSrcH)));
}

// The periphery's curve, as in DlssNr_Periphery_Dx12.cpp (from Optimizer FPS for DLSS5, Copyright (c) 2026 Yuri Grib, MIT).
float PackR(float r, float c, float w)
{
    if (r <= c) return r;
    float k = (w - c) / (1.0 - c);
    if (r > 1.0) return w + (r - 1.0) * k * k;
    float t = (r - c) / (1.0 - c);
    return c + (w - c) * t / (k + (1.0 - k) * t);
}
float2 ToPacked(float2 uv)
{
    float2 centre = float2(gMvScaleX, gMvScaleY), work = float2(gDepthTol, gColourTol), zone = float2(gHighDecay, gRefreshBlend);
    float2 d = (uv - 0.5) * 2.0 / zone;
    return 0.5 + 0.5 * sign(d) * float2(PackR(abs(d.x), centre.x, work.x), PackR(abs(d.y), centre.y, work.y)) / work;
}

// A pass before the last: what it added to the picture the model is shown (Colour), which is what the next one starts from.
// The square root, with its sign: small changes keep their steps.
[numthreads(8, 8, 1)]
void ReferencePass(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gWidth || id.y >= gHeight) return;
    uint2 full;
    Colour.GetDimensions(full.x, full.y);
    float3 added = 0.0;
    for (uint k = 0; k < 4; ++k)
    {
        float2 at = (float2(id.xy) + 0.25 + 0.5 * float2(k & 1, k >> 1)) / float2(gWidth, gHeight);
        if (gHistValid != 0)
        {
            // Nothing beyond the zone: the model has not seen it.
            at = ToPacked(at);
            if (all(at >= 0.0) && all(at <= 1.0))
                added += (Model.SampleLevel(Smooth, at, 0).rgb - Colour.SampleLevel(Smooth, at, 0).rgb) * 0.25;
            continue;
        }
        int3 t = int3(min(uint2(at * float2(full)), full - 1), 0);
        added += (Model.Load(t).rgb - Colour.Load(t).rgb) * 0.25;
    }
    OutChange[id.xy] = float4(saturate(sign(added) * sqrt(abs(added)) * 0.5 + 0.5), 1.0);
}
)";

namespace
{
void Barrier(ID3D12GraphicsCommandList* cmd, ID3D12Resource* res, D3D12_RESOURCE_STATES from,
             D3D12_RESOURCE_STATES to)
{
    DlssNrEffects::barriers.Add(cmd, res, from, to);
}

constexpr D3D12_RESOURCE_STATES kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr D3D12_RESOURCE_STATES kSrv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

ID3D12Resource* CreateTexture(ID3D12Device* device, DXGI_FORMAT format, unsigned int width, unsigned int height,
                              bool uav, D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC desc {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = std::max(width, 1u);
    desc.Height = std::max(height, 1u);
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;

    ID3D12Resource* res = DlssNr::Ahead::The().Take(device, desc, state);

    if (res == nullptr && FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                                 IID_PPV_ARGS(&res))))
        return nullptr;

    res->SetName(L"DLSS 5 edit cache");
    return res;
}

ID3D12Resource* CreateReadback(ID3D12Device* device, unsigned long long bytes)
{
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_READBACK;

    D3D12_RESOURCE_DESC desc {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ID3D12Resource* res = nullptr;

    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&res))))
        return nullptr;

    return res;
}

// The format a shader may read a resource as. Depth formats and the typeless families the guides
// arrive in need naming explicitly: a view of D32_FLOAT is not a thing, R32_FLOAT is.
DXGI_FORMAT ReadableFormat(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return f;
    }
}

void MakeSrv(ID3D12Device* device, ID3D12Resource* res, D3D12_CPU_DESCRIPTOR_HANDLE handle,
             DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, UINT plane = 0)
{
    const D3D12_RESOURCE_DESC desc = res->GetDesc();

    D3D12_SHADER_RESOURCE_VIEW_DESC v {};
    v.Format = format != DXGI_FORMAT_UNKNOWN ? format : ReadableFormat(desc.Format);
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Texture2D.MipLevels = 1;
    v.Texture2D.PlaneSlice = plane;
    device->CreateShaderResourceView(res, &v, handle);
}

void MakeUav(ID3D12Device* device, ID3D12Resource* res, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    const D3D12_RESOURCE_DESC desc = res->GetDesc();

    D3D12_UNORDERED_ACCESS_VIEW_DESC v {};
    v.Format = ReadableFormat(desc.Format);
    v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    v.Texture2D.MipSlice = 0;
    device->CreateUnorderedAccessView(res, nullptr, &v, handle);
}

unsigned int Groups(unsigned int n) { return (n + 7u) / 8u; }

unsigned int LevelDim(unsigned int full, unsigned int level)
{
    unsigned int s = full;

    for (unsigned int i = 0; i <= level; ++i)
        s = (s + kDlssNrCachePyramidStep - 1) / kDlssNrCachePyramidStep;

    return std::max(s, 1u);
}

// A .npy file: the format numpy reads natively, so the measurement script needs nothing else.
bool WriteNpy(const std::filesystem::path& path, const char* descr, unsigned int height, unsigned int width,
              unsigned int channels, const unsigned char* data, size_t bytesPerRow, size_t rowPitch)
{
    std::ofstream f(path, std::ios::binary);

    if (!f)
        return false;

    char dict[256];
    snprintf(dict, sizeof(dict), "{'descr': '%s', 'fortran_order': False, 'shape': (%u, %u, %u), }", descr,
             height, width, channels);

    std::string header(dict);
    const size_t preamble = 10; // magic (6) + version (2) + header length (2)
    size_t total = preamble + header.size() + 1;
    const size_t pad = (64 - (total % 64)) % 64;
    header.append(pad, ' ');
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
} // namespace

DlssNrEditCache_Dx12::DlssNrEditCache_Dx12(ID3D12Device* device) : Shader_Dx12("DLSS-NR edit cache", device)
{
    if (device == nullptr)
        return;

    D3D12_STATIC_SAMPLER_DESC sampler {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    if (!SetupRootSignature(device, kSrvCount, kUavCount, 1, 0, 0, 1, &sampler))
    {
        LOG_ERROR("[{0}] Failed to set up the root signature", _name);
        return;
    }

    D3D12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(DlssNrCacheConstants));
    auto heapProps = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);

    for (auto& cb : _constantBuffers)
    {
        if (FAILED(device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&cb))))
        {
            LOG_ERROR("[{0}] Could not create a constant buffer", _name);
            return;
        }
    }

    if (!CreateComputePipeline(device, &_pipelineState, DlssNrCache_cso, sizeof(DlssNrCache_cso), nullptr))
    {
        LOG_ERROR("[{0}] Failed to create the compute pipeline", _name);
        return;
    }

    // The steps every frame takes, each compiled alone: the shader that holds them all asks for the registers of the
    // largest whatever it runs, so the GPU had fewer of the small ones at work at once. The same code, the same picture.
    for (const auto& step : DlssNrCacheSteps)
        if (step.mode < kSteps && !CreateComputePipeline(device, &_steps[step.mode], step.code, step.size, nullptr))
            _steps[step.mode] = nullptr;

    // One from a file takes its place, for tuning.
    if (ID3D12PipelineState* builtIn = ReloadShader(); builtIn != nullptr)
        builtIn->Release();

    // Stand-ins for the slots a mode does not use. An unbound descriptor is a read from nothing.
    _dummySrv = CreateTexture(device, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 1, false, kSrv);
    _dummyUav = CreateTexture(device, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 1, true, kUav);

    if (_dummySrv == nullptr || _dummyUav == nullptr)
    {
        LOG_ERROR("[{0}] Could not create the stand-in textures", _name);
        return;
    }

    _init = InitHeaps(device, _frameHeaps, DLSSNR_CACHE_NUM_OF_HEAPS);

    if (_init)
        LOG_INFO("DLSS-NR edit cache: shader ready");
}

// The shader as dlssnr-effects\\cache.hlsl has it, or the built in one. Returns the one it replaces, which the GPU may still be
// running; null when nothing changed.
ID3D12PipelineState* DlssNrEditCache_Dx12::ReloadShader()
{
    ID3DBlob* own = DlssNrEffects::FromFile("cache", "CSMain");

    if (own == nullptr && !_shaderFromFile)
        return nullptr;

    ID3D12PipelineState* made = nullptr;
    const void* code = own != nullptr ? own->GetBufferPointer() : (const void*) DlssNrCache_cso;
    const size_t size = own != nullptr ? own->GetBufferSize() : sizeof(DlssNrCache_cso);
    const bool ok = CreateComputePipeline(_device, &made, code, size, nullptr) && made != nullptr;

    if (own != nullptr)
        own->Release();

    if (!ok)
        return nullptr;

    _shaderFromFile = own != nullptr;
    ID3D12PipelineState* old = _pipelineState;
    _pipelineState = made;
    return old;
}

DlssNrEditCache_Dx12::~DlssNrEditCache_Dx12()
{
    ReleaseAll(true);
    DumpRelease();

    for (auto& cb : _constantBuffers)
        SAFE_RELEASE(cb);

    SAFE_RELEASE(_dummySrv);
    SAFE_RELEASE(_dummyUav);
    SAFE_RELEASE(_stampHeap);
    SAFE_RELEASE(_stampReadback);
    SAFE_RELEASE(_referencePipeline);
    SAFE_RELEASE(_referencePassPipeline);

    for (auto& step : _steps)
        SAFE_RELEASE(step);
}

void DlssNrEditCache_Dx12::Park(ID3D12Resource*& res)
{
    if (res == nullptr)
        return;

    // Retired, not released: with frame generation the GPU may be several frames behind this.
    _retired.push_back({ res, 32 });
    res = nullptr;
}

void DlssNrEditCache_Dx12::TickRetired()
{
    for (size_t i = 0; i < _retired.size();)
    {
        if (--_retired[i].framesLeft > 0)
        {
            ++i;
            continue;
        }

        _retired[i].resource->Release();
        _retired.erase(_retired.begin() + i);
    }
}

void DlssNrEditCache_Dx12::ReleaseAll(bool immediately)
{
    _finalValid = false;
    _lawValid = false;
    _lawIsSrv = false;

    // The pre-SR copy target belongs to the caller and is not here.
    ID3D12Resource** all[] = { &_finalRaw,     &_finalHist[0], &_finalHist[1], &_histTarget[0], &_histTarget[1],
                               &_histEdit[0],  &_histEdit[1],  &_histGuide[0], &_histGuide[1],  &_level[0],
                               &_level[1],     &_level[2],     &_levelGuide,   &_stats,         &_modelUp,      &_modelUpOther,
                               &_accMv[0],     &_accMv[1],     &_histPrint[0], &_histPrint[1],  &_histMeta[0],
                               &_histMeta[1],  &_context,      &_contextPrev,  &_guideSum[0],   &_guideSum[1],
                               &_guideCoef[0], &_dilatedMv,    &_stir,         &_drift[0],     &_drift[1],     &_seek[0],      &_seek[1],      &_learnNow,     &_lawSum[0],
                               &_lawSum[1],    &_law,          &_regNow,       &_regPrev,
                               &_guideCoef[1], &_guidedOut,    &_levelGuideCoarse[0], &_levelGuideCoarse[1],
                               &_asyncWarp,    &_pulse[0],     &_pulse[1],     &_pulseStats,
                               &_turnEdit,     &_turnGuide,    &_fillLow,
                                &_fillFresh[0], &_fillFresh[1],
                               &_fillSurface,  &_fillEven,     &_hueCounts,    &_hueSum[0],    &_hueSum[1],    &_hueKnown };

    _heardAt = 0;
    _corrected = nullptr;

    for (ID3D12Resource*& r : _ear)
    {
        if (immediately)
        {
            SAFE_RELEASE(r);
        }
        else
        {
            Park(r);
        }
    }

    for (ID3D12Resource** r : all)
    {
        if (immediately)
        {
            SAFE_RELEASE(*r);
        }
        else
        {
            Park(*r);
        }
    }

    for (unsigned int i = 0; i < kDlssNrCacheStatSlots; ++i)
    {
        if (immediately)
        {
            SAFE_RELEASE(_statsReadback[i]);
        }
        else
        {
            Park(_statsReadback[i]);
        }

        _statsPending[i] = false;
    }

    for (unsigned int i = 0; i < kPulseSlots; ++i)
    {
        if (immediately)
        {
            SAFE_RELEASE(_pulseReadback[i]);
        }
        else
        {
            Park(_pulseReadback[i]);
        }

        _pulseFrame[i] = 0;
    }

    _pulsePrevValid = false;

    if (immediately)
    {
        for (auto& r : _retired)
            r.resource->Release();

        _retired.clear();
    }

    _width = _height = 0;
    _accWidth = _accHeight = 0;
    _accFormat = DXGI_FORMAT_UNKNOWN;
    _accInModelState = false;
    _historyValid = false;
}

bool DlssNrEditCache_Dx12::EnsureResources(ID3D12Device* device, unsigned int width, unsigned int height,
                                           DXGI_FORMAT format)
{
    if (_width == width && _height == height && _format == format && _histEdit[0] != nullptr)
        return true;

    if (_width != 0)
        LOG_INFO("DLSS-NR edit cache: {}x{} -> {}x{}, rebuilding", _width, _height, width, height);

    ReleaseAll(false);

    for (unsigned int i = 0; i < 2; ++i)
    {
        _histEdit[i] = CreateTexture(device, DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, true, kUav);
        // 32-bit depth: the tolerance is relative and a few percent, which half floats only just carry.
        _histGuide[i] = CreateTexture(device, DXGI_FORMAT_R32G32_FLOAT, width, height, true, kUav);
        _histTarget[i] = CreateTexture(device, DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, true, kUav);
    }

    for (unsigned int l = 0; l < kDlssNrCachePyramidLevels; ++l)
        _level[l] = CreateTexture(device, DXGI_FORMAT_R16G16B16A16_FLOAT, LevelDim(width, l), LevelDim(height, l),
                                  true, kUav);

    _levelGuide = CreateTexture(device, DXGI_FORMAT_R32G32_FLOAT, LevelDim(width, 0), LevelDim(height, 0), true, kUav);

    for (auto& h : _finalHist)
        h = CreateTexture(device, DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, true, kUav);
    _stats = CreateTexture(device, DXGI_FORMAT_R32_UINT, kDlssNrCacheStatsWidth, kDlssNrCacheStatRows, true, kUav);

    for (auto& rb : _statsReadback)
        rb = CreateReadback(device, 256 * kDlssNrCacheStatRows);

    bool ok = _stats != nullptr && _levelGuide != nullptr && _finalHist[0] != nullptr &&
              _finalHist[1] != nullptr;

    for (unsigned int i = 0; i < 2; ++i)
        ok = ok && _histEdit[i] != nullptr && _histGuide[i] != nullptr && _histTarget[i] != nullptr;

    for (auto* l : _level)
        ok = ok && l != nullptr;

    for (auto* rb : _statsReadback)
        ok = ok && rb != nullptr;

    if (!ok)
    {
        LOG_ERROR("DLSS-NR edit cache: could not allocate its textures at {}x{}", width, height);
        ReleaseAll(false);
        return false;
    }

    _width = width;
    _height = height;
    _format = format;
    _historyValid = false;
    _accReset = true;
    return true;
}

bool DlssNrEditCache_Dx12::EnsureAccumulator(ID3D12Device* device, ID3D12Resource* motion)
{
    const D3D12_RESOURCE_DESC md = motion->GetDesc();
    const DXGI_FORMAT readable = ReadableFormat(md.Format);

    // The game's own precision where it is a two-channel float, so the model reads what it would have.
    const DXGI_FORMAT want = (readable == DXGI_FORMAT_R32G32_FLOAT) ? DXGI_FORMAT_R32G32_FLOAT
                                                                    : DXGI_FORMAT_R16G16_FLOAT;

    // A change of the motion texture's shape retires the accumulator.
    if (_accWidth != (unsigned int) md.Width || _accHeight != md.Height || _accFormat != want)
    {
        for (auto*& a : _accMv)
            Park(a);

        _accInModelState = false;
        _accWidth = (unsigned int) md.Width;
        _accHeight = md.Height;
        _accFormat = want;
        _accReset = true;
    }

    if (_accMv[0] != nullptr && _accMv[1] != nullptr)
        return true;

    for (auto*& a : _accMv)
    {
        Park(a);
        a = CreateTexture(device, want, (unsigned int) md.Width, md.Height, true, kUav);
    }

    if (_accMv[0] == nullptr || _accMv[1] == nullptr)
    {
        Park(_accMv[0]);
        Park(_accMv[1]);
        return false;
    }

    _accReset = true;
    return true;
}

// Anti-ghosting resources, for the switches that need them and no more. A switch that cannot get its
// memory is turned off for the frame -- the cache as it was -- rather than failing the pass.
bool DlssNrEditCache_Dx12::EnsureGhostResources(ID3D12Device* device)
{
    const bool print = (_ghostFlags & DlssNrCacheGhost_Fingerprint) != 0;
    const bool meta = (_ghostFlags & (DlssNrCacheGhost_Fingerprint | DlssNrCacheGhost_Aging | DlssNrCacheGhost_Guided)) != 0;
    // The surroundings serve the fingerprint and the anti pop-in, which keeps last frame's too.
    const bool context = (print && (_ghostFlags & DlssNrCacheGhost_Context) != 0) || _antiPopStep > 0.0f;
    const bool guided = (_ghostFlags & DlssNrCacheGhost_Guided) != 0;
    const bool surface = (_ghostFlags & DlssNrCacheGhost_SurfaceFill) != 0;

    auto want = [&](ID3D12Resource*& res, bool needed, DXGI_FORMAT format, unsigned int w, unsigned int h)
    {
        if (!needed)
        {
            Park(res);
            return true;
        }

        if (res == nullptr)
            res = CreateTexture(device, format, w, h, true, kUav);

        return res != nullptr;
    };

    const unsigned int hw = (_width + 1) / 2;
    const unsigned int hh = (_height + 1) / 2;
    bool ok = true;

    for (unsigned int i = 0; i < 2; ++i)
    {
        ok &= want(_histPrint[i], print, DXGI_FORMAT_R16G16B16A16_FLOAT, _width, _height);
        ok &= want(_histMeta[i], meta, DXGI_FORMAT_R16G16B16A16_FLOAT, _width, _height);
        ok &= want(_guideSum[i], guided, DXGI_FORMAT_R32G32B32A32_FLOAT, hw, hh);
        ok &= want(_guideCoef[i], guided, DXGI_FORMAT_R16G16B16A16_FLOAT, hw, hh);
        ok &= want(_levelGuideCoarse[i], surface, DXGI_FORMAT_R32G32_FLOAT, LevelDim(_width, i + 1),
                   LevelDim(_height, i + 1));
    }

    ok &= want(_context, context, DXGI_FORMAT_R16G16B16A16_FLOAT, LevelDim(_width, 0), LevelDim(_height, 0));
    ok &= want(_contextPrev, context, DXGI_FORMAT_R16G16B16A16_FLOAT, LevelDim(_width, 0), LevelDim(_height, 0));
    ok &= want(_guidedOut, guided, DXGI_FORMAT_R16G16B16A16_FLOAT, _width, _height);

    if (!ok)
    {
        LOG_ERROR("DLSS-NR edit cache: no memory for the anti-ghosting textures at {}x{}; they stand aside", _width,
                  _height);

        for (unsigned int i = 0; i < 2; ++i)
        {
            Park(_histPrint[i]);
            Park(_histMeta[i]);
            Park(_guideSum[i]);
            Park(_guideCoef[i]);
            Park(_levelGuideCoarse[i]);
        }

        Park(_context);
        Park(_contextPrev);
        Park(_guidedOut);
        _ghostFlags = 0;
        _antiPopStep = 0.0f;
    }

    return ok;
}

void DlssNrEditCache_Dx12::Invalidate()
{
    _finalValid = false;
    _historyValid = false;
    _accReset = true;
}

bool DlssNrEditCache_Dx12::BeginFrame(const Config& cfg, ID3D12Device* device, unsigned int width,
                                      unsigned int height, DXGI_FORMAT format, bool reset, bool preSr, bool async,
                                      bool asyncBusy)
{
    ++_frame;
    _exposure = nullptr;
    _async = async;

    if (!async)
        Park(_asyncWarp);
    TickRetired();
    _contextPrevValid = false; // set again by this frame's ContextPass, if it runs
    _dilatedReady = false;     // set again by this frame's DilatePass
    _stirReady = false;
    _turnSince = 0;
    _dilatedLast = _dilatedKept && _frame == _keptAt + 1;
    _stirLast = _stirKept && _frame == _keptAt + 1;

    if (!EnsureResources(device, width, height, format))
        return true; // cannot cache: run the model, which is what off would do

    ConsumeStats();

    // The overlay's timings: only measured while they are shown.
    _timing = cfg.DlssNrShowStats.value_or_default();

    if (_timing)
    {
        ConsumeStamps();
        ConsumePulse();
    }
    else
        std::fill(std::begin(_stageSeen), std::end(_stageSeen), false);

    // Latched once so every pass of this frame agrees, however the menu moves mid-frame.
    _depthTol = std::clamp(cfg.DlssNrCacheDepthTolerance.value_or_default(), 0.005f, 1.0f);
    _colourTol = std::clamp(cfg.DlssNrCacheColourTolerance.value_or_default(), 0.05f, 8.0f);
    _highDecay = std::clamp(cfg.DlssNrCacheHighDecay.value_or_default(), 0.0f, 1.0f);
    _refreshBlend = std::clamp(cfg.DlssNrCacheRefreshBlend.value_or_default(), 0.05f, 1.0f);
    _lowGain = std::clamp(cfg.DlssNrCacheLowGain.value_or_default(), 0.0f, 4.0f);
    _highGain = std::clamp(cfg.DlssNrCacheHighGain.value_or_default(), 0.0f, 4.0f);
    _bilateral = cfg.DlssNrCacheBilateral.value_or_default();
    _stabilize = std::clamp(cfg.DlssNrCacheStabilize.value_or_default(), 0.0f, 4.0f);
    _despeckle = cfg.DlssNrCacheDespeckle.value_or_default();
    // Before the upscaler, the high band's temporal blend and the keyframe crossfade (below) stand aside.
    // Each model answer there belongs to one jitter -- the scene sampled a fraction of a pixel elsewhere
    // -- so blending two answers lays two copies of the detail a fraction of a pixel apart, and the
    // upscaler, whose own accumulation already does this job properly, averages them into blur
    // (measured in Control: detail x1.05 with them, x1.15 without, against x1.20 for vanilla).
    // The regional light (luminance stability) is broad enough not to care, and stays.
    _temporal = preSr ? 0.0f : std::clamp(cfg.DlssNrCacheTemporal.value_or_default(), 0.0f, 0.9f);
    _noiseAware = cfg.DlssNrCacheNoiseAware.value_or_default();
    _lowTemporal = std::clamp(cfg.DlssNrCacheLowTemporal.value_or_default(), 0.0f, 0.95f);
    _softRefresh = cfg.DlssNrCacheSoftRefresh.value_or_default();

    // Anti light pop-in: a rate in stops per second, turned into this frame's step with the real time
    // between frames (smoothed), so the fade takes the same time at 40 fps as at 120.
    {
        LARGE_INTEGER now, freq;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&freq);

        if (_lastBeginTicks != 0)
        {
            const double dt = std::clamp((double) (now.QuadPart - _lastBeginTicks) / (double) freq.QuadPart,
                                         1.0 / 500.0, 1.0 / 10.0);
            _frameSeconds = _frameSeconds * 0.9 + dt * 0.1;
        }

        _lastBeginTicks = now.QuadPart;

        const float rate = std::clamp(cfg.DlssNrCacheAntiPopRate.value_or_default(), 0.1f, 20.0f);
        _antiPopStep = cfg.DlssNrCacheAntiPop.value_or_default() ? rate * (float) _frameSeconds : 0.0f;
    }
    _debugView = cfg.DlssNrCacheDebugView.value_or_default();
    _modelHistory = cfg.DlssNrCacheModelHistory.value_or_default();

    // Anti-ghosting. A change of switches changes what the history holds, so it starts again from a
    // model run rather than reading a fingerprint or an age that was never written.
    uint32_t ghost = 0;

    if (cfg.DlssNrCacheFingerprint.value_or_default())
    {
        ghost |= DlssNrCacheGhost_Fingerprint;

        if (cfg.DlssNrCacheContext.value_or_default())
            ghost |= DlssNrCacheGhost_Context;
    }

    if (cfg.DlssNrCacheSurfaceFill.value_or_default())
        ghost |= DlssNrCacheGhost_SurfaceFill;

    if (cfg.DlssNrCacheAging.value_or_default())
    {
        ghost |= DlssNrCacheGhost_Aging;

        if (cfg.DlssNrCacheAgeNeutral.value_or_default())
            ghost |= DlssNrCacheGhost_AgeNeutral;
    }

    if (cfg.DlssNrCacheGuided.value_or_default())
        ghost |= DlssNrCacheGhost_Guided;

    // With the model on every frame nothing is ever carried: the anti-ghosting would only cost time (the
    // anti pop-in, which acts on the model's own answers, stays). In the background it is never every frame.
    const unsigned int intervalFloor = async ? kAsyncMinInterval : 1u;

    // A fractional pace replaces the interval and everything that adapts it. Not with the background model.
    const float pace = async ? 0.0f : std::clamp(cfg.DlssNrPace.value_or_default(), 0.0f, 8.0f);
    const bool paced = pace > 1.0f;
    _paceNow = paced ? pace : 0.0f;
    const unsigned int configured =
        paced ? (unsigned int) ceilf(pace) : std::clamp(cfg.DlssNrCacheInterval.value_or_default(), 1u, 16u);

    if (std::max(configured, intervalFloor) <= 1)
        ghost = 0;

    _ghostFlags = ghost;
    EnsureGhostResources(device);

    if (_ghostFlags != _ghostFlagsLast)
    {
        _historyValid = false;
        _ghostFlagsLast = _ghostFlags;
    }

    _printTol = std::clamp(cfg.DlssNrCacheFingerprintTolerance.value_or_default(), 0.02f, 4.0f);
    _ageHalfLife = std::clamp(cfg.DlssNrCacheAgeHalfLife.value_or_default(), 0.5f, 64.0f);
    _guidedStrength = std::clamp(cfg.DlssNrCacheGuidedStrength.value_or_default(), 0.0f, 1.0f);
    _crossfadeFrames = std::min(cfg.DlssNrCacheCrossfadeFrames.value_or_default(), 16u);
    _adaptiveSpeed = cfg.DlssNrCacheAdaptiveSpeed.value_or_default();
    _adaptiveMin = std::max(std::clamp(cfg.DlssNrCacheAdaptiveMin.value_or_default(), 1u, 16u), intervalFloor);
    _motionPriority = std::clamp(cfg.DlssNrCacheMotionPriority.value_or_default(), 0.0f, 1.0f);
    _budgetMs = std::clamp(cfg.DlssNrCacheBudgetMs.value_or_default(), 0.0f, 100.0f);
    _stillMax = std::clamp(cfg.DlssNrCacheStillMax.value_or_default(), 4u, 16u);
    _stillHold = cfg.DlssNrCacheStillHold.value_or_default();

    const unsigned int interval = std::max(configured, intervalFloor);
    const bool adaptive = !paced && cfg.DlssNrCacheAdaptive.value_or_default();
    const float threshold = std::clamp(cfg.DlssNrCacheAdaptiveThreshold.value_or_default(), 0.001f, 1.0f);
    const bool bySpeed = adaptive && _adaptiveSpeed && interval > 1;

    const char* why = nullptr;

    if (paced)
        _paceCredit = std::min(_paceCredit + 1.0f / pace, 2.0f);

    // Steady in motion: past its end speed the edit is given back to the game's frame anyway, so the model's answer
    // is barely seen -- it runs one frame in eight there, and at its usual cadence the moment the view slows. The
    // speed is the frame's mean motion at this pass's size, each pixel counted up to 32 pixels (the counter's
    // range): the mean never quite reaches 30, so it engages at 80% of the end speed and at most 24, and lets go
    // a fifth lower, so it does not flicker on and off at the edge.
    const float fastAt = std::clamp(cfg.DlssNrMotionFadeEnd.value_or_default() * 0.8f, 1.0f, 24.0f);
    const bool fastFaded = !paced && cfg.DlssNrMotionFadeSkipModel.value_or_default() &&
                           cfg.DlssNrMotionFade.value_or_default() >= 0.75f && _speed >= 0.0f &&
                           _speed >= (_fastFaded ? fastAt * 0.8f : fastAt);
    const auto pickInterval = [&]() {
        const unsigned int n = bySpeed ? SpeedInterval(interval) : EffectiveInterval(interval, adaptive, threshold);
        return fastFaded ? std::max(n, 8u) : n;
    };

    if (fastFaded != _fastFaded)
    {
        _fastFaded = fastFaded;
        LOG_INFO("DLSS-NR edit cache: {} ({:.1f} px per frame)",
                 fastFaded ? "fast turn, the model runs one frame in eight" : "the view slowed, the model's cadence is back",
                 _speed);
    }

    if (asyncBusy)
    {
        // CacheAsync: an answer is on its way, and nothing starts another run until it has landed. The cadence
        // is still followed, for the overlay and the speed regime.
        _intervalNow = pickInterval();
    }
    else if (!_historyValid)
        why = "no history";
    else if (_refreshNext)
        why = "the model's queue was behind last frame";
    else if (reset)
        why = "the game or the model reset";
    else if (_dumpWanted > 0 && !_dumpObserve)
        why = "measurement dump";
    else if (paced)
    {
        _intervalNow = interval;

        if (_paceCredit >= 0.999f)
            why = "pace";
    }
    else if (_frame - _lastRefresh >= (_intervalNow = pickInterval()))
        why = fastFaded       ? "interval (fast turn, given back: slower)"
              : _regime == 0 ? "interval (still: slower)"
              : _regime == 2 ? "interval (fast motion: faster)"
                             : "interval";
    else if (bySpeed && !fastFaded && _frame - _lastRefresh >= _floorNow && _staleNow >= threshold)
        why = "too much of the edit rejected";

    // Keyframe crossfade step for this frame: the share of the remaining way to the model's latest answer,
    // so the shown edit reaches it exactly when the model runs next -- or, with CrossfadeFrames, within
    // that many frames: at long intervals a walk over the whole of it kept the previous answer on screen
    // for up to twice the interval, which is a trail of its own.
    _crossfadeOn = cfg.DlssNrCacheCrossfade.value_or_default() && !preSr;
    const unsigned int intervalNow = std::max(1u, _intervalNow);
    const unsigned int span = _crossfadeFrames > 0 ? std::min(intervalNow, _crossfadeFrames) : intervalNow;
    const unsigned int since = (unsigned int) (_frame - _lastRefresh);
    _crossfadeSpan = span;

    if (why == nullptr)
    {
        _crossfade = since >= span ? 1.0f : 1.0f / (float) (span - since);
        _guidedNow = (_ghostFlags & DlssNrCacheGhost_Guided) != 0 && _debugView == 0;
        ++_cachedFrames;
        return false;
    }

    // A scheduled run keeps the remainder, which is what makes the average fractional; any other restarts it.
    _paceCredit = paced && why != nullptr && strcmp(why, "pace") == 0 ? std::max(_paceCredit - 1.0f, 0.0f) : 0.0f;

    _crossfade = 1.0f / (float) span;
    _guidedNow = false; // the model's own answer is left alone
    _refreshNext = false;

    _refreshReason = why;
    _answerGap = (unsigned int) std::min(_frame - _lastRefresh, 64ull);
    _lastRefresh = _frame;
    _cumulativeRejected = 0.0f;
    _staleNow = 0.0f;
    ++_refreshes;
    return true;
}

// The camera-speed regime. The configured interval is what the cache uses while the view moves at an
// ordinary pace -- about a tenth of a percent of the frame's width per frame, 2.6 pixels at 1440p -- and
// it shortens in proportion as the view moves faster, down to CacheAdaptiveMin: the further the picture
// travels between two model runs, the more of the carried edit no longer belongs to it. Standing still
// it lengthens, as the three-regime cadence did. Into a shorter interval quickly, back out slowly: a lag
// one way costs a little performance, the other way ghosting.
unsigned int DlssNrEditCache_Dx12::SpeedInterval(unsigned int interval)
{
    // Motion priority lowers the ordinary pace the interval is measured against: at 1 the model runs at the
    // shortest interval from a fifth of the speed. Ghosting only exists in motion; standing still the long
    // interval costs nothing in quality.
    const float ref = std::max(0.001f * (float) _width, 0.5f) / (1.0f + 4.0f * _motionPriority);
    unsigned int minimum = std::min(_adaptiveMin, interval);

    // The GPU budget: the average pass over an interval of n is (refresh + (n - 1) cached) / n, so the
    // shortest n that stays under the budget is (refresh - cached) / (budget - cached), rounded up. It
    // raises the floor -- motion then spends the budget, never more.
    _budgetFloor = 0;

    if (_budgetMs > 0.0f && _costRefresh > 0.0 && _costCached > 0.0)
    {
        const double spare = (double) _budgetMs - _costCached;
        const unsigned int need =
            spare <= 0.0 ? interval : (unsigned int) std::ceil((_costRefresh - _costCached) / spare - 1e-6);
        _budgetFloor = std::clamp(need, 1u, interval);
        minimum = std::max(minimum, _budgetFloor);
    }

    _floorNow = minimum;
    unsigned int wanted = interval;
    const unsigned int still = std::max(interval, std::min(interval * 2u, _stillMax));

    // StillHold. A still view is not motionless: a character breathes, papers and debris drift, and their
    // motion lifts the frame's mean above the threshold now and then (Control, camera at rest: 0.0 to 0.4 px/f
    // against 0.21). With one threshold each of those readings restarted the 20 frames the longer interval
    // waits for, so Balanced never got there, and three of them were enough to leave it. Held, the view
    // enters below a quarter of the reference pace, leaves only above three quarters, and a reading that
    // disagrees takes a frame off the count instead of starting it again.
    const bool holding = _stillHold && still > interval && _speedInterval == still;

    if (_speed >= 0.0f && _speed < (holding ? 0.75f : 0.25f) * ref)
        wanted = still;
    else if (_speed >= 0.0f)
        wanted = std::clamp((unsigned int) std::lround((float) interval * ref / std::max(_speed, ref)), minimum, interval);

    if (_speedInterval == 0)
        _speedInterval = wanted;

    if (wanted == _speedInterval)
    {
        if (_stillHold && _speedCandidate == still && still > _speedInterval && _speedFrames > 0)
        {
            --_speedFrames;
        }
        else
        {
            _speedCandidate = wanted;
            _speedFrames = 0;
        }
    }
    else
    {
        if (wanted != _speedCandidate)
        {
            _speedCandidate = wanted;
            _speedFrames = 0;
        }

        if (++_speedFrames >= (wanted < _speedInterval ? 3u : 20u))
        {
            _speedInterval = wanted;
            _speedFrames = 0;
        }
    }

    // The hysteresis smooths what motion asks for; the budget is a limit and holds at once.
    const unsigned int result = std::max(_speedInterval, minimum);
    _regime = result > interval ? 0 : result < interval ? 2 : 1;
    return result;
}

// The interval actually used. With adaptation on, a regular cadence per regime instead of runs fired
// early whenever enough was revealed: the early runs made the cadence irregular (2, 3, 2, 2, 3...) and an
// irregular refresh is visible as flicker in its own right. Each regime holds until the motion has
// clearly left it, so the cadence does not hop either.
//
//   still   (almost nothing revealed)  twice the interval, up to 8 -- standing still costs least
//   moving                              the interval as set
//   fast    (more than the threshold)   half the interval -- more of the frame is new each frame
unsigned int DlssNrEditCache_Dx12::EffectiveInterval(unsigned int interval, bool adaptive, float threshold)
{
    if (!adaptive || interval <= 1)
    {
        _regime = 1;
        return interval;
    }

    // Standing still is not zero: TAA jitter on thin things alone rejects about 0.6% of the frame in
    // Control. The floor for "still" sits above that, or the regime never engages.
    const int wanted = _motion > threshold ? 2 : (_motion < std::max(0.015f, threshold * 0.15f) ? 0 : 1);

    if (wanted == _regime)
    {
        _regimeCandidate = wanted;
        _regimeFrames = 0;
    }
    else
    {
        if (wanted != _regimeCandidate)
        {
            _regimeCandidate = wanted;
            _regimeFrames = 0;
        }

        // Into fast motion quickly, out of it and into stillness slowly: a lag there costs a little
        // performance, a lag the other way costs flicker.
        const unsigned int needed = wanted == 2 ? 4u : 30u;

        if (++_regimeFrames >= needed)
        {
            _regime = wanted;
            _regimeFrames = 0;
        }
    }

    switch (_regime)
    {
    case 0: return std::min(interval * 2u, 8u);
    case 2: return std::max(1u, (interval + 1u) / 2u);
    default: return interval;
    }
}

void DlssNrEditCache_Dx12::ConsumeStats()
{
    for (unsigned int s = 0; s < kDlssNrCacheStatSlots; ++s)
    {
        // Three frames of distance, like the white point meter: there is no fence here, and the frame
        // that wrote the slot has to be long retired before it is mapped.
        if (!_statsPending[s] || _frame - _statsFrame[s] < 3 || _statsReadback[s] == nullptr)
            continue;

        _statsPending[s] = false;

        void* mapped = nullptr;
        D3D12_RANGE range { 0, 256 * (kDlssNrCacheStatRows - 1) + kDlssNrCacheStatsWidth * sizeof(uint32_t) };

        if (FAILED(_statsReadback[s]->Map(0, &range, &mapped)) || mapped == nullptr)
            continue;

        // One row per counter, 256 bytes apart (the copy's row pitch).
        const auto row = [&](unsigned int r) { return ((const uint32_t*) ((const uint8_t*) mapped + 256 * r))[s]; };
        const uint32_t rejected = row(0);
        const uint32_t rejectedPrint = row(1);
        const uint32_t motion8 = row(2);

        D3D12_RANGE nothing { 0, 0 };
        _statsReadback[s]->Unmap(0, &nothing);

        const float total = (float) std::max(1u, _width * _height);

        const float fraction = std::min(1.0f, rejected / total);
        _lastRejected = fraction;
        _printRejected = std::min(1.0f, rejectedPrint / total);

        // The camera's speed: the frame's mean motion, smoothed over a few readings.
        const float speed = (float) motion8 / 8.0f / total;
        _speed = _speed < 0.0f ? speed : _speed * 0.75f + speed * 0.25f;

        // At once when it starts, and for a few frames after it: that is when the eye rests on what came in.
        const float fastest = std::max(_speed, speed) * 1080.0f / (float) std::max(_height, 1u);
        const float t = std::clamp((fastest - 6.0f) / 8.0f, 0.0f, 1.0f);
        const float turns = t * t * (3.0f - 2.0f * t);

        if (turns > 0.0f && turns >= _pan)
            _panUntil = (uint64_t) _frame + _intervalNow + 2;

        // And let go slowly, once the next answer is there: it is the first about the view as it stands, and has the most to change.
        _pan = std::max(turns, (uint64_t) _frame < _panUntil ? _pan : _pan - 0.1f);

        // How much is being revealed, smoothed over a few readings: the motion the regimes follow.
        _motion = _motion * 0.75f + fraction * 0.25f;

        // Only what happened since the last refresh decides the next one.
        if (_statsFrame[s] > _lastRefresh)
        {
            _cumulativeRejected += fraction;

            // What is no longer covered by a believed edit right now: the frame's revealed pixels plus
            // everything the fingerprint has rejected since the model ran (it never takes a pixel back).
            _staleNow = fraction + _printRejected;
        }
    }
}

DlssNrCacheConstants DlssNrEditCache_Dx12::BaseConstants(const DlssNrCacheInputs& in) const
{
    DlssNrCacheConstants c {};
    c.Width = _width;
    c.Height = _height;
    c.DepthWidth = std::max(in.depthWidth, 1u);
    c.DepthHeight = std::max(in.depthHeight, 1u);
    c.MotionWidth = std::max(in.motionWidth, 1u);
    c.MotionHeight = std::max(in.motionHeight, 1u);
    c.MvScaleX = in.mvScaleX;
    c.MvScaleY = in.mvScaleY;
    c.DepthInverted = in.depthInverted ? 1u : 0u;
    c.Epsilon = std::max(in.passthrough ? 1.0f : in.whitePoint, 1e-4f) / 512.0f;
    c.DepthTolerance = _depthTol;
    c.ColourTolerance = _colourTol;
    c.HighDecay = _highDecay;
    c.RefreshBlend = _refreshBlend;
    c.HistoryValid = _historyValid ? 1u : 0u;
    c.LowGain = _lowGain;
    c.HighGain = _highGain;
    c.Bilateral = _bilateral ? 1u : 0u;
    c.DebugView = _debugView;
    c.StatsSlot = _statsSlot;
    c.Passthrough = in.passthrough ? 1u : 0u;
    c.FrameIndex = (uint32_t) _frame;
    c.UseGameExposure = (in.useGameExposure && in.exposure != nullptr && !in.passthrough) ? 1u : 0u;
    c.ExposurePreMul = in.exposurePreMul;
    c.MaxLumaEdit = std::log2(std::max(in.maxRatio, 1.0f)) + 0.5f;
    c.Stabilize = _stabilize;
    c.Despeckle = _despeckle ? 1u : 0u;
    c.CrossfadeOn = _crossfadeOn ? 1u : 0u;
    c.Pan = _pan;
    c.ViewSpeed = std::max(_speed, 0.0f) * 1080.0f / (float) std::max(_height, 1u);
    c.Crossfade = _crossfade;
    c.Temporal = _debugView == 0 ? _temporal : 0.0f;
    c.LowTemporal = _lowTemporal;
    c.SoftRefresh = _softRefresh ? 1u : 0u;
    c.TemporalValid = _finalValid ? 1u : 0u;
    c.JitterDeltaX = in.jitterDeltaX;
    c.JitterDeltaY = in.jitterDeltaY;
    c.GhostFlags = _ghostFlags;
    c.PrintTolerance = _printTol;
    c.ContextTolerance = _printTol;
    c.AgeHalfLife = _ageHalfLife;
    c.StalePixels = 4.0f;
    c.GuidedEps = 0.005f; // measured best of 0.005, 0.02 and 0.1: larger flattens real detail
    c.GuidedStrength = _guidedStrength;
    c.ContextWidth = LevelDim(_width, 0);
    c.ContextHeight = LevelDim(_height, 0);
    c.HalfWidth = (_width + 1) / 2;
    c.HalfHeight = (_height + 1) / 2;
    // Needs last frame's surroundings to tell a re-grade from a real change; without them it stands aside.
    c.AntiPopStep = (_debugView == 0 && _contextPrevValid) ? _antiPopStep : 0.0f;
    c.AntiPopFrameTolerance = 0.15f;
    c.NoiseAware = _noiseAware ? 1u : 0u;
    c.DilatedReady = _dilatedReady ? 1u : 0u;
    c.StirReady = _stirReady ? 1u : 0u;
    c.LawReady = _lawValid && _law != nullptr && DlssNrEffects::followLight ? 1u : 0u;
    // On the model's turn, with its answer still to come, the one before is what is carried.
    c.Since = (float) (_turnSince != 0 && !_before ? _turnSince : (unsigned int) std::min(_frame - _lastRefresh, 64ull));

    for (int i = 0; i < 4; ++i)
        c.Test[i] = i == 1 && !DlssNrEffects::followLight ? 1.0f : DlssNrEffects::test[i].load();

    return c;
}

bool DlssNrEditCache_Dx12::Pass(ID3D12GraphicsCommandList* cmd, const DlssNrCacheConstants& constants,
                                ID3D12Resource* const (&srv)[kSrvCount], ID3D12Resource* const (&uav)[kUavCount],
                                unsigned int groupsX, unsigned int groupsY)
{
    if (!_init || cmd == nullptr || _device == nullptr)
        return false;

    const uint32_t slot = _heapIndex;
    _heapIndex = (_heapIndex + 1) % DLSSNR_CACHE_NUM_OF_HEAPS;
    FrameDescriptorHeap& heap = _frameHeaps[slot];

    for (uint32_t i = 0; i < kSrvCount; ++i)
    {
        if (i == 10)
        {
            MakeSrv(_device, srv[10] != nullptr ? srv[10] : (_exposure != nullptr ? _exposure : _dummySrv),
                    heap.GetSrvCPU(10));
            continue;
        }

        // This frame's dilated motion, for every pass that reprojects, once it has been built.
        if (i == 19 && srv[19] == nullptr && constants.DilatedReady != 0 && _dilatedMv != nullptr)
        {
            MakeSrv(_device, _dilatedMv, heap.GetSrvCPU(19));
            continue;
        }

        // The same for where the light moves.
        if (i == 22 && srv[22] == nullptr && constants.StirReady != 0 && _stir != nullptr)
        {
            MakeSrv(_device, _stir, heap.GetSrvCPU(22));
            continue;
        }

        // And for how the model answers it.
        if (i == 23 && srv[23] == nullptr && constants.LawReady != 0 && _law != nullptr && _lawIsSrv)
        {
            MakeSrv(_device, _law, heap.GetSrvCPU(23));
            continue;
        }

        MakeSrv(_device, srv[i] != nullptr ? srv[i] : _dummySrv, heap.GetSrvCPU(i));
    }

    for (uint32_t i = 0; i < kUavCount; ++i)
    {
        ID3D12Resource* r = uav[i];

        if (r == nullptr)
            r = (i == 5) ? _stats : _dummyUav;

        MakeUav(_device, r != nullptr ? r : _dummyUav, heap.GetUavCPU(i));
    }

    if (!CreateConstantsBuffer(_device, _constantBuffers[slot], constants, heap.GetCbvCPU(0)))
        return false;

    static const wchar_t* const names[] = { L"cache 0", L"cache 1", L"cache 2", L"cache 3", L"cache 4", L"cache 5", L"cache 6",
                                            L"cache 7", L"cache 8", L"cache 9", L"cache 10", L"cache 11", L"cache 12",
                                            L"cache 13", L"cache 14", L"cache 15", L"cache 16", L"cache 17", L"cache 18",
                                            L"cache 19", L"cache 20", L"cache 21" };
    DlssNr::GpuTrace::Mark(cmd, names[std::min((unsigned int) constants.Mode, 21u)]);

    ID3D12DescriptorHeap* heaps[] = { heap.GetHeapCSU() };
    cmd->SetDescriptorHeaps(_countof(heaps), heaps);
    cmd->SetComputeRootSignature(_rootSignature);
    ID3D12PipelineState* alone = !_shaderFromFile && constants.Mode < kSteps ? _steps[constants.Mode] : nullptr;
    cmd->SetPipelineState(_passPipeline != nullptr ? _passPipeline : alone != nullptr ? alone : _pipelineState);
    DlssNrEffects::barriers.Flush(cmd); // before the table: what it names must be in its state by then
    cmd->SetComputeRootDescriptorTable(0, heap.GetTableGPUStart());
    const DlssNrEffects::Timed alone_(cmd, DlssNrEffects::Step_Cache, (int) std::min((unsigned int) constants.Mode, 31u));
    cmd->Dispatch(std::max(groupsX, 1u), std::max(groupsY, 1u), 1);
    return true;
}

void DlssNrEditCache_Dx12::Accumulate(ID3D12GraphicsCommandList* cmd, const DlssNrCacheInputs& in)
{
    // CacheAsync carries the background answer along the same chain, whatever the model is handed.
    if ((_modelHistory != 1 && !_async) || _accMv[0] == nullptr || in.motion == nullptr)
        return;

    ID3D12Resource* prev = _accMv[_accCur];
    ID3D12Resource* next = _accMv[1 - _accCur];

    DlssNrCacheConstants c = BaseConstants(in);
    c.Mode = DlssNrCacheMode_AccumulateMv;
    c.Width = std::min(in.motionWidth, _accWidth);
    c.Height = std::min(in.motionHeight, _accHeight);
    c.SourceWidth = _accWidth;
    c.SourceHeight = _accHeight;
    c.AccumulateReset = _accReset ? 1u : 0u;

    Barrier(cmd, prev, kUav, kSrv);
    ID3D12Resource* srv[kSrvCount] = { nullptr, nullptr, nullptr, nullptr, in.motion, prev };
    ID3D12Resource* uav[kUavCount] = { next };
    Pass(cmd, c, srv, uav, Groups(c.Width), Groups(c.Height));
    Barrier(cmd, prev, kSrv, kUav);

    _accCur = 1 - _accCur;
    _accReset = false;
}

void DlssNrEditCache_Dx12::BuildCoarseLevels(ID3D12GraphicsCommandList* cmd)
{
    DlssNrCacheInputs none {};
    DlssNrCacheConstants c = BaseConstants(none);
    c.Mode = DlssNrCacheMode_Downsample;
    const DlssNrEffects::Timed timed(cmd, DlssNrEffects::Cost_Apply);

    // The same-surface fill reads every level bilaterally: each one carries its guide down with it.
    const bool surface = (_ghostFlags & DlssNrCacheGhost_SurfaceFill) != 0 && _levelGuideCoarse[0] != nullptr &&
                         _levelGuideCoarse[1] != nullptr;

    if (!surface)
        c.GhostFlags &= ~DlssNrCacheGhost_SurfaceFill;
    else
        Barrier(cmd, _levelGuide, kUav, kSrv);

    for (unsigned int l = 1; l < kDlssNrCachePyramidLevels; ++l)
    {
        c.SourceWidth = LevelDim(_width, l - 1);
        c.SourceHeight = LevelDim(_height, l - 1);
        c.Width = LevelDim(_width, l);
        c.Height = LevelDim(_height, l);

        ID3D12Resource* guideIn = l == 1 ? _levelGuide : _levelGuideCoarse[0];

        Barrier(cmd, _level[l - 1], kUav, kSrv);

        if (surface && l > 1)
            Barrier(cmd, guideIn, kUav, kSrv);

        ID3D12Resource* srv[kSrvCount] = { nullptr, nullptr, nullptr, nullptr, nullptr, _level[l - 1],
                                           surface ? guideIn : nullptr };
        ID3D12Resource* uav[kUavCount] = { _level[l], surface ? _levelGuideCoarse[l - 1] : nullptr };
        Pass(cmd, c, srv, uav, Groups(c.Width), Groups(c.Height));
    }

    // Every level is read by the apply; the last one written goes over with the rest.
    Barrier(cmd, _level[kDlssNrCachePyramidLevels - 1], kUav, kSrv);

    if (surface)
        Barrier(cmd, _levelGuideCoarse[1], kUav, kSrv);
    else
        Barrier(cmd, _levelGuide, kUav, kSrv);
}

// Once per frame, before anything reprojects: each depth texel's nearest-surface motion. Every pass read it
// with a 3x3 depth search per pixel -- three to four times over the same depth texels at display resolution.
// The result is the same; it is left readable for the rest of the frame.
void DlssNrEditCache_Dx12::DilatePass(ID3D12GraphicsCommandList* cmd, const DlssNrCacheInputs& in, Part part)
{
    const unsigned int w = std::max(in.depthWidth, 1u);
    const unsigned int h = std::max(in.depthHeight, 1u);

    if (part == Part_All || part == Part_Open)
    {
        _dilatedReady = false;

        if (_dilatedMv != nullptr)
        {
            const D3D12_RESOURCE_DESC d = _dilatedMv->GetDesc();

            if ((unsigned int) d.Width != w || d.Height != h)
            {
                Park(_dilatedMv);
                _dilatedIsSrv = false;
            }
        }

        if (_dilatedMv == nullptr)
        {
            _dilatedMv = CreateTexture(_device, DXGI_FORMAT_R32G32_FLOAT, w, h, true, kUav);
            _dilatedIsSrv = false;

            if (_dilatedMv == nullptr)
                return; // the passes search for themselves, as before
        }

        if (_dilatedIsSrv)
            Barrier(cmd, _dilatedMv, kSrv, kUav);
    }

    if (_dilatedMv == nullptr)
        return;

    if (part == Part_All || part == Part_Do)
    {
        DlssNrCacheConstants c = BaseConstants(in);
        std::optional<DlssNrEffects::Timed> timed;

        if (part == Part_All)
            timed.emplace(cmd, DlssNrEffects::Cost_Light);

        c.Mode = DlssNrCacheMode_DilateMotion;
        c.Width = w;
        c.Height = h;

        ID3D12Resource* srv[kSrvCount] = { nullptr, nullptr, nullptr, in.depth, in.motion };
        ID3D12Resource* uav[kUavCount] = { _dilatedMv };
        Pass(cmd, c, srv, uav, Groups(w), Groups(h));
    }

    if (part == Part_All || part == Part_Close)
    {
        Barrier(cmd, _dilatedMv, kUav, kSrv);
        _dilatedIsSrv = true;
        _dilatedReady = true;
    }
}

// Anti-ghosting: this frame's surroundings, a quarter of the frame. frame is readable; _context is left
// readable for the reprojection or the capture, which hand it back.
void DlssNrEditCache_Dx12::ContextPass(ID3D12GraphicsCommandList* cmd, ID3D12Resource* frame,
                                       const DlssNrCacheInputs& in, Part part)
{
    if (part == Part_All || part == Part_Open)
    {
        // Last frame's surroundings become the previous ones; they count only if built on the frame just before.
        std::swap(_context, _contextPrev);
        _contextPrevValid = _contextPrev != nullptr && _contextFrame != 0 && _contextFrame + 1 == _frame;
        _contextFrame = _frame;
    }

    if (part == Part_All || part == Part_Do)
    {
        DlssNrCacheConstants c = BaseConstants(in);
        std::optional<DlssNrEffects::Timed> timed;

        if (part == Part_All)
            timed.emplace(cmd, DlssNrEffects::Cost_Light);

        c.Mode = DlssNrCacheMode_Context;
        c.Width = LevelDim(_width, 0);
        c.Height = LevelDim(_height, 0);
        c.SourceWidth = _width;
        c.SourceHeight = _height;

        ID3D12Resource* srv[kSrvCount] = { nullptr, nullptr, frame };
        ID3D12Resource* uav[kUavCount] = { _context };
        Pass(cmd, c, srv, uav, Groups(c.Width), Groups(c.Height));
    }

    if (part == Part_All || part == Part_Close)
    {
        Barrier(cmd, _context, kUav, kSrv);
        Stamp(cmd, 0);
    }
}

// Where the light moves about: once a frame, after the surroundings, before anything reads it. The history of last frame
// is readable here; _stir is left readable for the rest of the frame.
void DlssNrEditCache_Dx12::StirPass(ID3D12GraphicsCommandList* cmd, const DlssNrCacheInputs& in, Part part)
{
    if (part == Part_All || part == Part_Open)
        _stirReady = false;

    if (!DlssNrEffects::followLight || _context == nullptr)
        return;

    const unsigned int w = (_width + 7) / 8 + 1;
    const unsigned int h = (_height + 7) / 8 + 1;

    if (_stir == nullptr)
    {
        _stir = CreateTexture(_device, DXGI_FORMAT_R16G16_FLOAT, w, h, true, kUav);
        _stirIsSrv = false;
    }

    if (_stir == nullptr)
        return;

    if (_stirIsSrv && (part == Part_All || part == Part_Open))
    {
        Barrier(cmd, _stir, kSrv, kUav);
        _stirIsSrv = false;
    }

    if (part == Part_Close)
    {
        Barrier(cmd, _stir, kUav, kSrv);
        _stirIsSrv = true;
        _stirReady = true;
        return;
    }

    if (part == Part_Open)
        return;

    DlssNrCacheConstants c = BaseConstants(in);
    std::optional<DlssNrEffects::Timed> timed;

    if (part == Part_All)
        timed.emplace(cmd, DlssNrEffects::Cost_Light);

    c.Mode = DlssNrCacheMode_Stir;
    // Last frame's surroundings, when the smoothing uses them too.
    ID3D12Resource* before = c.AntiPopStep > 0.0f ? _contextPrev : nullptr;

    // Side by side with SeekPass, which reads it too, LookAround sees to it.
    if (part == Part_All)
        Barrier(cmd, before, kUav, kSrv);

    ID3D12Resource* srv[kSrvCount] = { nullptr, _histGuide[_cur], nullptr, in.depth, in.motion };
    srv[9] = _histPrint[_cur];
    srv[13] = _context;
    srv[18] = before;
    ID3D12Resource* uav[kUavCount] = { _stir };

    Pass(cmd, c, srv, uav, Groups(w), Groups(h));

    if (part == Part_All)
    {
        Barrier(cmd, before, kSrv, kUav);
        Barrier(cmd, _stir, kUav, kSrv);
        _stirIsSrv = true;
        _stirReady = true;
    }
}

// Where the shadows have gone since the answer: from the frame before to this one first, then, for one pixel in nine, the exact
// place. The history before this frame and the frame itself are readable here, and _context.
void DlssNrEditCache_Dx12::SeekPass(ID3D12GraphicsCommandList* cmd, const DlssNrCacheInputs& in, ID3D12Resource* target,
                                    unsigned int prev, Part part)
{
    if (part == Part_Open)
        _seekReady = _seekOpen = false;
    else if (!_seekOpen)
        return;

    if (!DlssNrEffects::followLight || (_ghostFlags & DlssNrCacheGhost_Fingerprint) == 0 || !_historyValid || _context == nullptr ||
        _contextPrev == nullptr || _histPrint[prev] == nullptr)
        return;

    const unsigned int w = Groups(_width), h = Groups(_height);

    for (ID3D12Resource*& r : _drift)
        if (r == nullptr)
            r = CreateTexture(_device, DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, true, kUav);

    for (ID3D12Resource*& r : _seek)
        if (r == nullptr)
            r = CreateTexture(_device, DXGI_FORMAT_R16G16B16A16_FLOAT, (_width + 2) / 3, (_height + 2) / 3, true, kUav);

    if (_drift[0] == nullptr || _drift[1] == nullptr || _seek[0] == nullptr || _seek[1] == nullptr)
        return;

    ID3D12Resource* before = _drift[_driftCur];
    ID3D12Resource* now = _drift[1 - _driftCur];
    DlssNrCacheConstants c {};

    if (part == Part_Do || part == Part_Do2)
    {
        c = BaseConstants(in);

        // Frames were missed: what has added up says nothing any more.
        if (_driftAt + 1 != _frame)
            c.Since = 1.0f;

        // Without last frame's surroundings there is nothing to hold these against: it goes nowhere.
        if (!_contextPrevValid)
            c.HistoryValid = 0u;
    }

    ID3D12Resource* found = _seek[1 - _driftCur];

    switch (part)
    {
    case Part_Open:
        // _contextPrev, which StirPass reads too, is LookAround's to open.
        Barrier(cmd, before, kUav, kSrv);
        _seekOpen = true;
        break;

    case Part_Do:
    {
        c.Mode = DlssNrCacheMode_Drift;
        ID3D12Resource* srv[kSrvCount] = { before, _histGuide[prev], nullptr, in.depth, in.motion };
        srv[13] = _context;
        srv[18] = _contextPrev;
        ID3D12Resource* uav[kUavCount] = { now };
        Pass(cmd, c, srv, uav, Groups(w), Groups(h));
        break;
    }

    case Part_Open2:
        Barrier(cmd, before, kSrv, kUav);
        Barrier(cmd, now, kUav, kSrv);
        Barrier(cmd, _seek[_driftCur], kUav, kSrv);
        break;

    case Part_Do2:
    {
        c.Mode = DlssNrCacheMode_Seek;
        c.HistoryValid = 1u;
        ID3D12Resource* srv[kSrvCount] = { nullptr, _histGuide[prev], target, in.depth, in.motion };
        srv[9] = _histPrint[prev];
        srv[14] = now;
        srv[15] = _seek[_driftCur];
        ID3D12Resource* uav[kUavCount] = { found };
        _seekReady = Pass(cmd, c, srv, uav, Groups((_width + 2) / 3), Groups((_height + 2) / 3));
        break;
    }

    default:
        Barrier(cmd, now, kSrv, kUav);
        Barrier(cmd, _seek[_driftCur], kSrv, kUav);

        if (_seekReady)
            Barrier(cmd, found, kUav, kSrv);

        _driftCur = 1 - _driftCur;
        _driftAt = _frame;
        _seekOpen = false;
        break;
    }
}

// Clean turns' three parts, the motion of the nearest surface, the surroundings, what stirs and where a shadow went: none is much
// work, but each is a long wait. Side by side they wait together.
void DlssNrEditCache_Dx12::LookAround(ID3D12GraphicsCommandList* cmd, const DlssNrCacheInputs& in, ID3D12Resource* target,
                                      unsigned int prev, bool context)
{
    const DlssNrEffects::Timed timed(cmd, DlssNrEffects::Cost_Light);
    DlssNrTurn_Dx12* turn = in.turn != nullptr && in.turn->Planned() ? in.turn : nullptr;

    // First: the span of the motions, the nearest surface's, the surroundings.
    DilatePass(cmd, in, Part_Open);

    if (context)
        ContextPass(cmd, target, in, Part_Open);

    if (turn != nullptr)
        turn->OpenPart(cmd, 0);

    if (turn != nullptr)
        turn->DoPart(cmd, 0);

    DilatePass(cmd, in, Part_Do);

    if (context)
        ContextPass(cmd, target, in, Part_Do);

    // Second: where everything moves together, what stirs, where the light goes.
    DilatePass(cmd, in, Part_Close);

    if (context)
    {
        ContextPass(cmd, target, in, Part_Close);
        Barrier(cmd, _contextPrev, kUav, kSrv);
        StirPass(cmd, in, Part_Open);
        SeekPass(cmd, in, target, prev, Part_Open);
    }

    if (turn != nullptr)
    {
        turn->OpenPart(cmd, 1);
        turn->DoPart(cmd, 1);
    }

    if (context)
    {
        StirPass(cmd, in, Part_Do);
        SeekPass(cmd, in, target, prev, Part_Do);

        // Third: what turned, and the exact place each light came from.
        StirPass(cmd, in, Part_Close);
        Barrier(cmd, _contextPrev, kSrv, kUav);
        SeekPass(cmd, in, target, prev, Part_Open2);
    }

    if (turn != nullptr)
    {
        turn->OpenPart(cmd, 2);
        turn->DoPart(cmd, 2);
    }

    if (context)
    {
        SeekPass(cmd, in, target, prev, Part_Do2);
        SeekPass(cmd, in, target, prev, Part_Close);
    }

    if (turn != nullptr)
        turn->Close(cmd);
}

bool DlssNrEditCache_Dx12::LawResources()
{
    if (!DlssNrEffects::followLight || (_ghostFlags & DlssNrCacheGhost_Fingerprint) == 0)
        return false;

    if (_learnNow == nullptr)
        _learnNow = CreateTexture(_device, DXGI_FORMAT_R16G16B16A16_FLOAT, Groups(_width), Groups(_height), true, kUav);

    for (auto& sum : _lawSum)
        if (sum == nullptr)
            sum = CreateTexture(_device, DXGI_FORMAT_R16G16B16A16_FLOAT, kLawWidth, kLawHeight * kSumShelves, true, kUav);

    if (_law == nullptr)
    {
        _law = CreateTexture(_device, DXGI_FORMAT_R16G16B16A16_FLOAT, kLawWidth, kLawHeight * kLawShelves, true, kUav);
        _lawIsSrv = false;
    }

    return _learnNow != nullptr && _lawSum[0] != nullptr && _lawSum[1] != nullptr && _law != nullptr;
}

// After the capture of an answer: what it shows of how the model takes a change of light joins what is known. _law is left
// readable until the next one.
// prev and next: the history before this answer, readable still, and with it.
void DlssNrEditCache_Dx12::LearnPass(ID3D12GraphicsCommandList* cmd, const DlssNrCacheInputs& in, unsigned int prev,
                                     unsigned int next)
{
    const DlssNrEffects::Timed timed(cmd, DlssNrEffects::Cost_Light);
    ID3D12Resource* before = _lawSum[_lawCur];
    ID3D12Resource* after = _lawSum[1 - _lawCur];

    if (_lawIsSrv)
        Barrier(cmd, _law, kSrv, kUav);

    _lawIsSrv = false;
    Barrier(cmd, _learnNow, kUav, kSrv);
    Barrier(cmd, before, kUav, kSrv);
    Barrier(cmd, _histTarget[next], kUav, kSrv);

    DlssNrCacheConstants c = BaseConstants(in);
    c.Mode = DlssNrCacheMode_Learn;
    c.Width = kLawWidth;
    c.Height = kLawHeight;
    c.SourceWidth = _width;
    c.SourceHeight = _height;
    c.AccumulateReset = _lawValid ? 0u : 1u;
    c.LawReady = 0u;
    c.Since = (float) std::max(_answerGap, 1u);

    ID3D12Resource* srv[kSrvCount] = { nullptr,   _histGuide[prev], nullptr,           in.depth, in.motion, _learnNow,
                                       before,    _histTarget[next], nullptr,          nullptr,  nullptr,   _histTarget[prev] };
    ID3D12Resource* uav[kUavCount] = { after, _law };
    const bool ok = Pass(cmd, c, srv, uav, Groups(kLawWidth), Groups(kLawHeight));

    Barrier(cmd, _histTarget[next], kSrv, kUav);
    Barrier(cmd, _learnNow, kSrv, kUav);
    Barrier(cmd, before, kSrv, kUav);

    if (!ok)
        return;

    Barrier(cmd, _law, kUav, kSrv);
    _lawIsSrv = true;
    _lawCur = 1 - _lawCur;
    _lawValid = true;
}

ID3D12Resource* DlssNrEditCache_Dx12::Spare(bool make)
{
    if (!_late)
    {
        Park(_turnEdit);
        _lent = true;
        return _histEdit[1 - _cur];
    }

    if (_turnEdit == nullptr && make)
        _turnEdit = CreateTexture(_device, DXGI_FORMAT_R16G16B16A16_FLOAT, _width, _height, true, kUav);

    return _turnEdit;
}

void DlssNrEditCache_Dx12::TakeSpare(ID3D12Resource* spare)
{
    if (spare == _turnEdit)
        std::swap(_histEdit[_cur], _turnEdit);
    else
        std::swap(_histEdit[_cur], _histEdit[1 - _cur]);
}

ID3D12Resource* DlssNrEditCache_Dx12::Unsmoothed()
{
    if (!_late)
    {
        Park(_finalRaw);
        _lent = true;
        return _histTarget[1 - _cur];
    }

    if (_finalRaw == nullptr)
        _finalRaw = CreateTexture(_device, DXGI_FORMAT_R16G16B16A16_FLOAT, _width, _height, true, kUav);

    return _finalRaw;
}

// The guided filter, on a cached frame: Unsmoothed() holds Apply's edit. Writes the frame to target, or, with
// the temporal stabiliser after it, its edit to _guidedOut.
void DlssNrEditCache_Dx12::GuidedPass(ID3D12GraphicsCommandList* cmd, ID3D12Resource* target,
                                      ID3D12Resource* original, const DlssNrCacheInputs& in, bool toTemporal)
{
    const unsigned int hw = (_width + 1) / 2;
    const unsigned int hh = (_height + 1) / 2;
    DlssNrCacheConstants c = BaseConstants(in);
    ID3D12Resource* const raw = Unsmoothed();

    Barrier(cmd, raw, kUav, kSrv);

    c.Mode = DlssNrCacheMode_GuidedDown;
    c.Width = hw;
    c.Height = hh;
    c.SourceWidth = _width;
    c.SourceHeight = _height;
    {
        ID3D12Resource* srv[kSrvCount] = { nullptr, nullptr, original, nullptr, nullptr, raw };
        ID3D12Resource* uav[kUavCount] = { _guideSum[0], _guideSum[1] };
        Pass(cmd, c, srv, uav, Groups(hw), Groups(hh));
    }

    Barrier(cmd, _guideSum[0], kUav, kSrv);
    Barrier(cmd, _guideSum[1], kUav, kSrv);

    c.Mode = DlssNrCacheMode_GuidedCoef;
    {
        ID3D12Resource* srv[kSrvCount] = {};
        srv[14] = _guideSum[0];
        srv[15] = _guideSum[1];
        ID3D12Resource* uav[kUavCount] = { _guideCoef[0], _guideCoef[1] };
        Pass(cmd, c, srv, uav, Groups(hw), Groups(hh));
    }

    Barrier(cmd, _guideSum[0], kSrv, kUav);
    Barrier(cmd, _guideSum[1], kSrv, kUav);
    Barrier(cmd, _guideCoef[0], kUav, kSrv);
    Barrier(cmd, _guideCoef[1], kUav, kSrv);

    c.Mode = DlssNrCacheMode_GuidedApply;
    c.Width = _width;
    c.Height = _height;
    {
        ID3D12Resource* srv[kSrvCount] = { nullptr, nullptr, original, nullptr, nullptr, raw };
        srv[12] = _histMeta[_cur];
        srv[14] = _guideCoef[0];
        srv[15] = _guideCoef[1];
        ID3D12Resource* uav[kUavCount] = { target, nullptr, nullptr, toTemporal ? _guidedOut : nullptr };
        Pass(cmd, c, srv, uav, Groups(_width), Groups(_height));
    }

    Barrier(cmd, _guideCoef[0], kSrv, kUav);
    Barrier(cmd, _guideCoef[1], kSrv, kUav);
    Barrier(cmd, raw, kSrv, kUav);
}

void DlssNrEditCache_Dx12::ApplyPass(ID3D12GraphicsCommandList* cmd, ID3D12Resource* target,
                                     ID3D12Resource* original, const DlssNrCacheInputs& in)
{
    // _histEdit/_histGuide[_cur] were just written; the levels are all SRV from BuildCoarseLevels.
    ID3D12Resource* meta = _histMeta[_cur];
    ID3D12Resource* edit = _corrected != nullptr ? _corrected : _histEdit[_cur];
    _corrected = nullptr;
    const bool surface = (_ghostFlags & DlssNrCacheGhost_SurfaceFill) != 0 && _levelGuideCoarse[0] != nullptr &&
                         _levelGuideCoarse[1] != nullptr;

    Barrier(cmd, edit, kUav, kSrv);
    Barrier(cmd, _histGuide[_cur], kUav, kSrv);
    Barrier(cmd, meta, kUav, kSrv);

    DlssNrCacheConstants c = BaseConstants(in);
    c.Mode = DlssNrCacheMode_Apply;

    if (!surface)
        c.GhostFlags &= ~DlssNrCacheGhost_SurfaceFill;

    // Mode 10 runs for the temporal stabiliser, the anti pop-in and the luminance stability, which live in the
    // same pass. Before the upscaler the stabiliser stands aside, but the luminance stability was meant to stay
    // (it is too broad to care about the jitter) -- and it only ran when the anti pop-in did. With that off (the
    // x8 preset) the whole picture's light jumped on every model run: 0.018 stop against 0.004 on the other
    // frames (The Last of Us, pre-SR, 8 frames between runs). CacheLowTemporal 0 is the pass as before.
    bool stabilise = c.Temporal > 0.0f || c.AntiPopStep > 0.0f || c.LowTemporal > 0.0f;
    bool guided = _guidedNow && c.DebugView == 0 && _guideSum[0] != nullptr && meta != nullptr;
    ID3D12Resource* const raw = stabilise || guided ? Unsmoothed() : nullptr;

    // No memory for it: the frame as it is then.
    if (raw == nullptr)
        stabilise = guided = false;

    if (!guided)
        c.GhostFlags &= ~DlssNrCacheGhost_Guided;

    ID3D12Resource* srv[kSrvCount] = { edit, _histGuide[_cur], original, in.depth, nullptr,
                                       _level[0],       _levelGuide,      _level[1], _level[2] };
    srv[12] = meta;
    srv[16] = surface ? _levelGuideCoarse[0] : nullptr;
    srv[17] = surface ? _levelGuideCoarse[1] : nullptr;
    ID3D12Resource* uav[kUavCount] = { target, nullptr, nullptr, raw };
    {
        const DlssNrEffects::Timed timed(cmd, DlssNrEffects::Cost_Apply);
        Pass(cmd, c, srv, uav, Groups(_width), Groups(_height));
    }
    Stamp(cmd, 3);

    if (guided)
    {
        GuidedPass(cmd, target, original, in, stabilise);
        Stamp(cmd, 4);
    }

    Barrier(cmd, edit, kSrv, kUav);
    Barrier(cmd, _histGuide[_cur], kSrv, kUav);
    Barrier(cmd, meta, kSrv, kUav);

    for (auto* l : _level)
        Barrier(cmd, l, kSrv, kUav);

    Barrier(cmd, _levelGuide, kSrv, kUav);

    if (surface)
    {
        Barrier(cmd, _levelGuideCoarse[0], kSrv, kUav);
        Barrier(cmd, _levelGuideCoarse[1], kSrv, kUav);
    }

    if (stabilise)
    {
        TemporalPass(cmd, target, original, in, guided ? _guidedOut : raw);
        Stamp(cmd, 5);
    }
}

// Where this frame's map of Clean turns is to be read. False without one.
bool DlssNrEditCache_Dx12::TurnConstants(const DlssNrCacheInputs& in, DlssNrCacheConstants& c) const
{
    c.TurnReady = 0u;

    if (in.turn == nullptr || in.turn->Map() == nullptr || in.turn->MapWidth() < 1.0f || in.turn->MapHeight() < 1.0f)
        return false;

    const D3D12_RESOURCE_DESC d = in.turn->Map()->GetDesc();
    c.TurnReady = 1u;
    c.TurnScaleX = in.turn->MapWidth() / (float) d.Width;
    c.TurnScaleY = in.turn->MapHeight() / (float) d.Height;
    c.TurnMostX = c.TurnScaleX - 0.5f / (float) d.Width;
    c.TurnMostY = c.TurnScaleY - 0.5f / (float) d.Height;
    return true;
}

void DlssNrEditCache_Dx12::TurnPass(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, const DlssNrCacheInputs& in,
                                    bool refresh)
{
    _turned = false;

    // Between two answers the carry has taken care of it.
    if (!refresh && _turnMerged)
    {
        _turned = true;
        return;
    }

    _turnMerged = false;

    if (in.turn == nullptr)
    {
        // Fill new scenery writes into the first.
        if (in.fill == nullptr)
            Park(_turnEdit);

        Park(_turnGuide);
        return;
    }

    ID3D12Resource* const spare = Spare(true);

    if (_turnGuide == nullptr)
        _turnGuide = CreateTexture(device, DXGI_FORMAT_R32_FLOAT, _width, _height, true, kUav);

    if (spare == nullptr || _turnGuide == nullptr)
        return;

    in.turn->Fade(cmd, _histEdit[_cur], _crossfadeOn ? _histTarget[_cur] : nullptr, _histGuide[_cur], spare,
                  _turnGuide, _histMeta[_cur], _width, _height, refresh, _depthTol);
    TakeSpare(spare);
    _turned = true;
}

// Fill new scenery, on a carried frame: after Clean turns, before the coarse levels and the apply.
void DlssNrEditCache_Dx12::FillPass(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, const DlssNrCacheInputs& in,
                                    ID3D12Resource* keep)
{
    if (in.fill == nullptr)
    {
        Park(_fillLow);
        Park(_fillSurface);
        Park(_fillEven);
        Park(_fillFresh[0]);
        Park(_fillFresh[1]);
        Park(_hueCounts);
        Park(_hueSum[0]);
        Park(_hueSum[1]);
        Park(_hueKnown);
        return;
    }

    ID3D12Resource* const spare = Spare(true);

    if (_fillLow == nullptr)
        _fillLow = CreateTexture(device, DXGI_FORMAT_R16G16B16A16_FLOAT, LevelDim(_width, 0), LevelDim(_height, 0), true,
                                 kUav);

    if (_fillSurface == nullptr)
        _fillSurface = CreateTexture(device, DXGI_FORMAT_R16G16B16A16_FLOAT, LevelDim(_width, 0), LevelDim(_height, 0),
                                     true, kUav);

    if (_fillEven == nullptr)
        _fillEven = CreateTexture(device, DXGI_FORMAT_R16G16B16A16_FLOAT, LevelDim(_width, 0), LevelDim(_height, 0), true,
                                  kUav);

    if (spare == nullptr || _fillLow == nullptr || _fillSurface == nullptr || _fillEven == nullptr)
        return;

    DlssNrFill_Dx12::Inputs f {};
    f.edit = _histEdit[_cur];
    f.guide = _histGuide[_cur];
    f.meta = _histMeta[_cur];
    f.level = _level[0];
    f.levelGuide = _levelGuide;

    if (_turned && in.turn != nullptr)
    {
        f.map = in.turn->Map();
        f.mapWidth = in.turn->MapWidth();
        f.mapHeight = in.turn->MapHeight();
    }

    f.motion = in.motion;
    f.motionWidth = (float) in.motionWidth;
    f.motionHeight = (float) in.motionHeight;
    f.mvToUvX = in.mvScaleX / (float) std::max(in.motionWidth, 1u);
    f.mvToUvY = in.mvScaleY / (float) std::max(in.motionHeight, 1u);
    f.all = in.fillAll;
    f.original = keep;
    f.known = _hueKnown;
    f.white = in.passthrough ? 1.0f : in.whitePoint;
    f.exposure = _exposure;
    f.exposurePreMul = in.exposurePreMul;

    if (in.ahead != nullptr)
    {
        for (ID3D12Resource*& r : _fillFresh)
            if (r == nullptr)
                r = CreateTexture(device, DXGI_FORMAT_R16G16B16A16_FLOAT, LevelDim(_width, 0), LevelDim(_height, 0),
                                  true, kUav);

        f.ahead = in.ahead;
    }

    in.fill->Run(cmd, f, _fillLow, _fillSurface, _fillEven, _fillFresh, spare, _width, _height);
    TakeSpare(spare);
}

// Follow the first pass. Between two answers, original in UNORDERED_ACCESS: the edit with its correction goes into the texture
// the last frame's was in, for the apply only, so the history stays as it was. On an answer, original shader-readable: what
// that pass said is held against it.
void DlssNrEditCache_Dx12::ListenPass(ID3D12GraphicsCommandList* cmd, const DlssNrCacheInputs& in, ID3D12Resource* original,
                                      bool answer)
{
    if (in.listen == nullptr)
    {
        for (ID3D12Resource*& r : _ear)
            Park(r);

        _heardAt = 0;
        return;
    }

    if (answer ? _heardAt == 0 || _heardAt + 1 != _frame : !in.aheadLast || (in.turn == nullptr && in.fill == nullptr))
        return;

    // Carried on only from the frame before.
    if (!answer && !in.aheadFresh && (_heardAt == 0 || _heardAt + 1 != _frame))
        return;

    using Listen = DlssNrListen_Dx12;
    const unsigned int qw = LevelDim(_width, 0), qh = LevelDim(_height, 0);

    if (_ear[0] == nullptr)
    {
        if (answer)
            return;

        for (int i = 0; i < Listen::kTextures; ++i)
        {
            const bool table = i >= Listen::Sums0, tiles = i == Listen::Trust0 || i == Listen::Trust1;
            _ear[i] = CreateTexture(_device,
                                    i == Listen::Counts ? DXGI_FORMAT_R32_SINT
                                    : table             ? DXGI_FORMAT_R32G32B32A32_FLOAT
                                                        : DXGI_FORMAT_R16G16B16A16_FLOAT,
                                    table   ? 256u
                                    : tiles ? (qw + 1) / 2
                                            : qw,
                                    i == Listen::Counts ? 64u
                                    : table             ? 16u
                                    : tiles             ? (qh + 1) / 2
                                                        : qh,
                                    true, kUav);
        }

        in.listen->Forget();
    }

    for (ID3D12Resource* r : _ear)
        if (r == nullptr)
            return;

    Listen::Inputs l {};
    l.edit = answer ? _histTarget[_cur] : _histEdit[_cur];
    l.meta = _histMeta[_cur];
    l.guide = _histGuide[_cur];
    l.levelGuide = _levelGuide;
    l.original = original;
    l.originalReadable = answer;
    l.ahead = in.ahead;
    l.motion = in.motion;
    l.motionWidth = (float) in.motionWidth;
    l.motionHeight = (float) in.motionHeight;
    l.mvToUvX = in.mvScaleX / (float) std::max(in.motionWidth, 1u);
    l.mvToUvY = in.mvScaleY / (float) std::max(in.motionHeight, 1u);
    l.exposure = _exposure;
    l.white = in.passthrough ? 1.0f : in.whitePoint;
    l.exposurePreMul = in.exposurePreMul;
    l.pan = _pan;
    l.width = _width, l.height = _height;
    l.quarterWidth = qw, l.quarterHeight = qh;

    // It was listened to on that very frame: nothing has moved since.
    if (_before)
        l.mvToUvX = l.mvToUvY = 0.0f;

    if (answer)
    {
        in.listen->Answer(cmd, l, _ear);
        _heardAt = 0;
        return;
    }

    ID3D12Resource* const spare = Spare(true);

    if (spare == nullptr)
        return;

    in.listen->Hear(cmd, l, _ear, in.aheadFresh, spare);
    _corrected = spare;
    _heardAt = _frame;
}

// The model has just answered: what it did to each colour joins what is known. original is shader-readable.
void DlssNrEditCache_Dx12::HuePass(ID3D12GraphicsCommandList* cmd, const DlssNrCacheInputs& in, ID3D12Resource* original)
{
    if (in.fill == nullptr || !in.fillAll)
        return;

    using Fill = DlssNrFill_Dx12;

    if (_hueCounts == nullptr)
        _hueCounts = CreateTexture(_device, DXGI_FORMAT_R32_SINT, Fill::kHueWidth, 7 * Fill::kHueHeight, true, kUav);

    for (auto& sum : _hueSum)
        if (sum == nullptr)
            sum = CreateTexture(_device, DXGI_FORMAT_R32G32B32A32_FLOAT, Fill::kHueWidth, 2 * Fill::kHueHeight, true, kUav);

    if (_hueKnown == nullptr)
        _hueKnown = CreateTexture(_device, DXGI_FORMAT_R16G16B16A16_FLOAT, Fill::kHueWidth, Fill::kHueHeight, true, kUav);

    if (_hueCounts == nullptr || _hueSum[0] == nullptr || _hueSum[1] == nullptr || _hueKnown == nullptr)
        return;

    const Fill::Hues hues { _hueCounts, _hueSum[_hueCur], _hueSum[1 - _hueCur], _hueKnown };
    in.fill->Learn(cmd, _histTarget[_cur], original, _exposure, in.passthrough ? 1.0f : in.whitePoint, in.exposurePreMul,
                   hues, _width, _height);
    _hueCur = 1 - _hueCur;
}

void DlssNrEditCache_Dx12::TemporalPass(ID3D12GraphicsCommandList* cmd, ID3D12Resource* target,
                                        ID3D12Resource* original, const DlssNrCacheInputs& in, ID3D12Resource* edit)
{
    // _histGuide[_cur] is this frame's guide, _histGuide[1 - _cur] last frame's: what the history was
    // shot on, for the depth test of its reprojection.
    const DlssNrEffects::Timed timed(cmd, DlssNrEffects::Cost_Smooth);

    // A recording keeps the edit before it is smoothed: log2, over the frame as the game drew it.
    if (DumpObserves())
        DumpExtra(cmd, _device, edit, kUav, "before_smoothing");

    ID3D12Resource* prev = _finalHist[_finalCur];
    ID3D12Resource* next = _finalHist[1 - _finalCur];

    DlssNrCacheConstants c = BaseConstants(in);
    c.Mode = DlssNrCacheMode_Temporal;

    // The anti pop-in reads this frame's and last frame's surroundings.
    const bool contexts = c.AntiPopStep > 0.0f && _context != nullptr && _contextPrev != nullptr;

    Barrier(cmd, edit, kUav, kSrv);
    Barrier(cmd, prev, kUav, kSrv);
    ID3D12Resource* guide = _turned && !_turnMerged ? _turnGuide : _histGuide[_cur];
    const bool turns = _turnMerged && TurnConstants(in, c);
    Barrier(cmd, guide, kUav, kSrv);
    Barrier(cmd, _histGuide[1 - _cur], kUav, kSrv);

    if (contexts)
    {
        Barrier(cmd, _context, kUav, kSrv);
        Barrier(cmd, _contextPrev, kUav, kSrv);
    }
    else
    {
        c.AntiPopStep = 0.0f;
    }

    // The regional lows the luminance stability and the anti pop-in read: the 12 px tent of this frame's edit
    // and of last frame's shown one, at a quarter of the frame -- one bilinear read each in mode 10 instead
    // of nine taps each per pixel.
    const bool split = c.LowTemporal > 0.0f || c.AntiPopStep > 0.0f;
    const unsigned int qw = LevelDim(_width, 0);
    const unsigned int qh = LevelDim(_height, 0);

    if (split)
    {
        for (ID3D12Resource** r : { &_regNow, &_regPrev })
        {
            if (*r == nullptr)
                *r = CreateTexture(_device, DXGI_FORMAT_R16G16B16A16_FLOAT, qw, qh, true, kUav);
        }
    }

    const bool regional = split && _regNow != nullptr && _regPrev != nullptr;

    if (regional)
    {
        DlssNrCacheConstants r = BaseConstants(in);
        r.Mode = DlssNrCacheMode_RegionalLow;
        r.Width = qw;
        r.Height = qh;
        r.SourceWidth = _width;
        r.SourceHeight = _height;

        ID3D12Resource* srvNow[kSrvCount] = { turns ? in.turn->Map() : nullptr, guide, nullptr, nullptr, nullptr, edit };
        ID3D12Resource* uavNow[kUavCount] = { _regNow };

        if (turns)
            TurnConstants(in, r);

        Pass(cmd, r, srvNow, uavNow, Groups(qw), Groups(qh));
        r.TurnReady = 0u;

        ID3D12Resource* srvPrev[kSrvCount] = { nullptr, _histGuide[1 - _cur], nullptr, nullptr, nullptr, prev };
        ID3D12Resource* uavPrev[kUavCount] = { _regPrev };
        Pass(cmd, r, srvPrev, uavPrev, Groups(qw), Groups(qh));

        Barrier(cmd, _regNow, kUav, kSrv);
        Barrier(cmd, _regPrev, kUav, kSrv);
        c.RegionalReady = 1u;
    }

    ID3D12Resource* srv[kSrvCount] = { turns ? in.turn->Map() : nullptr, guide, original, in.depth, in.motion,
                                       edit,    prev,             _histGuide[1 - _cur] };
    srv[13] = contexts ? _context : nullptr;
    srv[18] = contexts ? _contextPrev : nullptr;
    srv[20] = regional ? _regNow : nullptr;
    srv[21] = regional ? _regPrev : nullptr;
    ID3D12Resource* uav[kUavCount] = { target, nullptr, nullptr, next };
    Pass(cmd, c, srv, uav, Groups(_width), Groups(_height));

    if (regional)
    {
        Barrier(cmd, _regNow, kSrv, kUav);
        Barrier(cmd, _regPrev, kSrv, kUav);
    }

    if (contexts)
    {
        Barrier(cmd, _context, kSrv, kUav);
        Barrier(cmd, _contextPrev, kSrv, kUav);
    }

    Barrier(cmd, edit, kSrv, kUav);
    Barrier(cmd, prev, kSrv, kUav);
    Barrier(cmd, guide, kSrv, kUav);
    Barrier(cmd, _histGuide[1 - _cur], kSrv, kUav);

    _finalCur = 1 - _finalCur;
    _finalValid = true;
}

bool DlssNrEditCache_Dx12::RunCached(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* target,
                                     ID3D12Resource* keep, const DlssNrCacheInputs& in, bool accumulate)
{
    if (!_init || target == nullptr || keep == nullptr || in.depth == nullptr || in.motion == nullptr)
        return false;

    const DlssNrEffects::Together together(cmd);
    _exposure = in.useGameExposure ? in.exposure : nullptr;
    StampBegin(cmd);

    if (accumulate && (_modelHistory == 1 || _async) && EnsureAccumulator(device, in.motion))
        Accumulate(cmd, in);

    const unsigned int prev = _cur;
    const unsigned int next = 1 - _cur;
    _lent = false;

    DlssNrCacheConstants c = BaseConstants(in);

    // This frame's counters start from zero.
    c.Mode = DlssNrCacheMode_ClearStats;
    {
        ID3D12Resource* srv[kSrvCount] = {};
        ID3D12Resource* uav[kUavCount] = {};
        Pass(cmd, c, srv, uav, 1, 1);
    }

    DlssNrEffects::barriers.Wait(cmd, _stats);

    // Reproject: last frame's history onto this one, validated, plus the first pyramid level.
    Barrier(cmd, target, kUav, kSrv);
    Barrier(cmd, _histEdit[prev], kUav, kSrv);
    Barrier(cmd, _histGuide[prev], kUav, kSrv);
    Barrier(cmd, _histTarget[prev], kUav, kSrv);
    Barrier(cmd, _histPrint[prev], kUav, kSrv);
    Barrier(cmd, _histMeta[prev], kUav, kSrv);

    // Anti-ghosting and anti pop-in: the surroundings the fingerprint and the pop test compare with.
    const bool context = _context != nullptr && ((_ghostFlags & DlssNrCacheGhost_Context) != 0 || _antiPopStep > 0.0f);

    LookAround(cmd, in, target, prev, context);

    // Both were built since c was filled in: without this the reprojection searched the nearest surface again itself, nine
    // reads of the depth for every motion it wanted.
    c.DilatedReady = _dilatedReady ? 1u : 0u;
    c.StirReady = _stirReady ? 1u : 0u;
    c.Mode = DlssNrCacheMode_Reproject;
    _turnMerged = TurnConstants(in, c);

    {
        ID3D12Resource* srv[kSrvCount] = { _histEdit[prev], _histGuide[prev], target,  in.depth,
                                           in.motion,       nullptr,          nullptr, nullptr,
                                           nullptr,         _histPrint[prev], nullptr, _histTarget[prev] };
        srv[7] = _turnMerged ? in.turn->Map() : nullptr;
        srv[12] = _histMeta[prev];
        srv[13] = context ? _context : nullptr;
        srv[15] = _hueKnown; // what the model does to each colour: for where the light has changed a lot
        srv[16] = _seekReady ? _seek[_driftCur] : nullptr;
        Barrier(cmd, _hueKnown, kUav, kSrv);
        ID3D12Resource* uav[kUavCount] = { _histEdit[next], _histGuide[next], keep,
                                           _level[0],       _levelGuide,      _stats,
                                           _histTarget[next], _histPrint[next], _histMeta[next] };
        const DlssNrEffects::Timed timed(cmd, DlssNrEffects::Cost_Carry);
        Pass(cmd, c, srv, uav, Groups(_width), Groups(_height));
        Barrier(cmd, _hueKnown, kSrv, kUav);

        if (_seekReady)
            Barrier(cmd, _seek[_driftCur], kSrv, kUav);

        _seekReady = false;
        Stamp(cmd, 1);
    }

    Barrier(cmd, _histEdit[prev], kSrv, kUav);
    Barrier(cmd, _histGuide[prev], kSrv, kUav);
    Barrier(cmd, _histTarget[prev], kSrv, kUav);
    Barrier(cmd, _histPrint[prev], kSrv, kUav);
    Barrier(cmd, _histMeta[prev], kSrv, kUav);

    if (context)
        Barrier(cmd, _context, kSrv, kUav);

    Barrier(cmd, target, kSrv, kUav);

    // The counters go home on a readback looked at three frames from now.
    {
        const unsigned int slot = _statsSlot;

        D3D12_TEXTURE_COPY_LOCATION src {};
        src.pResource = _stats;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

        D3D12_TEXTURE_COPY_LOCATION dst {};
        dst.pResource = _statsReadback[slot];
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_UINT;
        dst.PlacedFootprint.Footprint.Width = kDlssNrCacheStatsWidth;
        dst.PlacedFootprint.Footprint.Height = kDlssNrCacheStatRows;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = 256;

        Barrier(cmd, _stats, kUav, D3D12_RESOURCE_STATE_COPY_SOURCE);
        DlssNrEffects::barriers.Flush(cmd);
        cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        Barrier(cmd, _stats, D3D12_RESOURCE_STATE_COPY_SOURCE, kUav);

        _statsFrame[slot] = _frame;
        _statsPending[slot] = true;
        _statsSlot = (slot + 1) % kDlssNrCacheStatSlots;
    }

    _cur = next;
    TurnPass(cmd, device, in, false);
    FillPass(cmd, device, in, keep);
    ListenPass(cmd, in, keep, false);

    // keep now holds the untouched frame; the apply reads it and writes target.
    Barrier(cmd, keep, kUav, kSrv);
    BuildCoarseLevels(cmd);
    Stamp(cmd, 2);
    ApplyPass(cmd, target, keep, in);

    if (_dumpWanted > 0 && _dumpObserve)
    {
        Barrier(cmd, target, kUav, kSrv);
        DumpRecord(cmd, device, target, keep, in);
        Barrier(cmd, target, kSrv, kUav);
    }

    if (_timing)
        PulseProbe(cmd, target, keep, in);

    Barrier(cmd, keep, kSrv, kUav);
    return true;
}

ID3D12Resource* DlssNrEditCache_Dx12::ModelMotion(ID3D12GraphicsCommandList* cmd, ID3D12Device* device,
                                                  const DlssNrCacheInputs& in, bool& resetModel)
{
    resetModel = false;
    _exposure = in.useGameExposure ? in.exposure : nullptr;

    // CacheAsync: the background answer is carried from this frame on, whatever the model is handed.
    if (_modelHistory == 2)
    {
        resetModel = true;

        if (_async)
            _accReset = true;

        return nullptr;
    }

    if (_modelHistory != 1 || in.motion == nullptr || !EnsureAccumulator(device, in.motion))
    {
        if (_async)
            _accReset = true;

        return nullptr;
    }

    Accumulate(cmd, in);

    // Read by the model now; EndFrame puts it back.
    Barrier(cmd, _accMv[_accCur], kUav, kSrv);
    _accInModelState = true;

    // The model has seen everything up to this frame; the next accumulation starts again from zero.
    _accReset = true;
    return _accMv[_accCur];
}

bool DlssNrEditCache_Dx12::CaptureRefresh(ID3D12GraphicsCommandList* cmd, ID3D12Device* device,
                                          ID3D12Resource* target, ID3D12Resource* original,
                                          const DlssNrCacheInputs& in, ID3D12Resource* nrFrame)
{
    if (!_init || target == nullptr || original == nullptr || in.depth == nullptr || in.motion == nullptr)
        return false;

    const DlssNrEffects::Together together(cmd);
    _exposure = in.useGameExposure ? in.exposure : nullptr;
    StampBegin(cmd);

    if (in.turn != nullptr)
        in.turn->Finish(cmd);

    const unsigned int prev = _cur;
    const unsigned int next = 1 - _cur;
    _lent = false;

    Barrier(cmd, target, kUav, kSrv);
    Barrier(cmd, _histEdit[prev], kUav, kSrv);
    Barrier(cmd, _histGuide[prev], kUav, kSrv);
    Barrier(cmd, _histTarget[prev], kUav, kSrv);
    Barrier(cmd, _histPrint[prev], kUav, kSrv);
    Barrier(cmd, _histMeta[prev], kUav, kSrv);

    if (!_before)
        DilatePass(cmd, in);

    // Anti-ghosting: the fingerprint stored with the model's answer includes the surroundings (and the
    // anti pop-in compares them with last frame's).
    const bool context = _context != nullptr && ((_ghostFlags & DlssNrCacheGhost_Context) != 0 || _antiPopStep > 0.0f);

    if (context && _before)
        Barrier(cmd, _context, kUav, kSrv);
    else if (context)
    {
        ContextPass(cmd, original, in);
        StirPass(cmd, in);
    }

    DlssNrCacheConstants c = BaseConstants(in);
    c.Mode = DlssNrCacheMode_Capture;
    // Nothing is learned from the first answer: there is none before it.
    const bool learns = LawResources() && _historyValid;
    c.LawReady = learns ? 1u : 0u;

    if (!_historyValid)
        _lawValid = false;

    c.AsyncWarp = nrFrame != nullptr ? 1u : 0u;

    // Soft refresh: last frame's edit on screen (the temporal stabiliser's), for the pixels that have nothing
    // carried to walk from.
    ID3D12Resource* shown =
        (_softRefresh && _crossfadeOn && _finalValid) ? _finalHist[_finalCur] : nullptr;
    c.SoftRefresh = shown != nullptr ? 1u : 0u;
    // The answer that comes a frame late: that frame has been shown, and this is it.
    c.WalkShown = shown == nullptr ? 0u : _before ? 2u : 1u;
    Barrier(cmd, shown, kUav, kSrv);
    {
        ID3D12Resource* srv[kSrvCount] = { _histEdit[prev], _histGuide[prev], original, in.depth,
                                           in.motion,       nrFrame != nullptr ? nrFrame : target, shown, nullptr,
                                           nullptr,         _histPrint[prev], nullptr,  _histTarget[prev] };
        srv[12] = _histMeta[prev];
        srv[13] = context ? _context : nullptr;
        ID3D12Resource* uav[kUavCount] = { _histEdit[next], _histGuide[next], learns ? _learnNow : nullptr, _level[0], _levelGuide, nullptr,
                                           _histTarget[next], _histPrint[next], _histMeta[next] };
        const DlssNrEffects::Timed timed(cmd, DlssNrEffects::Cost_Carry);
        Pass(cmd, c, srv, uav, Groups(_width), Groups(_height));
        Stamp(cmd, 6);
    }

    if (learns)
        LearnPass(cmd, in, prev, next);

    Barrier(cmd, shown, kSrv, kUav);

    Barrier(cmd, _histEdit[prev], kSrv, kUav);
    Barrier(cmd, _histGuide[prev], kSrv, kUav);
    Barrier(cmd, _histTarget[prev], kSrv, kUav);
    Barrier(cmd, _histPrint[prev], kSrv, kUav);
    Barrier(cmd, _histMeta[prev], kSrv, kUav);

    if (context)
        Barrier(cmd, _context, kSrv, kUav);

    const bool wasValid = _historyValid;
    _cur = next;
    _historyValid = true;
    HuePass(cmd, in, original);
    ListenPass(cmd, in, original, true);
    TurnPass(cmd, device, in, true);

    if (_dumpWanted > 0 && !_dumpObserve)
        DumpRecord(cmd, device, target, original, in);

    // The stored edit is the model's own unless something changed it -- the blend, the gains, the
    // anti-flicker or the despeckle -- in which case the frame on screen has to be the stored one too.
    // Without this the refresh frames showed the model's raw answer: exactly the frames where a speck
    // pops, unfiltered, while the frames between were steady.
    const bool rewrite = (_refreshBlend < 0.999f && wasValid) || std::abs(_lowGain - 1.0f) > 1e-3f ||
                         std::abs(_highGain - 1.0f) > 1e-3f || _debugView != 0 || (_stabilize > 0.0f && wasValid) ||
                         _despeckle || (_crossfadeOn && wasValid && _crossfade < 0.999f) || _temporal > 0.0f ||
                         _antiPopStep > 0.0f || // a pop lands on the frame the model runs: that is where it is held
                         nrFrame != nullptr;    // the background answer: target is still the game's frame

    Barrier(cmd, target, kSrv, kUav);

    // That frame has been shown.
    if (_before)
        return true;

    if (rewrite)
    {
        BuildCoarseLevels(cmd);
        Stamp(cmd, 2);
        ApplyPass(cmd, target, original, in);
    }

    if (_dumpWanted > 0 && _dumpObserve)
    {
        Barrier(cmd, target, kUav, kSrv);
        DumpRecord(cmd, device, target, original, in);
        Barrier(cmd, target, kSrv, kUav);
    }

    if (_timing)
        PulseProbe(cmd, target, original, in);

    return true;
}

void DlssNrEditCache_Dx12::CarryOn()
{
    _crossfade = 1.0f;
    _turnSince = std::max(_answerGap, 1u);
    _guidedNow = (_ghostFlags & DlssNrCacheGhost_Guided) != 0 && _debugView == 0;
}

bool DlssNrEditCache_Dx12::CaptureBefore(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* composed,
                                         ID3D12Resource* original, const DlssNrCacheInputs& in)
{
    // Written over already, where they have only just become possible.
    if (!_init || !_historyValid || _lent)
        return false;

    // This frame's own settings, for its RunCached.
    const float crossfade = _crossfade;
    const bool guided = _guidedNow;
    _crossfade = 1.0f / (float) std::max(_crossfadeSpan, 1u);
    _guidedNow = false;

    // Back to the history that frame started from: what was made on it since is still there.
    _cur = 1 - _cur;
    _before = true;

    if (_dilatedLast && _dilatedMv != nullptr && !_dilatedIsSrv)
    {
        Barrier(cmd, _dilatedMv, kUav, kSrv);
        _dilatedIsSrv = _dilatedReady = true;
    }

    if (_stirLast && _stir != nullptr && !_stirIsSrv)
    {
        Barrier(cmd, _stir, kUav, kSrv);
        _stirIsSrv = _stirReady = true;
    }

    const bool ok = CaptureRefresh(cmd, device, composed, original, in);

    // Not done: what was carried to that frame stands.
    if (!ok)
        _cur = 1 - _cur;

    _before = false;
    _dilatedReady = _stirReady = false;
    _crossfade = crossfade;
    _guidedNow = guided;

    // RunCached writes some of the same textures next.
    DlssNrEffects::barriers.Wait(cmd, nullptr);
    return ok;
}

bool DlssNrEditCache_Dx12::ConsumeAsync(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* target,
                                        ID3D12Resource* keep, ID3D12Resource* composed, ID3D12Resource* launchFrame,
                                        ID3D12Resource* launchDepth, const DlssNrCacheInputs& in)
{
    if (!_init || target == nullptr || keep == nullptr || composed == nullptr || launchFrame == nullptr ||
        launchDepth == nullptr || in.depth == nullptr || in.motion == nullptr || !EnsureAccumulator(device, in.motion))
        return false;

    if (_asyncWarp == nullptr)
        _asyncWarp = CreateTexture(device, DXGI_FORMAT_R16G16B16A16_FLOAT, _width, _height, true, kUav);

    if (_asyncWarp == nullptr)
        return false;

    _exposure = in.useGameExposure ? in.exposure : nullptr;

    // The motion from this frame back to the one the model saw, chained since that frame.
    Accumulate(cmd, in);
    ID3D12Resource* acc = _accMv[_accCur];

    // This frame stands in for a frame the model runs on: the crossfade starts its walk, nothing is guided.
    _crossfade = 1.0f / (float) std::max(_crossfadeSpan, 1u);
    _guidedNow = false;

    DlssNrCacheConstants c = BaseConstants(in);
    c.Mode = DlssNrCacheMode_AsyncWarp;

    Barrier(cmd, target, kUav, kSrv);
    Barrier(cmd, acc, kUav, kSrv);
    {
        ID3D12Resource* srv[kSrvCount] = { nullptr,  nullptr,     target,      in.depth, in.motion,
                                           composed, launchFrame, launchDepth, acc };
        ID3D12Resource* uav[kUavCount] = { keep, _asyncWarp };
        Pass(cmd, c, srv, uav, Groups(_width), Groups(_height));
    }
    Barrier(cmd, acc, kSrv, kUav);
    Barrier(cmd, target, kSrv, kUav);
    Barrier(cmd, keep, kUav, kSrv);
    Barrier(cmd, _asyncWarp, kUav, kSrv);

    const bool ok = CaptureRefresh(cmd, device, target, keep, in, _asyncWarp);

    Barrier(cmd, _asyncWarp, kSrv, kUav);
    Barrier(cmd, keep, kSrv, kUav);
    return ok;
}

void DlssNrEditCache_Dx12::EndFrame(ID3D12GraphicsCommandList* cmd)
{
    StampEnd(cmd);
    _exposure = nullptr;

    // Readable for the frame; back to its resting state, as every resource here ends a frame.
    if (_dilatedIsSrv && _dilatedMv != nullptr)
    {
        Barrier(cmd, _dilatedMv, kSrv, kUav);
        _dilatedIsSrv = false;
    }

    _dilatedKept = _dilatedReady, _stirKept = _stirReady, _keptAt = _frame;
    _dilatedReady = false;

    if (_stirIsSrv)
        Barrier(cmd, _stir, kSrv, kUav);

    _stirIsSrv = false;
    _stirReady = false;

    if (_accInModelState && _accMv[_accCur] != nullptr)
        Barrier(cmd, _accMv[_accCur], kSrv, kUav);

    _accInModelState = false;

    if (_dumpWanted > 0 && _dumpCaptured >= _dumpWanted && _dumpWriteAt != 0 && _frame >= _dumpWriteAt)
    {
        if (_dumpReference)
            DumpWriteReference();
        else
            DumpWrite();
    }
}

ID3D12Resource* DlssNrEditCache_Dx12::UpsampleModel(ID3D12GraphicsCommandList* cmd, ID3D12Device* device,
                                                    ID3D12Resource* fullProxy, ID3D12Resource* smallProxy,
                                                    ID3D12Resource* smallModel, bool passthrough, float sigma)
{
    if (!_init || fullProxy == nullptr || smallProxy == nullptr || smallModel == nullptr)
        return nullptr;

    const D3D12_RESOURCE_DESC fd = fullProxy->GetDesc();
    const D3D12_RESOURCE_DESC sd = smallProxy->GetDesc();

    // Two sizes in turn: each keeps its own, or one would be made anew every time.
    auto fits = [&fd](ID3D12Resource* r)
    {
        const D3D12_RESOURCE_DESC have = r->GetDesc();
        return have.Width == fd.Width && have.Height == fd.Height && have.Format == fd.Format;
    };

    if (_modelUp != nullptr && !fits(_modelUp))
        std::swap(_modelUp, _modelUpOther);

    if (_modelUp != nullptr)
    {
        const D3D12_RESOURCE_DESC have = _modelUp->GetDesc();

        if (have.Width != fd.Width || have.Height != fd.Height || have.Format != fd.Format)
            Park(_modelUp);
    }

    if (_modelUp == nullptr)
    {
        _modelUp = CreateTexture(device, fd.Format, (unsigned int) fd.Width, fd.Height, true, kUav);

        if (_modelUp == nullptr)
            return nullptr;
    }

    DlssNrCacheConstants c {};
    c.Mode = DlssNrCacheMode_JbuUpsample;
    c.Width = (unsigned int) fd.Width;
    c.Height = fd.Height;
    c.SourceWidth = (unsigned int) sd.Width;
    c.SourceHeight = sd.Height;
    c.Passthrough = passthrough ? 1u : 0u;
    c.JbuSigma = std::clamp(sigma, 0.005f, 1.0f);
    c.MaxLumaEdit = 1.5f;

    ID3D12Resource* srv[kSrvCount] = { nullptr, nullptr, fullProxy, nullptr, nullptr, smallProxy, smallModel };
    ID3D12Resource* uav[kUavCount] = { _modelUp };

    if (!Pass(cmd, c, srv, uav, Groups(c.Width), Groups(c.Height)))
        return nullptr;

    Barrier(cmd, _modelUp, kUav, kSrv);
    return _modelUp;
}

bool DlssNrEditCache_Dx12::CopyIn(ID3D12GraphicsCommandList* cmd, ID3D12Resource* src, ID3D12Resource* dst)
{
    if (!_init || cmd == nullptr || src == nullptr || dst == nullptr)
        return false;

    const D3D12_RESOURCE_DESC dd = dst->GetDesc();

    DlssNrCacheConstants c {};
    c.Mode = DlssNrCacheMode_Copy;
    c.Width = (unsigned int) dd.Width;
    c.Height = dd.Height;

    ID3D12Resource* srv[kSrvCount] = { nullptr, nullptr, src };
    ID3D12Resource* uav[kUavCount] = { dst };

    if (!Pass(cmd, c, srv, uav, Groups(c.Width), Groups(c.Height)))
        return false;

    // What follows reads it, as a UAV or after a transition.
    DlssNrEffects::barriers.Wait(cmd, dst);
    return true;
}

void DlssNrEditCache_Dx12::FinishUpsample(ID3D12GraphicsCommandList* cmd)
{
    if (_modelUp != nullptr)
        Barrier(cmd, _modelUp, kSrv, kUav);
}

void DlssNrEditCache_Dx12::DumpExtra(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* source,
                                     D3D12_RESOURCE_STATES state, const char* name)
{
    if (!DumpObserves() || source == nullptr || _dumpExtras.size() >= 128)
        return;

    DumpExtraTexture e;
    const D3D12_RESOURCE_DESC desc = source->GetDesc();
    UINT64 bytes = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &e.layout, &e.rows, &e.rowBytes, &bytes);
    e.readback = CreateReadback(device, bytes);

    if (e.readback == nullptr)
        return;

    e.frame = _dumpCaptured;
    e.name = name;

    D3D12_TEXTURE_COPY_LOCATION src {};
    src.pResource = source;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

    D3D12_TEXTURE_COPY_LOCATION dst {};
    dst.pResource = e.readback;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = e.layout;

    Barrier(cmd, source, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    DlssNrEffects::barriers.Flush(cmd);
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Barrier(cmd, source, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    _dumpExtras.push_back(std::move(e));
}

// Nothing more is recorded. What the GPU may still be writing to is only let go with the next recording.
void DlssNrEditCache_Dx12::CancelDump()
{
    _dumpWanted = 0;
    _dumpWriteAt = 0;
}

void DlssNrEditCache_Dx12::RequestDump(unsigned int frames, bool observe, const std::filesystem::path& folder,
                                       const std::string& notes)
{
    if (_dumpWanted > 0)
        return;

    DumpRelease();
    _dumpObserve = observe;
    _dumpReference = false;
    _dumpWarmUp = 0;
    _dumpFolder = folder;
    _dumpNotes = notes;
    _dumpWanted = std::clamp(frames, 2u, 32u);
    _dumpCaptured = 0;
    _dumpWriteAt = 0;
    LOG_INFO("DLSS-NR edit cache: measurement dump of {} frames requested", _dumpWanted);
}

bool DlssNrEditCache_Dx12::RequestReference(unsigned int frames, unsigned int passes, const std::filesystem::path& folder,
                                            const std::string& notes)
{
    if (_dumpWanted > 0 || _device == nullptr)
        return false;

    auto build = [this](ID3D12PipelineState*& pipeline, const char* entry)
    {
        if (pipeline != nullptr)
            return true;

        ID3DBlob* code = CompileShader(kReferenceHlsl, entry, "cs_5_0");

        if (code == nullptr)
            return false;

        const bool ok = CreateComputePipeline(_device, &pipeline, code->GetBufferPointer(), code->GetBufferSize(), nullptr);
        code->Release();
        return ok && pipeline != nullptr;
    };

    if (!build(_referencePipeline, "Reference") || !build(_referencePassPipeline, "ReferencePass"))
        return false;

    RequestDump(2, false, folder, notes);
    _dumpReference = true;
    _dumpPasses = std::clamp(passes, 1u, kDumpPasses + 1);
    _dumpWanted = std::clamp(frames, 2u, 120u);
    _dumpWarmUp = 6; // the model settles: it has just gone from one frame in several to all of them
    return true;
}

// The answer of a pass that another one follows, on the frame DumpRecord is about to take. game and answer: the picture the
// model is shown (NON_PIXEL_SHADER_RESOURCE) and what this pass made of it (UNORDERED_ACCESS); both are left so.
void DlssNrEditCache_Dx12::RecordReferencePass(ID3D12GraphicsCommandList* cmd, ID3D12Resource* game,
                                               ID3D12Resource* answer, unsigned int pass, const float* packed)
{
    if (!RecordsReference() || _dumpCaptured >= _dumpWanted || _dumpWarmUp > 0 || _dumpPassTex == nullptr ||
        _referencePassPipeline == nullptr || game == nullptr || answer == nullptr || pass + 1 >= _dumpPasses)
        return;

    DumpFrame& f = _dumpFrames[_dumpCaptured];

    if (pass == 0)
        f.passes = 0;

    DlssNrCacheConstants c {};
    c.Mode = DlssNrCacheMode_DumpPack;
    c.Width = _dumpWidth;
    c.Height = _dumpHeight;

    // Numbers this shader has no other use for.
    if (packed != nullptr)
    {
        c.HistoryValid = 1u;
        c.MvScaleX = packed[0], c.MvScaleY = packed[1];
        c.DepthTolerance = packed[2], c.ColourTolerance = packed[3];
        c.HighDecay = packed[4], c.RefreshBlend = packed[5];
    }

    Barrier(cmd, answer, kUav, kSrv);
    ID3D12Resource* srv[kSrvCount] = { nullptr, nullptr, game, nullptr, nullptr, answer };
    ID3D12Resource* uav[kUavCount] = { nullptr, nullptr, nullptr, _dumpPassTex };
    _passPipeline = _referencePassPipeline;
    const bool ran = Pass(cmd, c, srv, uav, Groups(_dumpWidth), Groups(_dumpHeight));
    _passPipeline = nullptr;
    Barrier(cmd, answer, kSrv, kUav);

    if (!ran)
        return;

    D3D12_TEXTURE_COPY_LOCATION src {};
    src.pResource = _dumpPassTex;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

    D3D12_TEXTURE_COPY_LOCATION dst {};
    dst.pResource = f.passReadback[pass];
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = f.passLayout;

    Barrier(cmd, _dumpPassTex, kUav, D3D12_RESOURCE_STATE_COPY_SOURCE);
    DlssNrEffects::barriers.Flush(cmd);
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Barrier(cmd, _dumpPassTex, D3D12_RESOURCE_STATE_COPY_SOURCE, kUav);
    f.passes = pass + 1;
}

void DlssNrEditCache_Dx12::DumpRecord(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* target,
                                      ID3D12Resource* original, const DlssNrCacheInputs& in)
{
    if (_dumpCaptured >= _dumpWanted)
        return;

    static const DXGI_FORMAT kWhole[3] = { DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                           DXGI_FORMAT_R32G32B32A32_FLOAT };
    // The game's picture, the model's change in it (log2, -4 to 4), motion and distances.
    static const DXGI_FORMAT kLight[3] = { DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM,
                                           DXGI_FORMAT_R16G16B16A16_FLOAT };
    const DXGI_FORMAT(&kFormats)[3] = _dumpReference ? kLight : kWhole;

    if (_dumpTex[0] == nullptr)
    {
        // What the bench works at, whatever the screen: 540 lines, or half of a smaller picture.
        _dumpHeight = _dumpReference ? std::min(_height, std::max(_height / 2, 1u)) : _height;
        _dumpHeight = _dumpReference ? std::min(_dumpHeight, 540u) : _dumpHeight;
        _dumpWidth = _dumpReference ? (unsigned int) std::lround((double) _width * _dumpHeight / _height) : _width;

        for (int i = 0; i < 3; ++i)
            _dumpTex[i] = CreateTexture(device, kFormats[i], _dumpWidth, _dumpHeight, true, kUav);

        if (_dumpReference && _dumpPasses > 1)
            _dumpPassTex = CreateTexture(device, kFormats[1], _dumpWidth, _dumpHeight, true, kUav);

        _dumpFrames.resize(_dumpWanted);

        for (auto& f : _dumpFrames)
        {
            for (unsigned int p = 0; _dumpPassTex != nullptr && p + 1 < _dumpPasses; ++p)
            {
                const D3D12_RESOURCE_DESC desc = _dumpPassTex->GetDesc();
                UINT64 bytes = 0;
                device->GetCopyableFootprints(&desc, 0, 1, 0, &f.passLayout, nullptr, nullptr, &bytes);
                f.passReadback[p] = CreateReadback(device, bytes);
            }

            for (int i = 0; i < 3; ++i)
            {
                D3D12_RESOURCE_DESC desc = _dumpTex[i] != nullptr ? _dumpTex[i]->GetDesc() : D3D12_RESOURCE_DESC {};
                UINT64 bytes = 0;
                device->GetCopyableFootprints(&desc, 0, 1, 0, &f.layout[i], nullptr, nullptr, &bytes);
                f.readback[i] = CreateReadback(device, bytes);
            }
        }

        bool ok = true;

        for (auto* t : _dumpTex)
            ok = ok && t != nullptr;

        for (auto& f : _dumpFrames)
        {
            for (auto* r : f.readback)
                ok = ok && r != nullptr;

            for (unsigned int p = 0; _dumpReference && p + 1 < _dumpPasses; ++p)
                ok = ok && f.passReadback[p] != nullptr;
        }

        if (!ok)
        {
            LOG_ERROR("DLSS-NR edit cache: not enough memory for a {}-frame dump at {}x{}", _dumpWanted, _width,
                      _height);
            DumpRelease();
            _dumpWanted = 0;
            return;
        }
    }

    if (_dumpWarmUp > 0)
    {
        --_dumpWarmUp;
        return;
    }

    // target is SRV here (CaptureRefresh), original is SRV from the main pass.
    DlssNrCacheConstants c = BaseConstants(in);
    c.Mode = DlssNrCacheMode_DumpPack;

    ID3D12Resource* srv[kSrvCount] = { nullptr, nullptr, original, in.depth, in.motion, target };

    // A recording: the distance as the game has it, in place of the light.
    if (_dumpObserve || _dumpReference)
    {
        srv[6] = in.gameDepth != nullptr ? in.gameDepth : in.depth;
        c.SourceWidth = 1u;
        c.SourceHeight = (in.gameDepth != nullptr ? in.gameDepthInverted : in.depthInverted) ? 1u : 0u;
    }

    ID3D12Resource* uav[kUavCount] = { _dumpTex[0], _dumpTex[2], nullptr, _dumpTex[1] };
    c.Width = _dumpWidth;
    c.Height = _dumpHeight;
    _passPipeline = _dumpReference ? _referencePipeline : nullptr;
    Pass(cmd, c, srv, uav, Groups(_dumpWidth), Groups(_dumpHeight));
    _passPipeline = nullptr;

    DumpFrame& f = _dumpFrames[_dumpCaptured];
    f.whitePoint = in.passthrough ? 1.0f : in.whitePoint;
    f.sinceRun = (unsigned int) (_frame - _lastRefresh);

    for (int i = 0; i < 3; ++i)
    {
        D3D12_TEXTURE_COPY_LOCATION src {};
        src.pResource = _dumpTex[i];
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

        D3D12_TEXTURE_COPY_LOCATION dst {};
        dst.pResource = f.readback[i];
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = f.layout[i];

        Barrier(cmd, _dumpTex[i], kUav, D3D12_RESOURCE_STATE_COPY_SOURCE);
        DlssNrEffects::barriers.Flush(cmd);
        cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        Barrier(cmd, _dumpTex[i], D3D12_RESOURCE_STATE_COPY_SOURCE, kUav);
    }

    ++_dumpCaptured;

    // Written well after the last copy, once the GPU is certainly past it: this path has no fence.
    if (_dumpCaptured >= _dumpWanted)
        _dumpWriteAt = _frame + 8;
}

void DlssNrEditCache_Dx12::DumpWrite()
{
    const auto dir = _dumpFolder.empty() ? Util::DllPath().remove_filename() / "dlssnr-cachedump" : _dumpFolder;
    std::error_code ec;

    if (_dumpFolder.empty())
        std::filesystem::remove_all(dir, ec);

    std::filesystem::create_directories(dir, ec);

    if (!_dumpNotes.empty())
        std::ofstream(dir / "settings.txt") << _dumpNotes;

    for (DumpExtraTexture& e : _dumpExtras)
    {
        void* mapped = nullptr;

        if (FAILED(e.readback->Map(0, nullptr, &mapped)) || mapped == nullptr)
            continue;

        // Rows without padding; size and DXGI format are in the name.
        std::ofstream f(dir / std::format("frame_{:03}_{}_{}x{}_format{}.bin", e.frame, e.name, e.layout.Footprint.Width,
                                          e.layout.Footprint.Height, (int) e.layout.Footprint.Format),
                        std::ios::binary);

        for (UINT y = 0; y < e.rows; ++y)
            f.write((const char*) mapped + e.layout.Offset + (size_t) y * e.layout.Footprint.RowPitch,
                    (std::streamsize) e.rowBytes);

        D3D12_RANGE nothing { 0, 0 };
        e.readback->Unmap(0, &nothing);
    }

    static const char* kNames[2][3] = { { "orig", "nr", "geo" }, { "game", "change", "place" } };
    static const char* kDescr[2][3] = { { "<f2", "<f2", "<f4" }, { "<u4", "<u4", "<f2" } };
    static const unsigned int kBpp[2][3] = { { 8, 8, 16 }, { 4, 4, 8 } };
    static const unsigned int kChannels[2][3] = { { 4, 4, 4 }, { 1, 1, 4 } };
    const int kind = _dumpReference ? 1 : 0;

    std::string whitePoints;
    std::string sinceRun;
    std::string passes; // how many of the passes before the last each frame has

    for (unsigned int k = 0; k < _dumpCaptured; ++k)
    {
        DumpFrame& f = _dumpFrames[k];

        for (int i = 0; i < 3; ++i)
        {
            void* mapped = nullptr;

            if (FAILED(f.readback[i]->Map(0, nullptr, &mapped)) || mapped == nullptr)
                continue;

            char name[64];
            snprintf(name, sizeof(name), "frame_%03u_%s.npy", k, kNames[kind][i]);
            WriteNpy(dir / name, kDescr[kind][i], _dumpHeight, _dumpWidth, kChannels[kind][i],
                     (const unsigned char*) mapped + f.layout[i].Offset, (size_t) _dumpWidth * kBpp[kind][i],
                     f.layout[i].Footprint.RowPitch);

            D3D12_RANGE nothing { 0, 0 };
            f.readback[i]->Unmap(0, &nothing);
        }

        for (unsigned int p = 0; p < f.passes; ++p)
        {
            void* mapped = nullptr;

            if (FAILED(f.passReadback[p]->Map(0, nullptr, &mapped)) || mapped == nullptr)
                continue;

            WriteNpy(dir / std::format("frame_{:03}_pass{}.npy", k, p + 1), "<u4", _dumpHeight, _dumpWidth, 1,
                     (const unsigned char*) mapped + f.passLayout.Offset, (size_t) _dumpWidth * 4,
                     f.passLayout.Footprint.RowPitch);

            D3D12_RANGE nothing { 0, 0 };
            f.passReadback[p]->Unmap(0, &nothing);
        }

        passes += std::format("{}{}", k == 0 ? "" : ", ", f.passes);

        char wp[32];
        snprintf(wp, sizeof(wp), "%s%.6f", k == 0 ? "" : ", ", f.whitePoint);
        whitePoints += wp;
        sinceRun += std::format("{}{}", k == 0 ? "" : ", ", f.sinceRun);
    }

    std::ofstream manifest(dir / "manifest.json");
    manifest << "{\n"
             << "  \"frames\": " << _dumpCaptured << ",\n"
             << "  \"width\": " << _width << ",\n"
             << "  \"height\": " << _height << ",\n"
             << "  \"white_points\": [" << whitePoints << "],\n"
             << "  \"frames_since_model\": [" << sinceRun << "],\n"
             << "  \"epsilon_rule\": \"white_point / 512\",\n"
             << "  \"observe\": " << (_dumpObserve ? "true" : "false") << ",\n"
             << "  \"reference\": " << (_dumpReference ? "true" : "false") << ",\n"
             << "  \"passes\": " << (_dumpReference ? _dumpPasses : 0u) << ",\n"
             << "  \"passes_before_the_last\": [" << passes << "],\n"
             << "  \"orig\": \"the frame as the upscaler wrote it, linear, RGBA float16\",\n"
             << "  \"nr\": \"the same frame after Neural Rendering (the model ran on every dumped frame)\",\n"
             << "  \"geo\": \"float32: [0:2] uv offset to the PREVIOUS frame (prev_uv = uv + geo.xy), "
                "[2] pseudo-linear depth (proportional to view depth), "
             << (_dumpObserve ? "[3] the same as the game has it, far scenery not merged" : "[3] log2 luma of orig") << "\"\n"
             << "}\n";

    _dumpWritten = _dumpCaptured;
    LOG_INFO("DLSS-NR edit cache: wrote {} dumped frames to {}", _dumpCaptured, dir.string());

    DumpRelease();
    _dumpWanted = 0;
}

std::atomic<int> DlssNrEditCache_Dx12::s_dumpsWriting = 0;

// A reference goes in one file, <folder>.nrclip, on a thread of its own: packing some seconds of it takes a while, and the
// game goes on meanwhile. The frames' memory goes with it.
void DlssNrEditCache_Dx12::DumpWriteReference()
{
    struct Job
    {
        std::vector<DumpFrame> frames;
        std::filesystem::path path;
        std::string notes;
        std::string manifest;
        unsigned int width, height;
    };

    auto job = std::make_shared<Job>();
    job->frames = std::move(_dumpFrames);
    _dumpFrames.clear();
    job->path = _dumpFolder;
    job->path += ".nrclip";
    job->notes = _dumpNotes;
    job->width = _dumpWidth;
    job->height = _dumpHeight;

    std::string whites, passes;

    for (size_t k = 0; k < job->frames.size(); ++k)
    {
        whites += std::format("{}{:.6f}", k == 0 ? "" : ", ", job->frames[k].whitePoint);
        passes += std::format("{}{}", k == 0 ? "" : ", ", job->frames[k].passes);
    }

    job->manifest = std::format("{{\"frames\": {}, \"width\": {}, \"height\": {}, \"white_points\": [{}], \"reference\": true, "
                                "\"passes\": {}, \"passes_before_the_last\": [{}]}}\n",
                                job->frames.size(), _width, _height, whites, _dumpPasses, passes);
    ++s_dumpsWriting;

    std::thread(
        [job]()
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
            using Kind = DlssNr::ClipWriter::Kind;
            static const char* kNames[3] = { "game", "change", "place" };
            static const Kind kKinds[3] = { Kind::R11G11B10, Kind::R10G10B10, Kind::Four16 };

            try
            {
                std::error_code error;
                std::filesystem::create_directories(job->path.parent_path(), error);
                DlssNr::ClipWriter clip(job->path);
                clip.Text("manifest", job->manifest);
                clip.Text("settings", job->notes);

                auto put = [&](ID3D12Resource*& readback, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& layout, const char* name,
                               uint32_t frame, Kind kind)
                {
                    void* mapped = nullptr;

                    if (readback != nullptr && SUCCEEDED(readback->Map(0, nullptr, &mapped)) && mapped != nullptr)
                    {
                        clip.Texture(name, frame, kind, job->width, job->height, (const uint8_t*) mapped + layout.Offset,
                                     layout.Footprint.RowPitch);
                        D3D12_RANGE nothing { 0, 0 };
                        readback->Unmap(0, &nothing);
                    }

                    // One by one: it is a lot of memory.
                    SAFE_RELEASE(readback);
                };

                for (uint32_t k = 0; k < job->frames.size(); ++k)
                {
                    DumpFrame& f = job->frames[k];

                    for (int i = 0; i < 3; ++i)
                        put(f.readback[i], f.layout[i], kNames[i], k, kKinds[i]);

                    for (unsigned int p = 0; p < f.passes; ++p)
                        put(f.passReadback[p], f.passLayout, p == 0 ? "pass1" : "pass2", k, Kind::R10G10B10);
                }

                if (!clip.Finish())
                    LOG_ERROR("DLSS-NR edit cache: could not write {}", job->path.string());
            }
            catch (...)
            {
            }

            for (DumpFrame& f : job->frames)
            {
                for (auto& r : f.readback)
                    SAFE_RELEASE(r);

                for (auto& r : f.passReadback)
                    SAFE_RELEASE(r);
            }

            --s_dumpsWriting;
        })
        .detach();

    _dumpWritten = _dumpCaptured;
    DumpRelease();
    _dumpWanted = 0;
}

void DlssNrEditCache_Dx12::DumpRelease()
{
    for (auto& t : _dumpTex)
    {
        if (t != nullptr)
            Park(t);
    }

    if (_dumpPassTex != nullptr)
        Park(_dumpPassTex);

    for (auto& f : _dumpFrames)
    {
        for (auto& r : f.readback)
            SAFE_RELEASE(r); // readback memory: nothing on the GPU references it once written

        for (auto& r : f.passReadback)
            SAFE_RELEASE(r);
    }

    for (auto& e : _dumpExtras)
        SAFE_RELEASE(e.readback);

    _dumpExtras.clear();
    _dumpFrames.clear();
    _dumpCaptured = 0;
    _dumpWriteAt = 0;
}

// The pulse probe. target (UNORDERED_ACCESS) holds the frame on screen, original (NON_PIXEL_SHADER_RESOURCE) the
// untouched one; both are left so. Mode 19 at a quarter of the frame, its sums copied home with the frame's
// position in the model's cycle.
void DlssNrEditCache_Dx12::PulseProbe(ID3D12GraphicsCommandList* cmd, ID3D12Resource* target,
                                      ID3D12Resource* original, const DlssNrCacheInputs& in)
{
    const unsigned int qw = LevelDim(_width, 0);
    const unsigned int qh = LevelDim(_height, 0);

    for (ID3D12Resource** r : { &_pulse[0], &_pulse[1] })
    {
        if (*r == nullptr)
            *r = CreateTexture(_device, DXGI_FORMAT_R32_FLOAT, qw, qh, true, kUav);
    }

    if (_pulseStats == nullptr)
        _pulseStats = CreateTexture(_device, DXGI_FORMAT_R32_UINT, kPulseSlots, 3, true, kUav);

    const unsigned int slot = _pulseSlot;

    if (_pulseReadback[slot] == nullptr)
        _pulseReadback[slot] = CreateReadback(_device, 256 * 3);

    if (_pulse[0] == nullptr || _pulse[1] == nullptr || _pulseStats == nullptr || _pulseReadback[slot] == nullptr)
        return;

    ID3D12Resource* now = _pulse[_pulseCur];
    ID3D12Resource* prev = _pulse[1 - _pulseCur];

    // Last frame's surroundings and this frame's, where both were built (the anti pop-in and the fingerprint's
    // context build them): the step is only counted where the frame itself stayed put.
    const bool contexts = _context != nullptr && _contextPrev != nullptr && _contextFrame == _frame && _contextPrevValid;

    DlssNrCacheConstants c = BaseConstants(in);
    c.StatsSlot = slot;

    c.Mode = DlssNrCacheMode_ClearStats;
    {
        ID3D12Resource* srv[kSrvCount] = {};
        ID3D12Resource* uav[kUavCount] = {};
        uav[5] = _pulseStats;
        Pass(cmd, c, srv, uav, 1, 1);
    }

    DlssNrEffects::barriers.Wait(cmd, _pulseStats);

    Barrier(cmd, target, kUav, kSrv);
    Barrier(cmd, prev, kUav, kSrv);

    if (contexts)
    {
        Barrier(cmd, _context, kUav, kSrv);
        Barrier(cmd, _contextPrev, kUav, kSrv);
    }

    c.Mode = DlssNrCacheMode_PulseProbe;
    c.Width = qw;
    c.Height = qh;
    c.SourceWidth = _width;
    c.SourceHeight = _height;
    c.HistoryValid = _pulsePrevValid && _pulsePrevFrame + 1 == _frame ? 1u : 0u;
    c.ProbeContext = contexts ? 1u : 0u;
    {
        ID3D12Resource* srv[kSrvCount] = { nullptr, nullptr, original, in.depth, in.motion, target, prev };
        srv[13] = contexts ? _context : nullptr;
        srv[18] = contexts ? _contextPrev : nullptr;
        ID3D12Resource* uav[kUavCount] = { now };
        uav[5] = _pulseStats;
        Pass(cmd, c, srv, uav, Groups(qw), Groups(qh));
    }

    if (contexts)
    {
        Barrier(cmd, _context, kSrv, kUav);
        Barrier(cmd, _contextPrev, kSrv, kUav);
    }

    Barrier(cmd, prev, kSrv, kUav);
    Barrier(cmd, target, kSrv, kUav);

    {
        D3D12_TEXTURE_COPY_LOCATION src {};
        src.pResource = _pulseStats;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

        D3D12_TEXTURE_COPY_LOCATION dst {};
        dst.pResource = _pulseReadback[slot];
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_UINT;
        dst.PlacedFootprint.Footprint.Width = kPulseSlots;
        dst.PlacedFootprint.Footprint.Height = 3;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = 256;

        Barrier(cmd, _pulseStats, kUav, D3D12_RESOURCE_STATE_COPY_SOURCE);
        DlssNrEffects::barriers.Flush(cmd);
        cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        Barrier(cmd, _pulseStats, D3D12_RESOURCE_STATE_COPY_SOURCE, kUav);
    }

    _pulseFrame[slot] = _frame;
    _pulsePhase[slot] = (unsigned int) std::min<unsigned long long>(_frame - _lastRefresh, Status::kPulsePhases - 1);
    _pulseSlot = (slot + 1) % kPulseSlots;
    _pulseCur = 1 - _pulseCur;
    _pulsePrevValid = true;
    _pulsePrevFrame = _frame;
}

// The probe's sums, four frames late, sorted by frame since the model ran; to the log every 240 frames.
void DlssNrEditCache_Dx12::ConsumePulse()
{
    for (unsigned int s = 0; s < kPulseSlots; ++s)
    {
        if (_pulseFrame[s] == 0 || _frame - _pulseFrame[s] < 4 || _pulseReadback[s] == nullptr)
            continue;

        void* mapped = nullptr;
        D3D12_RANGE range { 0, 256 * 3 };

        if (SUCCEEDED(_pulseReadback[s]->Map(0, &range, &mapped)) && mapped != nullptr)
        {
            const uint32_t* row0 = (const uint32_t*) mapped;
            const uint32_t* row1 = (const uint32_t*) ((const unsigned char*) mapped + 256);
            const uint32_t* row2 = (const uint32_t*) ((const unsigned char*) mapped + 512);
            const unsigned int p = _pulsePhase[s];
            const double texels = (double) LevelDim(_width, 0) * (double) LevelDim(_height, 0);

            _pulseSum[p] += row0[s] * 1e-4;
            _pulseWeight[p] += row1[s] * 1e-3;
            _pulseDetailSum[p] += texels > 0.0 ? row2[s] * 1e-4 / texels : 0.0;
            ++_pulseDetailCount[p];
            ++_pulseMeasured;

            D3D12_RANGE nothing { 0, 0 };
            _pulseReadback[s]->Unmap(0, &nothing);
        }

        _pulseFrame[s] = 0;
    }

    if (_pulseMeasured < 240)
        return;

    std::string steps, details;
    double all = 0.0, allWeight = 0.0;
    unsigned int phases = 0;

    for (int p = 0; p < Status::kPulsePhases; ++p)
    {
        if (_pulseDetailCount[p] == 0)
            continue;

        phases = (unsigned int) p + 1;
        const double step = _pulseWeight[p] > 1e-6 ? _pulseSum[p] / _pulseWeight[p] : -1.0;
        const double detail = _pulseDetailSum[p] / _pulseDetailCount[p];
        _pulseShownStep[p] = (float) step;
        _pulseShownDetail[p] = (float) detail;
        steps += std::format(" {:.4f}", step);
        details += std::format(" {:.4f}", detail);
        all += _pulseSum[p];
        allWeight += _pulseWeight[p];
    }

    _pulseShownPhases = phases;
    LOG_INFO("DLSS-NR pulse (model every {} frames): regional step {:.4f} stop per frame; by frame since the "
             "model ran:{} | detail:{}",
             std::max(1u, _intervalNow), allWeight > 1e-6 ? all / allWeight : -1.0, steps, details);

    std::fill(std::begin(_pulseSum), std::end(_pulseSum), 0.0);
    std::fill(std::begin(_pulseWeight), std::end(_pulseWeight), 0.0);
    std::fill(std::begin(_pulseDetailSum), std::end(_pulseDetailSum), 0.0);
    std::fill(std::begin(_pulseDetailCount), std::end(_pulseDetailCount), 0u);
    _pulseMeasured = 0;
}

const char* DlssNrEditCache_Dx12::StageName(int stage)
{
    static const char* kNames[Status::kStages] = { "context", "reproject", "pyramid", "apply",
                                                   "guided",  "temporal",  "capture" };
    return stage >= 0 && stage < Status::kStages ? kNames[stage] : "";
}

// Timestamps on the game's own list: one at the start, one after each pass, resolved at the end of the
// frame into a ring read several frames later (there is no fence on this path, as for the counters).
void DlssNrEditCache_Dx12::StampBegin(ID3D12GraphicsCommandList* cmd)
{
    _stampOpen = false;

    if (!_timing || cmd == nullptr || _device == nullptr)
        return;

    if (_stampHeap == nullptr)
    {
        D3D12_QUERY_HEAP_DESC qd {};
        qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qd.Count = kStampSlots * kStampsPerFrame;

        if (FAILED(_device->CreateQueryHeap(&qd, IID_PPV_ARGS(&_stampHeap))))
        {
            _stampHeap = nullptr;
            _timing = false;
            return;
        }

        _stampReadback = CreateReadback(_device, kStampSlots * kStampsPerFrame * sizeof(UINT64));

        if (_stampReadback == nullptr)
        {
            SAFE_RELEASE(_stampHeap);
            _timing = false;
            return;
        }
    }

    _stampOpen = true;
    _stampCount[_stampSlot] = 1;
    _stampStage[_stampSlot][0] = -1;
    cmd->EndQuery(_stampHeap, D3D12_QUERY_TYPE_TIMESTAMP, _stampSlot * kStampsPerFrame);
}

void DlssNrEditCache_Dx12::Stamp(ID3D12GraphicsCommandList* cmd, int stage)
{
    if (!_stampOpen || _stampCount[_stampSlot] >= kStampsPerFrame)
        return;

    const unsigned int i = _stampCount[_stampSlot]++;
    _stampStage[_stampSlot][i] = stage;
    cmd->EndQuery(_stampHeap, D3D12_QUERY_TYPE_TIMESTAMP, _stampSlot * kStampsPerFrame + i);
}

void DlssNrEditCache_Dx12::StampEnd(ID3D12GraphicsCommandList* cmd)
{
    if (!_stampOpen)
        return;

    _stampOpen = false;
    cmd->ResolveQueryData(_stampHeap, D3D12_QUERY_TYPE_TIMESTAMP, _stampSlot * kStampsPerFrame,
                          _stampCount[_stampSlot], _stampReadback, _stampSlot * kStampsPerFrame * sizeof(UINT64));
    _stampFrame[_stampSlot] = _frame;
    _stampSlot = (_stampSlot + 1) % kStampSlots;
}

void DlssNrEditCache_Dx12::ConsumeStamps()
{
    auto* queue = (ID3D12CommandQueue*) State::Instance().currentCommandQueue;
    UINT64 frequency = 0;

    if (_stampReadback == nullptr || queue == nullptr || FAILED(queue->GetTimestampFrequency(&frequency)) ||
        frequency == 0)
        return;

    for (unsigned int s = 0; s < kStampSlots; ++s)
    {
        // Four frames of distance before the slot is read; it is written again eight frames on.
        if (_stampFrame[s] == 0 || _frame - _stampFrame[s] < 4 || _stampCount[s] < 2)
            continue;

        D3D12_RANGE range { s * kStampsPerFrame * sizeof(UINT64), (s + 1) * kStampsPerFrame * sizeof(UINT64) };
        void* mapped = nullptr;

        if (SUCCEEDED(_stampReadback->Map(0, &range, &mapped)) && mapped != nullptr)
        {
            const UINT64* t = (const UINT64*) mapped + s * kStampsPerFrame;

            for (unsigned int i = 1; i < _stampCount[s]; ++i)
            {
                const int stage = _stampStage[s][i];

                if (stage < 0 || stage >= Status::kStages || t[i] < t[i - 1])
                    continue;

                const double ms = (double) (t[i] - t[i - 1]) * 1000.0 / (double) frequency;
                _stageMs[stage] = _stageSeen[stage] ? _stageMs[stage] * 0.9 + ms * 0.1 : ms;
                _stageSeen[stage] = true;
            }

            // And to the log every few hundred frames, so a run can be compared with another without
            // reading the screen.
            if (_frame - _timingLogFrame >= 300)
            {
                _timingLogFrame = _frame;
                std::string line;

                for (int k = 0; k < Status::kStages; ++k)
                {
                    if (_stageSeen[k])
                        line += std::format(" {} {:.3f}", StageName(k), _stageMs[k]);
                }

                LOG_INFO("DLSS-NR edit cache GPU ms:{}", line);
            }

            D3D12_RANGE nothing { 0, 0 };
            _stampReadback->Unmap(0, &nothing);
        }

        _stampFrame[s] = 0;
    }
}

DlssNrEditCache_Dx12::Status DlssNrEditCache_Dx12::GetStatus() const
{
    Status s {};
    s.active = _historyValid;
    s.refreshes = _refreshes;
    s.cached = _cachedFrames;
    s.framesSinceRefresh = (unsigned int) (_frame - _lastRefresh);
    s.lastRejected = _lastRejected;
    s.cumulativeRejected = _cumulativeRejected;
    s.lastRefreshReason = _refreshReason;
    s.regime = _regime;
    s.dumpWritten = _dumpWritten;
    s.dumpActive = _dumpWanted > 0;
    s.ghostFlags = _ghostFlags;
    s.intervalNow = std::max(1u, _intervalNow);
    s.printRejected = _printRejected;
    s.speed = std::max(_speed, 0.0f);
    s.budgetFloor = _budgetFloor;
    s.costRefresh = _costRefresh;
    s.costCached = _costCached;

    for (int i = 0; i < Status::kStages; ++i)
        s.stageMs[i] = _stageSeen[i] ? _stageMs[i] : -1.0;

    s.pulsePhases = _timing ? _pulseShownPhases : 0;

    for (int i = 0; i < Status::kPulsePhases; ++i)
    {
        s.pulseStep[i] = _pulseShownStep[i];
        s.pulseDetail[i] = _pulseShownDetail[i];
    }

    return s;
}
