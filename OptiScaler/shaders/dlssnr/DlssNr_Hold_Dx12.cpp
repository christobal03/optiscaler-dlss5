#include "pch.h"
#include "DlssNr_Hold_Dx12.h"
#include <dlssnr/DlssNr_GpuTrace.h>
#include "../Shader_Common.h"

#include <cmath>

static const char* kHoldHlsl = R"(
cbuffer C : register(b0)
{
    uint2 Size; uint2 Cells;
    uint2 DepthSize; uint2 MotionSize;
    float2 MvToUv; float DepthInverted; float Restart;
    float Dark; float Follow; int2 Along;
};
Texture2D<float4> T0 : register(t0);
Texture2D<float4> T1 : register(t1);
Texture2D<float4> T2 : register(t2);
Texture2D<float4> T3 : register(t3);
Texture2D<float4> T4 : register(t4);
RWTexture2D<float4> Out0 : register(u0);
RWTexture2D<float4> Out1 : register(u1);
RWTexture2D<float> OutFar : register(u2);
SamplerState Linear : register(s0);

static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);
static const float kCell = 8.0;
static const float kSame = 0.35; // how much further something is that is another thing: a quarter

float Away(Texture2D<float4> depth, float2 uv)
{
    float d = depth.Load(int3(min(uint2(saturate(uv) * DepthSize), DepthSize - 1), 0)).r;
    return log2(max(DepthInverted > 0.5 ? d : 1.0 - d, 0.0) + 1e-7);
}

float Same(float a, float b)
{
    float d = (a - b) / kSame;
    return exp(-min(d * d, 30.0));
}

// T0 edited, T1 game, T2 depth: what was added, and the light of the game.
[numthreads(8, 8, 1)]
void Gather(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Cells)) return;

    float2 px = 1.0 / float2(Size), uv = (float2(id.xy) + 0.5) * kCell * px;
    float away = Away(T2, uv);
    float4 sum = 0.0;
    float all_ = 0.0;

    // Sixty-four pixels of each, in sixteen filtered reads.
    [unroll] for (int k = 0; k < 16; ++k)
    {
        float2 at = uv + (float2(k % 4, k / 4) * 2.0 - 3.0) * px;
        float3 e = max(T0.SampleLevel(Linear, at, 0).rgb, 0.0) + Dark, g = max(T1.SampleLevel(Linear, at, 0).rgb, 0.0) + Dark;
        float w = Same(Away(T2, at), away) + 1e-3;
        float4 v = float4(log2(e / g), log2(dot(g, kLuma)));

        if (all(abs(v) < 40.0))
            sum += v * w, all_ += w;
    }

    Out0[id.xy] = all_ > 0.0 ? sum / all_ : 0.0;
    OutFar[id.xy] = away;
}

// T0 what is to be made broad, T1 how far.
[numthreads(8, 8, 1)]
void Blur(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Cells)) return;

    float away = T1.Load(int3(id.xy, 0)).r;
    float4 sum = 0.0;
    float all_ = 0.0;

    [loop] for (int k = -8; k <= 8; ++k)
    {
        int2 at = int2(id.xy) + Along * k;

        if (any(at < 0) || any(at >= int2(Cells))) continue;

        float w = exp(-k * k / 32.0) * Same(T1.Load(int3(at, 0)).r, away);
        sum += T0.Load(int3(at, 0)) * w, all_ += w;
    }

    Out0[id.xy] = sum / max(all_, 1e-6);
}

// What was shown on this surface the frame before. a: how much of it is known.
float Before(int2 cell, out float4 was)
{
    float2 uv = (float2(cell) + 0.5) * kCell / float2(Size);
    float away = T1.Load(int3(cell, 0)).r;
    float2 q = uv + T4.Load(int3(min(uint2(saturate(uv) * MotionSize), MotionSize - 1), 0)).rg * MvToUv;
    was = 0.0;

    if (!(all(q >= 0.0) && all(q <= 1.0))) return 0.0;

    float2 at = q * float2(Size) / kCell - 0.5, part = frac(at);
    int2 first = int2(floor(at));
    float sum = 0.0;

    [unroll] for (int k = 0; k < 4; ++k)
    {
        int2 o = int2(k & 1, k >> 1), there = clamp(first + o, 0, int2(Cells) - 1);
        float w = (o.x ? part.x : 1.0 - part.x) * (o.y ? part.y : 1.0 - part.y);
        w *= abs(T3.Load(int3(there, 0)).r - away) < kSame ? 1.0 : 0.0;
        was += T2.Load(int3(there, 0)) * w, sum += w;
    }

    was /= max(sum, 1e-6);
    return sum > 0.05 && all(abs(was) < 40.0) ? 1.0 : 0.0;
}

