#include "pch.h"
#include "DlssNr_Outline_Dx12.h"
#include <string>
#include "../Shader_Common.h"

// What both effects share, then each of them.
static const char* kOutlineHlsl = R"(
cbuffer C : register(b0)
{
    float2 Guide; uint2 Target;
    float Strength; float DepthInverted; float Show; float Detect;
    float2 MotionSize; float2 MvToPx;
    float Carried;
};
Texture2D<float4> Edited : register(t0);
Texture2D<float4> Original : register(t1);
Texture2D<float4> Depth : register(t2);
Texture2D<float4> Motion : register(t3);
RWTexture2D<float4> Out : register(u0);

// Proportional to 1 / distance: twice the value is half as far.
float Near(float2 p)
{
    float d = Depth.Load(int3(clamp(p / Target * Guide, 0.0, Guide - 1.0), 0)).r;
    return DepthInverted > 0.5 ? d : 1.0 - d;
}

bool Inside(float2 p) { return all(p >= 0.0) && all(p < (float2) Target); }

// Where this spot was a frame ago, in pixels to add.
float2 Moved(float2 p)
{
    return Motion.Load(int3(clamp(p / Target * MotionSize, 0.0, MotionSize - 1.0), 0)).xy * MvToPx;
}

// The slope of the surface here. 1 / distance is a plane on the screen for anything flat, so the ground is told from
// what stands on it however steeply it is seen: legs are hardly nearer than the ground right behind them.
static float2 g_slope = 0.0;

float Expected(float here, float2 offset) { return max(here + dot(g_slope, offset), here * 0.4); }

// Whether what is seen at an offset stands in front of the surface here. A step counts for less when that thing moves
// and the surface does not follow, more than their distances explain: that is somebody walking, down to the feet.
bool InFront(float2 p, float here, float2 offset, float there)
{
    if (there > here * 1.6 + 0.00001) return true;
    if (Detect <= 0.0) return false;
    float nearer = there / max(Expected(here, offset), 0.0000001) - 1.0;
    if (nearer > 0.8 * exp2(-3.1 * Detect)) return true;
    if (MotionSize.x < 1.0 || nearer < 0.15 * exp2(-2.6 * Detect)) return false;
    float2 v = Moved(p);
    return length(Moved(p + offset) - v) > 0.7 + 1.5 * nearer * length(v);
}

// Down at the feet there is no step in distance left. Whether the motion breaks off on the way to a spot no farther than
// this surface: on one that only turns or bends it is halfway there at half the way.
bool BreaksOff(float2 p, float here, float2 offset, float there)
{
    if (Detect <= 0.0 || MotionSize.x < 1.0 || there < Expected(here, offset) * 0.97) return false;
    float2 v = Moved(p);
    float2 apart = Moved(p + offset) - v;
    float gap = length(apart);
    return gap > 0.7 && length(Moved(p + offset * 0.5) - v - apart * 0.5) > 0.35 * gap;
}

// Whether what is seen at an offset is somebody in front, told by its distance or only by its motion.
bool Before(float2 p, float here, float2 offset)
{
    float there = Near(p + offset);
    return InFront(p, here, offset, there) || BreaksOff(p, here, offset, there);
}

// How close things are in this picture: the mean of 1 / distance over an 8 x 8 grid of it. Every thread of a group
// reads one spot of the grid, so it costs one read a pixel. The sky counts for nothing and a hand or a weapon at
// the lens for little, and being a ratio it needs no knowledge of the game's near plane or units.
groupshared float g_near[64];

