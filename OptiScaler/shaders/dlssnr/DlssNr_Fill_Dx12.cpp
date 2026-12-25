#include "pch.h"
#include "DlssNr_Fill_Dx12.h"
#include <dlssnr/DlssNr_GpuTrace.h>
#include "DlssNr_Effects.h"

static const char* kFillHlsl = R"(
// interface 3
cbuffer C : register(b0)
{
    uint2 Target; uint2 Quarter;
    float2 MapSize; float HasMeta; float HasMap;
    float2 MotionSize; float2 MvToPx;
    float All; float HasAhead; float White; float ExposurePreMul;
};
cbuffer T : register(b1) { float4 Test; } // the menu's test sliders. For trying things
Texture2D<float4> Edit : register(t0);
Texture2D<float4> Guide : register(t1);
Texture2D<float4> Meta : register(t2);
Texture2D<float4> Map : register(t3);
Texture2D<float4> Level : register(t4);
Texture2D<float4> LevelGuide : register(t5);
Texture2D<float4> Motion : register(t6);
Texture2D<float4> Low : register(t7);
Texture2D<float4> Ahead : register(t8);
Texture2D<float4> Original : register(t9);
Texture2D<float4> Exposure : register(t10);
Texture2D<float4> Fresh : register(t11);
Texture2D<float4> Around : register(t12);
RWTexture2D<float4> Out : register(u0);
RWTexture2D<float4> Out1 : register(u1);

float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// The edit of the pass that ran ahead, as the cache stores edits. The same white point as there.
float Eps()
{
    float white = max(White, 0.0001);
    if (ExposurePreMul > 0.0)
    {
        float e = Exposure.Load(int3(0, 0, 0)).r;
        if (e > 0.000001 && e < 1000000.0) white = clamp(ExposurePreMul / e, 0.01, 4096.0);
    }
    return white / 512.0;
}

float3 AheadEdit(int2 p, float eps)
{
    float3 a = max(Ahead.Load(int3(p, 0)).rgb, 0.0);
    float3 o = max(Original.Load(int3(p, 0)).rgb, 0.0);
    return clamp(log2((a + eps) / (o + eps)), -4.0, 4.0);
}

// Its mean per block, from every other pixel.
[numthreads(8, 8, 1)]
void Mean(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Quarter)) return;
    float eps = Eps();
    float3 sum = 0.0;
    for (int k = 0; k < 8; ++k)
    {
        int2 p = int2(id.xy) * 4 + int2((k & 3), (k >> 2) * 2 + (k & 1));
        sum += AheadEdit(min(p, int2(Target) - 1), eps);
    }
    Out[id.xy] = float4(sum / 8.0, 1.0);
}

// How far a pixel is without an edit of its own, 0 to 1. An age below zero: Clean turns found it just uncovered.
float Hole(int2 p)
{
    p = clamp(p, 0, int2(Target) - 1);
    if (HasMeta < 0.5) return All * (1.0 - saturate(Edit.Load(int3(p, 0)).a * 10.0));
    float4 m = Meta.Load(int3(p, 0));
    if (m.x < -0.5) return 1.0;
    return All * (1.0 - saturate(2.0 * min(m.y, m.w)));
}

// A quarter-size block whose edit is still what the thing in front left there.
bool Left(int2 t)
{
    if (HasMap < 0.5) return false;
    float2 uv = (t + 0.5) / float2(Quarter);
    return Map.Load(int3(clamp(int2(uv * MapSize), 0, int2(MapSize) - 1), 0)).w < 0.5;
}

// How far a block moved since last frame, in pixels.
float2 Moved(int2 t)
{
    float2 uv = (t + 0.5) / float2(Quarter);
    return Motion.Load(int3(clamp(int2(uv * MotionSize), 0, int2(MotionSize) - 1), 0)).xy * MvToPx;
}

