#include "pch.h"
#include "DlssNr_Fill_Dx12.h"
#include <dlssnr/DlssNr_GpuTrace.h>
#include "DlssNr_Effects.h"
#include "DlssNr_Barriers.h"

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
Texture2D<float4> Known : register(t13);
RWTexture2D<int> Counts : register(u2);
Texture2D<float4> Surface : register(t14); // which surface each block of Low is for: distance, light, two of colour
RWTexture2D<float4> OutSurface : register(u3);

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

// What the model does to a colour, wherever it is: 16 lights by 16 by 16 hues, laid out as 256 x 16. A hand that comes out from
// behind a strap has no edit yet, and that of the grass around makes it glow; but the arm was there a moment ago.
float3 Cell(float3 c, float eps)
{
    c = max(c, 0.0) + eps;
    float3 v = float3((log2(Luma(c) / eps) + 0.5) / 12.0, (log2(c.r / c.g) + 1.0) / 3.5, (log2(c.b / c.g) + 2.5) / 3.5);
    return clamp(v * 16.0 - 0.5, 0.0, 14.999);
}
float2 Tint(int2 p)
{
    float3 c = max(Original.Load(int3(clamp(p, 0, int2(Target) - 1), 0)).rgb, 0.0) + Eps();
    return log2(c.rb / c.g);
}
// The model has just answered (Edit: that answer): one pixel per block is counted. Seven sheets, one above the other.
[numthreads(8, 8, 1)]
void Count(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Quarter)) return;
    int2 p = min(int2(id.xy) * 4 + 1, int2(Target) - 1);
    float4 e = Edit.Load(int3(p, 0));
    if (e.a < 0.5) return;
    e = clamp(e, -4.0, 4.0);
    int3 c = int3(Cell(Original.Load(int3(p, 0)).rgb, Eps()) + 0.5);
    int2 at = int2(c.x + c.z * 16, c.y);
    int old;
    for (int k = 0; k < 3; ++k)
    {
        InterlockedAdd(Counts[at + int2(0, 16 * k)], int(round(e[k] * 256.0)), old);
        InterlockedAdd(Counts[at + int2(0, 16 * k + 64)], int(round(e[k] * e[k] * 64.0)), old);
    }
    InterlockedAdd(Counts[at + int2(0, 48)], 256, old);
}
// Added to what was known, which fades. Known: the sums so far. Two sheets: edits and how many, then their squares.
[numthreads(8, 8, 1)]
void Settle(uint3 id : SV_DispatchThreadID)
{
    int2 at = int2(id.xy);
    if (at.x >= 256 || at.y >= 32) return;
    int2 c = int2(at.x, at.y & 15);
    float4 now;
    if (at.y < 16)
        now = float4(Counts[c], Counts[c + int2(0, 16)], Counts[c + int2(0, 32)], Counts[c + int2(0, 48)]) / 256.0;
    else
        now = float4(float3(Counts[c + int2(0, 64)], Counts[c + int2(0, 80)], Counts[c + int2(0, 96)]) / 64.0, 0.0);
    Out[at] = Known.Load(int3(at, 0)) * 0.7 + now / (float(Quarter.x) * float(Quarter.y));
}
// Known: the sums. Each cell with some of its neighbours: the edit, and how far it is to be believed. Counts back to zero.
[numthreads(8, 8, 1)]
void Sum(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 256 || id.y >= 112) return;
    Counts[id.xy] = 0;
    if (id.y >= 16) return;
    int3 c = int3(id.x & 15, id.y, id.x >> 4);
    float4 sum = 0.0;
    float3 squares = 0.0;
    for (int k = 0; k < 27; ++k)
    {
        int3 o = int3(k % 3, (k / 3) % 3, k / 9) - 1;
        int3 n = c + o;
        if (any(n < 0) || any(n > 15)) continue;
        float w = (o.x == 0 ? 1.0 : 0.25) * (o.y == 0 ? 1.0 : 0.25) * (o.z == 0 ? 1.0 : 0.25) / 3.375;
        int2 at = int2(n.x + n.z * 16, n.y);
        sum += Known.Load(int3(at, 0)) * w;
        squares += Known.Load(int3(at + int2(0, 16), 0)).rgb * w;
    }
    float3 mean = sum.rgb / max(sum.a, 0.0000001);
    float3 spread = sqrt(max(squares / max(sum.a, 0.0000001) - mean * mean, 0.0));
    // A colour not seen lately: what is done to that light, whatever its colour. Hardly believed, but better than nothing.
    if (sum.a * 8000.0 < 1.0)
    {
        float4 light = 0.0;
        for (int m = 0; m < 256; ++m)
        {
            float4 e = Known.Load(int3(c.x + (m & 15) * 16, m >> 4, 0));
            light += e;
            if (c.x > 0) light += Known.Load(int3(c.x - 1 + (m & 15) * 16, m >> 4, 0)) * 0.3;
            if (c.x < 15) light += Known.Load(int3(c.x + 1 + (m & 15) * 16, m >> 4, 0)) * 0.3;
        }
        if (light.a > 0.0000001) mean = lerp(light.rgb / light.a, mean, saturate(sum.a * 8000.0));
    }
    float sure = saturate(sum.a * 8000.0) * saturate((0.75 - max(max(spread.r, spread.g), spread.b)) / 0.15);
    Out[id.xy] = float4(mean, max(sure, 0.02));
}
float4 Recall(float3 colour)
{
    float3 v = Cell(colour, Eps());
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
    return float4(sum.rgb / max(sum.a, 0.0001), sum.a);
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
    float2 surface = 0.0, tint = 0.0;
    float3 colour = 0.0;
    float holes = 0.0;
    bool uncovered = false;
    int k;
    for (k = 0; k < 4; ++k)
    {
        int2 p = here * 4 + int2((k & 1) * 2, (k >> 1) * 2) + 1;
        float h = Hole(p);
        if (h <= 0.0) continue;
        tint += Tint(p) * h;
        colour += max(Original.Load(int3(min(p, int2(Target) - 1), 0)).rgb, 0.0) * h;
        float2 g = Guide.Load(int3(clamp(p, 0, int2(Target) - 1), 0)).xy;
        surface += float2(log2(max(g.x, 0.0000001)), g.y) * h;
        holes += h;
        if (HasMeta > 0.5 && Meta.Load(int3(clamp(p, 0, int2(Target) - 1), 0)).x < -0.5) uncovered = true;
    }
    if (holes <= 0.0)
    {
        Out[id.xy] = 0.0;
        Out1[id.xy] = 0.0;
        OutSurface[id.xy] = 0.0;
        return;
    }
    surface /= holes;
    tint /= holes;
    OutSurface[id.xy] = float4(surface, tint);
    float2 move = Moved(here);

    // Three sums: the same surface; one like it, at another distance; anything that does not stand in front.
    float3 hue0 = 0.0, hue1 = 0.0;
    float all = 0.0, alike = 0.0;
    float4 same = 0.0, like = 0.0, any3 = 0.0;
    float3 same1 = 0.0, like1 = 0.0, any1 = 0.0;
    float r = 1.0;
    // Far from anything only a fast turn leaves such a wide strip: there it goes on, across the screen if it must.
    [loop] for (int ring = 0; ring < 12; ++ring)
    {
        if (ring > 7 && any3.a > 0.03) break;
        // Everything of a ring is asked for at once. One place after the other, each reading waited for the one before: over a
        // thousand in a row for a single block, with the whole card waiting for it.
        int2 spot[16];
        float4 edits[16];
        float3 places[16];
        float2 hues[16], moves[16];
        float3 ahead[16];
        bool there[16];
        [unroll] for (k = 0; k < 16; ++k)
        {
            float angle = (k + 0.5 * (ring & 1)) * 0.39269908;
            int2 t = here + int2(round(float2(cos(angle), sin(angle)) * r));
            there[k] = !(any(t < 0) || any(t >= int2(Quarter)));
            spot[k] = clamp(t, 0, int2(Quarter) - 1);
            edits[k] = Level.Load(int3(spot[k], 0));
            places[k] = float3(LevelGuide.Load(int3(spot[k], 0)).xy, Map.Load(int3(clamp(int2((spot[k] + 0.5) / float2(Quarter) * MapSize), 0, int2(MapSize) - 1), 0)).w);
            hues[k] = Tint(spot[k] * 4 + 1);
            moves[k] = 0.0;
            ahead[k] = 0.0;
        }
        [branch] if (uncovered)
        {
            [unroll] for (k = 0; k < 16; ++k)
                moves[k] = Moved(spot[k]);
        }
        [branch] if (HasAhead > 0.5)
        {
            [unroll] for (k = 0; k < 16; ++k)
                ahead[k] = Fresh.Load(int3(spot[k], 0)).rgb;
        }
        [loop] for (k = 0; k < 16; ++k)
        {
            float4 e = edits[k];
            if (!there[k] || e.a < 0.25 || (HasMap > 0.5 && places[k].z < 0.5)) continue; // z: Left
            float2 g = places[k].xy - surface;
            if (g.x < -0.5) continue;
            // What has just left this spot is as far away as the ground at its feet. It moves; the ground does not.
            if (uncovered && length(moves[k] - move) > 0.7 + 0.5 * length(move)) continue;
            float2 hue = hues[k];
            if (ring < 5)
            {
                float kw = e.a * (ring < 2 ? 1.0 : 0.6);
                if (ring < 2) hue0 += float3(hue, 1.0) * kw;
)"
    R"(
                hue1 += float3(hue, 1.0) * kw;
            }
            hue -= tint;
            // Lit alike, and of the same colour: an arm is given an arm's, not that of the grass beside it.
            float w = e.a / r;
            float light = exp(-g.y * g.y * 3.0 - dot(hue, hue) * 2.5);
            float3 e1 = ahead[k];
            all += w;
            alike += w * light;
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
    // From 1 to 2: how foreign its colour is to what is known around, near and a little further.
    // Lit as nothing around is: what a dark corner was given would make it glow.
    float lonely = 1.0 - smoothstep(0.02, 0.10, alike / max(all, 0.0001));
    // With nothing near to tell by, a colour of its own will do: a grey says nothing.
    float foreign = max(abs(tint.x), abs(tint.y));
    if (hue0.z > 0.5) { float2 d = abs(hue0.xy / hue0.z - tint); foreign = max(d.x, d.y); }
    if (hue1.z > 0.5) { float2 d = abs(hue1.xy / hue1.z - tint); foreign = min(foreign, max(d.x, d.y)); }
    float strange = any3.a > 0.0 ? max(saturate((foreign - 0.5) * 2.5), lonely) : 1.0;
    if (strange > 0.0 && HasAhead < 0.5)
    {
        float4 r = Recall(colour / holes);
        fill = any3.a > 0.0 ? lerp(fill, r.rgb, strange * r.a) : r.rgb;
    }
    Out[id.xy] = float4(fill, any3.a > 0.0 || HasAhead < 0.5 ? 1.0 + strange : 0.0);
    Out1[id.xy] = float4(fill1, 0.0);
}

// Where much is unknown each block finds something else around it, and the picture was a mosaic. So a block goes with those of
// the same surface next to it.
[numthreads(8, 8, 1)]
void Even(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Quarter)) return;
    int2 here = int2(id.xy);
    float4 own = Low.Load(int3(here, 0));
    float4 mine = Surface.Load(int3(here, 0));
    if (own.a <= 0.0)
    {
        Out[id.xy] = own;
        return;
    }
    float4 sum = 0.0;
    float total = 0.0;
    [loop] for (int y = -4; y <= 4; ++y)
        [loop] for (int x = -4; x <= 4; ++x)
        {
            int2 q = here + int2(x, y);
            if (any(q < 0) || any(q >= int2(Quarter))) continue;
            float4 c = Low.Load(int3(q, 0));
            if (c.a <= 0.0) continue;
            float4 d = Surface.Load(int3(q, 0)) - mine;
            float w = exp(-(x * x + y * y) * 0.08 - d.x * d.x * 16.0 - d.y * d.y * 3.0 - dot(d.zw, d.zw) * 6.0);
            sum += c * w;
            total += w;
        }
    sum /= max(total, 0.0001);
    Out[id.xy] = lerp(own, sum, saturate((sum.a - 1.0) * 2.5));
}

