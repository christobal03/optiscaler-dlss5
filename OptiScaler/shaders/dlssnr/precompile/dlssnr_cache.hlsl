// interface 3
// The temporal edit cache for Neural Rendering. See DlssNr_CacheCommon.h for what it is and why.
//
// The edit is stored as log2((edited + eps) / (original + eps)) per channel. A ratio rather than a
// difference because a ratio survives the lighting changing underneath it -- a torch flickering, the
// exposure adapting -- and log so that averaging it (the pyramid, the bilinear taps) is a geometric
// mean of ratios rather than an arithmetic one, which would favour brightening.
//
// Compiled with fxc cs_5_0 like the composition shader beside it; see README.md, "Editing the shader".

cbuffer Params : register(b0)
{
    uint  gModeAsked;
    uint  gWidth;
    uint  gHeight;
    uint  gDepthW;
    uint  gDepthH;
    uint  gMotionW;
    uint  gMotionH;
    float gMvScaleX;
    float gMvScaleY;
    uint  gDepthInverted;
    float gEpsilon;
    float gDepthTol;
    float gColourTol;
    float gHighDecay;
    float gRefreshBlend;
    uint  gHistValid;
    float gLowGain;
    float gHighGain;
    uint  gBilateral;
    uint  gDebugView;
    uint  gStatsSlot;
    uint  gAccReset;
    uint  gPassthrough;
    float gJbuSigma;
    uint  gSrcW;
    uint  gSrcH;
    uint  gFrameIndex;
    uint  gUseGameExposure; // the game's live exposure is bound at t10: white = gExposurePreMul / exposure
    float gExposurePreMul;
    float gMaxLumaEdit;     // the most, in stops, the composition can move a pixel's luminance
    float gStabilize;       // anti-flicker: the most a refresh may move a still-valid pixel's edit, in stops (0 off)
    uint  gDespeckle;       // bound each fresh edit by its eight neighbours' (isolated dark specks)
    uint  gCrossfadeOn;     // keyframe crossfade: the shown edit walks toward the model's latest answer
    float gCrossfade;       // this frame's step: 1 / (frames left until the model runs again)
    float gTemporal;        // temporal stabiliser: weight of the reprojected, clamped previous edit (0 off)
    uint  gTemporalValid;   // the previous stabilised edit exists and belongs to this raster
    float gLowTemporal;     // luminance stability: weight of the reprojected regional (low band) edit (0 off)
    float gJitterDeltaX;    // pre-SR: this frame's change of camera jitter, in uv, added to every reprojection
    float gJitterDeltaY;
    uint  gGhostFlags;      // anti-ghosting switches (DlssNrCacheGhostFlag); 0 is the cache as it was
    float gPrintTol;        // fingerprint: stops outside this frame's 3x3 range before doubt starts
    float gContextTol;      // fingerprint: stops of change of the surroundings
    float gAgeHalfLife;     // aging: frames of motion over which the carried detail halves
    float gStalePx;         // aging: pixels of motion that count as one frame
    float gGuidedEps;       // guided filter: regularisation, log luma squared
    float gGuidedStrength;  // guided filter: share of the rebuilt edit taken
    uint  gCtxW;            // the context grid, a quarter of the frame
    uint  gCtxH;
    uint  gHalfW;           // the guided filter's grid, half the frame
    uint  gHalfH;
    float gAntiPopStep;     // anti light pop-in: max change of the regional edit per frame where the frame is still (0 off)
    float gAntiPopFrameTol; // anti light pop-in: the frame's own regional change, in stops, that counts as a real change
    uint  gNoiseAware;      // colour test against this frame's 3x3 range, anti-flicker faded and soft-limited
    uint  gDilatedReady;    // this frame's dilated motion is at t19
    uint  gRegionalReady;   // mode 10's regional lows are at t20 (this frame's edit) and t21 (last frame's)
    uint  gAsyncWarp;       // CacheAsync: the capture reads the background answer carried here by mode 18
    uint  gProbeContext;    // mode 19: this frame's and last frame's surroundings are at t13 / t18
    uint  gSoftRefresh;     // crossfade: a pixel without a carried edit starts the walk from what was on screen
    float gTestA;           // the menu's test sliders, 0 to 1 each. For trying things
    float gTestB;
    float gTestC;
    float gTestD;
    uint  gStirReady;       // where the light moves is at t22 (mode 20)
    uint  gLawReady;        // what the model does when the light changes is at t23 (mode 21), and is learned at u2 (mode 2)
    float gSince;           // frames since the model's latest answer; for mode 21, those between the last two
    uint  gTurnReady;       // Clean turns' map of this frame is bound: at t7 in mode 1, at t0 in modes 10 and 17
    float gTurnScaleX;      // the part of its texture it fills
    float gTurnScaleY;
    float gTurnMostX;       // and the last place of it that may be read
    float gTurnMostY;
    float gPan;             // 0 to 1: the whole view turns fast
    uint  gWalkShown;       // mode 2: the walk to the new answer begins at what was on screen: 1 the frame before's (at t6), 2 this one's
    float gViewSpeed;       // how far the view goes a frame, on average over the picture, in pixels of 1080 rows
};

// One step alone, when it is compiled for it: what the others need is left out, and the GPU runs more of it at once.
#ifdef ONLY_MODE
static const uint gMode = ONLY_MODE;
#else
#define gMode gModeAsked
#endif

Texture2D<float4>   gHistEdit  : register(t0); // rgb: log2 edit, a: high-band confidence
Texture2D<float4>   gHistGuide : register(t1); // r: pseudo-linear depth, g: log2 luma of the frame
Texture2D<float4>   gColour    : register(t2); // the frame as the upscaler wrote it (or the full proxy)
Texture2D<float4>   gDepth     : register(t3);
Texture2D<float4>   gMotion    : register(t4);
Texture2D<float4>   gAux0      : register(t5); // per mode: NR result / L1 / small proxy / previous acc
Texture2D<float4>   gAux1      : register(t6); // per mode: L1 guide / small model answer
Texture2D<float4>   gAux2      : register(t7); // L2
Texture2D<float4>   gAux3      : register(t8); // L3
// Anti-ghosting. The fingerprint is what the frame looked like where and when the model computed the
// edit -- carried with the edit and never updated -- so a slow drift is caught as surely as a jump; the
// meta is the edit's age, how much of it is still believed, and how far it has travelled.
Texture2D<float4>   gHistPrint : register(t9);  // normalised log luma, log chroma r/g, b/g, surroundings
Texture2D<float4>   gExposure  : register(t10); // the game's 1x1 exposure, when it supplies one
Texture2D<float4>   gHistTarget : register(t11); // keyframe crossfade: the model's latest answer, carried
Texture2D<float4>   gHistMeta  : register(t12); // age (frames), validity, staleness (frames of motion), tap validity
Texture2D<float4>   gContext   : register(t13); // this frame's surroundings: normalised log luma, 1/4 size
Texture2D<float4>   gGuide0    : register(t14); // guided filter: half-size sums, or the coefficients a
Texture2D<float4>   gGuide1    : register(t15); // guided filter: half-size sums, or the coefficients b
Texture2D<float4>   gAux4      : register(t16); // L2 guide (log2 depth, log luma), for the same-surface fill
Texture2D<float4>   gAux5      : register(t17); // L3 guide
Texture2D<float4>   gContextPrev : register(t18); // anti pop-in: last frame's surroundings
Texture2D<float4>   gDilated   : register(t19); // per depth texel: the nearest surface's motion, uv (mode 16)
Texture2D<float4>   gRegNow    : register(t20); // mode 10: the 12 px tent of this frame's edit, quarter size
Texture2D<float4>   gRegPrev   : register(t21); // mode 10: the same of last frame's shown edit
Texture2D<float4>   gLaw       : register(t23); // how the model answers a change of light here (mode 21)
Texture2D<float4>   gStir      : register(t22); // where the light moves, one texel per corner of the 8x8 groups (mode 20)

RWTexture2D<float4> gOut0  : register(u0);
RWTexture2D<float4> gOut1  : register(u1);
RWTexture2D<float4> gOut2  : register(u2);
RWTexture2D<float4> gOut3  : register(u3);
RWTexture2D<float4> gOut4  : register(u4);
RWTexture2D<uint>   gStats : register(u5); // x: frame slot; y: 0 depth rejects, 1 fingerprint rejects, 2 motion (1/8 px)
RWTexture2D<float4> gOut6  : register(u6); // keyframe crossfade: the carried target, written
RWTexture2D<float4> gOut7  : register(u7); // anti-ghosting: the fingerprint, written
RWTexture2D<float4> gOut8  : register(u8); // anti-ghosting: the meta, written

SamplerState gLinear : register(s0);

static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);

// Every stored edit is clamped to 16x either way. The composition's own guard is far tighter on
// luminance, so this binds only on chroma outliers -- a near-black channel against a lit one -- and
// keeps one bad texel from becoming a firefly that the pyramid then spreads.
static const float kMaxEdit = 4.0;

float LinDepth(float d)
{
    // Proportional to view depth for either convention, without the projection: reversed-Z stores
    // near/z, a forward buffer stores roughly 1 - near/z. Only ratios of this are ever taken.
    return gDepthInverted != 0 ? 1.0 / max(d, 1e-7) : 1.0 / max(1.0 - d, 1e-7);
}

// The ratio floor, from the same white point the composition used on this very frame.
//
// It was paper white / 512 from the CPU's white point, which in a game that supplies its exposure is
// read back three frames late -- and Control's exposure swings by three orders of magnitude within a
// second after a cut. A floor a thousand times too small makes every ratio in the shadows explode:
// near-black pixels become black or bright, and with bands refreshing in turn they pop on and off.
// Reading the live exposure here, exactly as dlssnr.hlsl does, keeps the floor where the composition's
// own guard put it.
float ReadWhitePoint()
{
    float white = max(gEpsilon * 512.0, 1e-4);

    if (gUseGameExposure != 0)
    {
        const float e = gExposure.Load(int3(0, 0, 0)).r;

        if (e > 1e-6 && e < 1e6)
            white = clamp(gExposurePreMul / e, 0.01, 4096.0);
    }

    return white;
}

// Read once by each thread, at the start of CSMain: every light that is worked out asks for it, and it is a texture.
static float sWhite = 0.0;
float WhitePoint() { return sWhite; }

float Eps() { return WhitePoint() / 512.0; }

float LogLuma(float3 c) { return log2(dot(max(c, 0.0), kLuma) + Eps()); }

// --- Anti-ghosting ---------------------------------------------------------------------------------
//
// At long intervals the carried edit trails: validation compared each frame only with the one before it,
// so whatever drifted a little every frame -- a shadow sliding, debris without motion vectors, the light
// an object threw on the ground after it moved away -- never failed, and the low band was never rejected
// at all. Each switch below attacks one part of it; with GhostFlags at 0 none of this code runs.

static const uint kGhostPrint = 1u;
static const uint kGhostContext = 2u;
static const uint kGhostAging = 4u;
static const uint kGhostAgeNeutral = 8u;
static const uint kGhostGuided = 16u;
static const uint kGhostSurface = 32u;

bool Ghost(uint flag) { return (gGhostFlags & flag) != 0u; }

// Log luma against this frame's white point: the same surface reads the same whatever the exposure does.
float NormLogLuma(float3 c) { return LogLuma(c) - log2(WhitePoint()); }

// What the frame looks like at a pixel: normalised log luma and two log chroma ratios. Stored where the
// model computed the edit and carried with it, untouched, to be compared with the frame every frame.
// white is WhitePoint(), read once by the caller (it is a texture read).
float3 PrintOf(float3 c, float white)
{
    const float eps = white / 512.0;
    const float3 p = max(c, 0.0) + eps;
    return float3(log2(dot(p - eps, kLuma) + eps) - log2(white), log2(p.r / p.g), log2(p.b / p.g));
}

// This frame's surroundings at uv: the quarter-size mean, tent-filtered by four bilinear reads, so it
// moves smoothly with the content instead of snapping to a grid of blocks.
float ContextAt(float2 uv)
{
    return gContext.SampleLevel(gLinear, uv, 0).r;
}

// The same, of last frame's surroundings (the anti pop-in's "did the frame change here").
float ContextPrevAt(float2 uv)
{
    const float2 t = 0.5 / float2(max(gCtxW, 1u), max(gCtxH, 1u));
    return 0.25 * (gContextPrev.SampleLevel(gLinear, uv + float2(-t.x, -t.y), 0).r +
                   gContextPrev.SampleLevel(gLinear, uv + float2(t.x, -t.y), 0).r +
                   gContextPrev.SampleLevel(gLinear, uv + float2(-t.x, t.y), 0).r +
                   gContextPrev.SampleLevel(gLinear, uv + float2(t.x, t.y), 0).r);
}

// Full belief inside the tolerance, none at twice it: the same soft edge as the depth test, so a pixel
// sitting on the threshold does not flicker between the two.
float Soft(float d, float tol) { return saturate((2.0 * tol - d) / max(tol, 1e-4)); }

float Outside(float v, float lo, float hi) { return max(max(lo - v, v - hi), 0.0); }

// Whether the frame still looks like what the edit was computed for. The source is compared with the
// range this frame spans over the pixel's 3x3 neighbourhood rather than with the pixel alone, as TAA
// clamps its history: a sub-pixel shift, aliasing on fine detail or the bilinear read of the print stay
// inside that range; a shadow that moved, a particle, a surface that is no longer there do not.
float PrintMatch(float4 src, float3 lo, float3 hi, float contextNow)
{
    float m = Soft(Outside(src.x, lo.x, hi.x), gPrintTol);
    m *= Soft(max(Outside(src.y, lo.y, hi.y), Outside(src.z, lo.z, hi.z)), gPrintTol);

    // The surroundings: the light the model gave a patch of ground depended on what stood on it. When that
    // left, the patch itself did not change, but its neighbourhood did.
    if (Ghost(kGhostContext))
        m *= Soft(abs(contextNow - src.w), gContextTol);

    return m;
}

// How far, in stops, an edit may take a colour from its light. It was one, and every vivid colour lost some of its answer.
static const float kMaxTint = 3.0;

// An edit bounded to what the composition can actually produce: its luminance within the highlight
// guard (plus a little for the soft knee), its colour within a few stops of its luminance. Anything beyond
// is not a model verdict but a ratio against a near-black pixel, and carrying it is what flickers.
float3 ClampEdit(float3 e, float scale)
{
    const float limit = gMaxLumaEdit * max(scale, 1.0);
    const float l = dot(e, kLuma);
    const float lc = clamp(l, -limit, limit);
    e += lc - l;
    return clamp(e, lc - kMaxTint, lc + kMaxTint);
}

// Anti-flicker. Where the carried edit still belongs to this surface, a refresh may move its luminance
// by at most gStabilize stops. The model re-decides small things every run -- that is detail, and it
// passes -- but now and then it re-decides a dark patch by a stop or more and back again, which is
// the black popping. A limit on the step lets the first through and holds the second.
//
// Noise-aware: in a noisy area (path-traced shadows, Ray Reconstruction) the trust of neighbouring pixels
// hovers around the threshold, and with a switch and a hard clamp neighbours flipped between limited and
// not from frame to frame -- the limiter made a flicker of its own, worst at its default (0 never limits,
// a large value almost never binds). So it fades in with trust, and limits with a soft knee: small steps
// pass untouched, large ones are compressed toward the bound instead of cut at it.
float3 Stabilize(float3 fresh, float3 carried, float trust)
{
    if (gStabilize <= 0.0)
        return fresh;

    const float lf = dot(fresh, kLuma);
    const float lc = dot(carried, kLuma);

    if (gNoiseAware == 0)
    {
        if (trust < 0.5)
            return fresh;

        const float l = lc + clamp(lf - lc, -gStabilize, gStabilize);
        return fresh + (l - lf);
    }

    const float w = smoothstep(0.2, 0.8, trust);
    const float x = (lf - lc) / gStabilize;
    const float l = lc + gStabilize * x / sqrt(1.0 + x * x); // soft limit, tends to +-gStabilize
    return fresh + (l - lf) * w;
}

// The model's edit for one pixel, and whether to believe it. A model answer that is black where the
// frame is not is a failed evaluate (a band's first frame, a reset), not a verdict to carry for N frames.
float3 FreshEdit(float3 nr, float3 orig, out float ok)
{
    const float eps = Eps();
    nr = max(nr, 0.0);
    orig = max(orig, 0.0);

    const float lo = dot(orig, kLuma);
    const float ln = dot(nr, kLuma);
    ok = (lo > 8.0 * eps && ln < 0.05 * lo) ? 0.0 : 1.0;

    float3 e = log2((nr + eps) / (orig + eps));
    // One stop for a channel that is next to black before and after: there the ratio is noise. The more it has to show, the
    // more of the answer it keeps.
    const float l = dot(e, kLuma);
    const float3 most = lerp(1.0, kMaxTint, smoothstep(4.0 * eps, 24.0 * eps, max(nr, orig)));
    e = clamp(e, l - most, l + most);
    return ClampEdit(e, 1.0);
}

