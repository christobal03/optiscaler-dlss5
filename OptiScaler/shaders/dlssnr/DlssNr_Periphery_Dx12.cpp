#include "pch.h"
#include "DlssNr_Periphery_Dx12.h"
#include <initializer_list>
#include "../Shader_Common.h"

// Mapping curve taken from Optimizer FPS for DLSS5, Copyright (c) 2026 Yuri Grib (BeliyG3), MIT License.
static const char* kPeripheryHlsl = R"(
cbuffer C : register(b0)
{
    float2 Native; float2 Packed;
    float2 Center; float2 Work;
    float2 MvScale; uint2 Target;
    float2 Zone; float Fade; float Match;
};
Texture2D<float4> A : register(t0);
Texture2D<float4> B : register(t1);
Texture2D<float4> D : register(t2);
RWTexture2D<float4> Out : register(u0);
SamplerState Linear : register(s0);

float PackR(float r, float c, float w)
{
    if (r <= c) return r;
    float k = (w - c) / (1.0 - c);
    if (r > 1.0) return w + (r - 1.0) * k * k;
    float t = (r - c) / (1.0 - c);
    return c + (w - c) * t / (k + (1.0 - k) * t);
}
float UnpackR(float p, float c, float w)
{
    if (p <= c) return p;
    float k = (w - c) / (1.0 - c);
    if (p > w) return 1.0 + (p - w) / (k * k);
    float y = (p - c) / (w - c);
    return c + (1.0 - c) * k * y / (1.0 - (1.0 - k) * y);
}
// Positions are 0..1 on both sides. Only the Zone part of the screen goes to the model.
float2 ToPacked(float2 uv)
{
    float2 d = (uv - 0.5) * 2.0 / Zone;
    float2 r = float2(PackR(abs(d.x), Center.x, Work.x), PackR(abs(d.y), Center.y, Work.y));
    return 0.5 + 0.5 * sign(d) * r / Work;
}
float2 ToNative(float2 uv)
{
    float2 d = uv * 2.0 - 1.0;
    float2 p = abs(d) * Work;
    float2 r = float2(UnpackR(p.x, Center.x, Work.x), UnpackR(p.y, Center.y, Work.y));
    return 0.5 + 0.5 * sign(d) * r * Zone;
}

[numthreads(8, 8, 1)]
void PackColour(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Target)) return;
    float4 sum = 0;
    // Four taps over the footprint: the outer band is shrunk, one tap would alias.
    for (int y = 0; y < 2; ++y)
        for (int x = 0; x < 2; ++x)
        {
            float2 uv = (id.xy + float2(0.25 + 0.5 * x, 0.25 + 0.5 * y)) / Target;
            sum += A.SampleLevel(Linear, ToNative(uv), 0);
        }
    Out[id.xy] = sum * 0.25;
}

[numthreads(8, 8, 1)]
void PackDepth(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Target)) return;
    uint sw, sh; A.GetDimensions(sw, sh);
    float2 uv = ToNative((id.xy + 0.5) / Target);
    Out[id.xy] = A.Load(int3(min(uint2(uv * float2(sw, sh)), uint2(sw, sh) - 1), 0));
}

[numthreads(8, 8, 1)]
void PackMotion(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Target)) return;
    uint sw, sh; A.GetDimensions(sw, sh);
    float2 uv = ToNative((id.xy + 0.5) / Target);
    float2 mv = A.Load(int3(min(uint2(uv * float2(sw, sh)), uint2(sw, sh) - 1), 0)).xy * MvScale;
    float2 previous = uv + mv / Native;
    // Result in pixels of the packed colour image.
    Out[id.xy] = float4((ToPacked(previous) - ToPacked(uv)) * Packed, 0, 0);
}

static const float3 Luma = float3(0.2126, 0.7152, 0.0722);

void AddSample(float2 at, inout float3 after, inout float3 before)
{
    float2 p = ToPacked(at);
    after += max(B.SampleLevel(Linear, p, 0).rgb, 0.0);
    before += max(D.SampleLevel(Linear, p, 0).rgb, 0.0);
}

