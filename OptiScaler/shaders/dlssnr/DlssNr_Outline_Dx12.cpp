#include "pch.h"
#include "DlssNr_Outline_Dx12.h"
#include <algorithm>
#include <cmath>
#include <string>
#include "DlssNr_Effects.h"

// What both effects share, then each of them.
static const char* kOutlineHlsl = R"(
// interface 3
#if defined(CELLS) || defined(LEARN) || defined(SMOOTH)
#define GRID
#endif
cbuffer C : register(b0)
{
    float2 Guide; uint2 Target;
    float Strength; float DepthInverted; float Show; float Detect;
    float2 MotionSize; float2 MvToPx;
    float Given;                                    // 1 when there is a Shown
    float EdgeWidth; float Reach; float EdgeDetail; // 1 each: as tuned
    float CellSize;                                 // pixels of a cell of the grid
};
Texture2D<float4> Edited : register(t0);
Texture2D<float4> Original : register(t1);
Texture2D<float4> Depth : register(t2);
Texture2D<float4> Motion : register(t3);
Texture2D<float4> Shown : register(t11);           // what this pass was given: the answer of the one before. For trying things
cbuffer T : register(b1) { float4 Test; }           // the menu's test sliders, 0 to 1 each. For trying things
#ifndef GRID
RWTexture2D<float4> Out : register(u0);
#endif

static const float kDark = 0.004;
// How close something must be for its rim to count, against how close things are in this picture. 1 would be people only.
static const float kClose = 0.05;
float Light(float3 colour) { return log2(dot(colour, float3(0.2126, 0.7152, 0.0722))); }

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
static float2 g_own = 0.0; // how the surface itself moved: Beside fills it in

float Expected(float here, float2 offset) { return max(here + dot(g_slope, offset), here * 0.4); }

// Whether what is seen at an offset stands in front of the surface here. A step counts for less when that thing moves
// and the surface does not follow, more than their distances explain: that is somebody walking, down to the feet.
bool InFront(float2 p, float here, float2 offset, float there)
{
    // One branch around the reading: written with returns, the compiler read the motion every time.
    bool front = there > here * 1.6 + 0.00001;
    float nearer = there / max(Expected(here, offset), 0.0000001) - 1.0;
    bool asks = !front && Detect > 0.0;
    if (asks && nearer > 0.8 * exp2(-3.1 * Detect)) front = true;
    asks = asks && !front && MotionSize.x >= 1.0 && nearer >= 0.15 * exp2(-2.6 * Detect);
    [branch] if (asks)
        front = length(Moved(p + offset) - g_own) > 0.7 + 1.5 * nearer * length(g_own);
    return front;
}

// Down at the feet there is no step in distance left. Whether the motion breaks off on the way to a spot no farther than
// this surface: on one that only turns or bends it is halfway there at half the way.
bool BreaksOff(float2 p, float here, float2 offset, float there)
{
    bool breaks = false;
    [branch] if (Detect > 0.0 && MotionSize.x >= 1.0 && !(there < Expected(here, offset) * 0.97))
    {
        float2 apart = Moved(p + offset) - g_own;
        float gap = length(apart);
        [branch] if (gap > 0.7)
            breaks = length(Moved(p + offset * 0.5) - g_own - apart * 0.5) > 0.35 * gap;
    }
    return breaks;
}

// Whether what is seen at an offset is somebody in front, told by its distance or only by its motion.
bool Before(float2 p, float here, float2 offset)
{
    float there = Near(p + offset);
    bool before = InFront(p, here, offset, there);
    [branch] if (!before)
        before = BreaksOff(p, here, offset, there);
    return before;
}

// How close things are in this picture: the mean of 1 / distance over an 8 x 8 grid of it. Every thread of a group
// reads one spot of the grid, so it costs one read a pixel. The sky counts for nothing and a hand or a weapon at
// the lens for little, and being a ratio it needs no knowledge of the game's near plane or units.
#ifdef KEEP
static float g_near[64];
static float g_typical;
#else
groupshared float g_near[64];
groupshared float g_typical;
#endif

// Its mean, once for the group: by its first thread, between two barriers.
void Typical(uint index)
{
    if (index != 0) return;
    float sum = 0.0;
    for (int g = 0; g < 64; ++g)
        sum += g_near[g];
    g_typical = sum / 64.0;
}