// The model's fresh edit at a pixel, with its eight neighbours' edits bounding its luminance.
//
// The model's characteristic failure in shadows is a speck: a few pixels it suddenly darkens by a stop
// or more while everything around them stays put, and next run they are back. An edit that is darker
// (or brighter) than every one of its neighbours is that speck, not structure -- a real edge has
// neighbours on its own side that agree with it -- so it is brought back to the range they span.
//
// nr is read from gAux0 at nrPos (band-local or frame coordinates), the frame from gColour at framePos.
float3 FreshEditAt(int2 framePos, int2 nrPos, int2 nrSize, out float ok)
{
    const float3 e = FreshEdit(gAux0.Load(int3(nrPos, 0)).rgb, gColour.Load(int3(framePos, 0)).rgb, ok);

    if (gDespeckle == 0)
        return e;

    float lo = 1e9, hi = -1e9;

    [unroll] for (int k = 0; k < 9; ++k)
    {
        if (k == 4)
            continue;

        const int2 o = int2(k % 3 - 1, k / 3 - 1);
        const int2 pn = clamp(nrPos + o, int2(0, 0), nrSize - 1);
        const int2 pf = clamp(framePos + o, int2(0, 0), int2(gWidth, gHeight) - 1);

        float okn;
        const float3 en = FreshEdit(gAux0.Load(int3(pn, 0)).rgb, gColour.Load(int3(pf, 0)).rgb, okn);

        if (okn > 0.5)
        {
            const float l = dot(en, kLuma);
            lo = min(lo, l);
            hi = max(hi, l);
        }
    }

    if (hi < lo)
        return e;

    const float l = dot(e, kLuma);
    const float lc = clamp(l, lo - 0.1, hi + 0.1);
    return e + (lc - l);
}


// What Clean turns found of this spot (DlssNr_Turn_Dx12.cpp, Measure): x the share of the carried detail that is still right, y 1
// where the surface moved in one piece, w 0 where something that stood in front has just moved away.
float4 TurnAt(Texture2D<float4> map, float2 uv)
{
    return map.SampleLevel(gLinear, min(uv * float2(gTurnScaleX, gTurnScaleY), float2(gTurnMostX, gTurnMostY)), 0);
}

// The distance the smoothing over time compares with: pushed out of its tolerance where the surface turned, so that nothing of
// the frames before is mixed in there.
float TurnedAway(float calm) { return 1.0 + gDepthTol * (1.6 - 0.6 * calm) * saturate((1.0 - calm) * 10.0); }

float RelDepthDiff(float a, float b) { return abs(a - b) / max(min(a, b), 1e-7); }

int2 DepthTexel(float2 uv)
{
    return clamp(int2(uv * float2(gDepthW, gDepthH)), int2(0, 0), int2(gDepthW, gDepthH) - 1);
}

int2 MotionTexel(float2 uv)
{
    return clamp(int2(uv * float2(gMotionW, gMotionH)), int2(0, 0), int2(gMotionW, gMotionH) - 1);
}

// Where this pixel was last frame, as an offset in uv.
//
// The vector is taken from the nearest surface in a 3x3 neighbourhood rather than the pixel itself,
// as every TAA does: at a silhouette the render-resolution vector under a display pixel can belong to
// the background while the pixel shows the foreground, and the foreground is the one that moved.
// The search below, for one depth texel. Every pixel that falls on the same depth texel gets the same
// answer, so mode 16 runs it once per texel per frame and the passes read the result.
float2 NearestSurfaceMotion(int2 c)
{
    int2 best = c;
    float bestLin = 3.4e38;

    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            const int2 t = clamp(c + int2(dx, dy), int2(0, 0), int2(gDepthW, gDepthH) - 1);
            const float l = LinDepth(gDepth.Load(int3(t, 0)).r);

            if (l < bestLin)
            {
                bestLin = l;
                best = t;
            }
        }
    }

    const float2 bestUv = (float2(best) + 0.5) / float2(gDepthW, gDepthH);
    const float2 mv = gMotion.Load(int3(MotionTexel(bestUv), 0)).xy * float2(gMvScaleX, gMvScaleY);
    return mv / float2(gMotionW, gMotionH);
}

float2 MotionUvOffset(float2 uv)
{
    // Read from this frame's precomputed field when it is there (mode 16), searched here otherwise -- the
    // same answer either way. A real branch: chosen with ?:, both were done for every motion wanted, nine reads of the
    // depth that nobody looked at.
    float2 motion;

    [branch] if (gDilatedReady != 0)
        motion = gDilated.Load(int3(DepthTexel(uv), 0)).xy;
    else
        motion = NearestSurfaceMotion(DepthTexel(uv));

    // Pre-SR works on the game's jittered render: each frame samples the scene a fraction of a pixel
    // elsewhere and the motion vectors leave that out, so the change of jitter is added here (0 after
    // the upscaler, where the frame is not jittered).
    return motion + float2(gJitterDeltaX, gJitterDeltaY);
}

// CacheAsync: where this pixel was on the frame the model last saw -- the motion chained since then by mode
// 5 (gAux3, in the game's units at the motion texture's resolution) -- read at the nearest surface, as above.
float2 AccumulatedUvOffset(int2 c)
{
    int2 best = c;
    float bestLin = 3.4e38;

    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            const int2 t = clamp(c + int2(dx, dy), int2(0, 0), int2(gDepthW, gDepthH) - 1);
            const float l = LinDepth(gDepth.Load(int3(t, 0)).r);

            if (l < bestLin)
            {
                bestLin = l;
                best = t;
            }
        }
    }

    const float2 bestUv = (float2(best) + 0.5) / float2(gDepthW, gDepthH);
    const float2 mv = gAux3.Load(int3(MotionTexel(bestUv), 0)).xy * float2(gMvScaleX, gMvScaleY);
    return mv / float2(gMotionW, gMotionH);
}

// The history at q, with each of the four bilinear taps admitted only if its depth agrees with this
// pixel's. Taps on another surface are dropped and the rest renormalised, so an edit never bleeds
// across a silhouette -- the foreground's verdict stays on the foreground.
struct History
{
    float3 edit;
    float confidence;
    float3 target;     // keyframe crossfade: the model's latest answer, reprojected like the shown edit
    float targetConfidence;
    float logLuma;
    float valid; // the fraction of the bilinear weight that passed, 0..1
    float4 print; // anti-ghosting: the source's fingerprint, carried
    float4 meta;  // anti-ghosting: age, validity, staleness, tap validity
    float3 shown; // soft refresh (capture only): last frame's edit on screen, at the same taps
};

// A history texture at uv q, Catmull-Rom filtered in five bilinear taps (the usual TAA arrangement).
float3 CatmullRom(Texture2D<float4> tex, float2 q)
{
    const float2 size = float2(gWidth, gHeight);
    const float2 samplePos = q * size;
    const float2 texPos1 = floor(samplePos - 0.5) + 0.5;
    const float2 f = samplePos - texPos1;

    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    const float2 w3 = f * f * (-0.5 + 0.5 * f);

    const float2 w12 = w1 + w2;
    const float2 offset12 = w2 / max(w12, 1e-6);

    const float2 tc0 = (texPos1 - 1.0) / size;
    const float2 tc3 = (texPos1 + 2.0) / size;
    const float2 tc12 = (texPos1 + offset12) / size;

    float3 r = 0.0;
    r += tex.SampleLevel(gLinear, float2(tc12.x, tc0.y), 0).rgb * (w12.x * w0.y);
    r += tex.SampleLevel(gLinear, float2(tc0.x, tc12.y), 0).rgb * (w0.x * w12.y);
    r += tex.SampleLevel(gLinear, float2(tc12.x, tc12.y), 0).rgb * (w12.x * w12.y);
    r += tex.SampleLevel(gLinear, float2(tc3.x, tc12.y), 0).rgb * (w3.x * w12.y);
    r += tex.SampleLevel(gLinear, float2(tc12.x, tc3.y), 0).rgb * (w12.x * w3.y);

    const float wsum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return r / max(wsum, 1e-6);
}

// Whether what the frame shows around here is what was seen around q a frame ago, although the game puts it at another
// distance. A window close by does that: its glass has a distance, what is behind it has the motion, and as the view passes
// by all of the garden behind it seemed to have come into view at once. The drawing tells: twenty-five spots that vary
// together. Where there is no drawing nothing is claimed. before: distance and light of the last frame.
// What the model lately did to this colour under this light, anywhere in the picture (the table of Fill new scenery), and how
// sure that is.
float4 KnownOf(float3 c)
{
    const float eps = Eps();
    c = max(c, 0.0) + eps;
    const float3 v = clamp(float3((log2(dot(c, kLuma) / eps) + 0.5) / 12.0, (log2(c.r / c.g) + 1.0) / 3.5,
                                  (log2(c.b / c.g) + 2.5) / 3.5) * 16.0 - 0.5, 0.0, 14.999);
    const int3 i = int3(v);
    const float3 f = v - i;
    float4 sum = 0.0;

    [loop] for (int k = 0; k < 8; ++k)
    {
        const int3 o = int3(k & 1, (k >> 1) & 1, k >> 2);
        const float3 b = lerp(1.0 - f, f, float3(o));
        const float4 e = gGuide1.Load(int3(i.x + o.x + (i.z + o.z) * 16, i.y + o.y, 0));
        sum += float4(e.rgb * e.a, e.a) * b.x * b.y * b.z;
    }

    return float4(sum.rgb / max(sum.a, 1e-4), sum.a);
}

float StillShown(Texture2D<float4> before, int2 here, float2 q)
{
    const int2 last = int2(gWidth, gHeight) - 1;
    const int2 there = int2(q * float2(gWidth, gHeight));
    const int apart = max((int) gHeight / 360, 1);
    float all = 1.0;

    // Close by, then wider: after a cut a spot may look like what was there by chance, not both.
    [loop] for (int ring = 0; ring < 2; ++ring)
    {
        float a = 0.0, b = 0.0, aa = 0.0, bb = 0.0, ab = 0.0;
        float2 sa = 0.0, sb = 0.0;

        [loop] for (int k = 0; k < 25; ++k)
        {
            const int2 g = int2((uint) k % 5, (uint) k / 5) - 2;
            const int2 o = g * apart * (ring == 0 ? 1 : 4);
            const float now = LogLuma(gColour.Load(int3(clamp(here + o, int2(0, 0), last), 0)).rgb);
            const float then = before.Load(int3(clamp(there + o, int2(0, 0), last), 0)).y;
            a += now;
            b += then;
            aa += now * now;
            bb += then * then;
            ab += now * then;
            sa += now * float2(g);
            sb += then * float2(g);
        }

        // Without their slope: in fog everything goes from light to dark alike.
        const float va = max(aa - a * a / 25.0 - dot(sa, sa) / 50.0, 0.0);
        const float vb = max(bb - b * b / 25.0 - dot(sb, sb) / 50.0, 0.0);
        const float drawn = smoothstep(0.02, 0.08, sqrt(min(va, vb) / 25.0));
        const float alike = (ab - a * b / 25.0 - dot(sa, sb) / 50.0) / sqrt(max(va * vb, 1e-8));
        all *= drawn * smoothstep(0.4, 0.7, alike) * (1.0 - smoothstep(1.0, 1.6, abs(a - b) / 25.0));

        if (all <= 0.0)
            break;
    }

    return all;
}

// there: the distances of the four texels around q, last frame.
History ReadHistory(float2 q, float4 there, float linC, float tol, float same)
{
    History h;
    h.edit = 0.0;
    h.confidence = 0.0;
    h.target = 0.0;
    h.targetConfidence = 0.0;
    h.logLuma = 0.0;
    h.valid = 0.0;
    h.print = 0.0;
    h.meta = 0.0;
    h.shown = 0.0;
    const bool readShown = gMode == 2 && gSoftRefresh != 0 && gTemporalValid != 0 && gWalkShown != 2;

    const float2 size = float2(gWidth, gHeight);
    const float2 pos = q * size - 0.5;
    const int2 i0 = (int2) floor(pos);
    const float2 f = pos - floor(pos);
    const int2 last = int2(gWidth, gHeight) - 1;

    // Full weight inside the tolerance, fading to none at twice it, so the decision does not
    // flicker for a surface sitting right on the threshold.
    const float4 wb = float4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y);
    const float4 rel = abs(there - linC) / max(min(there, linC), 1e-7);
    const float4 wd = max(saturate((2.0 * tol - rel) / max(tol, 1e-6)), same);
    const float4 w = wb * wd;
    const float allValid = min(min(wd.x, wd.y), min(wd.z, wd.w));
    const float wsum = dot(w, 1.0);

    if (wsum <= 1e-4)
        return h;

    const float4 share = w / wsum;
    h.logLuma = dot(share, gHistGuide.GatherGreen(gLinear, (float2(i0) + 1.0) / size).wzxy);
    float3 tlo = 1e9, thi = -1e9;
    float bestW = 0.0;
    int2 bestT = int2(0, 0);
    // Where all four taps are the same surface one filtered read of the shown edit is enough: what it loses in detail the
    // answer it walks to gives back below.
    const bool whole = allValid >= 1.0 && gCrossfadeOn != 0;

    [unroll] for (int k = 0; k < 4; ++k)
    {
        const int2 t = clamp(i0 + int2(k & 1, k >> 1), int2(0, 0), last);

        if (gCrossfadeOn != 0)
        {
            const float4 g4 = gHistTarget.Load(int3(t, 0));
            h.target += g4.rgb * share[k];
            h.targetConfidence += g4.a * share[k];
            tlo = min(tlo, g4.rgb);
            thi = max(thi, g4.rgb);
        }

        if (w[k] > bestW)
        {
            bestW = w[k];
            bestT = t;
        }
    }

    [branch] if (whole)
    {
        const float4 e = gHistEdit.SampleLevel(gLinear, q, 0);
        h.edit = e.rgb;
        h.confidence = e.a;

        [branch] if (readShown)
            h.shown = gAux1.SampleLevel(gLinear, q, 0).rgb;
    }
    else
    {
        [unroll] for (int m = 0; m < 4; ++m)
        {
            const int2 t = clamp(i0 + int2(m & 1, m >> 1), int2(0, 0), last);
            const float4 e = gHistEdit.Load(int3(t, 0));
            h.edit += e.rgb * share[m];
            h.confidence += e.a * share[m];

            [branch] if (readShown)
                h.shown += gAux1.Load(int3(t, 0)).rgb * share[m];
        }
    }

    // The fingerprint and the meta travel with the edit, read at its strongest valid tap: the fingerprint
    // is compared with a 3x3 range, which a pixel's worth of placement does not move, and two reads cost
    // a quarter of eight.
    if (gGhostFlags != 0u)
    {
        h.print = gHistPrint.Load(int3(bestT, 0));
        h.meta = gHistMeta.Load(int3(bestT, 0));
    }

    // Where all four taps are the same surface, the answer is read with Catmull-Rom instead of bilinear.
    // A bilinear read is a small blur, and one blur per carried frame adds up: the detail softened a
    // little more each frame and came back sharp when the model ran -- distant, fine things visibly
    // breathed at the refresh rate. Catmull-Rom keeps the detail; clamping it to the four taps' range
    // keeps its overshoot from inventing any. The edit on screen gets the same detail put back.
    //
    // Blended in by how surely all four are that surface, not switched at a threshold: on a thin, distant
    // thing that surety flickers from frame to frame, and a hard switch made its sharpness flicker with it.
    [branch] if (allValid > 0.0)
    {
        if (gCrossfadeOn != 0)
        {
            const float3 sharp = (clamp(CatmullRom(gHistTarget, q), tlo, thi) - h.target) * allValid;
            h.target += sharp;
            h.edit += sharp;
        }
        else
            h.edit = lerp(h.edit, CatmullRom(gHistEdit, q), allValid);
    }

    h.valid = saturate(wsum);
    return h;
}

float3 SrgbToLinear(float3 v)
{
    v = saturate(v);
    return lerp(v / 12.92, pow((v + 0.055) / 1.055, 2.4), step(0.04045, v));
}

float3 LinearToSrgb(float3 v)
{
    v = saturate(v);
    return lerp(v * 12.92, 1.055 * pow(max(v, 1e-8), 1.0 / 2.4) - 0.055, step(0.0031308, v));
}

// Scale a residual so the result cannot leave the unit cube, without changing its direction -- the
// same as the composition shader's, for the same reason.
float3 CubeScaleResidual(float3 P, float3 T)
{
    float3 d = T - P;
    float alpha = 1.0;

    [unroll] for (int c = 0; c < 3; ++c)
    {
        if (d[c] > 1e-6)
            alpha = min(alpha, (1.0 - P[c]) / d[c]);
        else if (d[c] < -1e-6)
            alpha = min(alpha, (0.0 - P[c]) / d[c]);
    }

    return P + saturate(alpha) * d;
}

// A coverage-weighted bilinear read of one pyramid level (rgb mean, a coverage). Plain bilinear
// would blend toward the zeros stored where nothing was valid.
float4 FetchLevel(Texture2D<float4> tex, uint2 size, float2 uv)
{
    const float2 pos = uv * float2(size) - 0.5;
    const int2 i0 = (int2) floor(pos);
    const float2 f = pos - floor(pos);

    float3 acc = 0.0;
    float wsum = 0.0;

    [unroll] for (int k = 0; k < 4; ++k)
    {
        const int2 o = int2(k & 1, k >> 1);
        const int2 t = clamp(i0 + o, int2(0, 0), int2(size) - 1);
        const float wb = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
        const float4 s = tex.Load(int3(t, 0));
        const float w = wb * s.a;
        acc += s.rgb * w;
        wsum += w;
    }

    return float4(wsum > 1e-6 ? acc / wsum : 0.0, wsum);
}

uint2 LevelSize(uint level)
{
    uint2 s = uint2(gWidth, gHeight);

    for (uint i = 0; i <= level; ++i)
        s = (s + 3u) / 4u;

    return s;
}

// --- The first pyramid level, built in the same pass that writes the history ---------------------
//
// An 8x8 group covers exactly 2x2 texels of a quarter-size level, so the reduction never leaves the
// group: each thread parks its weighted edit and guide in shared memory, and one thread per 4x4
// block sums them. That saves a full-resolution read of the history it just wrote.

