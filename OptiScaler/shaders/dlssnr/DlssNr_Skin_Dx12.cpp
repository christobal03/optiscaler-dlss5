#include "pch.h"
#include "DlssNr_Skin_Dx12.h"
#include <dlssnr/DlssNr_GpuTrace.h>
#include <dlssnr/DlssNr_SkinWeights.h>
#include "../Shader_Common.h"

#include <cmath>
#include <fstream>
#include <string>
#include <thread>

// One number for each token: 256 of the model's, each by its weight. Sixteen bytes of a token lie together.
static const char* kSkinReadHlsl = R"(
cbuffer C : register(b0) { uint Tokens; uint Half; uint Set; float Bias; };
RWByteAddressBuffer Tensor : register(u0);
RWByteAddressBuffer Scores : register(u1);

float OfByte(uint b)
{
    uint e = (b >> 3) & 15, m = (b & 7) + (e != 0 ? 8 : 0);
    return ((b & 128) != 0 ? -1.0 : 1.0) * (float) m * exp2((float) max(e, 1) - 10.0);
}

[numthreads(64, 1, 1)]
void Read(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Tokens) return;

    float sum = Bias;
    uint tiles = Half ? 32 : 16, each = Half ? 8 : 16;

    [loop] for (uint t = 0; t < tiles; ++t)
    {
        uint4 v = Tensor.Load4((t * (Tokens / 32) + (id.x >> 5)) * 512 + (id.x & 31) * 16);

        [loop] for (uint k = 0; k < each; ++k)
        {
            float x = Half ? f16tof32((v[k >> 1] >> ((k & 1) * 16)) & 0xffff) : OfByte((v[k >> 2] >> ((k & 3) * 8)) & 0xff);
            sum += x * W[Set + t * each + k];
        }
    }

    Scores.Store(id.x * 4, asuint(abs(sum) < 100.0 ? sum : 0.0));
}
)";

static const char* kSkinHlsl = R"(
cbuffer C : register(b0)
{
    uint2 Size; uint2 Tokens;
    float2 Model; uint2 MotionSize;
    float2 MvToUv; float Age; float Restart;
    float WhiteInv; float Dark; float Strength; float Colour;
    float Soft; float Radius; float Show; float TokenSince;
    uint2 Less; float Follow; float Pad;
};
Texture2D<float4> T0 : register(t0);
Texture2D<float4> T1 : register(t1);
Texture2D<float4> T2 : register(t2);
Texture2D<float4> T3 : register(t3);
Texture2D<float4> T4 : register(t4);
RWTexture2D<float4> Out0 : register(u0);
RWByteAddressBuffer Scores : register(u1);
RWTexture2D<float4> Out1 : register(u2);
SamplerState Linear : register(s0);

static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);

// As the eye has it, for likeness only.
float3 Seen(float3 c)
{
    c = max(c, 0.0);
    return pow(saturate(WhiteInv > 0.0 ? c * WhiteInv : c), 1.0 / 2.2);
}

// The picture may be a part of a larger texture.
float2 Whole(Texture2D<float4> t)
{
    float2 size;
    t.GetDimensions(size.x, size.y);
    return size;
}

// From here to where it was a frame before.
float2 Moved(Texture2D<float4> motion, float2 uv)
{
    float2 mv = motion.Load(int3(min(uint2(saturate(uv) * MotionSize), MotionSize - 1), 0)).rg * MvToUv;
    return all(abs(mv) < 4.0) ? mv : 0.0;
}