// Hair and leaves: the game's distances have holes there, others on every frame, and a pixel that falls into one is given the
// edit of the scenery behind. So where near and far are mixed, the edit is that of the pixels around that look alike.
// The distances of the group's pixels and three around them, read once for all: and where they are all alike, which is most
// of the picture, there is nothing to mend.
groupshared float sFar[196];
groupshared uint sLeast;
groupshared uint sMost;

float4 Mended(int2 p, int2 at, float4 edit)
{
    if (asfloat(sMost) <= asfloat(sLeast) * 1.5) return edit;
    float2 mine = float2(sFar[(at.y + 3) * 14 + at.x + 3], 0.0);
    // Around a clean edge near and far change places twice on a ring; among hair more often, or a pixel stands alone.
    float turns = 0.0;
    [loop] for (int ring = 0; ring < 2; ++ring)
    {
        float alone = 0.0, last = 0.0;
        [loop] for (int k = 0; k < 9; ++k)
        {
            float angle = (k & 7) * 0.78539816;
            int2 o = int2(round(float2(cos(angle), sin(angle)) * (ring == 0 ? 1.3 : 2.8)));
            float g = sFar[(at.y + o.y + 3) * 14 + at.x + o.x + 3];
            if (k > 0 && max(g, last) > min(g, last) * 1.5) turns += 1.0;
            if (k > 0 && max(g, mine.x) > min(g, mine.x) * 1.5) alone += 1.0;
            last = g;
        }
        if (alone > 5.5) turns += 4.0;
    }
    float much = smoothstep(3.0, 5.0, turns);
    if (much <= 0.0) return edit;
    mine.y = Guide.Load(int3(p, 0)).y;
    float4 sum = edit * 0.5;
    float total = 0.5;
    [loop] for (int k = 0; k < 49; ++k)
    {
        int2 o = int2((uint) k % 7, (uint) k / 7) - 3;
        int2 q = p + o;
        if (k == 24 || any(q < 0) || any(q >= int2(Target))) continue;
        float d = Guide.Load(int3(q, 0)).y - mine.y;
        // One without an edit has nothing to give: it would take away what this pixel has just been filled with.
        float4 e = Edit.Load(int3(q, 0));
        float w = exp(-dot(o, o) * 0.12 - d * d * 2.0) * saturate(e.a * 4.0);
        sum += e * w;
        total += w;
    }
    return lerp(edit, sum / total, much);
}

