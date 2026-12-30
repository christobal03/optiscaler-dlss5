// rc_offset.hlsl with the picture turned over from top to bottom
struct RCParams
{
    uint2 SrcOffset;
    uint2 DstOffset;
    uint2 Size;
    uint2 Extent;
};

[[vk::push_constant]] RCParams Params;

[[vk::binding(0, 0)]]
Texture2D<float4> Source : register(t0);

[[vk::binding(1, 0)]]
RWTexture2D<float4> Dest : register(u0);

[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Params.Extent))
        return;

    uint2 p = min(id.xy, Params.Size - 1);
    Dest[Params.DstOffset + id.xy] = Source.Load(int3(Params.SrcOffset + uint2(p.x, Params.Size.y - 1 - p.y), 0));
}
