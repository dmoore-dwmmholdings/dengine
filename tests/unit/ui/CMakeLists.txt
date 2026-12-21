if(TARGET de_ui)
 de_add_test(NAME ui_layout SOURCES test_flex.c test_flex_wrap.c test_grid.c test_anchor_popup.c test_ui_scale.c test_layout_tree.c test_stylesheet.c test_style_resolve.c test_tween.c test_widgets_basic.c test_pointer.c test_text_input.c test_virtual_list.c test_scroll_view.c test_dropdown_tabs_tooltip.c test_layout_preview.c test_theme_preview.c test_stylesheet_errors.c test_text_metrics.c test_text_valign.c test_rtl.c test_data_grid_wrap.c LIBS de_ui de_platform de_ecs de_reflect de_tp_tomlc17)
 if(TARGET test_ui_layout)
  target_include_directories(test_ui_layout PRIVATE "${DE_ROOT_DIR}/src")
 endif()
endif()

if(TARGET test_ui_layout AND DE_BUILD_TOOLS)
 target_link_libraries(test_ui_layout PRIVATE de_cooker de_pack_lib de_tp_stb de_tp_harfbuzz)
 file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/text-packed-tmp")
 target_compile_definitions(test_ui_layout PRIVATE
  "DE_TEXT_PACK_TMP=\"${CMAKE_CURRENT_BINARY_DIR}/text-packed-tmp\"")
 target_include_directories(test_ui_layout PRIVATE "${DE_ROOT_DIR}/tools")
 target_compile_definitions(test_ui_layout PRIVATE DE_UI_TEST_FONTS=1 "DE_FONT_DATA=\"${DE_ROOT_DIR}/tests/data/fonts/latin\"")
endif()

if(TARGET test_ui_layout AND DE_BUILD_TOOLS AND DE_HAS_RENDER)
 target_compile_definitions(test_ui_layout PRIVATE "DE_UI_ASSET_ROOT=\"${DE_ROOT_DIR}\"")
endif()

# Strict 1 ms theme-switch budget: Release/Shipping only (optimised, unloaded), label bench, not in default ctest.
if(TARGET de_ui)
 de_add_test(NAME ui_style_strict SOURCES test_style_theme_strict.c LIBS de_ui de_platform de_ecs de_reflect de_tp_tomlc17 de_test_support
  LABELS bench ui CONFIGURATIONS Release Shipping)
 if(TARGET test_ui_style_strict)
  target_include_directories(test_ui_style_strict PRIVATE "${DE_ROOT_DIR}/src")
 endif()
endif()

# DENG-1406 steady-frame style resolve bench: opt-in, label bench.
if(TARGET de_ui)
 de_add_test(NAME ui_style_resolve_bench SOURCES test_style_resolve_bench.c LIBS de_ui de_platform de_ecs de_reflect de_tp_tomlc17 de_test_support
  LABELS bench ui CONFIGURATIONS Dev Release Shipping)
 if(TARGET test_ui_style_resolve_bench)
  target_include_directories(test_ui_style_resolve_bench PRIVATE "${DE_ROOT_DIR}/src")
 endif()
endif()

# DENG-317 real retained commands, ownership and allocation/performance checks.
if(TARGET de_ui)
 de_add_test(NAME ui_draw SOURCES test_draw_list.c LIBS de_ui de_platform de_ecs de_reflect de_test_support LABELS unit ui)
 target_include_directories(test_ui_draw PRIVATE "${DE_ROOT_DIR}/src")
endif()
if(TARGET test_ui_draw AND TARGET de_gpu_metal)
 target_link_libraries(test_ui_draw PRIVATE de_gpu_metal "-framework Metal" "-framework Foundation")