// T0 game, T1 motion, T2 these a run of the model before: the colour of each token, and its number, steadied where nothing goes on.
[numthreads(8, 8, 1)]
void Token(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Tokens)) return;

    float2 first = float2(id.xy) * 16.0;

    if (any(first >= Model))
    {
        Out0[id.xy] = float4(-1.0, 0.0, 0.0, 0.0);
        return;
    }

    // The model saw the picture of some frames ago; what was there is a little further on now.
    float2 last = min(first + 16.0, Model), centre = (first + last) * 0.5 / Model;
    float2 mv = Moved(T1, centre), by = mv * Age;
    float2 part = float2(Size) / Whole(T0);
    float3 sum = 0.0;

    [unroll] for (int y = 0; y < 4; ++y)
        [unroll] for (int x = 0; x < 4; ++x)
            sum += Seen(T0.SampleLevel(Linear, saturate(lerp(first, last, (float2(x, y) + 0.5) / 4.0) / Model - by) * part, 0).rgb);

    float raw = asfloat(Scores.Load((id.y * Tokens.x + id.x) * 4));
    float2 from = centre + mv * TokenSince;

    // Where things move it goes along with them, and is held to less firmly.
    if (TokenSince > 0.5 && all(from >= 0.0) && all(from <= 1.0))
    {
        float2 size;
        T2.GetDimensions(size.x, size.y);
        float2 at = clamp(from * Model / 16.0, 0.5, float2(Tokens) - 0.5);
        float was = T2.SampleLevel(Linear, at / size, 0).a;
        raw += (was - raw) * lerp(0.94, 0.75, smoothstep(0.5, 2.0, length(mv * Model))) * (1.0 - smoothstep(0.15, 0.4, abs(raw - was)));
    }

    Out0[id.xy] = float4(sum / 16.0, raw);
}

// T0 game, T1 motion, T2 the tokens, T3 what it was a frame before: the skin along the edges of the picture.
[numthreads(8, 8, 1)]
void Lay(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Size)) return;

    float2 uv = (float2(id.xy) + 0.5) / float2(Size), mv = Moved(T1, uv);
    float2 at = (uv + mv * Age) * Model / 16.0 - 0.5, part = frac(at);
    int2 first = int2(floor(at));
    float4 t[4];
    int k;

    [unroll] for (k = 0; k < 4; ++k)
        t[k] = T2.Load(int3(clamp(first + int2(k & 1, k >> 1), 0, int2(Tokens) - 1), 0));

    // No skin anywhere near, as on most of a picture: nothing more to look at.
    if (max(max(t[0].a, t[1].a), max(t[2].a, t[3].a)) < 0.25)
    {
        Out0[id.xy] = 0.0;
        return;
    }

    float3 here = Seen(T0.Load(int3(id.xy, 0)).rgb);
    float sum = 0.0, all_ = 0.0;

    [unroll] for (k = 0; k < 4; ++k)
    {
        float3 d = here - t[k].rgb;
        float w = ((k & 1) ? part.x : 1.0 - part.x) * ((k >> 1) ? part.y : 1.0 - part.y) * max(exp(-0.5 * dot(d, d) / (0.12 * 0.12)), 1e-3);
        w *= t[k].r < -0.5 ? 0.0 : 1.0;
        sum += t[k].a * w, all_ += w;
    }

    float m = all_ > 1e-8 ? smoothstep(0.25, 0.45, sum / all_) : 0.0;
    float2 q = uv + mv;

    if (Restart < 0.5 && all(q >= 0.0) && all(q <= 1.0))
        m = saturate(lerp(m, clamp(T3.SampleLevel(Linear, q, 0).r, m - 0.25, m + 0.25), 0.5));

    Out0[id.xy] = m;
}

float3 Encode(float3 c)
{
    c = max(c, 0.0);
    return WhiteInv > 0.0 ? sqrt(c * WhiteInv) : c;
}

float3 Decode(float3 c)
{
    c = max(c, 0.0);
    return WhiteInv > 0.0 ? c * c / WhiteInv : c;
}

float3 Near(float2 at)
{
    return Encode(T0.SampleLevel(Linear, clamp(at, 0.5, float2(Size) - 0.5) / Whole(T0), 0).rgb);
}

// How alike: in light, and in red, which is what skin differs by from nearly all else.
float Alike(float3 a, float3 b)
{
    float la = dot(a, float3(0.299, 0.587, 0.114)), lb = dot(b, float3(0.299, 0.587, 0.114));
    float l = (la - lb) / (0.12 * lb + 0.01), r = ((a.r - la) - (b.r - lb)) / 0.03;
    return exp(-min(l * l + r * r, 60.0));
}

