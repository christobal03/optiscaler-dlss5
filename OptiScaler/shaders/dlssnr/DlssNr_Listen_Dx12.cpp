#include "pch.h"

#include "DlssNr_Listen_Dx12.h"
#include <dlssnr/DlssNr_GpuTrace.h>
#include "DlssNr_Effects.h"
#include "DlssNr_Barriers.h"

static const char* kListenHlsl = R"(
// interface 1
cbuffer C : register(b0)
{
    uint2 Target; uint2 Quarter;
    float2 MotionSize; float2 MvToPx;
    uint2 Tiles; float Fresh; float Learned; // the pass ran on this very frame; something is known of what the others add
    float White; float ExposurePreMul; float Pan; float Pad; // Pan: 0 to 1, the whole view turns fast
};
cbuffer T : register(b1) { float4 Test; } // the menu's test sliders. For trying things
Texture2D<float4> Edit : register(t0);       // the edit of this frame; on the model's turn its answer
Texture2D<float4> Ahead : register(t1);      // this frame as the passes so far would have it
Texture2D<float4> Original : register(t2);
Texture2D<float4> Meta : register(t3);
Texture2D<float4> LevelGuide : register(t4); // per block of 4 x 4: distance and light, in stops
Texture2D<float4> Motion : register(t5);
Texture2D<float4> Before0 : register(t6);    // a frame ago: Change, Heard, Shown as written below
Texture2D<float4> Before1 : register(t7);
Texture2D<float4> Before2 : register(t8);
Texture2D<float4> Known : register(t9);      // what the later passes add to a colour, or the sums for it
Texture2D<float4> Trust : register(t10);     // per tile: how wrong what was shown was, how wrong this would have been
Texture2D<float4> Exposure : register(t11);
Texture2D<float4> Guide : register(t12);
RWTexture2D<float4> Out : register(u0);
RWTexture2D<float4> Out1 : register(u1);
RWTexture2D<float4> Out2 : register(u2);
RWTexture2D<int> Counts : register(u3);

float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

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

// How far a block moved since last frame, in blocks: added to where it is, where it was.
float2 Moved(int2 t)
{
    float2 uv = (t + 0.5) / float2(Quarter);
    return Motion.Load(int3(clamp(int2(uv * MotionSize), 0, int2(MotionSize) - 1), 0)).xy * MvToPx * 0.25;
}

int2 Spot(int2 block, int k) { return min(block * 4 + int2(k & 3, (k >> 2) * 2 + (k & 1)), int2(Target) - 1); }

// The table: 16 lights by 16 by 16 hues, laid out as 256 x 16 (as Fill new scenery has it).
float3 Cell(float3 c, float eps)
{
    c = max(c, 0.0) + eps;
    float3 v = float3((log2(Luma(c) / eps) + 0.5) / 12.0, (log2(c.r / c.g) + 1.0) / 3.5, (log2(c.b / c.g) + 2.5) / 3.5);
    return clamp(v * 16.0 - 0.5, 0.0, 14.999);
}

float3 Added(float3 colour, float eps)
{
    float3 v = Cell(colour, eps);
    int3 i = int3(v);
    float3 f = v - i;
    float4 sum = 0.0;
    for (int k = 0; k < 8; ++k)
    {
        int3 o = int3(k & 1, (k >> 1) & 1, k >> 2);
        float3 b = lerp(1.0 - f, f, float3(o));
        int3 n = i + o;
        float4 e = Known.Load(int3(n.x + n.z * 16, n.y, 0));
        sum += float4(e.rgb * e.a, e.a) * b.x * b.y * b.z;
    }
    return sum.rgb / max(sum.a, 0.00001);
}

float Believed(int2 block)
{
    float2 at = (block + 0.5) / float2(Quarter) * float2(Tiles) - 0.5;
    int2 t = int2(floor(at));
    float2 f = at - t;
    float2 v = 0.0;
    for (int k = 0; k < 4; ++k)
    {
        int2 o = int2(k & 1, k >> 1);
        v += Trust.Load(int3(clamp(t + o, 0, int2(Tiles) - 1), 0)).xy * (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);
    }
    return saturate((v.x / max(v.x + v.y, 0.000001) - 0.15) / 0.7);
}

