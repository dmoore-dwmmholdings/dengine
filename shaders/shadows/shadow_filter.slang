// Stable S15 contract: texture selects a sampled 2D mirror; layer identifies its canonical
// depth-array layer. Atlas clients provide a clamp rectangle of safe texel centres.
module shadow_filter;
import bindless;
__exported import pcss;
// DENG-1286: folded selects the constant Vogel taps (sc = (sin, cos) of their rotation) instead
// of the run-time ones; the else branch is the original arithmetic.
float shadow_pcf_core(ShadowMapRef map, float3 uvz, float filter_radius_uv, bool folded, float2 sc)
{
    if (map.texture == 0u || map.resolution == 0u) return 1.0;
    uint taps = clamp(map.taps, 1u, 32u);
    folded = folded && de_vogel_count_ok(taps);
    float lit = 0.0;
    for (uint i = 0; i < taps; ++i)
    {
        float2 offset;
        if (folded)
            offset = de_vogel_tap(taps, i, sc) * max(filter_radius_uv, 0.0);
        else
        {
            float radius = sqrt((float(i) + 0.5) / float(taps));
            float angle = float(i) * 2.399963229728653;
            offset = radius * float2(cos(angle), sin(angle)) * max(filter_radius_uv, 0.0);
        }
        float2 uv = clamp(uvz.xy + offset, map.uv_clamp.xy, map.uv_clamp.zw);
        int2 texel = clamp(int2(floor(uv * float(map.resolution))), int2(0),
                          int2(map.resolution - 1u));
        float depth = de_tex2d(map.texture).Load(int3(texel, 0)).r;
        lit += uvz.z >= depth ? 1.0 : 0.0; // reverse-Z: receiver nearer than stored caster
    }
    return lit / float(taps);
}

public float shadow_pcf(ShadowMapRef map, float3 uvz, float filter_radius_uv)
{
    return shadow_pcf_core(map, uvz, filter_radius_uv, false, float2(0.0, 1.0));
}

// DENG-1286: Low used one fixed 4-tap pattern, which showed as a faint pattern on flat panels.
// Low rotates it per shadow texel (interleaved gradient noise, no frame term: Low has no temporal
// resolve to average it away).
// DENG-1348: the PCF and low-dither PCF fallbacks share one shadow_pcf_core call site. The low
// path passes its rotation; the plain path passes (folded = false, sc = (0, 1)), which is exactly
// shadow_pcf. Each receiver runs the same taps, order and arithmetic as before, but the shader
// carries one inlined copy of the tap loop instead of two.
float shadow_pcf_fallback(ShadowMapRef map, float3 uvz, float filter_radius_uv, uint quality)
{
    bool low = quality == 1u && (map.filter_state.y & DE_SHADOW_FLAG_LOW_DITHER) != 0u;
    float2 sc = float2(0.0, 1.0);
    if (low)
    {
        float rotation =
            6.283185307179586 * de_shadow_noise(floor(uvz.xy * float(map.resolution)), 0u);
        sc = float2(sin(rotation), cos(rotation));
    }
    return shadow_pcf_core(map, uvz, filter_radius_uv, low, sc);
}

// DENG-1348: DE_SHADOW_FILTER_PCF=1 (the forward opaque pipelines of a view whose shadow quality
// is Off or Low) compiles PCSS out. Every map's quality is then 0 or 1 (csm.c and shadow_atlas.c
// write the view's r.shadow_quality), so the PCF branch below is the one taken: same image, and
// the never-taken PCSS code no longer costs registers.
public float shadow_filter(ShadowMapRef map, float3 uvz, float filter_radius_uv)
{
    // Do not perturb the original PCF arithmetic, taps, order or rotation on either fallback.
    uint quality = map.filter_state.y & DE_SHADOW_QUALITY_MASK;
#if defined(DE_SHADOW_FILTER_PCF)
    return shadow_pcf_fallback(map, uvz, filter_radius_uv, quality);
#else
    if (!(map.depth_projection.w > 0.0) || quality <= 1u || map.filter_state.x == 0u)
        return shadow_pcf_fallback(map, uvz, filter_radius_uv, quality);
    return de_shadow_pcss(map, uvz);
#endif
}
