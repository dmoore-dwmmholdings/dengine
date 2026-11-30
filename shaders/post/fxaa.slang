// shaders/post/fxaa.slang: FXAA, the opt-in spatial anti-aliasing (DENG-1113).
//
// A compute pass on the tonemapped, display-linear colour of a view that runs without a temporal
// upscaler (render setting aa = DE_AA_FXAA). It follows FXAA 3.11 "quality": find the local
// contrast, choose the edge direction, walk along the edge to both ends, then blend across the
// edge by the position on it, plus a sub-pixel blend for single-pixel features.
//
// The renderer cooks this file itself (src/render/post/fxaa.c); it is not an importable module of
// the shader importer.
import bindless;
import push_constants;

struct FxaaPush
{
    uint src;    // bindless index of the sampled source (display-linear RGBA16F)
    uint dst;    // bindless index of the storage destination (same size)
    uint smp;    // bindless index of the sampler (linear, clamp)
    uint width;  // size of both, in pixels
    uint height;
    uint pad0, pad1, pad2;
};

// FXAA 3.11 defaults: the sub-pixel amount, and the contrast below which a pixel is left alone
// (relative to the local maximum, and absolute for dark areas).
static const float kSubpix = 0.75;
static const float kEdgeThreshold = 0.166;
static const float kEdgeThresholdMin = 0.0833;
#define FXAA_STEPS 10
static const float kStepSize[FXAA_STEPS] = { 1.0, 1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 4.0, 8.0 };

// Perceptual luma: the thresholds above are tuned for gamma-encoded values, and the input is
// linear, so the square root stands in for the sRGB curve.
float luma(float3 c)
{
    return sqrt(max(dot(c, float3(0.2126, 0.7152, 0.0722)), 0.0));
}

float luma_at(FxaaPush p, int2 q)
{
    q = clamp(q, int2(0), int2(int(p.width), int(p.height)) - 1);
    return luma(de_tex2d(p.src).Load(int3(q, 0)).rgb);
}

float luma_uv(FxaaPush p, float2 uv)
{
    return luma(de_tex2d(p.src).SampleLevel(de_sampler(p.smp), uv, 0.0).rgb);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void cs_fxaa(uint3 id : SV_DispatchThreadID, uniform FxaaPush p)
{
    if (id.x >= p.width || id.y >= p.height)
        return;
    const int2 q = int2(id.xy);
    const float2 texel = 1.0 / float2(p.width, p.height);
    const float2 uv = (float2(id.xy) + 0.5) * texel;
    const float4 center = de_tex2d(p.src).Load(int3(q, 0));

    // y grows downwards: "up" is -y.
    const float lC = luma(center.rgb);
    const float lU = luma_at(p, q + int2(0, -1));
    const float lD = luma_at(p, q + int2(0, 1));
    const float lL = luma_at(p, q + int2(-1, 0));
    const float lR = luma_at(p, q + int2(1, 0));
    const float lMin = min(lC, min(min(lU, lD), min(lL, lR)));
    const float lMax = max(lC, max(max(lU, lD), max(lL, lR)));
    const float range = lMax - lMin;
    if (range < max(kEdgeThresholdMin, lMax * kEdgeThreshold))
    {
        de_rwtex2d(p.dst)[id.xy] = center;
        return;
    }

    const float lUL = luma_at(p, q + int2(-1, -1));
    const float lUR = luma_at(p, q + int2(1, -1));
    const float lDL = luma_at(p, q + int2(-1, 1));
    const float lDR = luma_at(p, q + int2(1, 1));
    const float lUD = lU + lD;
    const float lLR = lL + lR;
    const float lUpCorners = lUL + lUR;
    const float lDownCorners = lDL + lDR;
    const float lLeftCorners = lUL + lDL;
    const float lRightCorners = lUR + lDR;

    // A horizontal edge changes most across rows.
    const float edgeH = abs(-2.0 * lL + lLeftCorners) + abs(-2.0 * lC + lUD) * 2.0 +
                        abs(-2.0 * lR + lRightCorners);
    const float edgeV = abs(-2.0 * lU + lUpCorners) + abs(-2.0 * lC + lLR) * 2.0 +
                        abs(-2.0 * lD + lDownCorners);
    const bool horizontal = edgeH >= edgeV;

    // The side of the edge with the steeper gradient.
    const float l1 = horizontal ? lU : lL;
    const float l2 = horizontal ? lD : lR;
    const float g1 = l1 - lC;
    const float g2 = l2 - lC;
    const bool steep1 = abs(g1) >= abs(g2);
    const float gScaled = 0.25 * max(abs(g1), abs(g2));
    float stepLength = horizontal ? texel.y : texel.x;
    float lLocal;
    if (steep1)
    {
        stepLength = -stepLength;
        lLocal = 0.5 * (l1 + lC);
    }
    else
    {
        lLocal = 0.5 * (l2 + lC);
    }

    // Walk both ways along the edge, half a pixel towards the steeper side.
    float2 edgeUv = uv;
    if (horizontal)
        edgeUv.y += stepLength * 0.5;
    else
        edgeUv.x += stepLength * 0.5;
    const float2 offset = horizontal ? float2(texel.x, 0.0) : float2(0.0, texel.y);
    float2 uv1 = edgeUv - offset;
    float2 uv2 = edgeUv + offset;
    float end1 = luma_uv(p, uv1) - lLocal;
    float end2 = luma_uv(p, uv2) - lLocal;
    bool reached1 = abs(end1) >= gScaled;
    bool reached2 = abs(end2) >= gScaled;
    if (!reached1)
        uv1 -= offset;
    if (!reached2)
        uv2 += offset;
    for (int i = 2; i < FXAA_STEPS && !(reached1 && reached2); ++i)
    {
        if (!reached1)
            end1 = luma_uv(p, uv1) - lLocal;
        if (!reached2)
            end2 = luma_uv(p, uv2) - lLocal;
        reached1 = abs(end1) >= gScaled;
        reached2 = abs(end2) >= gScaled;
        if (!reached1)
            uv1 -= offset * kStepSize[i];
        if (!reached2)
            uv2 += offset * kStepSize[i];
    }

    // Blend across the edge by how far this pixel is from its nearer end, when that end bends
    // the right way.
    const float d1 = horizontal ? uv.x - uv1.x : uv.y - uv1.y;
    const float d2 = horizontal ? uv2.x - uv.x : uv2.y - uv.y;
    const bool nearer1 = d1 < d2;
    const float edgeLength = d1 + d2;
    const float pixelOffset = 0.5 - min(d1, d2) / max(edgeLength, 1e-8);
    const bool centerSmaller = lC < lLocal;
    const bool correct = ((nearer1 ? end1 : end2) < 0.0) != centerSmaller;
    float finalOffset = correct ? pixelOffset : 0.0;

    // Sub-pixel blend: single-pixel features that the edge walk cannot place.
    const float lAvg =
        (2.0 * (lUD + lLR) + lLeftCorners + lRightCorners) * (1.0 / 12.0);
    const float sub1 = saturate(abs(lAvg - lC) / range);
    const float sub2 = (-2.0 * sub1 + 3.0) * sub1 * sub1;
    finalOffset = max(finalOffset, sub2 * sub2 * kSubpix);

    float2 finalUv = uv;
    if (horizontal)
        finalUv.y += finalOffset * stepLength;
    else
        finalUv.x += finalOffset * stepLength;
    const float3 rgb = de_tex2d(p.src).SampleLevel(de_sampler(p.smp), finalUv, 0.0).rgb;
    de_rwtex2d(p.dst)[id.xy] = float4(rgb, center.a);
}