// The light that goes into the skin comes out a little further on, the red furthest. Most of the fine detail stays.
float3 Softened(float2 centre, float3 pixel, float by)
{
    float3 low = 0.0;
    float all_ = 0.0;

    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x)
        {
            float3 s = Near(centre + float2(x, y) * 1.5);
            float w = (x ? 0.4 : 0.2) * (y ? 0.4 : 0.2) * Alike(s, pixel);
            low += s * w, all_ += w;
        }

    low /= all_;

    float3 sigma = float3(7.0, 3.5, 2.0) * (Radius / 14.0), sum = low, weights = 1.0;

    [loop] for (int i = 0; i < 10; ++i)
    {
        float r = Radius * sqrt((i + 0.5) / 10.0), a = i * 2.39996323;
        float2 at = centre + r * float2(cos(a), sin(a));
        float3 s = Near(at);
        float3 w = exp(-(r * r) / (2.0 * sigma * sigma)) * T2.SampleLevel(Linear, clamp(at, 0.5, float2(Size) - 0.5) / float2(Size), 0).r * Alike(s, low);
        sum += s * w, weights += w;
    }

    // In its upper half the setting goes at the fine detail as well.
    return lerp(pixel, sum / weights + (0.6 - 0.45 * saturate(Soft * 2.0 - 1.0)) * (pixel - low), by);
}

float3 Logs(Texture2D<float4> t, float2 at)
{
    return log2(max(t.SampleLevel(Linear, clamp(at, 0.5, float2(Size) - 0.5) / Whole(t), 0).rgb, 0.0) + Dark);
}

// T0 edited, T1 game, T2 the skin, T3 motion, T4 these a frame before. The model changes its mind about the light of a face from one run to the
// next, in patches as large as its tokens, and the more where things move. What it does to the skin is followed slowly, then, along with the
// motion. All by how much of it is skin.
[numthreads(8, 8, 1)]
void Hold(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Less)) return;

    float4 sum = 0.0;

    [unroll] for (int k = 0; k < 4; ++k)
    {
        float2 at = float2(id.xy * 4) + 1.0 + 2.0 * float2(k & 1, k >> 1);
        float m = T2.SampleLevel(Linear, clamp(at, 0.5, float2(Size) - 0.5) / float2(Size), 0).r;

        [branch] if (m > 0.004)
            sum += float4(clamp(Logs(T0, at) - Logs(T1, at), -4.0, 4.0), 1.0) * m;
    }

    if (sum.a < 0.02)
    {
        Out0[id.xy] = 0.0;
        Out1[id.xy] = 0.0;
        return;
    }

    float3 now = sum.rgb / sum.a, held = now;
    float2 uv = (float2(id.xy * 4) + 2.0) / float2(Size), q = uv + Moved(T3, uv);

    if (Restart < 0.5 && all(q >= 0.0) && all(q <= 1.0))
    {
        float4 was = T4.SampleLevel(Linear, clamp(q * float2(Size) / 4.0, 0.5, float2(Less) - 0.5) / float2(Less), 0);

        if (was.a > 0.02)
            held = lerp(clamp(was.rgb / was.a, now - 0.5, now + 0.5), now, Follow);
    }

    float part = sum.a * 0.25;
    Out0[id.xy] = float4(held * part, part);
    Out1[id.xy] = float4((held - now) * part, part);
}

// T0 how far that is from what it did on this frame. The features of the face, which are finer, are left as they are.
[numthreads(8, 8, 1)]
void Even(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Less)) return;

    float part = T0.Load(int3(id.xy, 0)).a;
    float4 sum = 0.0;

    [branch] if (part > 0.0)
    {
        [unroll] for (int y = -2; y <= 2; ++y)
            [unroll] for (int x = -2; x <= 2; ++x)
                sum += T0.Load(int3(clamp(int2(id.xy) + int2(x, y) * 2, 0, int2(Less) - 1), 0)) * exp(-0.5 * float(x * x + y * y));
    }

    Out0[id.xy] = sum.a > 0.0 ? float4(sum.rgb / sum.a * part, part) : 0.0;
}