// The edit with its holes filled. A lone pixel among good ones is left to the cache, which knows its region.
[numthreads(8, 8, 1)]
void Lay(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    if (index == 0)
    {
        sLeast = 0x7f7fffff;
        sMost = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    float least = 3.4e38, most = 0.0;
    [loop] for (uint k = index; k < 196; k += 64)
    {
        int2 p = int2(group.xy * 8) + int2(k % 14, k / 14) - 3;
        float away4 = max(Guide.Load(int3(clamp(p, 0, int2(Target) - 1), 0)).x, 0.0);
        sFar[k] = away4;
        least = min(least, away4);
        most = max(most, away4);
    }
    InterlockedMin(sLeast, asuint(least));
    InterlockedMax(sMost, asuint(most));
    GroupMemoryBarrierWithGroupSync();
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
        float good = 0.0, foreign = 0.0;
        // Beside somebody a block is half hair, half wall: a pixel takes from those around that are for what it shows itself.
        float2 g = Guide.Load(int3(id.xy, 0)).xy;
        float4 mine = float4(log2(max(g.x, 0.0000001)), g.y, Tint(int2(id.xy)));
        for (int k = 0; k < 9; ++k)
        {
            int2 o = int2((uint) k % 3, (uint) k / 3) - 1;
            int2 q = int2(id.xy >> 2) + o;
            if (any(q < 0) || any(q >= int2(Quarter))) continue;
            float2 away = abs(float2(q) - at);
            float w = max(1.5 - away.x, 0.0) * max(1.5 - away.y, 0.0);
            float4 c = Low.Load(int3(q, 0));
            if (c.a > 0.0)
            {
                float4 d = Surface.Load(int3(q, 0)) - mine;
                w *= 0.01 + exp(-min(d.x * d.x * 4.0, 4.0) - d.y * d.y * 2.0 - dot(d.zw, d.zw) * 3.0);
            }
            foreign += max(c.a - 1.0, 0.0) * w;
            c.a = min(c.a, 1.0);
            low += float4(c.rgb * c.a, c.a) * w;
            if (HasAhead > 0.5) around += Around.Load(int3(q, 0)).rgb * c.a * w;
        }
        for (int n = 0; n < 4; ++n)
        {
            int2 o = int2(n & 1, n >> 1);
            good += Level.Load(int3(clamp(t + o, 0, int2(Quarter) - 1), 0)).a * (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);
        }
        if (HasAhead > 0.5)
        {
            // One pass is not the whole answer: what the others change around here is added. And right beside somebody
            // it often leaves a light rim, so its level may be above that of the surroundings by a little only.
            float eps = Eps();
            float3 fresh = AheadEdit(int2(id.xy), eps);
            if (low.a > 0.0001)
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
            if (!uncovered) hole = max(hole * (1.0 - smoothstep(0.35, 0.75, good)), hole * saturate(low.a * 4.0));
            if (low.a > 0.0001)
            {
                float3 fill = low.rgb / low.a;
                foreign /= low.a;
                if (foreign > 0.0)
                {
                    float4 r = Recall(Original.Load(int3(id.xy, 0)).rgb);
                    float3 d = abs(r.rgb - fill);
                    fill = lerp(fill, r.rgb, foreign * r.a * saturate((max(max(d.r, d.g), d.b) - 0.2) * 3.0));
                }
                edit = lerp(edit, float4(fill, 1.0), hole);
            }
        }
    }
    Out[id.xy] = Mended(int2(id.xy), int2(thread.xy), edit);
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
    DlssNrEffects::barriers.Add(list, r, from, to);
}

