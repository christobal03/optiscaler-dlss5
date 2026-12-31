#include "pch.h"
#include "Watch_Dx12.h"
#include "../Shader_Common.h"
#include "../Shader_Dx12.h"
#include <State.h>

// What it is seen as where it has no type of its own.
struct Typed : Shader_Dx12
{
    using Shader_Dx12::TranslateTypelessFormats;
};

static const char* kWatchHlsl = R"(
Texture2D<float4> Before : register(t0);
Texture2D<float4> After : register(t1);
RWByteAddressBuffer Count : register(u0);
groupshared uint Light; // of all of them, in 1/64 stops
groupshared uint Seen, Looked, Wrong, Broken;

static const uint kSide = 64;

int3 Spot(uint i, uint2 size) { return int3(int2((float2(i % kSide, i / kSide) + 0.5) / kSide * float2(size)), 0); }
bool Odd(float3 c) { return any(asuint(c) << 1 >= 0xFF000000u); } // not a number, or without end
float Lum(float3 c) { return dot(max(c, 0.0), float3(0.2126, 0.7152, 0.0722)); }

[numthreads(64, 1, 1)]
void Main(uint i : SV_GroupIndex)
{
    uint2 size;
    Before.GetDimensions(size.x, size.y);
    uint light = 0, seen = 0, n;

    Light = 0; Seen = 0; Looked = 0; Wrong = 0; Broken = 0; // every one writes the same
    GroupMemoryBarrierWithGroupSync();

    // What counts as bright here: a dark spot has a colour of its own by chance.
    for (n = 0; n < kSide; ++n)
    {
        const float3 a = Before.Load(Spot(n * kSide + i, size)).rgb;
        const float l = Lum(a);

        if (!Odd(a) && l > 1e-7)
            light += (uint) (clamp(log2(l) + 24.0, 0.0, 48.0) * 64.0), ++seen;
    }

    InterlockedAdd(Light, light);
    InterlockedAdd(Seen, seen);
    GroupMemoryBarrierWithGroupSync();

    const float least = exp2(float(Light) / 64.0 / max(float(Seen), 1.0) - 24.0 - 3.0);
    uint looked = 0, wrong = 0, broken = 0;

    for (n = 0; n < kSide; ++n)
    {
        const int3 at = Spot(n * kSide + i, size);
        const float3 a = Before.Load(at).rgb, b = After.Load(at).rgb;

        if (Odd(a) || Lum(a) < least)
            continue;

        ++looked;

        if (Odd(b)) { ++broken; continue; }

        const float3 ca = max(a, 0.0) / max(dot(max(a, 0.0), 1.0), 1e-9), cb = max(b, 0.0) / max(dot(max(b, 0.0), 1.0), 1e-9);
        const float3 d = abs(cb - ca);
        wrong += max(d.r, max(d.g, d.b)) > 0.22 ? 1 : 0;
    }

    InterlockedAdd(Looked, looked);
    InterlockedAdd(Wrong, wrong);
    InterlockedAdd(Broken, broken);
    GroupMemoryBarrierWithGroupSync();

    if (i == 0)
        Count.Store3(0, uint3(Looked, Wrong, Broken));
}
)";

Watch_Dx12::~Watch_Dx12()
{
    for (IUnknown* u : { (IUnknown*) _root, (IUnknown*) _pso, (IUnknown*) _heap, (IUnknown*) _count, (IUnknown*) _back[0], (IUnknown*) _back[1], (IUnknown*) _back[2] })
        if (u != nullptr)
            u->Release();
}

bool Watch_Dx12::Init(ID3D12Device* device)
{
    const ScopedSkipHeapCapture skipHeapCapture {};
    _device = device;

    D3D12_DESCRIPTOR_RANGE range { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 };
    D3D12_ROOT_PARAMETER params[2] {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = { 1, &range };
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;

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

    ID3DBlob* cs = FAILED(hr) ? nullptr : CompileShader(kWatchHlsl, "Main", "cs_5_0");

    if (cs == nullptr)
        return false;

    D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
    pd.pRootSignature = _root;
    pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
    hr = device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&_pso));
    cs->Release();

    if (FAILED(hr))
        return false;

    auto buffer = [device](D3D12_HEAP_TYPE type, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, ID3D12Resource** out)
    {
        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = type;
        D3D12_RESOURCE_DESC d {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = 16, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1, d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(out)));
    };

    if (!buffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, &_count))
        return false;

    for (auto& b : _back)
        if (!buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &b))
            return false;

    D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    return SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&_heap)));
}

bool Watch_Dx12::Look(ID3D12Device* device, ID3D12GraphicsCommandList* list, ID3D12Resource* before, ID3D12Resource* after, D3D12_RESOURCE_STATES afterState)
{
    if (_failed || device == nullptr || list == nullptr || before == nullptr || after == nullptr || _frame % kEvery != 0 || _asked[_slot] != 0)
        return false;

    if (_heap == nullptr && !Init(device))
    {
        LOG_WARN("DLSS-NR: its colours cannot be watched here");
        _failed = true;
        return false;
    }

    const auto bd = before->GetDesc(), ad = after->GetDesc();

    if (bd.Width != ad.Width || bd.Height != ad.Height || ad.SampleDesc.Count != 1)
        return false;

    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) _slot * 2 * step;
    gpu.ptr += (UINT64) _slot * 2 * step;

    for (ID3D12Resource* r : { before, after })
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v {};
        // Some games' picture has no type, and the copy of it then neither: a view must have one.
        v.Format = Typed::TranslateTypelessFormats(r == before ? bd.Format : ad.Format);
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        _device->CreateShaderResourceView(r, &v, cpu);
        cpu.ptr += step;
    }

    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto move = [list](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
    {
        if ((from & to) == to && from != D3D12_RESOURCE_STATE_COMMON)
            return;

        D3D12_RESOURCE_BARRIER b {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
        list->ResourceBarrier(1, &b);
    };

    move(before, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read);
    move(after, afterState, read);
    move(_count, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRootUnorderedAccessView(1, _count->GetGPUVirtualAddress());
    list->SetPipelineState(_pso);
    list->Dispatch(1, 1, 1);
    move(_count, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(_back[_slot], 0, _count, 0, 16);
    move(_count, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);

    if ((afterState & read) != read)
        move(after, read, afterState);

    move(before, read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    _asked[_slot] = _frame + 1;
    _slot = (_slot + 1) % kSlots;
    return true;
}

bool Watch_Dx12::Read(DlssNrWatch::Reading& reading, int& frames)
{
    ++_frame;

    for (UINT i = 0; i < kSlots; ++i)
    {
        if (_asked[i] == 0 || _frame < _asked[i] + kLate)
            continue;

        frames = (int) std::min<unsigned long long>(_asked[i] - std::min(_read, _asked[i]), 600);
        _read = _asked[i];
        _asked[i] = 0;
        void* data = nullptr;
        const D3D12_RANGE range { 0, 16 }, none { 0, 0 };

        if (FAILED(_back[i]->Map(0, &range, &data)) || data == nullptr)
            return false;

        memcpy(&reading, data, sizeof(reading));
        _back[i]->Unmap(0, &none);
        return true;
    }

    return false;
}
