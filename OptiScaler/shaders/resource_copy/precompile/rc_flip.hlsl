// rc.hlsl with the picture turned over from top to bottom. One of the two textures is exactly the part in use, the other
// may be larger: the height is the smaller one's.
#ifdef VK_MODE
[[vk::binding(0, 0)]]
#endif
Texture2D<float4> SourceTexture : register(t0);

#ifdef VK_MODE
[[vk::binding(1, 0)]]
#endif
RWTexture2D<float4> DestinationTexture : register(u0);

[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    uint w, h, dw, dh;
    SourceTexture.GetDimensions(w, h);
    DestinationTexture.GetDimensions(dw, dh);
    h = min(h, dh);
    if (id.y >= h) return;
    DestinationTexture[id.xy] = SourceTexture.Load(int3(id.x, h - 1 - id.y, 0));
}
