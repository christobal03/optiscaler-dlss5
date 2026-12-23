#include "pch.h"
#include "DlssNr_Outline_Dx12.h"
#include "../Shader_Common.h"

static const char* kOutlineHlsl = R"(
cbuffer C : register(b0)
{
    float2 Guide; uint2 Target;
    float Strength; float DepthInverted; float Show; float Pad;
};
Texture2D<float4> Edited : register(t0);
Texture2D<float4> Original : register(t1);
Texture2D<float4> Depth : register(t2);
RWTexture2D<float4> Out : register(u0);

// Proportional to 1 / distance: twice the value is half as far.
float Near(float2 p)
{
    float d = Depth.Load(int3(clamp(p / Target * Guide, 0.0, Guide - 1.0), 0)).r;
    return DepthInverted > 0.5 ? d : 1.0 - d;
}

bool Inside(float2 p) { return all(p >= 0.0) && all(p < (float2) Target); }

// Adds a spot of the same scenery: neither something nearer nor something far behind it.
void Add(float2 p, float here, inout float3 edited, inout float3 original, inout float count)
{
    if (!Inside(p)) return;
    float n = Near(p);
    if (n > here * 1.5 || n < here * 0.4) return;
    edited += max(Edited.Load(int3(p, 0)).rgb, 0.0);
    original += max(Original.Load(int3(p, 0)).rgb, 0.0);
    count += 1.0;
}

// How close things are in this picture: the mean of 1 / distance over an 8 x 8 grid of it. Every thread of a group
// reads one spot of the grid, so it costs one read a pixel. The sky counts for nothing and a hand or a weapon at
// the lens for little, and being a ratio it needs no knowledge of the game's near plane or units.
groupshared float g_near[64];

[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex)
{
    g_near[index] = Near((float2(index % 8, index / 8) + 0.5) / 8.0 * Target);
    GroupMemoryBarrierWithGroupSync();

    if (any(id.xy >= Target)) return;

    float typical = 0.0;
    for (int g = 0; g < 64; ++g)
        typical += g_near[g] / 64.0;
    float2 p = id.xy + 0.5;
    float here = Near(p);
    float R = Target.y * 0.025;

    // What part of a ring around this spot is covered by something much nearer. Beside a large object it is up
    // to half; beside a branch, only the few directions that cross it.
    float covered = 0.0;
    float2 toward = 0.0;
    float closest = 0.0;
    for (int i = 0; i < 16; ++i)
    {
        float angle = (i + 0.5) * 0.39269908;
        float2 dir = float2(cos(angle), sin(angle));
        float2 q = p + dir * R;
        float there = Inside(q) ? Near(q) : 0.0;
        if (there > here * 1.6 + 0.00001)
        {
            closest = max(closest, there);
            covered += 1.0 / 16.0;
            toward += dir;
        }
    }
    // Only beside what stands close for this picture: far trees against the fog have no rim worth the work.
    float mask = smoothstep(0.25, 0.37, covered) * smoothstep(0.7, 1.1, closest / max(typical, 0.000001));

    // A thin thing crosses the ring in one or two places only, like a branch: a bow, a barrel, a strand of hair. Its
    // rim counts when it is as close as a character is, and a second ring inside the first finds it all along.
    if (mask < 1.0)
    {
        float thin = covered * 16.0;
        for (int k = 0; k < 16; ++k)
        {
            float angle = k * 0.39269908;
            float2 dir = float2(cos(angle), sin(angle));
            float2 q = p + dir * R * 0.45;
            float there = Inside(q) ? Near(q) : 0.0;
            if (there > here * 1.6 + 0.00001)
            {
                closest = max(closest, there);
                thin += 1.0;
                toward += dir * 0.45;
            }
        }
        mask = max(mask, smoothstep(0.4, 2.0, thin) * smoothstep(1.3, 1.8, closest / max(typical, 0.000001)));
    }
    if (mask <= 0.0 || dot(toward, toward) < 0.01) return;

    float2 away = -normalize(toward);
    float2 along = float2(-away.y, away.x);

    // The edit here, along the outline, and the edit of the same scenery past the rim.
    float3 nearEdited = 0.0, nearOriginal = 0.0, farEdited = 0.0, farOriginal = 0.0;
    float nearCount = 0.0, farCount = 0.0;
    for (int n = -3; n <= 3; ++n)
        Add(p + along * (n * R * 0.12), here, nearEdited, nearOriginal, nearCount);
    for (int f = 0; f < 3; ++f)
        for (int s = -1; s <= 1; ++s)
            Add(p + away * (R * (1.0 + 0.4 * f)) + along * (s * R * 0.5), here, farEdited, farOriginal, farCount);
    if (nearCount < 1.0 || farCount < 2.0) return;

    float3 a = nearOriginal / nearCount, b = farOriginal / farCount;
    float eps = dot(a + b, float3(0.2126, 0.7152, 0.0722)) * 0.01 + 0.000001;
    float3 editHere = log2((nearEdited / nearCount + eps) / (a + eps));
    float3 editPast = log2((farEdited / farCount + eps) / (b + eps));

    // Only the level moves: the detail the model added stays.
    float4 edited = Edited.Load(int3(id.xy, 0));
    float3 colour = max(edited.rgb, 0.0) * exp2(clamp(editPast - editHere, -1.0, 1.0) * mask * Strength);
    if (Show > 0.5)
    {
        float light = max(dot(colour, float3(0.2126, 0.7152, 0.0722)), eps * 4.0);
        colour = lerp(colour, float3(1.0, 0.0, 1.0) * light * 2.0, mask * 0.6);
    }
    Out[id.xy] = float4(colour, edited.a);
}
)";

static DXGI_FORMAT OutlineViewFormat(DXGI_FORMAT f)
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

DlssNrOutline_Dx12::~DlssNrOutline_Dx12()
{
    IUnknown* all[] = { _root, _pso, _heap };

    for (IUnknown* u : all)
        if (u != nullptr)
            u->Release();
}

bool DlssNrOutline_Dx12::Init(ID3D12Device* device)
{
    _device = device;

    D3D12_DESCRIPTOR_RANGE ranges[2] {};
    ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kInputs, 0, 0, 0 };
    ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, kInputs };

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

    ID3DBlob* cs = CompileShader(kOutlineHlsl, "Main", "cs_5_0");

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

void DlssNrOutline_Dx12::Run(ID3D12GraphicsCommandList* list, ID3D12Resource* edited, ID3D12Resource* original,
                          ID3D12Resource* depth, ID3D12Resource* target, Constants constants)
{
    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;

    ID3D12Resource* in[kInputs] = { edited, original, depth };

    for (ID3D12Resource* r : in)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v {};
        v.Format = OutlineViewFormat(r->GetDesc().Format);
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        _device->CreateShaderResourceView(r, &v, cpu);
        cpu.ptr += step;
    }

    const D3D12_RESOURCE_DESC desc = target->GetDesc();
    D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
    u.Format = OutlineViewFormat(desc.Format);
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