DlssNrFill_Dx12::~DlssNrFill_Dx12()
{
    IUnknown* all[] = { _root, _pso[0], _pso[1], _pso[2], _pso[3], _pso[4], _pso[5], _pso[6], _heap };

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

    const char* entries[kShaders] = { "Gather", "Lay", "Mean", "Count", "Settle", "Sum", "Even" };

    for (int i = 0; i < kShaders; ++i)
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
                               ID3D12Resource* out1, unsigned int width, unsigned int height, ID3D12Resource* counts,
                               ID3D12Resource* surface)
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

    ID3D12Resource* const written[kOutputs] = { out, out1, counts, surface };

    for (UINT i = 0; i < kOutputs; ++i)
    {
        ID3D12Resource* const r = written[i];
        D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
        u.Format = r != nullptr ? r->GetDesc().Format : i == 2 ? DXGI_FORMAT_R32_SINT : DXGI_FORMAT_R16G16B16A16_FLOAT;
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
    DlssNrEffects::barriers.Flush(list);
    const DlssNrEffects::Timed step_(list, DlssNrEffects::Step_Fill, shader);
    list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
}

static void FillWait(ID3D12GraphicsCommandList* list, ID3D12Resource* r)
{
    DlssNrEffects::barriers.Wait(list, r);
}

