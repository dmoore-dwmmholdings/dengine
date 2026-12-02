// shaders/visbuffer/msaa_resolve.slang: the MSAA resolve of the visibility buffer (DENG-1265).
//
// The engine shader "vis_msaa_resolve"; src/render/passes/vis/msaa.c runs it as the post stage
// "vis.msaa_resolve", before the temporal history. The visibility buffer and the shading stay at
// one sample per pixel; the coverage pass (vis_msaa.slang) measured, per pixel, which fraction of
// its MSAA samples shows its own triangle (`self`) and which fraction shows the triangle of each of
// its four neighbours (`neighbour`, left, right, up, down). This kernel blends the shaded colour of
// the pixel and of those neighbours by the fractions:
//
//   rest = 1 - self - sum(neighbour)   samples of no known triangle (empty, or a sub-pixel one)
//   rest goes to the pixel itself, except when the pixel is covered and a neighbour is empty: then
//   it goes to the first empty neighbour (a silhouette against the background).
//
// A pixel whose samples all show its own triangle (self = 1) keeps its colour unchanged.
import push_constants;
import "../visbuffer/vis_types";

struct MsaaResolvePush
{
    uint src;    // bindless index of the sampled scene colour (RGBA16F)
    uint dst;    // bindless index of the storage destination (RGBA16F, same size)
    uint self;   // bindless index of the sampled self coverage (R8_UNORM, resolved)
    uint nbr;    // bindless index of the sampled neighbour coverage (RGBA8_UNORM, resolved)
    uint ids;    // the raw vis-ID buffer (de_bytes), rows `pitch` bytes apart
    uint pitch;
    uint width;  // size of every image, in pixels
    uint height;
};

[shader("compute")]
[numthreads(8, 8, 1)]
void cs_msaa_resolve(uint3 id : SV_DispatchThreadID, uniform MsaaResolvePush p)
{
    if (id.x >= p.width || id.y >= p.height)
        return;
    const int2 q = int2(id.xy);
    const float4 center = de_tex2d(p.src).Load(int3(q, 0));
    const float self = de_tex2d(p.self).Load(int3(q, 0)).r;
    if (self >= 1.0)
    {
        de_rwtex2d(p.dst)[id.xy] = center;
        return;
    }
    const float4 w = de_tex2d(p.nbr).Load(int3(q, 0));
    const int2 hi = int2(int(p.width), int(p.height)) - 1;
    const int2 offs[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    const DeBytes ids = de_bytes(p.ids);
    const uint own = ids.load(id.y * p.pitch + id.x * 4u);
    float4 sum = center * self;
    float total = self;
    float rest = max(1.0 - self - (w.x + w.y + w.z + w.w), 0.0);
    int empty = -1;
    [unroll]
    for (int k = 0; k < 4; ++k)
    {
        const int2 n = clamp(q + offs[k], int2(0), hi);
        const float4 c = de_tex2d(p.src).Load(int3(n, 0));
        sum += c * w[k];
        total += w[k];
        if (empty < 0 && own != DE_VIS_ID_EMPTY &&
            ids.load(uint(n.y) * p.pitch + uint(n.x) * 4u) == DE_VIS_ID_EMPTY)
            empty = k;
    }
    if (rest > 0.0)
    {
        const float4 c = empty >= 0 ? de_tex2d(p.src).Load(int3(clamp(q + offs[empty], int2(0), hi), 0))
                                    : center;
        sum += c * rest;
        total += rest;
    }
    de_rwtex2d(p.dst)[id.xy] = total > 0.0 ? sum / total : center;
}