// Applies to an uncovered pixel the model's overall light and colour shift. Half comes from near the
// inner border, half from the whole covered area, so one strongly coloured object cannot tint the edge.
float3 MatchColour(float3 colour, float2 uv)
{
    float2 half = 0.5 * Zone * (1.0 - Fade);
    float2 anchor = clamp(uv, 0.5 - half, 0.5 + half);
    float3 nearAfter = 0.0001, nearBefore = 0.0001, allAfter = 0.0001, allBefore = 0.0001;
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x)
        {
            float2 step = float2(x, y) - 1.5;
            AddSample(clamp(anchor + step * 0.1, 0.5 - half, 0.5 + half), nearAfter, nearBefore);
            AddSample(0.5 + step / 2.0 * half, allAfter, allBefore);
        }

    float light = 0.5 * (dot(nearAfter, Luma) / dot(nearBefore, Luma) + dot(allAfter, Luma) / dot(allBefore, Luma));
    // Hue shift independent of brightness, kept small.
    float3 tint = 0.5 * (nearAfter / dot(nearAfter, Luma) - nearBefore / dot(nearBefore, Luma) +
                         allAfter / dot(allAfter, Luma) - allBefore / dot(allBefore, Luma));

    float3 shifted = colour * clamp(light, 0.75, 1.3);
    // Scaled by the pixel's own brightness: dark pixels cannot turn coloured.
    shifted += clamp(tint, -0.08, 0.08) * dot(shifted, Luma);
    return max(shifted, 0.0);
}

// A = untouched proxy, B = model output (packed), D = model input (packed).
// Only the model's edit is unpacked, so the periphery keeps the sharpness of the proxy.
[numthreads(8, 8, 1)]
void Unpack(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Target)) return;
    float2 uv = (id.xy + 0.5) / Target;
    float4 base = A.Load(int3(id.xy, 0));

    // 0 at the zone's border and beyond, 1 once a fade width inside it. A full axis has no border.
    float2 e = saturate((Zone - abs(uv * 2.0 - 1.0)) / max(Fade * Zone, 0.0001));
    e = e * e * (3.0 - 2.0 * e);
    e = float2(Zone.x > 0.999 ? 1.0 : e.x, Zone.y > 0.999 ? 1.0 : e.y);
    float weight = e.x * e.y;

    float3 outside = base.rgb;
    if (weight < 1.0 && Match > 0.0)
        outside = lerp(outside, MatchColour(outside, uv), Match);

    float3 inside = outside;
    if (weight > 0.0)
    {
        float2 p = ToPacked(uv);
        float3 edit = B.SampleLevel(Linear, p, 0).rgb - D.SampleLevel(Linear, p, 0).rgb;
        inside = max(base.rgb + edit, 0.0);
    }
    Out[id.xy] = float4(lerp(outside, inside, weight), base.a);
}
)";

static DXGI_FORMAT PeripheryViewFormat(DXGI_FORMAT f)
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
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return f;
    }
}

static void PeripheryBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                             D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
    list->ResourceBarrier(1, &b);
}

DlssNrPeriphery_Dx12::~DlssNrPeriphery_Dx12()
{
    IUnknown* all[] = { _root, _pso[0], _pso[1], _pso[2], _pso[3], _heap, _colour, _depth, _motion, _output };
    for (IUnknown* u : all)
        if (u != nullptr)
            u->Release();
}

bool DlssNrPeriphery_Dx12::Matches(DXGI_FORMAT f, unsigned int w, unsigned int h, unsigned int gw, unsigned int gh,
                                   const Setup& setup) const
{
    return f == _format && w == _w && h == _h && gw == _gw && gh == _gh &&
           setup.zoneX == _setup.zoneX && setup.zoneY == _setup.zoneY && setup.centerX == _setup.centerX &&
           setup.centerY == _setup.centerY && setup.workX == _setup.workX && setup.workY == _setup.workY;
}

bool DlssNrPeriphery_Dx12::Init(ID3D12Device* device, DXGI_FORMAT f, unsigned int w, unsigned int h,
                                unsigned int gw, unsigned int gh, const Setup& setup)
{
    _device = device;
    _format = f;
    _w = w, _h = h, _gw = gw, _gh = gh;
    _setup = setup;
    _pw = Packed(w, setup.zoneX * setup.workX), _ph = Packed(h, setup.zoneY * setup.workY);
    _pgw = Packed(gw, setup.zoneX * setup.workX), _pgh = Packed(gh, setup.zoneY * setup.workY);

    D3D12_DESCRIPTOR_RANGE ranges[2] {};
    ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0 };
    ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3 };

    D3D12_ROOT_PARAMETER params[2] {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = { 2, ranges };
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = { 0, 0, sizeof(Constants) / 4 };

    D3D12_STATIC_SAMPLER_DESC sampler {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;

    D3D12_ROOT_SIGNATURE_DESC rs { 2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE };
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

    const char* entries[4] = { "PackColour", "PackDepth", "PackMotion", "Unpack" };
    for (int i = 0; i < 4; ++i)
    {
        ID3DBlob* cs = CompileShader(kPeripheryHlsl, entries[i], "cs_5_0");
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

    D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * kViews,
                                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&_heap))))
        return false;

    auto create = [device](DXGI_FORMAT format, unsigned int tw, unsigned int th, ID3D12Resource** out)
    {
        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = tw;
        d.Height = th;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = format;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                         IID_PPV_ARGS(out)));
    };

    return create(f, _pw, _ph, &_colour) && create(f, _pw, _ph, &_output) &&
           create(DXGI_FORMAT_R32_FLOAT, _pgw, _pgh, &_depth) &&
           create(DXGI_FORMAT_R32G32_FLOAT, _pgw, _pgh, &_motion);
}

