# src/host: module `host` (target de_host), layer host. SPEC §10: the app host (engine
# create/destroy, game.toml, de_host_run, main loop, game attachment).
# Shared file (S06, append-only): later tasks add their sources with target_sources() below, one
# block per task. Do not reorder or rewrite another task's lines.
de_add_module(
    NAME host
    LAYER host
    SOURCES
        engine_internal.h
        host_internal.h
        engine.c
        game_toml.c
        host_run.c
        loop.c
        game_module.c
        startup_trace.c
        startup_trace.h
    DEPS
        core platform task reflect ecs asset anim input text sky terrain foliage water decal streaming spline
        tilemap crash mods save
    OPTIONAL_DEPS gpu gpu_d3d12 gpu_vulkan gpu_metal render physics audio net ui vfx nav video steam
)

# DENG-90: game.toml is read with the vendored tomlc17, through core's entry point
# (core/de_toml_internal.h; never toml_set_option). Recorded in DE_MODULE_LIBS too, so the
# aggregate `dengine` links it.
target_link_libraries(de_host PRIVATE de_tp_tomlc17)
set_property(TARGET de_host APPEND PROPERTY DE_MODULE_LIBS de_tp_tomlc17)

# DENG-92: game attachment (game_module.c is in the list above), the `dengine` host executable
# and de_add_game() (cmake/DeAddGame.cmake).
target_sources(de_host PRIVATE game_module.h)

# The `dengine` executable loads a game library (`dengine --game <lib>`). The target is
# `dengine_exe` because `dengine` is the aggregate engine library; the file is `dengine`.
# Shipping has no development host: each game is its own static executable (de_add_game).
if(NOT DE_IS_SHIPPING)
    add_executable(dengine_exe exe/dengine_main.c)
    target_link_libraries(dengine_exe PRIVATE de_build_flags)
    set_target_properties(dengine_exe PROPERTIES OUTPUT_NAME dengine FOLDER "dengine/host")
    if(DE_BUILD_SHARED)
        # The game library links the same shared dengine; nothing to export from here.
        target_link_libraries(dengine_exe PRIVATE dengine)
        if(WIN32)
            add_custom_command(TARGET dengine_exe POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                        "$<TARGET_RUNTIME_DLLS:dengine_exe>" "$<TARGET_FILE_DIR:dengine_exe>"
                COMMAND_EXPAND_LISTS)
        endif()
    elseif(WIN32)
        # A Windows game DLL cannot bind to a static engine: de_add_game() builds static
        # executables here (DE_GAME_DYLIB is FALSE), and this host loads only libraries that
        # need nothing from the engine.
        target_link_libraries(dengine_exe PRIVATE dengine)
    else()
        # Every engine object, exported, so a game library can call any DE_API function: the
        # library leaves them undefined and binds them here when it is loaded.
        target_link_libraries(dengine_exe PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,dengine>")
        set_target_properties(dengine_exe PROPERTIES ENABLE_EXPORTS ON)
        if(APPLE)
            target_link_options(dengine_exe PRIVATE "LINKER:-export_dynamic")
        endif()
    endif()
endif()

include(DeAddGame)
include(DeDebugVisualizers)

# DENG-91: the main loop's timing core (fixed/variable steps, catch-up, alpha) and the loop's
# internal types; loop.c itself is in the list above.
target_sources(de_host PRIVATE timing.h timing.c loop_internal.h)

# DENG-95: headless mode (headless.c: the engine check and the SIGINT/SIGTERM or console Ctrl
# stop handlers around the main loop).
target_sources(de_host PRIVATE headless.c)

# DENG-95 / DENG-143: the host-side asset switch. DE_HAS_ASSETS is 1: the engine creates the asset
# system (de_engine.assets) and the loop updates it (engine.c, loop.c). Global, so examples/ and
# tests/ can read it; passed to the host's C code. The asset stubs of S06 (asset_stubs.c and the
# de_asset_stubs target) are gone.
set(DE_HAS_ASSETS 1 CACHE INTERNAL "The host creates de_engine.assets")
target_compile_definitions(de_host PRIVATE DE_HAS_ASSETS=${DE_HAS_ASSETS})

# DENG-93: game library hot reload (watch, copy, swap, ECS type sync) on DENG-91's frame-end hook.
target_sources(de_host PRIVATE hot_reload.h hot_reload.c)

# DENG-96: crash reporting (de_crash_install, the crash bundle of src/services/crash) and the
# `quit` console command, wired into engine create and de_host_run (host_crash.c).
target_sources(de_host PRIVATE host_crash.h host_crash.c)

# DENG-213: in PACKED mode (Shipping) engine create mounts every game:/*.dpak (host_packs.c);
# DENG-789: so does Release, which has no cooker.
target_sources(de_host PRIVATE host_packs.h host_packs.c)

# DENG-1000: the drawable, window and safe-area log line (startup, resize, safe-area change).
target_sources(de_host PRIVATE window_log.h window_log.c)

# DENG-285: the D3D12 Agility SDK runtime (D3D12Core.dll, d3d12SDKLayers.dll) goes into D3D12/
# next to the host executable, which exports D3D12SDKVersion / D3D12SDKPath (exe/dengine_main.c).
# A no-op without the D3D12 backend (third_party/d3d12_agility/CMakeLists.txt).
if(TARGET dengine_exe)
    de_d3d12_agility_deploy(dengine_exe)
endif()

# DENG-623 (DENG-622): the Dev-only editor service for DIDE engine sessions (editor/*.c), on the
# vendored editor IPC (third_party/dide_protocol). Never in Shipping.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    target_sources(de_host PRIVATE
        editor/editor_internal.h
        editor/editor.c
        editor/editor_ipc.c
        editor/editor_ipc.h
        editor/editor_session.c
        editor/editor_host_info.c # DENG-1226: session.hostInfo (DIDE protocol 1.40)
        editor/editor_value.c
        editor/editor_reflect.c
        editor/editor_world.c
        editor/editor_edit.c
        editor/editor_scene.c
        editor/editor_prefab_source.c
        editor/editor_assets.c
        editor/editor_logs.c
        editor/editor_views.c
        editor/editor_gizmo.c
        editor/editor_gizmo.h
        editor/editor_debugdraw.c
        editor/editor_extra.c
        editor/editor_input.c
        editor/editor_spline.c
        editor/editor_stream.c # DENG-831: world.streaming (DIDE protocol 1.26)
        editor/editor_audio.c # DENG-1222: audio.preview (DIDE protocol 1.39)
        editor/editor_audio_mixer.c # DENG-1223: audio.mixer (DIDE protocol 1.39)
        editor/editor_audio_spatial.c) # DENG-1224: audio.spatial (DIDE protocol 1.39)
    target_link_libraries(de_host PRIVATE de_tp_dide_protocol)
    set_property(TARGET de_host APPEND PROPERTY DE_MODULE_LIBS de_tp_dide_protocol)
    target_compile_definitions(de_host PRIVATE DE_HAS_EDITOR_SERVICE=1)
    # Views (DENG-631): the service's own D3D12 device shares textures with the IDE.
    if(WIN32 AND TARGET de_gpu_d3d12)
        target_link_libraries(de_host PRIVATE de_tp_d3d12_agility d3d12 dxgi)
    endif()