// T0 edited, T1 game, T2 the skin, T3 what the model has too much or too little of on this frame.
[numthreads(8, 8, 1)]
void Apply(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Size)) return;

    float m = T2.Load(int3(id.xy, 0)).r;

    if (m < 0.004) return;

    float4 e = T0.Load(int3(id.xy, 0));

    if (Show > 0.5)
    {
        Out0[id.xy] = float4(lerp(e.rgb, Decode(float3(0.1, 0.9, 0.3)), 0.6 * m), e.a);
        return;
    }

    float3 c = max(e.rgb, 0.0), result = c;

    if (Soft > 0.0)
        result = Decode(Softened(float2(id.xy) + 0.5, Encode(c), m * Soft));

    // What DLSS 5 has made of the pixel, in its light and in its colour: more of it or less.
    float3 g = max(T1.Load(int3(id.xy, 0)).rgb, 0.0) + Dark, by = log2((c + Dark) / g);
    float light = log2(dot(c + Dark, kLuma) / dot(g, kLuma));
    float4 late = T3.SampleLevel(Linear, clamp((float2(id.xy) + 0.5) / 4.0, 0.5, float2(Less) - 0.5) / float2(Less), 0);
    float3 d = late.a > 0.004 ? late.rgb / late.a : 0.0;
    float dark = log2(dot((c + Dark) * exp2(d), kLuma) / dot(c + Dark, kLuma));
    by += d, light += dark;
    float3 more = clamp(d + light * (Strength - 1.0) + (by - light) * (Colour - 1.0), -2.0, 2.0) * m;

    if (any(abs(more) > 0.002))
        result = max((result + Dark) * exp2(more) - Dark, 0.0);

    Out0[id.xy] = float4(all(abs(result) < 65000.0) ? result : c, e.a);
}
)";

static const char* kSkinDumpHlsl = R"(
cbuffer C : register(b0) { uint Count; };
RWByteAddressBuffer Tensor : register(u0);
RWByteAddressBuffer To : register(u1);

[numthreads(64, 1, 1)]
void Numbers(uint3 id : SV_DispatchThreadID, uint3 g : SV_GroupID)
{
    uint at = id.y * 65536 + id.x;
    if (at < Count) To.Store4(at * 16, Tensor.Load4(at * 16));
}
)";

// Put behind kSkinHlsl.
static const char* kSkinDumpPictureHlsl = R"(
[numthreads(8, 8, 1)]
void Picture(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Tokens * 8)) return;

    float2 uv = (float2(id.xy) + 0.5) * 2.0 / Model;
    uint3 c = all(uv < 1.0) ? (uint3) (Seen(T0.SampleLevel(Linear, uv * float2(Size) / Whole(T0), 0).rgb) * 255.0 + 0.5) : 0;
    Scores.Store((Tokens.x * Tokens.y + 31) / 32 * 32 * 256 + (id.y * Tokens.x * 8 + id.x) * 4, c.r | (c.g << 8) | (c.b << 16));
}
)";

static constexpr auto kSkinRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
static constexpr auto kSkinRest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

static DXGI_FORMAT SkinViewFormat(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return f;
    }
}

static void SkinBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
    list->ResourceBarrier(1, &b);
}

static void SkinWritten(ID3D12GraphicsCommandList* list, ID3D12Resource* r)
{
    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = r;
    list->ResourceBarrier(1, &b);
}

DlssNrSkin_Dx12::~DlssNrSkin_Dx12()
{
    IUnknown* all[] = { _dumpPso[0], _dumpPso[1], _dump, _dumpBack, _readRoot, _root, _readPso, _pso[0], _pso[1], _pso[2], _pso[3], _pso[4], _held[0], _held[1], _late[0], _late[1], _heap, _scores[0], _scores[1], _token[0], _token[1], _mask[0], _mask[1] };

    for (IUnknown* u : all)
        if (u != nullptr)
            u->Release();
}

