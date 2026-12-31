#include "pch.h"
#include "DlssNr_Turn_Dx12.h"
#include <dlssnr/DlssNr_GpuTrace.h>
#include "DlssNr_Effects.h"
#include "DlssNr_Barriers.h"

static const char* kTurnHlsl = R"(
// interface 3
cbuffer C : register(b0)
{
    float2 GuideSize; float2 MotionSize;
    float2 MvToUv; float2 LastGuide;
    uint2 Target; float DepthInverted; float Restart;
    float Refresh; float HasTarget; float Tolerance; float Detect;
    float Pan; float3 Spare;
};
Texture2D<float4> A : register(t0);
Texture2D<float4> B : register(t1);
Texture2D<float4> D : register(t2);
Texture2D<float4> E : register(t3);
RWTexture2D<float4> Out : register(u0);
RWTexture2D<float> OutGuide : register(u1);
RWTexture2D<float4> OutMeta : register(u2);

// Proportional to 1 / distance. A is the game's depth here.
float Near(int2 t)
{
    float d = A.Load(int3(t, 0)).r;
    return max(DepthInverted > 0.5 ? d : 1.0 - d, 0.0);
}

// Where the spot of a depth texel was a frame ago, in depth texels to add. B is the game's motion.
float2 Shift(int2 t)
{
    int2 m = clamp(int2((t + 0.5) / GuideSize * MotionSize), 0, int2(MotionSize) - 1);
    return B.Load(int3(m, 0)).xy * MvToUv * GuideSize;
}

float4 Bilinear(Texture2D<float4> tex, float2 at, float2 size)
{
    at -= 0.5;
    int2 t = int2(floor(at));
    float2 f = at - floor(at);
    int2 last = int2(size) - 1;
    float4 a = tex.Load(int3(clamp(t, 0, last), 0));
    float4 b = tex.Load(int3(clamp(t + int2(1, 0), 0, last), 0));
    float4 c = tex.Load(int3(clamp(t + int2(0, 1), 0, last), 0));
    float4 d = tex.Load(int3(clamp(t + int2(1, 1), 0, last), 0));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

// Two rings around a texel, a share of the height: twelve spots, then sixteen farther out.
static const float2 kRing[28] =
{
    float2(0.010000000, 0.000000000), float2(0.008660254, 0.005000000), float2(0.005000000, 0.008660254), float2(-0.000000000, 0.010000000),
    float2(-0.005000000, 0.008660254), float2(-0.008660254, 0.005000000), float2(-0.010000000, -0.000000000), float2(-0.008660254, -0.005000000),
    float2(-0.005000000, -0.008660254), float2(0.000000000, -0.010000000), float2(0.005000000, -0.008660254), float2(0.008660254, -0.005000000),
    float2(0.021577276, 0.004291987), float2(0.018292332, 0.012222545), float2(0.012222545, 0.018292331), float2(0.004291987, 0.021577276),
    float2(-0.004291987, 0.021577276), float2(-0.012222545, 0.018292332), float2(-0.018292331, 0.012222545), float2(-0.021577276, 0.004291987),
    float2(-0.021577276, -0.004291987), float2(-0.018292332, -0.012222545), float2(-0.012222545, -0.018292331), float2(-0.004291988, -0.021577276),
    float2(0.004291987, -0.021577276), float2(0.012222545, -0.018292332), float2(0.018292331, -0.012222546), float2(0.021577276, -0.004291988)
};
float2 Around(int k) { return round(kRing[k] * GuideSize.y); }

// The distance there, 0 off the picture.
float NearInside(int2 t) { return any(t < 0) || any(t >= int2(GuideSize)) ? 0.0 : Near(t); }

// Where everything around moves together there is nothing to find, and that is known for eight by eight texels at once.
// First how far apart the motions are in each tile of sixteen: the least and the most of both directions.
groupshared float4 sBox[256];
groupshared float4 sRow[16];

[numthreads(16, 16, 1)]
void Tiles(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint at : SV_GroupIndex)
{
    float2 v = all(id.xy < Target) ? Shift(int2(id.xy)) : 0.0;
    sBox[at] = all(id.xy < Target) ? float4(v, -v) : 1e9;
    GroupMemoryBarrierWithGroupSync();

    uint k;
    if (at < 16)
    {
        float4 least = sBox[at * 16];
        [unroll] for (k = 1; k < 16; ++k) least = min(least, sBox[at * 16 + k]);
        sRow[at] = least;
    }
    GroupMemoryBarrierWithGroupSync();

    if (at == 0)
    {
        float4 least = sRow[0];
        [unroll] for (k = 1; k < 16; ++k) least = min(least, sRow[k]);
        Out[gid.xy] = least;
    }
}

// Then, for each eight by eight texels, over all that Measure looks at from there. A is the tiles here.
//   x  1 where nothing moves half a texel apart from anything else
//   y  1 where all of it moves the same
[numthreads(8, 8, 1)]
void Reach(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Target)) return;

    int far = int(ceil(GuideSize.y * 0.022)) + 2;
    int2 last = int2(GuideSize) - 1;
    int2 from = clamp(int2(id.xy) * 8 - far, 0, last) >> 4;
    int2 to = clamp(int2(id.xy) * 8 + 7 + far, 0, last) >> 4;
    float4 least = 1e9;

    [loop] for (int y = from.y; y <= to.y; ++y)
        [loop] for (int x = from.x; x <= to.x; ++x)
            least = min(least, A.Load(int3(x, y, 0)));

    float apart = length(-least.zw - least.xy);
    Out[id.xy] = float4(apart < 0.499 ? 1.0 : 0.0, apart < 0.003 ? 1.0 : 0.0, 0.0, 0.0);
}

