// shaders/decal/decal.slang: deferred DeDecal projection into the thin G-buffer (SPEC §12
// "Decals"; DENG-1214). src/render/passes/decal/decal.c builds the inputs.
//
// One thread per pixel. The pixel's position comes from depth; every decal whose screen rectangle
// holds the pixel is tested against its unit box (local xyz in [-0.5, 0.5]), in the CPU's order
// (sort ascending, so later decals draw on top). A hit blends the decal material's base colour,
// roughness and (with a normal texture) normal into GB0 / GB1. AO, GB2, the model and the flags
// stay. A pixel no decal touches is not stored.
//
// GB0 and GB1 are read from a raw copy (decal.c copies them to a buffer first): RGB10A2 has no
// portable typed storage read, and a texture cannot be a storage and a sampled view in one pass.
module decal;

import bindless;
import push_constants;
import "../scene/scene_types";
import "../visbuffer/gbuffer";

public struct DecalParams
{
    public uint scene, slot, depth, src;
    public uint gb0, gb1, decals, first;
    public uint count, width, height, pitch;
    public uint gb1_offset, sampler, pad0, pad1;
};

// de__decal_gpu in decal.h (144 bytes).
public struct DecalGpu
{
    public float4 to_local[3]; // rows: origin-relative position -> unit box
    public float4 axis_x;      // xyz: the decal's unit +x (texture u); w unused
    public float4 axis_z;      // xyz: the unit projection axis (+z); w: angle_fade
    public float4 base_color;  // linear rgba factor
    public float4 pbr;         // metallic, roughness, normal_scale, alpha_cutoff
    public float4 rect;        // pixel rectangle (min x, min y, max x, max y), inclusive
    public uint4 tex;          // base colour, metal-rough, normal bindless (0 = none); w unused
};

float3 decal_position(DeSceneConstants sc, uint2 pixel, float depth, float2 size)
{
    float2 uv = (float2(pixel) + 0.5) / size;
    float4 p = float4(uv.x * 2 - 1, 1 - uv.y * 2, depth, 1);
    float4 w = float4(dot(sc.inv_view_proj[0], p), dot(sc.inv_view_proj[1], p),
                      dot(sc.inv_view_proj[2], p), dot(sc.inv_view_proj[3], p));
    return w.xyz / w.w;
}

float3 decal_local(DecalGpu d, float3 p)
{
    float4 h = float4(p, 1.0);
    return float3(dot(d.to_local[0], h), dot(d.to_local[1], h), dot(d.to_local[2], h));
}

// Texture coordinates of a local position: u along +x, v down the image as +y goes up.
float2 decal_uv(float3 l)
{
    return float2(l.x + 0.5, 0.5 - l.y);
}

float4 unpack_unorm8(uint v)
{
    return float4(float(v & 255u), float((v >> 8) & 255u), float((v >> 16) & 255u),
                  float(v >> 24)) / 255.0;
}

float4 unpack_unorm1010102(uint v)
{
    return float4(float(v & 1023u) / 1023.0, float((v >> 10) & 1023u) / 1023.0,
                  float((v >> 20) & 1023u) / 1023.0, float(v >> 30) / 3.0);
}

// The neighbour position used for texture gradients: the closer of the two sides, so a depth
// edge does not blow the footprint up.
float3 decal_neighbour(DecalParams pc, DeSceneConstants sc, int2 pixel, int2 step, float3 p,
                       float2 size)
{
    int2 lim = int2(int(pc.width) - 1, int(pc.height) - 1);
    int2 a = clamp(pixel + step, int2(0, 0), lim);
    int2 b = clamp(pixel - step, int2(0, 0), lim);
    float da = de_tex2d(pc.depth).Load(int3(a, 0)).r;
    float db = de_tex2d(pc.depth).Load(int3(b, 0)).r;
    float3 pa = da > 0.0 ? decal_position(sc, uint2(a), da, size) : p;
    float3 pb = db > 0.0 ? decal_position(sc, uint2(b), db, size) : p;
    float3 ea = pa - p, eb = p - pb;
    bool use_a = da > 0.0 && (db <= 0.0 || dot(ea, ea) <= dot(eb, eb));
    return use_a ? pa : p + eb;
}