bool DlssNrSkin_Dx12::Init(ID3D12Device* device)
{
    _device = device;

    auto signature = [&](const D3D12_ROOT_SIGNATURE_DESC& rs, ID3D12RootSignature** out)
    {
        ID3DBlob* blob = nullptr;
        ID3DBlob* error = nullptr;
        HRESULT hr = D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);

        if (SUCCEEDED(hr))
            hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(out));

        if (blob != nullptr)
            blob->Release();

        if (error != nullptr)
            error->Release();

        return SUCCEEDED(hr);
    };

    auto pipeline = [&](const std::string& code, const char* entry, ID3D12RootSignature* root, ID3D12PipelineState** out)
    {
        ID3DBlob* cs = CompileShader(code.c_str(), entry, "cs_5_0");

        if (cs == nullptr)
            return false;

        D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
        pd.pRootSignature = root;
        pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
        const HRESULT hr = device->CreateComputePipelineState(&pd, IID_PPV_ARGS(out));
        cs->Release();
        return SUCCEEDED(hr);
    };

    // In the middle of the model's own work: no table, so no heap of its list is changed.
    D3D12_ROOT_PARAMETER read[3] {};
    read[0].ParameterType = read[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    read[1].Descriptor.ShaderRegister = 1;
    read[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    read[2].Constants = { 0, 0, 4 };

    if (!signature({ 3, read, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE }, &_readRoot))
        return false;

    std::string weights = "static const float W[1024] = {";

    for (const auto* set : { &DlssNrSkinRead::kLarge, &DlssNrSkinRead::kSmall, &DlssNrSkinRead::kSmallHalf, &DlssNrSkinRead::kSmallMadeOver })
        for (int k = 0; k < 256; ++k)
        {
            char text[32];
            snprintf(text, sizeof(text), "%.9g,", set->w[DlssNrSkinRead::WeightOf(k)]);
            weights += text;
        }

    weights.back() = '}';

    if (!pipeline(weights + ";\n" + kSkinReadHlsl, "Read", _readRoot, &_readPso))
        return false;

    // u1 is the numbers', in the root.
    D3D12_DESCRIPTOR_RANGE ranges[3] {};
    ranges[0] = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kSrvs, 0, 0, 0 };
    ranges[1] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, kSrvs };
    ranges[2] = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 2, 0, kSrvs + 1 };

    D3D12_ROOT_PARAMETER params[3] {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = { 3, ranges };
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = { 0, 0, sizeof(Constants) / 4 };
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[2].Descriptor.ShaderRegister = 1;

    D3D12_STATIC_SAMPLER_DESC smooth {};
    smooth.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    smooth.AddressU = smooth.AddressV = smooth.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smooth.MaxLOD = D3D12_FLOAT32_MAX;
    smooth.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    if (!signature({ 3, params, 1, &smooth, D3D12_ROOT_SIGNATURE_FLAG_NONE }, &_root))
        return false;

    const char* entries[] = { "Token", "Lay", "Apply", "Hold", "Even" };

    for (int i = 0; i < (int) std::size(entries); ++i)
        if (!pipeline(kSkinHlsl, entries[i], _root, &_pso[i]))
            return false;

    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = kTokens * 4;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    for (auto& s : _scores)
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&s))))
            return false;

    D3D12_DESCRIPTOR_HEAP_DESC hd { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * kViews, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    return SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&_heap)));
}

ID3D12Resource* DlssNrSkin_Dx12::DumpBuffer(D3D12_HEAP_TYPE type)
{
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = type;
    D3D12_RESOURCE_DESC d {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = kDumpBytes;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = type == D3D12_HEAP_TYPE_DEFAULT ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource* made = nullptr;
    _device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, type == D3D12_HEAP_TYPE_DEFAULT ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                     IID_PPV_ARGS(&made));
    return made;
}