// Per depth texel, how the surface there was deformed since last frame:
//   x  the share of the carried detail that is still right (1: not stretched, 0: this part was turned away)
//   y  1 where the surface moved in one piece, 0 where it turned or bent
//   z  both, gathered since the model last ran
//   w  0 where something that stood in front has just moved away
// It fits a plane to the motion of the same surface around the texel. The plane's slope is how far neighbours moved
// apart: nothing for anything that slides across the screen, much for a cheek turning into view. Leaves that sway
// each their own way do not fit a plane and are left alone.
[numthreads(8, 8, 1)]
void Measure(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Target)) return;

    int2 here = int2(id.xy);
    float n0 = Near(here);
    float2 v0 = Shift(here);
    float keep = 1.0;
    float calm = 1.0;
    float2 together = E.Load(int3(here >> 3, 0)).xy; // as Reach left it

    [branch] if (n0 > 1e-7 && together.y < 0.5)
    {
        float total = 0.0;
        float2 mp = 0.0, mv = 0.0;
        float xx = 0.0, yy = 0.0, xy = 0.0, vv = 0.0;
        float2 xv = 0.0, yv = 0.0;

        for (int y = -1; y <= 1; ++y)
            for (int x = -1; x <= 1; ++x)
            {
                int2 t = here + int2(x, y) * 2;
                if (any(t < 0) || any(t >= int2(GuideSize))) continue;
                float w = saturate(2.0 - abs(Near(t) - n0) / (n0 * 0.03));
                float2 p = float2(x, y) * 2.0;
                float2 v = Shift(t) - v0;
                total += w;
                mp += w * p;
                mv += w * v;
                xx += w * p.x * p.x;
                yy += w * p.y * p.y;
                xy += w * p.x * p.y;
                xv += w * p.x * v;
                yv += w * p.y * v;
                vv += w * dot(v, v);
            }

        // About their means. The texel itself always counts, so total is at least 1.
        mp /= total;
        mv /= total;
        xx -= total * mp.x * mp.x;
        yy -= total * mp.y * mp.y;
        xy -= total * mp.x * mp.y;
        xv -= total * mp.x * mv;
        yv -= total * mp.y * mv;
        vv = max(vv - total * dot(mv, mv), 0.0);

        float det = xx * yy - xy * xy;
        float enough = saturate((total - 3.5) / 1.5);

        if (det > 0.064 && enough > 0.0)
        {
            float2 gx = (xv * yy - yv * xy) / det;
            float2 gy = (yv * xx - xv * xy) / det;
            float explained = max(dot(gx, xv) + dot(gy, yv), 0.0);
            float fits = saturate((explained / (max(vv, explained) + 0.00001 * total) - 0.6) / 0.25) * enough;

            // The least and the most the surface was scaled by, seen from this frame; turned over counts as 0.
            float a = 1.0 + gx.x, b = gy.x, c = gx.y, d = 1.0 + gy.y;
            float j = a * d - b * c;
            float mid = 0.5 * (a * a + b * b + c * c + d * d);
            float root = sqrt(max(mid * mid - j * j, 0.0));
            float least = j > 0.0 ? sqrt(max(mid - root, 0.0)) : 0.0;
            float most = sqrt(mid + root);
            float bent = max(1.0 - least, most - 1.0);

            keep = lerp(1.0, saturate(least / 0.96), fits);
            calm = 1.0 - saturate((bent * fits - 0.03) / 0.05);
        }
    }

    // Beside something much nearer that moves another way, the model's answer carries that thing's rim. Left alone, the
    // smoothing over time keeps one copy of it for every model run, a step apart: a fan of ghosts behind a bow when the
    // view turns. Forgotten here, and for as long as this spot is not drawn again.
    //
    // The ground right behind a leg is hardly farther than the leg, too little for the cache to tell them apart: what
    // the leg leaves would keep the leg's edit. There the step is measured against the slope of the ground (1 / distance
    // is a plane on the screen for anything flat), and the edit is dropped where the leg stood a frame ago.
    //
    // All of it takes something around that moves another way. Most of the time there is nothing, and that is asked first.
    bool beside = false;
    bool left = false;
    float widest = 0.0;
    int k;

    [branch] if (together.x < 0.5)
    {
        // Only ever read at a fixed place, and only in here: so it stays in registers. A table in memory, as it was, is slow.
        float2 moves[28];
        [unroll] for (k = 0; k < 28; ++k)
        {
            moves[k] = Shift(here + int2(Around(k))) - v0;
            widest = max(widest, dot(moves[k], moves[k]));
        }

    // Motions that are opposite on opposite sides are those of one picture that turns or grows: nothing goes its own way in it.
    float odd = 0.0;
    [unroll] for (k = 0; k < 14; ++k)
    {
        int one = k < 6 ? k : k + 6;
        float2 both = moves[one] + moves[k < 6 ? k + 6 : k + 14];
        odd = max(odd, dot(both, both));
    }

    [branch] if (widest > 0.25 && odd > 0.0625)
    {
    float around[28];
    [unroll] for (k = 0; k < 28; ++k) around[k] = NearInside(here + int2(Around(k)));

    float2 slope = 0.0;
    [branch] if (Detect > 0.0)
    {
        // From the opposite spots that lie flat with this one.
        float far = GuideSize.y * 0.022;
        float xx = 0.4 * far * far, yy = xx, xy = 0.0;
        float2 rise = 0.0;
        [unroll] for (k = 0; k < 14; ++k)
        {
            int one = k < 6 ? k : k + 6;
            float2 p = Around(one);
            float a = around[one];
            float b = around[k < 6 ? k + 6 : k + 14];
            if (a > 0.0 && b > 0.0 && abs(a + b - 2.0 * n0) <= n0 * 0.04)
            {
                xx += p.x * p.x;
                yy += p.y * p.y;
                xy += p.x * p.y;
                rise += p * (a - b) * 0.5;
            }
        }
        slope = float2(rise.x * yy - rise.y * xy, rise.y * xx - rise.x * xy) / (xx * yy - xy * xy);
    }

    [unroll] for (k = 0; k < 28; ++k)
    {
        float2 offset = Around(k);
        float2 apart = moves[k];
        float gap = length(apart);
        bool wide = around[k] > n0 * 1.6 + 0.00001;

        [branch] if (!left && gap > 0.5 && around[k] > 0.0 && (wide || Detect > 0.0))
        {
            float nearer = around[k] / max(n0 + dot(slope, offset), n0 * 0.4) - 1.0;
            if (wide || (nearer > 0.15 * exp2(-2.6 * Detect) && gap > 0.5 + 1.5 * nearer * length(v0))) beside = true;

            // What stood here a frame ago is now at -apart from here, if it moves like that spot does. So close, a surface
            // that only turns or bends moves almost as this spot does: only something else can be that far apart. That
            // holds down to the feet, where there is no step in distance left to go by.
            float2 now = -apart * (1.0 + 0.75 / gap);
            int2 t = here + int2(round(now));
            [branch] if (Detect > 0.0 && all(t >= 0) && all(t < int2(GuideSize)))
                left = Near(t) > max(n0 + dot(slope, now), n0 * 0.4) * 0.97 &&
                       length(Shift(t) - v0 - apart) < 0.3 * gap;
        }
    }
    }
    }
    if (left) beside = true;
    if (left) keep = 0.0;
    if (beside) calm = 0.0;

    float before = 1.0;

    if (Restart < 0.5)
    {
        float2 was = (here + 0.5 + v0) / GuideSize;
        if (all(was >= 0.0) && all(was <= 1.0))
            before = Bilinear(D, was * LastGuide, LastGuide).z;
    }

    // A fast pan stretches the whole picture towards its sides, and nobody has turned there. The answer that comes is then walked
    // to like anywhere else: taken at once, the scenery that has just come in changed its light with every answer.
    float pan = beside ? 0.0 : Pan * smoothstep(1.5, 6.0, length(v0) / GuideSize.y * 1080.0);
    // The smoothing over time goes on there as well: without it nothing would hold back what such an answer changes.
    Out[id.xy] = float4(keep, lerp(calm, 1.0, pan), min(before * lerp(keep, 1.0, pan), lerp(calm, 1.0, pan)), left ? 0.0 : 1.0);
}

