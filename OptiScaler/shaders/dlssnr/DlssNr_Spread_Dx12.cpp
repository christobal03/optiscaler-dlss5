#include "pch.h"
#include "DlssNr_Spread_Dx12.h"
#include <dlssnr/DlssNr_GpuTrace.h>
#include "DlssNr_Effects.h"
#include "DlssNr_Barriers.h"

static const char* kSpreadHlsl = R"(
// interface 3
cbuffer C : register(b0)
{
    float2 GuideSize; float2 MotionSize;
    float2 MvToUv; uint2 Target;
    float DepthInverted; float Restart; float2 LastMotion;
    float HasTurn; float Tile; float2 Grid;
};
Texture2D<float4> A : register(t0);
Texture2D<float4> B : register(t1);
Texture2D<float4> Depth : register(t2);
Texture2D<float4> Motion : register(t3);
Texture2D<float4> Turn : register(t4);
Texture2D<float4> Tile0 : register(t5);
Texture2D<float4> Tile1 : register(t6);
Texture2D<float4> Lit : register(t7); // how light it was for that change, and how unalike around
RWTexture2D<float4> Out : register(u0);
RWTexture2D<float4> Out1 : register(u1);

// Proportional to 1 / distance, so a tolerance on it is a tolerance on the distance.
float NearTexel(int2 t)
{
    float d = Depth.Load(int3(clamp(t, 0, int2(GuideSize) - 1), 0)).r;
    return DepthInverted > 0.5 ? d : 1.0 - d;
}
float Near(float2 uv) { return NearTexel(int2(uv * GuideSize)); }

// The game's vector there, as a part of the screen: added to a place it gives where that was a frame ago.
float2 Moved(float2 uv)
{
    return Motion.Load(int3(clamp(int2(uv * MotionSize), 0, int2(MotionSize) - 1), 0)).xy * MvToUv;
}

// The light is the same up to the first of these, in stops, and another from the second on.
static const float kSame = 0.2;
static const float kOther = 0.5;

// How light a picture is around a spot, in stops: over a few pixels, for its grain and its fine drawing not to count.
float Stops(Texture2D<float4> t, int2 p)
{
    float3 sum = t.Load(int3(p, 0)).rgb * 2.0;
    for (int k = 0; k < 4; ++k)
        sum += t.Load(int3(clamp(p + int2(k & 1 ? 2 : -2, k & 2 ? 2 : -2), 0, int2(Target) - 1), 0)).rgb;
    return log2(max(dot(sum, float3(0.0354, 0.1192, 0.0121)), 0.0) + 0.004);
}

// What the first pass changed (A its answer, B what it was shown), and how near each spot was.
[numthreads(8, 8, 1)]
void Keep(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Target)) return;
    float2 uv = (id.xy + 0.5) / Target;
    Out[id.xy] = float4(A.Load(int3(id.xy, 0)).rgb - B.Load(int3(id.xy, 0)).rgb, Near(uv));
    // How light it was (as Stops), and how unalike within a few pixels: the rim of somebody is neither him nor what is behind.
    float3 sum = B.Load(int3(id.xy, 0)).rgb * 2.0;
    float low = 1e9, high = -1e9;
    for (int k = 0; k < 4; ++k)
    {
        float3 c = B.Load(int3(clamp(int2(id.xy) + int2(k & 1 ? 2 : -2, k & 2 ? 2 : -2), 0, int2(Target) - 1), 0)).rgb;
        float l = log2(max(dot(c, float3(0.2126, 0.7152, 0.0722)), 0.0) + 0.004);
        sum += c;
        low = min(low, l);
        high = max(high, l);
    }
    Out1[id.xy] = float4(log2(max(dot(sum, float3(0.0354, 0.1192, 0.0121)), 0.0) + 0.004), high - low, 0.0, 0.0);
}

// One spot of the kept change, if it is there and on the same surface.
void Take(int2 t, float here, float weight, inout float3 sum, inout float total)
{
    if (any(t < 0) || any(t >= int2(Target)) || weight <= 0.0) return;
    float4 k = B.Load(int3(t, 0));
    if (abs(k.a - here) > 0.15 * max(k.a, here) + 0.00001) return;
    sum += k.rgb * weight;
    total += weight;
}