else()
    target_compile_definitions(de_host PRIVATE DE_HAS_EDITOR_SERVICE=0)
endif()

# DENG-691: bounded per-mesh editor inspection; no service or format dependency in Shipping.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_RENDER)
    target_sources(de_host PRIVATE editor/editor_model_inspection.c editor/editor_model_inspection.h)
endif()

# DENG-695: isolated GPU model preview and bounded caller-owned PNG encoding.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_RENDER)
    target_sources(de_host PRIVATE editor/editor_preview.c editor/editor_preview_image.c
        editor/editor_preview_image.h)
endif()

# DENG-696: real detached importer comparisons, including decoded cooked BC texture pixels.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_RENDER)
    target_sources(de_host PRIVATE editor/editor_settings.c editor/editor_settings_value.c
        editor/editor_settings_value.h editor/editor_settings_image.c editor/editor_settings_image.h)
    target_link_libraries(de_host PRIVATE de_tp_bcdec)
    set_property(TARGET de_host APPEND PROPERTY DE_MODULE_LIBS de_tp_bcdec)
endif()

# DENG-698: bounded transformed-box and cooked-bind diagnostic projection/compositing.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_RENDER)
    target_sources(de_host PRIVATE editor/editor_model_frames.c editor/editor_model_frames.h)
endif()