// T0 the broad part now, T1 how far now, T2 what was shown, T3 how far then, T4 motion.
[numthreads(8, 8, 1)]
void Hold(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Cells)) return;

    float4 now = T0.Load(int3(id.xy, 0)), shown = now;

    if (Restart < 0.5)
    {
        float4 was;

        if (Before(int2(id.xy), was) < 0.5)
        {
            // It has just come into view: as what is next to it on the same surface.
            float away = T1.Load(int3(id.xy, 0)).r, sum = 0.0;
            was = 0.0;

            [loop] for (int k = 1; k <= 24; ++k)
            {
                float a = k * 2.39996, r = 2.6 * sqrt((float) k);
                int2 at = int2(id.xy) + int2(round(float2(cos(a), sin(a)) * r));
                float4 v;

                if (any(at < 0) || any(at >= int2(Cells)) || abs(T1.Load(int3(at, 0)).r - away) >= kSame || Before(at, v) < 0.5) continue;

                float w = exp(-r * r / 72.0);
                was += v * w, sum += w;
            }

            was = lerp(now, was / max(sum, 1e-6), saturate(sum));
        }

        // Another light of the game: it is not held on to.
        float other = (now.a - was.a) / 1.2;
        shown = lerp(was, now, max(Follow, 1.0 - exp(-other * other)));
    }

    if (!all(abs(shown) < 40.0) || !all(abs(now) < 40.0))
        shown = now = 0.0;

    Out0[id.xy] = shown;
    Out1[id.xy] = float4(clamp(shown.rgb - now.rgb, -1.5, 1.5), 0.0);
}

// T0 edited, T1 how far, T2 what is to be added, T3 depth.
[numthreads(8, 8, 1)]
void Lay(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Size)) return;

    float2 at = (float2(id.xy) + 0.5) / kCell - 0.5, part = frac(at);
    int2 first = int2(floor(at));
    float away = Away(T3, (float2(id.xy) + 0.5) / float2(Size));
    float3 by = 0.0;
    float sum = 0.0;

    [unroll] for (int k = 0; k < 4; ++k)
    {
        int2 o = int2(k & 1, k >> 1), there = clamp(first + o, 0, int2(Cells) - 1);
        float w = (o.x ? part.x : 1.0 - part.x) * (o.y ? part.y : 1.0 - part.y) * (Same(T1.Load(int3(there, 0)).r, away) + 1e-3);
        by += T2.Load(int3(there, 0)).rgb * w, sum += w;
    }

    by /= max(sum, 1e-6);

    // A three hundredth is not seen, and what is there already is right.
    if (all(abs(by) < 0.004)) return;

    float4 e = T0.Load(int3(id.xy, 0));
    Out0[id.xy] = float4(max((max(e.rgb, 0.0) + Dark) * exp2(by) - Dark, 0.0), e.a);
}
)";

static constexpr auto kHoldRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static constexpr auto kHoldRest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

static DXGI_FORMAT HoldViewFormat(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return f;
    }
}

static void HoldBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
    list->ResourceBarrier(1, &b);
}

DlssNrHold_Dx12::~DlssNrHold_Dx12()
{
    IUnknown* all[] = { _root, _pso[0], _pso[1], _pso[2], _pso[3], _heap, _held[0], _held[1], _far[0], _far[1], _broad[0], _broad[1], _delta };

    for (IUnknown* u : all)
        if (u != nullptr)
            u->Release();
}

bool DlssNrHold_Dx12::Init(ID3D12Device* device)
{
    _device = device;

    D3D12_DESCRIPTOR_RANGE ranges[2] {};
    ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kSrvs, 0, 0, 0 };
    ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kUavs, 0, 0, kSrvs };

    D3D12_ROOT_PARAMETER params[2] {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = { 2, ranges };
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = { 0, 0, sizeof(Constants) / 4 };

    D3D12_STATIC_SAMPLER_DESC smooth {};
    smooth.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    smooth.AddressU = smooth.AddressV = smooth.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smooth.MaxLOD = D3D12_FLOAT32_MAX;
    smooth.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rs { 2, params, 1, &smooth, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ID3DBlob* blob = nullptr;
    ID3DBlob* error = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);

    if (SUCCEEDED(hr))
        hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&_root));

    if (blob != nullptr)
        blob->Release();

    if (error != nullptr)
        error->Release();

    if (FAILED(hr))
        return false;

    const char* entries[4] = { "Gather", "Blur", "Hold", "Lay" };

    for (int i = 0; i < 4; ++i)
    {
        ID3DBlob* cs = CompileShader(kHoldHlsl, entries[i], "cs_5_0");

        if (cs == nullptr)
            return false;

        D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
        pd.pRootSignature = _root;
        pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
        hr = device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&_pso[i]));
        cs->Release();

        if (FAILED(hr))
            return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * kViews, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    return SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&_heap)));
}