// On a frame between two answers, from the pass that ran ahead on. When it has just run: what it says of the light here, with
// what the passes after it usually add to such a colour, against the edit carried so far. After that this difference is
// carried along. Change: it, and the distance (99: none). Heard: the change of that pass, and the light when it ran.
// Shown: the edit with the difference, and the distance.
[numthreads(8, 8, 1)]
void Hear(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Quarter)) return;
    int2 here = int2(id.xy);
    float eps = Eps();
    float3 edit = 0.0, heard = 0.0, colour = 0.0;
    float hole = 0.0;
    float2 own = 0.0;
    int k;
    for (k = 0; k < 8; ++k)
    {
        int3 p = int3(Spot(here, k), 0);
        float3 o = max(Original.Load(p).rgb, 0.0);
        edit += Edit.Load(p).rgb;
        heard += clamp(log2((max(Ahead.Load(p).rgb, 0.0) + eps) / (o + eps)), -4.0, 4.0);
        colour += o;
        float2 g = Guide.Load(p).xy;
        own += float2(log2(max(g.x, 0.0000001)), g.y);
        float4 m = Meta.Load(p);
        hole += m.x < -0.5 || min(m.y, m.w) < 0.3 ? 1.0 : 0.0;
    }
    edit /= 8.0;
    heard /= 8.0;
    colour /= 8.0;
    hole /= 8.0;
    // The cache leaves the blocks it has no edit for empty: those are just the ones this is for.
    float2 surface = LevelGuide.Load(int3(here, 0)).xy;
    if (all(surface == 0.0)) surface = own / 8.0;
    float3 change = 0.0;
    float light = surface.y, there = 99.0;

    if (Fresh > 0.5)
    {
        if (Learned > 0.5) change = (heard + Added(colour, eps) - edit) * lerp(Believed(here), saturate(0.25 + Believed(here)), hole);
        there = surface.x;
    }
    else
    {
        float2 at = here + Moved(here);
        int2 t = int2(floor(at));
        float2 f = at - t;
        float total = 0.0;
        float4 before = 0.0;
        for (k = 0; k < 4; ++k)
        {
            int2 o = int2(k & 1, k >> 1);
            int2 q = t + o;
            if (any(q < 0) || any(q >= int2(Quarter))) continue;
            float4 b = Before0.Load(int3(q, 0));
            if (abs(b.a - surface.x) > 0.2) continue;
            float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y) + 0.001;
            change += b.rgb * w;
            before += Before1.Load(int3(q, 0)) * w;
            total += w;
        }
        if (total > 0.05)
        {
            change /= total;
            // What that pass said goes along too: it is not asked again.
            heard = before.rgb / total;
            light = before.a / total;
            there = surface.x;
            // Scenery that was filled in from beside it: that pass did see it. Unless something else is there now.
            float apart = light - surface.y;
            if (Learned > 0.5) change = lerp(change, heard + Added(colour, eps) - edit, hole * exp(-apart * apart * 6.0) * saturate(0.25 + Believed(here)));
        }
        else
        {
            change = 0.0;
            // Come into view since: what that pass said of the same surface nearest to it, lit alike.
            if (hole > 0.0 && Learned > 0.5)
            {
                float4 near4 = 0.0;
                float sum = 0.0, r = 1.6;
                // The farther it had to look the less it says, or its reach would end in a line across the picture.
                [loop] for (int ring = 0; ring < 8; ++ring)
                {
                    [loop] for (k = 0; k < 8; ++k)
                    {
                        float angle = (k + 0.5 * (ring & 1)) * 0.78539816;
                        int2 q = t + int2(round(float2(cos(angle), sin(angle)) * r));
)"
    R"(
                        if (any(q < 0) || any(q >= int2(Quarter))) continue;
                        if (abs(Before0.Load(int3(q, 0)).a - surface.x) > 0.2) continue;
                        float4 h = Before1.Load(int3(q, 0));
                        float d = h.a - surface.y;
                        float w = exp(-d * d * 6.0) / (r * r);
                        near4 += h * w;
                        sum += w;
                    }
                    r *= 1.6;
                }
                if (sum > 0.00001)
                {
                    heard = near4.rgb / sum;
                    light = near4.a / sum;
                    there = surface.x;
                    change = (heard + Added(colour, eps) - edit) * hole * sum / (sum + 0.02) * saturate(0.25 + Believed(here));
                }
            }
        }
    }
    Out[id.xy] = float4(change, there);
    Out1[id.xy] = float4(heard, light);
    Out2[id.xy] = float4(edit + change, there);
}

