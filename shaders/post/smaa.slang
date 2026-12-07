// shaders/post/smaa.slang: SMAA 1x, the opt-in spatial anti-aliasing (DENG-1118).
//
// Three compute passes on the tonemapped, display-linear colour of a view that runs without a
// temporal upscaler (render setting aa = DE_AA_SMAA), driven by src/render/post/smaa.c:
//   1. cs_smaa_edges    luma edge detection: colour -> edges (RG = left / top edge, 0 or 1)
//   2. cs_smaa_weights  blending weights: edges + area and search lookup textures -> weights
//   3. cs_smaa_blend    neighbourhood blending: colour + weights -> anti-aliased colour
// Pixels without an edge leave early: pass 1 writes 0, pass 2 writes 0 and returns when there is no
// edge, and pass 3 copies the colour when all four weights are (near) zero.
//
// This is a port of the reference SMAA.hlsl (iryoku/smaa, commit 71c806a8), preset HIGH, with
// diagonal and corner detection. The lookup tables are vendored in third_party/smaa.
//
// Copyright (C) 2013 Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando Navarro and
// Diego Gutierrez. Permission is hereby granted, free of charge, to any person obtaining a copy of
// this software and associated documentation files (the "Software"), to deal in the Software
// without restriction, including without limitation the rights to use, copy, modify, merge,
// publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to
// whom the Software is furnished to do so, subject to the following conditions: The above copyright
// notice and this permission notice shall be included in all copies or substantial portions of the
// Software. As clarification, there is no requirement that the copyright notice and permission be
// included in binary distributions of the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT
// WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
// ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR
// THE USE OR OTHER DEALINGS IN THE SOFTWARE. (third_party/smaa/LICENSE)
//
// Texture coordinates follow the D3D convention of the reference: origin top-left, y downwards.
// The renderer cooks this file itself; it is not an importable module of the shader importer.
import bindless;
import push_constants;

struct SmaaPush
{
    uint src;    // bindless sampled input: colour (passes 1 and 3) or edges (pass 2)
    uint aux;    // bindless sampled weights (pass 3)
    uint dst;    // bindless storage output (same size)
    uint smp;    // bindless sampler (linear, clamp); every sample below uses it
    uint area;   // bindless area lookup texture (160 x 560, RG8)
    uint search; // bindless search lookup texture (64 x 16, R8)
    uint width;  // size of the view, in pixels
    uint height;
    float threshold;       // luma edge threshold (DENG-1303 preset)
    uint max_steps;        // orthogonal search steps; the search window is 2 * max_steps texels
    uint max_steps_diag;   // diagonal search steps; 0 turns diagonal detection off
    float corner_rounding; // corner rounding norm 0..1; 1 turns corner detection off
};

// The preset parameters (threshold, search steps, diagonal steps, corner rounding) come from the
// push constants (DENG-1303, r.smaa_quality: low, medium, high, ultra of the reference). HIGH,
// the default, is 0.1, 16, 8, 0.25.
static const float kLocalContrastAdaptation = 2.0;

static const float kAreaMaxDistance = 16.0;
static const float kAreaMaxDistanceDiag = 20.0;
static const float2 kAreaPixelSize = 1.0 / float2(160.0, 560.0);
static const float kAreaSubtexSize = 1.0 / 7.0;
static const float2 kSearchSize = float2(66.0, 33.0);
static const float2 kSearchPackedSize = float2(64.0, 16.0);

// (1/width, 1/height, width, height), the SMAA_RT_METRICS of the reference.
float4 rt_metrics(SmaaPush p)
{
    const float2 size = float2(p.width, p.height);
    return float4(1.0 / size, size);
}

float4 sample0(uint tex, SmaaPush p, float2 uv)
{
    return de_tex2d(tex).SampleLevel(de_sampler(p.smp), uv, 0.0);
}

float4 sample0_off(uint tex, SmaaPush p, float2 uv, float2 off)
{
    return sample0(tex, p, uv + off * rt_metrics(p).xy);
}

// ---------------------------------------------------------------------------------------------
// Pass 1: luma edge detection.