void Sample4(float2 uv, float here, inout float3 sum, inout float total)
{
    float2 at = uv * Target - 0.5;
    int2 t = int2(floor(at));
    float2 f = at - floor(at);
    Take(t, here, (1.0 - f.x) * (1.0 - f.y), sum, total);
    Take(t + int2(1, 0), here, f.x * (1.0 - f.y), sum, total);
    Take(t + int2(0, 1), here, (1.0 - f.x) * f.y, sum, total);
    Take(t + int2(1, 1), here, f.x * f.y, sum, total);
}

// Scenery that was hidden behind somebody, or outside the screen, has no change to be given. Where that starts must not
// show: a clean edge between changed and unchanged is a contour to the next pass, which sharpens it, and copies of the
// character's outline stay in the scenery. So the detail of the change fades out towards those places, over a width that
// goes with the speed, and its light and colour go on across them.
//
// Per tile, from 16 spots: the mean change (x y z) of those that have one, and how many do (w); how many do not (x), how
// near these are (y), how near the others are (z), and how far these moved, in tiles (w).
// One thread for each of the sixteen spots of a tile, one group for each tile: a single thread that saw to all of them asked
// for one reading after the other, hundreds in a row, and the card waited.
groupshared float4 sSpot[16];
groupshared float sPlace[16];
groupshared float3 sAway[16]; // gone, its nearness, how far that went

[numthreads(4, 4, 1)]
void Seen(uint3 id : SV_GroupID, uint one : SV_GroupIndex)
{
    bool in_ = all(id.xy < (uint2) Grid);
    sSpot[one] = 0.0;
    sPlace[one] = 0.0;
    sAway[one] = 0.0;
    int k;
    if (in_)
    {
        float2 uv = min((id.xy + (float2(one & 3, one >> 2) + 0.5) * 0.25) * Tile, Target - 0.5) / Target;
        float here = Near(uv);
        float2 move = Moved(uv);
        float3 sum = 0.0;
        float total = 0.0;
        Sample4(uv + move, here, sum, total);
        sPlace[one] = here;
        if (total >= 0.05)
        {
            // A place seen right beside somebody, in a gap between his hair and his shoulder, was given his change, not
            // that of the scenery. It counts for next to nothing: it was spread over all that he had just uncovered.
            // The model darkens the scenery farther than that around dark hair, so a second look goes wider, and counts for less.
            float2 was = (uv + move) * Target;
            float alone = 1.0;
            [unroll] for (int i = 0; i < 8; ++i)
            {
                float angle = i * 0.78539816;
                float2 way = float2(cos(angle), sin(angle)) * Target.y;
                int2 q = int2(was + way * 0.012), q2 = int2(was + way * 0.02);
                float near1 = B.Load(int3(q, 0)).a, near2 = B.Load(int3(q2, 0)).a;
                if (all(q >= 0) && all(q < int2(Target)) && near1 > here * 1.6 + 0.00001) alone = min(alone, 0.002);
                if (all(q2 >= 0) && all(q2 < int2(Target)) && near2 > here * 1.6 + 0.00001) alone = min(alone, 0.02);
            }
            // Nor was a spot in another light then, in a shadow that moved on or under an arm that did.
            int2 from = int2(was);
            float lit = Lit.Load(int3(clamp(from, 0, int2(Target) - 1), 0)).x;
            float light = Stops(A, int2(uv * Target));
            if (all(from >= 0) && all(from < int2(Target))) alone = min(alone, lerp(1.0, 0.002, smoothstep(kSame, kOther, abs(light - lit))));
            sSpot[one] = float4(sum / total * exp2(-lit), alone);
        }
        else
            sAway[one] = float3(1.0, here, length(move * Target) / Tile);
    }
    GroupMemoryBarrierWithGroupSync();
    if (!in_ || one != 0) return;

    float3 change = 0.0;
    float seen = 0.0, seenNear = 0.0, gone = 0.0, goneNear = 0.0, goneFar = 0.0, farthest = 1e9;
    for (k = 0; k < 16; ++k)
    {
        if (sSpot[k].a > 0.0) farthest = min(farthest, sPlace[k]);
        gone += sAway[k].x;
        goneNear += sAway[k].y;
        goneFar += sAway[k].z;
    }
    // Somebody and the scenery behind him in one tile: it speaks for the scenery. Their mean was taken for scenery not far
    // from him, and where nothing else was near enough it left patches of his colour behind him.
    [loop] for (k = 0; k < 16; ++k)
    {
        if (sSpot[k].a <= 0.0) continue;
        if (sPlace[k] > farthest * 1.6 + 0.00001) continue;
        change += sSpot[k].rgb * sSpot[k].a;
        seenNear += sPlace[k] * sSpot[k].a;
        seen += sSpot[k].a;
    }
    Out[id.xy] = float4(change / max(seen, 0.0000001), seen / 16.0);
    Out1[id.xy] = float4(gone / 16.0, goneNear / max(gone, 1.0), seenNear / max(seen, 0.0000001), goneFar / max(gone, 1.0));
}