bool DlssNrHold_Dx12::Create(unsigned int width, unsigned int height)
{
    _w = width, _h = height;
    _now = 0;
    _fresh = true;

    auto create = [&](DXGI_FORMAT format, ID3D12Resource** out)
    {
        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = (width + 7) / 8;
        d.Height = (height + 7) / 8;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = format;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return SUCCEEDED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kHoldRest, nullptr, IID_PPV_ARGS(out)));
    };

    for (ID3D12Resource** r : { &_held[0], &_held[1], &_broad[0], &_broad[1], &_delta })
        if (!create(DXGI_FORMAT_R16G16B16A16_FLOAT, r))
            return false;

    return create(DXGI_FORMAT_R32_FLOAT, &_far[0]) && create(DXGI_FORMAT_R32_FLOAT, &_far[1]);
}

void DlssNrHold_Dx12::Run(ID3D12GraphicsCommandList* list, const Frame& f)
{
    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;

    // One dispatch: what it reads, and what it writes.
    auto views = [&](std::initializer_list<ID3D12Resource*> reads, std::initializer_list<ID3D12Resource*> writes)
    {
        for (UINT i = 0; i < kSrvs; ++i)
        {
            ID3D12Resource* r = i < reads.size() ? *(reads.begin() + i) : nullptr;
            D3D12_SHADER_RESOURCE_VIEW_DESC v {};
            v.Format = r != nullptr ? HoldViewFormat(r->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            v.Texture2D.MipLevels = 1;
            _device->CreateShaderResourceView(r, &v, cpu);
            cpu.ptr += step;
        }

        for (UINT i = 0; i < kUavs; ++i)
        {
            ID3D12Resource* r = i < writes.size() ? *(writes.begin() + i) : nullptr;
            D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
            u.Format = r != nullptr ? HoldViewFormat(r->GetDesc().Format) : i == 2 ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT;
            u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            _device->CreateUnorderedAccessView(r, nullptr, &u, cpu);
            cpu.ptr += step;
        }
    };

    const int was = _now, now = 1 - _now;
    views({ f.edited, f.game, f.depth }, { _broad[0], nullptr, _far[now] });
    views({ _broad[0], _far[now] }, { _broad[1] });
    views({ _broad[1], _far[now] }, { _broad[0] });
    views({ _broad[0], _far[now], _held[was], _far[was], f.motion }, { _held[now], _delta });
    views({ f.edited, _far[now], _delta, f.depth }, { f.target });

    Constants c {};
    c.size[0] = _w, c.size[1] = _h;
    c.cells[0] = (_w + 7) / 8, c.cells[1] = (_h + 7) / 8;
    c.depthSize[0] = std::max(f.depthWidth, 1u), c.depthSize[1] = std::max(f.depthHeight, 1u);
    c.motionSize[0] = std::max(f.motionWidth, 1u), c.motionSize[1] = std::max(f.motionHeight, 1u);
    c.mvToUv[0] = f.mvToUvX, c.mvToUv[1] = f.mvToUvY;
    c.depthInverted = f.depthInverted ? 1.0f : 0.0f;
    c.restart = f.restart || _fresh ? 1.0f : 0.0f;
    c.dark = std::max(f.dark, 1e-7f);
    // Four seconds, whatever the frame rate.
    c.follow = 1.0f - std::exp(-std::clamp(f.seconds, 0.002f, 0.2f) / 4.0f);

    DlssNr::GpuTrace::Mark(list, L"hold");
    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);

    auto run = [&](int pso, UINT width, UINT height)
    {
        list->SetComputeRootDescriptorTable(0, gpu);
        list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);
        list->SetPipelineState(_pso[pso]);
        list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        gpu.ptr += (UINT64) (kSrvs + kUavs) * step;
    };

    // Each list of a table's resources is in the state it is read or written in before the table is set.
    HoldBarrier(list, _held[was], kHoldRest, kHoldRead);
    HoldBarrier(list, _far[was], kHoldRest, kHoldRead);
    run(0, c.cells[0], c.cells[1]);

    HoldBarrier(list, _broad[0], kHoldRest, kHoldRead);
    HoldBarrier(list, _far[now], kHoldRest, kHoldRead);
    c.along[0] = 1, c.along[1] = 0;
    run(1, c.cells[0], c.cells[1]);

    HoldBarrier(list, _broad[0], kHoldRead, kHoldRest);
    HoldBarrier(list, _broad[1], kHoldRest, kHoldRead);
    c.along[0] = 0, c.along[1] = 1;
    run(1, c.cells[0], c.cells[1]);

    HoldBarrier(list, _broad[0], kHoldRest, kHoldRead);
    run(2, c.cells[0], c.cells[1]);

    HoldBarrier(list, _delta, kHoldRest, kHoldRead);
    run(3, _w, _h);

    for (ID3D12Resource* r : { _delta, _broad[0], _broad[1], _far[now], _far[was], _held[was] })
        HoldBarrier(list, r, kHoldRead, kHoldRest);

    D3D12_RESOURCE_BARRIER written {};
    written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    written.UAV.pResource = f.target;
    list->ResourceBarrier(1, &written);

    _now = now;
    _fresh = false;
}