// For the blocks with holes: the light and colour of the edit around, a 1. a 0 elsewhere, or with nothing around.
// Out1: the same of the pass ahead, from the same places.
[numthreads(8, 8, 1)]
void Gather(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Quarter)) return;
    int2 here = int2(id.xy);

    // Which surface it is for: the mean of its holes.
    float2 surface = 0.0;
    float holes = 0.0;
    bool uncovered = false;
    int k;
    for (k = 0; k < 4; ++k)
    {
        int2 p = here * 4 + int2((k & 1) * 2, (k >> 1) * 2) + 1;
        float h = Hole(p);
        if (h <= 0.0) continue;
        float2 g = Guide.Load(int3(clamp(p, 0, int2(Target) - 1), 0)).xy;
        surface += float2(log2(max(g.x, 0.0000001)), g.y) * h;
        holes += h;
        if (HasMeta > 0.5 && Meta.Load(int3(clamp(p, 0, int2(Target) - 1), 0)).x < -0.5) uncovered = true;
    }
    if (holes <= 0.0)
    {
        Out[id.xy] = 0.0;
        Out1[id.xy] = 0.0;
        return;
    }
    surface /= holes;
    float2 move = Moved(here);

    // Three sums: the same surface; one like it, at another distance; anything that does not stand in front.
    float4 same = 0.0, like = 0.0, any3 = 0.0;
    float3 same1 = 0.0, like1 = 0.0, any1 = 0.0;
    float r = 1.0;
    // Far from anything only a fast turn leaves such a wide strip: there it goes on, across the screen if it must.
    [loop] for (int ring = 0; ring < 12; ++ring)
    {
        if (ring > 7 && any3.a > 0.03) break;
        [loop] for (k = 0; k < 16; ++k)
        {
            float angle = (k + 0.5 * (ring & 1)) * 0.39269908;
            int2 t = here + int2(round(float2(cos(angle), sin(angle)) * r));
            if (any(t < 0) || any(t >= int2(Quarter))) continue;
            float4 e = Level.Load(int3(t, 0));
            if (e.a < 0.25 || Left(t)) continue;
            float2 g = LevelGuide.Load(int3(t, 0)).xy - surface;
            if (g.x < -0.5) continue;
            // What has just left this spot is as far away as the ground at its feet. It moves; the ground does not.
            if (uncovered && length(Moved(t) - move) > 0.7 + 0.5 * length(move)) continue;
            float w = e.a / r;
            float light = exp(-g.y * g.y * 0.25);
            float3 e1 = HasAhead > 0.5 ? Fresh.Load(int3(t, 0)).rgb : 0.0;
            any3 += float4(e.rgb, 1.0) * w * (0.02 + light);
            any1 += e1 * w * (0.02 + light);
            w *= light;
            float close = exp(-g.x * g.x * 0.5);
            like += float4(e.rgb, 1.0) * w * close;
            like1 += e1 * w * close;
            close = exp(-g.x * g.x * 16.0);
            same += float4(e.rgb, 1.0) * w * close;
            same1 += e1 * w * close;
        }
        r *= 1.7;
    }

    float3 fill = any3.a > 0.0 ? any3.rgb / any3.a : 0.0;
    float3 fill1 = any3.a > 0.0 ? any1 / any3.a : 0.0;
    if (like.a > 0.0001)
    {
        fill = lerp(fill, like.rgb / like.a, saturate(like.a * 0.8));
        fill1 = lerp(fill1, like1 / like.a, saturate(like.a * 0.8));
    }
    if (same.a > 0.0001)
    {
        fill = lerp(fill, same.rgb / same.a, saturate(same.a * 0.8));
        fill1 = lerp(fill1, same1 / same.a, saturate(same.a * 0.8));
    }
    Out[id.xy] = float4(fill, any3.a > 0.0 ? 1.0 : 0.0);
    Out1[id.xy] = float4(fill1, 0.0);
}

// Hair and leaves: the game's distances have holes there, others on every frame, and a pixel that falls into one is given the
// edit of the scenery behind. So where near and far are mixed, the edit is that of the pixels around that look alike.
float4 Mended(int2 p, float4 edit)
{
    float2 mine = Guide.Load(int3(p, 0)).xy;
    // Around a clean edge near and far change places twice on a ring; among hair more often, or a pixel stands alone.
    float turns = 0.0;
    [loop] for (int ring = 0; ring < 2; ++ring)
    {
        float alone = 0.0, last = 0.0;
        [loop] for (int k = 0; k < 9; ++k)
        {
            float angle = (k & 7) * 0.78539816;
            int2 o = int2(round(float2(cos(angle), sin(angle)) * (ring == 0 ? 1.3 : 2.8)));
            float g = Guide.Load(int3(clamp(p + o, 0, int2(Target) - 1), 0)).x;
            if (k > 0 && max(g, last) > min(g, last) * 1.5) turns += 1.0;
            if (k > 0 && max(g, mine.x) > min(g, mine.x) * 1.5) alone += 1.0;
            last = g;
        }
        if (alone > 5.5) turns += 4.0;
    }
    float much = smoothstep(3.0, 5.0, turns);
    if (much <= 0.0) return edit;
    float4 sum = edit * 0.5;
    float total = 0.5;
    [loop] for (int k = 0; k < 49; ++k)
    {
        int2 o = int2((uint) k % 7, (uint) k / 7) - 3;
        int2 q = p + o;
        if (k == 24 || any(q < 0) || any(q >= int2(Target))) continue;
        float d = Guide.Load(int3(q, 0)).y - mine.y;
        float w = exp(-dot(o, o) * 0.12 - d * d * 2.0);
        sum += Edit.Load(int3(q, 0)) * w;
        total += w;
    }
    return lerp(edit, sum / total, much);
}

