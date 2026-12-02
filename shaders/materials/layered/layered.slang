// shaders/materials/layered/layered.slang: the Layered material model (DENG-935), the engine's
// "layered" model (de_material_model_layered). LayeredModel implements IMaterialModel; the engine
// shader material_layered (layered_resolve.slang) instantiates de_resolve_tiles<LayeredModel>.
//
//   resolve_gbuffer  the Standard base (base colour, metallic-roughness, normal map, occlusion,
//                    emission: texture slots 0 to 4 and block rows base_color, emissive, pbr),
//                    then up to 4 layers, bottom first. Layer i covers w = mask[i] x opacity x
//                    colour alpha; its colour (x its colour texture) blends with the colour below
//                    by its blend (mix, multiply, add, screen), then lerps by w; its roughness,
//                    metallic and specular lerp by w; its coat folds into the one specular lobe
//                    (roughness towards the coat's, specular up to 1).
//   iridescence      per layer with iridescence > 0: a thin film (de_thin_film_fresnel, IOR and
//                    thickness range per layer) seen along v_eff, the view in the tangent frame
//                    weighted by view_weight plus the app's tilt. The thickness moves along its
//                    range with the pattern's G and with v_eff (a triangle wave), so the colour
//                    shifts as the view or the tilt changes. The thin G-buffer has no specular
//                    colour, so the film's hue goes to the base colour and the layer turns
//                    metallic by the film's strength (the hue then colours the reflection).
//   evaluate etc.    StandardModelT<0>: the Standard base lobes (diffuse and GGX), which is what
//                    deferred lighting uses for every model.
//
// The block (src/render/materials/layered_material.h is the C side): rows specular to iridescence
// hold 6 float words per layer, each 0x40000000 | a 23-bit payload, so each is a normal float in
// [2, 4) that every backend loads and copies bit-exact (no NaN, no denormal to flush):
//   w0 f16 r (sign dropped) | unorm8 colour alpha << 15     w3 unorm8 metallic | specular << 8 |
//   w1 f16 g | unorm8 opacity << 15                            blend << 16
//   w2 f16 b | unorm8 roughness << 15                       w4 unorm8 coat | coat roughness << 8
//                                                           w5 unorm8 iridescence | (ior-1)/2 << 8
// Row subsurface holds tilt x, tilt y, view weight and the layer count (plain floats); texture
// words 14 and 15 the pattern scales (f16 pairs, layers 0 | 1 and 2 | 3), words 16 + i layer i's
// film thickness (f16 min | max); texture slots 5 (mask), 6 + i (colour), 10 + i (pattern).
//
// Cost (mobile, per resolved pixel): the 5 Standard fetches, 1 mask fetch, then per layer up to
// 2 fetches (colour, pattern; a missing texture costs no fetch) and, with iridescence > 0, one
// thin film (3 Airy terms, about 40 ALU). Loops are over a constant 4 with an early exit at the
// layer count, so Metal and the other backends unroll them.
module layered;

import bindless;
__exported import "../material_interface";
import "../../brdf/thin_film";
import "../../scene/scene_types";
import "../../visbuffer/resolve_model";
import "../../visbuffer/gbuffer";
import "../standard/standard";

public static const uint DE_LAYERED_MAX_LAYERS = 4;
public static const uint DE_LAYERED_TEX_MASK = 5;
public static const uint DE_LAYERED_TEX_COLOR0 = 6;
public static const uint DE_LAYERED_TEX_PATTERN0 = 10;
public static const uint DE_LAYERED_PATTERN_SCALE_WORD = 14;
public static const uint DE_LAYERED_THICKNESS_WORD = 16;

/// One layer, unpacked.
public struct LayeredLayer
{
    public float4 color;
    public float roughness, metallic, specular, coat, coat_roughness, iridescence;
    public float opacity, ior, thickness_min, thickness_max, pattern_scale;
    public uint blend;
};

uint de_layered_word(DeGpuMaterial m, uint k)
{
    uint row = k >> 2u, c = k & 3u;
    float4 r = row == 0u ? m.specular
             : row == 1u ? m.clearcoat
             : row == 2u ? m.sheen
             : row == 3u ? m.volume
             : row == 4u ? m.extra
                         : m.iridescence;
    return asuint(r[c]) & 0x7FFFFFu;
}

float de_layered_unorm8(uint w, uint shift)
{
    return float((w >> shift) & 0xFFu) * (1.0 / 255.0);
}

uint de_layered_texword(DeGpuMaterial m, uint k)
{
    return m.textures[k >> 2u][k & 3u];
}

