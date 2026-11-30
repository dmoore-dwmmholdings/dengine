// shaders/common/composite.slang: the view composite (DENG-176, SPEC §12.4, §12.9).
//
// Draws one sampled texture (a view's output) into the current viewport, scaled with bilinear
// filtering (the sampler's) when enlarged or the same size. When reduced (render_scale above 1,
// supersampling: DENG-1113) one bilinear tap would skip source texels and alias, so it averages
// up to 4 x 4 bilinear taps that tile the destination pixel's footprint: a box filter, exact
// 2 x 2 at a 2x scale. The renderer sets the viewport to the view's rectangle in the
// destination and draws three vertices: one triangle that covers the viewport, clipped to it.
// uv (0, 0) is the top-left texel, like the destination's viewport (y down).
//
// The renderer cooks this file itself (src/render/passes/composite.c); it is not an importable
// module of the shader importer.
import bindless;
import push_constants;

struct CompositeData
{
    uint src; // bindless index of the sampled source texture
    uint smp; // bindless index of the sampler (linear, clamp)
};

struct CompositeVertex
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

[shader("vertex")]
CompositeVertex vs_main(uint vid : SV_VertexID, uniform CompositeData pc)
{
    // Vertices (0, 0), (2, 0), (0, 2) in uv: the triangle covers the unit square.
    float2 uv = float2(float((vid << 1) & 2u), float(vid & 2u));
    CompositeVertex o;
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    o.uv = uv;
    return o;
}

[shader("fragment")]
float4 ps_main(CompositeVertex v, uniform CompositeData pc) : SV_Target
{
    Texture2D<float4> tex = de_tex2d(pc.src);
    SamplerState smp = de_sampler(pc.smp);
    float w, h;
    tex.GetDimensions(w, h);
    float2 size = float2(w, h);
    // Source texels per destination pixel. The triangle maps uv linearly, so this is the same on
    // every pixel of the draw (the branch is uniform).
    float2 footprint = float2(abs(ddx(v.uv.x)), abs(ddy(v.uv.y))) * size;
    if (all(footprint <= 1.001))
        return tex.Sample(smp, v.uv); // the path every render_scale at or below 1 takes
    int2 n = int2(clamp(ceil(footprint - 0.001), 1.0, 4.0));
    float2 step = footprint / (float2(n) * size);
    float2 base = v.uv - 0.5 * footprint / size + 0.5 * step;
    float4 sum = 0.0;
    for (int j = 0; j < n.y; ++j)
        for (int i = 0; i < n.x; ++i)
            sum += tex.SampleLevel(smp, base + float2(i, j) * step, 0.0);
    return sum / float(n.x * n.y);
}