// The edit with its holes filled. A lone pixel among good ones is left to the cache, which knows its region.
[numthreads(8, 8, 1)]
void Lay(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Target)) return;
    float4 edit = Edit.Load(int3(id.xy, 0));
    float hole = Hole(int2(id.xy));

    if (hole > 0.0)
    {
        bool uncovered = HasMeta > 0.5 && Meta.Load(int3(id.xy, 0)).x < -0.5;
        float2 at = (id.xy + 0.5) * 0.25 - 0.5;
        int2 t = int2(floor(at));
        float2 f = at - floor(at);
        float4 low = 0.0;
        float3 around = 0.0;
        float good = 0.0;
        for (int k = 0; k < 4; ++k)
        {
            int2 o = int2(k & 1, k >> 1);
            int2 q = clamp(t + o, 0, int2(Quarter) - 1);
            float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);
            float4 c = Low.Load(int3(q, 0));
            low += float4(c.rgb * c.a, c.a) * w;
            if (HasAhead > 0.5) around += Around.Load(int3(q, 0)).rgb * c.a * w;
            good += Level.Load(int3(q, 0)).a * w;
        }
        if (HasAhead > 0.5)
        {
            // One pass is not the whole answer: what the others change around here is added. And right beside somebody
            // it often leaves a light rim, so its level may be above that of the surroundings by a little only.
            float eps = Eps();
            float3 fresh = AheadEdit(int2(id.xy), eps);
            if (low.a > 0.01)
            {
                // Its level here, over the scenery that waits only: not over the one who stands next to it.
                float4 own = float4(fresh, 1.0) * 0.01;
                for (int j = 0; j < 16; ++j)
                {
                    int2 q = int2(id.xy) + int2(j & 3, j >> 2) * 3 - int2(4, 5);
                    if (any(q < 0) || any(q >= int2(Target))) continue;
                    float w = Hole(q);
                    if (w > 0.0) own += float4(AheadEdit(q, eps), 1.0) * w;
                }
                float apart = Luma(own.rgb / own.a - around / low.a);
                fresh += (low.rgb - around) / low.a;
                fresh += clamp(apart, -0.7, 0.08) - apart;
            }
            edit = lerp(edit, float4(clamp(fresh, -4.0, 4.0), 1.0), hole);
        }
        else
        {
            if (!uncovered) hole *= 1.0 - smoothstep(0.35, 0.75, good);
            if (low.a > 0.01) edit = lerp(edit, float4(low.rgb / low.a, 1.0), hole);
        }
    }
    Out[id.xy] = Mended(int2(id.xy), edit);
}
)";

static constexpr auto kFillRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static constexpr auto kFillRest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

static DXGI_FORMAT FillViewFormat(DXGI_FORMAT f)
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

static void FillBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                        D3D12_RESOURCE_STATES to)
{
    if (r == nullptr)
        return;

    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
    list->ResourceBarrier(1, &b);
}

DlssNrFill_Dx12::~DlssNrFill_Dx12()
{
    IUnknown* all[] = { _root, _pso[0], _pso[1], _pso[2], _heap };

    for (IUnknown* u : all)
        if (u != nullptr)
            u->Release();
}