groupshared float4 sEdit[64];  // rgb: w * edit, a: w
groupshared float2 sGuide[64]; // w * log2 depth, w * log2 luma
groupshared uint sRejected;
groupshared uint sRejectedPrint; // anti-ghosting: rejected by the fingerprint, not by depth
groupshared uint sMotion;        // the group's motion, in eighths of a pixel

// Anti-ghosting: this frame's fingerprint over the group and a one-pixel border (10x10), so each pixel's
// 3x3 range is nine reads of shared memory rather than nine of the frame.
groupshared float3 sPrint[100];

// The fresh edit's luma over the group and a one-pixel border, and whether the model answered there, for
// the despeckle: each pixel's eight neighbours are read here instead of computed again from the frame.
groupshared float2 sFresh[100];

// Mode 10: the edit's luma over the group and a one-pixel border, for its 3x3 variance.
groupshared float sEditLuma[100];

// How much the light of a place changed since last frame, or since the answer, that place followed where it went. On a lattice of eight by
// eight around the group, two pixels apart, one by each thread: whoever asks what changed around a pixel reads it here.
groupshared float sChanged[64];

float ChangeStep() { return 2.0 * max(gHeight / 1080.0, 1.0); }

float2 ChangeCorner(uint3 gid) { return floor((float2(gid.xy) * 8.0 + 0.5 - 3.0 * max(gHeight / 1080.0, 1.0)) / ChangeStep() + 0.5); }

// What a turn holds back of a change of the regional edit: more of the tint, which is seen at once, than of the light.
float3 HeldBack(float3 change)
{
    const float light = dot(change, kLuma);
    const float3 tint = change - light;
    const float most = max(abs(tint.r), max(abs(tint.g), abs(tint.b)));
    // In even steps where little is left, and a share of it where there is much.
    return light * (1.0 - saturate(max(0.22, 0.05 / max(abs(light), 1e-4)))) + tint * (1.0 - saturate(max(0.15, 0.04 / max(most, 1e-4))));
}

void LoadChanged(uint3 gid, uint3 gtid)
{
    const float2 size = float2(gWidth, gHeight);
    const int2 n = clamp(int2((ChangeCorner(gid) + float2(gtid.xy)) * ChangeStep()), int2(0, 0), int2(size) - 1);
    const float2 at = (float2(n) + 0.5) / size;
    const int2 t = clamp(int2((at + MotionUvOffset(at)) * size), int2(0, 0), int2(size) - 1);
    // Since last frame, or, in modes 1 and 2, since the answer: against the fingerprint it left.
    const float now = LogLuma(gColour.Load(int3(n, 0)).rgb);

    [branch] if (gMode == 10)
        sChanged[gtid.y * 8 + gtid.x] = now - gAux2.Load(int3(t, 0)).y;
    else
        sChanged[gtid.y * 8 + gtid.x] = now - log2(WhitePoint()) - gHistPrint.Load(int3(t, 0)).x;
}

// Whether a shadow or a light has just passed over this spot: everything within a few pixels got darker, or brighter,
// together, by more than the picture's own noise. Leaves and hair change too, but some pixels one way and some the other.
// drift: how much on the whole.
float SweptHere(uint3 gid, uint2 here, out float drift)
{
    const float2 corner = ChangeCorner(gid);
    float up = 0.0, down = 0.0;
    drift = 0.0;

    [unroll] for (int k = 0; k < 9; ++k)
    {
        const float2 o = k == 8 ? float2(0.0, 0.0) : float2(cos(k * 0.78539816), sin(k * 0.78539816)) * 3.0 * max(gHeight / 1080.0, 1.0);
        const int2 n = clamp(int2(floor((float2(here) + 0.5 + o) / ChangeStep() + 0.5 - corner)), int2(0, 0), int2(7, 7));
        const float d = sChanged[n.y * 8 + n.x];
        drift += d / 9.0;
        up += smoothstep(0.15, 0.35, d);
        down += smoothstep(0.15, 0.35, -d);
    }

    return smoothstep(2.0, 4.0, max(up, down)) * (1.0 - smoothstep(1.0, 2.0, min(up, down)));
}

// Mode 1 and 2: the nearest thing within reach of the group's hair test, last frame; one place of a lattice by each thread.
groupshared float sNear[64];
groupshared float sNearRow[8];
// What is looked at around the group, one place by each of its threads: the light that moves (four corners, sixteen places
// each), and what a spot in another light may borrow (a lattice fixed on the screen).
groupshared float4 sLearn[64];    // capture: the change of answer times the change of light, and the latter squared; the same of the tint
groupshared float4 sLend[64];     // rgb: the answer's edit there, a: how far it is to be believed
groupshared float2 sLendGuide[64]; // the light it was given for, log2 depth

void LoadFreshTile(uint3 gid, uint3 gtid)
{
    const int2 origin = int2(gid.xy) * 8 - 1;
    const uint li = gtid.y * 8 + gtid.x;

    [unroll] for (uint k = 0; k < 2; ++k)
    {
        const uint j = li + k * 64;

        if (j < 100)
        {
            const int2 t = clamp(origin + int2(j % 10, j / 10), int2(0, 0), int2(gWidth, gHeight) - 1);
            float ok;
            const float3 e = FreshEdit(gAux0.Load(int3(t, 0)).rgb, gColour.Load(int3(t, 0)).rgb, ok);
            sFresh[j] = float2(dot(e, kLuma), ok);
        }
    }
}

void LoadEditLumaTile(uint3 gid, uint3 gtid)
{
    const int2 origin = int2(gid.xy) * 8 - 1;
    const uint li = gtid.y * 8 + gtid.x;

    [unroll] for (uint k = 0; k < 2; ++k)
    {
        const uint j = li + k * 64;

        if (j < 100)
        {
            const int2 t = clamp(origin + int2(j % 10, j / 10), int2(0, 0), int2(gWidth, gHeight) - 1);
            sEditLuma[j] = dot(gAux0.Load(int3(t, 0)).rgb, kLuma);
        }
    }
}

// FreshEditAt for the capture, its neighbours from the tile above: the same result, a ninth of the work.
float3 FreshEditTiled(uint3 gtid, int2 pos, out float ok)
{
    const float3 e = FreshEdit(gAux0.Load(int3(pos, 0)).rgb, gColour.Load(int3(pos, 0)).rgb, ok);

    if (gDespeckle == 0)
        return e;

    float lo = 1e9, hi = -1e9;

    [unroll] for (int k = 0; k < 9; ++k)
    {
        if (k == 4)
            continue;

        const float2 n = sFresh[(gtid.y + k / 3) * 10 + gtid.x + k % 3];

        if (n.y > 0.5)
        {
            lo = min(lo, n.x);
            hi = max(hi, n.x);
        }
    }

    if (hi < lo)
        return e;

    const float l = dot(e, kLuma);
    const float lc = clamp(l, lo - 0.1, hi + 0.1);
    return e + (lc - l);
}

void LoadPrintTile(uint3 gid, uint3 gtid)
{
    const int2 origin = int2(gid.xy) * 8 - 1;
    const uint li = gtid.y * 8 + gtid.x;
    const float white = WhitePoint();

    [unroll] for (uint k = 0; k < 2; ++k)
    {
        const uint j = li + k * 64;

        if (j < 100)
        {
            const int2 t = clamp(origin + int2(j % 10, j / 10), int2(0, 0), int2(gWidth, gHeight) - 1);
            sPrint[j] = PrintOf(gColour.Load(int3(t, 0)).rgb, white);
        }
    }
}

void PrintRange(uint3 gtid, out float3 lo, out float3 hi)
{
    lo = 1e9;
    hi = -1e9;

    [unroll] for (uint k = 0; k < 9; ++k)
    {
        const float3 v = sPrint[(gtid.y + k / 3) * 10 + gtid.x + k % 3];
        lo = min(lo, v);
        hi = max(hi, v);
    }
}

void ReduceToFirstLevel(uint3 gtid, uint3 id, float w, float3 edit, float linC, float logLuma)
{
    const uint li = gtid.y * 8 + gtid.x;
    sEdit[li] = float4(edit * w, w);
    sGuide[li] = float2(log2(linC) * w, logLuma * w);

    GroupMemoryBarrierWithGroupSync();

    if ((gtid.x & 3u) == 0 && (gtid.y & 3u) == 0)
    {
        float4 e = 0.0;
        float2 g = 0.0;

        [unroll] for (uint y = 0; y < 4; ++y)
        {
            [unroll] for (uint x = 0; x < 4; ++x)
            {
                const uint j = (gtid.y + y) * 8 + gtid.x + x;
                e += sEdit[j];
                g += sGuide[j];
            }
        }

        const uint2 l1 = id.xy / 4u;
        const uint2 l1Size = LevelSize(0);

        if (l1.x < l1Size.x && l1.y < l1Size.y)
        {
            // Coverage is the fraction of the 16 pixels that carried weight, so a block half on a
            // disocclusion counts for half when the levels are combined.
            gOut3[l1] = float4(e.a > 1e-6 ? e.rgb / e.a : 0.0, e.a / 16.0);
            gOut4[l1] = float4(e.a > 1e-6 ? g / e.a : 0.0, 0.0, 0.0);
        }
    }
}

// The low band from the same surface only, for the anti-ghosting fill. Each pyramid level is read
// jointly-bilaterally -- more loosely the coarser it is -- from the coarsest to the finest, each finer
// level taking over where it has support. Where no level holds anything like this pixel there is no edit:
// borrowing another surface's light is how a character ended up wearing the wall behind them.
float3 SurfaceLow(float2 uv, float logD, float logL)
{
    float3 low = 0.0;
    float have = 0.0;

    [unroll] for (int lvl = 2; lvl >= 0; --lvl)
    {
        const uint2 size = LevelSize((uint) lvl);
        const float2 pos = uv * float2(size) - 0.5;
        const int2 i0 = (int2) floor(pos);
        const float2 f = pos - floor(pos);
        const float sd = 0.15 * (1.0 + lvl); // ~11% in depth at the first level
        const float sl = 1.0 * (1.0 + lvl);  // a stop of luma at the first level

        float3 acc = 0.0;
        float ws = 0.0;

        [unroll] for (int k = 0; k < 4; ++k)
        {
            const int2 o = int2(k & 1, k >> 1);
            const int2 t = clamp(i0 + o, int2(0, 0), int2(size) - 1);
            const float wb = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);

            float4 e;
            float2 g;

            if (lvl == 0)
            {
                e = gAux0.Load(int3(t, 0));
                g = gAux1.Load(int3(t, 0)).xy;
            }
            else if (lvl == 1)
            {
                e = gAux2.Load(int3(t, 0));
                g = gAux4.Load(int3(t, 0)).xy;
            }
            else
            {
                e = gAux3.Load(int3(t, 0));
                g = gAux5.Load(int3(t, 0)).xy;
            }

            const float dd = (g.x - logD) / sd;
            const float dl = (g.y - logL) / sl;
            const float w = wb * e.a * exp(-(dd * dd + dl * dl));
            acc += e.rgb * w;
            ws += w;
        }

        const float a = saturate(ws * 4.0);
        low = lerp(low, ws > 1e-6 ? acc / ws : low, a);
        have = lerp(have, 1.0, a);
    }

    return low * have;
}

// How much the light of this spot changed since the model's last answer about it, over a few pixels: log2, this frame's
// fingerprints against the carried one. y and z: its tint, red and blue against green.
// What is learned lies on shelves, one above the other in one texture: a place of the picture on one of them, never read
// across the edge between two.
float2 Shelf(float2 uv, float shelf, float shelves)
{
    return float2(uv.x, (shelf + clamp(uv.y, 0.5 / 54.0, 53.5 / 54.0)) / shelves);
}

float3 LightChange(uint3 gtid, float2 q)
{
    float3 now = 0.0;

    [unroll] for (int k = 0; k < 9; ++k)
        now += sPrint[(gtid.y + k / 3) * 10 + gtid.x + k % 3] / 9.0;

    const float2 t = 1.0 / float2(gWidth, gHeight);
    const float3 then = 0.25 * (gHistPrint.SampleLevel(gLinear, q + float2(-t.x, -t.y), 0).xyz + gHistPrint.SampleLevel(gLinear, q + float2(t.x, -t.y), 0).xyz +
                                gHistPrint.SampleLevel(gLinear, q + float2(-t.x, t.y), 0).xyz + gHistPrint.SampleLevel(gLinear, q + float2(t.x, t.y), 0).xyz);
    return clamp(now - then, -3.0, 3.0);
}

// Mode 20, one texel per corner of the 8x8 groups. How much the light moves somewhere around it, up to some 120 pixels
// away. The model lifts the inside of a shadow by how far its edge is: when the shadow moves, its answer changes all
// through it, where the game's own picture did not change at all.
// x: since the model's last answer (the fingerprint's surroundings), y: since last frame.
float2 StirredAt(float2 corner)
{
    const float2 size = float2(gWidth, gHeight);
    const bool answered = gHistValid != 0 && Ghost(kGhostPrint) && Ghost(kGhostContext);
    float2 sum = 0.0;
    float2 first = 0.0, last = 0.0;

    // A shadow or a lamp changes places side by side the same way. Leaves change them one up, one down.
    // All sixteen are read at once, as in DriftAt.
    float2 places[16], places0[16];
    float lights[16], far0[16], far1[16];
    float2 lights0[16];
    uint n;

    [unroll] for (n = 0; n < 16; ++n)
    {
        const float angle = (n + (n >> 3) * 0.5) * 0.78539816;
        places[n] = (corner + float2(cos(angle), sin(angle)) * (n < 8 ? 40.0 : 120.0) * size.y / 1080.0) / size;
    }

    [branch] if (gDilatedReady != 0)
    {
        [unroll] for (n = 0; n < 16; ++n)
            places0[n] = places[n] + gDilated.Load(int3(DepthTexel(places[n]), 0)).xy + float2(gJitterDeltaX, gJitterDeltaY);
    }
    else
    {
        [loop] for (n = 0; n < 16; ++n)
            places0[n] = places[n] + MotionUvOffset(places[n]);
    }

    [unroll] for (n = 0; n < 16; ++n)
    {
        lights[n] = gContext.SampleLevel(gLinear, places[n], 0).r;
        lights0[n] = float2(answered ? gHistPrint.SampleLevel(gLinear, places0[n], 0).w : 0.0, gContextPrev.SampleLevel(gLinear, places0[n], 0).r);
        far0[n] = LinDepth(gDepth.Load(int3(DepthTexel(places[n]), 0)).r);
        far1[n] = gHistGuide.Load(int3(places0[n] * size, 0)).x;
    }

    [loop] for (uint tap = 0; tap < 16; ++tap)
    {
        const float2 there = places[tap], was = places0[tap];
        float2 one = 0.0;

        if (all(there >= 0.0) && all(there <= 1.0) && all(was >= 0.0) && all(was <= 1.0))
        {
            const float now = lights[tap];
            const float2 before = lights0[tap];
            // The same surface on both: somebody who moved, or the scenery behind him, is no light.

            if (RelDepthDiff(far1[tap], far0[tap]) < 0.08)
                one = (before != 0.0 ? 1.0 : 0.0) * smoothstep(float2(0.3, 0.15), float2(0.7, 0.4), abs(now - before)) *
                            (tap < 8 ? 0.6 : 0.5) * (now < before ? -1.0 : 1.0);
        }

        // Two rings of eight: each place with the one before, and the last with the first.
        const float2 beside = (tap & 7) == 0 ? 0.0 : last;
        sum += one * beside > 0.0 ? min(abs(one), abs(beside)) * 2.0 : 0.0;
        first = (tap & 7) == 0 ? one : first;

        if ((tap & 7) == 7)
            sum += one * first > 0.0 ? min(abs(one), abs(first)) * 2.0 : 0.0;

        sum += abs(one) * 0.2;
        last = one;
    }

    return saturate(sum);
}

float2 StirSize() { return float2((gWidth + 7) / 8 + 1, (gHeight + 7) / 8 + 1); }

float2 StirAt(uint2 id) { return gStir.SampleLevel(gLinear, ((float2(id) + 0.5) / 8.0 + 0.5) / StirSize(), 0).xy; }

// Plainly, or not at all: leaves and water stir a little everywhere, and there it would only beat with the model.
float StirredHere(float stir) { return smoothstep(0.6, 1.0, stir); }
float StirredWell(float stir) { return smoothstep(0.3, 0.8, stir); }

// The lattice of what can be borrowed: eight by eight places around the group, at the answer's own coordinates (q).
float2 LendPlace(uint3 gid, uint k)
{
    const float step = 56.0 * gHeight / 1080.0;
    return (floor((float2(gid.xy) * 8.0 + 4.0) / step) + float2(k & 7, k >> 3) - 3.0) * step;
}

void LoadLend(uint3 gid, uint3 gtid)
{
    const uint me = gtid.y * 8 + gtid.x;
    const int2 t = int2(LendPlace(gid, me));
    float4 lent = 0.0;
    float2 guide = 0.0;

    if (all(t >= 0) && all(t < int2(gWidth, gHeight)))
    {
        lent = float4(gHistTarget.Load(int3(t, 0)).rgb, saturate(gHistMeta.Load(int3(t, 0)).y));
        guide = float2(gHistPrint.Load(int3(t, 0)).x, log2(max(gHistGuide.Load(int3(t, 0)).x, 1e-7)));
    }

    sLend[me] = lent;
    sLendGuide[me] = guide;
}

