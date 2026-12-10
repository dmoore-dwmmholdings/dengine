module csm_sample;
import bindless;
__exported import shadow_filter;
public struct CsmCascade
{
    public float4 matrix[4];
    public float4 sphere;
    public float4 light; // xyz direction towards scene, w world texel size
    public float4 params; // x inverse depth range, y source angular radius, z fade fraction,
                          // w DENG-1270 depth bias scale (0 = 1)
    public uint4 identity; // entity low/high, DENG-1270 normal bias scale (float bits, 0 = 1),
                           // per-light distance limit (float bits, 0 = none)
    public ShadowMapRef map;
};
float csm_one(CsmCascade c, float3 p, float3 n)
{
    float ndl = saturate(dot(n, -c.light.xyz));
    float slope = sqrt(max(1.0 - ndl * ndl, 0.0)) / max(ndl, 0.1);
    float normal_scale = asfloat(c.identity.z);
    float depth_scale = c.params.w;
    float3 q = p + n * (c.light.w * 0.5 * (normal_scale > 0.0 ? normal_scale : 1.0));
    float4 h = float4(q, 1.0);
    float3 uvz = float3(dot(c.matrix[0], h), dot(c.matrix[1], h), dot(c.matrix[2], h));
    uvz.xy = uvz.xy * float2(0.5, -0.5) + 0.5;
    uvz.z += c.light.w * c.params.x * (0.5 + min(slope, 4.0)) * (depth_scale > 0.0 ? depth_scale : 1.0);
    // Keep resource access outside lane-dependent early returns. The filter clamps its loads;
    // receivers outside this projection still return the same unshadowed fallback.
    bool covered = all(uvz.xy >= 0.0) && all(uvz.xy <= 1.0) && uvz.z >= 0.0;
    float value = shadow_filter(c.map, uvz, 1.5 / float(max(c.map.resolution, 1u)));
    return covered ? value : 1.0;
}
/// Identity comes from the directional cluster record, independent of atomic list order.
public float csm_shadow(uint metadata, float3 p, float3 n, uint2 identity)
{
    if (metadata == 0u) return 1.0;
    CsmCascade head = de_robuffer<CsmCascade>(metadata)[0];
    float distance = dot(p - head.sphere.xyz, head.light.xyz);
    uint lights = min(head.identity.x, 2u), cascades = min(head.identity.y, 4u);
    // Record 1 is bounded even for an unmatched/out-of-range receiver. Select first, then
    // sample outside the divergent search: inactive search lanes must not carry an undefined
    // resource pointer into a nested PCF loop on portable SIMD backends.
    uint selected = 1u, following = 1u;
    float blend = 0.0;
    bool found = false, matched = false;
    for (uint l = 0; l < lights; ++l)
    {
        uint base = 1u + l * cascades;
        // DENG-1348: the identity and distance-limit match depends only on the light, so test it
        // once per light. The search reads only each record's sphere and stops at the first
        // covering cascade: the selection, blend and fallback are the same as testing every record.
        uint4 owner = de_robuffer<CsmCascade>(metadata)[base].identity;
        float limit = asfloat(owner.w);
        matched = matched || all(owner.xy == identity);
        if (!(all(owner.xy == identity) && (!(limit > 0.0) || distance <= limit)))
            continue;
        for (uint i = 0; i < cascades; ++i)
        {
            float4 sphere = de_robuffer<CsmCascade>(metadata)[base + i].sphere;
            float radius = length(p - sphere.xyz) / sphere.w;
            if (radius <= 1.0)
            {
                selected = following = base + i;
                found = true;
                if (i + 1u < cascades && radius > 0.9)
                {
                    float4 next = de_robuffer<CsmCascade>(metadata)[base + i + 1u].sphere;
                    if (length(p - next.xyz) <= next.w)
                    {
                        following = base + i + 1u;
                        blend = smoothstep(0.9, 1.0, radius);
                    }
                }
                break;
            }
        }
        if (found)
            break;
    }
    // Both records are read from bounded indices outside the divergent search, so every lane holds
    // a defined map. DENG-1172: the second PCF evaluation runs only for receivers in a blend band
    // (following != selected). Elsewhere blend is 0, so lerp(a, a, 0) == a: the result is the
    // same as evaluating both, at half the filter cost for most receivers. DENG-1348: both
    // evaluations go through one csm_one call site (a loop of one or two passes), so the shader
    // carries one inlined copy of the filter instead of two; each pass reads its record in full.
    // DENG-1373: a directional light that matched no record (a light without a shadow: Playfoil's
    // two fill lights) runs no pass. `matched` depends only on the light's identity (not on the
    // receiver), so every receiver of that light takes the same branch, and found is false for all of
    // them: the return below is 1.0 either way, so the image is the same bit for bit. DENG-1376:
    // do not skip per receiver (found, distance). A lane-dependent trip count around the bindless
    // shadow-map Load changed the result of the lanes that still ran the filter, in screen tiles
    // where the lanes diverge (Playfoil close-up, 64 pixels), so those receivers keep the filter.
    uint passes = !matched ? 0u : following != selected ? 2u : 1u;
    float a = 1.0, b = 1.0;
    for (uint k = 0u; k < passes; ++k)
    {
        float v = csm_one(de_robuffer<CsmCascade>(metadata)[k == 0u ? selected : following], p, n);
        if (k == 0u)
            a = v;
        else
            b = v;
    }
    float value = passes == 2u ? lerp(a, b, blend) : a;
    return found && distance >= 0.0 && distance <= head.sphere.w ? value : 1.0;
}