void DlssNrSkin_Dx12::Dump(const std::filesystem::path& folder, double now)
{
    if (!Ready() || _dumped >= kDumps)
        return;

    // Six frames after it was asked of the GPU it is there.
    if (_dumping == Dumping::OnItsWay && now - _dumpAt > 1.0)
    {
        void* data = nullptr;
        const UINT64 size = (UINT64) _dumpOf.Tokens() * (256 + 64 * 4);
        const D3D12_RANGE read { 0, (SIZE_T) size }, none {};
        _dumping = Dumping::No;

        if (SUCCEEDED(_dumpBack->Map(0, &read, &data)))
        {
            std::vector<char> bytes((const char*) data, (const char*) data + size);
            _dumpBack->Unmap(0, &none);
            const unsigned int head[8] = { 0x4E494B53u, _dumpOf.cols, _dumpOf.rows, _dumpOf.modelWidth, _dumpOf.modelHeight, _dumpBytes, _dumpNet, 1 };
            bytes.insert(bytes.begin(), (const char*) head, (const char*) head + sizeof(head));
            const auto file = folder / std::format("skin-{:02}.bin", ++_dumped);
            std::thread(
                [file, bytes = std::move(bytes)]
                {
                    std::error_code error;
                    std::filesystem::create_directories(file.parent_path(), error);
                    std::ofstream(file, std::ios::binary).write(bytes.data(), (std::streamsize) bytes.size());
                })
                .detach();
            LOG_INFO("DLSS-NR: the model's numbers of the skin and their picture: skin-{:02}.bin", _dumped);
        }
    }

    if (_dumping != Dumping::No || now - _dumpAt < 3.0)
        return;

    _dumpAt = now;

    if (_dump == nullptr)
    {
        auto pipeline = [&](const std::string& code, const char* entry, ID3D12RootSignature* root, ID3D12PipelineState** out)
        {
            ID3DBlob* cs = CompileShader(code.c_str(), entry, "cs_5_0");

            if (cs == nullptr)
                return false;

            D3D12_COMPUTE_PIPELINE_STATE_DESC pd {};
            pd.pRootSignature = root;
            pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
            const HRESULT hr = _device->CreateComputePipelineState(&pd, IID_PPV_ARGS(out));
            cs->Release();
            return SUCCEEDED(hr);
        };
        _dump = DumpBuffer(D3D12_HEAP_TYPE_DEFAULT), _dumpBack = DumpBuffer(D3D12_HEAP_TYPE_READBACK);

        if (_dump == nullptr || _dumpBack == nullptr || !pipeline(kSkinDumpHlsl, "Numbers", _readRoot, &_dumpPso[0]) ||
            !pipeline(std::string(kSkinHlsl) + kSkinDumpPictureHlsl, "Picture", _root, &_dumpPso[1]))
        {
            _dumped = kDumps;
            return;
        }
    }

    _dumping = Dumping::Numbers;
}

static bool SkinTexture(ID3D12Device* device, unsigned int width, unsigned int height, DXGI_FORMAT format, ID3D12Resource** out)
{
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = width;
    d.Height = height;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, kSkinRest, nullptr, IID_PPV_ARGS(out)));
}

bool DlssNrSkin_Dx12::Create(unsigned int width, unsigned int height)
{
    _w = width, _h = height;
    _now = 0;
    _fresh = true;

    // Of every size there can be: a token is sixteen pixels of a picture that is never larger than this.
    for (auto& t : _token)
        if (t == nullptr && !SkinTexture(_device, 512, 512, DXGI_FORMAT_R16G16B16A16_FLOAT, &t))
            return false;

    if (!SkinTexture(_device, width, height, DXGI_FORMAT_R16_FLOAT, &_mask[0]) || !SkinTexture(_device, width, height, DXGI_FORMAT_R16_FLOAT, &_mask[1]))
        return false;

    for (ID3D12Resource** r : { &_held[0], &_held[1], &_late[0], &_late[1] })
        if (!SkinTexture(_device, (width + 3) / 4, (height + 3) / 4, DXGI_FORMAT_R16G16B16A16_FLOAT, r))
            return false;

    return true;
}

