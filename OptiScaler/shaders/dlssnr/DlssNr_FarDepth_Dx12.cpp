#include "pch.h"
#include "DlssNr_FarDepth_Dx12.h"
#include <dlssnr/DlssNr_GpuTrace.h>
#include "../Shader_Common.h"

static const char* kFarHlsl = R"(
cbuffer C : register(b0)
{
    uint2 Size; float DepthInverted; float Merge;
    float Restart; float3 Pad;
};
Texture2D<float4> Depth : register(t0);
RWTexture2D<float> Out : register(u0);
RWTexture2D<float> State : register(u1);

// Proportional to 1 / distance.
float Near(uint2 t)
{
    float d = Depth.Load(int3(min(t, Size - 1), 0)).r;
    return max(DepthInverted > 0.5 ? d : 1.0 - d, 0.0);
}

groupshared float g_near[64];

// How close things are in this picture: the mean of 1 / distance over an 8 x 8 grid of it. It follows at two
// percent a frame at most, well inside the cache's tolerance, so the far scenery never fails all at once because
// somebody walked past the camera.
[numthreads(8, 8, 1)]
void Measure(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex)
{
    g_near[index] = Near(uint2((id.xy + 0.5) / 8.0 * Size));
    GroupMemoryBarrierWithGroupSync();
    if (index != 0) return;

    float now = 0.0;
    for (int i = 0; i < 64; ++i)
        now += g_near[i] / 64.0;

    float was = State[uint2(0, 0)];
    State[uint2(0, 0)] = Restart > 0.5 || !(was > 0.0) ? now : clamp(now, was * 0.98, was * 1.02);
}

[numthreads(8, 8, 1)]
void Flatten(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Size)) return;

    // Two percent of the difference is kept: far below the cache's tolerance, and enough for it to still tell the
    // leaf from the sky behind it when it takes the motion of the nearest surface.
    float own = Near(id.xy);
    float edge = State[uint2(0, 0)] * Merge;
    Out[id.xy] = own >= edge ? own : lerp(own, edge, 0.98);
}
)";

static constexpr auto kFarRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static constexpr auto kFarRest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

static DXGI_FORMAT FarViewFormat(DXGI_FORMAT f)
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

static void FarBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                             D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
    list->ResourceBarrier(1, &b);
}

DlssNrFarDepth_Dx12::~DlssNrFarDepth_Dx12()
{
    IUnknown* all[] = { _root, _pso[0], _pso[1], _heap, _out, _state };

    for (IUnknown* u : all)
        if (u != nullptr)
            u->Release();
}

bool DlssNrFarDepth_Dx12::Init(ID3D12Device* device)
{
    _device = device;

    D3D12_DESCRIPTOR_RANGE ranges[2] {};
    ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
    ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 1 };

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

    const char* entries[2] = { "Measure", "Flatten" };

    for (int i = 0; i < 2; ++i)
    {
        ID3DBlob* cs = CompileShader(kFarHlsl, entries[i], "cs_5_0");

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
    return SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&_heap)));
}

bool DlssNrFarDepth_Dx12::Create(unsigned int width, unsigned int height)
{
    _w = width, _h = height;
    _readable = false;
    _fresh = true;

    auto create = [this](unsigned int w, unsigned int h, ID3D12Resource** out)
    {
        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R32_FLOAT;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return SUCCEEDED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kFarRest, nullptr,
                                                          IID_PPV_ARGS(out)));
    };

    return create(1, 1, &_state) && create(width, height, &_out);
}

ID3D12Resource* DlssNrFarDepth_Dx12::Run(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, unsigned int width,
                                         unsigned int height, bool depthInverted, float merge, bool restart)
{
    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;

    D3D12_SHADER_RESOURCE_VIEW_DESC v {};
    v.Format = FarViewFormat(depth->GetDesc().Format);
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    _device->CreateShaderResourceView(depth, &v, cpu);

    for (ID3D12Resource* r : { _out, _state })
    {
        cpu.ptr += step;
        D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
        u.Format = DXGI_FORMAT_R32_FLOAT;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        _device->CreateUnorderedAccessView(r, nullptr, &u, cpu);
    }

    if (_readable)
        FarBarrier(list, _out, kFarRead, kFarRest);

    Constants c {};
    c.size[0] = width, c.size[1] = height;
    c.depthInverted = depthInverted ? 1.0f : 0.0f;
    c.merge = merge;
    c.restart = restart || _fresh ? 1.0f : 0.0f;

    DlssNr::GpuTrace::Mark(list, L"far");
    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);
    list->SetPipelineState(_pso[0]);
    list->Dispatch(1, 1, 1);

    D3D12_RESOURCE_BARRIER measured {};
    measured.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    measured.UAV.pResource = _state;
    list->ResourceBarrier(1, &measured);

    list->SetPipelineState(_pso[1]);
    list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    list->ResourceBarrier(1, &measured);
    FarBarrier(list, _out, kFarRest, kFarRead);

    _readable = true;
    _fresh = false;
    return _out;
}
