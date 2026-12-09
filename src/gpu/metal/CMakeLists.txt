# src/gpu/metal: module `gpu/metal` (target de_gpu_metal), layer content. SPEC §12.1, §3.3.
# The Metal 3 RHI backend (DENG-287: device, queues, caps, heaps, resources, bindless; DENG-288:
# command buffers, sync, swapchain, residency). Objective-C with ARC stays in the .m files;
# mtl_internal.h is plain C. de_gpu's backend table names de__gpu_metal_vtable (DE_HAS_GPU_METAL).
if(NOT APPLE)
    return()
endif()

set(_de_mtl_objc_sources
    mtl_device.m
    mtl_caps.m
    mtl_memory.m
    mtl_resources.m
    mtl_bindless.m
    mtl_cmd.m
    mtl_barriers.m
    mtl_sync.m
    mtl_swapchain.m
    mtl_residency.m
    # DENG-325: pipelines, draws, indirect-count draws (ICBs), the binary archive
    mtl_rt_pipeline.m
        mtl_pipeline.m
    mtl_draw.m
    mtl_icb.m
    mtl_binary_archive.m
    # DENG-326: timestamps, debug groups, labels, capture
    mtl_query.m
    mtl_debug.m
    # DENG-328: command-buffer errors, encoder status, breadcrumbs
    mtl_errors.m
    mtl_accel.m
    mtl_intersection.m
    # DENG-1281: MetalFX temporal scaler
    mtl_metalfx.m
)
# DENG-1358: the iOS simulator SDK has no MetalFX (mtl_metalfx.m compiles a stub there), so the
# weak link is left out; device iOS and macOS keep it.
string(TOLOWER "${CMAKE_OSX_SYSROOT}" _de_mtl_sysroot)
set(_de_mtl_metalfx_lib "-weak_framework MetalFX")
if(_de_mtl_sysroot MATCHES "iphonesimulator")
    set(_de_mtl_metalfx_lib "")
endif()
de_add_module(
    NAME gpu_metal
    LAYER content
    SOURCES
        mtl_internal.h
        ${_de_mtl_objc_sources}
    DEPS gpu
    LIBS "-framework Metal" "-framework QuartzCore" "-framework Foundation" ${_de_mtl_metalfx_lib}
    OPTIONAL_OPTION DE_GPU_METAL
)
set_source_files_properties(${_de_mtl_objc_sources} PROPERTIES COMPILE_OPTIONS "-fobjc-arc")

if(NOT TARGET de_gpu_metal)
    return()
endif()

# DENG-43: reproducible native translation source (bootstrap, independent of the cooker).
set(_de_mtl_accel_source "${DE_ROOT_DIR}/shaders/rhi/accel_instances_metal.metal")
set(_de_mtl_accel_header "${CMAKE_CURRENT_BINARY_DIR}/mtl_accel_shader.h")
add_custom_command(OUTPUT "${_de_mtl_accel_header}"
    COMMAND "${CMAKE_COMMAND}" "-DSOURCE=${_de_mtl_accel_source}"
        "-DOUT=${_de_mtl_accel_header}" -P "${CMAKE_CURRENT_SOURCE_DIR}/embed_accel.cmake"
    DEPENDS "${_de_mtl_accel_source}" "${CMAKE_CURRENT_SOURCE_DIR}/embed_accel.cmake"
    VERBATIM)
target_sources(de_gpu_metal PRIVATE "${_de_mtl_accel_header}")
target_include_directories(de_gpu_metal PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

set_source_files_properties(mtl_rt_pipeline.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