// How much a spot is beside something much nearer, within R of it. Also which way is away from that thing, how close it is,
// and how far off, as a part of R (1: not met on the way there).
float Beside(float2 p, float here, float R, out float2 away, out float closest, out float far)
{
    away = 0.0;
    closest = 0.0;
    far = 1.0;
    float typical = g_typical;
    g_own = 0.0;
    [branch] if (Detect > 0.0 && MotionSize.x >= 1.0)
        g_own = Moved(p);

    // What part of a ring around this spot is covered by something much nearer. Beside a large object it is up
    // to half; beside a branch, only the few directions that cross it.
    float covered = 0.0;
    float2 toward = 0.0;
    float ring[16];
    int i;
    [unroll] for (i = 0; i < 16; ++i)
    {
        float angle = (i + 0.5) * 0.39269908;
        float2 q = p + float2(cos(angle), sin(angle)) * R;
        float n = Near(q); // all sixteen asked for at once
        ring[i] = Inside(q) ? n : 0.0;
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
        else
        {
            bool breaks = false;
            [branch] if (there > 0.0)
                breaks = BreaksOff(p, here, dir * R, there);
            if (breaks) broken += float4(dir, max(there - broken.z, 0.0), 1.0 / 16.0);
        }
    }
    // Seen from the ground a foot covers less than half of the ring; seen from the foot, the ground covers most of it.
    if (broken.w + covered < 0.6)
    {
        toward += broken.xy;
        closest = max(closest, broken.z);
        covered += broken.w;
    }
    // Only beside what stands close for this picture: far trees against the fog have no rim worth the work.
    float mask = smoothstep(0.25, 0.37, covered) * smoothstep(0.7, 1.1, closest / max(typical * kClose, 0.000001));

    // A thin thing crosses the ring in one or two places only, like a branch: a bow, a barrel, a strand of hair. Its
    // rim counts when it is as close as a character is, and a second ring inside the first finds it all along.
    [branch] if (mask < 1.0)
    {
        float thin = covered * 16.0;
        int k;
        [unroll] for (k = 0; k < 16; ++k)
        {
            float angle = k * 0.39269908;
            float2 q = p + float2(cos(angle), sin(angle)) * R * 0.45;
            float n = Near(q);
            ring[k] = Inside(q) ? n : 0.0;
        }
        for (k = 0; k < 16; ++k)
        {
            float angle = k * 0.39269908;
            float2 dir = float2(cos(angle), sin(angle));
            float there = ring[k];
            if (InFront(p, here, dir * R * 0.45, there))
            {
                closest = max(closest, there);
                thin += 1.0;
                toward += dir * 0.45;
            }
        }
        mask = max(mask, smoothstep(0.4, 2.0, thin) * smoothstep(1.3, 1.8, closest / max(typical * kClose, 0.000001)));
    }
    if (mask <= 0.0 || dot(toward, toward) < 0.01) return 0.0;

    away = -normalize(toward);

    for (int m = 1; m <= 8 && far == 1.0; ++m)
    {
        float2 q = -away * (R * 0.125 * m);
        bool before = false;
        [branch] if (Inside(p + q))
            before = Before(p, here, q);
        if (before) far = 0.125 * m;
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
    Typical(index);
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

static const char* kLearnHlsl = R"(
// The rim is a light the pass adds beside something near, and the game's own picture (Original) has none. So how much of the
// answer (Edited) is too much can be told, once it is known what the pass does to this scenery where no rim reaches. That is
// learned on a grid of 135 rows: light, contrast, colour and fine detail.
// What a cell teaches others, in one reading: its colour shown and how that shifts, how its light varies (shown, shown with
// answered, answered), and how far it is from any rim.
uint Pack10(float3 v, float most)
{
    uint3 q = uint3(round(saturate(v / most * 0.5 + 0.5) * 1022.0));
    return q.x | (q.y << 10) | (q.z << 20);
}
float3 Unpack10(uint v, float most) { return (float3(v & 1023, (v >> 10) & 1023, (v >> 20) & 1023) / 1022.0 * 2.0 - 1.0) * most; }

#ifdef CELLS
RWTexture2D<float4> Cell0 : register(u0); // share of the cell that counts, light shown, light answered, 1 / distance
RWTexture2D<uint4> Cell1 : register(u1); // packed, for Learn: see Pack
RWTexture2D<float4> Cell2 : register(u2); // colour shift; nearest thing in the cell
RWTexture2D<float4> Cell3 : register(u3); // colour shown; how close things are in the whole picture
groupshared float4 g_cell[64];
groupshared float3 g_tint[64];
groupshared float3 g_hue[64];

// Every other pixel of the cell, like the dark fields of a board.
[numthreads(4, 8, 1)]
void Cells(uint3 group : SV_GroupID, uint3 id : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    float2 at = float2(id.x * 2 + (id.y & 1), id.y) + 0.5;
    float2 p = min((group.xy + at / 8.0) * CellSize, Target - 0.5);
    float3 a = max(Original.Load(int3(p, 0)).rgb, 0.0) + kDark, b = max(Edited.Load(int3(p, 0)).rgb, 0.0) + kDark;
    float la = Light(a), lb = Light(b);
    a = log2(a);
    b = log2(b);
    // A pixel or two beside something close is neither it nor what is behind it.
    float s = 3.0 * Target.y / 1080.0;
    float beside = max(max(Near(p + float2(s, 0)), Near(p - float2(s, 0))), max(Near(p + float2(0, s)), Near(p - float2(0, s))));
    g_cell[index] = float4(la, lb, Near(p), beside);
    g_tint[index] = (b - lb) - (a - la);
    g_hue[index] = a - la;
    g_near[index] = Near(at / 8.0 * Target);
    GroupMemoryBarrierWithGroupSync();
    if (index != 0) return;

    float nearest = 0.0, farthest = 1e9, typical = 0.0;
    int i;
    for (i = 0; i < 32; ++i)
    {
        nearest = max(nearest, g_cell[i].z);
        farthest = min(farthest, g_cell[i].z);
        typical += g_near[i] / 32.0;
    }
    // Something close and what is behind it, in one cell: only what is behind it counts.
    float split = nearest > farthest * 1.6 + 0.00001 && nearest > typical * 0.7 * kClose ? nearest / 1.6 : 1e9;

    float n = 0.0, level = 0.0;
    float2 mean = 0.0;
    float3 square = 0.0, tint = 0.0, hue = 0.0;
    for (i = 0; i < 32; ++i)
    {
        float4 c = g_cell[i];
        if (max(c.z, c.w) > split) continue;
        n += 1.0;
        level += c.z;
        mean += c.xy;
        square += float3(c.x * c.x, c.x * c.y, c.y * c.y);
        tint += g_tint[i];
        hue += g_hue[i];
    }
    float k = 1.0 / max(n, 1.0);
    level *= k;

    // How far a rim is from here. It reaches some 40 pixels; where nothing is that far from everybody, what is nearly does.
    float clear = 1.0;
    float2 middle = (group.xy + 0.5) * CellSize;
    [loop] for (i = 0; i < 32; ++i)
    {
        float angle = (i + 0.5) * 0.39269908;
        float2 q = middle + float2(cos(angle), sin(angle)) * (i < 16 ? (i & 1 ? 21.0 : 12.0) : (i & 1 ? 43.0 : 32.0)) * (Target.y / 1080.0);
        if (!Inside(q)) continue;
        float there = Near(q);
        if (there > level * 1.6 + 0.00001 && there > typical * 0.7 * kClose) clear = min(clear, i < 16 ? 0.0 : 0.02);
    }
    if (split < 1e8) clear = 0.0;
    Cell0[group.xy] = float4(n / 32.0, mean * k, level);
    mean *= k;
    square = square * k - float3(mean.x * mean.x, mean.x * mean.y, mean.y * mean.y);
    Cell1[group.xy] = uint4(Pack10(hue * k, 4.0) | ((clear > 0.5 ? 2u : clear > 0.0 ? 1u : 0u) << 30), Pack10(tint * k, 4.0),
                            f32tof16(max(square.x, 0.0)) | (f32tof16(square.y) << 16), f32tof16(max(square.z, 0.0)));
    Cell2[group.xy] = float4(tint * k, nearest);
    Cell3[group.xy] = float4(hue * k, typical);
}
#endif
#ifdef LEARN
groupshared float g_close[576]; // the closest thing of each cell of the group and eight around it
Texture2D<float4> Cell0 : register(t4);
Texture2D<uint4> Cell1 : register(t5);
Texture2D<float4> Cell2 : register(t6);
Texture2D<float4> Cell3 : register(t7);
RWTexture2D<float4> Learned0 : register(u0); // fine detail: how much more, how sure that is, how strong it is as shown; how close a rim is
RWTexture2D<float4> Learned1 : register(u1); // the light and the colour here above what was learned
RWTexture2D<float4> Learned2 : register(u2); // cells to the nearest thing in front, how much it counts, 1 / distance, 1 where anything was learned

[numthreads(8, 8, 1)]
void Learn(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex, uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID)
{
    int2 grid = int2(ceil(Target / CellSize));
    g_near[index] = Near((thread.xy + 0.5) / 8.0 * Target);
    [unroll] for (uint n = 0; n < 9; ++n)
    {
        uint m = index + n * 64;
        int2 c = (int2) group.xy * 8 - 8 + int2(m % 24, m / 24);
        g_close[m] = any(c < 0) || any(c >= grid) ? 0.0 : Cell2.Load(int3(c, 0)).w;
    }
    GroupMemoryBarrierWithGroupSync();
    float typical = 0.0;
    for (int g = 0; g < 64; ++g)
        typical += g_near[g] / 64.0;

    if (any((int2) id.xy >= grid)) return;
    float4 mine = Cell0.Load(int3(id.xy, 0));
    float3 hue = Cell3.Load(int3(id.xy, 0)).rgb;
    float level = mine.w;

    // How close the nearest thing standing in front is. The rim is gone within some 60 pixels of it.
    float rim = 0.0, near_ = 99.0;
    int x, y;
    [loop] for (y = -8; y <= 8; ++y)
        [loop] for (x = -8; x <= 8; ++x)
        {
            float apart = length(float2(x, y));
            if (apart > 8.0 || (apart > 2.0 && ((x + y) & 1) != 0)) continue;
            float there = g_close[((int) thread.y + 8 + y) * 24 + (int) thread.x + 8 + x];
            if (there > level * 1.6 + 0.00001 && there > typical * 0.7 * kClose) near_ = min(near_, apart);
            if (there > level * 1.6 + 0.00001)
                rim = max(rim, (1.0 - smoothstep(3.0, 7.5, apart / max(Reach, 0.1))) * smoothstep(0.7, 1.1, there / max(typical * kClose, 0.000001)));
        }
    // Beside legs only the motion tells who stands in front, so it is learned everywhere the ground is close.
    if (rim <= 0.0 && level < typical * 0.5)
    {
        Learned0[id.xy] = 0.0;
        Learned1[id.xy] = 0.0;
        Learned2[id.xy] = 0.0;
        return;
    }

    float sum = 0.0;
    float2 mean = 0.0;
    float3 square = 0.0, tint = 0.0;
    float2 fine = 0.0;
    [loop] for (y = -12; y <= 12; y += 2)
        [loop] for (x = -12 + ((y >> 1) & 1); x <= 13; x += 2)
        {
            int2 c = (int2) id.xy + int2(x, y);
            float d2 = dot(float2(x, y), float2(x, y));
            if (d2 > 170.0 || any(c < 0) || any(c >= grid)) continue;
            uint4 s = Cell1.Load(int3(c, 0));
            uint clear = s.x >> 30;
            if (clear == 0) continue;
            float4 m = Cell0.Load(int3(c, 0));
            if (m.w > level * 1.6 + 0.00001) continue;
            // Only what looks alike teaches: the pass treats moss and stone in ways of their own.
            float3 other = Unpack10(s.x, 4.0) - hue;
            float light = m.y - mine.y;
            float w = exp(-d2 / 60.0) * m.x * (clear > 1 ? 1.0 : 0.02) * (exp(-dot(other, other) * 60.0 - light * light * 6.0) + 0.003);
            sum += w;
            mean += m.yz * w;
            float3 varies = f16tof32(uint3(s.z & 0xffff, s.z >> 16, s.w));
            square += (varies + float3(m.y * m.y, m.y * m.z, m.z * m.z)) * w;
            fine += varies.xz * w;
            tint += Unpack10(s.y, 4.0) * w;
        }
    float k = 1.0 / max(sum, 0.000001);
    mean *= k;
    square *= k;
    fine *= k;
    float slope = clamp((square.y - mean.x * mean.y + 0.05) / (square.x - mean.x * mean.x + 0.05), 0.9, 2.1);
    float gain = clamp(sqrt((fine.y + 0.0001) / (fine.x + 0.0001)), 1.0, 4.0);
    float sure = sum / (sum + 0.01);
    Learned0[id.xy] = float4(gain, sure, sqrt(fine.x), rim);
    Learned1[id.xy] = float4(mine.z - (mean.y + slope * (mine.y - mean.x)), Cell2.Load(int3(id.xy, 0)).rgb - clamp(tint * k, -3.0, 3.0));
    Learned2[id.xy] = float4(near_, mine.x * sure, level, 1.0);
}
#endif
#ifdef SMOOTH
Texture2D<float4> Cell2 : register(t5);
Texture2D<float4> Learned0 : register(t6);
Texture2D<float4> Learned1 : register(t7);
Texture2D<float4> Learned2 : register(t8);
RWTexture2D<float4> Rim0 : register(u0); // the rim: its light, its colour
groupshared float g_top[256]; // the closest thing of each cell of the group and four around it
RWTexture2D<float4> Rim1 : register(u1); // more fine detail, how strong it is, how close a rim is, the closest thing around

// The rim is much the same all along an outline; what was learned wrong is not. So it is averaged along it, at the same distance.
[numthreads(8, 8, 1)]
void Smooth(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    int2 grid = int2(ceil(Target / CellSize));
    [unroll] for (uint g = 0; g < 4; ++g)
    {
        uint n = index + g * 64;
        g_top[n] = Cell2.Load(int3(clamp((int2) group.xy * 8 - 4 + int2(n % 16, n / 16), 0, grid - 1), 0)).w;
    }
    GroupMemoryBarrierWithGroupSync();
    if (any((int2) id.xy >= grid)) return;
    float4 look = Learned0.Load(int3(id.xy, 0)), more = Learned2.Load(int3(id.xy, 0));
    Rim0[id.xy] = 0.0;
    float top = 0.0;
    [loop] for (int v = 0; v < 9; ++v)
        [unroll] for (int u = 0; u < 9; ++u)
            top = max(top, g_top[(thread.y + v) * 16 + thread.x + u]);
    Rim1[id.xy] = float4(lerp(1.0, look.x, look.y), look.z, look.w, top);
    if (more.w <= 0.0) return;

    float4 total = 0.0;
    float sum = 0.0;
    [loop] for (int y = -12; y <= 12; y += 3)
    {
        float4 weights[9], excess[9];
        int i;
        [unroll] for (i = 0; i < 9; ++i)
        {
            int3 c = int3(clamp((int2) id.xy + int2(-12 + (y & 1) + i * 3, y), 0, grid - 1), 0);
            weights[i] = Learned2.Load(c);
            excess[i] = Learned1.Load(c);
        }
        [loop] for (i = 0; i < 9; ++i)
        {
            int x = -12 + (y & 1) + i * 3;
            int2 c = (int2) id.xy + int2(x, y);
            if (x > 12 || any(c < 0) || any(c >= grid)) continue;
            float4 n = weights[i];
            if (n.y <= 0.0 || n.z > more.z * 1.6 + 0.00001) continue;
            float off = (min(n.x, 9.0) - min(more.x, 9.0));
            float w = exp(-dot(float2(x, y), float2(x, y)) / 72.0 - off * off * 0.5) * n.y;
            sum += w;
            total += excess[i] * w;
        }
    }
    total /= max(sum, 0.000001);
    // Right beside somebody it can be far stronger than along the rest, over water that flows past: there it counts as it is.
    float own = Learned1.Load(int3(id.xy, 0)).x;
    total.x = max(total.x, own - (0.05 + 0.10 * max(more.x - 1.0, 0.0)));
    // A rim is light, and never less than none.
    Rim0[id.xy] = float4(max(total.x - 0.02, 0.0), clamp(total.yzw, -0.4, 0.4) * saturate(total.x * 10.0));
}
#endif
#ifdef OPEN
Texture2D<float4> Cell0 : register(t4);
Texture2D<float4> Rim0 : register(t5);
Texture2D<float4> Rim1 : register(t6);
Texture2D<float4> Cell3 : register(t7);
RWTexture2D<float4> Gate : register(u0); // of the four cells around a corner: the farthest, the most light; the closest thing; typical

// What every pixel asks of the grid before anything else.
[numthreads(8, 8, 1)]
void Open(uint3 id : SV_DispatchThreadID)
{
    int2 grid = int2(ceil(Target / CellSize));
    if (any((int2) id.xy > grid)) return;
    float farthest = 1e30, light = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        int3 q = int3(clamp((int2) id.xy - 1 + int2(i & 1, i >> 1), 0, grid - 1), 0);
        farthest = min(farthest, Cell0.Load(q).w);
        light = max(light, Rim0.Load(q).x);
    }
    Gate[id.xy] = float4(farthest, light, Rim1.Load(int3(min((int2) id.xy, grid - 1), 0)).w, Cell3.Load(int3(0, 0, 0)).w);
}
#endif
)";