// The carried edit (B) by the map (A), before it is laid on the frame. Between two model runs the detail fades where
// it was stretched, and the edit's light and colour stay. On a model run the walk from the old answer to the new one
// (D) is skipped where the surface turned since the last. E is the depth the smoothing over time compares with: it is
// pushed out of its tolerance where the surface turned, so nothing of the frames before is mixed in there.
[numthreads(8, 8, 1)]
void Fade(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Target)) return;

    float4 map = Bilinear(A, (id.xy + 0.5) / Target * GuideSize, GuideSize);
    float4 edit = B.Load(int3(id.xy, 0));

    // Nothing here is this surface's own any more; the age below zero says why (DlssNr_Fill_Dx12.h).
    if (Refresh < 0.5 && map.w < 0.6)
        OutMeta[id.xy] = float4(-1000.0, 0.0, 0.0, 0.0);

    if (Refresh < 0.5)
        edit.a *= map.x;
    else if (HasTarget > 0.5)
        edit = lerp(float4(D.Load(int3(id.xy, 0)).rgb, 1.0), edit, map.z);

    // On a model run, all that was gathered since the last one: the old answer is still in the smoothing until then.
    float calm = Refresh > 0.5 ? min(map.y, map.z) : map.y;
    Out[id.xy] = edit;
    OutGuide[id.xy] = E.Load(int3(id.xy, 0)).x * (1.0 + Tolerance * (1.6 - 0.6 * calm) * saturate((1.0 - calm) * 10.0));
}
)";