[shader("compute")][numthreads(8, 8, 1)]
void cs_decal(uint3 tid : SV_DispatchThreadID, uniform DecalParams pc)
{
    if (tid.x >= pc.width || tid.y >= pc.height)
        return;
    uint2 pixel = tid.xy;
    float depth = de_tex2d(pc.depth).Load(int3(pixel, 0)).r;
    if (depth <= 0.0)
        return; // sky (reverse-Z: 0 is far)
    float2 fpix = float2(pixel);
    DeSceneConstants sc = de_robuffer<DeSceneConstants>(pc.scene)[pc.slot];
    float2 size = float2(pc.width, pc.height);
    float3 p = decal_position(sc, pixel, depth, size);

    uint row = pixel.y * pc.pitch + pixel.x;
    uint raw0 = de_robuffer<uint>(pc.src)[row];
    uint raw1 = de_robuffer<uint>(pc.src)[pc.gb1_offset + row];
    float4 gb0 = unpack_unorm8(raw0);
    float4 gb1 = unpack_unorm1010102(raw1);
    DeGbSurface s = gb_decode(gb0, gb1, float4(0, 0, 0, 0));
    float3 base = s.base_color;
    float3 normal = s.normal;
    float roughness = s.roughness;
    bool touched = false;
    bool have_neighbours = false;
    float3 px = p, py = p;

    for (uint i = 0; i < pc.count; ++i)
    {
        DecalGpu d = de_robuffer<DecalGpu>(pc.decals)[pc.first + i];
        if (fpix.x < d.rect.x || fpix.y < d.rect.y || fpix.x > d.rect.z || fpix.y > d.rect.w)
            continue;
        float3 l = decal_local(d, p);
        if (any(abs(l) > 0.5))
            continue;
        // Angle fade: full strength while cos(normal, axis) >= angle_fade, then down to 0 at 90°.
        float c = dot(normal, d.axis_z.xyz);
        if (c <= 0.0)
            continue;
        float fade = d.axis_z.w > 0.0 ? saturate(c / d.axis_z.w) : 1.0;
        // Soften the far ends of the projection depth (the last 10 % of each half).
        fade *= saturate((0.5 - abs(l.z)) * 20.0);
        if (fade <= 0.0)
            continue;
        if (!have_neighbours)
        {
            px = decal_neighbour(pc, sc, int2(pixel), int2(1, 0), p, size);
            py = decal_neighbour(pc, sc, int2(pixel), int2(0, 1), p, size);
            have_neighbours = true;
        }
        float2 uv = decal_uv(l);
        float2 dx = decal_uv(decal_local(d, px)) - uv;
        float2 dy = decal_uv(decal_local(d, py)) - uv;
        SamplerState smp = de_sampler(pc.sampler);
        float4 colour = d.base_color;
        if (d.tex.x != DE_BINDLESS_INVALID)
            colour *= de_tex2d(d.tex.x).SampleGrad(smp, uv, dx, dy);
        float alpha = saturate(colour.a) * fade;
        if (alpha <= 0.0)
            continue;
        float rough = d.pbr.y;
        if (d.tex.y != DE_BINDLESS_INVALID)
            rough *= de_tex2d(d.tex.y).SampleGrad(smp, uv, dx, dy).g;
        base = lerp(base, colour.rgb, alpha);
        roughness = lerp(roughness, saturate(rough), alpha);
        if (d.tex.z != DE_BINDLESS_INVALID)
        {
            float3 tn = de_tangent_normal_from_texel(de_tex2d(d.tex.z).SampleGrad(smp, uv, dx, dy));
            tn.xy *= d.pbr.z;
            float3 t = d.axis_x.xyz - normal * dot(normal, d.axis_x.xyz);
            float tl = dot(t, t);
            if (tl > 1e-8)
            {
                t *= rsqrt(tl);
                float3 b = cross(normal, t);
                float3 mapped = normalize(t * tn.x + b * tn.y + normal * tn.z);
                normal = normalize(lerp(normal, mapped, alpha));
            }
        }
        touched = true;
    }
    if (!touched)
        return;
    s.base_color = base;
    s.normal = normal;
    s.roughness = roughness;
    de_rwtex2d(pc.gb0)[pixel] = gb0_encode(s);
    de_rwtex2d(pc.gb1)[pixel] = gb1_encode(s);
}
