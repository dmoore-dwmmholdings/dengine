// shaders/forward/forward_transparent.slang: the forward transparent pass (SPEC §12.5 step 6;
// DENG-305). Engine shader `forward_transparent`; src/render/passes/forward/forward_transparent.c
// makes DE_PIPE_GRAPHICS pipelines of vs_forward and ps_forward (pre-warmed at renderer
// creation): the view's RGBA16F HDR lighting target with DE_BLEND_PREMUL, the view's D32 reverse-Z
// depth tested (GREATER_EQUAL) and not written, no hardware cull (the vertex shader culls).
//
// One instanced draw per listed instance and side (forward.h has the list and its order):
// instance `i` of the draw is meshlet meshlet_first + i of LOD 0, vertex `v` is corner v % 3 of
// triangle slot v / 3 (DE_VIS_MESHLET_MAX_TRIANGLES slots per meshlet). The vertex shader drops a
// triangle (all three corners at the same point outside the clip volume) past the meshlet's
// count, of a submesh whose material is not forward (forward_routing.slang: those are in the vis
// buffer), or facing the other way than the draw's side: DE_FWD_SIDE_FRONT keeps front faces of
// every forward material, DE_FWD_SIDE_BACK back faces of double-sided ones (drawn first, so a
// closed double-sided surface composites its far side under its near side). Front is the
// engine's winding rule in world space: the triangle's geometric normal (object winding, flipped
// by a mirroring transform) towards the eye.
//
// The pixel shader resolves the surface like the material resolve (VertexAttribs from the
// interpolated attributes, hardware UV derivatives, the material's model) and
// shades it like deferred lighting: evaluate_direct_clustered over the cluster of the fragment's
// own view depth, plus evaluate_indirect_split (IBL) and the emission, times pre_exposure. Coverage
// alpha = base colour alpha x vertex colour alpha x base-colour texture alpha; the output is
// premultiplied. A transmissive surface (KHR transmission) also passes the background through:
// current opaque HDR Gaussian pyramid along a bounded two-interface volume proxy and opaque
// depth trace (DENG-342), with raw incident probe/sky fallback, times transmission x (1 - metallic)
// x base colour x (1 - Fresnel) x Beer over travelled world distance. r.refraction=0 preserves
// the historical same-pixel/nominal-thickness path. Unlit (model 1) shades its emission only and
// composites it over like any other (a black Unlit surface at alpha a darkens by 1 - a). DENG-1179:
// de_material_blend picks the composite of a blended material: over (the default), add (the light
// only, alpha 0 under PREMUL) or multiply (ps_forward_multiply, its own pipeline and draws). Game
// models shade as Standard (as deferred lighting does). With the physical sky, the result is seen
// through the sky's aerial perspective (DENG-840: sky_aerial_perspective at the fragment's
// distance; the atlas the sky stage built this frame).
//
// DENG-1317: shade_forward (forward_shade.slang) is generic over the material model. ps_opaque_finish
// is the "finish" tier: a layered (finish, holo) material of the instance resolves with LayeredModel,
// as the deferred resolve does, and the rest as Standard with clearcoat and sheen. A game's forward
// hook (forward_model.slang) is another entry of the same shape.
import bindless;
import push_constants;
import forward_shade;
import "../scene/scene_types";
import "../visbuffer/resolve_model";
import "../materials/standard/standard";
import "../materials/standard/lobe_transmission";
import "../materials/standard/standard_base";
import "../rt/rt_refraction_types";

[shader("vertex")]
FwdVertex vs_forward(uint vid : SV_VertexID, uint iid : SV_InstanceID, uniform ForwardParams pc)
{
    return fwd_vertex(vid, iid, pc, false);
}

[shader("vertex")]
FwdVertex vs_opaque(uint vid : SV_VertexID, uint iid : SV_InstanceID, uniform ForwardParams pc)
{
    return fwd_vertex(vid, iid, pc, true);
}

