// examples/ios_sample (DENG-891): one solid rectangle per draw, for the HUD. The rectangle (in
// normalized device coordinates: x0, y0, x1, y1) and its colour come in the push constants; the
// six vertices of its two triangles come from SV_VertexID. Cooked into game.dpak on iOS.
struct RectData
{
    float4 rect;
    float4 color;
};

static const float2 k_corners[6] = {
    float2(0, 0), float2(1, 0), float2(0, 1),
    float2(1, 0), float2(1, 1), float2(0, 1),
};

[shader("vertex")]
float4 vs_main(uint vid : SV_VertexID, uniform RectData pc) : SV_Position
{
    float2 c = k_corners[vid];
    return float4(lerp(pc.rect.x, pc.rect.z, c.x), lerp(pc.rect.y, pc.rect.w, c.y), 0.0, 1.0);
}

[shader("fragment")]
float4 ps_main(uniform RectData pc) : SV_Target
{
    return pc.color;
}
