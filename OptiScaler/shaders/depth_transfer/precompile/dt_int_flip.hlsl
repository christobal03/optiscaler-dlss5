// dt_int.hlsl with the picture turned over from top to bottom (see rc_flip.hlsl).
#ifdef VK_MODE
[[vk::binding(0, 0)]]
#endif
Texture2D<uint> DepthTex : register(t0);

#ifdef VK_MODE
[[vk::binding(1, 0)]]
#endif
RWTexture2D<float> OutTex : register(u1);

[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    uint w, h, dw, dh;
    DepthTex.GetDimensions(w, h);
    OutTex.GetDimensions(dw, dh);
    h = min(h, dh);
    if (id.y >= h) return;
    const int3 p = int3(id.x, h - 1 - id.y, 0);
    OutTex[id.xy] = float(DepthTex.Load(p)) * (1.0f / 16777215.0f);
}