static constexpr auto kTurnRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static constexpr auto kTurnRest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

static DXGI_FORMAT TurnViewFormat(DXGI_FORMAT f)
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

static void TurnBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                             D3D12_RESOURCE_STATES to)
{
    DlssNrEffects::barriers.Add(list, r, from, to);
}

DlssNrTurn_Dx12::~DlssNrTurn_Dx12()
{
    IUnknown* all[] = { _root,   _pso[0], _pso[1], _pso[2], _pso[3],
                        _heap,   _map[0], _map[1], _tiles,  _reach };

    for (IUnknown* u : all)
        if (u != nullptr)
            u->Release();
}

bool DlssNrTurn_Dx12::Init(ID3D12Device* device)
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

    const char* entries[4] = { "Measure", "Fade", "Tiles", "Reach" };

    for (int i = 0; i < 4; ++i)
    {
        ID3DBlob* cs = DlssNrEffects::Compile("turn", kTurnHlsl, entries[i]);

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

bool DlssNrTurn_Dx12::Create(unsigned int width, unsigned int height)
{
    _w = width, _h = height;
    _at = 0;
    _readable = false;

    auto texture = [&](ID3D12Resource*& r, unsigned int w, unsigned int h, DXGI_FORMAT format)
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
        return SUCCEEDED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kTurnRest, nullptr,
                                                          IID_PPV_ARGS(&r)));
    };

    for (ID3D12Resource*& r : _map)
        if (!texture(r, width, height, DXGI_FORMAT_R8G8B8A8_UNORM))
            return false;

    if (!texture(_tiles, (width + 15) / 16, (height + 15) / 16, DXGI_FORMAT_R32G32B32A32_FLOAT) ||
        !texture(_reach, (width + 7) / 8, (height + 7) / 8, DXGI_FORMAT_R8G8B8A8_UNORM))
        return false;

    return true;
}

