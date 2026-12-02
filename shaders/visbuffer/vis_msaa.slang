// shaders/visbuffer/vis_msaa.slang: MSAA edge coverage of the visibility buffer (DENG-1265).
//
// With de_renderer_desc.msaa_samples 2 or 4, src/render/passes/vis/msaa.c draws the frame's
// visible meshlets a second time (the same lists and raster arguments as the vis raster) into
// multisampled targets: a depth target and two colour targets that the pass resolves (averages)
// into single-sample textures. The pixel shader of that pass (ps_vis_cov in vis_mesh.slang,
// ps_alpha_mesh_cov in vis_alpha.slang) calls vis_msaa_coverage with its fragment's vis ID f. It
// compares f with the single-sample vis IDs (the classify copy, raw u32 per pixel) of its own pixel
// s and of the four neighbours n0..n3 (left, right, up, down):
//
//   self       = 1 when f == s
//   neighbour  k = 1 when f != s, f == n_k and no earlier neighbour j < k holds the same ID
//
// Depth testing keeps the front fragment per sample, so after the resolve `self` is the fraction of
// the pixel's samples whose front surface is the pixel's own triangle, and neighbour k the fraction
// whose front surface is neighbour k's triangle. The post stage "vis.msaa_resolve"
// (msaa_resolve.slang) blends the shaded colours of the pixel and its neighbours by these weights.
module vis_msaa;

import push_constants;
import "../visbuffer/vis_types";

/// The two colour outputs of the coverage pass.
public struct VisMsaaCoverage
{
    public float self : SV_Target0;      // R8_UNORM
    public float4 neighbour : SV_Target1; // RGBA8_UNORM: left, right, up, down
};

/// The vis ID at `q` clamped to the image (an edge pixel's outside neighbour is itself).
uint vis_msaa_id(DeBytes ids, uint pitch, int2 q, uint size)
{
    const int2 hi = int2(int(size & 0xFFFFu), int(size >> 16)) - 1;
    const int2 c = clamp(q, int2(0), hi);
    return ids.load(uint(c.y) * pitch + uint(c.x) * 4u);
}

/// The coverage outputs of fragment ID `f` at window position `frag` (SV_Position.xy). `ids` is the
/// bindless index of the raw vis-ID buffer, `pitch` its row pitch in bytes, `size` the image size
/// (width | height << 16).
public VisMsaaCoverage vis_msaa_coverage(uint f, float2 frag, uint ids, uint pitch, uint size)
{
    const DeBytes b = de_bytes(ids);
    const int2 p = int2(frag);
    const uint s = vis_msaa_id(b, pitch, p, size);
    uint n[4];
    n[0] = vis_msaa_id(b, pitch, p + int2(-1, 0), size);
    n[1] = vis_msaa_id(b, pitch, p + int2(1, 0), size);
    n[2] = vis_msaa_id(b, pitch, p + int2(0, -1), size);
    n[3] = vis_msaa_id(b, pitch, p + int2(0, 1), size);
    VisMsaaCoverage o;
    o.self = f == s ? 1.0 : 0.0;
    float w[4] = { 0.0, 0.0, 0.0, 0.0 };
    if (f != s)
    {
        [unroll]
        for (uint k = 0; k < 4; ++k)
        {
            if (n[k] == f)
            {
                w[k] = 1.0;
                break; // the first neighbour that holds f takes the sample
            }
        }
    }
    o.neighbour = float4(w[0], w[1], w[2], w[3]);
    return o;
}