DlssNrPeriphery_Dx12::Constants DlssNrPeriphery_Dx12::Base() const
{
    Constants c {};
    c.native[0] = (float) _w, c.native[1] = (float) _h;
    c.packed[0] = (float) _pw, c.packed[1] = (float) _ph;
    c.center[0] = _setup.centerX, c.center[1] = _setup.centerY;
    c.zone[0] = _setup.zoneX, c.zone[1] = _setup.zoneY;
    // The work fraction actually obtained after rounding to even sizes.
    c.work[0] = (float) _pw / ((float) _w * _setup.zoneX);
    c.work[1] = (float) _ph / ((float) _h * _setup.zoneY);
    c.center[0] = _setup.centerX, c.center[1] = _setup.centerY;
    c.fade = _setup.fade;
    c.match = _setup.match;
    return c;
}

void DlssNrPeriphery_Dx12::Run(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso, Constants c,
                               ID3D12Resource* a, ID3D12Resource* b, ID3D12Resource* d, ID3D12Resource* out)
{
    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;

    ID3D12Resource* in[3] = { a, b != nullptr ? b : a, d != nullptr ? d : a };
    for (int i = 0; i < 3; ++i)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v {};
        v.Format = PeripheryViewFormat(in[i]->GetDesc().Format);
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        _device->CreateShaderResourceView(in[i], &v, cpu);
        cpu.ptr += step;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
    u.Format = PeripheryViewFormat(out->GetDesc().Format);
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    _device->CreateUnorderedAccessView(out, nullptr, &u, cpu);

    const auto desc = out->GetDesc();
    c.target[0] = (unsigned int) desc.Width;
    c.target[1] = desc.Height;

    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetPipelineState(pso);
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);
    list->Dispatch((c.target[0] + 7) / 8, (c.target[1] + 7) / 8, 1);
}

void DlssNrPeriphery_Dx12::Pack(ID3D12GraphicsCommandList* list, ID3D12Resource* colour, ID3D12Resource* depth,
                                ID3D12Resource* motion, float mvScaleX, float mvScaleY)
{
    // Kept for a later frame that did not come.
    if (_open)
        for (auto* r : { _colour, _depth, _motion })
            PeripheryBarrier(list, r, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    _open = false;
    Constants c = Base();
    c.mvScale[0] = mvScaleX, c.mvScale[1] = mvScaleY;
    Run(list, _pso[0], c, colour, nullptr, nullptr, _colour);
    Run(list, _pso[1], c, depth, nullptr, nullptr, _depth);
    Run(list, _pso[2], c, motion, nullptr, nullptr, _motion);
    for (auto* r : { _colour, _depth, _motion })
        PeripheryBarrier(list, r, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

void DlssNrPeriphery_Dx12::PackColour(ID3D12GraphicsCommandList* list, ID3D12Resource* colour,
                                      ID3D12Resource* target)
{
    Run(list, _pso[0], Base(), colour, nullptr, nullptr, target);
}

void DlssNrPeriphery_Dx12::Reopen(ID3D12GraphicsCommandList* list)
{
    for (auto* r : { _colour, _depth, _motion })
        PeripheryBarrier(list, r, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    _open = true;
}

void DlssNrPeriphery_Dx12::Unpack(ID3D12GraphicsCommandList* list, ID3D12Resource* proxy, ID3D12Resource* target)
{
    _open = false;
    PeripheryBarrier(list, _output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Run(list, _pso[3], Base(), proxy, _output, _colour, target);
    for (auto* r : { _colour, _depth, _motion, _output })
        PeripheryBarrier(list, r, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}