static const char* kKeepHlsl = R"(
Texture2D<float4> Cell0 : register(t4);
Texture2D<float4> Cell2 : register(t5);
Texture2D<float4> Rim0 : register(t6);
Texture2D<float4> Rim1 : register(t7);
Texture2D<float4> Gate : register(t8);
Texture2D<float4> Cell3 : register(t9);

// The scenery at a spot, between the cells that belong to it.
struct Look
{
    float shown, answered; // its light without the fine detail, in both pictures
    float light;           // what the pass gives it, without the rim
    float gain, usual;     // fine detail: how much more of it the pass gives, and how much there is
    float3 tint;           // the same for the colour
    float3 hue;            // and the colour the scenery is shown in
    float rim;             // how close somebody is
};

bool LookAt(float2 p, float here, out Look l)
{
    float2 at = p / CellSize - 0.5;
    int2 corner = (int2) floor(at), grid = int2(ceil(Target / CellSize));
    float2 f = at - corner;
    float2 base = 0.0;
    float3 tint = 0.0, hue = 0.0;
    float4 a = 0.0, b = 0.0;
    float sum = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        int2 o = int2(i & 1, i >> 1);
        int3 q = int3(clamp(corner + o, 0, grid - 1), 0);
        float4 m = Cell0.Load(q);
        if (m.x <= 0.0 || m.w > here * 1.6 + 0.00001) continue;
        float2 t = o ? f : 1.0 - f;
        float w = max(t.x * t.y, 0.001) * m.x;
        sum += w;
        base += m.yz * w;
        tint += Cell2.Load(q).rgb * w;
        hue += Cell3.Load(q).rgb * w;
        a += Rim0.Load(q) * w;
        b += Rim1.Load(q) * w;
    }
    float k = 1.0 / max(sum, 0.000001);
    base *= k;
    a *= k;
    b *= k;
    l.shown = base.x;
    l.answered = base.y;
    l.light = base.y - a.x;
    l.gain = b.x;
    l.usual = b.y + 0.02;
    l.tint = clamp(tint * k - a.yzw, -3.0, 3.0);
    l.hue = hue * k;
    l.rim = b.z;
    return sum > 0.0;
}