[shader("fragment")]
float4 ps_capture_refraction(FwdVertex i,uniform ForwardParams pc):SV_Target {
    DeSceneConstants sc=de_robuffer<DeSceneConstants>(pc.scene)[pc.view_slot];
    DeGpuMaterial m;VertexAttribs v;TextureLodInfo lod;float curvature,alpha;
    fwd_resolve_surface(i,pc,sc,m,v,lod,curvature,alpha);
    SurfaceData s=StandardModel.resolve_gbuffer(StandardModel.load_params(m),v,lod);
    float t=(s.features&DE_MATERIAL_FEATURE_TRANSMISSION)!=0?saturate(s.transmission)*(1-saturate(s.metallic)):0;
    if(t>0&&alpha>0&&pc.rt_capture!=0) {
        if(s.thickness>0&&dot(v.normal,v.view)<0){m.flags&=~DE_GPU_MATERIAL_DOUBLE_SIDED;s=StandardModel.resolve_gbuffer(StandardModel.load_params(m),v,lod);}
        DeRefractionCapture c=(DeRefractionCapture)0;c.position_thickness=float4(i.world,s.thickness);c.view_ior=float4(v.view,s.ior);c.normal_roughness=float4(s.normal,s.roughness);c.geometry_curvature=float4(v.normal,curvature);
        de_buffer<DeRefractionCapture>(pc.rt_capture)[uint(i.pos.y)*pc.width+uint(i.pos.x)]=c;
    }
    // Premultiplied zero keeps the actual lighting target unchanged during capture.
    return float4(0);
}

#if defined(DE_SHADER_TARGET_METAL)
[earlydepthstencil]
#endif
[shader("fragment")]
float4 ps_forward(FwdVertex i, uniform ForwardParams pc) : SV_Target
{
    return shade_forward<DE_STANDARD_FEATURES_ALL, 0, 0, StandardModelT<DE_STANDARD_FEATURES_ALL>>(i, pc);
}
#if defined(DE_SHADER_TARGET_METAL)
[earlydepthstencil]
#endif
[shader("fragment")]
float4 ps_forward_base(FwdVertex i, uniform ForwardParams pc) : SV_Target
{
    return shade_forward<0, 0, 0, StandardModelT<0>>(i, pc);
}
// DENG-1179: the multiply class (DE_GPU_MATERIAL_BLEND_MULTIPLY), a third pipeline with
// DE_BLEND_MULTIPLY: the destination times the surface's base colour at its coverage
// (forward_shade.slang shade_forward_multiply). It shades no light, so no other entry is needed.
#if defined(DE_SHADER_TARGET_METAL)
[earlydepthstencil]
#endif
[shader("fragment")]
float4 ps_forward_multiply(FwdVertex i, uniform ForwardParams pc) : SV_Target
{
    return shade_forward_multiply(i, pc);
}

