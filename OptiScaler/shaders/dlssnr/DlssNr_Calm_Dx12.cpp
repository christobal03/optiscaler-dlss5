#include "pch.h"
#include "DlssNr_Calm_Dx12.h"
#include "../Shader_Common.h"

static const char* kCalmHlsl = R"(
cbuffer C : register(b0)
{
    float2 Guide; float2 MvScale;
    uint2 Target; float Strength; float DepthInverted;
    float Show; float3 Pad;
};
Texture2D<float4> Edited : register(t0);
Texture2D<float4> Original : register(t1);
Texture2D<float4> Depth : register(t2);
Texture2D<float4> Motion : register(t3);
RWTexture2D<float4> Out : register(u0);

int3 At(float2 p) { return int3(clamp(p, 0.0, Guide - 1.0), 0); }
float2 MotionAt(float2 p) { return Motion.Load(At(p)).xy * MvScale; }
// Larger is nearer.
float Near(float2 p) { float d = Depth.Load(At(p)).r; return DepthInverted > 0.5 ? d : 1.0 - d; }

// How differently this spot moves from what is around it, 0..1. Its motion is compared with the mean of two
// opposite neighbours: camera turns, forward motion and flat surfaces cancel out there, a strand of hair or a
// head against the scenery does not. A pair with a nearer member is skipped, so the thing in front is picked out
// rather than what it passes over.
float Moving(float2 p)
{
    static const float2 Ring[4] = { float2(1, 0), float2(0.707, 0.707), float2(0, 1), float2(-0.707, 0.707) };
    float2 own = MotionAt(p);
    float limit = Near(p) * 1.02 + 0.00001;
    float differ = 0.0;
    // Three distances: single strands against their neighbours, then a head or a body against the scenery.
    for (int r = 0; r < 3; ++r)
    {
        float radius = Guide.y * (r == 0 ? 0.006 : (r == 1 ? 0.035 : 0.12));
        for (int i = 0; i < 4; ++i)
        {
            float2 a = p + Ring[i] * radius;
            float2 b = p - Ring[i] * radius;
            if (Near(a) > limit || Near(b) > limit)
                continue;
            differ = max(differ, length(own - 0.5 * (MotionAt(a) + MotionAt(b))));
        }
    }
    // As a part of the screen's height, so the same at any resolution.
    return smoothstep(0.0004, 0.0018, differ / Guide.y);
}

[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Target)) return;
    float2 p = (id.xy + 0.5) / Target * Guide;
    // Widened a little, so strands the vectors miss go with their neighbours.
    float step = Guide.y * 0.004;
    float mask = Moving(p);
    mask = max(mask, 0.8 * Moving(p + float2(step, 0)));
    mask = max(mask, 0.8 * Moving(p - float2(step, 0)));
    mask = max(mask, 0.8 * Moving(p + float2(0, step)));
    mask = max(mask, 0.8 * Moving(p - float2(0, step)));

    float4 edited = Edited.Load(int3(id.xy, 0));
    float3 colour = lerp(edited.rgb, Original.Load(int3(id.xy, 0)).rgb, mask * Strength);
    if (Show > 0.5)
    {
        float light = max(dot(colour, float3(0.2126, 0.7152, 0.0722)), 0.15);
        colour = lerp(colour, float3(1.0, 0.0, 1.0) * light * 2.0, mask * 0.6);
    }
    Out[id.xy] = float4(colour, edited.a);
}
)";

static DXGI_FORMAT CalmViewFormat(DXGI_FORMAT f)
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

DlssNrCalm_Dx12::~DlssNrCalm_Dx12()
{
    IUnknown* all[] = { _root, _pso, _heap };

    for (IUnknown* u : all)
        if (u != nullptr)
            u->Release();
}

bool DlssNrCalm_Dx12::Init(ID3D12Device* device)
{
    _device = device;

    D3D12_DESCRIPTOR_RANGE ranges[2] {};
    ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0 };
    ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 4 };

    D3D12_ROOT_PARAMETER params[2] {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = { 2, ranges };
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = { 0, 0, sizeof(Constants) / 4 };

    D3D12_ROOT_SIGNATURE_DESC rs { 2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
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

    ID3DBlob* cs = CompileShader(kCalmHlsl, "Main", "cs_5_0");

    if (cs == nullptr)
        return false;

    D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
    pd.pRootSignature = _root;
    pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
    hr = device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&_pso));
    cs->Release();

    if (FAILED(hr))
        return false;

    D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * kViews,
                                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    return SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&_heap)));
}

void DlssNrCalm_Dx12::Run(ID3D12GraphicsCommandList* list, ID3D12Resource* edited, ID3D12Resource* original,
                          ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* target,
                          Constants constants)
{
    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;

    ID3D12Resource* in[4] = { edited, original, depth, motion };

    for (ID3D12Resource* r : in)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v {};
        v.Format = CalmViewFormat(r->GetDesc().Format);
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        _device->CreateShaderResourceView(r, &v, cpu);
        cpu.ptr += step;
    }

    const D3D12_RESOURCE_DESC desc = target->GetDesc();
    D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
    u.Format = CalmViewFormat(desc.Format);
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    _device->CreateUnorderedAccessView(target, nullptr, &u, cpu);

    constants.target[0] = (unsigned int) desc.Width;
    constants.target[1] = desc.Height;

    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetPipelineState(_pso);
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &constants, 0);
    list->Dispatch((constants.target[0] + 7) / 8, (constants.target[1] + 7) / 8, 1);

    // Whoever reads the target next waits for these writes.
    D3D12_RESOURCE_BARRIER wait {};
    wait.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    wait.UAV.pResource = target;
    list->ResourceBarrier(1, &wait);
}
