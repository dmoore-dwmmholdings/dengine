// View-axis horizon integration, including projected-normal cosine weighting (Jimenez et al.).
// Raw visibility is independent of albedo/material AO; lighting owns those once.
module gtao;
__exported import "../ssr/ssr_common";
import push_constants;
public
struct GtaoParams {
  public
    uint scene, slot, depth, normal;
  public
    uint motion, width, height, tw;
  public
    uint th, slices, steps, frame;
  public
    uint raw, spatial, previous, previous_surface;
  public
    uint history, history_surface, packed, pitch_ao;
  public
    uint pitch_bent, bent_offset, history_valid, bent;
  public
    float radius, falloff, thickness, history_weight;
    // DENG-1282 (r.gtao_prefilter): the view-depth mip chain the cs_gtao_fast taps read.
  public
    uint lin, lin_mips, fast_up, pad1; // fast_up: DENG-1298 depth-aware bilateral upsample
};
public
uint2 gtao_pixel(GtaoParams pc, uint2 p) {
    uint scale = pc.tw == pc.width && pc.th == pc.height ? 1u : 2u;
    uint2 first = min(p * scale, uint2(pc.width - 1u, pc.height - 1u));
    uint2 selected = first;
    float closest = -1.0;
    for (uint y = 0; y < scale; ++y)
        for (uint x = 0; x < scale; ++x) {
            uint2 q = min(first + uint2(x, y), uint2(pc.width - 1u, pc.height - 1u));
            float d = de_tex2d(pc.depth).Load(int3(q, 0)).r;
            if (d > closest) {
                closest = d;
                selected = q;
            }
        }
    return selected;
}
public
float3 gtao_normal(GtaoParams pc, uint2 p) {
    return gb_decode(float4(0, 0, 0, 0), de_tex2d(pc.normal).Load(int3(p, 0)), float4(0, 0, 0, 0))
        .normal;
}
float gtao_integral(float h, float n) {
    return 0.25 * (cos(n) - cos(2.0 * h - n) + 2.0 * h * sin(n));
}
float2 gtao_moment(float h, float n) {
    float s = sin(h), c = cos(h), sn = sin(n), cn = cos(n);
    return float2(cn * (1.0 - c * c * c) + sn * s * s * s,
                  cn * s * s * s + sn * (2.0 - 3.0 * c + c * c * c)) /
           3.0;
}
float gtao_horizon(GtaoParams pc, DeSceneConstants sc, float3 p, float3 v, float3 normal, float2 uv,
                   float2 direction, float radius_px, float jitter) {
    float horizon = -1.0, previous_cosine = -1.0;
    for (uint step = 0; step < pc.steps; ++step) {
        float t = (float(step) + 0.5 + 0.5 * jitter) / float(pc.steps);
        float distance_px = max(1.0, radius_px * t * t);
        int2 q = int2(floor(uv * float2(pc.width, pc.height) + direction * distance_px));
        if (any(q < 0) || any(q >= int2(pc.width, pc.height)))
            continue;
        float depth = de_tex2d(pc.depth).Load(int3(q, 0)).r;
        if (!(depth > 0.0)) {
            horizon = lerp(horizon, -1.0, pc.thickness);
            previous_cosine = -1.0;
            continue;
        }
        float3 delta = ssr_position(sc, (float2(q) + 0.5) / float2(pc.width, pc.height), depth) - p;
        float distance = length(delta);
        if (!(distance > 1e-5) || distance > pc.radius)
            continue;
        // GB1's quantized normals and integer pixel centers must not turn coplanar
        // samples into occluders. A 0.002 cosine bias bounds this to ~0.115 degrees.
        if (dot(delta, normal) <= distance * 0.002)
            continue;
        float cosine = clamp(dot(delta, v) / distance, -1.0, 1.0);
        float weight = saturate((pc.radius - distance) / max(pc.radius * (1.0 - pc.falloff), 1e-5));
        float candidate = lerp(-1.0, cosine, weight);
        // Decreasing unattenuated horizon after a foreground silhouette suggests thin geometry.
        // Continuous corner walls increase it, so falloff alone cannot erase their near horizon.
        horizon = cosine < previous_cosine - 0.001 ? lerp(horizon, candidate, pc.thickness)
                                                   : max(horizon, candidate);
        previous_cosine = cosine;
    }
    return horizon;
}
[shader("compute")][numthreads(8, 8, 1)] void cs_gtao(uint3 tid : SV_DispatchThreadID,
                                                      uniform GtaoParams pc) {
    if (tid.x >= pc.tw || tid.y >= pc.th)
        return;
    uint2 pixel = gtao_pixel(pc, tid.xy);
    float depth = de_tex2d(pc.depth).Load(int3(pixel, 0)).r;
    if (!(depth > 0.0)) {
        de_rwtex2d(pc.raw)[tid.xy] = float4(1, 0.5, 0.5, 0);
        return;
    }
    DeSceneConstants sc = de_robuffer<DeSceneConstants>(pc.scene)[pc.slot];
    float2 uv = (float2(pixel) + 0.5) / float2(pc.width, pc.height);
    float3 p = ssr_position(sc, uv, depth), v = ssr_view(sc, p), normal = gtao_normal(pc, pixel);
    uint hash = pixel.x * 1664525u + pixel.y * 1013904223u;
    float rotation = frac(float(hash & 65535u) / 65536.0 + float(pc.frame & 7u) * 0.61803398875);
    float jitter = frac(rotation * 7.0 + 0.37);
    float sum = 0.0, unoccluded = 0.0;
    float3 moment = float3(0, 0, 0);
    for (uint slice = 0; slice < pc.slices; ++slice) {
        float phi = (float(slice) + rotation) * DE_PI / float(pc.slices);
        float2 direction = float2(cos(phi), sin(phi));
        float3 step_world =
            ssr_position(sc, uv + direction / float2(pc.width, pc.height), depth) - p;
        float3 tangent = normalize(step_world - v * dot(step_world, v));
        float3 plane_normal = normalize(cross(v, tangent));
        float3 projected = normal - plane_normal * dot(normal, plane_normal);
        float projected_length = length(projected);
        float angle = atan2(dot(projected, tangent), dot(projected, v));
        float lower = angle - 0.5 * DE_PI, upper = angle + 0.5 * DE_PI;
        float radius_px =
            min(pc.radius / max(length(step_world), 1e-6), float(max(pc.width, pc.height)));
        float left = -acos(clamp(
            gtao_horizon(pc, sc, p, v, normal, uv, -direction, radius_px, jitter), -1.0, 1.0));
        float right = acos(
            clamp(gtao_horizon(pc, sc, p, v, normal, uv, direction, radius_px, jitter), -1.0, 1.0));
        left = clamp(left, lower, upper);
        right = clamp(right, lower, upper);
        sum += projected_length * (gtao_integral(left, angle) + gtao_integral(right, angle));
        unoccluded +=
            projected_length * (gtao_integral(lower, angle) + gtao_integral(upper, angle));
        if (pc.bent != 0u) {
            float2 m = projected_length * (gtao_moment(left, angle) + gtao_moment(right, angle));
            moment += v * m.x + tangent * m.y;
        }
    }
    float ao = saturate(sum / max(unoccluded, 1e-5));
    float3 bent = pc.bent != 0u && dot(moment, moment) > 1e-10 ? normalize(moment) : normal;
    de_rwtex2d(pc.raw)[tid.xy] = float4(ao, gb_oct_encode(bent) * 0.5 + 0.5, depth);
}