/// Layer `i` of layered block `m`.
public LayeredLayer de_layered_layer(DeGpuMaterial m, uint i)
{
    uint w0 = de_layered_word(m, 6u * i), w1 = de_layered_word(m, 6u * i + 1u);
    uint w2 = de_layered_word(m, 6u * i + 2u), w3 = de_layered_word(m, 6u * i + 3u);
    uint w4 = de_layered_word(m, 6u * i + 4u), w5 = de_layered_word(m, 6u * i + 5u);
    LayeredLayer l;
    l.color = float4(f16tof32(w0 & 0x7FFFu), f16tof32(w1 & 0x7FFFu), f16tof32(w2 & 0x7FFFu),
                     de_layered_unorm8(w0, 15u));
    l.opacity = de_layered_unorm8(w1, 15u);
    l.roughness = de_layered_unorm8(w2, 15u);
    l.metallic = de_layered_unorm8(w3, 0u);
    l.specular = de_layered_unorm8(w3, 8u);
    l.blend = (w3 >> 16u) & 3u;
    l.coat = de_layered_unorm8(w4, 0u);
    l.coat_roughness = de_layered_unorm8(w4, 8u);
    l.iridescence = de_layered_unorm8(w5, 0u);
    l.ior = 1.0 + 2.0 * de_layered_unorm8(w5, 8u);
    uint tw = de_layered_texword(m, DE_LAYERED_THICKNESS_WORD + i);
    l.thickness_min = f16tof32(tw & 0xFFFFu);
    l.thickness_max = f16tof32(tw >> 16u);
    uint sw = de_layered_texword(m, DE_LAYERED_PATTERN_SCALE_WORD + (i >> 1u));
    l.pattern_scale = f16tof32((i & 1u) != 0u ? (sw >> 16u) : (sw & 0xFFFFu));
    return l;
}

/// The layer count of `m` (0 to 4).
public uint de_layered_count(DeGpuMaterial m)
{
    return min(uint(max(m.subsurface.w, 0.0) + 0.5), DE_LAYERED_MAX_LAYERS);
}

/// `layer` over `below` by blend `b` (0 mix, 1 multiply, 2 add, 3 screen).
public float3 de_layered_blend(float3 below, float3 layer, uint b)
{
    if (b == 1u)
        return below * layer;
    if (b == 2u)
        return below + layer;
    if (b == 3u)
        return 1.0 - (1.0 - saturate(below)) * (1.0 - saturate(layer));
    return layer;
}

/// The view used for the film, in the tangent frame: the real view weighted by `view_weight`,
/// plus the tilt (unit, z >= 0.05).
public float3 de_layered_view(float3 v_t, float2 tilt, float view_weight)
{
    float3 v = lerp(float3(0.0, 0.0, 1.0), v_t, view_weight) + float3(tilt, 0.0);
    v.z = max(v.z, 0.05);
    return normalize(v);
}

/// 0 -> 0, 0.5 -> 1, 1 -> 0, periodic.
public float de_layered_triangle(float x)
{
    return 1.0 - abs(frac(x) * 2.0 - 1.0);
}

public struct LayeredModel : IMaterialModel
{
    public typealias Params = DeGpuMaterial;

    public static Params load_params(DeGpuMaterial material)
    {
        return material;
    }