endif()
if(TARGET test_ui_draw AND DE_BUILD_TOOLS AND DE_HAS_RENDER)
 target_compile_definitions(test_ui_draw PRIVATE "DE_UI_DRAW_ASSET_ROOT=\"${DE_ROOT_DIR}\"")
 # DENG-905: the iOS bundle copy (DENG-899) of what the asset manifests below read.
 set_property(TARGET test_ui_draw PROPERTY DE_IOS_TEST_ROOT_PATHS
  tests/unit/ui/assets.toml tests/golden/ui tests/data/fonts/latin)
endif()

# DENG-322 real world-root layout/ray routing and integer internal UI geometry.
if(TARGET de_ui)
 de_add_test(NAME ui_world_pixel SOURCES test_world_panel.c test_pixel_ui.c test_editor_pick.c
  LIBS de_ui de_platform de_ecs de_reflect LABELS ui)
 target_include_directories(test_ui_world_pixel PRIVATE "${DE_ROOT_DIR}/src")
 if(TARGET de_gpu_metal)
  target_link_libraries(test_ui_world_pixel PRIVATE de_gpu_metal "-framework Metal" "-framework Foundation")
 endif()
endif()

# DENG-320 resolved actions, spatial graph and actual S21 .deir menu replay.
if(TARGET de_ui)
 de_add_test(NAME ui_focus SOURCES test_focus.c test_spatial_nav.c test_menu_replay.c test_focus_offscreen.c test_game_focus.c LIBS de_ui de_input de_platform de_ecs de_reflect de_test_support LABELS ui)
 target_include_directories(test_ui_focus PRIVATE "${DE_ROOT_DIR}/src" "${DE_ROOT_DIR}/tests/unit/input")
 file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/menu_replay")
 target_compile_definitions(test_ui_focus PRIVATE "DE_UI_REPLAY_DIR=\"${CMAKE_CURRENT_BINARY_DIR}/menu_replay\"")
endif()