// How light the frame (A) is over a tile, in stops.
float Light(int2 t)
{
    float3 sum = 0.0;
    for (int k = 0; k < 4; ++k)
        sum += A.Load(int3(clamp(int2((t + float2(k & 1, k >> 1) * 0.5 + 0.25) * Tile), 0, int2(Target) - 1), 0)).rgb;
    return log2(max(dot(sum, float3(0.0532, 0.1788, 0.0181)), 0.0) + 0.004);
}

)"
                                R"(// From those tiles: the light and colour of the change around (x y z), what is left of its detail (w), and, in the second
// texture, the nearness of the surface that goes for.
// The tiles of the group and five around it, read once for all: what they say, and how light the frame is there.
groupshared float4 sChange[324];
groupshared float4 sGone[324];
groupshared float sLight[324];

[numthreads(8, 8, 1)]
void Soften(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    int2 size = int2(Grid);
    [loop] for (uint m = index; m < 324; m += 64)
    {
        int2 q = int2(group.xy) * 8 - 5 + int2(m % 18, m / 18);
        bool in_ = all(q >= 0) && all(q < size);
        sChange[m] = in_ ? Tile0.Load(int3(q, 0)) : 0.0;
        sGone[m] = in_ ? Tile1.Load(int3(q, 0)) : float4(0.0, 0.0, -1.0, 0.0); // not there: no surface is
        sLight[m] = in_ ? Light(q) : 0.0;
    }
    GroupMemoryBarrierWithGroupSync();

    if (any(id.xy >= (uint2) Grid)) return;
    int2 here = int2(id.xy), at = int2(thread.xy) + 5;
    float4 own = sGone[at.y * 18 + at.x];
    float left = 1.0;
    float surface = own.x < 1.0 ? own.z : own.y;
    int x, y;
    for (y = -5; y <= 5; ++y)
        for (x = -5; x <= 5; ++x)
        {
            float4 n = sGone[(at.y + y) * 18 + at.x + x];
            if (n.x <= 0.1) continue;
            float width = clamp(n.w * 1.5, 1.5, 5.0);
            float d = saturate((length(float2(x, y)) - 1.0) / (width - 0.5));
            float k = lerp(1.0, d * d * (3.0 - 2.0 * d), smoothstep(0.1, 0.5, n.x));
            if (k < left - 0.000001) { left = k; surface = n.y; }
        }
    float3 sum = 0.0;
    float total = 0.0;
    float light = left < 0.999 ? sLight[at.y * 18 + at.x] : 0.0;
    for (y = -5; y <= 5; ++y)
        for (x = -5; x <= 5; ++x)
        {
            int t = (at.y + y) * 18 + at.x + x;
            float n = sGone[t].z;
            if (n < surface * 0.4 || n > surface * 1.6) continue;
            float4 c = sChange[t];
            float w = c.w * exp(-(x * x + y * y) / 18.0);
            if (left < 0.999 && w > 0.0)
            {
                float apart = (sLight[t] - light) / 0.7;
                w *= 0.02 + exp(-apart * apart);
            }
            sum += c.rgb * w;
            total += w;
        }

    // In a fast turn more comes into view in one frame than those tiles reach across, and where they stopped was a line
    // from the top of the screen to the bottom, pale on one side. So it goes on from farther away, from what is as light
    // as this place, and never from somebody who stands in front.
    if (own.x > 0.1)
    {
        float r = 6.0;
        for (int ring = 0; ring < 7; ++ring)
        {
            for (int k = 0; k < 16; ++k)
            {
                float angle = (k + 0.5 * (ring & 1)) * 0.39269908;
                int2 t = here + int2(round(float2(cos(angle), sin(angle)) * r));
                if (any(t < 0) || any(t >= size)) continue;
                float4 c = Tile0.Load(int3(t, 0));
                float n = Tile1.Load(int3(t, 0)).z;
                if (c.w <= 0.0 || n > surface * 1.6) continue;
                float apart = Light(t) - light;
                float w = c.w * 4.0 / (r * r) * (0.02 + exp(-apart * apart)) * (n < surface * 0.4 ? 0.02 : 1.0);
                sum += c.rgb * w;
                total += w;
            }
            r *= 1.5;
        }
    }
    Out[id.xy] = float4(total > 0.0000001 ? sum / total : 0.0, left);
    Out1[id.xy] = float4(surface, 0.0, 0.0, 0.0);
}

