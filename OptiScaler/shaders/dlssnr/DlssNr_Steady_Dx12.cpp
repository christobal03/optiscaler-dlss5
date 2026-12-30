#include "pch.h"
#include "DlssNr_Steady_Dx12.h"
#include <dlssnr/DlssNr_GpuTrace.h>
#include "../Shader_Common.h"

#include <cmath>

static const char* kSteadyHlsl = R"(
cbuffer C : register(b0)
{
    uint2 Size; uint2 Cells;
    uint2 DepthSize; uint2 MotionSize;
    float2 DepthPart; float2 MotionPart; // of the texture, the part in use
    float2 MvToUv; float DepthInverted; float Restart;
    float Dark; float Keep; float2 Pad;
};
Texture2D<float4> Edited : register(t0);
Texture2D<float4> Game : register(t1);
Texture2D<float4> Depth : register(t2);
Texture2D<float4> Motion : register(t3);
Texture2D<float4> LightWas : register(t4);
Texture2D<float> FarWas : register(t5);
RWTexture2D<float4> Out0 : register(u0);
RWTexture2D<float> Out1 : register(u1);
RWTexture2D<float4> Out2 : register(u2);
SamplerState Linear : register(s0);

static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);

[numthreads(8, 8, 1)]
void Ease(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Cells)) return;

    float2 px = 1.0 / float2(Size);
    float2 uv = (float2(id.xy) * 4.0 + 2.0) * px;
    float3 now = 0.0;
    float light = 0.0;

    // Sixteen pixels of each, in four filtered reads.
    [unroll] for (int k = 0; k < 4; ++k)
    {
        float2 at = uv + float2(k & 1 ? 1.0 : -1.0, k & 2 ? 1.0 : -1.0) * px;
        float3 e = max(Edited.SampleLevel(Linear, at, 0).rgb, 0.0) + Dark;
        float3 g = max(Game.SampleLevel(Linear, at, 0).rgb, 0.0) + Dark;
        now += log2(e / g) * 0.25;
        light += log2(dot(g, kLuma)) * 0.25;
    }

    float d = Depth.Load(int3(min(uint2(uv * DepthSize), DepthSize - 1), 0)).r;
    float away = log2(max(DepthInverted > 0.5 ? d : 1.0 - d, 0.0) + 1e-7);
    float2 mv = Motion.Load(int3(min(uint2(uv * MotionSize), MotionSize - 1), 0)).rg * MvToUv;
    float2 q = uv + mv;
    float3 shown = now;

    if (Restart < 0.5 && all(q >= 0.0) && all(q <= 1.0))
    {
        float2 there = q * float2(Size) / (float2(Cells) * 4.0);
        float4 was = LightWas.SampleLevel(Linear, there, 0);
        float changed = (light - was.a) / 0.1;
        float other = (away - FarWas.SampleLevel(Linear, there, 0)) / 0.1;
        float moved = length(mv * float2(Size)) * 1440.0 / float(Size.y) / 6.0;
        float keep = Keep * exp(-min(changed * changed + other * other + moved * moved, 30.0));

        // Nothing that is not a number stays for longer than the frame it came with.
        if (all(abs(was.rgb) < 16.0))
            shown = lerp(now, was.rgb, keep);
    }

    if (!all(abs(shown) < 16.0))
        shown = 0.0, now = 0.0;

    Out0[id.xy] = float4(shown, light);
    Out1[id.xy] = away;
    Out2[id.xy] = float4(shown - now, 0.0);
}

[numthreads(8, 8, 1)]
void Lay(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Size)) return;

    float3 by = LightWas.SampleLevel(Linear, (float2(id.xy) + 0.5) / (float2(Cells) * 4.0), 0).rgb;

    // A three hundredth is not seen, and what is there already is right.
    if (all(abs(by) < 0.004)) return;

    float4 e = Edited.Load(int3(id.xy, 0));
    Out0[id.xy] = float4(max((max(e.rgb, 0.0) + Dark) * exp2(by) - Dark, 0.0), e.a);
}
)";

static constexpr auto kSteadyRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static constexpr auto kSteadyRest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

static DXGI_FORMAT SteadyViewFormat(DXGI_FORMAT f)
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

static void SteadyBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
    list->ResourceBarrier(1, &b);
}