void DlssNrFill_Dx12::Learn(ID3D12GraphicsCommandList* list, ID3D12Resource* answer, ID3D12Resource* original,
                            ID3D12Resource* exposure, float white, float exposurePreMul, const Hues& hues,
                            unsigned int width, unsigned int height)
{
    Constants c {};
    c.target[0] = width, c.target[1] = height;
    c.quarter[0] = (width + 3) / 4, c.quarter[1] = (height + 3) / 4;
    c.white = white;
    c.exposurePreMul = exposure != nullptr ? exposurePreMul : 0.0f;

    ID3D12Resource* s[kInputs] = {};
    s[0] = answer, s[9] = original, s[10] = c.exposurePreMul > 0.0f ? exposure : nullptr;

    FillBarrier(list, answer, kFillRest, kFillRead);
    Dispatch(list, 3, c, s, nullptr, nullptr, c.quarter[0], c.quarter[1], hues.counts);
    FillBarrier(list, answer, kFillRead, kFillRest);
    FillWait(list, hues.counts);

    s[0] = nullptr, s[9] = nullptr;
    s[13] = hues.before;
    FillBarrier(list, hues.before, kFillRest, kFillRead);
    Dispatch(list, 4, c, s, hues.after, nullptr, kHueWidth, 2 * kHueHeight, hues.counts);
    FillBarrier(list, hues.before, kFillRead, kFillRest);
    FillWait(list, hues.counts);

    s[13] = hues.after;
    FillBarrier(list, hues.after, kFillRest, kFillRead);
    Dispatch(list, 5, c, s, hues.known, nullptr, kHueWidth, 7 * kHueHeight, hues.counts);
    FillBarrier(list, hues.after, kFillRead, kFillRest);
    FillWait(list, hues.counts);
}

