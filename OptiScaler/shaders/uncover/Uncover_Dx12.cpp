#include "pch.h"
#include "Uncover_Dx12.h"
#include "../Shader_Common.h"

static const char* kUncoverHlsl = R"(
cbuffer C : register(b0)
{
    uint2 Size; uint2 Before;
    uint2 DepthBase; uint2 MvBase;
    uint2 MvSize; uint2 MvAll;
    float2 MvToUv; float2 Away;
    float DepthInverted; float Restart; float2 Pad;
};
Texture2D<float4> Depth : register(t0);
Texture2D<float4> Motion : register(t1);
Texture2D<float2> Was : register(t2);   // Look: a frame ago. Tell: now.
RWTexture2D<float2> Now : register(u0);
RWTexture2D<float4> Told : register(u1);

// How much nearer it has to be to be another thing: a floor seen flat changes fast from one pixel to the next.
static const float kNearer = 1.25;
static const float kFrames = 8.0;

// Proportional to 1 / distance.
float Near(int2 t)
{
    const float d = Depth.Load(int3(DepthBase + uint2(clamp(t, int2(0, 0), int2(Size) - 1)), 0)).r;
    return max(DepthInverted > 0.5 ? d : 1.0 - d, 0.0);
}

// Nothing nearer right beside it.
bool Clear(int2 t, float own)
{
    const float most = own * kNearer + 1e-7;
    return max(max(Near(t + int2(-1, -1)), Near(t + int2(1, -1))), max(Near(t + int2(-1, 1)), Near(t + int2(1, 1)))) <= most;
}

// x: how near. y: for how many frames more it is remembered; -1: this frame it is told; -0.5: too, if one beside it is. That is the rim
// of what was hidden, of which alone nobody can say whether it was, or whether only the jitter moved it.
[numthreads(8, 8, 1)]
void Look(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Size)) return;

    const int2 t = int2(id.xy);
    const float own = Near(t);
    const float2 uv = (float2(t) + 0.5) / float2(Size);
    const float2 q = uv + Motion.Load(int3(MvBase + uint2(uv * float2(MvSize)), 0)).xy * MvToUv;
    float hidden = 0.0;

    if (Restart < 0.5 && all(q > 0.0) && all(q < 1.0))
    {
        const int2 b = int2(q * float2(Before));
        const float most = own * kNearer + 1e-7;
        const float2 was = Was.Load(int3(b, 0));
        float nearer = was.x > most ? 1.0 : 0.0;

        [unroll] for (int k = 0; k < 4; ++k)
        {
            const int2 o = int2(k & 1 ? 1 : -1, k & 2 ? 1 : -1);
            nearer += Was.Load(int3(clamp(b + o, int2(0, 0), int2(Before) - 1), 0)).x > most ? 1.0 : 0.0;
        }

        hidden = was.x > most && nearer > 3.5 ? kFrames : max(was.y - 1.0, 0.0);

        if ((hidden > 0.0 || nearer > 0.5) && Clear(t, own))
            hidden = hidden > 0.0 ? -1.0 : -0.5;
    }

    Now[id.xy] = float2(own, hidden);
}

bool Told1(int2 t)
{
    const float y = Was.Load(int3(t, 0)).y;

    if (y > -0.25) return false;
    if (y < -0.75) return true;

    float least = 0.0;

    [unroll] for (int k = 0; k < 9; ++k)
        least = min(least, Was.Load(int3(clamp(t + int2(k % 3 - 1, k / 3 - 1), int2(0, 0), int2(Size) - 1), 0)).y);

    return least < -0.75;
}

[numthreads(8, 8, 1)]
void Tell(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= MvAll)) return;

    float4 v = Motion.Load(int3(id.xy, 0));
    const uint2 at = id.xy - MvBase;

    if (all(id.xy >= MvBase) && all(at < MvSize) && Told1(int2((float2(at) + 0.5) / float2(MvSize) * float2(Size))))
        v.xy = Away;

    Told[id.xy] = v;
}
)";

static constexpr auto kUncoverRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static constexpr auto kUncoverRest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

