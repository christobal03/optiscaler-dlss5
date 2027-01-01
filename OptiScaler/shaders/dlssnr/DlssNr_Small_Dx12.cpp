#include "pch.h"
#include "DlssNr_Small_Dx12.h"
#include <dlssnr/DlssNr_GpuTrace.h>
#include "../Shader_Common.h"

static const char* kSmallHlsl = R"(
cbuffer C : register(b0)
{
    uint2 Size; uint2 Less;
    float Dark; float3 Pad;
};
Texture2D<float4> Whole : register(t0);
Texture2D<float4> Small : register(t1);
Texture2D<float4> Before : register(t2);
RWTexture2D<float4> Out0 : register(u0);
RWTexture2D<float4> Out1 : register(u1);
SamplerState Linear : register(s0);

static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);

[numthreads(8, 8, 1)]
void Shrink(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Less)) return;

    // All that falls into this pixel, in four filtered reads.
    float2 px = 1.0 / float2(Less);
    float2 uv = (float2(id.xy) + 0.5) * px;
    float4 sum = 0.0;

    [unroll] for (int k = 0; k < 4; ++k)
        sum += Whole.SampleLevel(Linear, uv + float2(k & 1 ? 0.25 : -0.25, k & 2 ? 0.25 : -0.25) * px, 0) * 0.25;

    Out0[id.xy] = sum;
    Out1[id.xy] = sum;
}

[numthreads(8, 8, 1)]
void Lay(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Size)) return;

    float4 own = Whole.Load(int3(id.xy, 0));
    float3 colour = max(own.rgb, 0.0) + Dark;
    float light = log2(dot(colour, kLuma));
    float2 at = (float2(id.xy) + 0.5) * float2(Less) / float2(Size) - 0.5;
    int2 from = int2(floor(at));
    float2 f = at - floor(at);
    float3 sum = 0.0;
    float total = 0.0;

    [unroll] for (int k = 0; k < 4; ++k)
    {
        int2 o = int2(k & 1, k >> 1);
        int3 t = int3(clamp(from + o, int2(0, 0), int2(Less) - 1), 0);
        float3 b = max(Before.Load(t).rgb, 0.0) + Dark;
        float3 e = log2((max(Small.Load(t).rgb, 0.0) + Dark) / b);
        float apart = log2(dot(b, kLuma)) - light;
        float2 near = lerp(1.0 - f, f, float2(o));
        float w = near.x * near.y * (exp(-12.0 * apart * apart) + 0.001);
        // What is not a number is not taken.
        bool good = all(abs(e) < 16.0);
        sum += good ? e * w : 0.0;
        total += good ? w : 0.0;
    }

    float3 by = total > 0.0 ? sum / max(total, 1e-7) : 0.0;
    Out0[id.xy] = float4(max(colour * exp2(by) - Dark, 0.0), own.a);
}
)";

static DXGI_FORMAT SmallViewFormat(DXGI_FORMAT f)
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

DlssNrSmall_Dx12::~DlssNrSmall_Dx12()
{
    IUnknown* all[] = { _root, _pso[0], _pso[1], _heap };

    for (IUnknown* u : all)
        if (u != nullptr)
            u->Release();
}

bool DlssNrSmall_Dx12::Init(ID3D12Device* device)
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

    const char* entries[2] = { "Shrink", "Lay" };

    for (int i = 0; i < 2; ++i)
    {
        ID3DBlob* cs = CompileShader(kSmallHlsl, entries[i], "cs_5_0");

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

void DlssNrSmall_Dx12::Run(ID3D12GraphicsCommandList* list, int which, ID3D12Resource* const (&in)[kSrvs], ID3D12Resource* const (&out)[kUavs], const Constants& c,
                           unsigned int w, unsigned int h)
{
    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;

    for (ID3D12Resource* r : in)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v {};
        v.Format = r != nullptr ? SmallViewFormat(r->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        _device->CreateShaderResourceView(r, &v, cpu);
        cpu.ptr += step;
    }

    for (ID3D12Resource* r : out)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
        u.Format = r != nullptr ? SmallViewFormat(r->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        _device->CreateUnorderedAccessView(r, nullptr, &u, cpu);
        cpu.ptr += step;
    }

    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);
    list->SetPipelineState(_pso[which]);
    list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);

    D3D12_RESOURCE_BARRIER written[kUavs] {};
    UINT n = 0;

    for (ID3D12Resource* r : out)
        if (r != nullptr)
            written[n].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, written[n++].UAV.pResource = r;

    list->ResourceBarrier(n, written);
}

void DlssNrSmall_Dx12::Shrink(ID3D12GraphicsCommandList* list, ID3D12Resource* whole, ID3D12Resource* small_, ID3D12Resource* before)
{
    const D3D12_RESOURCE_DESC a = whole->GetDesc(), b = small_->GetDesc();
    const Constants c { { (unsigned int) a.Width, a.Height }, { (unsigned int) b.Width, b.Height }, 0.0f, {} };
    DlssNr::GpuTrace::Mark(list, L"made small");
    ID3D12Resource* const in[kSrvs] { whole, nullptr, nullptr };
    ID3D12Resource* const out[kUavs] { small_, before };
    Run(list, 0, in, out, c, c.less[0], c.less[1]);
}

void DlssNrSmall_Dx12::Lay(ID3D12GraphicsCommandList* list, ID3D12Resource* whole, ID3D12Resource* small_, ID3D12Resource* before, ID3D12Resource* target, float dark)
{
    const D3D12_RESOURCE_DESC a = target->GetDesc(), b = small_->GetDesc();
    const Constants c { { (unsigned int) a.Width, a.Height }, { (unsigned int) b.Width, b.Height }, std::max(dark, 1e-7f), {} };
    DlssNr::GpuTrace::Mark(list, L"laid on the whole");
    ID3D12Resource* const in[kSrvs] { whole, small_, before };
    ID3D12Resource* const out[kUavs] { target, nullptr };
    Run(list, 1, in, out, c, c.size[0], c.size[1]);
}