// How much a spot is beside something much nearer, within R of it. Also which way is away from that thing, how close it is,
// and how far off, as a part of R (1: not met on the way there).
float Beside(float2 p, float here, float R, out float2 away, out float closest, out float far)
{
    away = 0.0;
    closest = 0.0;
    far = 1.0;
    float typical = 0.0;
    for (int g = 0; g < 64; ++g)
        typical += g_near[g] / 64.0;

    // What part of a ring around this spot is covered by something much nearer. Beside a large object it is up
    // to half; beside a branch, only the few directions that cross it.
    float covered = 0.0;
    float2 toward = 0.0;
    float ring[16];
    int i;
    for (i = 0; i < 16; ++i)
    {
        float angle = (i + 0.5) * 0.39269908;
        float2 q = p + float2(cos(angle), sin(angle)) * R;
        ring[i] = Inside(q) ? Near(q) : 0.0;
    }

    // The slope, from the opposite spots that lie flat with this one.
    if (Detect > 0.0)
    {
        float xx = 0.4, yy = 0.4, xy = 0.0;
        float2 rise = 0.0;
        for (i = 0; i < 8; ++i)
        {
            if (ring[i] <= 0.0 || ring[i + 8] <= 0.0 || abs(ring[i] + ring[i + 8] - 2.0 * here) > here * 0.06) continue;
            float angle = (i + 0.5) * 0.39269908;
            float2 dir = float2(cos(angle), sin(angle));
            xx += dir.x * dir.x;
            yy += dir.y * dir.y;
            xy += dir.x * dir.y;
            rise += dir * (ring[i] - ring[i + 8]) * 0.5;
        }
        g_slope = float2(rise.x * yy - rise.y * xy, rise.y * xx - rise.x * xy) / (xx * yy - xy * xy) / R;
    }

    float4 broken = 0.0; // the same for the spots only the motion tells: toward, closest, covered
    for (i = 0; i < 16; ++i)
    {
        float angle = (i + 0.5) * 0.39269908;
        float2 dir = float2(cos(angle), sin(angle));
        float there = ring[i];
        if (InFront(p, here, dir * R, there))
        {
            closest = max(closest, there);
            covered += 1.0 / 16.0;
            toward += dir;
        }
        else if (there > 0.0 && BreaksOff(p, here, dir * R, there))
            broken += float4(dir, max(there - broken.z, 0.0), 1.0 / 16.0);
    }
    // Seen from the ground a foot covers less than half of the ring; seen from the foot, the ground covers most of it.
    if (broken.w + covered < 0.6)
    {
        toward += broken.xy;
        closest = max(closest, broken.z);
        covered += broken.w;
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
            if (InFront(p, here, dir * R * 0.45, there))
            {
                closest = max(closest, there);
                thin += 1.0;
                toward += dir * 0.45;
            }
        }
        mask = max(mask, smoothstep(0.4, 2.0, thin) * smoothstep(1.3, 1.8, closest / max(typical, 0.000001)));
    }
    if (mask <= 0.0 || dot(toward, toward) < 0.01) return 0.0;

    away = -normalize(toward);

    for (int m = 1; m <= 8 && far == 1.0; ++m)
    {
        float2 q = -away * (R * 0.125 * m);
        if (Inside(p + q) && Before(p, here, q)) far = 0.125 * m;
    }
    if (far < 1.0)
    {
        float2 half_ = -away * (R * (far - 0.0625));
        far -= Before(p, here, half_) ? 0.09375 : 0.03125;
    }
    return mask;
}
)";

static const char* kCleanHlsl = R"(
float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// How alike two spots of the game's own picture are, in light (stops) and in colour.
float Alike(float3 a, float3 b)
{
    float la = Luma(a) + 0.000001;
    float lb = max(Luma(b), 0.0) + 0.000001;
    float light = log2(la / lb);
    float3 tint = a / la - b / lb;
    return exp(-1.5 * light * light - 1.5 * dot(tint, tint));
}

// Adds a spot of the same scenery: neither something nearer nor something far behind it.
void Add(float2 p, float2 offset, float here, float most, inout float3 edited, inout float3 original, inout float count)
{
    p += offset;
    if (!Inside(p)) return;
    float n = Near(p);
    if (n > (Detect > 0.0 ? Expected(here, offset) : here) * most || n < here * 0.4) return;
    float3 o = max(Original.Load(int3(p, 0)).rgb, 0.0);
    edited += max(Edited.Load(int3(p, 0)).rgb, 0.0);
    original += o;
    count += 1.0;
}