void DlssNrFill_Dx12::Run(ID3D12GraphicsCommandList* list, const Inputs& in, ID3D12Resource* low, ID3D12Resource* surface,
                          ID3D12Resource* even,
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

    // The game's picture is always there: what is laid somewhere depends on the colour there.
    ID3D12Resource* original = in.original;
    ID3D12Resource* const reads[] = { in.edit, in.guide, in.meta, in.level, in.levelGuide, original, in.known };

    // The dispatches before wrote these, one of them (the age) twice: the change of state waits for all of it.
    for (ID3D12Resource* r : reads)
        FillBarrier(list, r, kFillRest, kFillRead);

    ID3D12Resource* s[kInputs] = { in.edit,   in.guide, in.meta,                     in.map,   in.level,
                                   in.levelGuide, in.motion, nullptr, ahead ? in.ahead : nullptr, original,
                                   in.exposure, nullptr, nullptr, in.known, nullptr };

    if (ahead)
    {
        Dispatch(list, 2, c, s, fresh[0], nullptr, c.quarter[0], c.quarter[1]);
        FillBarrier(list, fresh[0], kFillRest, kFillRead);
        s[11] = fresh[0];
    }

    Dispatch(list, 0, c, s, low, ahead ? fresh[1] : nullptr, c.quarter[0], c.quarter[1], nullptr, surface);
    FillBarrier(list, low, kFillRest, kFillRead);
    FillBarrier(list, surface, kFillRest, kFillRead);
    s[7] = low;
    s[14] = surface;
    Dispatch(list, 6, c, s, even, nullptr, c.quarter[0], c.quarter[1]);
    FillBarrier(list, even, kFillRest, kFillRead);
    s[7] = even;

    if (ahead)
    {
        FillBarrier(list, fresh[1], kFillRest, kFillRead);
        s[12] = fresh[1];
    }

    Dispatch(list, 1, c, s, out, nullptr, width, height);
    FillBarrier(list, low, kFillRead, kFillRest);
    FillBarrier(list, surface, kFillRead, kFillRest);
    FillBarrier(list, even, kFillRead, kFillRest);

    if (ahead)
    {
        FillBarrier(list, fresh[0], kFillRead, kFillRest);
        FillBarrier(list, fresh[1], kFillRead, kFillRest);
    }

    for (ID3D12Resource* r : reads)
        FillBarrier(list, r, kFillRead, kFillRest);
}