// The edit with that difference, between the blocks of the same surface.
[numthreads(8, 8, 1)]
void Lay(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Target)) return;
    float4 edit = Edit.Load(int3(id.xy, 0));
    float depth = log2(max(Guide.Load(int3(id.xy, 0)).x, 0.0000001));
    float2 at = (id.xy + 0.5) * 0.25 - 0.5;
    int2 t = int2(round(at));
    float3 sum = 0.0;
    float total = 0.0;
    [loop] for (int k = 0; k < 9; ++k)
    {
        int2 q = t + int2((uint) k % 3, (uint) k / 3) - 1;
        if (any(q < 0) || any(q >= int2(Quarter))) continue;
        float4 c = Before0.Load(int3(q, 0));
        if (c.a > 50.0) continue;
        float2 away = q - at;
        float d = c.a - depth;
        float w = exp(-dot(away, away) * 0.9) * (exp(-d * d * 16.0) + 0.0001);
        sum += c.rgb * w;
        total += w;
    }
    // While the whole view turns fast nearly all of it is new to that pass, and comes in one step: a part of it is left to the
    // answer that follows.
    Out[id.xy] = float4(clamp(edit.rgb + sum / max(total, 0.02) * (1.0 - 0.3 * Pan), -4.0, 4.0), edit.a);
}

// The model's turn (Edit: its answer). What the passes after that one added here, and how much this counts; how far off what
// was shown was, squared, how far off that pass with the table, and whether it can be told.
[numthreads(8, 8, 1)]
void Judge(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Quarter)) return;
    int2 here = int2(id.xy);
    float3 answer = 0.0, colour = 0.0;
    int k;
    for (k = 0; k < 8; ++k)
    {
        int3 p = int3(Spot(here, k), 0);
        answer += Edit.Load(p).rgb;
        colour += max(Original.Load(p).rgb, 0.0);
    }
    answer /= 8.0;
    colour /= 8.0;
    float2 surface = LevelGuide.Load(int3(here, 0)).xy;
    float2 at = here + Moved(here);
    int2 t = int2(floor(at));
    float2 f = at - t;
    float4 heard = 0.0;
    float3 shown = 0.0;
    float total = 0.0;
    for (k = 0; k < 4; ++k)
    {
        int2 o = int2(k & 1, k >> 1);
        int2 q = t + o;
        if (any(q < 0) || any(q >= int2(Quarter))) continue;
        float4 b = Before2.Load(int3(q, 0));
        if (abs(b.a - surface.x) > 0.2) continue;
        float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);
        shown += b.rgb * w;
        heard += Before1.Load(int3(q, 0)) * w;
        total += w;
    }
    if (total < 0.3)
    {
        Out[id.xy] = 0.0;
        Out1[id.xy] = 0.0;
        return;
    }
    shown /= total;
    heard /= total;
    float3 added = answer - heard.rgb;
    float3 off0 = abs(shown - answer), off1 = abs(added - (Learned > 0.5 ? Added(colour, Eps()) : 0.0));
    float2 off = float2(off0.x + off0.y + off0.z, off1.x + off1.y + off1.z) / 3.0;
    Out[id.xy] = float4(added, abs(surface.y - heard.a) < 0.6 ? 1.0 : 0.0);
    Out1[id.xy] = float4(off * off, 1.0, 0.0);
}