bool DlssNrFill_Dx12::Init(ID3D12Device* device)
{
    _device = device;

    D3D12_DESCRIPTOR_RANGE ranges[2] {};
    ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kInputs, 0, 0, 0 };
    ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kOutputs, 0, 0, kInputs };

    D3D12_ROOT_PARAMETER params[3] {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = { 2, ranges };
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = { 0, 0, sizeof(Constants) / 4 };
    params[2] = DlssNrEffects::TestParameter();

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

    const char* entries[3] = { "Gather", "Lay", "Mean" };

    for (int i = 0; i < 3; ++i)
    {
        ID3DBlob* cs = DlssNrEffects::Compile("fill", kFillHlsl, entries[i]);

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

void DlssNrFill_Dx12::Dispatch(ID3D12GraphicsCommandList* list, int shader, const Constants& c,
                               ID3D12Resource* const (&in)[kInputs], ID3D12Resource* out,
                               ID3D12Resource* out1, unsigned int width, unsigned int height)
{
    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;

    for (ID3D12Resource* r : in)
    {
        // A null view reads as zeros.
        D3D12_SHADER_RESOURCE_VIEW_DESC v {};
        v.Format = r != nullptr ? FillViewFormat(r->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        _device->CreateShaderResourceView(r, &v, cpu);
        cpu.ptr += step;
    }

    for (ID3D12Resource* r : { out, out1 })
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
        u.Format = r != nullptr ? r->GetDesc().Format : DXGI_FORMAT_R16G16B16A16_FLOAT;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        _device->CreateUnorderedAccessView(r, nullptr, &u, cpu);
        cpu.ptr += step;
    }

    DlssNr::GpuTrace::Mark(list, L"fill");
    const DlssNrEffects::Timed timed(list, DlssNrEffects::Cost_Fill);
    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetPipelineState(_pso[shader]);
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);
    DlssNrEffects::SetTest(list, 2);
    list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
}

void DlssNrFill_Dx12::Run(ID3D12GraphicsCommandList* list, const Inputs& in, ID3D12Resource* low,
                          ID3D12Resource* const (&fresh)[2], ID3D12Resource* out, unsigned int width,
                          unsigned int height)
{
    const D3D12_RESOURCE_DESC quarter = low->GetDesc();
    const bool ahead = in.ahead != nullptr && in.original != nullptr && fresh[0] != nullptr && fresh[1] != nullptr;

    Constants c {};
    c.target[0] = width, c.target[1] = height;
    c.quarter[0] = (unsigned int) quarter.Width, c.quarter[1] = quarter.Height;
    c.map[0] = in.mapWidth, c.map[1] = in.mapHeight;
    c.hasMeta = in.meta != nullptr ? 1.0f : 0.0f;
    c.hasMap = in.map != nullptr ? 1.0f : 0.0f;
    c.motion[0] = in.motionWidth, c.motion[1] = in.motionHeight;
    c.mvToPx[0] = in.mvToUvX * (float) width, c.mvToPx[1] = in.mvToUvY * (float) height;
    c.all = in.all ? 1.0f : 0.0f;
    c.hasAhead = ahead ? 1.0f : 0.0f;
    c.white = in.white;
    c.exposurePreMul = in.exposure != nullptr ? in.exposurePreMul : 0.0f;

    ID3D12Resource* original = ahead ? in.original : nullptr;
    ID3D12Resource* const reads[] = { in.edit, in.guide, in.meta, in.level, in.levelGuide, original };

    // The dispatches before wrote these, one of them (the age) twice: the change of state waits for all of it.
    for (ID3D12Resource* r : reads)
        FillBarrier(list, r, kFillRest, kFillRead);

    ID3D12Resource* s[kInputs] = { in.edit,   in.guide, in.meta,                     in.map,   in.level,
                                   in.levelGuide, in.motion, nullptr, ahead ? in.ahead : nullptr, original,
                                   ahead ? in.exposure : nullptr, nullptr, nullptr };

    if (ahead)
    {
        Dispatch(list, 2, c, s, fresh[0], nullptr, c.quarter[0], c.quarter[1]);
        FillBarrier(list, fresh[0], kFillRest, kFillRead);
        s[11] = fresh[0];
    }

    Dispatch(list, 0, c, s, low, ahead ? fresh[1] : nullptr, c.quarter[0], c.quarter[1]);
    FillBarrier(list, low, kFillRest, kFillRead);
    s[7] = low;

    if (ahead)
    {
        FillBarrier(list, fresh[1], kFillRest, kFillRead);
        s[12] = fresh[1];
    }

    Dispatch(list, 1, c, s, out, nullptr, width, height);
    FillBarrier(list, low, kFillRead, kFillRest);

    if (ahead)
    {
        FillBarrier(list, fresh[0], kFillRead, kFillRest);
        FillBarrier(list, fresh[1], kFillRead, kFillRest);
    }

    for (ID3D12Resource* r : reads)
        FillBarrier(list, r, kFillRead, kFillRest);
}
