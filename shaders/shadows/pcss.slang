module pcss;
import bindless;

public struct ShadowMapRef
{
    // The original 32-byte PCF prefix is stable.
    public uint texture;
    public uint layer;
    public uint taps;
    public uint resolution;
    public float4 uv_clamp;
    public float4 depth_projection; // near, far, tan-half-FOV, angular/metre source radius
    public float4 uv_projection; // UV/world or UV*depth/world xy, max radius texels, reserved
    public uint4 filter_state; // projection 1=ortho/2=perspective, quality, frame, blocker taps
};

public float de_shadow_linear_depth(ShadowMapRef m, float z)
{
    float n = m.depth_projection.x, f = m.depth_projection.y;
    return m.filter_state.x == 1u ? f - z * (f - n) :
           n * f / max(n + z * (f - n), 1e-8);
}
float de_shadow_depth_load(ShadowMapRef m, float2 uv)
{
    uv = clamp(uv, m.uv_clamp.xy, m.uv_clamp.zw);
    int2 texel = clamp(int2(floor(uv * float(m.resolution))), int2(0),
                       int2(m.resolution - 1u));
    return de_tex2d(m.texture).Load(int3(texel, 0)).r;
}
public float de_shadow_noise(float2 pixel, uint frame)
{
    float ign = frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))));
    return frac(ign + float(frame & 1023u) * 0.61803398875);
}
float2 de_shadow_disk(uint i, uint count, float rotation)
{
    float angle = float(i) * 2.399963229728653 + rotation;
    return sqrt((float(i) + 0.5) / float(count)) * float2(cos(angle), sin(angle));
}

// DENG-1286: constant Vogel taps (radius * (cos, sin) of i * golden angle, rounded to float) for the
// tap counts in use (4, 8, 16, 32), one table: the taps of count n start at n - 4. DENG-1338: PCSS
// uses them at every quality; the folded offsets are NOT bit-identical to de_shadow_disk.
public static const uint DE_SHADOW_QUALITY_MASK = 255u;
public static const uint DE_SHADOW_FLAG_MEDIUM_LITE = 0x200u; // r.shadow_medium_lite
public static const uint DE_SHADOW_FLAG_LOW_DITHER = 0x400u; // r.shadow_low_dither
static const float2 DE_VOGEL[60] = {
    float2(0.353553385, 0), float2(-0.451544374, 0.413651645), float2(0.0691161007, -0.787542343), float2(0.569142461, 0.742345512),
    float2(0.25, 0), float2(-0.319290102, 0.292495877), float2(0.0488724671, -0.55687654), float2(0.402444482, 0.524917543),
    float2(-0.738535106, -0.130636469), float2(0.699604928, -0.445031404), float2(-0.234004155, 0.870483816), float2(-0.4462713, -0.859268248),
    float2(0.176776692, 0), float2(-0.225772187, 0.206825823), float2(0.0345580503, -0.393771172), float2(0.28457123, 0.371172756),
    float2(-0.522223175, -0.0923739299), float2(0.494695395, -0.314684719), float2(-0.165465921, 0.615525007), float2(-0.315561473, -0.60759443),
    float2(0.684642136, 0.25003022), float2(-0.712256074, 0.29400897), float2(0.343354493, -0.733728647), float2(0.253730237, 0.808932006),
    float2(-0.764745891, -0.443185866), float2(0.897134006, -0.197232395), float2(-0.547506928, 0.778772235), float2(-0.126486778, -0.976089716),
    float2(0.125, 0), float2(-0.159645051, 0.146247938), float2(0.0244362336, -0.27843827), float2(0.201222241, 0.262458771),
    float2(-0.369267553, -0.0653182343), float2(0.349802464, -0.222515702), float2(-0.117002077, 0.435241908), float2(-0.22313565, -0.429634124),
    float2(0.484115124, 0.176798061), float2(-0.503641129, 0.207895726), float2(0.2427883, -0.518824458), float2(0.179414377, 0.572001278),
    float2(-0.540757, -0.313379735), float2(0.634369552, -0.139464363), float2(-0.387145847, 0.550675154), float2(-0.0894396529, -0.690199673),
    float2(0.549071729, 0.462758273), float2(-0.738878489, 0.0305549446), float2(0.538955152, -0.536332309), float2(-0.0360581875, 0.779791534),
    float2(-0.512817562, -0.614526808), float2(0.812359571, 0.109301835), float2(-0.688310623, 0.478908628), float2(0.188086063, -0.836061358),
    float2(0.435033262, 0.759191036), float2(-0.85044843, -0.27131623), float2(0.826102376, -0.38168025), float2(-0.357888192, 0.855155587),
    float2(-0.319407344, -0.888033748), float2(0.84990865, 0.446688145), float2(-0.944034636, 0.248844504), float2(0.536595821, -0.834529757),
};