void DlssNrSkin_Dx12::Read(ID3D12GraphicsCommandList* list, const DlssNrSkinRead::Found& found, unsigned int modelWidth, unsigned int modelHeight,
                           unsigned int frame, bool ours, bool madeOver)
{
    const unsigned int tokens = (found.cols * found.rows + 31) / 32 * 32;

    // All of its picture is in there, and not much more than it.
    if (!Ready() || tokens == 0 || tokens > kTokens || found.cols * 16 < modelWidth || found.rows * 16 < modelHeight || found.cols * 16 > modelWidth + 256 ||
        found.rows * 16 > modelHeight + 256)
        return;

    const int into = 1 - _ready;
    const auto& weights = found.net == 0 ? DlssNrSkinRead::kLarge : madeOver ? DlssNrSkinRead::kSmallMadeOver : found.bytes == 1 ? DlssNrSkinRead::kSmall : DlssNrSkinRead::kSmallHalf;

    struct
    {
        UINT tokens, half, set;
        float bias;
    } c { tokens, found.bytes == 2 ? 1u : 0u, found.net == 0 ? 0u : madeOver ? 768u : found.bytes == 1 ? 256u : 512u, weights.bias };

    SkinWritten(list, nullptr);
    list->SetComputeRootSignature(_readRoot);
    list->SetPipelineState(_readPso);
    list->SetComputeRootUnorderedAccessView(0, found.tensor);
    list->SetComputeRootUnorderedAccessView(1, _scores[into]->GetGPUVirtualAddress());
    list->SetComputeRoot32BitConstants(2, 4, &c, 0);

    if (!found.uneven)
        list->Dispatch((tokens + 63) / 64, 1, 1);

    if (_dumping == Dumping::Numbers && !ours)
    {
        list->SetPipelineState(_dumpPso[0]);
        list->SetComputeRootUnorderedAccessView(1, _dump->GetGPUVirtualAddress());
        const UINT count = tokens * 16;
        list->SetComputeRoot32BitConstants(2, 1, &count, 0);
        list->Dispatch(1024, (count + 65535) / 65536, 1);
        _dumping = Dumping::Picture, _dumpFrame = frame, _dumpBytes = (unsigned int) found.bytes, _dumpNet = (unsigned int) found.net;
        _dumpOf = { found.cols, found.rows, modelWidth, modelHeight, frame };
    }

    SkinWritten(list, nullptr);

    if (found.uneven)
        return;

    _got[into] = { found.cols, found.rows, modelWidth, modelHeight, frame };
    ++_reads;

    if (ours)
        _pending = into;
    else
        _ready = into, _pending = -1, _has = _new = true;
}

void DlssNrSkin_Dx12::Landed()
{
    if (_pending < 0)
        return;

    _ready = _pending, _pending = -1;
    _has = _new = true;
}