// The distances of the group and one texel around it, read once for all its pixels: the picture has no fewer pixels than the
// guides have texels, or else each pixel reads its own.
groupshared float sNear[100];

// The first pass's change of the frame before (B), carried here along the motion and laid on this frame (A): what
// the second pass is shown.
[numthreads(8, 8, 1)]
void Lay(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    bool shared_ = all(GuideSize <= (float2) Target);
    int2 corner = int2((group.xy * 8 + 0.5) / Target * GuideSize) - 1;
    if (shared_)
    {
        [unroll] for (uint n = 0; n < 2; ++n)
        {
            uint m = index + n * 64;
            if (m < 100) sNear[m] = NearTexel(corner + int2(m % 10, m / 10));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= Target)) return;
    float2 uv = (id.xy + 0.5) / Target;
    float here = Near(uv);
    float4 frame = A.Load(int3(id.xy, 0));

    // The nearest of the neighbours leads, so an outline moves with its object...
    int2 g = int2(uv * GuideSize);
    int2 lead = g;
    float nearest = -1.0;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x)
        {
            int2 at = g + int2(x, y) - corner;
            float n;
            [branch] if (shared_) n = sNear[at.y * 10 + at.x];
            else n = NearTexel(g + int2(x, y));
            if (n > nearest) { nearest = n; lead = g + int2(x, y); }
        }

    float3 sum = 0.0;
    float total = 0.0;
    float2 own = uv + Moved(uv);
    Sample4(uv + Moved((clamp(lead, 0, int2(GuideSize) - 1) + 0.5) / GuideSize), here, sum, total);
    // ...and the scenery just beside it with itself.
    if (total < 0.25)
    {
        sum = 0.0;
        total = 0.0;
        Sample4(own, here, sum, total);
    }
    // Part of a face that was turned away: what the motion points at is its neighbour, stretched.
    float right = HasTurn > 0.5 ? Turn.Load(int3(g, 0)).x : 1.0;
    float3 carried = total > 0.0 ? sum / total : 0.0;
    bool hidden = total < 0.05;

    // What the tiles say, for the surface they say it of: the character in front of it is not concerned.
    float3 around = 0.0;
    float left = 0.0;
    float ofThis = 0.0;
    {
        float2 at = (id.xy + 0.5) / Tile - 0.5;
        int2 t = int2(floor(at));
        float2 f = at - floor(at);
        for (int y = 0; y < 2; ++y)
            for (int x = 0; x < 2; ++x)
            {
                int2 q = clamp(t + int2(x, y), 0, int2(Grid) - 1);
                float w = (x == 0 ? 1.0 - f.x : f.x) * (y == 0 ? 1.0 - f.y : f.y);
                // Nor what is behind him: where he has just left, the tiles still hold him, and the scenery was given his change.
                float whose = Tile1.Load(int3(q, 0)).x;
                if (here <= whose * 1.5 + 0.00001 && whose <= here * 2.5 + 0.00001)
                {
                    float4 c = Tile0.Load(int3(q, 0));
                    around += c.rgb * w;
                    left += c.w * w;
                    ofThis += w;
                }
                else
                    left += w;
            }
    }

    if (ofThis <= 0.5 && (hidden || right < 0.98))
    {
        sum = 0.0;
        total = 0.0;
        for (int r = 0; r < 3 && total < 0.5; ++r)
            for (int i = 0; i < 8; ++i)
            {
                float angle = (i + 0.5 * r) * 0.78539816;
                float2 off = float2(cos(angle), sin(angle)) * Target.y * (r == 0 ? 0.012 : r == 1 ? 0.035 : 0.08);
                Take(int2(own * Target + off), here, 1.0, sum, total);
            }
    }

    float now = !hidden || ofThis > 0.5 ? Stops(A, int2(id.xy)) : 0.0;

    // The shadow of somebody who walks slides over a ground that does not move. What the first pass gave the ground in the
    // shade stayed where the shadow was: a pale copy of it beside the shadow, a dark one before it, and the second pass took
    // them for drawing. So where the light is no longer the one the change was made for, it comes from the nearest places
    // of the same surface that had the light this one has now.
    if (!hidden)
    {
        int2 was = int2(own * Target);
        float then = all(was >= 0) && all(was < int2(Target)) ? Lit.Load(int3(was, 0)).x : now;
        carried *= exp2(clamp(now - then, -1.0, 0.0));
        sum *= exp2(clamp(now - then, -1.0, 0.0));
        float other = smoothstep(kSame, kOther, abs(now - then));
        if (other > 0.0)
        {
            float3 lent = 0.0;
            float weight = 0.0;
            // Twenty at a time: one by one, each reading waits for the one before.
            [loop] for (int turn = 0; turn < 2; ++turn)
            {
                float4 changes[20];
                float2 lights[20];
                int i;
                [unroll] for (i = 0; i < 20; ++i)
                {
                    float angle = (turn * 20 + i) * 2.3999632;
                    float reach = pow((turn * 20 + i + 0.5) / 40.0, 1.5) * 0.1 * Target.y;
                    int3 q = int3(clamp(was + int2(round(float2(cos(angle), sin(angle)) * reach)), 0, int2(Target) - 1), 0);
                    changes[i] = B.Load(q);
                    lights[i] = Lit.Load(q).xy;
                }
                [loop] for (i = 0; i < 20; ++i)
                {
                    float angle = (turn * 20 + i) * 2.3999632;
                    float reach = pow((turn * 20 + i + 0.5) / 40.0, 1.5) * 0.1 * Target.y;
                    int2 q = was + int2(round(float2(cos(angle), sin(angle)) * reach));
                    if (any(q < 0) || any(q >= int2(Target))) continue;
                    float4 k = changes[i];
                    if (abs(k.a - here) > 0.4 * max(k.a, here) + 0.00001) continue;
                    float2 lit = lights[i];
                    float apart = (lit.x - now) / 0.3;
                    float w = exp(-apart * apart - 1.0 * lit.y * lit.y) / (reach + 0.004 * Target.y);
                    lent += k.rgb * exp2(clamp(now - lit.x, -1.0, 1.0)) * w;
                    weight += w;
                }
            }
            float sure = saturate(weight * Target.y * 0.02);
            // None had this light: at least not more of a change than the light that is left.
            float3 less = carried * min(exp2(now - then), 1.0);
            carried = lerp(carried, lerp(less, lent / max(weight, 0.0000001), sure), other);
            carried = lerp(carried, max(carried, -0.6 * frame.rgb), other);
            sum = lerp(sum, carried * total, other);
        }
    }

    float3 change = total > 0.0 ? sum / total : 0.0;
    if (ofThis > 0.5)
        change = lerp(max(around / ofThis * exp2(now), -0.6 * frame.rgb), carried, hidden ? 0.0 : min(left, right));
    else if (!hidden)
        change = total > 0.0 ? lerp(change, carried, right) : carried * right;
    Out[id.xy] = float4(max(frame.rgb + change, 0.0), frame.a);
}