void DlssNrTurn_Dx12::Run(ID3D12GraphicsCommandList* list, int shader, const Constants& c,
                          ID3D12Resource* const (&in)[kInputs], ID3D12Resource* const (&out)[kOutputs])
{
    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;

    for (ID3D12Resource* r : in)
    {
        // A null view of the first input's format where there is none.
        D3D12_SHADER_RESOURCE_VIEW_DESC v {};
        v.Format = r != nullptr ? TurnViewFormat(r->GetDesc().Format) : DXGI_FORMAT_R8G8B8A8_UNORM;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        _device->CreateShaderResourceView(r, &v, cpu);
        cpu.ptr += step;
    }

    for (UINT i = 0; i < kOutputs; ++i)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
        u.Format = out[i] != nullptr ? TurnViewFormat(out[i]->GetDesc().Format) : DXGI_FORMAT_R32_FLOAT;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        _device->CreateUnorderedAccessView(out[i], nullptr, &u, cpu);
        cpu.ptr += step;
    }

    DlssNr::GpuTrace::Mark(list, L"turns");
    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetPipelineState(_pso[shader]);
    DlssNrEffects::barriers.Flush(list); // before the table: what it names must be in its state by then
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);
    DlssNrEffects::SetTest(list, 2);
    const unsigned int group = shader == 2 ? 16 : 8; // Tiles
    const DlssNrEffects::Timed step_(list, DlssNrEffects::Step_Turn, shader);
    list->Dispatch((c.target[0] + group - 1) / group, (c.target[1] + group - 1) / group, 1);
}

void DlssNrTurn_Dx12::Plan(const Guides& g, bool restart)
{
    // Nothing measured yet in these textures, or the last one was never made.
    if (!_readable || _planned || _missed)
        restart = true;

    _missed = false;

    Constants c {};
    c.guide[0] = g.guideWidth, c.guide[1] = g.guideHeight;
    c.motion[0] = g.motionWidth, c.motion[1] = g.motionHeight;
    c.mvToUv[0] = g.mvToUvX, c.mvToUv[1] = g.mvToUvY;
    c.lastGuide[0] = _guideW, c.lastGuide[1] = _guideH;
    c.target[0] = (unsigned int) g.guideWidth, c.target[1] = (unsigned int) g.guideHeight;
    c.depthInverted = g.depthInverted ? 1.0f : 0.0f;
    c.restart = restart ? 1.0f : 0.0f;
    c.detect = _detect = g.detect;
    c.pan = g.pan;
    _c = c;
    _guides = g;
    _planned = true;
}