// ---- Where the light goes (mode 22) -------------------------------------------------------------------------------------
//
// The game says how the ground moves, not how a shadow on it does. So this frame's surroundings are held against the last
// frame's, once the game's own motion is taken out: what still moves is the light. One place per 8x8 pixels; a shadow goes a
// few pixels from a frame to the next, which is easily followed, and what it has gone since the model answered adds up.
//
// xy: from here to where this light was when the model answered, zw: last frame alone; both parts of the screen.
#define gDriftBefore gHistEdit // in mode 22
#define gDrift gGuide0        // in mode 24
#define gSeekBefore gGuide1   // in mode 24

float2 DriftSize() { return float2((gWidth + 7) / 8, (gHeight + 7) / 8); }

float4 DriftAt(uint2 id)
{
    const float2 size = float2(gWidth, gHeight);
    const float2 uv = (float2(id) * 8.0 + 4.0) / size;
    const float2 was = uv + MotionUvOffset(min(uv, 1.0 - 0.5 / size));

    if (gHistValid == 0 || any(uv >= 1.0) || any(was <= 0.0) || any(was >= 1.0))
        return 0.0;

    const float2 grid = DriftSize() * 8.0 / size; // the last cells may reach over the edge
    const float2 step = 3.0 * size.y / 1080.0 / size;
    const float here = LinDepth(gDepth.Load(int3(DepthTexel(uv), 0)).r);
    const float4 before = gSince > 1.5 ? gDriftBefore.SampleLevel(gLinear, was / grid, 0) : float4(0.0, 0.0, gDriftBefore.SampleLevel(gLinear, was / grid, 0).zw);
    float now[25];
    float weight[25];
    float still = 0.0, total = 0.0;
    float2 some = 0.0; // the same, of the few places the guesses are told by
    int k;

    // Few threads and long rows of readings: asked for one after the other, each waits for the one before, and the whole card
    // with it. So every loop here asks for all it needs at once.
    [unroll] for (k = 0; k < 25; ++k)
    {
        const float2 o = float2(k % 5 - 2, k / 5 - 2) * step;
        const float2 a = uv + o, b = was + o;
        const float far = LinDepth(gDepth.Load(int3(DepthTexel(a), 0)).r);
        const float farBefore = gHistGuide.Load(int3(b * size, 0)).x;
        const float lit = gContext.SampleLevel(gLinear, a, 0).r;
        const float litBefore = gContextPrev.SampleLevel(gLinear, b, 0).r;

        // Of the same surface, on both.
        weight[k] = any(a <= 0.0) || any(a >= 1.0) || any(b <= 0.0) || any(b >= 1.0) || RelDepthDiff(far, here) > 0.2 ||
                            RelDepthDiff(farBefore, here) > 0.2
                        ? 0.0
                        : 1.0;
        now[k] = lit * weight[k];
        const float d = clamp(lit - litBefore, -1.5, 1.5) * weight[k];
        still += d * d;
        total += weight[k];

        if (k % 3 == 0)
            some += float2(d * d, weight[k]);
    }

    still /= max(total, 1.0);

    // Nothing moves, or too little is known: it is where it was.
    if (total < 8.0 || still < 0.0006)
        return float4(before.xy, 0.0, 0.0);

    // First guesses: nowhere, as on the frame before, here and beside, and a few places around.
    float2 best = 0.0;
    float nearest = some.x / max(some.y, 1.0);
    int c;
    float2 guesses[13];

    [unroll] for (c = 0; c < 13; ++c)
    {
        if (c < 5)
        {
            const float2 beside = c == 0 ? 0.0 : float2(c == 1 ? 2.0 : c == 2 ? -2.0 : 0.0, c == 3 ? 2.0 : c == 4 ? -2.0 : 0.0);
            guesses[c] = gDriftBefore.SampleLevel(gLinear, was / grid + beside / DriftSize(), 0).zw;
        }
        else
            guesses[c] = float2(cos((c - 5) * 0.78539816), sin((c - 5) * 0.78539816)) * step * 5.0;
    }

    [unroll] for (c = 0; c < 13; ++c)
    {
        const float2 guess = guesses[c];
        float apart = 0.0;

        [unroll] for (k = 0; k < 25; k += 3)
        {
            const float d = clamp(now[k] - gContextPrev.SampleLevel(gLinear, was + guess + float2(k % 5 - 2, k / 5 - 2) * step, 0).r, -1.5, 1.5);
            apart += d * d * weight[k];
        }

        apart = apart / max(some.y, 1.0) * 1.05;

        if (apart < nearest)
        {
            nearest = apart;
            best = guess;
        }
    }

    // From there, down the slope.
    float3 slope = float3(0.002, 0.002, 0.0);
    float2 grad[25];

    [unroll] for (k = 0; k < 25; ++k)
    {
        // One reading each way, a little ahead: with the one of the patch that tells how it slopes.
        const float2 a = uv + float2(k % 5 - 2, k / 5 - 2) * step;
        grad[k] = float2(gContext.SampleLevel(gLinear, a + float2(step.x, 0.0), 0).r, gContext.SampleLevel(gLinear, a + float2(0.0, step.y), 0).r) - now[k];
        slope += float3(grad[k] * grad[k], grad[k].x * grad[k].y) * weight[k];
    }

    const float det = slope.x * slope.y - slope.z * slope.z;
    float2 at = best;
    nearest = 1e9;

    [loop] for (int turn = 0; turn < 3; ++turn)
    {
        float2 pull = 0.0;
        float apart = 0.0;

        [unroll] for (k = 0; k < 25; ++k)
        {
            const float d = clamp(now[k] - gContextPrev.SampleLevel(gLinear, was + at + float2(k % 5 - 2, k / 5 - 2) * step, 0).r, -1.5, 1.5) * weight[k];
            apart += d * d;
            pull += grad[k] * d;
        }

        apart /= total;

        if (apart < nearest)
        {
            nearest = apart;
            best = at;
        }

        const float2 go = clamp(float2(slope.y * pull.x - slope.z * pull.y, slope.x * pull.y - slope.z * pull.x) / max(det, 1e-8), -2.0, 2.0);
        at = at + go * step;
    }

    // It has to explain most of what changed. Leaves and flickering lamps go nowhere.
    if (nearest > 0.8 * still || length(best / step) > 24.0)
        return float4(before.xy, 0.0, 0.0);

    const float2 on = was + best;
    return float4(best + (gSince > 1.5 ? gDriftBefore.SampleLevel(gLinear, on / grid, 0).xy : 0.0), best);
}