// The first pass runs once in several frames: the motion since its last run, in the game's own units (B so far).
[numthreads(8, 8, 1)]
void Chain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Target)) return;
    float2 mv = Motion.Load(int3(id.xy, 0)).xy;
    float2 before = 0.0;
    if (Restart < 0.5)
    {
        // The vectors' part of their texture may have been another size a frame ago (dynamic resolution).
        float2 was = (id.xy + 0.5) / MotionSize + mv * MvToUv;
        if (all(was >= 0.0) && all(was <= 1.0))
        {
            float2 at = was * LastMotion - 0.5;
            int2 t = int2(floor(at));
            float2 f = at - floor(at);
            int2 last = int2(LastMotion) - 1;
            float2 a = B.Load(int3(clamp(t, 0, last), 0)).xy;
            float2 b = B.Load(int3(clamp(t + int2(1, 0), 0, last), 0)).xy;
            float2 c = B.Load(int3(clamp(t + int2(0, 1), 0, last), 0)).xy;
            float2 d = B.Load(int3(clamp(t + int2(1, 1), 0, last), 0)).xy;
            before = lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
        }
    }
    Out[id.xy] = float4(mv + before, 0.0, 0.0);
}
)";

static constexpr auto kSpreadRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static constexpr auto kSpreadRest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