// ---- DENG-1282: prefiltered view-depth path (r.gtao_prefilter) -----------------------------------
// cs_gtao_prefilter writes the view-space linear depth (distance along the view axis, 0 = no
// surface) with up to 5 mips. cs_gtao_fast runs the same integration in view space, reconstructs
// every tap from that depth with no matrix, and reads the mip that matches the step distance.
public
struct GtaoPrefilterParams {
  public
    uint scene, slot, depth, width;
  public
    uint height, mips, m0, m1;
  public
    uint m2, m3, m4, pad;
  public
    float radius, pad1, pad2, pad3;
};
// The mip filter keeps the far surfaces of a texel (XeGTAO): a near silhouette sample would
// otherwise bleed into the background and halo.
float gtao_mip_filter(float4 d, float radius) {
    float far = max(max(d.x, d.y), max(d.z, d.w));
    if (!(far > 0.0))
        return 0.0;
    float4 w = (d > 0.0) ? saturate(1.0 - (far - d) / max(radius, 1e-5)) : float4(0, 0, 0, 0);
    return dot(w, d) / max(dot(w, float4(1, 1, 1, 1)), 1e-5);
}
groupshared float g_gtao_l1[8][8];
groupshared float g_gtao_l2[4][4];
groupshared float g_gtao_l3[2][2];
[shader("compute")][numthreads(8, 8, 1)] void cs_gtao_prefilter(uint3 gid : SV_GroupID,
                                                                uint3 tid : SV_GroupThreadID,
                                                                uniform GtaoPrefilterParams pc) {
    DeSceneConstants sc = de_robuffer<DeSceneConstants>(pc.scene)[pc.slot];
    uint2 size = uint2(pc.width, pc.height);
    uint2 base = gid.xy * 16u + tid.xy * 2u;
    float4 d = float4(0, 0, 0, 0);
    for (uint i = 0; i < 4u; ++i) {
        uint2 p = base + uint2(i & 1u, i >> 1u);
        float v = 0.0;
        if (all(p < size)) {
            float depth = de_tex2d(pc.depth).Load(int3(p, 0)).r;
            if (depth > 0.0) {
                float3 w = ssr_position(sc, (float2(p) + 0.5) / float2(size), depth);
                v = max(-dot(sc.view[2], float4(w, 1.0)), 1e-6);
            }
            de_rwtex2d(pc.m0)[p] = float4(v, 0, 0, 0);
        }
        d[i] = v;
    }
    float v1 = gtao_mip_filter(d, pc.radius);
    uint2 p1 = gid.xy * 8u + tid.xy;
    if (pc.mips > 1u && all(p1 < max(size >> 1u, 1u)))
        de_rwtex2d(pc.m1)[p1] = float4(v1, 0, 0, 0);
    g_gtao_l1[tid.y][tid.x] = v1;
    GroupMemoryBarrierWithGroupSync();
    if (all(tid.xy < 4u)) {
        uint2 q = tid.xy * 2u;
        float v2 = gtao_mip_filter(float4(g_gtao_l1[q.y][q.x], g_gtao_l1[q.y][q.x + 1u],
                                          g_gtao_l1[q.y + 1u][q.x], g_gtao_l1[q.y + 1u][q.x + 1u]),
                                   pc.radius);
        uint2 p2 = gid.xy * 4u + tid.xy;
        if (pc.mips > 2u && all(p2 < max(size >> 2u, 1u)))
            de_rwtex2d(pc.m2)[p2] = float4(v2, 0, 0, 0);
        g_gtao_l2[tid.y][tid.x] = v2;
    }
    GroupMemoryBarrierWithGroupSync();
    if (all(tid.xy < 2u)) {
        uint2 q = tid.xy * 2u;
        float v3 = gtao_mip_filter(float4(g_gtao_l2[q.y][q.x], g_gtao_l2[q.y][q.x + 1u],
                                          g_gtao_l2[q.y + 1u][q.x], g_gtao_l2[q.y + 1u][q.x + 1u]),
                                   pc.radius);
        uint2 p3 = gid.xy * 2u + tid.xy;
        if (pc.mips > 3u && all(p3 < max(size >> 3u, 1u)))
            de_rwtex2d(pc.m3)[p3] = float4(v3, 0, 0, 0);
        g_gtao_l3[tid.y][tid.x] = v3;
    }
    GroupMemoryBarrierWithGroupSync();
    if (tid.x == 0u && tid.y == 0u) {
        float v4 = gtao_mip_filter(float4(g_gtao_l3[0][0], g_gtao_l3[0][1], g_gtao_l3[1][0],
                                          g_gtao_l3[1][1]),
                                   pc.radius);
        if (pc.mips > 4u && all(gid.xy < max(size >> 4u, 1u)))
            de_rwtex2d(pc.m4)[gid.xy] = float4(v4, 0, 0, 0);
    }
}
// View-space position of pixel-centre `uv` at linear depth `lin` (the camera looks down -z).
public
float3 gtao_view_position(DeSceneConstants sc, float2 uv, float lin) {
    float nx = uv.x * 2.0 - 1.0, ny = 1.0 - uv.y * 2.0, z = -lin;
    if (sc.proj[3].w > 0.5)
        return float3((nx - sc.proj[0].w - sc.proj[0].z * z) / sc.proj[0].x,
                      (ny - sc.proj[1].w - sc.proj[1].z * z) / sc.proj[1].y, z);
    return float3(z * (nx * sc.proj[3].z - sc.proj[0].z) / sc.proj[0].x,
                  z * (ny * sc.proj[3].z - sc.proj[1].z) / sc.proj[1].y, z);
}
float gtao_horizon_fast(GtaoParams pc, DeSceneConstants sc, float3 p, float3 v, float3 normal,
                        float2 uv, float2 direction, float radius_px, float jitter) {
    float horizon = -1.0, previous_cosine = -1.0;
    float2 size = float2(pc.width, pc.height);
    Texture2D<float4> lin_tex = de_tex2d(pc.lin);
    float inv_range = 1.0 / max(pc.radius * (1.0 - pc.falloff), 1e-5);
    float radius2 = pc.radius * pc.radius;
    for (uint step = 0; step < pc.steps; ++step) {
        float t = (float(step) + 0.5 + 0.5 * jitter) / float(pc.steps);
        float distance_px = max(1.0, radius_px * t * t);
        int2 q = int2(floor(uv * size + direction * distance_px));
        if (any(q < 0) || any(q >= int2(pc.width, pc.height)))
            continue;
        uint di = uint(distance_px);
        uint mip = di < 8u ? 0u : min(firstbithigh(di) - 3u, pc.lin_mips - 1u);
        int2 qm = min(q >> int(mip), int2(max(uint2(pc.width, pc.height) >> mip, 1u)) - 1);
        float lin = lin_tex.Load(int3(qm, int(mip))).r;
        if (!(lin > 0.0)) {
            horizon = lerp(horizon, -1.0, pc.thickness);
            previous_cosine = -1.0;
            continue;
        }
        float2 suv = mip == 0u ? (float2(q) + 0.5) / size
                               : (float2(qm) + 0.5) * float(1u << mip) / size;
        float3 delta = gtao_view_position(sc, suv, lin) - p;
        float distance2 = dot(delta, delta);
        if (!(distance2 > 1e-10) || distance2 > radius2)
            continue;
        float inverse_distance = rsqrt(distance2), distance = distance2 * inverse_distance;
        if (dot(delta, normal) <= distance * 0.002)
            continue;
        float cosine = clamp(dot(delta, v) * inverse_distance, -1.0, 1.0);
        float weight = saturate((pc.radius - distance) * inv_range);
        float candidate = lerp(-1.0, cosine, weight);
        horizon = cosine < previous_cosine - 0.001 ? lerp(horizon, candidate, pc.thickness)
                                                   : max(horizon, candidate);
        previous_cosine = cosine;
    }
    return horizon;
}
[shader("compute")][numthreads(8, 8, 1)] void cs_gtao_fast(uint3 tid : SV_DispatchThreadID,
                                                           uniform GtaoParams pc) {
    if (tid.x >= pc.tw || tid.y >= pc.th)
        return;
    uint2 pixel = gtao_pixel(pc, tid.xy);
    float depth = de_tex2d(pc.depth).Load(int3(pixel, 0)).r;
    float lin = de_tex2d(pc.lin).Load(int3(pixel, 0)).r;
    if (!(depth > 0.0) || !(lin > 0.0)) {
        de_rwtex2d(pc.raw)[tid.xy] = float4(1, 0.5, 0.5, 0);
        return;
    }
    DeSceneConstants sc = de_robuffer<DeSceneConstants>(pc.scene)[pc.slot];
    float2 size = float2(pc.width, pc.height);
    float2 uv = (float2(pixel) + 0.5) / size;
    float3 p = gtao_view_position(sc, uv, lin);
    float3 v = sc.proj[3].w > 0.5 ? float3(0, 0, 1) : normalize(-p);
    float3 normal_world = gtao_normal(pc, pixel);
    float3 normal = float3(dot(sc.view[0].xyz, normal_world), dot(sc.view[1].xyz, normal_world),
                           dot(sc.view[2].xyz, normal_world));
    uint hash = pixel.x * 1664525u + pixel.y * 1013904223u;
    float rotation = frac(float(hash & 65535u) / 65536.0 + float(pc.frame & 7u) * 0.61803398875);
    float jitter = frac(rotation * 7.0 + 0.37);
    float sum = 0.0, unoccluded = 0.0;
    float3 moment = float3(0, 0, 0);
    for (uint slice = 0; slice < pc.slices; ++slice) {
        float phi = (float(slice) + rotation) * DE_PI / float(pc.slices);
        float2 direction = float2(cos(phi), sin(phi));
        float3 step_view = gtao_view_position(sc, uv + direction / size, lin) - p;
        float3 tangent = normalize(step_view - v * dot(step_view, v));
        float3 plane_normal = normalize(cross(v, tangent));
        float3 projected = normal - plane_normal * dot(normal, plane_normal);
        float projected_length = length(projected);
        float angle = atan2(dot(projected, tangent), dot(projected, v));
        float lower = angle - 0.5 * DE_PI, upper = angle + 0.5 * DE_PI;
        float radius_px =
            min(pc.radius / max(length(step_view), 1e-6), float(max(pc.width, pc.height)));
        float left = -acos(clamp(
            gtao_horizon_fast(pc, sc, p, v, normal, uv, -direction, radius_px, jitter), -1.0, 1.0));
        float right = acos(clamp(
            gtao_horizon_fast(pc, sc, p, v, normal, uv, direction, radius_px, jitter), -1.0, 1.0));
        left = clamp(left, lower, upper);
        right = clamp(right, lower, upper);
        sum += projected_length * (gtao_integral(left, angle) + gtao_integral(right, angle));
        unoccluded +=
            projected_length * (gtao_integral(lower, angle) + gtao_integral(upper, angle));
        if (pc.bent != 0u) {
            float2 m = projected_length * (gtao_moment(left, angle) + gtao_moment(right, angle));
            moment += v * m.x + tangent * m.y;
        }
    }
    float ao = saturate(sum / max(unoccluded, 1e-5));
    float3 bent = normal_world;
    if (pc.bent != 0u && dot(moment, moment) > 1e-10) {
        float3 b = normalize(moment); // view space back to render-origin space
        bent = normalize(sc.view[0].xyz * b.x + sc.view[1].xyz * b.y + sc.view[2].xyz * b.z);
    }
    de_rwtex2d(pc.raw)[tid.xy] = float4(ao, gb_oct_encode(bent) * 0.5 + 0.5, depth);
}
