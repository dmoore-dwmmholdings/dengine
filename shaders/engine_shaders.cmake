# shaders/engine_shaders.cmake: the renderer's own shaders (DENG-421). One line per shader:
#
#   de_engine_shader(<name> <source relative to shaders/> [PERMUTATIONS <defines> ...])
#
# <name> is what the C code asks for: de__engine_shader_load(dev, alloc, "<name>", ...)
# (src/render/shaders/engine_shaders.h). <defines> is one permutation, written with ',' between
# defines ("A=1,B" means the shader setting "A=1;B"); its index in the list is the permutation
# index (0 when there are none). Entry points are every [shader("...")] function of the source.
#
# Every build cooks these at build time (tools/engine_shaders/, de-engine-shaders) into the
# platform's default targets and embeds them in de_render, so Release and Shipping have them. Debug
# and Dev builds with the cooker cook the source in-process at first use instead (through the
# build tree's .decache), so an edit applies without a rebuild. Read by src/render/CMakeLists.txt.
# See the Decision page "Engine shaders are listed once, cooked at build time and embedded; Dev
# cooks the source through a cache".

de_engine_shader(composite      common/composite.slang)
de_engine_shader(scene_scatter  scene/scatter.slang)
de_engine_shader(vis_instance_cull  culling/instance_cull.slang)
de_engine_shader(vis_meshlet_cull  culling/meshlet_cull.slang)
de_engine_shader(vis_hzb_build      culling/hzb_build.slang)
de_engine_shader(vis_occlusion      culling/occlusion.slang)
de_engine_shader(vis_mesh           visbuffer/vis_mesh.slang)
de_engine_shader(vis_raster_expand  visbuffer/vis_expand.slang)
de_engine_shader(vis_raster_draw    visbuffer/vis_vs_ps.slang)
de_engine_shader(vis_alpha          visbuffer/vis_alpha.slang)
de_engine_shader(vis_classify       visbuffer/classify.slang)
de_engine_shader(vis_pick           visbuffer/pick.slang)
# DENG-1265: the MSAA resolve of the vis buffer (src/render/passes/vis/msaa.c).
de_engine_shader(vis_msaa_resolve   visbuffer/msaa_resolve.slang)
# Inline the reconstruction only for this hot compute resolve, not shared RT shading helpers.
de_engine_shader(vis_resolve        visbuffer/resolve_standard.slang
                 PERMUTATIONS "DE_VIS_RESOLVE_INLINE=1")
de_engine_shader(brdf_lut_gen       brdf/lut_gen.slang)
de_engine_shader(lighting_clusters  lighting/cluster_build.slang)
de_engine_shader(lighting_cull      lighting/light_cull.slang)
de_engine_shader(lighting_deferred  lighting/deferred_lighting.slang)
de_engine_shader(post_output_basic  post/output_basic.slang
                 PERMUTATIONS "DE_VIS_RESOLVE_INLINE=1")
# DENG-1348: permutation 1 is the forward opaque pass of a view with shadow quality Off or Low (no
# PCSS, shadows/shadow_filter.slang); 0 is every other use.
de_engine_shader(forward_transparent forward/forward_transparent.slang
                 PERMUTATIONS "DE_SHADOW_FILTER_FULL=1" "DE_SHADOW_FILTER_PCF=1")
# DENG-935: the resolve of the engine's "layered" material model (registered on first use).
de_engine_shader(material_layered   materials/layered/layered_resolve.slang
                 PERMUTATIONS "DE_VIS_RESOLVE_INLINE=1")
# DENG-306: screen-space separable subsurface scattering (Burley profile; burley_profile.slang).
de_engine_shader(sss_separable      sss/sss_separable.slang)

de_engine_shader(probe_prefilter probes/probe_prefilter.slang)
de_engine_shader(reflection_probe_sample probes/reflection_probe_sample.slang)
de_engine_shader(ssr_resolve ssr/ssr_resolve.slang)
de_engine_shader(ssr_trace ssr/ssr_trace.slang)
de_engine_shader(irradiance_bake probes/irradiance_bake.slang)
de_engine_shader(ssgi_trace ssgi/ssgi_trace.slang)
de_engine_shader(ssgi_filter ssgi/ssgi_filter.slang)

de_engine_shader(shadow_depth shadows/shadow_depth.slang)
de_engine_shader(shadow_sample shadows/csm_sample.slang)

de_engine_shader(gtao ao/gtao.slang)
de_engine_shader(gtao_filter ao/gtao_filter.slang)

de_engine_shader(decal decal/decal.slang)

de_engine_shader(scene_color_pyramid forward/scene_color_pyramid.slang)
de_engine_shader(ss_refraction forward/ss_refraction.slang)

de_engine_shader(shadow_atlas shadows/atlas_sample.slang)

de_engine_shader(contact_shadows shadows/contact_shadows.slang)

de_engine_shader(pcss_query shadows/pcss_query.slang)

# DENG-44: quantized position decode and GPU scene -> TLAS public instance records.
de_engine_shader(rt_scene_instances rt/scene_instances.slang)
# Vulkan/DXR use the same opacity helper in RayQuery candidate loops. Metal's explicit IFT
# batch adapter is embedded by render/CMakeLists from the generated shared opacity MSL.
de_engine_shader(rt_trace rt/trace.slang)
# DENG-1402: indirect args that bound the RT shadow-ray light loops by the live light count.
de_engine_shader(rt_light_args rt/light_args.slang)