[numthreads(8, 8, 1)]
void Main(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex)
{
    g_near[index] = Near((float2(index % 8, index / 8) + 0.5) / 8.0 * Target);
    GroupMemoryBarrierWithGroupSync();

    if (any(id.xy >= Target)) return;

    float2 p = id.xy + 0.5;
    float here = Near(p);
    float R = Target.y * 0.025;
    float2 away;
    float closest, far;
    float mask = Beside(p, here, R, away, closest, far);
    if (mask <= 0.0) return;

    // It ends softly: from half the ring's width to all of it, by how far the thing in front is.
    mask *= 1.0 - 0.9 * smoothstep(0.5, 0.95, far);
    float2 along = float2(-away.y, away.x);

    // The edit here, along the outline, and the edit of the same scenery past the rim.
    float3 nearEdited = 0.0, nearOriginal = 0.0;
    float nearCount = 0.0, found = 0.0;
    // Halfway to what stands in front, at most.
    float most = Detect > 0.0 ? clamp(0.5 + 0.5 * closest / max(here, 0.0000001), 1.04, 1.5) : 1.5;
    for (int n = -5; n <= 5; ++n)
        Add(p, along * (n * R * 0.12), here, most, nearEdited, nearOriginal, nearCount);
    if (nearCount < 1.0) return;

    float3 a = nearOriginal / nearCount;
    float3 meanEdited = nearEdited / nearCount;
    float eps = Luma(a) * 0.02 + 0.000001;
    float3 editHere = log2((meanEdited + eps) / (a + eps));
    float levelHere = log2((Luma(meanEdited) + eps) / (Luma(a) + eps));

    // What the model does to scenery differs from spot to spot: dark water, foam, a reflection. So it is asked past the rim
    // in several directions, from straight away from the outline to nearly along it. A rim is lighter than all of them.
    // Water that is only lighter than the rocks behind it goes on to the side as light as here, and is left alone, even
    // where the game draws both alike. What does look unlike this place counts for less. With no rim nothing happens, and
    // light is never added.
    static const float side[9] = { -2.80, -1.70, -1.00, -0.45, 0.00, 0.45, 1.00, 1.70, 2.80 };
    static const float reach[3] = { 2.50, 4.00, 6.00 };
    float4 past[2] = { (float4) 0.0, (float4) 0.0 }; // of the directions, and of the places farther along
    float weights[2] = { 0.0, 0.0 };

    // How light the picture itself is here, as it is about to be shown: from a wide strip along the outline, because a few
    // spots say more about a stone or a wave than about the light. What looks like this place counts for more.
    float3 strip = meanEdited;
    float stripCount = 1.0;
    [loop] for (int t = 0; t < 39; ++t)
    {
        float3 spot = 0.0, unused = 0.0;
        float one = 0.0;
        Add(p, along * (R * 0.25 * (t % 13 - 6)) + away * (R * 0.18 * (t / 13 - 1)), here, most, spot, unused, one);
        if (one < 0.5) continue;
        float alike = Alike(spot, meanEdited);
        strip += spot * alike;
        stripCount += alike;
    }
    float lightHere = log2(Luma(strip / stripCount) + eps);
    float lightPast = 0.0, lightWeights = 0.0;

    [loop] for (int f = 0; f < 15; ++f)
    {
        float3 farEdited = 0.0, farOriginal = 0.0;
        float farCount = 0.0;
        // And farther along the outline, where it has turned away: between a shoulder and the rocks there may be only a
        // thread of the water that is wide a little farther on. Only a place that has nothing in front of it nearby.
        float2 beside = 0.0;
        if (f > 8)
        {
            beside = along * (R * ((f & 1) != 0 ? 1.0 : -1.0) * reach[(uint(f) - 9) / 2]);
            float n = Near(p + beside);
            bool clear = Inside(p + beside) && !InFront(p, here, beside, n);
            [loop] for (int j = 0; j < 8 && clear; ++j)
            {
                float2 q = beside + float2(cos(j * 0.78539816), sin(j * 0.78539816)) * (R * 0.9);
                clear = !InFront(p, here, q, Near(p + q));
            }
            if (!clear) continue;
        }
        [loop] for (int s = 0; s < 9; ++s)
        {
            float2 offset = beside + R * 0.18 * float2(s % 3 - 1, s / 3 - 1);
            if (f <= 8)
                offset = away * (R * (0.9 + 0.25 * (s / 3))) + along * (R * (side[min(f, 8)] * (1.0 + 0.2 * (s / 3)) + 0.18 * (s % 3 - 1)));
            Add(p, offset, here, most, farEdited, farOriginal, farCount);
        }
        if (farCount < 4.0) continue;
        farEdited /= farCount;
        farOriginal /= farCount;
        float level = log2((Luma(farEdited) + eps) / (Luma(farOriginal) + eps));
        float counted = level - 3.0 * (1.0 - Alike(farOriginal, a));
        float w = exp2(4.0 * clamp(counted - levelHere, -4.0, 4.0));
        int from = f > 8 ? 1 : 0;
        past[from] += float4(log2((farEdited + eps) / (farOriginal + eps)), level) * w;
        weights[from] += w;
        float light = log2(Luma(farEdited) + eps);
        float same = exp2(clamp(light - lightHere, -3.0, 3.0)) * (0.02 + Alike(farEdited, meanEdited));
        lightPast += light * same;
        lightWeights += same;
        found += 1.0;
    }
    if (found < 2.0) return;
    past[0] = weights[0] > 0.0 ? past[0] / weights[0] : -100.0;
    past[1] = weights[1] > 0.0 ? past[1] / weights[1] : -100.0;
    // Whichever of the two says there is less of a rim.
    past[0] = lerp(past[0], past[1], saturate((past[1].w - past[0].w - 0.25) * 10.0));
    float3 editPast = past[0].rgb;
    float reference = past[0].w;
    float excess = levelHere - reference;
    // And hardly ever darker than the same scenery is farther out, in the picture itself. A game draws a soft shade on what
    // is behind somebody, and the model takes it off: that is light it added beside him too, but there is no rim to see.
    excess = min(excess, max(lightHere - lightPast / max(lightWeights, 0.000001) + 0.1, 0.0));
    excess = clamp(excess, 0.0, 1.0) * smoothstep(0.03, 0.03 + 0.12, excess);

    // Its tint goes with it, as much of it as of its light.
    float3 rim = editHere - editPast;
    float whole = max(levelHere - reference, 0.05);
    rim = clamp(rim / whole, 0.0, 1.5) * excess;

    // Only the level moves: the detail the model added stays.
    float4 edited = Edited.Load(int3(id.xy, 0));
    float3 colour = max(edited.rgb, 0.0) * exp2(-rim * mask * Strength);
    if (Show > 0.5)
    {
        float light = max(dot(colour, float3(0.2126, 0.7152, 0.0722)), eps * 4.0);
        colour = lerp(colour, float3(1.0, 0.0, 1.0) * light * 2.0, mask * 0.6);
    }
    Out[id.xy] = float4(colour, edited.a);
}
)";