float3 Lit(float3 colour, float3 stops) { return max((max(colour, 0.0) + kDark) * exp2(clamp(stops, -3.0, 3.0)) - kDark, 0.0); }

// How the pass shifts the colour of a spot of this scenery. A wall in red light it makes far less red, by several stops: that much
// belongs to what is as red as the wall, and a white spot on it gets none of it.
float3 Tint(float3 shown, Look l)
{
    float3 usual = clamp(l.tint, -0.6, 0.6), beyond = l.tint - usual;
    [branch] if (any(beyond != 0.0))
    {
        shown = max(shown, 0.0) + kDark;
        float3 own = log2(shown) - Light(shown), like = abs(l.hue) > 0.05 ? own / l.hue : 1.0;
        usual += beyond * saturate(like);
    }
    return usual;
}

// How many stops the pass gives this scenery here, for each colour.
float3 Stops(float3 shown, Look l)
{
    float own = Light(max(shown, 0.0) + kDark), fine = own - l.shown;
    // What stands out more than this scenery ever does, a hair or a drop of light, is no detail of it: it is not made stronger.
    fine *= 1.0 + (l.gain - 1.0) * EdgeDetail * (1.0 - smoothstep(1.3, 3.0, abs(fine) / l.usual));
    return l.light + fine - own + Tint(shown, l);
}