void DlssNrTurn_Dx12::OpenPart(ID3D12GraphicsCommandList* list, int part)
{
    if (part == 0 && !_readable) // else last frame's map is readable already
        TurnBarrier(list, _map[_at], kTurnRest, kTurnRead);
    else if (part == 1)
        TurnBarrier(list, _tiles, kTurnRest, kTurnRead);
    else if (part == 2)
        TurnBarrier(list, _reach, kTurnRest, kTurnRead);
}

void DlssNrTurn_Dx12::DoPart(ID3D12GraphicsCommandList* list, int part)
{
    if (part == 0)
    {
        // Where everything moves together, so that Measure looks around only elsewhere.
        Run(list, 2, _c, { _guides.depth, _guides.motion, nullptr, nullptr }, { _tiles, nullptr, nullptr });
    }
    else if (part == 1)
    {
        Constants r = _c;
        r.target[0] = (_c.target[0] + 7) / 8, r.target[1] = (_c.target[1] + 7) / 8;
        Run(list, 3, r, { _tiles, nullptr, nullptr, nullptr }, { _reach, nullptr, nullptr });
    }
    else
        Run(list, 0, _c, { _guides.depth, _guides.motion, _map[_at], _reach }, { _map[1 - _at], nullptr, nullptr });
}

void DlssNrTurn_Dx12::Close(ID3D12GraphicsCommandList* list)
{
    TurnBarrier(list, _tiles, kTurnRead, kTurnRest);
    TurnBarrier(list, _reach, kTurnRead, kTurnRest);
    TurnBarrier(list, _map[_at], kTurnRead, kTurnRest);
    TurnBarrier(list, _map[1 - _at], kTurnRest, kTurnRead);
    _at = 1 - _at;
    _readable = true;
    _guideW = _guides.guideWidth, _guideH = _guides.guideHeight;
    _planned = false;
}

void DlssNrTurn_Dx12::Finish(ID3D12GraphicsCommandList* list)
{
    if (!_planned)
        return;

    const DlssNrEffects::Together together(list);
    const DlssNrEffects::Timed timed(list, DlssNrEffects::Cost_Turn);

    for (int part = 0; part < kParts; ++part)
    {
        OpenPart(list, part);
        DoPart(list, part);
    }

    Close(list);
}

void DlssNrTurn_Dx12::Fade(ID3D12GraphicsCommandList* list, ID3D12Resource* edit, ID3D12Resource* target,
                           ID3D12Resource* guide, ID3D12Resource* outEdit, ID3D12Resource* outGuide,
                           ID3D12Resource* meta, unsigned int width, unsigned int height, bool refresh,
                           float tolerance)
{
    // Written by the pass before, and written into here.
    if (meta != nullptr)
        DlssNrEffects::barriers.Wait(list, meta);

    for (ID3D12Resource* r : { edit, target, guide })
        if (r != nullptr)
            TurnBarrier(list, r, kTurnRest, kTurnRead);

    Constants c {};
    c.guide[0] = _guideW, c.guide[1] = _guideH;
    c.target[0] = width, c.target[1] = height;
    c.refresh = refresh ? 1.0f : 0.0f;
    c.hasTarget = target != nullptr ? 1.0f : 0.0f;
    c.tolerance = tolerance;
    const DlssNrEffects::Timed timed(list, DlssNrEffects::Cost_Turn);
    Run(list, 1, c, { _map[_at], edit, target, guide }, { outEdit, outGuide, meta });

    for (ID3D12Resource* r : { edit, target, guide })
        if (r != nullptr)
            TurnBarrier(list, r, kTurnRead, kTurnRest);
}