// Before0: what Judge said was added. Counted by colour. Seven sheets, one above the other.
[numthreads(8, 8, 1)]
void Count(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Quarter)) return;
    float4 e = Before0.Load(int3(id.xy, 0));
    if (e.a < 0.5) return;
    e = clamp(e, -4.0, 4.0);
    float3 colour = 0.0;
    for (int n = 0; n < 8; ++n)
        colour += max(Original.Load(int3(Spot(int2(id.xy), n), 0)).rgb, 0.0) / 8.0;
    int3 c = int3(Cell(colour, Eps()) + 0.5);
    int2 at = int2(c.x + c.z * 16, c.y);
    int old;
    for (int k = 0; k < 3; ++k)
        InterlockedAdd(Counts[at + int2(0, 16 * k)], int(round(e[k] * 256.0)), old);
    InterlockedAdd(Counts[at + int2(0, 48)], 256, old);
}

// Added to what was known, which fades. Known: the sums so far.
[numthreads(8, 8, 1)]
void Settle(uint3 id : SV_DispatchThreadID)
{
    int2 c = int2(id.xy);
    if (c.x >= 256 || c.y >= 16) return;
    float4 now = float4(Counts[c], Counts[c + int2(0, 16)], Counts[c + int2(0, 32)], Counts[c + int2(0, 48)]) / 256.0;
    Out[c] = Known.Load(int3(c, 0)) * 0.7 + now / (float(Quarter.x) * float(Quarter.y));
}

// Known: the sums. Each cell with some of its neighbours and, as far as there is little of them, with all of its light.
// Counts back to zero.
[numthreads(8, 8, 1)]
void Sum(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 256 || id.y >= 64) return;
    Counts[id.xy] = 0;
    if (id.y >= 16) return;
    int3 c = int3(id.x & 15, id.y, id.x >> 4);
    float4 sum = 0.0, light = 0.0;
    int k;
    for (k = 0; k < 27; ++k)
    {
        int3 o = int3((uint) k % 3, ((uint) k / 3) % 3, (uint) k / 9) - 1;
        int3 n = c + o;
        if (any(n < 0) || any(n > 15)) continue;
        sum += Known.Load(int3(n.x + n.z * 16, n.y, 0)) * (o.x == 0 ? 1.0 : 0.4) * (o.y == 0 ? 1.0 : 0.4) * (o.z == 0 ? 1.0 : 0.4);
    }
    for (k = 0; k < 256; ++k)
    {
        int2 row = int2((k & 15) * 16, k >> 4);
        light += Known.Load(int3(row + int2(c.x, 0), 0));
        if (c.x > 0) light += Known.Load(int3(row + int2(c.x - 1, 0), 0)) * 0.5;
        if (c.x < 15) light += Known.Load(int3(row + int2(c.x + 1, 0), 0)) * 0.5;
    }
    float3 plain = light.rgb / max(light.a, 0.0000001);
    Out[id.xy] = float4((sum.rgb + plain * 0.001) / (sum.a + 0.001), light.a > 0.0000001 ? sum.a + 0.001 : 0.000001);
}

// Before1: how far off both were, per block. Around each tile, half of it from the answers before.
[numthreads(8, 8, 1)]
void Weigh(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Tiles)) return;
    int2 here = int2(id.xy);
    float2 before = Trust.Load(int3(here, 0)).xy;
    if (before.x + before.y <= 0.0) before = float2(0.02, 0.04);
    float2 now = 0.0;
    float seen = 0.0, all = 0.0;
    [loop] for (int y = -8; y <= 8; ++y)
        [loop] for (int x = -8; x <= 8; ++x)
        {
            int2 t = here + int2(x, y);
            if (any(t < 0) || any(t >= int2(Tiles))) continue;
            float w = exp(-(x * x + y * y) / 50.0);
            int2 q = min(t * 2 + int2(x & 1, y & 1), int2(Quarter) - 1);
            float3 v = Before1.Load(int3(q, 0)).xyz;
            now += v.xy * w;
            seen += v.z * w;
            all += w;
        }
    now /= seen + 0.05 * all;
    Out[id.xy] = float4(Learned > 0.5 ? lerp(before, now, 0.5) : before, 0.0, 0.0);
}
)";

static constexpr auto kListenRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static constexpr auto kListenRest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

static DXGI_FORMAT ListenViewFormat(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return f;
    }
}

