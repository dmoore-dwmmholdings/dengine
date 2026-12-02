// shaders/visbuffer/resolve_standard.slang: the material resolve of the visibility buffer (SPEC
// §12.5 step 4; DENG-238, DENG-298). Engine shader `vis_resolve`; src/render/passes/vis/resolve.c
// runs it once per view and frame, after classification (DENG-237):
//
//   cs_resolve_clear     8 x 8 threads per group over the view: the G-buffer targets (and the
//                        test-only debug targets) to 0; the lighting target only when given
//                        (resolve.c clears it as a render target first: DENG-305)
//   cs_feedback_clear    64 threads per group: the feedback buffer to DE_FEEDBACK_NONE, the
//                        processed-tile counters to 0
//   cs_resolve_standard  de_resolve_tiles<StandardGbufferModelT<all> > (resolve_model.slang; the
//                        model in materials/standard/standard.slang; DENG-299): one
//                        64-thread group per tile of a model's tile list, for every model with no
//                        kernel of its own (Standard, and the built-in ids not implemented yet)
//   cs_resolve_unlit     de_resolve_tiles<UnlitModel> (materials/unlit/unlit.slang; DENG-301),
//                        for the Unlit model
//   cs_resolve_standard_base, cs_resolve_standard_clearcoat, cs_resolve_standard_sheen_clearcoat
//                        (DENG-302, DENG-1173) the Standard resolve permutations without layers,
//                        with the clearcoat only and with sheen and clearcoat (StandardModelT<F>;
//                        felt and lacquer, the Playfoil table); material_instances.c
//                        lists the permutations (base, clearcoat, sheen+clearcoat,
//                        sheen+clearcoat+clearcoat texture,
//                        cs_resolve_standard: all), and
//                        the resolve pass runs each model's tiles with the smallest one that covers
//                        the features of the model's materials this frame
//   cs_resolve_standard_sheen_clearcoat_texture
//                        (DENG-1186) sheen and clearcoat with the clearcoat texture's sample: the
//                        two clearcoat kernels before it set the CLEARCOAT flag from the factor
//                        alone, so the resolve pass picks this one only when a material of the
//                        model this frame has a clearcoat texture
//
//   DENG-1182: the layered kernels resolve through StandardGbufferModelT, which writes the same
//   thin G-buffer and texture feedback as StandardModelT without the layer samples the G-buffer
//   does not keep (deferred lighting takes the layers from the material record).
//
// A game's material model (de_material_model_register) brings its own cs_resolve_model, the same
// generic kernel specialised for its type. The kernel, the ResolveParams push constants and the
// S13 models are in resolve_model.slang; the material interface in
// materials/material_interface.slang.
import bindless;
import push_constants;
import "../scene/scene_types";
import "../visbuffer/resolve_model";
import "../materials/standard/standard";
import "../materials/unlit/unlit";
import "../visbuffer/feedback";

[shader("compute")]
[numthreads(8, 8, 1)]
void cs_resolve_clear(uint3 id : SV_DispatchThreadID, uniform ResolveParams pc)
{
    if (id.x >= pc.width || id.y >= pc.height)
        return;
    float4 z = float4(0.0, 0.0, 0.0, 0.0);
    de_rwtex2d(pc.gb0)[id.xy] = z;
    de_rwtex2d(pc.gb1)[id.xy] = z;
    de_rwtex2d(pc.gb2)[id.xy] = z;
    de_rwtex2d(pc.motion)[id.xy] = z;
    if (pc.lighting != DE_BINDLESS_INVALID) // DENG-305: resolve.c clears it as a render target
        de_rwtex2d(pc.lighting)[id.xy] = z;
    uint slots = pc.flags >> DE_RESOLVE_SLOTS_SHIFT; // DENG-1279
    if (slots != DE_BINDLESS_INVALID)
        de_rwbytes(slots).store(id.y * pc.pitch + id.x * 4u, DE_RESOLVE_SLOT_UNWRITTEN);
    if ((pc.flags & DE_RESOLVE_DEBUG) != 0u)
    {
        de_rwtex2d(pc.debug_pos)[id.xy] = z;
        de_rwtex2d(pc.debug_uv)[id.xy] = z;
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_feedback_clear(uint3 id : SV_DispatchThreadID, uniform ResolveParams pc)
{
    if (id.x < pc.feedback_capacity)
        de_rwbytes(pc.feedback).store(id.x * 4u, DE_FEEDBACK_NONE);
    if (id.x < DE_GPU_MATERIAL_MODELS)
        de_rwbytes(pc.counters).store(id.x * 4u, 0u);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_resolve_standard(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID,
                         uniform ResolveParams pc)
{
    de_resolve_tiles<StandardGbufferModelT<DE_STANDARD_FEATURES_ALL> >(group, thread.x, pc);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_resolve_unlit(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID,
                      uniform ResolveParams pc)
{
    de_resolve_tiles<UnlitModel>(group, thread.x, pc);
}

// DENG-302: the Standard permutations (material_params.h de__material_permutations).
[shader("compute")]
[numthreads(64, 1, 1)]
void cs_resolve_standard_base(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID,
                              uniform ResolveParams pc)
{
    de_resolve_tiles<StandardModelT<0> >(group, thread.x, pc);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_resolve_standard_clearcoat(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID,
                                   uniform ResolveParams pc)
{
    de_resolve_tiles<StandardGbufferModelT<DE_MATERIAL_FEATURE_CLEARCOAT> >(group, thread.x, pc);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_resolve_standard_sheen_clearcoat(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID,
                                         uniform ResolveParams pc)
{
    de_resolve_tiles<
        StandardGbufferModelT<DE_MATERIAL_FEATURE_CLEARCOAT | DE_MATERIAL_FEATURE_SHEEN> >(
        group, thread.x, pc);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_resolve_standard_sheen_clearcoat_texture(uint3 group : SV_GroupID,
                                                 uint3 thread : SV_GroupThreadID,
                                                 uniform ResolveParams pc)
{
    de_resolve_tiles<StandardGbufferModelT<DE_MATERIAL_FEATURE_CLEARCOAT |
                                           DE_MATERIAL_FEATURE_SHEEN |
                                           DE_STANDARD_PERMUTATION_CLEARCOAT_TEXTURE> >(
        group, thread.x, pc);
}