// The last pixels on both sides of an outline are a mix of who stands there and of what is behind, in the game's picture as
// smooth as it drew it. So each gets the light of both, by its share of them. depth: how far inside the outline p is, below 0
// outside. behind: the way out of it. level: 1 / distance of what is behind.
float3 Mixed(float2 p, float3 shown, float3 edited, float2 behind, float depth, float level, float unit, float3 scenery)
{
    float3 o = 0.0, n = 0.0, added = 0.0, before = 0.0;
    float no = 0.0, ni = 0.0;
    float edge = level * 1.6 + 0.00001;
    [loop] for (int i = 0; i < 9; ++i)
    {
        float2 across = p + float2(-behind.y, behind.x) * (((uint) i % 3 - 1.0) * 2.0 * unit);
        float step = 2.0 * ((uint) i / 3);
        float2 q = across + behind * ((depth + 2.0 + step) * unit);
        if (Inside(q) && Near(q) < edge)
        {
            o += Original.Load(int3(q, 0)).rgb;
            no += 1.0;
        }
        q = across + behind * ((depth - 3.0 - step) * unit);
        if (Inside(q) && Near(q) > edge)
        {
            float3 g = max(Original.Load(int3(q, 0)).rgb, 0.0);
            n += g;
            added += max(Edited.Load(int3(q, 0)).rgb, 0.0) + kDark;
            before += g + kDark;
            ni += 1.0;
        }
    }
    if (ni < 1.0) return edited;
    if (no < 1.0) return depth > 0.0 ? edited : Lit(shown, scenery);
    // Of all of it together: a black spot among them says nothing of how the rest is lit. Its colour half as much as its light.
    added = log2(added / before);
    added = clamp(lerp(added, dot(added, float3(0.2126, 0.7152, 0.0722)), 0.5), -1.5, 1.5);
    o /= no;
    n = n / ni - o;
    float apart = dot(n, n), share = depth > 0.0 ? 1.0 : 0.0;
    share = lerp(share, smoothstep(0.1, 0.9, dot(shown - o, n) / max(apart, 0.000001)), smoothstep(0.0005, 0.004, apart));
    return lerp(Lit(shown, scenery), Lit(shown, added), share);
}