static DXGI_FORMAT UncoverViewFormat(DXGI_FORMAT f)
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
    default: return f;
    }
}

static void UncoverBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
    list->ResourceBarrier(1, &b);
}

void Uncover_Dx12::Forget()
{
    for (ID3D12Resource** r : { &_seen[0], &_seen[1], &_motion })
        if (*r != nullptr)
            (*r)->Release(), *r = nullptr;

    _w = _h = _mw = _mh = 0;
}

Uncover_Dx12::~Uncover_Dx12()
{
    Forget();

    for (IUnknown* u : { (IUnknown*) _root, (IUnknown*) _pso[0], (IUnknown*) _pso[1], (IUnknown*) _heap })
        if (u != nullptr)
            u->Release();
}

bool Uncover_Dx12::Init(ID3D12Device* device)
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

    const char* entries[2] = { "Look", "Tell" };

    for (int i = 0; i < 2; ++i)
    {
        ID3DBlob* cs = CompileShader(kUncoverHlsl, entries[i], "cs_5_0");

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

    // Twice: Look and Tell see another of the two.
    D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * kViews * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    return SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&_heap)));
}

bool Uncover_Dx12::Create(UINT width, UINT height, UINT mvWidth, UINT mvHeight)
{
    auto create = [this](UINT w, UINT h, DXGI_FORMAT format, D3D12_RESOURCE_STATES state, ID3D12Resource** out)
    {
        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = format;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return SUCCEEDED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(out)));
    };

    _w = width, _h = height, _mw = mvWidth, _mh = mvHeight;
    _now = 0, _fresh = true;
    // Both formats that upscalers take, the exact one.
    return create(width, height, DXGI_FORMAT_R32G32_FLOAT, kUncoverRead, &_seen[0]) && create(width, height, DXGI_FORMAT_R32G32_FLOAT, kUncoverRead, &_seen[1]) &&
           create(mvWidth, mvHeight, DXGI_FORMAT_R32G32_FLOAT, kUncoverRead, &_motion);
}