static void ListenBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                          D3D12_RESOURCE_STATES to)
{
    DlssNrEffects::barriers.Add(list, r, from, to);
}

static void ListenWait(ID3D12GraphicsCommandList* list, ID3D12Resource* r)
{
    DlssNrEffects::barriers.Wait(list, r);
}

DlssNrListen_Dx12::~DlssNrListen_Dx12()
{
    for (auto* p : _pso)
        if (p != nullptr)
            p->Release();

    if (_root != nullptr)
        _root->Release();

    if (_heap != nullptr)
        _heap->Release();
}

bool DlssNrListen_Dx12::Init(ID3D12Device* device)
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

    const char* entries[kShaders] = { "Hear", "Lay", "Judge", "Weigh", "Count", "Settle", "Sum" };

    for (int i = 0; i < kShaders; ++i)
    {
        ID3DBlob* cs = DlssNrEffects::Compile("listen", kListenHlsl, entries[i]);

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

DlssNrListen_Dx12::Constants DlssNrListen_Dx12::Fill(const Inputs& in, bool fresh) const
{
    Constants c {};
    c.target[0] = in.width, c.target[1] = in.height;
    c.quarter[0] = in.quarterWidth, c.quarter[1] = in.quarterHeight;
    c.motion[0] = in.motionWidth, c.motion[1] = in.motionHeight;
    c.mvToPx[0] = in.mvToUvX * (float) in.width, c.mvToPx[1] = in.mvToUvY * (float) in.height;
    c.tiles[0] = (in.quarterWidth + 1) / 2, c.tiles[1] = (in.quarterHeight + 1) / 2;
    c.fresh = fresh ? 1.0f : 0.0f;
    c.learned = _learned ? 1.0f : 0.0f;
    c.white = in.white;
    c.exposurePreMul = in.exposure != nullptr ? in.exposurePreMul : 0.0f;
    c.pan = in.pan;
    return c;
}

void DlssNrListen_Dx12::Run(ID3D12GraphicsCommandList* list, Shader shader, const Constants& c,
                            ID3D12Resource* const (&in)[kInputs], ID3D12Resource* const (&out)[kOutputs],
                            unsigned int width, unsigned int height)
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
        v.Format = r != nullptr ? ListenViewFormat(r->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        _device->CreateShaderResourceView(r, &v, cpu);
        cpu.ptr += step;
    }

    for (UINT i = 0; i < kOutputs; ++i)
    {
        ID3D12Resource* const r = out[i];
        D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
        u.Format = r != nullptr ? r->GetDesc().Format : i == 3 ? DXGI_FORMAT_R32_SINT : DXGI_FORMAT_R16G16B16A16_FLOAT;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        _device->CreateUnorderedAccessView(r, nullptr, &u, cpu);
        cpu.ptr += step;
    }

    DlssNr::GpuTrace::Mark(list, L"listen");
    const DlssNrEffects::Timed timed(list, DlssNrEffects::Cost_Listen);
    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetPipelineState(_pso[shader]);
    DlssNrEffects::barriers.Flush(list); // before the table: what it names must be in its state by then
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);
    DlssNrEffects::SetTest(list, 2);
    const DlssNrEffects::Timed step_(list, DlssNrEffects::Step_Listen, shader);
    list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
}