// The thresholds are tuned for gamma-encoded values and the input is linear, so the square root
// stands in for the sRGB curve (as in fxaa.slang).
float luma(float3 c)
{
    return sqrt(max(dot(c, float3(0.2126, 0.7152, 0.0722)), 0.0));
}

float luma_at(SmaaPush p, int2 q)
{
    q = clamp(q, int2(0), int2(int(p.width), int(p.height)) - 1);
    return luma(de_tex2d(p.src).Load(int3(q, 0)).rgb);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void cs_smaa_edges(uint3 id : SV_DispatchThreadID, uniform SmaaPush p)
{
    if (id.x >= p.width || id.y >= p.height)
        return;
    const int2 q = int2(id.xy);
    const float L = luma_at(p, q);
    const float Lleft = luma_at(p, q + int2(-1, 0));
    const float Ltop = luma_at(p, q + int2(0, -1));

    float4 delta;
    delta.xy = abs(L - float2(Lleft, Ltop));
    float2 edges = step(float2(p.threshold), delta.xy);
    if (dot(edges, float2(1.0)) == 0.0)
    {
        de_rwtex2d(p.dst)[id.xy] = float4(0.0);
        return;
    }

    const float Lright = luma_at(p, q + int2(1, 0));
    const float Lbottom = luma_at(p, q + int2(0, 1));
    delta.zw = abs(L - float2(Lright, Lbottom));
    float2 maxDelta = max(delta.xy, delta.zw);

    const float Lleftleft = luma_at(p, q + int2(-2, 0));
    const float Ltoptop = luma_at(p, q + int2(0, -2));
    delta.zw = abs(float2(Lleft, Ltop) - float2(Lleftleft, Ltoptop));
    maxDelta = max(maxDelta.xy, delta.zw);
    const float finalDelta = max(maxDelta.x, maxDelta.y);

    // Local contrast adaptation.
    edges *= step(finalDelta, kLocalContrastAdaptation * delta.xy);
    de_rwtex2d(p.dst)[id.xy] = float4(edges, 0.0, 0.0);
}

// ---------------------------------------------------------------------------------------------
// Pass 2: blending weights. p.src is the edges texture.

float2 decode_diag_bilinear(float2 e)
{
    e.r = e.r * abs(5.0 * e.r - 5.0 * 0.75);
    return round(e);
}

float4 decode_diag_bilinear(float4 e)
{
    e.rb = e.rb * abs(5.0 * e.rb - 5.0 * 0.75);
    return round(e);
}

float2 search_diag1(SmaaPush p, float2 texcoord, float2 dir, out float2 e)
{
    float4 coord = float4(texcoord, -1.0, 1.0);
    const float3 t = float3(rt_metrics(p).xy, 1.0);
    e = float2(0.0);
    while (coord.z < float(int(p.max_steps_diag) - 1) && coord.w > 0.9)
    {
        coord.xyz = mad(t, float3(dir, 1.0), coord.xyz);
        e = sample0(p.src, p, coord.xy).rg;
        coord.w = dot(e, float2(0.5, 0.5));
    }
    return coord.zw;
}

float2 search_diag2(SmaaPush p, float2 texcoord, float2 dir, out float2 e)
{
    float4 coord = float4(texcoord, -1.0, 1.0);
    coord.x += 0.25 * rt_metrics(p).x;
    const float3 t = float3(rt_metrics(p).xy, 1.0);
    e = float2(0.0);
    while (coord.z < float(int(p.max_steps_diag) - 1) && coord.w > 0.9)
    {
        coord.xyz = mad(t, float3(dir, 1.0), coord.xyz);
        e = sample0(p.src, p, coord.xy).rg;
        e = decode_diag_bilinear(e);
        coord.w = dot(e, float2(0.5, 0.5));
    }
    return coord.zw;
}

float2 area_diag(SmaaPush p, float2 dist, float2 e, float offset)
{
    float2 texcoord = mad(float2(kAreaMaxDistanceDiag), e, dist);
    texcoord = mad(kAreaPixelSize, texcoord, 0.5 * kAreaPixelSize);
    texcoord.x += 0.5;
    texcoord.y += kAreaSubtexSize * offset;
    return sample0(p.area, p, texcoord).rg;
}

float2 calculate_diag_weights(SmaaPush p, float2 texcoord, float2 e)
{
    const float4 rt = rt_metrics(p);
    float2 weights = float2(0.0);
    float4 d;
    float2 end;
    if (e.r > 0.0)
    {
        d.xz = search_diag1(p, texcoord, float2(-1.0, 1.0), end);
        d.x += float(end.y > 0.9);
    }
    else
        d.xz = float2(0.0);
    d.yw = search_diag1(p, texcoord, float2(1.0, -1.0), end);

    if (d.x + d.y > 2.0)
    {
        const float4 coords = mad(float4(-d.x + 0.25, d.x, d.y, -d.y - 0.25), rt.xyxy, texcoord.xyxy);
        float4 c;
        c.xy = sample0_off(p.src, p, coords.xy, float2(-1.0, 0.0)).rg;
        c.zw = sample0_off(p.src, p, coords.zw, float2(1.0, 0.0)).rg;
        c.yxwz = decode_diag_bilinear(c.xyzw);
        float2 cc = mad(float2(2.0), c.xz, c.yw);
        if (d.z >= 0.9) cc.x = 0.0;
        if (d.w >= 0.9) cc.y = 0.0;
        weights += area_diag(p, d.xy, cc, 0.0);
    }

    d.xz = search_diag2(p, texcoord, float2(-1.0, -1.0), end);
    if (sample0_off(p.src, p, texcoord, float2(1.0, 0.0)).r > 0.0)
    {
        d.yw = search_diag2(p, texcoord, float2(1.0, 1.0), end);
        d.y += float(end.y > 0.9);
    }
    else
        d.yw = float2(0.0);

    if (d.x + d.y > 2.0)
    {
        const float4 coords = mad(float4(-d.x, -d.x, d.y, d.y), rt.xyxy, texcoord.xyxy);
        float4 c;
        c.x = sample0_off(p.src, p, coords.xy, float2(-1.0, 0.0)).g;
        c.y = sample0_off(p.src, p, coords.xy, float2(0.0, -1.0)).r;
        c.zw = sample0_off(p.src, p, coords.zw, float2(1.0, 0.0)).gr;
        float2 cc = mad(float2(2.0), c.xz, c.yw);
        if (d.z >= 0.9) cc.x = 0.0;
        if (d.w >= 0.9) cc.y = 0.0;
        weights += area_diag(p, d.xy, cc, 0.0).gr;
    }
    return weights;
}

float search_length(SmaaPush p, float2 e, float offset)
{
    float2 scale = kSearchSize * float2(0.5, -1.0);
    float2 bias = kSearchSize * float2(offset, 1.0);
    scale += float2(-1.0, 1.0);
    bias += float2(0.5, -0.5);
    scale *= 1.0 / kSearchPackedSize;
    bias *= 1.0 / kSearchPackedSize;
    return sample0(p.search, p, mad(scale, e, bias)).r;
}

float search_x_left(SmaaPush p, float2 texcoord, float end)
{
    const float4 rt = rt_metrics(p);
    float2 e = float2(0.0, 1.0);
    while (texcoord.x > end && e.g > 0.8281 && e.r == 0.0)
    {
        e = sample0(p.src, p, texcoord).rg;
        texcoord = mad(-float2(2.0, 0.0), rt.xy, texcoord);
    }
    const float offset = mad(-(255.0 / 127.0), search_length(p, e, 0.0), 3.25);
    return mad(rt.x, offset, texcoord.x);
}

float search_x_right(SmaaPush p, float2 texcoord, float end)
{
    const float4 rt = rt_metrics(p);
    float2 e = float2(0.0, 1.0);
    while (texcoord.x < end && e.g > 0.8281 && e.r == 0.0)
    {
        e = sample0(p.src, p, texcoord).rg;
        texcoord = mad(float2(2.0, 0.0), rt.xy, texcoord);
    }
    const float offset = mad(-(255.0 / 127.0), search_length(p, e, 0.5), 3.25);
    return mad(-rt.x, offset, texcoord.x);
}

float search_y_up(SmaaPush p, float2 texcoord, float end)
{
    const float4 rt = rt_metrics(p);
    float2 e = float2(1.0, 0.0);
    while (texcoord.y > end && e.r > 0.8281 && e.g == 0.0)
    {
        e = sample0(p.src, p, texcoord).rg;
        texcoord = mad(-float2(0.0, 2.0), rt.xy, texcoord);
    }
    const float offset = mad(-(255.0 / 127.0), search_length(p, e.gr, 0.0), 3.25);
    return mad(rt.y, offset, texcoord.y);
}

float search_y_down(SmaaPush p, float2 texcoord, float end)
{
    const float4 rt = rt_metrics(p);
    float2 e = float2(1.0, 0.0);
    while (texcoord.y < end && e.r > 0.8281 && e.g == 0.0)
    {
        e = sample0(p.src, p, texcoord).rg;
        texcoord = mad(float2(0.0, 2.0), rt.xy, texcoord);
    }
    const float offset = mad(-(255.0 / 127.0), search_length(p, e.gr, 0.5), 3.25);
    return mad(-rt.y, offset, texcoord.y);
}

float2 area(SmaaPush p, float2 dist, float e1, float e2, float offset)
{
    float2 texcoord = mad(float2(kAreaMaxDistance), round(4.0 * float2(e1, e2)), dist);
    texcoord = mad(kAreaPixelSize, texcoord, 0.5 * kAreaPixelSize);
    texcoord.y = mad(kAreaSubtexSize, offset, texcoord.y);
    return sample0(p.area, p, texcoord).rg;
}

float2 corner_horizontal(SmaaPush p, float2 weights, float4 texcoord, float2 d)
{
    const float2 leftRight = step(d.xy, d.yx);
    float2 rounding = (1.0 - p.corner_rounding) * leftRight;
    rounding /= leftRight.x + leftRight.y;
    float2 factor = float2(1.0);
    factor.x -= rounding.x * sample0_off(p.src, p, texcoord.xy, float2(0.0, 1.0)).r;
    factor.x -= rounding.y * sample0_off(p.src, p, texcoord.zw, float2(1.0, 1.0)).r;
    factor.y -= rounding.x * sample0_off(p.src, p, texcoord.xy, float2(0.0, -2.0)).r;
    factor.y -= rounding.y * sample0_off(p.src, p, texcoord.zw, float2(1.0, -2.0)).r;
    return weights * saturate(factor);
}

float2 corner_vertical(SmaaPush p, float2 weights, float4 texcoord, float2 d)
{
    const float2 leftRight = step(d.xy, d.yx);
    float2 rounding = (1.0 - p.corner_rounding) * leftRight;
    rounding /= leftRight.x + leftRight.y;
    float2 factor = float2(1.0);
    factor.x -= rounding.x * sample0_off(p.src, p, texcoord.xy, float2(1.0, 0.0)).g;
    factor.x -= rounding.y * sample0_off(p.src, p, texcoord.zw, float2(1.0, 1.0)).g;
    factor.y -= rounding.x * sample0_off(p.src, p, texcoord.xy, float2(-2.0, 0.0)).g;
    factor.y -= rounding.y * sample0_off(p.src, p, texcoord.zw, float2(-2.0, 1.0)).g;
    return weights * saturate(factor);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void cs_smaa_weights(uint3 id : SV_DispatchThreadID, uniform SmaaPush p)
{
    if (id.x >= p.width || id.y >= p.height)
        return;
    const float4 rt = rt_metrics(p);
    const float2 texcoord = (float2(id.xy) + 0.5) * rt.xy;
    float2 e = de_tex2d(p.src).Load(int3(int2(id.xy), 0)).rg;
    if (e.r == 0.0 && e.g == 0.0)
    {
        de_rwtex2d(p.dst)[id.xy] = float4(0.0);
        return;
    }
    const float2 pixcoord = texcoord * rt.zw;
    // The offsets the reference's vertex shader computes.
    float4 offset0 = mad(rt.xyxy, float4(-0.25, -0.125, 1.25, -0.125), texcoord.xyxy);
    float4 offset1 = mad(rt.xyxy, float4(-0.125, -0.25, -0.125, 1.25), texcoord.xyxy);
    float4 offset2 = mad(rt.xxyy, float4(-2.0, 2.0, -2.0, 2.0) * float(p.max_steps),
                         float4(offset0.xz, offset1.yw));

    float4 weights = float4(0.0);
    if (e.g > 0.0) // edge at the top
    {
        if (p.max_steps_diag > 0u)
            weights.rg = calculate_diag_weights(p, texcoord, e);
        if (weights.r == -weights.g) // no diagonal: search horizontally
        {
            float2 d;
            float3 coords;
            coords.x = search_x_left(p, offset0.xy, offset2.x);
            coords.y = offset1.y;
            d.x = coords.x;
            const float e1 = sample0(p.src, p, coords.xy).r;
            coords.z = search_x_right(p, offset0.zw, offset2.y);
            d.y = coords.z;
            d = abs(round(mad(rt.zz, d, -pixcoord.xx)));
            const float2 sqrt_d = sqrt(d);
            const float e2 = sample0_off(p.src, p, coords.zy, float2(1.0, 0.0)).r;
            weights.rg = area(p, sqrt_d, e1, e2, 0.0);
            coords.y = texcoord.y;
            weights.rg = corner_horizontal(p, weights.rg, coords.xyzy, d);
        }
        else
            e.r = 0.0; // a diagonal: skip the vertical search
    }
    if (e.r > 0.0) // edge at the left
    {
        float2 d;
        float3 coords;
        coords.y = search_y_up(p, offset1.xy, offset2.z);
        coords.x = offset0.x;
        d.x = coords.y;
        const float e1 = sample0(p.src, p, coords.xy).g;
        coords.z = search_y_down(p, offset1.zw, offset2.w);
        d.y = coords.z;
        d = abs(round(mad(rt.ww, d, -pixcoord.yy)));
        const float2 sqrt_d = sqrt(d);
        const float e2 = sample0_off(p.src, p, coords.xz, float2(0.0, 1.0)).g;
        weights.ba = area(p, sqrt_d, e1, e2, 0.0);
        coords.x = texcoord.x;
        weights.ba = corner_vertical(p, weights.ba, coords.xyxz, d);
    }
    de_rwtex2d(p.dst)[id.xy] = weights;
}

// ---------------------------------------------------------------------------------------------
// Pass 3: neighbourhood blending. p.src is the colour, p.aux the weights.

[shader("compute")]
[numthreads(8, 8, 1)]
void cs_smaa_blend(uint3 id : SV_DispatchThreadID, uniform SmaaPush p)
{
    if (id.x >= p.width || id.y >= p.height)
        return;
    const float4 rt = rt_metrics(p);
    const float2 texcoord = (float2(id.xy) + 0.5) * rt.xy;
    const int2 q = int2(id.xy);
    const int2 last = int2(int(p.width), int(p.height)) - 1;

    float4 a;
    a.x = de_tex2d(p.aux).Load(int3(min(q + int2(1, 0), last), 0)).a; // right
    a.y = de_tex2d(p.aux).Load(int3(min(q + int2(0, 1), last), 0)).g; // bottom
    a.wz = de_tex2d(p.aux).Load(int3(q, 0)).xz;                       // top / left
    if (dot(a, float4(1.0)) < 1e-5)
    {
        de_rwtex2d(p.dst)[id.xy] = de_tex2d(p.src).Load(int3(q, 0));
        return;
    }
    const bool h = max(a.x, a.z) > max(a.y, a.w); // max(horizontal) > max(vertical)
    float4 blendingOffset = h ? float4(a.x, 0.0, a.z, 0.0) : float4(0.0, a.y, 0.0, a.w);
    float2 blendingWeight = h ? a.xz : a.yw;
    blendingWeight /= dot(blendingWeight, float2(1.0));
    const float4 blendingCoord = mad(blendingOffset, float4(rt.xy, -rt.xy), texcoord.xyxy);
    float4 color = blendingWeight.x * sample0(p.src, p, blendingCoord.xy);
    color += blendingWeight.y * sample0(p.src, p, blendingCoord.zw);
    de_rwtex2d(p.dst)[id.xy] = color;
}