static DXGI_FORMAT SpreadViewFormat(DXGI_FORMAT f)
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

static void SpreadBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                             D3D12_RESOURCE_STATES to)
{
    DlssNrEffects::barriers.Add(list, r, from, to);
}

DlssNrSpread_Dx12::~DlssNrSpread_Dx12()
{
    IUnknown* all[] = { _root,  _pso[0], _pso[1],          _pso[2],          _heap,
                         _kept,  _shown,  _track[0].sum[0], _track[0].sum[1], _track[1].sum[0],
                         _track[1].sum[1], _pso[3], _pso[4], _seen[0], _seen[1], _soft[0], _soft[1], _lit };

    for (IUnknown* u : all)
        if (u != nullptr)
            u->Release();
}

bool DlssNrSpread_Dx12::Init(ID3D12Device* device)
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

    const char* entries[5] = { "Keep", "Lay", "Chain", "Seen", "Soften" };

    for (int i = 0; i < 5; ++i)
    {
        ID3DBlob* cs = DlssNrEffects::Compile("spread", kSpreadHlsl, entries[i]);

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

static bool SpreadPicture(ID3D12Device* device, const DlssNr::Ahead::Want& w, ID3D12Resource** out)
{
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w.w;
    d.Height = w.h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = w.format;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    *out = DlssNr::Ahead::The().Take(device, d, w.state);
    return *out != nullptr || SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, w.state, nullptr, IID_PPV_ARGS(out)));
}

bool DlssNrSpread_Dx12::Create(DXGI_FORMAT format, unsigned int width, unsigned int height,
                               unsigned int motionWidth, unsigned int motionHeight, unsigned int tracks)
{
    _mw = motionWidth, _mh = motionHeight;
    _count = std::min(tracks, 2u);

    // Halves: a two thousandth of a movement, whatever it is counted in, and half the memory.
    for (unsigned int i = 0; i < _count; ++i)
        for (ID3D12Resource*& r : _track[i].sum)
            if (!SpreadPicture(_device, { DXGI_FORMAT_R16G16_FLOAT, motionWidth, motionHeight, kSpreadRest }, &r))
                return false;

    return CreatePictures(format, width, height);
}