// Hair and leaves: near and far change places from pixel to pixel, and elsewhere on every frame. 0 on a clean edge, to 1.
float Ragged(float2 p, float here, float unit)
{
    float turns = 0.0;
    [loop] for (int ring = 0; ring < 2; ++ring)
    {
        float alone = 0.0, last = 0.0;
        [loop] for (int k = 0; k < 9; ++k)
        {
            float angle = (k & 7) * 0.78539816;
            float g = Near(p + float2(cos(angle), sin(angle)) * ((ring == 0 ? 1.3 : 2.8) * unit));
            if (k > 0 && max(g, last) > min(g, last) * 1.5 + 0.00001) turns += 1.0;
            if (k > 0 && max(g, here) > min(g, here) * 1.5 + 0.00001) alone += 1.0;
            last = g;
        }
        if (alone > 5.5) turns += 4.0;
    }
    return smoothstep(3.0, 5.0, turns);
}

// There, what a pixel gets is what the pixels around it that look alike get, whoever the distances say they are.
float3 Mended(float2 p, float3 shown, float level, float unit, Look l)
{
    float own = Light(max(shown, 0.0) + kDark), edge = level * 1.6 + 0.00001;
    float3 flat = l.light - l.shown + Tint(shown, l), sum = 0.0;
    float total = 0.0;
    [loop] for (int k = 0; k < 49; ++k)
    {
        float2 o = float2((uint) k % 7, (uint) k / 7) - 3.0;
        float2 q = p + o * unit;
        if (!Inside(q)) continue;
        float3 g = max(Original.Load(int3(q, 0)).rgb, 0.0) + kDark;
        float d = Light(g) - own;
        float w = exp(-dot(o, o) * 0.12 - d * d * 2.0);
        sum += (Near(q) > edge ? clamp(log2((max(Edited.Load(int3(q, 0)).rgb, 0.0) + kDark) / g), -2.0, 2.0) : flat) * w;
        total += w;
    }
    return Lit(shown, sum / max(total, 0.0001));
}