public bool de_vogel_count_ok(uint n)
{
    return n >= 4u && n <= 32u && (n & (n - 1u)) == 0u;
}
// sc = (sin, cos) of the rotation; (0, 1) leaves the taps as they are.
public float2 de_vogel_tap(uint n, uint i, float2 sc)
{
    float2 t = DE_VOGEL[n - 4u + i];
    return float2(t.x * sc.y - t.y * sc.x, t.y * sc.y + t.x * sc.x);
}
public float2 de_shadow_search_radius(ShadowMapRef m, float receiver)
{
    float source = m.depth_projection.w;
    float2 physical;
    if (m.filter_state.x == 1u)
        physical = receiver * tan(source) * m.uv_projection.xy;
    else
    {
        // Project the emitter disk from its light plane through the actual near plane.
        float n = max(m.depth_projection.x, 1e-6);
        physical = source * m.uv_projection.xy * max(receiver - n, 0.0) /
                   max(n * receiver, 1e-8);
    }
    return min(max(physical, 0.0), max(m.uv_projection.z, 0.0) / float(m.resolution));
}
public float2 de_shadow_penumbra_radius(ShadowMapRef m, float receiver, float blocker)
{
    float gap = max(receiver - blocker, 0.0);
    float2 physical = m.filter_state.x == 1u ?
        gap * tan(m.depth_projection.w) * m.uv_projection.xy :
        gap * m.depth_projection.w * m.uv_projection.xy / max(blocker * receiver, 1e-8);
    return min(max(physical, 0.0), max(m.uv_projection.z, 0.0) / float(m.resolution));
}
public float de_shadow_pcss(ShadowMapRef m, float3 uvz)
{
    if (m.texture == 0u || m.resolution == 0u) return 1.0;
    float receiver = de_shadow_linear_depth(m, uvz.z);
    float rotation = 6.283185307179586 *
        de_shadow_noise(floor(uvz.xy * float(m.resolution)), m.filter_state.z);
    float2 search = de_shadow_search_radius(m, receiver);
    uint count = clamp(m.filter_state.w, 1u, 32u);
    uint taps = clamp(m.taps, 1u, 32u);
    // DENG-1286: Medium with r.shadow_medium_lite searches with 8 taps. DENG-1338: every quality
    // uses the folded Vogel taps (no sqrt/sin/cos per tap) when the count is in the table.
    bool lite = (m.filter_state.y & DE_SHADOW_FLAG_MEDIUM_LITE) != 0u &&
                (m.filter_state.y & DE_SHADOW_QUALITY_MASK) == 2u;
    if (lite) count = 8u;
    bool fold_search = de_vogel_count_ok(count);
    bool fold_filter = de_vogel_count_ok(taps);
    float2 sc = float2(0.0, 1.0);
    if (fold_search || fold_filter) sc = float2(sin(rotation), cos(rotation));
    float blocker_sum = 0.0;
    uint blockers = 0u;
    for (uint i = 0u; i < count; ++i)
    {
        float2 tap = fold_search ? de_vogel_tap(count, i, sc) : de_shadow_disk(i, count, rotation);
        float z = de_shadow_depth_load(m, uvz.xy + tap * search);
        if (z > 0.0 && z > uvz.z)
        {
            // Perspective reverse-Z is nonlinear: convert each blocker before averaging.
            blocker_sum += de_shadow_linear_depth(m, z);
            ++blockers;
        }
    }
    if (blockers == 0u) return 1.0;
    float2 radius = de_shadow_penumbra_radius(m, receiver, blocker_sum / float(blockers));
    // DENG-1338: a penumbra under two texels wide needs no more than 8 taps.
    float span = max(radius.x, radius.y) * float(m.resolution);
    if (fold_filter && span < 2.0) { taps = min(taps, 8u); }
    float lit = 0.0;
    for (uint i = 0u; i < taps; ++i)
    {
        float2 tap = fold_filter ? de_vogel_tap(taps, i, sc) : de_shadow_disk(i, taps, rotation);
        float z = de_shadow_depth_load(m, uvz.xy + tap * radius);
        lit += uvz.z >= z ? 1.0 : 0.0;
    }
    return lit / float(taps);
}
