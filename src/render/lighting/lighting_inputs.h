/*
 * lighting_inputs.h: the optional inputs of lighting (SPEC §12.5 steps 5-7; DENG-303), the C side
 * of shaders/lighting/lighting_inputs.slang. Internal to de_render; include as
 * "render/lighting/lighting_inputs.h".
 *
 * A CONTRACT, append only. DENG-304 (indirect light) and the S15 tasks (shadows, AO, contact
 * shadows) each add ONE field here and the same field, with its accessor and neutral default, in
 * lighting_inputs.slang:
 *   - de__lighting_inputs: the render-graph texture a producer publishes for the frame (an
 *     invalid handle = no producer: the shader then uses the neutral value, 1 for visibility and
 *     occlusion, 0 for added light, so a missing producer never changes the image);
 *   - de__lighting_inputs_gpu: the bindless index the lighting pass passes to the shader.
 * A producer runs before lighting in the per-view stage order (views_internal.h) and sets its
 * field through de__lighting_view_inputs (lighting.h); the inputs are reset after each frame's
 * lighting. Every input texture is at the view's internal size, read with Load (no sampler),
 * DE_ACCESS_SHADER_READ.
 */
#ifndef DE_RENDER_LIGHTING_LIGHTING_INPUTS_H
#define DE_RENDER_LIGHTING_LIGHTING_INPUTS_H

#include <dengine/de_base.h>
#include <dengine/de_render.h>

DE_EXTERN_C_BEGIN

#define DE__INPUT_SPECULAR_OPAQUE  1u
#define DE__INPUT_DIFFUSE_OPAQUE   2u
#define DE__INPUT_SHADOW_METADATA  4u
#define DE__INPUT_AO_GTAO          8u
#define DE__INPUT_ATLAS_METADATA   16u
#define DE__INPUT_CONTACT_METADATA 32u
#define DE__INPUT_SPECULAR_LAYERS  64u

/** The resources one view's lighting reads this frame (invalid = none). */
typedef struct de__lighting_inputs {
    de_rg_resource ao;                 /**< R: ambient occlusion (S15) */
    de_rg_resource shadow_directional; /**< RGBA: directional lights 0..3 visibility (S15) */
    de_rg_resource shadow_local;       /**< R: local lights visibility (S15 defines the layout) */
    de_rg_resource contact_shadows;    /**< R: contact shadows of directional light 0 (S15) */
    de_rg_resource indirect_diffuse;   /**< RGB: indirect diffuse radiance (DENG-304) */
    de_rg_resource indirect_specular;  /**< RGB: indirect specular radiance (DENG-304) */
    /** The scale of the lighting output (pre-exposure; DENG-304 sets it). 0 = 1. */
    f32 pre_exposure;
    /** DENG-306: the view's subsurface scattering runs after lighting (its `sss` quality is not
     * DE_QUALITY_OFF): the frame gets a diffuse target, and SUBSURFACE pixels write their diffuse
     * light only there (the SSS pass adds it back blurred). The lighting stage sets it. */
    bool subsurface;
    /** DENG-1211: the view's lighting diagnostic (the view's render mode; the lighting stage sets
     * it). 1: the cluster heatmap (lightComplexity), 2: the shadow cascades. 0: none. */
    u8 debug_view;
    de_rg_resource probe_records, probe_list; /**< DENG-340: clustered raw probe radiance. */
    u32 probe_entry, probe_sampler;
    f32 probe_view_z[4];
    de_rg_resource probe_textures[64];
    u32 probe_texture_count;
    bool indirect_specular_opaque; /**< G-buffer-only override; forward keeps probe/sky. */
    de_rg_resource gi_records, gi_textures[16], gi_buffers[8];
    u32 gi_texture_count, gi_buffer_count;
    bool indirect_diffuse_opaque;
    /** CSM metadata buffer plus its sampled-only 2D mirrors. The GPU reuses shadow_directional
     * with DE__INPUT_SHADOW_METADATA; the legacy RGBA texture input remains supported. */
    de_rg_resource shadow_records, shadow_textures[8];
    u32 shadow_texture_count;
    bool ao_gtao; /**< Raw opaque-surface visibility: min with material AO, RGB multi-bounce. */
    de_rg_resource ao_bent; /**< Optional world-oct RG8; reserved for explicit AO consumers. */
    de_rg_resource atlas_records, atlas_texture; /**< Immutable local-light atlas records/mirror. */
    de_rg_resource contact_records,
        contact_local; /**< Opaque contact identity buffer + local mask. */
    de_rg_resource rt_shadow_visibility, rt_shadow_distance, rt_shadow_keys;
    u32 rt_shadow_extent, rt_shadow_config;
    de_rg_resource restir_diffuse, restir_specular, restir_distance;
    bool indirect_specular_layers; /**< Full material response, including Standard layers. */
    /** DENG-208: the clouds' shadow map (sampled, top-down around the camera) and the bindless
     * index and ring entry of its CloudShadow header (shaders/volumetrics/clouds_common.slang).
     * Invalid = no clouds: the sun is not dimmed. */
    de_rg_resource cloud_shadow;
    u32 cloud_shadow_header, cloud_shadow_entry;
    /* ---- append new inputs here (and in de__lighting_inputs_gpu, lighting_inputs.slang) ---- */
} de__lighting_inputs;

/** lighting_inputs.slang LightingInputs (96 bytes): bindless indices, 0 = none. */
typedef struct de__lighting_inputs_gpu {
    u32 ao, shadow_directional, shadow_local, contact_shadows;
    u32 indirect_diffuse, indirect_specular;
    u32 reserved0; /**< DE__INPUT_* flags: opaque overrides and directional metadata. */
    u32 reserved1;
    u32 probe_records, probe_list, probe_entry, probe_sampler;
    f32 probe_view_z[4];
    u32 rt_shadow_visibility, rt_shadow_distance, rt_shadow_keys, rt_shadow_extent;
    u32 rt_shadow_config;
    u32 cloud_shadow;       /**< DENG-208: the CloudShadow header ring (de_bytes), 0 = none */
    u32 cloud_shadow_entry; /**< DENG-208: this frame's entry in it */
    u32 material_slots; /**< DENG-1279: the resolve's material slot + 1 per pixel (raw u32); 0 = none */
    u32 restir_diffuse, restir_specular, restir_distance;
    u32 material_records; /**< DENG-1279: DeLightingMaterial per material slot (80 bytes each) */
} de__lighting_inputs_gpu;
DE_STATIC_ASSERT(sizeof(de__lighting_inputs_gpu) == 112, "LightingInputs is 112 bytes");

/** The LTC tables (ltc_data.c; shaders/lighting/ltc.slang DE_LTC_SIZE). */
#define DE__LTC_SIZE 64
/** [roughness][sqrt(1 - cos theta_v)]: M^-1 normalised ((1,1) = 1) as m00, m02, m20, m22. */
extern const float de__ltc_tab1[DE__LTC_SIZE][DE__LTC_SIZE][4];
/** [roughness][sqrt(1 - cos theta_v)]: the Schlick split of the GGX reflectance (F0 x + F90 y). */
extern const float de__ltc_tab2[DE__LTC_SIZE][DE__LTC_SIZE][2];

DE_EXTERN_C_END

#endif /* DE_RENDER_LIGHTING_LIGHTING_INPUTS_H */