[numthreads(8, 8, 1)]
void Keep(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Target)) return;

    float2 p = id.xy + 0.5;
    float here = Near(p);

    // Most of the picture has nobody beside it and no light to take off, and the grid knows: there the answer stays as it is.
    int2 grid = int2(ceil(Target / CellSize)), corner = (int2) floor(p / CellSize - 0.5);
    // What it says of the four cells around has been put together beforehand (Open): two readings here and not ten.
    float4 around = Gate.Load(int3(corner + 1, 0));
    float top = Gate.Load(int3(clamp((int2) floor(p / CellSize), 0, grid - 1), 0)).z;
    g_typical = around.w;
    bool beside = top > here * 1.3 && top > g_typical * 0.7 * kClose, mixed = here > around.x * 1.6 + 0.00001, lit = around.y > 0.010;
    int i;
    if (!beside && !mixed && !lit && Show < 0.5) return;

    float unit = Target.y / 1080.0, R = Target.y * 0.025;
    float4 edited = Edited.Load(int3(id.xy, 0));
    float3 shown = Original.Load(int3(id.xy, 0)).rgb, colour = edited.rgb;
    float changed = 0.0;

    // The distances of the game are coarser than the picture: between two hairs, or a pixel or two around somebody, they
    // can say somebody where the picture shows scenery. Told by the colour, in the picture without a rim.
    float2 behind = 0.0;
    float depthBehind = 0.0, steps = 0.0;
    [loop] for (i = mixed ? 0 : 8; i < 8; ++i)
    {
        float angle = (i + 0.5) * 0.78539816;
        float2 dir = float2(cos(angle), sin(angle));
        [loop] for (int r = 1; r <= 2; ++r)
        {
            float2 q = p + dir * (2.0 * r * unit);
            float there = Inside(q) ? Near(q) : here;
            if (here > there * 1.6 + 0.00001)
            {
                behind += dir;
                depthBehind += there;
                steps += 1.0;
            }
        }
    }
    float typical = g_typical;

    if (steps > 0.0 && dot(behind, behind) > 0.01 && here > typical * 0.7 * kClose)
    {
        behind = normalize(behind);
        depthBehind /= steps;
        float inward = 4.0; // how deep inside, in steps of a pixel
        [loop] for (i = 3; i >= 1; --i)
            if (here > Near(clamp(p + behind * i * unit, 0.5, Target - 0.5)) * 1.6 + 0.00001) inward = i;

        Look l;
        float part = 1.0 - smoothstep(1.5, 4.5, inward);
        bool known = false;
        l = (Look) 0;
        [branch] if (part > 0.0)
            known = LookAt(p + behind * ((inward + 1.0) * unit), depthBehind, l);
        [branch] if (known)
        {
            colour = lerp(colour, Mixed(p, shown, edited.rgb, behind, inward - 0.5, depthBehind, unit, Stops(shown, l)), part);
            float torn = Ragged(p, here, unit);
            [branch] if (torn > 0.0) colour = lerp(colour, Mended(p, shown, depthBehind, unit, l), torn);
            changed = part;
        }
    }
    else
    {
        Look l;
        if (LookAt(p, here, l) && (beside || l.answered - l.light > 0.010 || Show > 0.5))
        {
            float2 away = 0.0;
            float closest = 0.0, far = 1.0, mask = 0.0;
            [branch] if (beside || l.rim < 1.0) mask = Beside(p, here, R, away, closest, far);
            // Something thin can be missed on the way: then the fade goes by a middle distance.
            if (far >= 1.0) far = 0.75;

            // The light above what this scenery gets elsewhere is the rim: off it goes, and the detail stays.
            float light = max(mask * (1.0 - smoothstep(0.55, 1.0, far)), l.rim);
            // Not where the ground or his own coat is hardly behind it: there the light alone comes off.
            float edge = mask * (1.0 - smoothstep(9.0, 21.0, far * 27.0 / max(EdgeWidth, 0.05))) * smoothstep(1.3, 1.6, closest / max(here, 0.0000001));

            if (light > 0.0) colour = Lit(colour, -(l.answered - l.light) * light);
            // Right against it the rim and the scenery are one, and the pass has smeared what it did not know. There the game's own
            // picture, made to look like the rest.
            [branch] if (edge > 0.0)
            {
                float3 stops = Stops(shown, l);
                float out_ = far * 27.0;
                float3 redone = Lit(shown, stops);
                [branch] if (out_ < 5.0) redone = lerp(Mixed(p, shown, edited.rgb, away, -out_, here, unit, stops), redone, smoothstep(2.5, 5.0, out_));
                float torn = 0.0;
                [branch] if (out_ < 6.0) torn = Ragged(p, here, unit);
                [branch] if (torn > 0.0) redone = lerp(redone, Mended(p, shown, here, unit, l), torn);
                colour = lerp(colour, redone, edge);
            }
            changed = max(light * 0.5, edge);
        }
    }

    colour = lerp(edited.rgb, colour, Strength);
    if (Show > 0.5)
    {
        float light = max(dot(max(colour, 0.0), float3(0.2126, 0.7152, 0.0722)), 0.02);
        colour = lerp(colour, float3(1.0, 0.0, 1.0) * light * 2.0, changed * 0.6);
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
    auto drop = [](IUnknown* u)
    {
        if (u != nullptr)
            u->Release();
    };

    for (IUnknown* u : _pso)
        drop(u);

    for (IUnknown* u : _grid)
        drop(u);

    drop(_heap);
    drop(_root);
}

bool DlssNrOutline_Dx12::Init(ID3D12Device* device)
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

    // One source, told apart by a define, so that one file can stand in for it.
    const std::string code = std::string(kOutlineHlsl) + "#ifdef CLEAN\n" + kCleanHlsl + "#endif\n" + kLearnHlsl +
                             "#ifdef KEEP\n" + kKeepHlsl + "#endif\n";
    const char* entries[kStages] = { "Main", "Cells", "Learn", "Smooth", "Keep", "Open" };
    const char* defines[kStages] = { "#define CLEAN\n", "#define CELLS\n", "#define LEARN\n", "#define SMOOTH\n",
                                     "#define KEEP\n", "#define OPEN\n" };

    for (int i = 0; i < kStages; ++i)
    {
        ID3DBlob* cs = DlssNrEffects::Compile("outline", code, entries[i], defines[i]);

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

    for (ID3D12Resource*& r : _grid)
    {
        D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC rd {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = kGridWidth + 8; // the corners are one more than the cells
        rd.Height = kGridHeight + 8;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = &r == &_grid[1] ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32G32B32A32_FLOAT; // packed: see Pack10
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                   nullptr, IID_PPV_ARGS(&r))))
            return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * kViews,
                                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    return SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&_heap)));
}