de_engine_shader(rt_shadows rt/rt_shadows.slang)

de_engine_shader(restir_di_initial rt/restir_di_initial.slang)
de_engine_shader(restir_di_temporal rt/restir_di_temporal.slang)
de_engine_shader(restir_di_spatial rt/restir_di_spatial.slang)
de_engine_shader(restir_di_shade rt/restir_di_shade.slang)

# DENG-47: ray generation, temporary spatial filter and portable AO publication.
de_engine_shader(rtao rt/rtao.slang)

de_engine_shader(rt_reflections rt/rt_reflections.slang)

de_engine_shader(ddgi_trace rt/ddgi_trace.slang)
de_engine_shader(ddgi_update rt/ddgi_update.slang)
de_engine_shader(ddgi_relocate rt/ddgi_relocate.slang)

de_engine_shader(rt_refraction rt/rt_refraction.slang)

# Native RT stages use DXIL/SPIR-V. Metal uses its explicit R2 callable-table wrapper.
if(NOT APPLE)
    de_engine_shader(pt_pipeline pathtracer/pt_raygen.slang)
endif()
de_engine_shader(pt_environment pathtracer/pt_env.slang)

# S17 shared deterministic denoiser blocks.
de_engine_shader(denoise_reproject denoise/reproject.slang)
de_engine_shader(denoise_temporal denoise/temporal.slang)
de_engine_shader(denoise_variance denoise/variance.slang)
de_engine_shader(denoise_atrous denoise/atrous.slang)

# Shared-block shadow/AO policies (no temporal or wavelet kernel fork).
de_engine_shader(denoise_shadow_prefilter denoise/shadow_prefilter.slang)
de_engine_shader(denoise_shadow_publish denoise/shadow_temporal.slang)

# S17 radiance policies; shared temporal and a-trous remain single implementations.
de_engine_shader(denoise_reblur_diffuse denoise/reblur_diffuse.slang)
de_engine_shader(denoise_reblur_specular denoise/reblur_specular.slang)
de_engine_shader(pt_final_denoise pathtracer/pt_final_denoise.slang)

de_engine_shader(skin skin/skin.slang)
de_engine_shader(pixel_upscale pixel/pixel_upscale.slang)

# DENG-262: text shaders shared by retained UI.
de_engine_shader(text_msdf text/msdf.slang)
de_engine_shader(text_upload text/atlas_upload.slang)
de_engine_shader(pixel_palette pixel/palette_dither.slang)
# DENG-317 bindless retained UI (rounded rect/image/MSDF and bitmap text).
de_engine_shader(ui ui/ui.slang)

# DENG-985: 2D sprite/UI materials (src/render/sprite/material_2d.c).
de_engine_shader(sprite2d sprite2d/sprite2d.slang)

# DENG-322 world-space retained UI reuses the screen UI and shared lighting modules.
de_engine_shader(ui_world ui/ui_world.slang)

# DENG-703: asset-free startup brand reveal, embedded for standalone Shipping games too.
de_engine_shader(startup_splash startup/splash.slang)
de_engine_shader(post_tonemap post/tonemap_pass.slang)
de_engine_shader(post_taa post/taa.slang)
# DENG-1113: opt-in FXAA without a temporal upscaler (src/render/post/fxaa.c).
de_engine_shader(post_fxaa post/fxaa.slang)
# DENG-1118: opt-in SMAA 1x (src/render/post/smaa.c), three compute entry points.
de_engine_shader(post_smaa post/smaa.slang)
# DENG-206: the physical sky (src/world/sky/sky_luts.c).
de_engine_shader(sky_transmittance  sky/transmittance_lut.slang)
de_engine_shader(sky_multiscatter   sky/multiscatter_lut.slang)
de_engine_shader(sky_skyview        sky/skyview_lut.slang)
de_engine_shader(sky_render         sky/sky_render.slang)
# DENG-840: the aerial perspective (src/world/sky/sky_luts.c).
de_engine_shader(sky_aerial         sky/aerial_perspective.slang)
# DENG-838: the sky as the IBL environment (src/world/sky/sky_ibl.c).
de_engine_shader(sky_ibl            sky/sky_ibl.slang)
# DENG-207: froxel volumetric fog (src/render/passes/fog/fog.c).
de_engine_shader(fog_inject_media   volumetrics/froxel_inject_media.slang)
de_engine_shader(fog_inject_light   volumetrics/froxel_inject_light.slang)
de_engine_shader(fog_integrate      volumetrics/froxel_integrate.slang)
de_engine_shader(fog_apply          volumetrics/fog_apply.slang)
# DENG-208: volumetric clouds (src/world/sky/clouds.c).
de_engine_shader(clouds_noise       volumetrics/clouds_noise_gen.slang)
de_engine_shader(clouds_shadow      volumetrics/clouds_shadow.slang)
de_engine_shader(clouds_march       volumetrics/clouds_march.slang)
de_engine_shader(clouds_reconstruct volumetrics/clouds_reconstruct.slang)
de_engine_shader(clouds_composite   volumetrics/clouds_composite.slang)