# DENG-1327 accessibility tree; on macOS the NSAccessibility query runs on a plain NSView, so it
# needs no window server and runs in headless ctest.
if(TARGET de_ui)
 de_add_test(NAME ui_a11y SOURCES test_a11y.c LIBS de_ui de_input de_platform de_ecs de_reflect de_test_support LABELS ui)
 target_include_directories(test_ui_a11y PRIVATE "${DE_ROOT_DIR}/src" "${DE_ROOT_DIR}/tests/unit/input")
 if(APPLE AND NOT DE_HEADLESS AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
  target_sources(test_ui_a11y PRIVATE a11y_cocoa.m)
  set_source_files_properties(a11y_cocoa.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
  target_link_libraries(test_ui_a11y PRIVATE "$<LINK_LIBRARY:FRAMEWORK,AppKit>")
 endif()
endif()

# DENG-321 reflection paths, generic CHANGED writeback and idle HUD costs.
if(TARGET de_ui)
 de_add_test(NAME ui_binding SOURCES test_binding.c LIBS de_ui de_platform de_ecs de_reflect de_test_support de_tp_tomlc17 LABELS ui)
 target_include_directories(test_ui_binding PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-1398 record hash tombstone cleanup.
if(TARGET de_ui)
 de_add_test(NAME ui_record_hash SOURCES test_record_hash.c LIBS de_ui de_platform de_ecs de_reflect de_test_support de_tp_tomlc17 LABELS unit ui)
 target_include_directories(test_ui_record_hash PRIVATE "${DE_ROOT_DIR}/src")
endif()

if(TARGET test_ui_focus)
 target_sources(test_ui_focus PRIVATE test_terminal.c "${DE_ROOT_DIR}/examples/terminal_demo/session.c")
 if(WIN32)
  target_compile_definitions(test_ui_focus PRIVATE _CRT_SECURE_NO_WARNINGS)
 endif()
endif()

# Cook fixture packs in test executables; runtime libraries stay cooker-free.
if(DE_BUILD_TOOLS)
 foreach(target test_ui_draw test_ui_binding)
  if(TARGET ${target})
   target_link_libraries(${target} PRIVATE de_cooker de_pack_lib)
   target_include_directories(${target} PRIVATE "${DE_ROOT_DIR}/tools")
   file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${target}-packed")
   target_compile_definitions(${target} PRIVATE DE_UI_TEST_PACKED_ASSETS=1
    "DE_TEXT_PACK_TMP=\"${CMAKE_CURRENT_BINARY_DIR}/${target}-packed\"")
  endif()
 endforeach()
endif()

# DENG-656: generated world-panel widgets require real draw/readback evidence.
# The executable skips before GPU creation unless a backend is explicitly requested.
if(TARGET de_ui AND DE_HAS_RENDER)
 de_add_test(NAME ui_popup_native SOURCES test_generated_popup_native.c
  LIBS de_ui de_platform de_ecs de_reflect LABELS ui gpu TIMEOUT 300)
 target_include_directories(test_ui_popup_native PRIVATE "${DE_ROOT_DIR}/src")
 if(TARGET de_gpu_metal)
  target_link_libraries(test_ui_popup_native PRIVATE de_gpu_metal "-framework Metal" "-framework Foundation")
 endif()
 if(TARGET de_gpu_vulkan)
  target_link_libraries(test_ui_popup_native PRIVATE de_gpu_vulkan)
 endif()
 if(TARGET de_gpu_d3d12)
  target_link_libraries(test_ui_popup_native PRIVATE de_gpu_d3d12 de_tp_d3d12_agility version)
  de_d3d12_agility_deploy(test_ui_popup_native)
  if(DE_D3D12_WARP_DLL)
   de_d3d12_warp_deploy(test_ui_popup_native)
  endif()
 endif()
endif()

# DENG-1304: the 2D stage below or above the retained UI, by real pixels (Metal; skips elsewhere).
if(TARGET de_ui AND DE_HAS_RENDER)
 de_add_test(NAME ui_layer_order SOURCES test_layer_order_native.c
  LIBS de_ui de_platform de_ecs de_reflect de_test_support LABELS ui gpu render TIMEOUT 300)
 target_include_directories(test_ui_layer_order PRIVATE "${DE_ROOT_DIR}/src")
 if(TARGET de_gpu_metal)
  target_link_libraries(test_ui_layer_order PRIVATE de_gpu_metal "-framework Metal" "-framework Foundation")
 endif()
endif()

# DENG-657: replay the real cold-frame watchdog condition without a renderer or GPU.
de_add_test(NAME ui_golden_wait SOURCES test_golden_glyph_wait.c LIBS de_core LABELS unit ui)

# DENG-732: exercise the actual fuzz callback's per-input ownership without a GPU.
if(TARGET de_ui)
de_add_test(NAME ui_stylesheet_fuzz_ownership
 SOURCES test_stylesheet_fuzz_ownership.c "${DE_ROOT_DIR}/tests/fuzz/ui/fuzz_stylesheet.c"
 LIBS de_ui de_tp_tomlc17 LABELS unit ui)
if(TARGET test_ui_stylesheet_fuzz_ownership)
 target_include_directories(test_ui_stylesheet_fuzz_ownership PRIVATE
  "${DE_ROOT_DIR}/src" "${DE_ROOT_DIR}/tests/fuzz")
endif()
endif()

# DENG-931 colour conversions (exhaustive 8-bit round trips) and the colour picker under
# synthetic mouse, touch and pen input. Headless.
if(TARGET de_ui)
 de_add_test(NAME ui_color SOURCES test_color.c LIBS de_ui de_input de_platform de_ecs de_reflect LABELS unit ui)
 if(TARGET test_ui_color)
  target_include_directories(test_ui_color PRIVATE "${DE_ROOT_DIR}/src" "${DE_ROOT_DIR}/tests/unit/input")
 endif()
endif()

# DENG-934 form validation, context menu, modal sheet, autocomplete and the IME composition
# guard under synthetic keyboard, mouse and touch input. Headless.
if(TARGET de_ui)
 de_add_test(NAME ui_forms SOURCES test_forms.c LIBS de_ui de_input de_platform de_ecs de_reflect de_tp_tomlc17 LABELS unit ui)
 if(TARGET test_ui_forms)
  target_include_directories(test_ui_forms PRIVATE "${DE_ROOT_DIR}/src" "${DE_ROOT_DIR}/tests/unit/input")
 endif()
endif()

# DENG-933 virtualized data grid (PFL-R86.AC1) under synthetic mouse, touch and keyboard input.
# Headless. The frame-time bench is opt-in: label bench, Release/Shipping only.
if(TARGET de_ui)
 de_add_test(NAME ui_data_grid SOURCES test_data_grid.c LIBS de_ui de_input de_platform de_ecs de_reflect de_tp_tomlc17 LABELS unit ui)
 if(TARGET test_ui_data_grid)
  target_include_directories(test_ui_data_grid PRIVATE "${DE_ROOT_DIR}/src" "${DE_ROOT_DIR}/tests/unit/input")
 endif()
 de_add_test(NAME ui_data_grid_bench SOURCES test_data_grid_bench.c LIBS de_ui de_platform de_ecs de_reflect
  LABELS bench ui CONFIGURATIONS Release Shipping)
 if(TARGET test_ui_data_grid_bench)
  target_include_directories(test_ui_data_grid_bench PRIVATE "${DE_ROOT_DIR}/src")
 endif()
endif()

# DENG-932 node-graph canvas (PFL-R86, PFL-R85.AC1) under synthetic mouse, touch, pen and keyboard
# input. Headless. The draw and hit-test bench is opt-in: label bench, Release/Shipping only.
if(TARGET de_ui)
 de_add_test(NAME ui_node_graph SOURCES test_node_graph.c LIBS de_ui de_input de_platform de_ecs de_reflect de_tp_tomlc17 LABELS unit ui)
 if(TARGET test_ui_node_graph)
  target_include_directories(test_ui_node_graph PRIVATE "${DE_ROOT_DIR}/src" "${DE_ROOT_DIR}/tests/unit/input")
 endif()
 de_add_test(NAME ui_node_graph_bench SOURCES test_node_graph_bench.c LIBS de_ui de_platform de_ecs de_reflect
  LABELS bench ui CONFIGURATIONS Release Shipping)
 if(TARGET test_ui_node_graph_bench)
  target_include_directories(test_ui_node_graph_bench PRIVATE "${DE_ROOT_DIR}/src")
 endif()
endif()

# DENG-1002: the IME event tracker and log ring of examples/ime_test (pure C, no engine libraries).
if(EXISTS "${DE_ROOT_DIR}/examples/ime_test/ime_log.c")
 de_add_test(NAME ui_ime_log SOURCES test_ime_log.c "${DE_ROOT_DIR}/examples/ime_test/ime_log.c" LABELS unit ui)
endif()

# DENG-1153 floating panel: drag, clamp, docking, collapse, keyboard and restore. Headless.
if(TARGET de_ui)
 de_add_test(NAME ui_floating_panel SOURCES test_floating_panel.c LIBS de_ui de_input de_platform de_ecs de_reflect LABELS unit ui)
 if(TARGET test_ui_floating_panel)
  target_include_directories(test_ui_floating_panel PRIVATE "${DE_ROOT_DIR}/src" "${DE_ROOT_DIR}/tests/unit/input")
 endif()
endif()

# DENG-1393: de_ui destroy and attach from inside a running (exclusive) system.
if(TARGET de_ui)
 de_add_test(NAME ui_handover SOURCES test_screen_handover.c LIBS de_ui de_platform de_ecs de_reflect LABELS unit ui)
 if(TARGET test_ui_handover)
  target_include_directories(test_ui_handover PRIVATE "${DE_ROOT_DIR}/src")
 endif()
endif()