// DENG-1311: the opaque forward path. The colour pipelines write no depth, so forcing the depth
// test early is safe even though a mask material discards: the discard only drops the colour.
// Without it the discard moves the test after the shader, and every hidden layer of the table
// (cards on cards) is shaded before the prepass depth rejects it.
#if defined(DE_SHADER_TARGET_METAL)
[earlydepthstencil]
#endif
[shader("fragment")]
float4 ps_opaque(FwdVertex i, uniform ForwardParams pc) : SV_Target
{
    return shade_forward<DE_STANDARD_FEATURES_ALL, 1, 0, StandardModelT<DE_STANDARD_FEATURES_ALL>>(i, pc);
}
#if defined(DE_SHADER_TARGET_METAL)
[earlydepthstencil]
#endif
[shader("fragment")]
float4 ps_opaque_base(FwdVertex i, uniform ForwardParams pc) : SV_Target
{
    return shade_forward<0, 1, 0, StandardModelT<0>>(i, pc);
}
// The layered tier: clearcoat and sheen only (a card table's felt, rim and card faces). The full
// Standard shader also compiles anisotropy, iridescence, transmission and volume, which more than
// doubles the cost per pixel even when the material leaves them off.
#if defined(DE_SHADER_TARGET_METAL)
[earlydepthstencil]
#endif
[shader("fragment")]
float4 ps_opaque_layered(FwdVertex i, uniform ForwardParams pc) : SV_Target
{
    return shade_forward<DE_FWD_COAT_SHEEN, 1, 0, StandardModelT<DE_FWD_COAT_SHEEN>>(i, pc);
}
// DENG-1317: the finish tier. A fragment whose material is layered (DE_GPU_MATERIAL_LAYERED: a card
// finish or holo) resolves with LayeredModel from the raw block, as the deferred resolve does;
// any other fragment of the instance is shaded as in the layered tier above.
#if defined(DE_SHADER_TARGET_METAL)
[earlydepthstencil]
#endif
[shader("fragment")]
float4 ps_opaque_finish(FwdVertex i, uniform ForwardParams pc) : SV_Target
{
    return shade_forward<DE_FWD_COAT_SHEEN, 1, 1, StandardModelT<DE_FWD_COAT_SHEEN>>(i, pc);
}
// DENG-1348: the layered and finish tiers per layer. The combined clearcoat and sheen shader holds
// both lobes' state across the light loop, which costs on every pixel (the felt pays for the coat,
// the cards for the sheen) even where the material leaves one off. An instance whose submeshes need
// only one layer takes the shader with only that one: the same lobes and maths, so the image is
// unchanged. The finish tier's layered fragments use the base lobes only (LayeredModel sets no
// feature), so its variants follow the instance's other submeshes. Index: forward.h DE__FWD_LAYER_*.
#if defined(DE_SHADER_TARGET_METAL)
[earlydepthstencil]
#endif
[shader("fragment")]
float4 ps_opaque_coat(FwdVertex i, uniform ForwardParams pc) : SV_Target
{
    return shade_forward<DE_MATERIAL_FEATURE_CLEARCOAT, 1, 0, StandardModelT<DE_MATERIAL_FEATURE_CLEARCOAT>>(i, pc);
}
#if defined(DE_SHADER_TARGET_METAL)
[earlydepthstencil]
#endif
[shader("fragment")]
float4 ps_opaque_sheen(FwdVertex i, uniform ForwardParams pc) : SV_Target
{
    return shade_forward<DE_MATERIAL_FEATURE_SHEEN, 1, 0, StandardModelT<DE_MATERIAL_FEATURE_SHEEN>>(i, pc);
}
#if defined(DE_SHADER_TARGET_METAL)
[earlydepthstencil]
#endif
[shader("fragment")]
float4 ps_opaque_finish_base(FwdVertex i, uniform ForwardParams pc) : SV_Target
{
    return shade_forward<0, 1, 1, StandardModelT<0>>(i, pc);
}
#if defined(DE_SHADER_TARGET_METAL)
[earlydepthstencil]
#endif
[shader("fragment")]
float4 ps_opaque_finish_coat(FwdVertex i, uniform ForwardParams pc) : SV_Target
{
    return shade_forward<DE_MATERIAL_FEATURE_CLEARCOAT, 1, 1, StandardModelT<DE_MATERIAL_FEATURE_CLEARCOAT>>(i, pc);
}
#if defined(DE_SHADER_TARGET_METAL)
[earlydepthstencil]
#endif
[shader("fragment")]
float4 ps_opaque_finish_sheen(FwdVertex i, uniform ForwardParams pc) : SV_Target
{
    return shade_forward<DE_MATERIAL_FEATURE_SHEEN, 1, 1, StandardModelT<DE_MATERIAL_FEATURE_SHEEN>>(i, pc);
}
/// The depth prepass: only the alpha mask decides coverage.
[shader("fragment")]
void ps_opaque_depth(FwdVertex i, uniform ForwardParams pc)
{
    DeSceneConstants sc = de_robuffer<DeSceneConstants>(pc.scene)[pc.view_slot];
    DeGpuMaterial m;VertexAttribs v;TextureLodInfo lod;float curvature,alpha;
    fwd_resolve_surface(i,pc,sc,m,v,lod,curvature,alpha);
    if (m.alpha_mode == DE_GPU_MATERIAL_ALPHA_MASK && alpha < m.pbr.w)
        discard;
}