    public static SurfaceData resolve_gbuffer(Params m, VertexAttribs v, TextureLodInfo lod)
    {
        // The Standard base (the same inputs as StandardModelT.resolve_gbuffer).
        float3 n = v.normal;
        float4 tangent = v.tangent;
        if ((m.flags & DE_GPU_MATERIAL_DOUBLE_SIDED) != 0u && dot(v.geometric_normal, v.view) < 0.0)
        {
            n = -n;
            tangent.w = -tangent.w;
        }
        float4 white = float4(1.0, 1.0, 1.0, 1.0);
        float4 base = m.base_color * v.color *
                      de_resolve_sample(m, DE_RESOLVE_TEX_BASE_COLOR, v, lod, white);
        float4 mr = de_resolve_sample(m, DE_RESOLVE_TEX_METAL_ROUGH, v, lod, white);
        float4 nm = de_resolve_sample(m, DE_RESOLVE_TEX_NORMAL, v, lod, float4(0.5, 0.5, 1.0, 1.0));
        float4 ao = de_resolve_sample(m, DE_RESOLVE_TEX_OCCLUSION, v, lod, white);
        float4 em = de_resolve_sample(m, DE_RESOLVE_TEX_EMISSIVE, v, lod, white);
        uint unused;
        if (de_resolve_texture(m, DE_RESOLVE_TEX_NORMAL, unused) != DE_BINDLESS_INVALID &&
            v.has_tangent)
        {
            float3 tn = de_tangent_normal_from_texel(nm) * float3(m.pbr.z, m.pbr.z, 1.0);
            float3 t0 = normalize(tangent.xyz - n * dot(n, tangent.xyz));
            float3 b0 = cross(n, t0) * tangent.w;
            n = normalize(t0 * tn.x + b0 * tn.y + n * tn.z);
        }
        float3 color = base.rgb;
        float roughness = saturate(m.pbr.y * mr.g);
        float metallic = saturate(m.pbr.x * mr.b);
        float specular = 1.0;

        // The tangent frame of the film's view (any frame around n without a tangent stream).
        float3 t, b;
        if (v.has_tangent)
        {
            t = normalize(tangent.xyz - n * dot(n, tangent.xyz));
            b = cross(n, t) * tangent.w;
        }
        else
        {
            float sgn = n.z >= 0.0 ? 1.0 : -1.0;
            float a = -1.0 / (sgn + n.z);
            float c = n.x * n.y * a;
            t = float3(1.0 + sgn * n.x * n.x * a, sgn * c, -sgn * n.x);
            b = float3(c, sgn + n.y * n.y * a, -n.y);
        }
        float3 v_t = float3(dot(v.view, t), dot(v.view, b), dot(v.view, n));
        float3 v_eff = de_layered_view(v_t, m.subsurface.xy, saturate(m.subsurface.z));

        float4 mask = de_resolve_sample(m, DE_LAYERED_TEX_MASK, v, lod, white);
        uint count = de_layered_count(m);
        [unroll]
        for (uint i = 0u; i < DE_LAYERED_MAX_LAYERS; ++i)
        {
            if (i >= count)
                break;
            LayeredLayer l = de_layered_layer(m, i);
            float4 lc = l.color * de_resolve_sample(m, DE_LAYERED_TEX_COLOR0 + i, v, lod, white);
            float w = saturate(mask[i] * l.opacity * lc.a);
            if (w <= 0.0)
                continue;
            float lr = lerp(l.roughness, l.coat_roughness, l.coat);
            float ls = max(l.specular, l.coat);
            float lm = l.metallic;
            float3 col = lc.rgb;
            if (l.iridescence > 0.0)
            {
                // The pattern at its own scale (the footprint scales with it).
                VertexAttribs vp = v;
                TextureLodInfo lp = lod;
                vp.uv[0] *= l.pattern_scale;
                vp.uv[1] *= l.pattern_scale;
                lp.dx[0] *= l.pattern_scale;
                lp.dy[0] *= l.pattern_scale;
                lp.dx[1] *= l.pattern_scale;
                lp.dy[1] *= l.pattern_scale;
                float4 pat = de_resolve_sample(m, DE_LAYERED_TEX_PATTERN0 + i, vp, lp,
                                               float4(1.0, 0.5, 0.0, 1.0));
                float k = saturate(l.iridescence * pat.r);
                float pos = de_layered_triangle(pat.g + 0.5 * (v_eff.x + v_eff.y));
                float d = lerp(l.thickness_min, l.thickness_max, pos);
                float3 f0 = lerp(float3(0.04 * ls), col, lm);
                float3 film = de_thin_film_fresnel(1.0, l.ior, v_eff.z, d, f0);
                float peak = max(film.r, max(film.g, film.b));
                float3 hue = peak > 1e-4 ? film / peak : float3(1.0, 1.0, 1.0);
                float bright = max(col.r, max(col.g, col.b));
                col = lerp(col, hue * max(bright, 0.5), k);
                lm = lerp(lm, 1.0, k);
            }
            color = lerp(color, de_layered_blend(color, col, l.blend), w);
            roughness = lerp(roughness, lr, w);
            metallic = lerp(metallic, lm, w);
            specular = lerp(specular, ls, w);
        }

        SurfaceData s = de_surface_default();
        s.base_color = max(color, float3(0.0, 0.0, 0.0));
        s.ao = ao.r;
        s.normal = n;
        s.roughness = saturate(roughness);
        s.tangent = v.has_tangent ? tangent : float4(0.0, 0.0, 0.0, 1.0);
        s.metallic = saturate(metallic);
        s.specular = saturate(specular);
        s.emissive = m.emissive.rgb * m.emissive.w * em.rgb;
        s.model = m.model & (DE_GPU_MATERIAL_MODELS - 1u);
        s.features = 0u;
        if ((m.flags & DE_GPU_MATERIAL_DOUBLE_SIDED) != 0u)
            s.features |= DE_MATERIAL_FEATURE_DOUBLE_SIDED;
        return s;
    }

    public static float3 evaluate(SurfaceData s, float3 wo, float3 wi)
    {
        return StandardModelT<0u>.evaluate(s, wo, wi);
    }

    public static float pdf(SurfaceData s, float3 wo, float3 wi)
    {
        return StandardModelT<0u>.pdf(s, wo, wi);
    }

    public static BsdfSample sample(SurfaceData s, float3 wo, float3 u)
    {
        return StandardModelT<0u>.sample(s, wo, u);
    }

    public static uint lobes(SurfaceData s)
    {
        return StandardModelT<0u>.lobes(s);
    }
};