ID3D12Resource* Uncover_Dx12::Run(ID3D12Device* device, ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* params, const UINT (&render)[2],
                                  const UINT (&display)[2], bool mvLowRes, bool depthInverted)
{
    if (_failed || device == nullptr || list == nullptr)
        return nullptr;

    auto resource = [params](const char* name)
    {
        ID3D12Resource* r = nullptr;

        return params->Get(name, &r) == NVSDK_NGX_Result_Success ? r : nullptr;
    };
    ID3D12Resource* depth = resource(NVSDK_NGX_Parameter_Depth);
    ID3D12Resource* motion = resource(NVSDK_NGX_Parameter_MotionVectors);

    if (depth == nullptr || motion == nullptr || depth == motion || render[0] == 0 || render[1] == 0)
        return nullptr;

    const auto dd = depth->GetDesc(), md = motion->GetDesc();
    Constants c {};
    c.size[0] = render[0], c.size[1] = render[1];
    c.mvSize[0] = mvLowRes ? render[0] : display[0], c.mvSize[1] = mvLowRes ? render[1] : display[1];
    c.mvAll[0] = (UINT) md.Width, c.mvAll[1] = md.Height;
    params->Get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, &c.depthBase[0]);
    params->Get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, &c.depthBase[1]);
    params->Get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, &c.mvBase[0]);
    params->Get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, &c.mvBase[1]);
    float scale[2] = { 1.0f, 1.0f };
    params->Get(NVSDK_NGX_Parameter_MV_Scale_X, &scale[0]);
    params->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &scale[1]);

    // Said to be as large as the screen, and they are not: as large as what was drawn, then.
    if (!mvLowRes && (c.mvSize[0] > md.Width || c.mvSize[1] > md.Height) && render[0] <= md.Width && render[1] <= md.Height)
        c.mvSize[0] = render[0], c.mvSize[1] = render[1];

    // Not what is known: hands off.
    if (dd.SampleDesc.Count != 1 || md.SampleDesc.Count != 1 || c.depthBase[0] + render[0] > dd.Width || c.depthBase[1] + render[1] > dd.Height ||
        c.mvBase[0] + c.mvSize[0] > md.Width || c.mvBase[1] + c.mvSize[1] > md.Height || c.mvSize[0] == 0 || c.mvSize[1] == 0 || !(std::abs(scale[0]) > 0.0f) ||
        !(std::abs(scale[1]) > 0.0f))
    {
        if (!_said)
            LOG_WARN("Uncovered scenery: not with these inputs: drawn {}x{}, depth {}x{}, motion {}x{} of {}x{}", render[0], render[1], dd.Width, dd.Height, c.mvSize[0],
                     c.mvSize[1], md.Width, md.Height);

        _said = true;
        return nullptr;
    }

    if (_heap == nullptr && !Init(device))
    {
        LOG_ERROR("Uncovered scenery: cannot be set up");
        _failed = true;
        return nullptr;
    }

    // As large as the game's own textures: with a dynamic resolution they stay, and only the part in use changes.
    if (_seen[0] == nullptr || _w != (UINT) dd.Width || _h != dd.Height || _mw != (UINT) md.Width || _mh != md.Height)
    {
        // A new size comes with a new upscaler, and this with it. Once more in the same one: what is in use on the graphics card cannot go.
        if (_seen[0] != nullptr || !Create((UINT) dd.Width, dd.Height, (UINT) md.Width, md.Height))
        {
            LOG_WARN("Uncovered scenery: off until the upscaler is made anew");
            _failed = true;
            return nullptr;
        }

        LOG_INFO("Uncovered scenery: at work, drawn {}x{}, motion {}x{} (format {}, scale {} {}), depth format {}", render[0], render[1], c.mvSize[0], c.mvSize[1],
                 (int) md.Format, scale[0], scale[1], (int) dd.Format);
    }

    int reset = 0;
    params->Get(NVSDK_NGX_Parameter_Reset, &reset);
    c.before[0] = _before[0], c.before[1] = _before[1];
    c.mvToUv[0] = scale[0] / (float) c.mvSize[0], c.mvToUv[1] = scale[1] / (float) c.mvSize[1];
    c.away[0] = 3.0f / c.mvToUv[0], c.away[1] = 3.0f / c.mvToUv[1];
    c.depthInverted = depthInverted ? 1.0f : 0.0f;
    c.restart = _fresh || reset != 0 ? 1.0f : 0.0f;
    _before[0] = render[0], _before[1] = render[1];
    _fresh = false;

    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews * 2;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;
    ID3D12Resource *was = _seen[_now], *now = _seen[1 - _now];
    _now = 1 - _now;

    for (int pass = 0; pass < 2; ++pass)
    {
        for (ID3D12Resource* r : { depth, motion, pass == 0 ? was : now })
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC v {};
            v.Format = UncoverViewFormat(r->GetDesc().Format);
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            v.Texture2D.MipLevels = 1;
            _device->CreateShaderResourceView(r, &v, cpu);
            cpu.ptr += step;
        }

        // What a pass does not write to is not bound to it: it is being read.
        for (ID3D12Resource* r : { pass == 0 ? now : nullptr, pass == 1 ? _motion : nullptr })
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
            u.Format = DXGI_FORMAT_R32G32_FLOAT;
            u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            _device->CreateUnorderedAccessView(r, nullptr, &u, cpu);
            cpu.ptr += step;
        }
    }

    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);

    UncoverBarrier(list, now, kUncoverRead, kUncoverRest);
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetPipelineState(_pso[0]);
    list->Dispatch((c.size[0] + 7) / 8, (c.size[1] + 7) / 8, 1);
    UncoverBarrier(list, now, kUncoverRest, kUncoverRead);

    gpu.ptr += (UINT64) kViews * step;
    UncoverBarrier(list, _motion, kUncoverRead, kUncoverRest);
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetPipelineState(_pso[1]);
    list->Dispatch((c.mvAll[0] + 7) / 8, (c.mvAll[1] + 7) / 8, 1);
    UncoverBarrier(list, _motion, kUncoverRest, kUncoverRead);
    return _motion;
}