static const char* kKeepHlsl = R"(
// With several passes: beside something near, the picture the pass was shown (Original) instead of its answer (Edited). The
// first pass leaves hardly any rim, and each one after it adds to the rim it is shown.
[numthreads(8, 8, 1)]
void Keep(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex)
{
    g_near[index] = Near((float2(index % 8, index / 8) + 0.5) / 8.0 * Target);
    GroupMemoryBarrierWithGroupSync();

    if (any(id.xy >= Target)) return;

    float2 p = id.xy + 0.5;
    float here = Near(p);
    float R = Target.y * 0.025;
    float2 away;
    float closest, far;
    float mask = Beside(p, here, R, away, closest, far);
    if (mask <= 0.0) return;

    // Something thin can be missed on the way: then the fade goes by a middle distance.
    if (far >= 1.0) far = 0.75;
    mask *= 1.0 - smoothstep(0.55, 1.0, far);

    // Shown by a pass of the frame before: what stood behind somebody then has none of its detail, and no rim yet either.
    // There the answer stays.
    if (Carried > 0.5 && MotionSize.x >= 1.0 && mask > 0.0)
    {
        float2 apart = Moved(p - away * (R * min(far + 0.08, 1.0))) - Moved(p);
        if (dot(apart, apart) > 0.25)
        {
            float hidden = 0.0;
            for (int k = 0; k < 5; ++k)
            {
                float2 q = k < 4 ? float2(k & 1, k >> 1) * 6.0 - 3.0 : 0.0;
                q -= apart;
                if (Inside(p + q) && InFront(p, here, q, Near(p + q))) hidden += 0.2;
            }
            mask *= 1.0 - hidden;
        }
    }

    float4 edited = Edited.Load(int3(id.xy, 0));
    float3 colour = lerp(edited.rgb, Original.Load(int3(id.xy, 0)).rgb, mask * Strength);
    if (Show > 0.5)
    {
        float light = max(dot(max(colour, 0.0), float3(0.2126, 0.7152, 0.0722)), 0.02);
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
    IUnknown* all[] = { _root, _pso[0], _pso[1], _heap };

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

    const std::string code[2] = { std::string(kOutlineHlsl) + kCleanHlsl, std::string(kOutlineHlsl) + kKeepHlsl };
    const char* entries[2] = { "Main", "Keep" };

    for (int i = 0; i < 2; ++i)
    {
        ID3DBlob* cs = CompileShader(code[i].c_str(), entries[i], "cs_5_0");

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

void DlssNrOutline_Dx12::Run(ID3D12GraphicsCommandList* list, ID3D12Resource* edited, ID3D12Resource* original,
                          ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* target,
                          Constants constants, bool keep)
{
    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;

    // Without motion vectors the shader never reads them, and the size says so.
    if (motion == nullptr)
        constants.motion[0] = constants.motion[1] = 0.0f;

    ID3D12Resource* in[kInputs] = { edited, original, depth, motion != nullptr ? motion : depth };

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
    list->SetPipelineState(_pso[keep ? 1 : 0]);
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &constants, 0);
    list->Dispatch((constants.target[0] + 7) / 8, (constants.target[1] + 7) / 8, 1);

    // Whoever reads the target next waits for these writes.
    D3D12_RESOURCE_BARRIER wait {};
    wait.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    wait.UAV.pResource = target;
    list->ResourceBarrier(1, &wait);
}
