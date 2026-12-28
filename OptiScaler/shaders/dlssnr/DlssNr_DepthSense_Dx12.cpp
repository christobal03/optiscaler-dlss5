#include "pch.h"
#include "DlssNr_DepthSense_Dx12.h"
#include <dlssnr/DlssNr_GpuTrace.h>
#include "../Shader_Common.h"

static const char* kSenseHlsl = R"(
cbuffer C : register(b0)
{
    uint2 Size; uint2 Pad;
};
Texture2D<float4> Depth : register(t0);
RWByteAddressBuffer Counts : register(u0);

groupshared uint g_valid, g_low, g_even, g_uneven;

float At(int2 p) { return Depth.Load(int3(p, 0)).r; }
bool Real(float d) { return d > 1e-6 && d < 1.0 - 1e-6; }

[numthreads(32, 32, 1)]
void Sense(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex)
{
    if (index == 0) { g_valid = 0; g_low = 0; g_even = 0; g_uneven = 0; }
    GroupMemoryBarrierWithGroupSync();

    const int2 p = int2((id.xy + 0.5) / 32.0 * Size);
    const float d = At(p);

    if (Real(d))
    {
        uint was;
        const bool low = d < 0.5;
        InterlockedAdd(g_valid, 1, was);
        if (low) InterlockedAdd(g_low, 1, was);

        const int h = max(int(Size.y) / 30, 4);

        [unroll] for (int k = 0; k < 2; ++k)
        {
            const int2 s = k == 0 ? int2(h, 0) : int2(0, h);
            if (any(p - s < 0) || any(p + s >= int2(Size))) continue;

            float a = At(p - s), c = At(p + s);
            if (!Real(a) || !Real(c)) continue;

            // Counted from the crowded end, whichever it is.
            const float b = low ? d : 1.0 - d;
            a = low ? a : 1.0 - a;
            c = low ? c : 1.0 - c;

            const float slope = abs(a - c) / b;
            if (slope < 0.15 || slope > 0.8) continue;

            const float even = abs(a + c - 2.0 * b) / b;
            const float uneven = abs(1.0 / a + 1.0 / c - 2.0 / b) * b;
            if (even < 0.2 * uneven && uneven > 0.012) InterlockedAdd(g_even, 1, was);
            if (uneven < 0.2 * even && even > 0.012) InterlockedAdd(g_uneven, 1, was);
        }
    }

    GroupMemoryBarrierWithGroupSync();
    if (index == 0) Counts.Store4(0, uint4(g_valid, g_low, g_even, g_uneven));
}
)";

static DXGI_FORMAT SenseViewFormat(DXGI_FORMAT f)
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

DlssNrDepthSense_Dx12::~DlssNrDepthSense_Dx12()
{
    IUnknown* all[] = { _root, _pso, _heap, _counts, _back };

    for (IUnknown* u : all)
        if (u != nullptr)
            u->Release();
}

bool DlssNrDepthSense_Dx12::Init(ID3D12Device* device)
{
    _device = device;

    D3D12_DESCRIPTOR_RANGE range { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
    D3D12_ROOT_PARAMETER params[3] {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = { 1, &range };
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = { 0, 0, 4 };
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;

    D3D12_ROOT_SIGNATURE_DESC rs { 3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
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

    ID3DBlob* cs = CompileShader(kSenseHlsl, "Sense", "cs_5_0");

    if (cs == nullptr)
        return false;

    D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
    pd.pRootSignature = _root;
    pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
    hr = device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&_pso));
    cs->Release();

    if (FAILED(hr))
        return false;

    auto buffer = [device](D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                           ID3D12Resource** out)
    {
        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = type;
        D3D12_RESOURCE_DESC d {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = flags;
        return SUCCEEDED(
            device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(out)));
    };

    if (!buffer(D3D12_HEAP_TYPE_DEFAULT, 16, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                &_counts) ||
        !buffer(D3D12_HEAP_TYPE_READBACK, 16 * kSlots, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &_back))
        return false;

    D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots,
                                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    return SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&_heap)));
}

bool DlssNrDepthSense_Dx12::Run(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, unsigned int width,
                                unsigned int height, DlssNrDepth::Reading& out)
{
    const UINT slot = _runs++ % kSlots;
    bool read = false;

    // Written kSlots calls ago, and the calls are many frames apart.
    if (_runs > kSlots)
    {
        const D3D12_RANGE range { slot * 16, slot * 16 + 16 };
        void* data = nullptr;

        if (SUCCEEDED(_back->Map(0, &range, &data)) && data != nullptr)
        {
            const auto* v = (const uint32_t*) ((const uint8_t*) data + slot * 16);
            out = { v[0], v[1], v[2], v[3] };
            read = true;
            const D3D12_RANGE none {};
            _back->Unmap(0, &none);
        }
    }

    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) slot * step;
    gpu.ptr += (UINT64) slot * step;

    D3D12_SHADER_RESOURCE_VIEW_DESC v {};
    v.Format = SenseViewFormat(depth->GetDesc().Format);
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    _device->CreateShaderResourceView(depth, &v, cpu);

    auto barrier = [list, this](D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
    {
        D3D12_RESOURCE_BARRIER b {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = { _counts, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
        list->ResourceBarrier(1, &b);
    };

    const UINT constants[4] = { width, height, 0, 0 };

    DlssNr::GpuTrace::Mark(list, L"depth sense");
    barrier(D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRoot32BitConstants(1, 4, constants, 0);
    list->SetComputeRootUnorderedAccessView(2, _counts->GetGPUVirtualAddress());
    list->SetPipelineState(_pso);
    list->Dispatch(1, 1, 1);
    barrier(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(_back, slot * 16, _counts, 0, 16);
    barrier(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    return read;
}