// Mode 24, one place for every three by three pixels: where around it was lit, when the model answered, as it is lit here now.
// xy: from here to there, 0 where nothing changed; z: how far to go by it; w: how unlike this place it still is.
float4 SeekAt(uint2 id)
{
    const float2 size = float2(gWidth, gHeight);
    const float unit = size.y / 1080.0;
    const float2 uv = min((float2(id) * 3.0 + 1.5) / size, 1.0 - 0.5 / size);
    const float2 q = uv + MotionUvOffset(uv);

    if (gHistValid == 0 || any(q <= 0.0) || any(q >= 1.0))
        return 0.0;

    const float white = log2(WhitePoint());
    const float linC = LinDepth(gDepth.Load(int3(DepthTexel(uv), 0)).r);
    float around[5];
    float2 spot[5];
    float stays = 0.0; // how unlike this place is to what it was itself
    float2 signs = 0.0;
    uint k;

    [unroll] for (k = 0; k < 5; ++k)
    {
        spot[k] = k == 0 ? float2(0.0, 0.0) : float2(cos(k * 1.57079633), sin(k * 1.57079633)) * ((k & 1) != 0 ? 1.0 : 1.6) * 3.0 * unit / size;
        around[k] = LogLuma(gColour.SampleLevel(gLinear, clamp(uv + spot[k], 0.5 / size, 1.0 - 0.5 / size), 0).rgb) - white;
        const float d = clamp(around[k] - gHistPrint.SampleLevel(gLinear, q + spot[k], 0).x, -2.0, 2.0);
        stays += d * d / 5;
        signs += float2(max(d, 0.0), max(-d, 0.0));
    }

    // Too little changed for it to count below, or, among leaves, some up and some down.
    if (stays < 0.01 || min(signs.x, signs.y) > 0.4 * max(max(signs.x, signs.y), 0.01) || RelDepthDiff(gHistGuide.Load(int3(int2(q * size), 0)).x, linC) > 0.1)
        return 0.0;

    const float2 cells = uv * size / 8.0;
    float nearest = stays;
    float2 best = q;

    // On the frame before, the same was found for where this light was then: from there it has only gone on by a frame. That
    // is nearly always it. Else what mode 22 says, around the best so far, and all around, thinly, other places every frame.
    // Four rounds, each asking for all its places at once: one after the other, they waited for one another.
    [loop] for (uint turn = 0; turn < 4 && nearest > 0.003; ++turn)
    {
        float2 places[6];
        uint n;

        [branch] if (turn == 0)
        {
            const float2 before = q + gDrift.SampleLevel(gLinear, cells / DriftSize(), 0).zw;
            const float2 at = before + (gSince > 1.5 ? gSeekBefore.Load(int3(clamp(int2(before * size / 3.0), int2(0, 0), int2((gWidth + 2) / 3, (gHeight + 2) / 3) - 1), 0)).xy : 0.0);

            [unroll] for (n = 0; n < 6; ++n)
                places[n] = n == 0 ? at : -1.0;
        }
        else if (turn == 1)
        {
            [unroll] for (n = 0; n < 6; ++n)
                places[n] = n < 4 ? q + gDrift.Load(int3(clamp(int2(floor(cells - 0.5)) + int2(n & 1, n >> 1), int2(0, 0), int2(DriftSize()) - 1), 0)).xy : -1.0;
        }
        else
        {
            [unroll] for (n = 0; n < 6; ++n)
            {
                const float m = n * 4 + (gFrameIndex & 3u);
                places[n] = turn == 2 ? best + float2(cos((n + 5) * 2.39996323), sin((n + 5) * 2.39996323)) * ((n & 1) == 0 ? 4.0 : 1.8) * unit / size
                                      : q + float2(cos(m * 2.39996323), sin(m * 2.39996323)) * sqrt((m + 0.5) / 24.0) * 26.0 * unit / size;
            }
        }

        float behind[6];
        float unlike[6];

        [unroll] for (n = 0; n < 6; ++n)
        {
            behind[n] = gHistGuide.Load(int3(int2(places[n] * size), 0)).x;
            unlike[n] = turn == 3 ? 0.05 * (n * 4 + (gFrameIndex & 3u) + 0.5) / 24.0 : 0.0;

            [unroll] for (k = 0; k < 5; ++k)
            {
                const float d = min(abs(gHistPrint.SampleLevel(gLinear, places[n] + spot[k], 0).x - around[k]), 2.0);
                unlike[n] += d * d / 5;
            }
        }

        [unroll] for (n = 0; n < 6; ++n)
        {
            if (all(places[n] >= 0.0) && all(places[n] < 1.0) && RelDepthDiff(behind[n], linC) <= 0.1 && unlike[n] < nearest)
            {
                nearest = unlike[n];
                best = places[n];
            }
        }
    }

    // How far to go by it. It has to explain what changed, and well; among leaves some get lighter and some darker, and there is nothing.
    const float trust = smoothstep(0.01, 0.04, stays - nearest) * (1.0 - smoothstep(0.1, 0.3, nearest)) *
                        (1.0 - smoothstep(0.15, 0.4, min(signs.x, signs.y) / max(max(signs.x, signs.y), 0.01)));
    return float4(best - q, trust, nearest);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    const bool inside = id.x < gWidth && id.y < gHeight;
    const float2 uv = (float2(id.xy) + 0.5) / float2(max(gWidth, 1u), max(gHeight, 1u));
    sWhite = ReadWhitePoint();

    if (gMode == 11)
    {
        // Pre-SR: the game's render-resolution colour, read where DLSS would read it, into the texture
        // the pass rewrites and DLSS is then handed instead. Nothing of the game's own is written.
        if (inside)
            gOut0[id.xy] = gColour.Load(int3(id.xy, 0));

        return;
    }

    if (gMode == 0)
    {
        if (id.x == 0 && id.y < 3u)
            gStats[uint2(gStatsSlot, id.y)] = 0u;

        return;
    }

    // Mode 10's 3x3 variance reads its tile; every thread of the group loads it before any may leave.
    if (gMode == 10)
    {
        LoadEditLumaTile(gid, gtid);

        [branch] if (gTemporalValid != 0 && gLowTemporal > 0.0)
            LoadChanged(gid, gtid);

        GroupMemoryBarrierWithGroupSync();
    }

    // Mode 16: the distances of the group and a border of one texel, each read once.
    if (gMode == 16)
    {
        const int2 last = int2(gDepthW, gDepthH) - 1;

        [unroll] for (uint k = 0; k < 2; ++k)
        {
            const uint j = gtid.y * 8 + gtid.x + k * 64;

            if (j < 100)
                sEditLuma[j] = LinDepth(gDepth.Load(int3(clamp(int2(gid.xy) * 8 - 1 + int2(j % 10, j / 10), int2(0, 0), last), 0)).r);
        }

        GroupMemoryBarrierWithGroupSync();
    }

    // Reproject (1) and capture (2) share the history read and the shared-memory reduction, so no
    // thread may leave before the barrier inside it -- out-of-range threads contribute zero weight.
    if (gMode == 1 || gMode == 2)
    {
        if (gtid.x == 0 && gtid.y == 0)
        {
            sRejected = 0u;
            sRejectedPrint = 0u;
            sMotion = 0u;
        }

        if (Ghost(kGhostPrint) || gNoiseAware != 0)
            LoadPrintTile(gid, gtid);

        if (gMode == 2 && gDespeckle != 0)
            LoadFreshTile(gid, gtid);

        [branch] if (gHistValid != 0 && Ghost(kGhostPrint))
            LoadChanged(gid, gtid);

        const bool stir = gStirReady != 0 && gHistValid != 0 && gTestB < 0.5 && Ghost(kGhostContext) && Ghost(kGhostPrint);
        const float stirred = stir ? StirAt(id.xy).x : 0.0;

        // Only a group with something to lend to gathers it: most of the picture, most of the time, has nothing.
        [branch] if (gMode == 1 && stir)
        {
            const float4 corners = gStir.GatherRed(gLinear, float2(gid.xy + 1) / StirSize());

            [branch] if (any(corners > 0.3))
                LoadLend(gid, gtid);
        }

        {
            const float2 size = float2(gWidth, gHeight);
            const float2 middle = (float2(gid.xy) * 8.0 + 4.0) / size;
            const float2 from = (middle + MotionUvOffset(min(middle, 1.0 - 0.5 / size))) * size;
            const float2 t = from + (float2(gtid.xy) - 3.5) * (7.0 + 41.0 * size.y / 1080.0) / 7.0;
            sNear[gtid.y * 8 + gtid.x] = any(t < 0.0) || any(t >= size) ? 1e9 : gHistGuide.Load(int3(t, 0)).x;
        }

        GroupMemoryBarrierWithGroupSync();

        // The nearest of all: of each row by its first thread, then of the rows.
        if (gtid.x == 0)
        {
            float least = sNear[gtid.y * 8];

            [unroll] for (uint n0 = 1; n0 < 8; ++n0)
                least = min(least, sNear[gtid.y * 8 + n0]);

            sNearRow[gtid.y] = least;
        }

        GroupMemoryBarrierWithGroupSync();

        float nearest = sNearRow[0];

        [unroll] for (uint n1 = 1; n1 < 8; ++n1)
            nearest = min(nearest, sNearRow[n1]);

        float w = 0.0;
        float4 learned = 0.0;
        float3 edit = 0.0;
        float linC = 1.0;
        float logLuma = 0.0;

        if (inside)
        {
            const float4 colour = gColour.Load(int3(id.xy, 0));
            linC = LinDepth(gDepth.Load(int3(DepthTexel(uv), 0)).r);
            logLuma = LogLuma(colour.rgb);

            const float depthTol = gDepthTol;
            const float colourTol = max(gColourTol, 1e-3);

            const float2 q = uv + MotionUvOffset(uv);
            const bool onScreen = all(q >= 0.0) && all(q <= 1.0);

            History h = (History) 0;

            if (gHistValid != 0 && onScreen)
            {
                float same = 0.0;
                const float2 at = q * float2(gWidth, gHeight) - 0.5;
                const float4 there = gHistGuide.GatherRed(gLinear, (floor(at) + 1.0) / float2(gWidth, gHeight)).wzxy;
                const float last = there[(frac(at.x) >= 0.5 ? 1 : 0) + (frac(at.y) >= 0.5 ? 2 : 0)];

                [branch] if (gTestB < 0.5 && RelDepthDiff(last, linC) > depthTol)
                    same = StillShown(gHistGuide, int2(id.xy), q);

                h = ReadHistory(q, there, linC, depthTol, same);
            }

            // Hair, beside somebody: the game's distances stop short of it, so its strands count as the scenery behind, and
            // when the view turns their edit went with that. What the frame shows there gives the strands away -- they are
            // light on a dark wall, and gone the frame after -- but not the few pixels beside them, which show the wall
            // already and still have the glow the model drew around the hair: a thin copy of the outline, on every frame.
            // So where a strand stood beside this pixel and has left, the pixel starts again too.
            bool besideHair = false;

            [branch] if (h.valid > 0.0 && nearest <= linC * 0.6)
            {
                const float2 size = float2(gWidth, gHeight);
                const float px = size.y / 1080.0;
                bool stood = false;

                [unroll] for (int s = 0; s < 8; ++s)
                {
                    const float2 o = float2(cos(s * 0.78539816), sin(s * 0.78539816)) * 20.0 * px;
                    const int2 t = int2(q * size + o);

                    if (any(t < 0) || any(t >= int2(size)) || gHistGuide.Load(int3(t, 0)).x > linC * 0.6)
                        continue;

                    // Not a branch before a far hill: that turns with it. Somebody stays about where he was on the screen.
                    const float2 there = (float2(t) + 0.5) / size;
                    const float2 apart = (MotionUvOffset(there) - (q - uv)) * size;

                    if (LinDepth(gDepth.Load(int3(DepthTexel(there), 0)).r) < linC * 0.6 &&
                        length(apart) > max(1.5, 0.5 * length((q - uv) * size)))
                        stood = true;
                }

                [branch] if (stood)
                {
                    float2 most = 0.0;

                    [unroll] for (int s = 0; s < 16; ++s)
                    {
                        const float2 o = float2(cos(s * 0.78539816 + (s >> 3) * 0.39), sin(s * 0.78539816 + (s >> 3) * 0.39)) *
                                         (s < 8 ? 3.0 : 8.0) * px;
                        const int2 t = clamp(int2(q * size + o), int2(0, 0), int2(size) - 1);
                        const int2 n = clamp(int2(float2(id.xy) + 0.5 + o), int2(0, 0), int2(size) - 1);
                        const float2 then = gHistGuide.Load(int3(t, 0)).xy;

                        // Somebody there on either frame is not a strand: his own outline is Clean turns' business.
                        if (RelDepthDiff(then.x, linC) < 0.15)
                            most[s >> 3] = max(most[s >> 3], abs(then.y - LogLuma(gColour.Load(int3(n, 0)).rgb)));
                        else if (then.x < linC * 0.6 && s < 8)
                            most.x = 1.0; // his own edge: a mix of the two
                    }

                    besideHair = max(most.x, most.y) > 0.5;
                }

                if (besideHair)
                {
                    h.valid = 0.0;
                    h.confidence = 0.0;
                    h.targetConfidence = 0.0;
                }
            }

            // A shadow that slides over a wall has no motion of its own: the wall's says that nothing moved, and the edit made
            // for the lit wall stayed on it in the shade, and the other way round -- a pale copy of the shadow behind it.
            // Where one has passed since the answer, that answer is no longer about this picture. Until the next one, the
            // edit is that of the same surface around, where it is lit as this spot is now; the next is taken whole.
            float swept = 0.0;
            float drift = 0.0;
            const float lending = StirredWell(stirred);

            // Between two answers only what is lent depends on it.
            [branch] if (h.valid > 0.0 && gTestB < 0.5 && Ghost(kGhostPrint) && (gMode == 2 || lending > 0.0))
                swept = SweptHere(gid, id.xy, drift);

            // Colour: the same surface should look roughly the same. A leaf that swayed, a particle,
            // water: the frame under the edit is no longer the frame it was computed for. This
            // rejects only the high band -- the low band is a property of the region, and survives.
            float colourDiff = abs(logLuma - h.logLuma);

            // Noise-aware: last frame's value against the range this frame spans over the 3x3 neighbourhood,
            // as TAA clamps its history. Noise and sub-pixel shimmer stay inside the range; a surface that
            // really changed does not. Against the pixel alone, the noise of path-traced shadows failed the
            // test every frame, so the carried detail was dimmed every other frame -- thinner shadows that
            // flickered at half the frame rate.
            if (gNoiseAware != 0)
            {
                float3 nlo, nhi;
                PrintRange(gtid, nlo, nhi);
                const float logWhite = log2(WhitePoint());
                colourDiff = Outside(h.logLuma - logWhite, nlo.x, nhi.x);
            }


            // Anti-ghosting. The fingerprint: does the frame still look like what the edit was computed
            // for? Its verdicts multiply and only a model run restores them, so an edit rejected once stays
            // rejected instead of flickering back.
            float3 printNow = 0.0;
            float contextNow = 0.0;
            float match = 1.0;

            if (Ghost(kGhostPrint))
            {
                printNow = sPrint[(gtid.y + 1) * 10 + gtid.x + 1];
                contextNow = Ghost(kGhostContext) ? ContextAt(uv) : 0.0;

                float3 lo, hi;
                PrintRange(gtid, lo, hi);

                if (gHistValid != 0 && onScreen)
                    match = PrintMatch(h.print, lo, hi, contextNow);
            }

            // What the model makes of a shadow or a lamp differs from scene to scene: one it all but wipes out, another it
            // leaves alone. Each answer shows it, where the light changed since the one before; between two, the answer is
            // corrected by as much for the light that has changed since. Among leaves it learns that nothing follows from it.
            float shift = 0.0;
            float2 tint = 0.0;
            float shifted = 0.0;

            [branch] if (gLawReady != 0 && h.valid > 0.0 && gTestB < 0.5 && Ghost(kGhostPrint) && gHistValid != 0)
            {
                const float3 change = LightChange(gtid, q);
                shift = change.x;
                tint = change.yz;
                shifted = max(smoothstep(0.04, 0.12, abs(shift)), smoothstep(0.04, 0.12, max(abs(tint.x), abs(tint.y))));
            }

            // The answer is taken whole as far around as the shadow's passing changed it. Until then, where that is plain, all
            // of it is lent the edit of what is lit alike, or the edge it had stays inside it as a pale line.
            if (stir && h.valid > 0.0)
                swept = max(swept, StirredHere(stirred));

            // As the model gave it. It goes on untouched: lent on as an answer, one spot passed the shade's edit to the next.
            float3 answer = h.target;

            // Where a whole region's tone is on its way somewhere from one answer to the next, it goes on between them at the
            // pace it had, as far as that has proven right there: the picture moves on evenly and not by a jump at each answer.
            [branch] if (gMode == 1 && gLawReady != 0 && h.valid > 0.0 && gTestB < 0.5)
            {
                const float3 pace = gLaw.SampleLevel(gLinear, Shelf(uv, 1.0, 2.0), 0).rgb;
                // Not for long: a guess of four frames ahead is as far as it holds.
                h.target += pace * min(gSince, 4.0);
                h.edit += gSince < 4.5 ? pace : 0.0;
            }

            float3 loaned = h.target;
            float lent_ = 0.0;
            float4 known = 0.0;
            float3 lawful = h.target - 0.38 * clamp(logLuma - log2(WhitePoint()) - h.print.x, -3.0, 3.0);

            [branch] if (gMode == 1 && shifted > 0.0)
            {
                const float2 law = gLaw.SampleLevel(gLinear, Shelf(uv, 0.0, 2.0), 0).xy;
                const float3 hue = float3(tint.x, 0.0, tint.y) * law.y;
                lawful = h.target + law.x * shift + hue - dot(hue, kLuma);

                // Far from what it was learned on, it says less than what the model did to this colour lit as it is now.
                [branch] if (abs(shift) > 0.7)
                {
                    known = KnownOf(colour);
                    known.a *= smoothstep(0.7, 1.7, abs(shift));
                    lawful = lerp(lawful, known.rgb, known.a);
                }
            }

            [branch] if (gMode == 1 && swept > 0.0 && lending > 0.0)
            {
                const float now = logLuma - log2(WhitePoint());
                const float logD = log2(max(linC, 1e-7));
                const float2 here = q * float2(gWidth, gHeight);
                const float reach = 3.4 * 56.0 * gHeight / 1080.0;
                float4 lent = 0.0, dark = 0.0, bright = 0.0, alike = 0.0; // alike: lit as this spot was
                const float was = h.print.x;

                [loop] for (uint n = 0; n < 64; ++n)
                {
                    const float2 g = sLendGuide[n];
                    const float2 o = (LendPlace(gid, n) - here) / reach;
                    const float d = g.x - now;
                    const float far = (g.y - logD) * 4.0;
                    // Nothing at the end of its reach: the next group has other places there, and no seam may show.
                    const float near = saturate(1.0 - dot(o, o));
                    const float w = sLend[n].a * near * near / (dot(o, o) + 0.02) * exp(-far * far);
                    const float4 one = float4(sLend[n].rgb, 1.0) * w;
                    const float side = smoothstep(-0.25, 0.25, d);
                    lent += one * exp(-d * d * 8.0);
                    alike += one * exp(-(g.x - was) * (g.x - was) * 8.0);
                    dark += one * (1.0 - side) * exp(-d * d);
                    bright += one * side * exp(-d * d);
                }

                // Nothing alike in reach: the edit goes against the light by about this much, a stop darker lifts it so far.
                const float3 own = lawful;
                float3 loan = lent.rgb / max(lent.a, 1e-4);

                // In the soft edge of a shadow the light is one that is hardly anywhere else: there, halfway between the two.
                if (dark.a > 1e-3 && bright.a > 1e-3)
                {
                    const float sure = saturate(lent.a / (dark.a + bright.a) * 3.0 - 0.5);
                    loan = lerp(0.5 * (dark.rgb / dark.a + bright.rgb / bright.a), loan, sure);
                }

                loan = lerp(own, loan, saturate(max(lent.a, min(dark.a, bright.a)) * 6.0));
                // A thing with a drawing of its own keeps it: there only the difference between the two lights is lent.
                float3 low, high;
                PrintRange(gtid, low, high);
                const float drawn = smoothstep(0.15, 0.5, high.x - low.x) * saturate(alike.a * 6.0);
                loan = lerp(loan, h.target + clamp(loan - alike.rgb / max(alike.a, 1e-4), -1.5, 1.5), drawn);
                // Only where a light really moves about: among leaves everything changes a little, and what they were given
                // is worth more than the mean of the others.
                const float lends = swept * lending;
                loaned = loan;
                lent_ = lends;
            }

            [branch] if (gMode == 1 && max(shifted, lent_) > 0.0)
            {
                // Learned from small changes of the light, the law says little of a hard shadow's coming or going, of a stop and
                // more: there what is lit alike around knows better.
                float3 best = lerp(lawful, loaned, lent_ * lerp(0.75, 1.0, smoothstep(1.0, 2.0, abs(shift))));

                // The two far apart: neither is sure, and the line between them would show. And never far from the known.
                best = lerp(best, 0.5 * (lawful + loaned), lent_ * smoothstep(0.7, 1.7, abs(shift)) * 0.8);
                best = lerp(best, clamp(best, known.rgb - 0.6, known.rgb + 0.6), known.a);
                const float most = max(shifted, lent_);
                h.edit = lerp(h.edit, best, most);
                h.target = lerp(h.target, best, most);
                const float sure = max(lent_, shifted * (1.0 - smoothstep(0.4, 0.9, abs(shift))));
                match = lerp(match, 1.0, sure);
                colourDiff = lerp(colourDiff, 0.0, sure);
            }

            // A shadow that moves takes its answer along. The game says how the ground moves and not how the shadow on it does: that is
            // looked for. The light around here, as it is now, is compared with the light as it was when the model answered, in
            // many places around; where it looked the same, lit side, dark side and the soft edge between, is what the model
            // makes of this spot. Modes 22 and 24 have looked for them.
            [branch] if (gMode == 1 && h.valid > 0.0 && gTestB < 0.5 && Ghost(kGhostPrint))
            {
                // Where it was is told for one pixel in nine, and how far that is to be believed: what the four of them around say.
                const float2 half_ = float2((gWidth + 2) / 3, (gHeight + 2) / 3);
                const float2 grid = (floor((float2(id.xy) + 0.5) / 3.0 - 0.5) + 1.0) / half_;
                const float4 sure = gAux4.GatherBlue(gLinear, grid).wzxy;
                float moved = 0.0;

                [branch] if (any(sure > 0.0))
                {
                    const float2 size = float2(gWidth, gHeight);
                    const float unit = size.y / 1080.0;
                    const float here = logLuma - log2(WhitePoint());
                    float4 found = 0.0;

                    const float4 goX = gAux4.GatherRed(gLinear, grid).wzxy;
                    const float4 goY = gAux4.GatherGreen(gLinear, grid).wzxy;
                    const float2 fg = frac((float2(id.xy) + 0.5) / 3.0 - 0.5);
                    const float4 part = float4((1.0 - fg.x) * (1.0 - fg.y), fg.x * (1.0 - fg.y), (1.0 - fg.x) * fg.y, fg.x * fg.y);
                    // All four of one mind: one place to look at, between what they say.
                    const float2 low_ = float2(min(min(goX.x, goX.y), min(goX.z, goX.w)), min(min(goY.x, goY.y), min(goY.z, goY.w)));
                    const float2 high_ = float2(max(max(goX.x, goX.y), max(goX.z, goX.w)), max(max(goY.x, goY.y), max(goY.z, goY.w)));
                    const bool one = all((high_ - low_) * size < 1.0 * unit);

                    [loop] for (uint n = one ? 3 : 0; n < 4; ++n)
                    {
                        const float2 at = q + (one ? float2(dot(goX, part), dot(goY, part)) : float2(goX[n], goY[n]));

                        if (any(at < 0.0) || any(at >= 1.0) || RelDepthDiff(gHistGuide.Load(int3(int2(at * size), 0)).x, linC) > 0.1)
                            continue;

                        const float d = one ? 0.0 : min(abs(gHistPrint.SampleLevel(gLinear, at, 0).x - here), 2.0);
                        found += float4(gHistTarget.SampleLevel(gLinear, at, 0).rgb, 1.0) * (one ? 1.0 : max(part[n], 0.02) * sure[n] * exp(-d * d / 0.05));
                        moved = max(moved, one ? max(max(sure.x, sure.y), max(sure.z, sure.w)) : sure[n] * exp(-d * d / 0.1));
                    }

                    moved = found.a > 1e-12 ? moved : 0.0;
                    const float3 put = found.rgb / max(found.a, 1e-12);
                    h.edit = lerp(h.edit, put, moved);
                    h.target = lerp(h.target, put, moved);
                    match = lerp(match, 1.0, moved);
                    colourDiff = lerp(colourDiff, 0.0, moved);
                }
            }

            const float vColour = saturate((2.0 * colourTol - colourDiff) / colourTol);
            const float validity = !Ghost(kGhostPrint) ? 1.0 : (gHistValid != 0 && onScreen ? saturate(h.meta.y) * match : 0.0);

            // How far this frame moved the pixel, camera jitter left out: what ages a carried edit.
            const float motionPx = length((q - uv - float2(gJitterDeltaX, gJitterDeltaY)) * float2(gWidth, gHeight));

            if (gMode == 1)
            {
                gOut2[id.xy] = colour; // the untouched frame, kept for the apply

                // Keyframe crossfade: the shown edit takes this frame's share of the way to the model's
                // latest answer, so that it arrives exactly when the model runs again -- the change spread
                // evenly over the frames between runs instead of landing on one of them as a step.
                float3 shownEdit = h.edit;
                float shownConfidence = h.confidence;

                if (gCrossfadeOn != 0)
                {
                    // In three frames at most while the view moves: at Speed 4 to 8 the light came that much later than the
                    // scenery it belongs to.
                    const float share = max(saturate(gCrossfade), gTestB < 0.5 ? 0.5 * (1.0 - gPan) * smoothstep(1.5, 6.0, motionPx * 1080.0 / float(gHeight)) : 0.0);
                    shownEdit = lerp(h.edit, h.target, share);
                    shownConfidence = lerp(h.confidence, h.targetConfidence, share);
                }

                edit = shownEdit;
                w = h.valid * validity;

                // Confidence decays with age and with every doubt -- depth or colour -- and only
                // ever comes back on a refresh.
                // A colour failure costs confidence rather than all of it. Fine distant things alias a
                // little from frame to frame and passed or failed the colour test at random, so their
                // detail switched on and off; now a single failure dims it and only a run of them --
                // a surface that really changed, like grass in the wind -- takes it away.
                const float doubt = lerp(0.6, 1.0, vColour) * saturate(2.0 * h.valid - 1.0) * gHighDecay * validity;
                float confidence = shownConfidence * doubt;

                // Between two model runs the detail fades where the surface was stretched, and the edit's light and colour stay.
                // Where somebody has just moved away nothing is this spot's own any more: the age below zero says so.
                bool uncovered = besideHair;

                [branch] if (gTurnReady != 0)
                {
                    const float4 turn = TurnAt(gAux2, uv);
                    confidence = saturate(confidence) * turn.x;
                    uncovered = uncovered || turn.w < 0.6;
                }

                if (gCrossfadeOn != 0)
                    gOut6[id.xy] = float4(answer, saturate(h.targetConfidence * doubt));

                gOut0[id.xy] = float4(edit, saturate(confidence));

                if (h.valid < 0.5)
                    InterlockedAdd(sRejected, 1u);
                else if (validity < 0.5)
                    InterlockedAdd(sRejectedPrint, 1u);

                // The print is carried as it is; the meta ages: a frame older, what is still believed,
                // and the motion it has been through (a still camera does not age it).
                if (gGhostFlags != 0u)
                {
                    gOut7[id.xy] = h.print;
                    gOut8[id.xy] = float4(h.meta.x + 1.0, validity, h.meta.z + saturate(motionPx / max(gStalePx, 0.1)),
                                          h.valid);

                    if (uncovered)
                        gOut8[id.xy] = float4(-1000.0, 0.0, 0.0, 0.0);
                }

                InterlockedAdd(sMotion, (uint) (min(motionPx, 32.0) * 8.0));
            }
            else
            {
                float ok;
                // An edit the fingerprint rejected is not something to hold the new answer to.
                const float3 given = FreshEditTiled(gtid, int2(id.xy), ok);
                const float3 turn = clamp(given - h.target, -3.0, 3.0);
                const float2 turned = float2(turn.r - turn.g, turn.b - turn.g);
                const float steady = ok > 0.5 && h.valid > 0.97 ? 1.0 : 0.0;
                learned = float4(float2(dot(turn, kLuma) * shift, shift * shift) *
                                     (abs(shift) > 0.08 ? steady * swept / (1.0 + shift * shift * shift * shift * 0.5) : 0.0),
                                 float2(dot(turned, tint), dot(tint, tint)) *
                                     (abs(shift) > 0.08 && dot(tint, tint) > 0.0025 ? steady / (1.0 + dot(tint, tint)) : 0.0));
                const float3 fresh = Stabilize(given,
                                               h.edit, gHistValid != 0 ? h.valid * vColour * validity * (1.0 - max(swept, shifted)) : 0.0);

                // Optional temporal smoothing of the refresh: where the carried edit is still valid,
                // move only part of the way to the new one. 1 takes the new answer whole. A pixel the
                // model returned black for keeps what was carried.
                float keep = (gHistValid != 0) ? (1.0 - gRefreshBlend) * h.valid * vColour * validity : 0.0;

                if (ok < 0.5)
                    keep = (gHistValid != 0 && h.valid > 0.5 && validity > 0.5) ? 1.0 : 0.0;

                // The fingerprint and meta of what is stored: this frame's, unless the model failed here
                // and the carried edit was kept, in which case its own go on with it.
                if (gGhostFlags != 0u)
                {
                    const bool kept = ok < 0.5 && keep > 0.5;
                    gOut7[id.xy] = kept ? h.print : float4(printNow, contextNow);
                    gOut8[id.xy] = kept ? float4(h.meta.x + 1.0, validity, h.meta.z, h.valid) : float4(0.0, 1.0, 0.0, 1.0);
                }

                edit = lerp(fresh, h.edit, saturate(keep));
                w = 1.0;

                if (gCrossfadeOn != 0)
                {
                    // The model's answer becomes the target, whole. What is shown takes the first step of
                    // the walk toward it, from what was shown before -- where that is still the same
                    // surface; elsewhere there is nothing to walk from, and the answer is shown at once.
                    const bool carry = gHistValid != 0 && h.valid > 0.5 && ok > 0.5 && validity > 0.5;
                    float a = carry ? saturate(gCrossfade) : 1.0;
                    float3 from = h.edit;

                    // Soft refresh. A pixel without a carried edit to walk from -- the fingerprint dropped it, or
                    // something moved in without motion vectors (a paper in the wind, debris, a hand) -- showed
                    // the region's light on the frames before, and took the model's answer at once here; the
                    // frame after, it is dropped again. On a long interval that is a flash on every run, and it
                    // was most of what moved on the frame the model ran. It now walks from what was on screen,
                    // like everything else: read at the history's taps where they hold this surface, and where
                    // they do not and the view is still, at the pixel itself -- only where something came in front
                    // (this surface no farther than last frame's): where the background reappears, walking from what
                    // stood there would drag its light along, so that takes the answer at once, as before.
                    if (gSoftRefresh != 0 && gTemporalValid != 0 && gHistValid != 0 && !carry && ok > 0.5 && onScreen)
                    {
                        const bool atTaps = h.valid > 0.5;
                        const float lastDepth = gHistGuide.Load(int3(clamp(int2(q * float2(gWidth, gHeight)), int2(0, 0),
                                                                           int2(gWidth, gHeight) - 1), 0)).x;

                        if (atTaps || (motionPx < 1.0 && linC <= lastDepth * (1.0 + gDepthTol)))
                        {
                            from = gWalkShown == 2 ? gAux1.Load(int3(id.xy, 0)).rgb : atTaps ? h.shown : gAux1.SampleLevel(gLinear, q, 0).rgb;
                            a = saturate(gCrossfade);
                        }
                    }

                    // What was on screen had what the first pass said of this frame in it already. Begun at the carried edit, the
                    // walk went back to where that had been left and came again: a beat, once for every answer.
                    if (carry && gWalkShown != 0 && gTemporalValid != 0)
                        from = gWalkShown == 2 ? gAux1.Load(int3(id.xy, 0)).rgb : h.shown;

                    // Even steps while the whole view turns fast.
                    a = max(a, gTestB < 0.5 ? 0.34 * (1.0 - gPan) * smoothstep(1.5, 6.0, motionPx * 1080.0 / float(gHeight)) : 0.0);
                    // But not while the whole view turns fast: next to everything has moved then, and the scenery that has just
                    // come in changed its light in one step with every answer.
                    a = lerp(a, 1.0, max(swept, shifted) * (1.0 - gPan * smoothstep(1.0, 5.0, motionPx * 1080.0 / float(gHeight))));
                    gOut6[id.xy] = float4(edit, 1.0);
                    edit = lerp(from, edit, a);
                    gOut0[id.xy] = float4(edit, carry ? lerp(h.confidence, 1.0, a) : 1.0);
                }
                else
                {
                    gOut0[id.xy] = float4(edit, 1.0);
                }

                // CacheAsync: where the background answer could not be carried to this pixel and no carried
                // edit stands either, the pixel holds nothing of its own and the apply fills it from its
                // region, as it fills a rejected pixel of a cached frame. Read as an answer, the gap would be
                // a dark hole.
                if (gAsyncWarp != 0 && ok < 0.5 && keep < 0.5)
                {
                    edit = 0.0;
                    w = 0.0;
                    gOut0[id.xy] = float4(0.0, 0.0, 0.0, 0.0);

                    if (gCrossfadeOn != 0)
                        gOut6[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
                }
            }

            gOut1[id.xy] = float4(linC, logLuma, 0.0, 0.0);
        }

        if (gMode == 2)
            sLearn[gtid.y * 8 + gtid.x] = learned;

        ReduceToFirstLevel(gtid, id, w, edit, linC, logLuma);

        // The barrier is in there.
        [branch] if (gMode == 2 && gLawReady != 0 && gtid.x == 0 && gtid.y == 0)
        {
            float4 sum = 0.0;

            [unroll] for (uint k = 0; k < 64; ++k)
                sum += sLearn[k];

            gOut2[gid.xy] = sum / 64.0;
        }

        if (gMode == 1)
        {
            GroupMemoryBarrierWithGroupSync();

            if (gtid.x == 0 && gtid.y == 0)
            {
                if (sRejected > 0u)
                    InterlockedAdd(gStats[uint2(gStatsSlot, 0)], sRejected);

                if (sRejectedPrint > 0u)
                    InterlockedAdd(gStats[uint2(gStatsSlot, 1)], sRejectedPrint);

                if (sMotion > 0u)
                    InterlockedAdd(gStats[uint2(gStatsSlot, 2)], sMotion);
            }
        }

        return;
    }

    if (gMode == 19)
    {
        // The pulse probe (ShowStats only), at a quarter of the frame. The regional light of the edit on screen --
        // the 12 px tent of log2(shown / untouched), gAux0 against gColour -- is kept (gOut0) and compared with last
        // frame's (gAux1) moved here, where the frame's own surroundings stayed put; and the detail around it, the
        // edit's distance from that regional light over the 4x4 block under the texel. Summed per frame into u5:
        // row 0 the weighted step (1e-4 stop), row 1 the weight (1e-3), row 2 the detail (1e-4 stop). The CPU
        // sorts the frames by how long since the model ran: a pulse is a step, or a detail, that follows that cycle.
        float4 part = 0.0;

        if (inside)
        {
            const float2 texel = 12.0 / float2(gSrcW, gSrcH);
            const float eps = Eps();
            float reg = 0.0;

            [unroll] for (int r = 0; r < 9; ++r)
            {
                const float2 o = float2(r % 3 - 1, r / 3 - 1);
                const float wt = (o.x == 0 ? 2.0 : 1.0) * (o.y == 0 ? 2.0 : 1.0) / 16.0;
                const float2 p = uv + o * texel;
                const float ys = dot(max(gAux0.SampleLevel(gLinear, p, 0).rgb, 0.0), kLuma);
                const float yo = dot(max(gColour.SampleLevel(gLinear, p, 0).rgb, 0.0), kLuma);
                reg += log2((ys + eps) / (yo + eps)) * wt;
            }

            gOut0[id.xy] = float4(reg, 0.0, 0.0, 0.0);

            const int2 base = int2(id.xy) * 4;
            float detail = 0.0;

            [unroll] for (int k = 0; k < 16; ++k)
            {
                const int2 t = min(base + int2(k & 3, k >> 2), int2(gSrcW, gSrcH) - 1);
                const float ys = dot(max(gAux0.Load(int3(t, 0)).rgb, 0.0), kLuma);
                const float yo = dot(max(gColour.Load(int3(t, 0)).rgb, 0.0), kLuma);
                detail += abs(log2((ys + eps) / (yo + eps)) - reg);
            }

            part.z = detail / 16.0;

            if (gHistValid != 0)
            {
                const float2 q = uv + MotionUvOffset(uv);

                if (all(q >= 0.0) && all(q <= 1.0))
                {
                    float w = 1.0;

                    if (gProbeContext != 0)
                        w = saturate(1.0 - abs(ContextAt(uv) - ContextPrevAt(q)) / 0.15);

                    part.x = w * min(abs(reg - gAux1.SampleLevel(gLinear, q, 0).r), 0.2);
                    part.y = w;
                }
            }
        }

        const uint li = gtid.y * 8 + gtid.x;
        sEdit[li] = part;
        GroupMemoryBarrierWithGroupSync();

        if (li == 0)
        {
            float4 sum = 0.0;

            for (uint j = 0; j < 64; ++j)
                sum += sEdit[j];

            InterlockedAdd(gStats[uint2(gStatsSlot, 0)], (uint) (sum.x * 1e4));
            InterlockedAdd(gStats[uint2(gStatsSlot, 1)], (uint) (sum.y * 1e3));
            InterlockedAdd(gStats[uint2(gStatsSlot, 2)], (uint) (sum.z * 1e4));
        }

        return;
    }

    if (!inside)
        return;

    if (gMode == 3)
    {
        // One level from the one above it: each texel is the coverage-weighted mean of a 4x4 block.
        float3 acc = 0.0;
        float2 gacc = 0.0;
        float wsum = 0.0;

        [unroll] for (uint y = 0; y < 4; ++y)
        {
            [unroll] for (uint x = 0; x < 4; ++x)
            {
                const uint2 s = id.xy * 4u + uint2(x, y);

                if (s.x < gSrcW && s.y < gSrcH)
                {
                    const float4 v = gAux0.Load(int3(s, 0));
                    acc += v.rgb * v.a;
                    wsum += v.a;

                    if (Ghost(kGhostSurface))
                        gacc += gAux1.Load(int3(s, 0)).xy * v.a;
                }
            }
        }

        gOut0[id.xy] = float4(wsum > 1e-6 ? acc / wsum : 0.0, wsum / 16.0);

        // The same-surface fill reads every level bilaterally, so every level carries its guide.
        if (Ghost(kGhostSurface))
            gOut1[id.xy] = float4(wsum > 1e-6 ? gacc / wsum : 0.0, 0.0, 0.0);

        return;
    }

    if (gMode == 4)
    {
        const float4 original = gColour.Load(int3(id.xy, 0));
        const float4 hist = gHistEdit.Load(int3(id.xy, 0));
        const float2 guide = gHistGuide.Load(int3(id.xy, 0)).xy;

        // The low band: the history pulled from the pyramid, finest level that has something to say.
        //
        // The first level is read jointly-bilaterally -- each tap weighted by how much its depth and
        // luma resemble this pixel's -- so the borrowed edit comes from the same surface rather than
        // from whatever is nearest. Coarser levels only fill what the finer ones could not, which is
        // the push-pull reconstruction: a hole the size of a character still gets its region's edit.
        // The edit's age, what is still believed of it and how far it has travelled.
        const float4 meta = gGhostFlags != 0u ? gHistMeta.Load(int3(id.xy, 0)) : float4(0.0, 1.0, 0.0, 1.0);

        // Aging: the carried detail fades with the motion it has been through -- toward the edit's broad
        // part, or the whole edit toward none. A still camera does not age it, so nothing pulses standing
        // still; the model's next run brings it back whole.
        float highWeight = hist.a;
        float ageScale = 1.0;

        if (Ghost(kGhostAging))
        {
            const float a = exp2(-meta.z / max(gAgeHalfLife, 0.1));

            if (Ghost(kGhostAgeNeutral))
                ageScale = a;
            else
                highWeight *= a;
        }

        const float logD = log2(max(guide.x, 1e-7));
        float3 low = 0.0;

        // An edit believed whole is shown as it is, whatever its region says: nothing to read for it.
        [branch] if (highWeight < 0.999 || abs(gLowGain - 1.0) > 0.001 || abs(gHighGain - 1.0) > 0.001 || gDebugView != 0)
        {
            // Anti-ghosting fill: the low band from the same surface at every level, or none.
            [branch] if (Ghost(kGhostSurface))
                low = SurfaceLow(uv, logD, guide.y);
            else
            {
                const uint2 l1Size = LevelSize(0);
                const float2 pos = uv * float2(l1Size) - 0.5;
                const int2 i0 = (int2) floor(pos);
                const float2 f = pos - floor(pos);

                float3 acc1 = 0.0;
                float w1 = 0.0;

                [unroll] for (int k = 0; k < 4; ++k)
                {
                    const int2 o = int2(k & 1, k >> 1);
                    const int2 t = clamp(i0 + o, int2(0, 0), int2(l1Size) - 1);
                    const float wb = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
                    const float4 s = gAux0.Load(int3(t, 0));
                    float w = wb * s.a;

                    if (gBilateral != 0)
                    {
                        const float2 g = gAux1.Load(int3(t, 0)).xy;
                        const float dd = (g.x - logD) / 0.15; // ~11% in depth
                        const float dl = (g.y - guide.y) / 1.0; // one stop of luma
                        w *= exp(-(dd * dd + dl * dl));
                    }

                    acc1 += s.rgb * w;
                    w1 += w;
                }

                const float4 l2 = FetchLevel(gAux2, LevelSize(1), uv);
                const float4 l3 = FetchLevel(gAux3, LevelSize(2), uv);

                low = l3.a > 1e-6 ? l3.rgb : 0.0;
                low = lerp(low, l2.rgb, saturate(l2.a * 4.0));
                low = lerp(low, w1 > 1e-6 ? acc1 / w1 : low, saturate(w1 * 4.0));
            }
        }

        // The high band is what the pixel's own history says beyond its region, and it is only as
        // good as its confidence. Where the history was rejected the pixel takes the low band alone.
        const float3 high = hist.rgb - low;
        const float3 edit = ClampEdit(gLowGain * low + gHighGain * highWeight * high, max(gLowGain, gHighGain)) * ageScale;

        const float eps = Eps();
        float3 result = max((max(original.rgb, 0.0) + eps) * exp2(edit) - eps, 0.0);

        // With the temporal stabiliser, the anti pop-in or the guided filter on, this pass only hands its
        // edit on; mode 15 or mode 10 writes the frame.
        if ((gTemporal > 0.0 || gAntiPopStep > 0.0 || Ghost(kGhostGuided)) && gDebugView == 0)
        {
            gOut3[id.xy] = float4(edit, 1.0);
            return;
        }

        // Debug views, in the frame's own units.
        const float white = WhitePoint();

        if (gDebugView == 1)
        {
            // Green: the pixel's own history is trusted. Red: it was rejected and the low band stands in.
            const float c = hist.a;
            result = float3(1.0 - c, c, 0.15) * white * 0.5;
        }
        else if (gDebugView == 2)
        {
            result = saturate(0.5 + dot(low, kLuma) * 2.0).xxx * white * 0.5;
        }
        else if (gDebugView == 3)
        {
            result = saturate(0.5 + dot(hist.a * high, kLuma) * 8.0).xxx * white * 0.5;
        }
        else if (gDebugView == 4)
        {
            // The rejection mask. Green: the carried edit is believed. Red: the fingerprint rejected it --
            // the frame changed under it. Orange: rejected by depth -- revealed, or another surface.
            // In between, how much of it is still believed.
            const float3 c = meta.w < 0.5 ? float3(1.0, 0.5, 0.0) : lerp(float3(1.0, 0.08, 0.08), float3(0.1, 1.0, 0.25), meta.y);
            result = c * white * 0.5;
        }
        else if (gDebugView == 5 || gDebugView == 6)
        {
            // The edit's age in frames since the model ran (5), or the motion it has travelled, in frames of
            // staleness (6): black, blue, green, yellow, red at eight.
            const float a = saturate((gDebugView == 5 ? meta.x : meta.z) / 8.0);
            float3 c = lerp(float3(0.0, 0.0, 0.0), float3(0.0, 0.3, 1.0), saturate(a * 4.0));
            c = lerp(c, float3(0.0, 1.0, 0.3), saturate(a * 4.0 - 1.0));
            c = lerp(c, float3(1.0, 1.0, 0.0), saturate(a * 4.0 - 2.0));
            c = lerp(c, float3(1.0, 0.0, 0.0), saturate(a * 4.0 - 3.0));
            result = c * white * 0.5;
        }

        gOut0[id.xy] = float4(result, original.a);
        return;
    }

    if (gMode == 5)
    {
        // The motion since the model last ran, chained frame to frame at the motion texture's own
        // resolution and in the game's own units, so the model's scale still applies. Without this the
        // model, run one frame in N, is told only one frame of motion and reprojects its history to the
        // wrong place.
        const float2 mv = gMotion.Load(int3(id.xy, 0)).xy;
        float2 acc = mv;

        if (gAccReset == 0)
        {
            const float2 prevPos = float2(id.xy) + 0.5 + mv * float2(gMvScaleX, gMvScaleY);

            if (all(prevPos >= 0.0) && prevPos.x <= (float) gWidth && prevPos.y <= (float) gHeight)
                acc += gAux0.SampleLevel(gLinear, prevPos / float2(gSrcW, gSrcH), 0).xy;
        }

        gOut0[id.xy] = float4(acc, 0.0, 0.0);
        return;
    }

    if (gMode == 6)
    {
        // Joint bilateral upsampling of the model's residual, for a model that ran below the frame.
        //
        // The bilinear enlargement the resolve does reads the four nearest small texels whatever is in
        // them, so the edit smears across every edge the small raster could not resolve. Here each tap
        // is weighted by how much the small proxy under it resembles the full proxy at this pixel --
        // guided by the native image -- so the edit lands on the surface it was computed for.
        const float4 full = gColour.Load(int3(id.xy, 0));
        const float3 P = gPassthrough != 0 ? full.rgb : SrgbToLinear(full.rgb);
        const float lFull = dot(full.rgb, kLuma);

        const float2 pos = uv * float2(gSrcW, gSrcH) - 0.5;
        const int2 i0 = (int2) floor(pos);
        const float2 f = pos - floor(pos);
        const float inv = 1.0 / max(gJbuSigma, 1e-4);

        float3 acc = 0.0, accB = 0.0;
        float wsum = 0.0;

        [unroll] for (int k = 0; k < 4; ++k)
        {
            const int2 o = int2(k & 1, k >> 1);
            const int2 t = clamp(i0 + o, int2(0, 0), int2(gSrcW, gSrcH) - 1);
            const float wb = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);

            const float3 ps = gAux0.Load(int3(t, 0)).rgb;
            const float3 ms = gAux1.Load(int3(t, 0)).rgb;
            const float3 e = gPassthrough != 0 ? ms - ps : SrgbToLinear(ms) - SrgbToLinear(ps);

            const float dl = (lFull - dot(ps, kLuma)) * inv;
            const float w = wb * exp(-dl * dl);

            acc += e * w;
            accB += e * wb;
            wsum += w;
        }

        // Nothing resembles this pixel (a sub-texel highlight): fall back to plain bilinear.
        const float3 e = wsum > 1e-4 ? acc / wsum : accB;

        float3 M;

        if (gPassthrough != 0)
            M = max(P + e, 0.0);
        else
            M = LinearToSrgb(CubeScaleResidual(saturate(P), saturate(P) + e));

        gOut0[id.xy] = float4(M, full.a);
        return;
    }

    if (gMode == 10)
    {
        // The edit's regional light at uv: a 3x3 tent of bilinear taps a dozen pixels apart, which is
        // the region a few dozen pixels across that a shift of overall brightness covers.
        // The temporal stabiliser: the shown edit, blended with last frame's shown edit reprojected --
        // with that history clamped to the range this frame's own 3x3 neighbourhood spans (variance
        // clipping, as every TAA does). Whatever the model re-decides from frame to frame within that
        // range -- the flicker, the specks, the swimming of synthesised detail -- is averaged out; a
        // history that no longer fits (a surface revealed, a light switched on) is pulled back to the
        // present instead of trailing. The edit then moves with the motion vectors, which is also what
        // frame generation assumes when it builds the frames in between.
        const float4 original = gColour.Load(int3(id.xy, 0));
        const float3 e = gAux0.Load(int3(id.xy, 0)).rgb;

        float m1 = 0.0, m2 = 0.0;

        [unroll] for (int k = 0; k < 9; ++k)
        {
            const float l = sEditLuma[(gtid.y + k / 3) * 10 + gtid.x + k % 3];
            m1 += l;
            m2 += l * l;
        }

        const float mu = m1 / 9.0;
        const float sigma = sqrt(max(m2 / 9.0 - mu * mu, 0.0));

        float3 outEdit = e;
        float held = 0.0;
        float seen = 1.0; // for how many frames this spot has been in view, lit as it is: see the end of this mode

        // The regional light of this frame's edit, for the luminance stability and the anti pop-in below.
        const float2 texel = 12.0 / float2(gWidth, gHeight);
        float3 lowNow = 0.0;
        float awayNow = 0.0;
        const bool split = gLowTemporal > 0.0 || gAntiPopStep > 0.0;

        if (split && gRegionalReady != 0)
        {
            // Precomputed at a quarter of the frame (mode 17): the tent is 36 pixels wide, so one bilinear
            // read of it is the nine taps' answer.
            const float4 reg = gRegNow.SampleLevel(gLinear, uv, 0);
            lowNow = reg.rgb;
            awayNow = reg.a;
        }
        else if (split)
        {
            [unroll] for (int r = 0; r < 9; ++r)
            {
                const float2 o = float2(r % 3 - 1, r / 3 - 1);
                const float wt = (o.x == 0 ? 2.0 : 1.0) * (o.y == 0 ? 2.0 : 1.0) / 16.0;
                lowNow += gAux0.SampleLevel(gLinear, uv + o * texel, 0).rgb * wt;
            }
        }

        if (gTemporalValid != 0)
        {
            const float linC = gHistGuide.Load(int3(id.xy, 0)).x * (gTurnReady != 0 ? TurnedAway(TurnAt(gHistEdit, uv).y) : 1.0);
            const float2 q = uv + MotionUvOffset(uv);

            if (all(q >= 0.0) && all(q <= 1.0))
            {
                const float2 pos = q * float2(gWidth, gHeight) - 0.5;
                const int2 i0 = (int2) floor(pos);
                const float2 f = pos - floor(pos);

                float3 hist = 0.0;
                float before = 0.0;
                float wsum = 0.0;
                float same = 0.0;

                // The distances of the four around at once, and where all of them are this surface, one filtered read of the rest.
                const int2 most = int2(gWidth, gHeight) - 1;
                const float4 there4 = gAux2.GatherRed(gLinear, (float2(i0) + 1.0) / float2(gWidth, gHeight)).wzxy;

                [branch] if (gTestB < 0.5 && RelDepthDiff(there4[(f.x >= 0.5 ? 1 : 0) + (f.y >= 0.5 ? 2 : 0)], linC) > gDepthTol)
                    same = StillShown(gAux2, int2(id.xy), q);

                const float4 wb4 = float4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y);
                const float4 rel4 = abs(there4 - linC) / max(min(there4, linC), 1e-7);
                const float4 on4 = max(saturate((2.0 * gDepthTol - rel4) / max(gDepthTol, 1e-6)), same);

                [branch] if (all(on4 >= 1.0))
                {
                    const float4 shown = gAux1.SampleLevel(gLinear, q, 0);
                    hist = shown.rgb;
                    before = shown.a;
                    wsum = 1.0;
                }
                else
                {
                    [unroll] for (int j = 0; j < 4; ++j)
                    {
                        const float w = wb4[j] * on4[j];
                        const float4 shown = gAux1.Load(int3(clamp(i0 + int2(j & 1, j >> 1), int2(0, 0), most), 0));
                        hist += shown.rgb * w;
                        before += shown.a * w;
                        wsum += w;
                    }
                }

                if (wsum > 0.25)
                {
                    hist /= wsum;
                    before /= wsum;

                    // Where the tone is on its way, last frame's goes along, or easing towards it would hold it back.
                    const float3 pace = gLawReady != 0 && gTestB < 0.5 && gSince < 4.5 ? gLaw.SampleLevel(gLinear, Shelf(uv, 1.0, 2.0), 0).rgb : 0.0;
                    hist += pace;
                    const float lh = dot(hist, kLuma);
                    const float lc = clamp(lh, mu - sigma - 0.02, mu + sigma + 0.02);
                    const float valid = saturate(2.0 * wsum - 1.0);

                    if (!split)
                    {
                        hist += lc - lh;
                        outEdit = lerp(e, hist, gTemporal * valid);
                    }
                    else
                    {
                        // Luminance stability. The variance clip above holds a pixel to what its eight
                        // neighbours span -- and when a whole region of the model's answer brightens and
                        // darkens together, the neighbours move with it, so the clip lets it through.
                        // That regional breathing is what an OLED, black around it, shows most.
                        //
                        // So the edit is split: its regional light (the tent above) is eased in time on
                        // its own, strongly, while the detail on top keeps the clipped blend. A real change
                        // of the edit's light -- a step of a third of a stop or more -- loosens the easing at
                        // once, so the light follows the scene and only the trembling is held.
                        float3 lowHist = 0.0;
                        float same = 1.0;

                        if (gRegionalReady != 0)
                        {
                            const float4 reg = gRegPrev.SampleLevel(gLinear, q, 0);
                            lowHist = reg.rgb;
                            // Not the same region any more: somebody stood beside this spot and has gone, or has come.
                            // His light was in the mean, and taking the mean off left a dark line where he had been.
                            same = 1.0 - smoothstep(0.04, 0.16, abs(reg.a - awayNow));
                        }
                        else
                        {
                            [unroll] for (int r = 0; r < 9; ++r)
                            {
                                const float2 o = float2(r % 3 - 1, r / 3 - 1);
                                const float wt = (o.x == 0 ? 2.0 : 1.0) * (o.y == 0 ? 2.0 : 1.0) / 16.0;
                                lowHist += gAux1.SampleLevel(gLinear, q + o * texel, 0).rgb * wt;
                            }
                        }

                        lowHist += pace;
                        const float step = dot(lowHist - lowNow, kLuma) / 0.35;

                        // Full strength standing still and in slow motion, where the breathing shows; let
                        // go as the view moves faster, where new content legitimately changes the light and
                        // holding it would only make it trail (measured: +15% change in a pan without this).
                        const float motionPx = length((q - uv) * float2(gWidth, gHeight)) / 6.0;
                        const float lowW = gLowTemporal * valid * exp(-step * step) * exp(-motionPx * motionPx);
                        float3 lowOut = lerp(lowNow, lowHist, lowW);

                        // Anti light pop-in. The model sees only the frame: a bright light entering it makes
                        // the model re-grade regions far from the light, whose own picture did not change at
                        // all -- the whole image shifts in one frame. A change of the edit's regional light
                        // where the frame's own regional light stayed put is that re-grade, and it is let
                        // through at a bounded rate, as an eye adapts. Where the frame did change (a light
                        // switched on right there, a cut, a revealed area) the change passes at once.
                        if (gAntiPopStep > 0.0)
                        {
                            // The frame's own regional light, now and last frame where this pixel was: the
                            // quarter-size surroundings, normalised by the white point the model is shown.
                            const float frameNow = gContext.SampleLevel(gLinear, uv, 0).r;
                            const float framePrev = gContextPrev.SampleLevel(gLinear, q, 0).r;
                            const float still = saturate(1.0 - abs(frameNow - framePrev) / max(gAntiPopFrameTol, 1e-3)) * valid;
                            const float dl = dot(lowOut - lowHist, kLuma);
                            // More than half a stop is no change of mind: what was shown there was a guess, or nothing yet.
                            const float guess = smoothstep(0.5, 0.9, abs(dl));
                            // And faster while the view moves: nobody sees the light turn then, only that it comes late.
                            const float most = gAntiPopStep * (1.0 + (gTestB < 0.5 ? motionPx * 1.8 : 0.0));
                            lowOut += (clamp(dl, -most, most) - dl) * still * (1.0 - guess);
                        }

                        // While the whole view turns fast, most of what is on screen has come in since the last answer, or was
                        // stretched on the way: it wears a guess, and the answer, or the first pass a frame before it, changed the
                        // light and the tint of half the picture in one frame. So the regional part of all three is walked to:
                        // always from what was shown towards what is left of the way. Taken off a second time where it was
                        // eased already, it ran the other way, farther every frame: orange flashes in the middle of a walk.
                        held = valid;
                        const float3 slow = e - HeldBack(lowNow - lowHist) * gPan * valid * same;
                        lowOut -= HeldBack(lowOut - lowHist) * gPan * valid;

                        // The detail is held to its neighbourhood without the regional light: the clip above, on the whole
                        // edit, moved the history by the very change of light just held back, and the detail brought it in.
                        const float3 plain = lerp(slow, hist + (lc - lh), gTemporal * valid);
                        const float base = dot(lowNow, kLuma);
                        const float dh = lh - dot(lowHist, kLuma);
                        const float dc = clamp(dh, mu - base - sigma - 0.02, mu - base + sigma + 0.02);
                        const float3 detail = lerp(e - lowNow, hist - lowHist + (dc - dh), gTemporal * valid);
                        outEdit = lerp(plain, lowOut + detail, same);

                        // Scenery that somebody has just uncovered, or that his shadow has just crossed: what was shown there
                        // is a guess, or an answer about another picture. Easing away from it as from a settled light kept it
                        // on screen for half a second, as a rim of another colour behind whoever moves. While the spot is
                        // new the edit follows its answers closely, and only then do the brakes apply again.
                        [branch] if (gLowTemporal > 0.0 && gTestB < 0.5)
                        {
                            float drift;
                            float passed = SweptHere(gid, id.xy, drift);
                            
                            if (gStirReady != 0)
                                passed = max(passed, StirredHere(StirAt(id.xy).y));

                            // A light that only drifts by takes its share too.
                            // Less readily in a still view, where the eye rests on what it does.
                            const float moves = saturate(motionPx * 3.0);
                            passed = max(passed, smoothstep(lerp(0.05, 0.02, moves), lerp(0.2, 0.1, moves), abs(drift)));
                            seen = min(before * (1.0 - passed) + 1.0, 60.0);
                            const float fresh = 1.0 - smoothstep(6.0, 14.0, seen);
                            float3 near2 = lerp(hist, slow, max(1.0 / seen, 0.8));

                            // In a turn what is broader than a few pixels comes in over some frames as well; the fine detail, which
                            // nobody sees arrive, at once: without it all that has just come in would stay soft.
                            const float gently = gPan * valid * same;

                            [branch] if (gently > 0.0)
                            {
                                const float2 px = 3 * float(gHeight) / 1080.0 / float2(gWidth, gHeight);
                                float3 broadNow = 0.0, broadHist = 0.0;

                                [unroll] for (int s4 = 0; s4 < 4; ++s4)
                                {
                                    const float2 o = float2(s4 & 1 ? px.x : -px.x, s4 & 2 ? px.y : -px.y);
                                    broadNow += gAux0.SampleLevel(gLinear, uv + o, 0).rgb * 0.25;
                                    broadHist += gAux1.SampleLevel(gLinear, q + o, 0).rgb * 0.25;
                                }

                                near2 = lerp(near2, lerp(hist, slow, 0.35) + ((e - broadNow) - (hist - pace - broadHist)) * 0.65, gently);
                            }

                            outEdit = lerp(outEdit, near2, fresh);
                        }

                        // Whatever is held back stays between what was shown and what is wanted now.
                        if (gPan > 0.0)
                            outEdit = clamp(outEdit, min(e, hist) - 0.03, max(e, hist) + 0.03);
                    }
                }
            }
        }

        // What has just come in, and has nothing to walk from, goes with what is next to it: held back as much.
        [branch] if (gPan > 0.0 && held < 1.0 && split && gRegionalReady != 0 && gTemporalValid != 0)
        {
            const float2 q = uv + MotionUvOffset(uv);
            const float2 inside = clamp(q, 0.02, 0.98);
            const float2 beside = saturate(uv + inside - q);
            const float4 was = gRegPrev.SampleLevel(gLinear, inside, 0);
            const float4 is = gRegNow.SampleLevel(gLinear, beside, 0);
            const float alike = 1.0 - smoothstep(0.04, 0.16, abs(was.a - is.a));
            outEdit -= HeldBack(is.rgb - was.rgb) * gPan * (1.0 - held) * (1.0 - held) * alike;
        }

        // DLSS 5 changes its mind: somebody it had darkened by a stop in front of a dark wood it brightens in front of the sky, from
        // one answer to the next, while the game's own light on him has not moved. What has been in view for a while keeps its
        // light and its tint then, and walks to the new ones, as an eye adapts. In view for a while: counted, or, where the whole
        // view turns, what hardly moves in it -- whom the camera follows. He may come closer meanwhile: his distance is not held to
        // be the same, only not another one altogether.
        [branch] if (gAntiPopStep > 0.0 && gTemporalValid != 0 && gTestB < 0.5)
        {
            const float2 q = uv + MotionUvOffset(uv);
            const float moved = length((q - uv) * float2(gWidth, gHeight)) * 1080.0 / float(gHeight);
            const float followed = smoothstep(12.0, 24.0, gViewSpeed) * (1.0 - smoothstep(0.3, 0.5, moved / max(gViewSpeed, 1.0)));
            const float known = max(smoothstep(8.0, 20.0, seen), followed);

            const float3 hist = gAux1.SampleLevel(gLinear, q, 0).rgb;
            const float3 differs = abs(e - hist);

            // Most of the picture is through here: nothing new was said about it.
            [branch] if (known > 0.0 && max(differs.r, max(differs.g, differs.b)) > 0.15 && all(q > 0.0) && all(q < 1.0))
            {
                const float far = gHistGuide.Load(int3(id.xy, 0)).x;
                const float2 px = 5.0 * float(gHeight) / 1080.0 / float2(gWidth, gHeight);
                float3 turned = 0.0;
                float on = 0.0;

                [unroll] for (int s5 = 0; s5 < 4; ++s5)
                {
                    const float2 o = float2(s5 & 1 ? px.x : -px.x, s5 & 2 ? px.y : -px.y);
                    const float w = smoothstep(0.6, 0.3, RelDepthDiff(gAux2.Load(int3((q + o) * float2(gWidth, gHeight), 0)).x, far));
                    turned += (gAux0.SampleLevel(gLinear, uv + o, 0).rgb - gAux1.SampleLevel(gLinear, q + o, 0).rgb) * w;
                    on += w;
                }

                turned /= max(on, 1.0);
                const float much = max(abs(turned.r), max(abs(turned.g), abs(turned.b)));
                // How much of the way to the new ones is gone on this frame already, and how much of it may be.
                const float gone = dot(outEdit - hist, turned) / max(dot(turned, turned), 1e-6);
                const float may = lerp(1.0, 1.0 - exp(-gAntiPopStep / 0.375), known * saturate(on * 0.5) * smoothstep(0.2, 0.45, much));
                outEdit -= turned * clamp(gone - may, 0.0, 1.0);
            }
        }

        const float eps = Eps();
        gOut0[id.xy] = float4(max((max(original.rgb, 0.0) + eps) * exp2(outEdit) - eps, 0.0), original.a);
        gOut3[id.xy] = float4(outEdit, seen);
        return;
    }

    if (gMode == 21)
    {
        // What the model did where the light changed since its answer before, gathered from some hundred pixels around, and
        // what it did there before that. gAux0: this answer's, one texel per 8x8 group; gAux1: gathered so far.
        // 54 rows are not a whole number of groups: what is past them would land on the next shelf.
        if (id.y >= gHeight)
            return;

        const float2 cell = (float2(id.xy) + 0.5) / float2(gWidth, gHeight);
        const float2 stride = float2(16.0 * gSrcH / 1080.0 / float(gSrcW), 16.0 / 1080.0);
        float4 near = 0.0, whole = 0.0;
        float weight = 0.0;

        // For the scenery: somebody in front of it is shaded in his own way, all the time. The farthest of the cell speaks for it.
        float behind = 0.0;

        [unroll] for (int c = 0; c < 5; ++c)
        {
            const float2 o = c == 4 ? 0.0 : float2(c & 1 ? 0.35 : -0.35, c & 2 ? 0.35 : -0.35);
            behind = max(behind, log2(LinDepth(gDepth.Load(int3(DepthTexel(cell + o / float2(gWidth, gHeight)), 0)).r)));
        }

        [loop] for (int y = -5; y <= 5; ++y)
        {
            [loop] for (int x = -5; x <= 5; ++x)
            {
                const float2 at = cell + float2(x, y) * stride;

                if (all(at >= 0.0) && all(at <= 1.0))
                {
                    const float apart = log2(LinDepth(gDepth.Load(int3(DepthTexel(at), 0)).r)) - behind;
                    const float k = exp(-float(x * x + y * y) / 28.0) * exp(-min(apart * apart * 14.0, 20.0));
                    near += gAux0.SampleLevel(gLinear, at, 0) * k;
                    weight += k;
                }
            }
        }

        near /= max(weight, 1e-4);

        // Over the whole picture, for the places that show nothing of their own.
        [loop] for (int j = 0; j < 9; ++j)
        {
            [loop] for (int i = 0; i < 16; ++i)
                whole += (gAccReset != 0 ? 0.0 : gAux1.SampleLevel(gLinear, Shelf((float2(i, j) + 0.5) / float2(16.0, 9.0), 0.0, 3.0), 0)) + near / 144.0;
        }

        const float4 sum = near + (gAccReset != 0 ? 0.0 : gAux1.Load(int3(id.xy, 0)) * 0.5);
        const float2 usual = float2(whole.x - 0.3e-4, whole.z - 0.3e-4) / (whole.yw + 1e-4);
        gOut0[id.xy] = sum;
        gOut1[id.xy] = float4(clamp((sum.xz + usual * 2e-4) / (sum.yw + 2e-4), float2(-1.5, -1.0), float2(0.5, 0.2)), sum.yw);

        // The pace of the tone around here: this answer less the one before, carried here (gHistTarget), a frame's share.
        float4 went = 0.0;

        [loop] for (int v = -3; v <= 3; ++v)
        {
            [loop] for (int u = -3; u <= 3; ++u)
            {
                const float2 at = cell + float2(u, v) * stride;
                const float2 from = at + MotionUvOffset(at);

                if (all(at >= 0.0) && all(at <= 1.0) && all(from >= 0.0) && all(from <= 1.0))
                {
                    const float linC = LinDepth(gDepth.Load(int3(DepthTexel(at), 0)).r);
                    const int2 there = int2(from * float2(gSrcW, gSrcH));
                    const float4 before = gHistTarget.Load(int3(there, 0));
                    // Only what has an answer of its own from then: scenery that came into view since holds nothing.
                    const float k = exp(-float(u * u + v * v) / 8.0) * smoothstep(0.02, 0.2, before.a) *
                                    (RelDepthDiff(gHistGuide.Load(int3(there, 0)).x, linC) < 0.1 ? 1.0 : 0.0);
                    went += float4(gAux2.Load(int3(int2(at * float2(gSrcW, gSrcH)), 0)).rgb - before.rgb, 1.0) * k;
                }
            }
        }

        const float3 pace = clamp(went.rgb / max(went.a, 1.0) / max(gSince, 1.0), -0.15, 0.15);
        const float3 paced = gAccReset != 0 ? 0.0 : gAux1.Load(int3(id.x, id.y + gHeight, 0)).rgb;
        // How far the pace before it told this one, here and around. A thousandfold: they are small numbers squared.
        float2 told = float2(dot(pace, paced), dot(paced, paced)) * 1000.0;

        if (gAccReset == 0)
        {
            [unroll] for (int n = 0; n < 5; ++n)
            {
                const float2 o = n == 4 ? 0.0 : float2(n & 1 ? 1.5 : -1.5, n & 2 ? 1.5 : -1.5) / float2(gWidth, gHeight);
                told += gAux1.SampleLevel(gLinear, Shelf(cell + o, 2.0, 3.0), 0).xy * 0.16;
            }
        }

        const float trust = saturate(told.x / (told.y + 0.1)) * 0.7;
        gOut0[uint2(id.x, id.y + gHeight)] = float4(pace, 1.0);
        gOut0[uint2(id.x, id.y + gHeight * 2)] = float4(told, 0.0, 0.0);
        gOut1[uint2(id.x, id.y + gHeight)] = float4(pace * trust, trust);
        return;
    }

    if (gMode == 22)
    {
        // Dispatched over the 8x8 groups: gWidth and gHeight are still the frame's.
        gOut0[id.xy] = DriftAt(id.xy);
        return;
    }

    if (gMode == 24)
    {
        // Dispatched over a third of the frame each way: gWidth and gHeight are still the frame's.
        gOut0[id.xy] = SeekAt(id.xy);
        return;
    }

    if (gMode == 20)
    {
        // Dispatched over the corners of the 8x8 groups: gWidth and gHeight are still the frame's.
        gOut0[id.xy] = float4(StirredAt(float2(id.xy) * 8.0), 0.0, 0.0);
        return;
    }

    if (gMode == 16)
    {
        // Once per frame, per depth texel (dispatched over the depth's valid region): the nearest-surface
        // motion every pass reads, instead of each pixel of each pass searching the 3x3 again.
        const int2 most = int2(gDepthW, gDepthH) - 1;
        int2 best = int2(id.xy);
        float nearest = 3.4e38;

        [unroll] for (int n = 0; n < 9; ++n)
        {
            const float l = sEditLuma[(gtid.y + n / 3) * 10 + gtid.x + n % 3];

            if (l < nearest)
            {
                nearest = l;
                best = clamp(int2(id.xy) + int2(n % 3 - 1, n / 3 - 1), int2(0, 0), most);
            }
        }

        const float2 bestUv = (float2(best) + 0.5) / float2(gDepthW, gDepthH);
        gOut0[id.xy] = float4(gMotion.Load(int3(MotionTexel(bestUv), 0)).xy * float2(gMvScaleX, gMvScaleY) / float2(gMotionW, gMotionH), 0.0, 0.0);
        return;
    }

    if (gMode == 18)
    {
        // CacheAsync. The model ran in the background on the frame two before this one (or more): gAux0 is
        // that frame composed with its answer, gAux1 that frame as the upscaler wrote it, gAux2 its depth. Its
        // edit is carried here along the motion chained since (gAux3), each tap admitted only where that
        // frame's depth agrees with this pixel's -- a cached frame's reprojection, the frames between at once.
        // Written as this frame times the carried edit (gOut1), so the capture reads it exactly as it reads the
        // model's own frame on a frame the model runs; black where nothing could be carried, which the capture
        // reads as no answer. gOut0 keeps this frame untouched for the capture and the apply.
        const float4 colour = gColour.Load(int3(id.xy, 0));
        gOut0[id.xy] = colour;

        const float linC = LinDepth(gDepth.Load(int3(DepthTexel(uv), 0)).r);
        const float2 q = uv + AccumulatedUvOffset(DepthTexel(uv));
        float3 carried = 0.0;

        if (all(q >= 0.0) && all(q <= 1.0))
        {
            const float2 size = float2(gWidth, gHeight);
            const float2 pos = q * size - 0.5;
            const int2 i0 = (int2) floor(pos);
            const float2 f = pos - floor(pos);
            float3 acc = 0.0;
            float wsum = 0.0;

            [unroll] for (int k = 0; k < 4; ++k)
            {
                const int2 o = int2(k & 1, k >> 1);
                const int2 t = clamp(i0 + o, int2(0, 0), int2(gWidth, gHeight) - 1);
                const float wb = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
                const float linThen = LinDepth(gAux2.Load(int3(DepthTexel((float2(t) + 0.5) / size), 0)).r);
                const float wd = saturate((2.0 * gDepthTol - RelDepthDiff(linThen, linC)) / max(gDepthTol, 1e-6));

                float ok;
                const float3 e = FreshEdit(gAux0.Load(int3(t, 0)).rgb, gAux1.Load(int3(t, 0)).rgb, ok);
                const float w = wb * wd * ok;
                acc += e * w;
                wsum += w;
            }

            if (wsum > 0.5)
            {
                const float eps = Eps();
                carried = max((max(colour.rgb, 0.0) + eps) * exp2(acc / wsum) - eps, 0.0);
            }
        }

        gOut1[id.xy] = float4(carried, colour.a);
        return;
    }

    if (gMode == 17)
    {
        // The 12 px tent of gAux0 at the centres of a quarter-size grid (gSrcW/H is the frame).
        // And how far away what it covers is (a: log2 depth): the light of somebody standing beside a spot is in the
        // tent too, and mode 10 has to know when he is no longer there.
        const float2 texel = 12.0 / float2(gSrcW, gSrcH);
        float3 acc = 0.0;
        float away = 0.0;

        [unroll] for (int r = 0; r < 9; ++r)
        {
            const float2 o = float2(r % 3 - 1, r / 3 - 1);
            const float wt = (o.x == 0 ? 2.0 : 1.0) * (o.y == 0 ? 2.0 : 1.0) / 16.0;
            acc += gAux0.SampleLevel(gLinear, uv + o * texel, 0).rgb * wt;
            const int2 t = clamp(int2((uv + o * texel) * float2(gSrcW, gSrcH)), int2(0, 0), int2(gSrcW, gSrcH) - 1);
            away += log2(max(gHistGuide.Load(int3(t, 0)).x, 1e-7)) * wt;
        }

        [branch] if (gTurnReady != 0)
            away += log2(TurnedAway(TurnAt(gHistEdit, uv).y));

        gOut0[id.xy] = float4(acc, away);
        return;
    }

    if (gMode == 12)
    {
        // Anti-ghosting: this frame's surroundings, each texel the mean normalised log luma of a 4x4
        // block of the frame (dispatched at a quarter size; gSrcW/H is the frame).
        float acc = 0.0;
        float n = 0.0;
        const float white = WhitePoint();

        [unroll] for (uint y = 0; y < 4; ++y)
        {
            [unroll] for (uint x = 0; x < 4; ++x)
            {
                const uint2 s = id.xy * 4u + uint2(x, y);

                if (s.x < gSrcW && s.y < gSrcH)
                {
                    acc += PrintOf(gColour.Load(int3(s, 0)).rgb, white).x;
                    n += 1.0;
                }
            }
        }

        gOut0[id.xy] = float4(n > 0.0 ? acc / n : 0.0, 0.0, 0.0, 0.0);
        return;
    }

    if (gMode == 13)
    {
        // The guided filter models the carried edit, window by window, as a linear function of the frame's
        // own log luma: a = cov(I, edit) / (var(I) + eps), b = mean(edit) - a mean(I). Where the frame has
        // structure the edit keeps the structure that follows it; where the frame is flat (the wall a
        // character walked away from) a goes to zero and the edit to its local mean -- the ghost's
        // outline has nothing in the frame to hold on to. He et al., computed at half size ("fast").
        //
        // This pass: 2x2 means of I, I^2, the edit and I x edit, at half size (gSrcW/H is the frame).
        float I1 = 0.0, I2 = 0.0, n = 0.0;
        float3 p1 = 0.0, Ip = 0.0;
        const float white = WhitePoint();

        [unroll] for (uint y = 0; y < 2; ++y)
        {
            [unroll] for (uint x = 0; x < 2; ++x)
            {
                const uint2 s = id.xy * 2u + uint2(x, y);

                if (s.x < gSrcW && s.y < gSrcH)
                {
                    const float I = PrintOf(gColour.Load(int3(s, 0)).rgb, white).x;
                    const float3 e = gAux0.Load(int3(s, 0)).rgb;
                    I1 += I;
                    I2 += I * I;
                    p1 += e;
                    Ip += I * e;
                    n += 1.0;
                }
            }
        }

        n = max(n, 1.0);
        gOut0[id.xy] = float4(I1 / n, I2 / n, p1.r / n, p1.g / n);
        gOut1[id.xy] = float4(p1.b / n, Ip / n);
        return;
    }

    if (gMode == 14)
    {
        // The window means, then the coefficients (gWidth/H is the half size).
        static const int R = 1; // kDlssNrCacheGuidedRadius
        float4 s0 = 0.0, s1 = 0.0;

        [unroll] for (int dy = -R; dy <= R; ++dy)
        {
            [unroll] for (int dx = -R; dx <= R; ++dx)
            {
                const int2 t = clamp(int2(id.xy) + int2(dx, dy), int2(0, 0), int2(gWidth, gHeight) - 1);
                s0 += gGuide0.Load(int3(t, 0));
                s1 += gGuide1.Load(int3(t, 0));
            }
        }

        s0 /= (float) ((2 * R + 1) * (2 * R + 1));
        s1 /= (float) ((2 * R + 1) * (2 * R + 1));

        const float mI = s0.x;
        const float varI = max(s0.y - mI * mI, 0.0);
        const float3 mp = float3(s0.z, s0.w, s1.x);
        const float3 a = (s1.yzw - mI * mp) / (varI + max(gGuidedEps, 1e-5));

        gOut0[id.xy] = float4(a, 0.0);
        gOut1[id.xy] = float4(mp - a * mI, 0.0);
        return;
    }

    if (gMode == 15)
    {
        // The edit rebuilt from this frame, a and b averaged over the windows covering the pixel (a tent
        // of four bilinear reads), and blended in by how far the edit has travelled: a fresh edit is the
        // model's own and is left alone, so nothing changes standing still.
        const float4 original = gColour.Load(int3(id.xy, 0));
        const float3 raw = gAux0.Load(int3(id.xy, 0)).rgb;
        const float4 meta = gHistMeta.Load(int3(id.xy, 0));

        const float2 t = 0.5 / float2(max(gHalfW, 1u), max(gHalfH, 1u));
        float3 A = 0.0, B = 0.0;

        [unroll] for (int k = 0; k < 4; ++k)
        {
            const float2 o = float2(k & 1 ? t.x : -t.x, k & 2 ? t.y : -t.y);
            A += gGuide0.SampleLevel(gLinear, uv + o, 0).rgb;
            B += gGuide1.SampleLevel(gLinear, uv + o, 0).rgb;
        }

        const float3 rebuilt = 0.25 * (A * NormLogLuma(original.rgb) + B);
        const float weight = saturate(gGuidedStrength) * saturate(meta.z / 2.0);
        const float3 edit = ClampEdit(lerp(raw, rebuilt, weight), max(gLowGain, gHighGain));

        if (gTemporal > 0.0 || gAntiPopStep > 0.0)
        {
            gOut3[id.xy] = float4(edit, 1.0);
            return;
        }

        const float eps = Eps();
        gOut0[id.xy] = float4(max((max(original.rgb, 0.0) + eps) * exp2(edit) - eps, 0.0), original.a);
        return;
    }

    if (gMode == 7)
    {
        // The measurement dump: the frame, the model's frame, and the geometry the offline script
        // needs to reproject -- motion as a uv offset to the previous frame, pseudo-linear depth, and
        // the frame's log luma -- all at display resolution and in fixed formats.
        const float4 colour = gColour.Load(int3(id.xy, 0));
        gOut0[id.xy] = float4(max(colour.rgb, 0.0), 1.0);
        gOut3[id.xy] = float4(max(gAux0.Load(int3(id.xy, 0)).rgb, 0.0), 1.0);

        const float linC = LinDepth(gDepth.Load(int3(DepthTexel(uv), 0)).r);
        float last = LogLuma(colour.rgb);

        // A recording takes the game's own depth (gAux1, gSrcH: reversed) in its place: linC has the far scenery merged.
        if (gSrcW != 0)
        {
            const float d = gAux1.Load(int3(DepthTexel(uv), 0)).r;
            last = gSrcH != 0 ? 1.0 / max(d, 1e-7) : 1.0 / max(1.0 - d, 1e-7);
        }

        gOut1[id.xy] = float4(MotionUvOffset(uv), linC, last);
        return;
    }
}