void DlssNrListen_Dx12::Hear(ID3D12GraphicsCommandList* list, const Inputs& in, ID3D12Resource* const (&t)[kTextures],
                             bool fresh, ID3D12Resource* out)
{
    const Constants c = Fill(in, fresh);
    const unsigned int next = 1 - _at;
    ID3D12Resource* const now[] = { t[Change0 + next], t[Heard0 + next], t[Shown0 + next] };
    ID3D12Resource* const reads[] = { in.edit,          in.meta,         in.guide,        in.levelGuide,
                                      in.originalReadable ? nullptr : in.original,        t[Change0 + _at],
                                      t[Heard0 + _at],  t[Shown0 + _at], t[Known],        t[Trust0 + _sumAt] };

    for (ID3D12Resource* r : reads)
        ListenBarrier(list, r, kListenRest, kListenRead);

    Run(list, Hear_, c,
        { in.edit, in.ahead, in.original, in.meta, in.levelGuide, in.motion, t[Change0 + _at], t[Heard0 + _at],
          t[Shown0 + _at], t[Known], t[Trust0 + _sumAt], in.exposure, in.guide },
        { now[0], now[1], now[2], nullptr }, in.quarterWidth, in.quarterHeight);
    ListenBarrier(list, now[0], kListenRest, kListenRead);
    Run(list, Lay_, c, { in.edit, nullptr, nullptr, nullptr, nullptr, nullptr, now[0], nullptr, nullptr, nullptr, nullptr, nullptr, in.guide },
        { out, nullptr, nullptr, nullptr }, in.width, in.height);
    ListenBarrier(list, now[0], kListenRead, kListenRest);

    for (ID3D12Resource* r : reads)
        ListenBarrier(list, r, kListenRead, kListenRest);

    ListenWait(list, now[1]);
    ListenWait(list, now[2]);
    _at = next;
}

void DlssNrListen_Dx12::Answer(ID3D12GraphicsCommandList* list, const Inputs& in, ID3D12Resource* const (&t)[kTextures])
{
    const Constants c = Fill(in, false);
    const unsigned int next = 1 - _sumAt;
    ID3D12Resource* const reads[] = { in.edit, in.guide, in.levelGuide, in.originalReadable ? nullptr : in.original,
                                      t[Heard0 + _at], t[Shown0 + _at], t[Known] };

    for (ID3D12Resource* r : reads)
        ListenBarrier(list, r, kListenRest, kListenRead);

    Run(list, Judge_, c,
        { in.edit, nullptr, in.original, nullptr, in.levelGuide, in.motion, nullptr, t[Heard0 + _at], t[Shown0 + _at],
          t[Known], nullptr, in.exposure, in.guide },
        { t[Judged0], t[Judged1], nullptr, nullptr }, in.quarterWidth, in.quarterHeight);

    ListenBarrier(list, t[Judged0], kListenRest, kListenRead);
    ListenBarrier(list, t[Judged1], kListenRest, kListenRead);
    ListenBarrier(list, t[Trust0 + _sumAt], kListenRest, kListenRead);
    Run(list, Weigh_, c, { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, t[Judged1], nullptr, nullptr, t[Trust0 + _sumAt] },
        { t[Trust0 + next], nullptr, nullptr, nullptr }, c.tiles[0], c.tiles[1]);
    Run(list, Count_, c, { nullptr, nullptr, in.original, nullptr, nullptr, nullptr, t[Judged0], nullptr, nullptr, nullptr, nullptr, in.exposure },
        { nullptr, nullptr, nullptr, t[Counts] }, in.quarterWidth, in.quarterHeight);
    ListenWait(list, t[Counts]);

    // The table is written next: whoever read it is done.
    for (ID3D12Resource* r : reads)
        ListenBarrier(list, r, kListenRead, kListenRest);

    ListenBarrier(list, t[Sums0 + _sumAt], kListenRest, kListenRead);
    Run(list, Settle_, c, { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, t[Sums0 + _sumAt] },
        { t[Sums0 + next], nullptr, nullptr, t[Counts] }, 256, 16);
    ListenBarrier(list, t[Sums0 + _sumAt], kListenRead, kListenRest);
    ListenWait(list, t[Counts]);
    ListenBarrier(list, t[Sums0 + next], kListenRest, kListenRead);
    Run(list, Sum_, c, { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, t[Sums0 + next] },
        { t[Known], nullptr, nullptr, t[Counts] }, 256, 64);
    ListenBarrier(list, t[Sums0 + next], kListenRead, kListenRest);
    ListenWait(list, t[Counts]);
    ListenWait(list, t[Trust0 + next]);

    ListenBarrier(list, t[Judged0], kListenRead, kListenRest);
    ListenBarrier(list, t[Judged1], kListenRead, kListenRest);
    ListenBarrier(list, t[Trust0 + _sumAt], kListenRead, kListenRest);
    _sumAt = next;
    _learned = true;
}