# DENG-699: fixed, bounded material-preview primitives use the ordinary mesh cooker.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_RENDER AND DE_BUILD_TOOLS)
    target_sources(de_host PRIVATE
        "$<$<CONFIG:Debug,Dev>:${CMAKE_CURRENT_SOURCE_DIR}/editor/editor_preview_material.c>"
        editor/editor_preview_material.h)
    target_include_directories(de_host PRIVATE "${DE_ROOT_DIR}/tools")
endif()

# DENG-776: water.info/surface/flowMap/probes/showProbes (DIDE protocol 1.13, world.water). DeWater
# is a render component, so the service is in render builds only.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_RENDER)
    target_sources(de_host PRIVATE editor/editor_water.c)
endif()

# DENG-580: terrain.info/sample/exportHeightmap and the terrain.* edit ops (DIDE protocol 1.11,
# world.terrain). DeTerrain is a render component. png16 uses stb_image (linked with render below);
# exr heightmaps use tinyexr in Debug and Dev only, as the path tracer export does.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_RENDER)
    target_sources(de_host PRIVATE editor/editor_terrain.c)
    # DENG-581: foliage.info/instances/type and the foliage.* edit ops (protocol 1.22,
    # world.foliage). DeFoliage is a render component too.
    target_sources(de_host PRIVATE editor/editor_foliage.c)
    target_link_libraries(de_host PRIVATE "$<$<CONFIG:Debug,Dev>:de_tp_tinyexr>")
    set_property(TARGET de_host APPEND PROPERTY DE_MODULE_LIBS "$<$<CONFIG:Debug,Dev>:de_tp_tinyexr>")
endif()

# DENG-821: physics.loadAsset and the mouse spring physics.drag.* (DIDE protocol 1.23,
# physics.authoring, physics.mouseSpring), in physics builds only.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_PHYSICS)
    target_sources(de_host PRIVATE editor/editor_physics.c)
endif()

# DENG-582: world.nav (DIDE protocol 1.25): nav.* methods, the topic nav.bake, in nav builds only.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_NAV)
    target_sources(de_host PRIVATE editor/editor_nav.c)
endif()

# DENG-778: ui.layout (DIDE protocol 1.14, ui.editor) reads the UI module's layout preview.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_UI)
    target_sources(de_host PRIVATE editor/editor_ui.c)
endif()

# DENG-701: fatal notifications never reuse the blocking main-thread transport.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    target_sources(de_host PRIVATE editor/editor_crash.c editor/editor_crash.h)
endif()

# DENG-703: common engine/game startup splash, with a headless/no-render no-op.
target_sources(de_host PRIVATE splash.c splash.h)

# DENG-703: decode the fixed embedded brand atlas once, using the existing pinned decoder.
if(DE_HAS_RENDER)
    target_link_libraries(de_host PRIVATE de_tp_stb)
    set_property(TARGET de_host APPEND PROPERTY DE_MODULE_LIBS de_tp_stb)
    de_embed_file(de_host STATIC INPUT "${CMAKE_CURRENT_SOURCE_DIR}/branding/brand-atlas.png"
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/splash_atlas.h" SYMBOL de__splash_atlas_png)
endif()

# DENG-709: read-only cooked skeleton sampling; no renderer or preview world required.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    target_sources(de_host PRIVATE editor/editor_animation.c
        editor/editor_animation_pose.c editor/editor_animation_pose.h)
endif()

# DENG-769: the material graph over the editor IPC (materialGraph.*, capability
# assets.materialGraph; DIDE-R161). Debug and Dev with the cooker and Slang only: there the host
# links de_cooker (tools/check_layers/layers.toml: host -> cook/importers) and the handlers serve
# Slang imports from the engine shader root (DE_ENGINE_SHADER_ROOT overrides it, as in render).
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND TARGET de_tp_slang)
    set(_de_host_mg "$<AND:$<CONFIG:Debug,Dev>,$<TARGET_EXISTS:de_cooker>>")
    target_sources(de_host PRIVATE editor/editor_material_graph.c)
    target_compile_definitions(de_host PRIVATE
        "$<${_de_host_mg}:DE_ED_MATERIAL_GRAPH=1>"
        "DE_ED_ENGINE_SHADER_ROOT=\"${DE_ROOT_DIR}/shaders\"")
    target_link_libraries(de_host PRIVATE "$<${_de_host_mg}:de_cooker>")
    set_property(TARGET de_host APPEND PROPERTY DE_MODULE_LIBS "$<${_de_host_mg}:de_cooker>")
    target_include_directories(de_host PRIVATE "${DE_ROOT_DIR}/tools")
endif()