/// DENG-1211 (the shadowCascades view): the cascade of the first directional light that covers `p`
/// (the same selection as csm_shadow, without the identity match or the blend band), or -1. `dir`
/// is that light's direction towards the scene.
public int csm_cascade(uint metadata, float3 p, out float3 dir)
{
    dir = float3(0.0, -1.0, 0.0);
    if (metadata == 0u) return -1;
    CsmCascade head = de_robuffer<CsmCascade>(metadata)[0];
    float distance = dot(p - head.sphere.xyz, head.light.xyz);
    if (!(distance >= 0.0 && distance <= head.sphere.w)) return -1;
    uint lights = min(head.identity.x, 2u), cascades = min(head.identity.y, 4u);
    for (uint l = 0; l < lights; ++l)
    {
        for (uint i = 0; i < cascades; ++i)
        {
            CsmCascade c = de_robuffer<CsmCascade>(metadata)[1u + l * cascades + i];
            if (length(p - c.sphere.xyz) <= c.sphere.w)
            {
                dir = c.light.xyz;
                return int(i);
            }
        }
    }
    return -1;
}

// Internal acceptance/readback hook; every backend runs the same production sampler.
import push_constants;
public struct ShadowQuery
{
    public float4 position;
    public float4 normal;
    public uint4 identity;
};
struct ShadowQueryParams
{
    uint metadata;
    uint queries;
    uint output;
    uint count;
    uint mode;
    float radius;
    uint reserved0;
    uint reserved1;
};
[shader("compute")]
[numthreads(64, 1, 1)]
void cs_shadow_query(uint3 tid : SV_DispatchThreadID, uniform ShadowQueryParams pc)
{
    if (tid.x >= pc.count) return;
    ShadowQuery q = de_robuffer<ShadowQuery>(pc.queries)[tid.x];
    float visibility;
    if (pc.mode == 0u)
        visibility = shadow_filter(de_robuffer<CsmCascade>(pc.metadata)[0].map,
                                   q.position.xyz, pc.radius);
    else
        visibility = csm_shadow(pc.metadata, q.position.xyz, q.normal.xyz, q.identity.xy);
    de_buffer<float4>(pc.output)[tid.x] = float4(visibility, 0.0, 0.0, 1.0);
}