void DlssNrSkin_Dx12::Run(ID3D12GraphicsCommandList* list, const Frame& f)
{
    const Got& got = _got[_ready];
    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (_slot++ % kSlots) * kViews;
    auto cpu = _heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = _heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T) base * step;
    gpu.ptr += (UINT64) base * step;

    auto views = [&](std::initializer_list<ID3D12Resource*> reads, ID3D12Resource* write, ID3D12Resource* second = nullptr)
    {
        for (UINT i = 0; i < kSrvs; ++i)
        {
            ID3D12Resource* r = i < reads.size() ? *(reads.begin() + i) : nullptr;
            D3D12_SHADER_RESOURCE_VIEW_DESC v {};
            v.Format = r != nullptr ? SkinViewFormat(r->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            v.Texture2D.MipLevels = 1;
            _device->CreateShaderResourceView(r, &v, cpu);
            cpu.ptr += step;
        }

        for (ID3D12Resource* r : { write, second })
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC u {};
            u.Format = r != nullptr ? SkinViewFormat(r->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
            u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            _device->CreateUnorderedAccessView(r, nullptr, &u, cpu);
            cpu.ptr += step;
        }
    };

    // Of another size than before: nothing of before is of any use.
    const bool other = got.cols != _tokenCols || got.rows != _tokenRows;
    const bool token = _new || other;
    const int tokenWas = _tokenNow, tokenNow = token ? 1 - _tokenNow : _tokenNow;
    const int was = _now, now = 1 - _now;
    views({ f.game, f.motion, _token[1 - tokenNow] }, _token[tokenNow]);
    views({ f.game, f.motion, _token[tokenNow], _mask[was] }, _mask[now]);
    views({ f.edited, f.game, _mask[now], _late[1] }, f.target);
    views({ f.edited, f.game, _mask[now], f.motion, _held[was] }, _held[now], _late[0]);
    views({ _late[0] }, _late[1]);

    Constants c {};
    c.size[0] = _w, c.size[1] = _h;
    c.tokens[0] = got.cols, c.tokens[1] = got.rows;
    c.model[0] = (float) got.modelWidth, c.model[1] = (float) got.modelHeight;
    c.motionSize[0] = std::max(f.motionWidth, 1u), c.motionSize[1] = std::max(f.motionHeight, 1u);
    c.mvToUv[0] = f.mvToUvX, c.mvToUv[1] = f.mvToUvY;
    c.age = (float) std::min(f.frame - got.frame, 8u);
    c.restart = f.restart || _fresh ? 1.0f : 0.0f;
    c.tokenSince = f.restart || _tokenFresh || other ? 0.0f : (float) std::clamp(got.frame - _tokenFrame, 1u, 30u);
    c.less[0] = (_w + 3) / 4, c.less[1] = (_h + 3) / 4;
    // A third of a second, whatever the rate.
    const auto time = std::chrono::steady_clock::now();
    c.follow = 1.0f - (float) std::exp(-std::clamp(std::chrono::duration<double>(time - _ranAt).count(), 0.002, 0.1) / 0.35);
    _ranAt = time;
    c.whiteInv = f.white > 0.0f ? 1.0f / f.white : 0.0f;
    c.dark = std::max(f.dark, 1e-7f);
    c.strength = f.strength, c.colour = f.colour, c.soft = f.soft;
    c.radius = 11.0f * (float) _h / 1152.0f;
    c.show = f.show ? 1.0f : 0.0f;

    DlssNr::GpuTrace::Mark(list, L"skin");
    list->SetDescriptorHeaps(1, &_heap);
    list->SetComputeRootSignature(_root);
    list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &c, 0);
    list->SetComputeRootUnorderedAccessView(2, _scores[_ready]->GetGPUVirtualAddress());

    auto run = [&](int pso, UINT set, UINT width, UINT height)
    {
        list->SetComputeRootDescriptorTable(0, { gpu.ptr + (UINT64) set * (kSrvs + kUavs) * step });
        list->SetPipelineState(pso < 0 ? _dumpPso[1] : _pso[pso]);
        list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    };

    if (token)
    {
        SkinBarrier(list, _token[tokenWas], kSkinRest, kSkinRead);
        run(0, 0, got.cols, got.rows);
        SkinBarrier(list, _token[tokenWas], kSkinRead, kSkinRest);
    }

    SkinBarrier(list, _token[tokenNow], kSkinRest, kSkinRead);
    SkinBarrier(list, _mask[was], kSkinRest, kSkinRead);
    run(1, 1, _w, _h);
    SkinBarrier(list, _mask[now], kSkinRest, kSkinRead);

    if (!f.show)
    {
        SkinBarrier(list, _held[was], kSkinRest, kSkinRead);
        run(3, 3, c.less[0], c.less[1]);
        SkinBarrier(list, _held[was], kSkinRead, kSkinRest);
        SkinBarrier(list, _late[0], kSkinRest, kSkinRead);
        run(4, 4, c.less[0], c.less[1]);
        SkinBarrier(list, _late[0], kSkinRead, kSkinRest);
    }

    SkinBarrier(list, _late[1], kSkinRest, kSkinRead);
    run(2, 2, _w, _h);
    SkinBarrier(list, _late[1], kSkinRead, kSkinRest);
    SkinBarrier(list, _mask[now], kSkinRead, kSkinRest);
    SkinBarrier(list, _mask[was], kSkinRead, kSkinRest);
    SkinBarrier(list, _token[tokenNow], kSkinRead, kSkinRest);

    if (_dumping == Dumping::Picture && f.frame == _dumpFrame)
    {
        list->SetComputeRootUnorderedAccessView(2, _dump->GetGPUVirtualAddress());
        run(-1, 1, _dumpOf.cols * 8, _dumpOf.rows * 8);
        SkinBarrier(list, _dump, kSkinRest, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(_dumpBack, 0, _dump, 0, (UINT64) _dumpOf.Tokens() * (256 + 64 * 4));
        SkinBarrier(list, _dump, D3D12_RESOURCE_STATE_COPY_SOURCE, kSkinRest);
        _dumping = Dumping::OnItsWay;
    }
    else if (_dumping == Dumping::Picture)
        _dumping = Dumping::Numbers; // the picture was not looked at on that frame: again

    SkinWritten(list, f.target);

    _now = now, _tokenNow = tokenNow;
    _tokenCols = got.cols, _tokenRows = got.rows;

    if (token)
        _tokenFrame = got.frame;

    _fresh = _tokenFresh = _new = false;
}