// 8 pixels at 1080p, and as large a part of the picture above.
static unsigned int SpreadTile(unsigned int height) { return std::max(8u, (height + 67) / 135); }

std::vector<DlssNr::Ahead::Want> DlssNrSpread_Dx12::Pictures(DXGI_FORMAT format, unsigned int width, unsigned int height)
{
    const unsigned int tile = SpreadTile(height);
    const DlssNr::Ahead::Want grid { DXGI_FORMAT_R16G16B16A16_FLOAT, (width + tile - 1) / tile, (height + tile - 1) / tile, kSpreadRest };
    return { grid, grid, grid, grid, { format, width, height, kSpreadRest }, { DXGI_FORMAT_R16G16_FLOAT, width, height, kSpreadRest },
             { DXGI_FORMAT_R16G16B16A16_FLOAT, width, height, kSpreadRest } };
}

bool DlssNrSpread_Dx12::CreatePictures(DXGI_FORMAT format, unsigned int width, unsigned int height)
{
    _format = format;
    _w = width, _h = height;
    _tile = SpreadTile(height);
    _gridW = (width + _tile - 1) / _tile;
    _gridH = (height + _tile - 1) / _tile;

    // _kept last: it is what Ensure looks at.
    ID3D12Resource** const out[] = { &_seen[0], &_seen[1], &_soft[0], &_soft[1], &_shown, &_lit, &_kept };
    const auto wants = Pictures(format, width, height);

    for (size_t i = 0; i < wants.size(); ++i)
        if (!SpreadPicture(_device, wants[i], out[i]))
            return false;

    return true;
}

void DlssNrSpread_Dx12::Run(ID3D12GraphicsCommandList* list, int shader, const Guides& g, ID3D12Resource* a,
                            ID3D12Resource* b, ID3D12Resource* out, unsigned int width, unsigned int height,
                            bool restart, float lastWidth, float lastHeight, ID3D12Resource* const* tiles,
                            ID3D12Resource* out1, bool perTile, ID3D12Resource* lit)
{
    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;

    // A shader that does not read an input is given one that is readable anyway.
    ID3D12Resource* in[kInputs] = { a != nullptr ? a : g.motion, b != nullptr ? b : g.motion, g.depth, g.motion,
                                    g.turn != nullptr ? g.turn : g.motion, tiles != nullptr ? tiles[0] : g.motion,
                                    tiles != nullptr ? tiles[1] : g.motion, lit != nullptr ? lit : g.motion };

    for (ID3D12Resource* r : in)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v {};
        v.Format = SpreadViewFormat(r->GetDesc().Format);
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        _device->CreateShaderResourceView(r, &v, cpu);
        cpu.ptr += step;
    }

    for (ID3D12Resource* r : { out, out1 })
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
        u.Format = r != nullptr ? SpreadViewFormat(r->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        _device->CreateUnorderedAccessView(r, nullptr, &u, cpu);
        cpu.ptr += step;
    }

    Constants c {};
    c.guide[0] = g.guideWidth, c.guide[1] = g.guideHeight;
    c.motion[0] = g.motionWidth, c.motion[1] = g.motionHeight;
    c.mvToUv[0] = g.mvToUvX, c.mvToUv[1] = g.mvToUvY;
    c.target[0] = width, c.target[1] = height;
    c.depthInverted = g.depthInverted ? 1.0f : 0.0f;
    c.restart = restart ? 1.0f : 0.0f;
    c.lastMotion[0] = lastWidth, c.lastMotion[1] = lastHeight;
    c.hasTurn = g.turn != nullptr ? 1.0f : 0.0f;
    c.tile = (float) _tile;
    c.grid[0] = (float) _gridW, c.grid[1] = (float) _gridH;

    // Written per tile, of the picture's size all the same.
    if (perTile)
        width = _gridW, height = _gridH;

    DlssNr::GpuTrace::Mark(list, L"spread");
    const DlssNrEffects::Timed timed(list, DlssNrEffects::Cost_Spread);
    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetPipelineState(_pso[shader]);
    DlssNrEffects::barriers.Flush(list); // before the table: what it names must be in its state by then
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);
    DlssNrEffects::SetTest(list, 2);
    const DlssNrEffects::Timed step_(list, DlssNrEffects::Step_Spread, shader);
    const unsigned int group = shader == 3 ? 1 : 8; // Seen: a whole group for each tile
    list->Dispatch((width + group - 1) / group, (height + group - 1) / group, 1);
}