void DlssNrOutline_Dx12::Stage(ID3D12GraphicsCommandList* list, int stage, ID3D12Resource* const (&in)[kInputs],
                               ID3D12Resource* const (&out)[kOutputs], const Constants& constants, UINT groupsX,
                               UINT groupsY)
{
    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;

    // A stage that has no use for a texture gets an empty view of one.
    for (ID3D12Resource* r : in)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v {};
        v.Format = r != nullptr ? OutlineViewFormat(r->GetDesc().Format) : DXGI_FORMAT_R32G32B32A32_FLOAT;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        _device->CreateShaderResourceView(r, &v, cpu);
        cpu.ptr += step;
    }

    for (ID3D12Resource* r : out)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
        u.Format = r != nullptr ? OutlineViewFormat(r->GetDesc().Format) : DXGI_FORMAT_R32G32B32A32_FLOAT;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        _device->CreateUnorderedAccessView(r, nullptr, &u, cpu);
        cpu.ptr += step;
    }

    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetPipelineState(_pso[stage]);
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &constants, 0);
    DlssNrEffects::SetTest(list, 2);
    const DlssNrEffects::Timed step_(list, DlssNrEffects::Step_Outline, stage);
    list->Dispatch(groupsX, groupsY, 1);
}

void DlssNrOutline_Dx12::Run(ID3D12GraphicsCommandList* list, ID3D12Resource* edited, ID3D12Resource* original,
                          ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* target,
                          Constants constants, bool keep, ID3D12Resource* given)
{
    // Without motion vectors the shader never reads them, and the size says so.
    if (motion == nullptr)
        constants.motion[0] = constants.motion[1] = 0.0f;

    const DlssNrEffects::Timed timed(list, DlssNrEffects::Cost_Outline);
    const D3D12_RESOURCE_DESC desc = target->GetDesc();
    constants.target[0] = (unsigned int) desc.Width;
    constants.target[1] = desc.Height;
    // The grid has 135 rows, eight pixels each on a 1080 line picture; a wider picture than it holds gets larger cells.
    constants.cell = std::max((float) desc.Height / 135.0f, (float) desc.Width / (float) kGridWidth);
    ID3D12Resource* moved = motion != nullptr ? motion : depth;
    const UINT groupsX = (constants.target[0] + 7) / 8, groupsY = (constants.target[1] + 7) / 8;

    if (keep)
    {
        auto turn = [&](int first, int count, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
        {
            D3D12_RESOURCE_BARRIER b[kGrids] {};

            for (int i = 0; i < count; ++i)
            {
                b[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b[i].Transition = { _grid[first + i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
            }

            list->ResourceBarrier((UINT) count, b);
        };

        constexpr auto write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const UINT cellsX = std::min((UINT) ceilf((float) desc.Width / constants.cell), kGridWidth);
        const UINT cellsY = std::min((UINT) ceilf((float) desc.Height / constants.cell), kGridHeight);
        const UINT gridX = (cellsX + 7) / 8, gridY = (cellsY + 7) / 8;
        constants.given = given != nullptr ? 1.0f : 0.0f;

        // The cells (0 to 3), what they teach (4 to 6), the rim (7 and 8), and what a pixel asks first (9).
        ID3D12Resource* const* g = _grid;
        Stage(list, 1, { edited, original, depth, moved, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, given },
              { g[0], g[1], g[2], g[3] }, constants, cellsX, cellsY);
        turn(0, 4, write, read);
        Stage(list, 2, { edited, original, depth, moved, g[0], g[1], g[2], g[3], nullptr, nullptr, nullptr, given },
              { g[4], g[5], g[6] }, constants, gridX, gridY);
        turn(4, 3, write, read);
        Stage(list, 3, { edited, original, depth, moved, g[0], g[2], g[4], g[5], g[6], nullptr, nullptr, given },
              { g[7], g[8] }, constants, gridX, gridY);
        turn(7, 2, write, read);
        Stage(list, 5, { edited, original, depth, moved, g[0], g[7], g[8], g[3], nullptr, nullptr, nullptr, given }, { g[9] },
              constants, cellsX / 8 + 1, cellsY / 8 + 1);
        turn(9, 1, write, read);
        Stage(list, 4, { edited, original, depth, moved, g[0], g[2], g[7], g[8], g[9], g[3], nullptr, given },
              { target }, constants, groupsX, groupsY);
        turn(0, kGrids, read, write);
    }
    else
        Stage(list, 0, { edited, original, depth, moved }, { target }, constants, groupsX, groupsY);

    // Whoever reads the target next waits for these writes.
    D3D12_RESOURCE_BARRIER wait {};
    wait.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    wait.UAV.pResource = target;
    list->ResourceBarrier(1, &wait);
}