DlssNrSteady_Dx12::~DlssNrSteady_Dx12()
{
    IUnknown* all[] = { _root, _pso[0], _pso[1], _heap, _light[0], _light[1], _far[0], _far[1], _delta };

    for (IUnknown* u : all)
        if (u != nullptr)
            u->Release();
}

bool DlssNrSteady_Dx12::Init(ID3D12Device* device)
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

    const char* entries[2] = { "Ease", "Lay" };

    for (int i = 0; i < 2; ++i)
    {
        ID3DBlob* cs = CompileShader(kSteadyHlsl, entries[i], "cs_5_0");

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

bool DlssNrSteady_Dx12::Create(unsigned int width, unsigned int height)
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
        d.Width = (width + 3) / 4;
        d.Height = (height + 3) / 4;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = format;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return SUCCEEDED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kSteadyRest, nullptr, IID_PPV_ARGS(out)));
    };

    return create(DXGI_FORMAT_R16G16B16A16_FLOAT, &_light[0]) && create(DXGI_FORMAT_R16G16B16A16_FLOAT, &_light[1]) && create(DXGI_FORMAT_R32_FLOAT, &_far[0]) &&
           create(DXGI_FORMAT_R32_FLOAT, &_far[1]) && create(DXGI_FORMAT_R16G16B16A16_FLOAT, &_delta);
}

void DlssNrSteady_Dx12::Run(ID3D12GraphicsCommandList* list, const Frame& f)
{
    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;

    auto read = [&](ID3D12Resource* r)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v {};
        v.Format = r != nullptr ? SteadyViewFormat(r->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        _device->CreateShaderResourceView(r, &v, cpu);
        cpu.ptr += step;
    };
    auto write = [&](ID3D12Resource* r)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
        u.Format = r != nullptr ? SteadyViewFormat(r->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        _device->CreateUnorderedAccessView(r, nullptr, &u, cpu);
        cpu.ptr += step;
    };

    const int was = _now, now = 1 - _now;

    for (ID3D12Resource* r : { f.edited, f.game, f.depth, f.motion, _light[was], _far[was] })
        read(r);

    for (ID3D12Resource* r : { _light[now], _far[now], _delta })
        write(r);

    for (ID3D12Resource* r : { f.edited, f.game, f.depth, f.motion, _delta, _far[was] })
        read(r);

    for (ID3D12Resource* r : { f.target, (ID3D12Resource*) nullptr, (ID3D12Resource*) nullptr })
        write(r);

    Constants c {};
    c.size[0] = _w, c.size[1] = _h;
    c.cells[0] = (_w + 3) / 4, c.cells[1] = (_h + 3) / 4;
    c.depthSize[0] = std::max(f.depthWidth, 1u), c.depthSize[1] = std::max(f.depthHeight, 1u);
    c.motionSize[0] = std::max(f.motionWidth, 1u), c.motionSize[1] = std::max(f.motionHeight, 1u);
    c.mvToUv[0] = f.mvToUvX, c.mvToUv[1] = f.mvToUvY;
    c.depthInverted = f.depthInverted ? 1.0f : 0.0f;
    c.restart = f.restart || _fresh ? 1.0f : 0.0f;
    c.dark = std::max(f.dark, 1e-7f);
    // Three tenths of a second, whatever the frame rate.
    c.keep = std::exp(-std::clamp(f.seconds, 0.002f, 0.2f) / 0.3f);

    DlssNr::GpuTrace::Mark(list, L"steady");
    SteadyBarrier(list, _light[was], kSteadyRest, kSteadyRead);
    SteadyBarrier(list, _far[was], kSteadyRest, kSteadyRead);
    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);
    list->SetPipelineState(_pso[0]);
    list->Dispatch((c.cells[0] + 7) / 8, (c.cells[1] + 7) / 8, 1);

    SteadyBarrier(list, _delta, kSteadyRest, kSteadyRead);
    gpu.ptr += (UINT64) (kSrvs + kUavs) * step;
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetPipelineState(_pso[1]);
    list->Dispatch((_w + 7) / 8, (_h + 7) / 8, 1);

    SteadyBarrier(list, _delta, kSteadyRead, kSteadyRest);
    SteadyBarrier(list, _light[was], kSteadyRead, kSteadyRest);
    SteadyBarrier(list, _far[was], kSteadyRead, kSteadyRest);

    D3D12_RESOURCE_BARRIER written {};
    written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    written.UAV.pResource = f.target;
    list->ResourceBarrier(1, &written);

    _now = now;
    _fresh = false;
}