void DlssNrSpread_Dx12::Chain(ID3D12GraphicsCommandList* list, const Guides& g)
{
    const DlssNrEffects::Together together(list);
    for (unsigned int i = 0; i < _count; ++i)
    {
        Track& t = _track[i];

        if (!t.chained)
            continue;

        const int next = 1 - t.at;
        SpreadBarrier(list, t.sum[t.at], kSpreadRest, kSpreadRead);
        Run(list, 2, g, nullptr, t.sum[t.at], t.sum[next], (unsigned int) g.motionWidth, (unsigned int) g.motionHeight,
            t.empty, t.lastW, t.lastH);
        SpreadBarrier(list, t.sum[t.at], kSpreadRead, kSpreadRest);
        t.at = next;
        t.empty = false;
        t.lastW = g.motionWidth, t.lastH = g.motionHeight;
    }
}

ID3D12Resource* DlssNrSpread_Dx12::BeginMotion(ID3D12GraphicsCommandList* list, int track)
{
    Track& t = _track[track];
    SpreadBarrier(list, t.sum[t.at], kSpreadRest, kSpreadRead);
    return t.sum[t.at];
}

void DlssNrSpread_Dx12::EndMotion(ID3D12GraphicsCommandList* list, int track)
{
    Track& t = _track[track];
    SpreadBarrier(list, t.sum[t.at], kSpreadRead, kSpreadRest);
}

void DlssNrSpread_Dx12::Keep(ID3D12GraphicsCommandList* list, ID3D12Resource* answer, ID3D12Resource* proxy,
                             const Guides& g)
{
    Run(list, 0, g, answer, proxy, _kept, _w, _h, false, 1.0f, 1.0f, nullptr, _lit);
    _hasKept = true;
}

ID3D12Resource* DlssNrSpread_Dx12::Lay(ID3D12GraphicsCommandList* list, ID3D12Resource* proxy, const Guides& g)
{
    const DlssNrEffects::Together together(list);
    SpreadBarrier(list, _kept, kSpreadRest, kSpreadRead);
    SpreadBarrier(list, _lit, kSpreadRest, kSpreadRead);
    auto tiles = [list](ID3D12Resource* const (&t)[2], D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
    {
        SpreadBarrier(list, t[0], from, to);
        SpreadBarrier(list, t[1], from, to);
    };

    Run(list, 3, g, proxy, _kept, _seen[0], _w, _h, false, 1.0f, 1.0f, nullptr, _seen[1], true, _lit);
    tiles(_seen, kSpreadRest, kSpreadRead);
    Run(list, 4, g, proxy, nullptr, _soft[0], _w, _h, false, 1.0f, 1.0f, _seen, _soft[1], true);
    tiles(_seen, kSpreadRead, kSpreadRest);
    tiles(_soft, kSpreadRest, kSpreadRead);
    Run(list, 1, g, proxy, _kept, _shown, _w, _h, false, 1.0f, 1.0f, _soft, nullptr, false, _lit);
    tiles(_soft, kSpreadRead, kSpreadRest);
    SpreadBarrier(list, _kept, kSpreadRead, kSpreadRest);
    SpreadBarrier(list, _lit, kSpreadRead, kSpreadRest);
    SpreadBarrier(list, _shown, kSpreadRest, kSpreadRead);
    return _shown;
}

ID3D12Resource* DlssNrSpread_Dx12::BeginLaid(ID3D12GraphicsCommandList* list)
{
    SpreadBarrier(list, _shown, kSpreadRest, kSpreadRead);
    return _shown;
}

void DlssNrSpread_Dx12::EndLay(ID3D12GraphicsCommandList* list) { SpreadBarrier(list, _shown, kSpreadRead, kSpreadRest); }
