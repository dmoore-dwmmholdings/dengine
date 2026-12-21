# tests/unit/host: unit tests of module `host` (de_host, SPEC §10). Shared file (S06,
# append-only): later S06 tasks add their own de_add_test() blocks below, one block per task.
#
# The tests include the internal headers "host/host_internal.h" and "host/engine_internal.h"
# (src/ is an include root). DE_HOST_TEST_DATA_DIR holds the game.toml fixtures (data/), which
# the tests mount as game:/; DE_HOST_TEST_TMP_DIR (build tree) holds user:/ and cache:/, so no
# test writes into the real user profile.

# DENG-90: engine create/destroy, de_host_run, game.toml. Every test runs headless, except
# engine_window (label `window`), which checks that a zeroed desc opens a window and skips
# without a video driver.
de_add_test(NAME engine SOURCES test_engine.c LIBS de_host TIMEOUT 300)
de_add_test(NAME engine_offscreen SOURCES test_engine_offscreen.c LIBS de_host TIMEOUT 300)
de_add_test(NAME game_toml SOURCES test_game_toml.c LIBS de_host)
de_add_test(NAME window_log SOURCES test_window_log.c LIBS de_host de_test_support)
if(TARGET test_window_log)
    target_include_directories(test_window_log PRIVATE "${DE_ROOT_DIR}/src")
endif()
de_add_test(NAME engine_window SOURCES test_engine_window.c LIBS de_host de_test_support LABELS unit window)
foreach(_de_host_test test_engine test_engine_offscreen test_game_toml test_engine_window)
    if(TARGET ${_de_host_test})
        target_include_directories(${_de_host_test} PRIVATE "${DE_ROOT_DIR}/src")
        target_compile_definitions(${_de_host_test} PRIVATE
            DE_HOST_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
            DE_HOST_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/${_de_host_test}_tmp")
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${_de_host_test}_tmp")
    endif()
endforeach()
if(TARGET test_engine_offscreen AND TARGET de_tp_sdl3)
    target_link_libraries(test_engine_offscreen PRIVATE de_tp_sdl3)
endif()
string(TOUPPER "${CMAKE_BUILD_TYPE}" _de_offscreen_build_type)
if(DE_HAS_RENDER AND DE_BUILD_TOOLS AND
   (DE_MULTI_CONFIG OR _de_offscreen_build_type MATCHES "^(DEBUG|DEV)$"))
    # Deliberately not registered as an automatic native test. The public-only fixture
    # requires --allow-native for real hardware; no window-capable SDL video driver is used.
    # It exercises Debug/Dev source cooking. Release/Shipping retain packed-only policy;
    # this fixture supplies no pre-cooked pack and cannot exercise those configurations.
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_executable(de_offscreen_capture offscreen_capture.c)
    target_link_libraries(de_offscreen_capture PRIVATE de_host de_build_flags)
    if(TARGET de_gpu_d3d12)
        # Native offscreen capture needs the same SDK exports/runtime as other D3D12 fixtures.
        if(COMMAND de_d3d12_agility_deploy)
            de_d3d12_agility_deploy(de_offscreen_capture)
        endif()
        if(DE_D3D12_WARP_DLL)
            de_d3d12_warp_deploy(de_offscreen_capture)
        endif()
    endif()
    set(_de_offscreen_data "${CMAKE_CURRENT_BINARY_DIR}/offscreen-data")
    file(MAKE_DIRECTORY "${_de_offscreen_data}/assets")
    configure_file(data/offscreen-assets.toml "${_de_offscreen_data}/offscreen-assets.toml" COPYONLY)
    configure_file(data/offscreen.toml "${_de_offscreen_data}/offscreen.toml" COPYONLY)
    # Reuse the original2x2 texture oracle byte-for-byte; do not weaken VFS path containment.
    configure_file("${DE_ROOT_DIR}/tests/unit/import/data/texture/checker.png"
        "${_de_offscreen_data}/assets/checker.png" COPYONLY)
    target_compile_definitions(de_offscreen_capture PRIVATE
        DE_OFFSCREEN_DATA_DIR="${_de_offscreen_data}")
    set_target_properties(de_offscreen_capture PROPERTIES OUTPUT_NAME de-offscreen-capture)
    set(_de_offscreen_test_configs)
    if(DE_MULTI_CONFIG)
        set(_de_offscreen_test_configs CONFIGURATIONS Debug Dev)
    endif()
    add_test(NAME offscreen_capture_null COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/check_offscreen_capture.py"
        "$<TARGET_FILE:de_offscreen_capture>" --backend null ${_de_offscreen_test_configs})
    set_tests_properties(offscreen_capture_null PROPERTIES LABELS "unit;host" TIMEOUT 180)
    if(UNIX)
        add_test(NAME offscreen_capture_cancel COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/check_offscreen_cancel.py" ${_de_offscreen_test_configs})
        set_tests_properties(offscreen_capture_cancel PROPERTIES LABELS "unit;host" TIMEOUT 30)
    endif()
    if(APPLE)
        add_executable(de_offscreen_observe offscreen_desktop_observer.m)
        target_link_libraries(de_offscreen_observe PRIVATE de_build_flags
            "-framework AppKit" "-framework CoreGraphics")
        set_source_files_properties(offscreen_desktop_observer.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set_target_properties(de_offscreen_observe PROPERTIES OUTPUT_NAME de-offscreen-observe)
    endif()
endif()

# DENG-92: game library loading. fixtures/ builds test_game with de_add_game() and the plain
# libraries of test_game_module.c (see fixtures/CMakeLists.txt). The host_game_* entries run
# the `dengine` executable (or, in the static form, test_game itself) through
# fixtures/check_run.cmake, which checks the exit code and the log; HOME and the other user
# directory variables point into the build tree, so no run writes into the real user profile.
add_subdirectory(fixtures)
de_add_test(NAME game_module SOURCES test_game_module.c LIBS de_host)
if(TARGET test_game_module)
    target_include_directories(test_game_module PRIVATE "${DE_ROOT_DIR}/src")
    target_compile_definitions(test_game_module PRIVATE
        DE_HOST_PLAIN_GAME_DIR="${DE_HOST_PLAIN_GAME_DIR}")
    add_dependencies(test_game_module
        test_game_standalone test_game_bad_version test_game_no_callback test_game_no_symbol)
endif()

if(DE_BUILD_TESTS)
    set(_de_hg_home "${CMAKE_CURRENT_BINARY_DIR}/host_game_home")
    file(MAKE_DIRECTORY "${_de_hg_home}")
    set(_de_hg_env
        "HOME=${_de_hg_home}" "XDG_DATA_HOME=${_de_hg_home}/data"
        "XDG_CACHE_HOME=${_de_hg_home}/cache" "APPDATA=${_de_hg_home}/appdata"
        "LOCALAPPDATA=${_de_hg_home}/localappdata")
    set(_de_hg_script "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/check_run.cmake")
    set(_de_hg_plain "${DE_HOST_PLAIN_GAME_DIR}/${CMAKE_SHARED_LIBRARY_PREFIX}test_game")
    set(_de_hg_suffix "${CMAKE_SHARED_LIBRARY_SUFFIX}")
    set(_de_hg_tests "")

    # The fixture game runs: its callbacks in order, one frame, exit 0. game.toml came from
    # de_add_game(GAME_TOML), found through game:/ = the game's directory.
    set(_de_hg_expect "test_game: calls init,register_types,register_systems,update,shutdown|Fixture Game exited normally")
    if(DE_GAME_DYLIB)
        if(TARGET dengine_exe)
            add_test(NAME host_game_run COMMAND "${CMAKE_COMMAND}"
                "-DCMD=$<TARGET_FILE:dengine_exe>|--headless|--game|$<TARGET_FILE:test_game>"
                -DEXPECT_EXIT=0
                "-DEXPECT=game 'test_game' attached from library|${_de_hg_expect}"
                ${DE_TEST_RUN_EMULATOR_ARG} -P "${_de_hg_script}")
            list(APPEND _de_hg_tests host_game_run)
        endif()
    else()
        # Static form (Shipping, or Windows without DE_BUILD_SHARED): one executable, nothing
        # loaded (de_host_desc.game_library is NULL, static_api is set).
        add_test(NAME host_game_run COMMAND "${CMAKE_COMMAND}"
            "-DCMD=$<TARGET_FILE:test_game>|--headless"
            -DEXPECT_EXIT=0
            "-DEXPECT=game 'test_game' attached .statically linked.|${_de_hg_expect}"
            "-DREJECT=attached from library"
            ${DE_TEST_RUN_EMULATOR_ARG} -P "${_de_hg_script}")
        list(APPEND _de_hg_tests host_game_run)
    endif()

    # DENG-789: a game's own .slang shader loads in every build type: cooked in-process in Debug
    # and Dev, from the game.dpak that de_add_game(ASSETS) cooked at build time in Release and
    # Shipping (fixtures/shader_game/).
    if(TARGET shader_game)
        set(_de_sg_expect "shader_game: shader ready \\(spirv vs [1-9][0-9]* ps [1-9][0-9]*")
        if(APPLE)
            string(APPEND _de_sg_expect ", metallib vs [1-9][0-9]* ps [1-9][0-9]*")
        endif()
        get_target_property(_de_sg_form shader_game DE_GAME_FORM)
        if(_de_sg_form STREQUAL "library")
            set(_de_sg_cmd "$<TARGET_FILE:dengine_exe>|--headless|--game|$<TARGET_FILE:shader_game>")
        else()
            set(_de_sg_cmd "$<TARGET_FILE:shader_game>|--headless")
        endif()
        if(_de_sg_form STREQUAL "static" OR TARGET dengine_exe)
            add_test(NAME host_game_shader COMMAND "${CMAKE_COMMAND}"
                "-DCMD=${_de_sg_cmd}"
                -DEXPECT_EXIT=0
                "-DEXPECT=${_de_sg_expect}|Shader Game exited normally"
                "-DREJECT=shader_game: FAILED"
                ${DE_TEST_RUN_EMULATOR_ARG} -P "${_de_hg_script}")
            set_tests_properties(host_game_shader PROPERTIES
                LABELS "unit;host;shader" TIMEOUT 150 ENVIRONMENT "${_de_hg_env}")
        endif()
    endif()

    # Every way a library can be refused: exit code 1 and the error in the log.
    if(TARGET dengine_exe)
        set(_de_hg_cases
            "missing_library|${DE_HOST_PLAIN_GAME_DIR}/${CMAKE_SHARED_LIBRARY_PREFIX}no_such_game${_de_hg_suffix}|no such file.*DE_ERR_NOT_FOUND"
            "missing_symbol|${_de_hg_plain}_no_symbol${_de_hg_suffix}|does not export de_game_get_api.. .DE_ERR_NOT_FOUND"
            "bad_version|${_de_hg_plain}_bad_version${_de_hg_suffix}|DE_ERR_VERSION_MISMATCH"
            "missing_callback|${_de_hg_plain}_no_callback${_de_hg_suffix}|de_game_api.register_systems callback .DE_ERR_INVALID_ARGUMENT")
        foreach(_de_case IN LISTS _de_hg_cases)
            string(REPLACE "|" ";" _de_case "${_de_case}")
            list(GET _de_case 0 _de_name)
            list(GET _de_case 1 _de_lib)
            list(GET _de_case 2 _de_re)
            add_test(NAME host_game_${_de_name} COMMAND "${CMAKE_COMMAND}"
                "-DCMD=$<TARGET_FILE:dengine_exe>|--headless|--game|${_de_lib}"
                -DEXPECT_EXIT=1
                "-DEXPECT=${_de_re}|de_host_run failed"
                "-DREJECT=test_game: calls"
                ${DE_TEST_RUN_EMULATOR_ARG} -P "${_de_hg_script}")
            list(APPEND _de_hg_tests host_game_${_de_name})
        endforeach()
    endif()

    # Only de_game_get_api is exported (macOS nm -gU; Linux nm -D).
    if(DE_GAME_DYLIB AND NOT WIN32 AND CMAKE_NM)
        add_test(NAME host_game_exports COMMAND "${CMAKE_COMMAND}"
            "-DNM=${CMAKE_NM}" "-DLIB=$<TARGET_FILE:test_game>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/check_exports.cmake")
        list(APPEND _de_hg_tests host_game_exports)
    endif()

    if(_de_hg_tests)
        set_tests_properties(${_de_hg_tests} PROPERTIES
            LABELS "unit;host" TIMEOUT 150 ENVIRONMENT "${_de_hg_env}")
    endif()
endif()

# DENG-91: the main loop. `timing` tests the pure timing core (src/host/timing.c). `loop` runs the
# loop on a fake clock, and once through de_host_run; it links de_test_support for the alloc
# guard. `loop_timing` is test_loop.c built with DE_LOOP_TIMING_TESTS: only the wall-clock
# frame-cap test. It has the label `timing` and every entry is RUN_SERIAL (see Trama "Decision:
# Timing tests run serially and loosen their bounds on CI"; same snippet as
# tests/unit/platform/CMakeLists.txt).
de_add_test(NAME timing SOURCES test_timing.c LIBS de_host)
de_add_test(NAME loop SOURCES test_loop.c LIBS de_host de_test_support TIMEOUT 300)
de_add_test(NAME loop_timing SOURCES test_loop.c LIBS de_host LABELS unit timing TIMEOUT 120)
foreach(_de_host_test test_timing test_loop test_loop_timing)
    if(TARGET ${_de_host_test})
        target_include_directories(${_de_host_test} PRIVATE "${DE_ROOT_DIR}/src")
        target_compile_definitions(${_de_host_test} PRIVATE
            DE_HOST_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
            DE_HOST_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/${_de_host_test}_tmp")
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${_de_host_test}_tmp")
    endif()
endforeach()
if(TARGET test_loop_timing)
    target_compile_definitions(test_loop_timing PRIVATE DE_LOOP_TIMING_TESTS=1)
    if(NOT (CMAKE_CROSSCOMPILING AND NOT CMAKE_CROSSCOMPILING_EMULATOR))
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/test_loop_timing_serial.cmake" [=[
if(EXISTS "${_de_tests}")
    file(STRINGS "${_de_tests}" _de_loop_timing_adds REGEX "^add_test\\(")
    foreach(_de_line IN LISTS _de_loop_timing_adds)
        if(_de_line MATCHES "^add_test\\(\\[==\\[([^]]+)\\]==\\]")
            set_tests_properties("${CMAKE_MATCH_1}" PROPERTIES RUN_SERIAL TRUE)
        endif()
    endforeach()
endif()
]=])
        set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES
                     "${CMAKE_CURRENT_BINARY_DIR}/test_loop_timing_serial.cmake")
    endif()
endif()

# DENG-95: headless mode and examples/minimal_game.c in-process. The executable compiles
# examples/minimal_game.c (its de_game_get_api() is the static game of minimal_game.*). Since
# DENG-143 the game runs against the host's real asset system: the tests mount tests/smoke/data
# (the smoke manifest) as dev:/. The smoke tests of the example itself are in
# examples/CMakeLists.txt.
de_add_test(NAME headless
    SOURCES test_headless.c "${DE_ROOT_DIR}/examples/minimal_game.c"
    LIBS de_host TIMEOUT 300)
if(TARGET test_headless)
    target_include_directories(test_headless PRIVATE "${DE_ROOT_DIR}/src")
    target_compile_definitions(test_headless PRIVATE
        DE_HOST_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
        DE_HOST_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_headless_tmp"
        DE_HOST_SMOKE_DATA_DIR="${DE_ROOT_DIR}/tests/smoke/data")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test_headless_tmp")
endif()

# DENG-93: game library hot reload. The reload_game_v1..v5 fixtures (fixtures/CMakeLists.txt)
# call the engine, so test_hot_reload links the whole static engine and exports it, as the
# `dengine` executable does (Trama "Decision: A game library binds to the engine in the host
# process"), and they bind to it when they are loaded. It also calls the internal de__ / ecs_
# functions, which a shared engine does not export: built only with a static engine where
# de_add_game() builds libraries.
if(DE_BUILD_TESTS AND DE_GAME_DYLIB AND NOT DE_BUILD_SHARED)
    de_add_test(NAME hot_reload SOURCES test_hot_reload.c TIMEOUT 300)
    if(TARGET test_hot_reload)
        target_link_libraries(test_hot_reload PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,dengine>")
        set_target_properties(test_hot_reload PROPERTIES ENABLE_EXPORTS ON)
        if(APPLE)
            target_link_options(test_hot_reload PRIVATE "LINKER:-export_dynamic")
        endif()
        target_include_directories(test_hot_reload PRIVATE "${DE_ROOT_DIR}/src"
                                   "${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
        target_compile_definitions(test_hot_reload PRIVATE
            DE_HOST_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_hot_reload_tmp"
            DE_HOST_RELOAD_V1="$<TARGET_FILE:reload_game_v1>"
            DE_HOST_RELOAD_V2="$<TARGET_FILE:reload_game_v2>"
            DE_HOST_RELOAD_V3="$<TARGET_FILE:reload_game_v3>"
            DE_HOST_RELOAD_V4="$<TARGET_FILE:reload_game_v4>"
            DE_HOST_RELOAD_V5="$<TARGET_FILE:reload_game_v5>")
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test_hot_reload_tmp")
        add_dependencies(test_hot_reload ${DE_HOST_RELOAD_GAMES})
    endif()
endif()

# DENG-97: the zero-alloc frame test (SPEC §5.3). test_zero_alloc_frames.c runs the fixture game
# fixtures/alloc_game.c headless through the host internals for 1060 frames and checks with the
# alloc guard (de_test_support, DENG-155) that the last 1000 allocate nothing. Label `alloc-guard`.
# `zero_alloc_selftest` is the same with ALLOC_GUARD_SELFTEST: the fixture makes one DE_ALLOC per
# frame, so its test must fail (WILL_FAIL), and zero_alloc_selftest_names_tag checks that the
# failure names the allocation's memory tag. The CI headless and sanitizer jobs run every CTest
# entry, these included.
foreach(_de_za zero_alloc zero_alloc_selftest)
    de_add_test(NAME ${_de_za}
        SOURCES test_zero_alloc_frames.c fixtures/alloc_game.c
        LIBS de_host de_test_support LABELS unit alloc-guard TIMEOUT 300)
    if(TARGET test_${_de_za})
        target_include_directories(test_${_de_za} PRIVATE "${DE_ROOT_DIR}/src"
                                   "${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
        target_compile_definitions(test_${_de_za} PRIVATE
            DE_HOST_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
            DE_HOST_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_${_de_za}_tmp")
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test_${_de_za}_tmp")
    endif()
endforeach()
if(TARGET test_zero_alloc_selftest)
    target_compile_definitions(test_zero_alloc_selftest PRIVATE ALLOC_GUARD_SELFTEST=1)
    if(CMAKE_CROSSCOMPILING AND NOT CMAKE_CROSSCOMPILING_EMULATOR)
        # One entry for the whole executable (no discovery in a cross build).
        set_tests_properties(zero_alloc_selftest PROPERTIES WILL_FAIL TRUE)
    else()
        # Discovered entries are added at CTest time from the file that de_add_test's include
        # script names in `_de_tests` (same pattern as loop_timing above): mark each WILL_FAIL.
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/test_zero_alloc_selftest_will_fail.cmake" [=[
if(EXISTS "${_de_tests}")
    file(STRINGS "${_de_tests}" _de_za_adds REGEX "^add_test\\(")
    foreach(_de_line IN LISTS _de_za_adds)
        if(_de_line MATCHES "^add_test\\(\\[==\\[([^]]+)\\]==\\]")
            set_tests_properties("${CMAKE_MATCH_1}" PROPERTIES WILL_FAIL TRUE)
        endif()
    endforeach()
endif()
]=])
        set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES
                     "${CMAKE_CURRENT_BINARY_DIR}/test_zero_alloc_selftest_will_fail.cmake")
        # WILL_FAIL passes on any failure; this entry checks that it is the guard's failure,
        # with the tag name (exit code 1 from the runner, the site line, the FAIL line).
        add_test(NAME zero_alloc_selftest_names_tag COMMAND "${CMAKE_COMMAND}"
            "-DCMD=$<TARGET_FILE:test_zero_alloc_selftest>"
            -DEXPECT_EXIT=1
            "-DEXPECT=engine allocation, 64 bytes, tag [0-9]+ .alloc_game_selftest.|alloc guard: heap allocation in a guarded region"
            ${DE_TEST_RUN_EMULATOR_ARG} -P "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/check_run.cmake")
        set_tests_properties(zero_alloc_selftest_names_tag PROPERTIES
            LABELS "unit;alloc-guard;host" TIMEOUT 300)
    endif()
endif()

# DENG-510: public-only callbacks transfer modules to the host, including partial init unwind.
de_add_test(NAME owned_game SOURCES test_owned_game.c fixtures/owned_game.c
    LABELS unit host gpu TIMEOUT 180)
if(TARGET test_owned_game)
    target_compile_definitions(test_owned_game PRIVATE
        DE_HOST_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
        DE_HOST_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_owned_game_tmp")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test_owned_game_tmp")
endif()

if(TARGET test_owned_game)
    if(DE_GAME_DYLIB AND NOT DE_BUILD_SHARED)
        target_link_libraries(test_owned_game PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,dengine>")
        set_target_properties(test_owned_game PROPERTIES ENABLE_EXPORTS ON)
        if(APPLE)
            target_link_options(test_owned_game PRIVATE "LINKER:-export_dynamic")
        endif()
    else()
        target_link_libraries(test_owned_game PRIVATE dengine)
    endif()
    if(DE_GAME_DYLIB)
        get_target_property(_owned_dir test_owned_game_module DE_GAME_DIR)
        target_compile_definitions(test_owned_game PRIVATE
            DE_HOST_OWNED_MODULE="$<TARGET_FILE:test_owned_game_module>"
            DE_HOST_OWNED_MODULE_DIR="${_owned_dir}")
        add_dependencies(test_owned_game test_owned_game_module)
    endif()
endif()

# DENG-691: the allocation-bounded editor model adapter, without a GPU or live editor session.
if(NOT DE_IS_SHIPPING AND DE_HAS_RENDER AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_model_inspection
        SOURCES test_model_inspection.c
            "${DE_ROOT_DIR}/src/host/editor/editor_model_inspection.c"
        LIBS de_render de_tp_dide_protocol)
    target_include_directories(test_editor_model_inspection PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-805: DE_MPACK_DEBUG turns mpack read/write tracking on in Debug on every compiler (MSVC
# got it from _DEBUG only). This test fails when a config that should track does not.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_mpack_config SOURCES test_editor_mpack_config.c
        LIBS de_tp_dide_protocol LABELS unit host)
    if(TARGET test_editor_mpack_config)
        if(DE_MPACK_DEBUG STREQUAL "ON")
            target_compile_definitions(test_editor_mpack_config PRIVATE
                DE_TEST_MPACK_TRACKING_EXPECTED=1)
        elseif(DE_MPACK_DEBUG STREQUAL "Debug")
            target_compile_definitions(test_editor_mpack_config PRIVATE
                DE_TEST_MPACK_TRACKING_EXPECTED=$<IF:$<CONFIG:Debug>,1,0>)
        endif()
    endif()
endif()

# DENG-695: validate bounded preview PNGs with an independent image decoder.
if(NOT DE_IS_SHIPPING AND DE_HAS_RENDER AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_preview_image SOURCES test_preview_image.c
        "${DE_ROOT_DIR}/src/host/editor/editor_preview_image.c" LIBS de_core de_tp_stb)
    target_include_directories(test_editor_preview_image PRIVATE "${DE_ROOT_DIR}/src")
endif()

if(NOT DE_IS_SHIPPING AND DE_HAS_RENDER AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_settings_preview SOURCES test_settings_preview.c
        "${DE_ROOT_DIR}/src/host/editor/editor_settings_value.c"
        "${DE_ROOT_DIR}/src/host/editor/editor_settings_image.c"
        LIBS de_core de_tp_dide_protocol de_tp_bcdec)
    target_include_directories(test_editor_settings_preview PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-698: pure transformed bounds, inverse-bind and clipped diagnostic geometry.
if(NOT DE_IS_SHIPPING AND DE_HAS_RENDER AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_model_frames SOURCES test_model_frames.c
        "${DE_ROOT_DIR}/src/host/editor/editor_model_frames.c" LIBS de_core)
    target_include_directories(test_editor_model_frames PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-699: fixed preview geometry through the actual production mesh cooker.
if(NOT DE_IS_SHIPPING AND DE_HAS_RENDER AND DE_BUILD_TOOLS AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_preview_geometry SOURCES test_preview_geometry.c
        "${DE_ROOT_DIR}/src/render/loaders/preview_geometry.c" LIBS de_cooker de_render)
    target_include_directories(test_editor_preview_geometry PRIVATE
        "${DE_ROOT_DIR}/src" "${DE_ROOT_DIR}/tools")
endif()

if(NOT DE_IS_SHIPPING AND DE_HAS_RENDER AND DE_BUILD_TOOLS AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_preview_material SOURCES test_preview_material.c
        "${DE_ROOT_DIR}/src/render/loaders/preview_geometry.c"
        "${DE_ROOT_DIR}/src/host/editor/editor_preview_material.c" LIBS de_cooker de_render)
    target_include_directories(test_editor_preview_material PRIVATE
        "${DE_ROOT_DIR}/src" "${DE_ROOT_DIR}/tools")
endif()

# DENG-701: qualify the fatal serializer with Debug mpack allocation tracking even in Dev.
# Separate protocol objects keep the writer ABI consistent; never mix Debug/non-Debug mpack.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    add_library(de_test_crash_protocol STATIC
        "${DE_ROOT_DIR}/third_party/dide_protocol/de_editor_protocol.c"
        "${DE_ROOT_DIR}/third_party/dide_protocol/de_editor_transport.c"
        "${DE_ROOT_DIR}/third_party/dide_protocol/third_party/mpack/mpack.c")
    target_include_directories(de_test_crash_protocol SYSTEM PUBLIC
        "${DE_ROOT_DIR}/third_party/dide_protocol")
    target_compile_definitions(de_test_crash_protocol PUBLIC MPACK_DEBUG=1 MPACK_WRITE_TRACKING=1)
    target_compile_options(de_test_crash_protocol PRIVATE
        $<IF:$<STREQUAL:${DE_COMPILER_FRONTEND},MSVC>,/w,-w>)
    if(WIN32)
        target_compile_definitions(de_test_crash_protocol PRIVATE _CRT_SECURE_NO_WARNINGS)
        target_link_libraries(de_test_crash_protocol PUBLIC advapi32)
    endif()
    de_add_test(NAME editor_crash SOURCES test_editor_crash.c
        "${DE_ROOT_DIR}/src/host/editor/editor_crash.c"
        LIBS de_platform de_test_support de_test_crash_protocol TIMEOUT 20)
    if(TARGET test_editor_crash)
        target_include_directories(test_editor_crash PRIVATE "${DE_ROOT_DIR}/src")
    endif()
endif()

# DENG-703: pure startup animation timeline and common-host launch policy.
de_add_test(NAME splash SOURCES test_splash.c LIBS de_host LABELS unit host)
if(TARGET test_splash)
    target_include_directories(test_splash PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-703: explicit native-GPU visual fixture; no desktop capture/TCC access required.
if(DE_HAS_RENDER AND TARGET de_tp_stb)
    add_executable(de_splash_preview splash_preview.c)
    target_include_directories(de_splash_preview PRIVATE "${DE_ROOT_DIR}/src")
    target_link_libraries(de_splash_preview PRIVATE de_host de_tp_stb de_build_flags)
endif()

# DENG-709: actual compressed sampling, affine hierarchy and bounded request storage.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_animation_preview SOURCES test_animation_preview.c
        "${DE_ROOT_DIR}/src/host/editor/editor_animation_pose.c"
        LIBS de_anim de_test_support de_tp_dide_protocol)
    target_include_directories(test_editor_animation_preview PRIVATE "${DE_ROOT_DIR}/src")
    target_compile_definitions(test_editor_animation_preview PRIVATE DE_ANIM_HAS_COOKER=0)
endif()

# DENG-711: production service handlers must retain schema errors and report absent GPU support.
if(NOT DE_IS_SHIPPING AND NOT DE_HAS_RENDER AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_headless SOURCES test_editor_headless.c
        LIBS de_host de_tp_dide_protocol LABELS unit host)
    target_include_directories(test_editor_headless PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-714: actual capability/schema responses, without a GPU or editor connection.
if(NOT DE_IS_SHIPPING AND DE_HAS_RENDER AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_settings_gate SOURCES test_settings_gate.c
        LIBS de_host de_tp_dide_protocol LABELS unit host CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_settings_gate PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-727: real prefab snapshots and raw MessagePack values, no native graphics.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_prefab SOURCES test_editor_prefab.c
        LIBS de_host de_tp_dide_protocol LABELS unit host CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_prefab PRIVATE "${DE_ROOT_DIR}/src")
    # DENG-798: apply writes the sources, so each test copies the fixtures under here first.
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/editor_prefab_tmp")
    target_compile_definitions(test_editor_prefab PRIVATE
        DE_EDITOR_SAFETY_DATA_DIR="${DE_ROOT_DIR}/tests/unit/asset/data/scenes"
        DE_EDITOR_PREFAB_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/editor_prefab_tmp")
    # DENG-814: the tests above run one per process; these run them all in one process, in the
    # declared order and in two shuffled ones, so state one test leaves behind (a mount, a static)
    # fails here. Each failing order is reproducible: the seed is in the command.
    foreach(_seed 0 1 7)
        if(_seed EQUAL 0)
            set(_order "")
            set(_suffix "")
        else()
            set(_order "--shuffle" "--seed=${_seed}")
            set(_suffix "_shuffled_${_seed}")
        endif()
        add_test(NAME editor_prefab_one_process${_suffix}
            COMMAND test_editor_prefab ${_order})
        set_tests_properties(editor_prefab_one_process${_suffix} PROPERTIES
            LABELS "unit;host;editor" TIMEOUT 120)
    endforeach()
endif()

# DENG-676: production CPU gizmo paths, with no native graphics.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_safety SOURCES test_editor_safety.c
        LIBS de_host de_tp_dide_protocol LABELS unit host CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_safety PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-1210: the light and decal tools' shape handles (world.shapeHandles, protocol 1.38).
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_RENDER)
    de_add_test(NAME editor_shape_handles SOURCES test_editor_shape_handles.c
        LIBS de_host de_render de_tp_dide_protocol LABELS unit host CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_shape_handles PRIVATE "${DE_ROOT_DIR}/src")
    if(TARGET de_audio) # DENG-1224: the audioSource and reverbZone tools
        target_link_libraries(test_editor_shape_handles PRIVATE de_audio)
    endif()
endif()

# DENG-642: session modes, step, snapshots, diff and transactional edits through the handlers.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_service SOURCES test_editor_service.c
        LIBS de_host de_tp_dide_protocol LABELS unit host CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_service PRIVATE "${DE_ROOT_DIR}/src")
    # DENG-764: the crate prefab for transactional instantiate.
    target_compile_definitions(test_editor_service PRIVATE
        DE_EDITOR_PREFAB_DATA_DIR="${DE_ROOT_DIR}/tests/unit/asset/data/scenes")
endif()
# DENG-570 (DIDE-R147, DIDE-R148): deterministic TOML scene text (scene.serialize, keyed by scene
# ID) and scene.reloadFromText, with a byte golden.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_scene_text SOURCES test_editor_scene_text.c
        LIBS de_host de_tp_dide_protocol LABELS unit host determinism
        CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_scene_text PRIVATE "${DE_ROOT_DIR}/src")
    target_compile_definitions(test_editor_scene_text PRIVATE
        DE_SCENE_TEXT_GOLDEN="${DE_ROOT_DIR}/tests/unit/host/data/scene_text/golden.scene.toml")
endif()
# DENG-1414: indexed editor scene membership (results, saved text) and the 20k-entity bench.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_scene_members SOURCES test_editor_scene_members.c
        LIBS de_host de_tp_dide_protocol LABELS unit host perf
        CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_scene_members PRIVATE "${DE_ROOT_DIR}/src")
endif()
# DENG-784: the editor IPC on its own service thread (latency, frame queueing, races).
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_ipc SOURCES test_editor_ipc.c
        LIBS de_host de_tp_dide_protocol LABELS unit host CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_ipc PRIVATE "${DE_ROOT_DIR}/src")
endif()
# DENG-730: always exercise protocol raw slices with MPack compound tracking,
# including Dev/Release hosts where the ordinary protocol library omits it.
if(TARGET de_test_crash_protocol)
    de_add_test(NAME editor_protocol_raw SOURCES test_editor_protocol_raw.c
        LIBS de_test_crash_protocol LABELS unit host CONFIGURATIONS Debug Dev Release)
endif()

# DENG-733: these host fixtures create native renderers in the test process. Give that
# executable the Agility exports/runtime and test-only WARP, as the D3D12 render tests do.
# Without deployment the system runtime can report SM6.2 and never reach the lifecycle checks.
if(TARGET de_gpu_d3d12)
    foreach(_de_host_gpu_test test_engine_window test_owned_game)
        if(TARGET ${_de_host_gpu_test})
            de_d3d12_agility_deploy(${_de_host_gpu_test})
            de_d3d12_warp_deploy(${_de_host_gpu_test})
        endif()
    endforeach()
endif()

# DENG-707: actual source-mode model children and production editor reference handlers.
if(NOT DE_IS_SHIPPING AND DE_BUILD_TOOLS AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_asset_dependencies SOURCES test_editor_asset_dependencies.c
        LIBS de_host de_cooker de_tp_dide_protocol LABELS unit host CONFIGURATIONS Debug Dev)
    target_include_directories(test_editor_asset_dependencies PRIVATE
        "${DE_ROOT_DIR}/src" "${DE_ROOT_DIR}/tools")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/dependency-tmp")
    target_compile_definitions(test_editor_asset_dependencies PRIVATE
        DE_EDITOR_DEP_DATA="${DE_ROOT_DIR}/tests/unit/import/data/gltf"
        DE_EDITOR_DEP_TMP="${CMAKE_CURRENT_BINARY_DIR}/dependency-tmp")
endif()

# DENG-1242: asset.list platform (cookedSize per platform) against a real model cook.
if(NOT DE_IS_SHIPPING AND DE_BUILD_TOOLS AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_asset_list_platform SOURCES test_editor_asset_list_platform.c
        LIBS de_host de_cooker de_tp_dide_protocol LABELS unit host CONFIGURATIONS Debug Dev)
    target_include_directories(test_editor_asset_list_platform PRIVATE
        "${DE_ROOT_DIR}/src" "${DE_ROOT_DIR}/tools")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/list-platform-tmp")
    target_compile_definitions(test_editor_asset_list_platform PRIVATE
        DE_EDITOR_LP_DATA="${DE_ROOT_DIR}/tests/unit/import/data/gltf"
        DE_EDITOR_LP_TMP="${CMAKE_CURRENT_BINARY_DIR}/list-platform-tmp")
endif()

# DENG-578: asset.importerSchema keys and bounds match the cook importers (DIDE-R156).
if(NOT DE_IS_SHIPPING AND DE_BUILD_TOOLS AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_asset_importer_schema SOURCES test_editor_asset_importer_schema.c
        LIBS de_host de_cooker de_tp_dide_protocol LABELS unit host CONFIGURATIONS Debug Dev)
    target_include_directories(test_editor_asset_importer_schema PRIVATE
        "${DE_ROOT_DIR}/src" "${DE_ROOT_DIR}/tools")
endif()

# DENG-692: actual legacy handler and owned requests with a controlled asynchronous backend.
if(NOT DE_IS_SHIPPING AND TARGET de_render AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_model_info_async SOURCES test_model_info_async.c
        LIBS de_host de_render de_tp_dide_protocol LABELS unit host CONFIGURATIONS Debug Dev)
    target_include_directories(test_editor_model_info_async PRIVATE "${DE_ROOT_DIR}/src")
    target_compile_definitions(test_editor_model_info_async PRIVATE
        DE_MODEL_INFO_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data/model_info")
endif()

# DENG-743: shared service mode mapping; pure CPU, independent of host/GPU startup.
if(NOT DE_IS_SHIPPING)
    de_add_test(NAME editor_view_modes SOURCES test_editor_view_modes.c
        LIBS de_core LABELS unit host CONFIGURATIONS Debug Dev Release)
    if(TARGET test_editor_view_modes)
        target_include_directories(test_editor_view_modes PRIVATE "${DE_ROOT_DIR}/src")
    endif()
endif()

# The owned-game probe must resolve in both source and cooker-free packed mode,
# independently of native GPU availability or host-loop startup.
de_add_test(NAME owned_probe SOURCES test_owned_probe.c
    LIBS de_host de_asset de_platform de_task LABELS unit host)
if(TARGET test_owned_probe)
    target_include_directories(test_owned_probe PRIVATE "${DE_ROOT_DIR}/src")
    target_compile_definitions(test_owned_probe PRIVATE
        DE_HOST_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
        DE_HOST_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_owned_probe_tmp")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test_owned_probe_tmp")
endif()

# world.entity must distinguish missing entities from a response-arena failure.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_entity SOURCES test_editor_entity.c
        LIBS de_host de_tp_dide_protocol LABELS unit host CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_entity PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-775: spline.info/sample/instances (DIDE protocol 1.12, world.splines) through the real
# handlers and the generated protocol readers and writers.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_spline SOURCES test_editor_spline.c
        LIBS de_host de_spline de_tp_dide_protocol LABELS unit host CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_spline PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-778: ui.layout and the ui.editor capability (DIDE protocol 1.14) through the real
# handlers and the generated protocol readers and writers. The service needs the UI module.
# DENG-785 (protocol 1.15): the pick stack, nodeCorners, themes (stylesheets through
# tests/unit/ui/style_test_util.h, hence tomlc17) and locales.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_UI)
    de_add_test(NAME editor_ui SOURCES test_editor_ui.c
        LIBS de_host de_ui de_tp_dide_protocol de_tp_tomlc17 LABELS unit host ui CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_ui PRIVATE "${DE_ROOT_DIR}/src")
    # DENG-788: ui.measureText runs against the real fonts, as tests/unit/ui does.
    if(DE_BUILD_TOOLS)
        target_link_libraries(test_editor_ui PRIVATE de_cooker de_pack_lib de_tp_stb de_tp_harfbuzz)
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/text-packed-tmp")
        target_compile_definitions(test_editor_ui PRIVATE
            "DE_TEXT_PACK_TMP=\"${CMAKE_CURRENT_BINARY_DIR}/text-packed-tmp\""
            DE_UI_TEST_FONTS=1 "DE_FONT_DATA=\"${DE_ROOT_DIR}/tests/data/fonts/latin\"")
        target_include_directories(test_editor_ui PRIVATE "${DE_ROOT_DIR}/tools")
    endif()
endif()

# DENG-776: water.info/surface/flowMap/probes/showProbes (DIDE protocol 1.13, world.water)
# through the real handlers and the generated protocol readers and writers. DeWater is a render
# component, so the service needs render.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_RENDER)
    de_add_test(NAME editor_water SOURCES test_editor_water.c
        LIBS de_host de_spline de_water de_render de_tp_dide_protocol LABELS unit host
        CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_water PRIVATE "${DE_ROOT_DIR}/src")
endif()
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_RENDER)
    # DENG-580: terrain.info, terrain.sample, terrain.exportHeightmap and the terrain.* ops.
    de_add_test(NAME editor_terrain SOURCES test_editor_terrain.c
        LIBS de_host de_terrain de_render de_tp_dide_protocol LABELS unit host
        CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_terrain PRIVATE "${DE_ROOT_DIR}/src")
endif()
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_RENDER)
    # DENG-581: world.foliage, the foliage.paint/erase/scatter/restore edit ops and their queries.
    de_add_test(NAME editor_foliage SOURCES test_editor_foliage.c
        LIBS de_host de_foliage de_terrain de_render de_tp_dide_protocol LABELS unit host
        CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_foliage PRIVATE "${DE_ROOT_DIR}/src")
    target_compile_definitions(test_editor_foliage PRIVATE
        DE_EDITOR_FOLIAGE_DATA_DIR="${DE_ROOT_DIR}/tests/unit/host/data/foliage")
endif()
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_RENDER)
    # DENG-777: the spline.carve edit op (world.splines on a world.terrain entity), its tile-exact
    # terrain.restore inverse and undo through the edit transactions.
    de_add_test(NAME editor_spline_carve SOURCES test_editor_spline_carve.c
        LIBS de_host de_spline de_terrain de_render de_tp_dide_protocol LABELS unit host
        CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_spline_carve PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-769: the material graph over the editor IPC (materialGraph.catalog/generate/compile),
# round-tripped through the generated protocol readers and writers. Debug and Dev with the cooker
# and Slang only, the same condition as the handlers in de_host.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND TARGET de_tp_slang)
    de_add_test(NAME editor_material_graph SOURCES test_editor_material_graph.c
        LIBS de_host de_tp_dide_protocol LABELS unit host cook TIMEOUT 300
        CONFIGURATIONS Debug Dev)
    if(TARGET test_editor_material_graph)
        target_include_directories(test_editor_material_graph PRIVATE
            "${DE_ROOT_DIR}/src" "${DE_ROOT_DIR}/tools")
        target_compile_definitions(test_editor_material_graph PRIVATE
            "$<$<AND:$<CONFIG:Debug,Dev>,$<TARGET_EXISTS:de_cooker>>:DE_ED_MATERIAL_GRAPH=1>")
        target_link_libraries(test_editor_material_graph PRIVATE
            "$<$<AND:$<CONFIG:Debug,Dev>,$<TARGET_EXISTS:de_cooker>>:de_cooker>")
    endif()
endif()

# DENG-555 (DIDE-R135 AC1): editor_service_absent_in_shipping (label `check`): no editor-service
# or editor-IPC symbol in a Shipping `dengine`. It shares the Shipping build of
# prof_no_tracy_in_shipping (build/<preset>/prof_shipping/, the `prof_shipping` lock). See the
# script header.
if(CMAKE_NM)
    set(_de_ed_nm "${CMAKE_NM}")
else()
    find_program(_de_ed_nm NAMES llvm-nm nm)
endif()
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    set(_de_ed_expect 1)
else()
    set(_de_ed_expect 0)
endif()
if(DE_IS_SHIPPING)
    set(_de_ed_is_shipping 1)
else()
    set(_de_ed_is_shipping 0)
endif()
add_test(NAME editor_service_absent_in_shipping
    COMMAND "${CMAKE_COMMAND}"
        "-DDE_SOURCE_DIR=${DE_ROOT_DIR}"
        "-DDE_BUILD_DIR=${CMAKE_BINARY_DIR}"
        "-DDE_IS_SHIPPING=${_de_ed_is_shipping}"
        "-DDE_NM=${_de_ed_nm}"
        "-DDE_GENERATOR=${CMAKE_GENERATOR}"
        "-DDE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
        "-DDE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}"
        "-DDE_C_COMPILER=${CMAKE_C_COMPILER}"
        "-DDE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
        "-DDE_HEADLESS=${DE_HEADLESS}"
        "-DDE_PARENT_LIB=$<TARGET_FILE:dengine>"
        "-DDE_EXPECT_EDITOR=${_de_ed_expect}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/editor_service_absent_in_shipping.cmake")
set_tests_properties(editor_service_absent_in_shipping PROPERTIES
    LABELS "check;host"
    SKIP_REGULAR_EXPRESSION "editor_service_absent_in_shipping: SKIPPED"
    RESOURCE_LOCK prof_shipping
    TIMEOUT 900)
if(DE_IS_SHIPPING)
    set_tests_properties(editor_service_absent_in_shipping PROPERTIES RUN_SERIAL TRUE)
endif()

# DENG-665: Game-view picks ignore the Scene-only hidden list. Real editor service over IPC on
# Metal, so macOS only. Needs the flappy example built and a Python with msgpack; it skips
# (exit 77) otherwise.
if(APPLE AND Python3_EXECUTABLE)
    add_test(NAME editor_game_view_picks COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/check_game_view_picks.py" "$<TARGET_FILE:flappy>")
    set_tests_properties(editor_game_view_picks PROPERTIES
        LABELS "unit;host" TIMEOUT 120 SKIP_RETURN_CODE 77)
endif()

# DENG-817: the Scene render modes on a real 3D mesh. Starts examples/mesh_scene with
# --editor-service, loads its scene and reads back wireframe/uv0/uv1/meshletIds/normals, which
# must be non-black and differ from Lit. Needs a GPU window and Python with msgpack (exit 77).
if(APPLE AND Python3_EXECUTABLE AND DE_BUILD_EXAMPLES AND DE_HAS_RENDER)
    add_test(NAME editor_mesh_scene_modes COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/check_mesh_scene_modes.py" "$<TARGET_FILE:mesh_scene>")
    set_tests_properties(editor_mesh_scene_modes PROPERTIES
        LABELS "unit;host" TIMEOUT 180 SKIP_RETURN_CODE 77)
endif()

# DENG-663: real resize parsing/state with trapped resources; no graphics initialization.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_RENDER AND
   ((APPLE AND TARGET de_gpu_metal) OR (WIN32 AND TARGET de_gpu_d3d12)))
    de_add_test(NAME editor_view_resize SOURCES test_view_resize.c
        LIBS de_host de_tp_dide_protocol LABELS unit host CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_view_resize PRIVATE "${DE_ROOT_DIR}/src")
endif()

if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_PHYSICS)
    # DENG-821: physics.loadAsset and the mouse spring physics.drag.* (protocol 1.23).
    de_add_test(NAME editor_physics SOURCES test_editor_physics.c
        LIBS de_host de_physics de_tp_dide_protocol LABELS unit host
        CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_physics PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-582: world.nav (protocol 1.25, DIDE-R174): nav.* and the topic nav.bake, with physics
# colliders as navmesh input.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND DE_HAS_NAV AND DE_HAS_PHYSICS)
    de_add_test(NAME editor_nav SOURCES test_editor_nav.c
        LIBS de_host de_nav de_physics de_tp_dide_protocol LABELS unit host
        CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_nav PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-831: world.streaming (protocol 1.26, DIDE-R173): stream.* and the topic stream.cells over
# the world partition, on the world_small fixture (cooker builds).
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol AND TARGET de_streaming)
    de_add_test(NAME editor_stream SOURCES test_editor_stream.c
        LIBS de_host de_streaming de_asset de_task de_tp_dide_protocol LABELS unit host
        TIMEOUT 120 CONFIGURATIONS Debug Dev Release)
    if(TARGET test_editor_stream)
        target_include_directories(test_editor_stream PRIVATE "${DE_ROOT_DIR}/src")
        target_compile_definitions(test_editor_stream PRIVATE
            "DE_EDSTREAM_FIXTURE_DIR=\"${DE_ROOT_DIR}/tests/assets/world_small\"")
    endif()
endif()

# DENG-828: input.loadActionMaps and input.monitor.subscribe (protocol 1.24, DIDE-137).
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_input SOURCES test_editor_input.c
        LIBS de_host de_input de_tp_dide_protocol LABELS unit host
        CONFIGURATIONS Debug Dev Release)
    target_include_directories(test_editor_input PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-709: the production asset.animationPreview handler with a held asset backend: Busy loads,
# the bounded source set, idle/disconnect/reload cleanup and the DIDE mock's error cases.
if(NOT DE_IS_SHIPPING AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_animation_service SOURCES test_editor_animation_service.c
        LIBS de_host de_anim de_test_support de_tp_dide_protocol LABELS unit host
        CONFIGURATIONS Debug Dev Release)
    if(TARGET test_editor_animation_service)
        target_include_directories(test_editor_animation_service PRIVATE "${DE_ROOT_DIR}/src")
        target_compile_definitions(test_editor_animation_service PRIVATE
            DE_ANIM_HAS_COOKER=0
            DE_ANIM_PREVIEW_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data/animation_preview")
    endif()
endif()

# DENG-835: the host's own physics world (de__engine_attach_physics): game.toml [physics] attach
# before init, and an editor session (DE_EDITOR_TOKEN) after register_systems, so DeCollider is
# there for the inspector and the nav bake. Headless.
de_add_test(NAME host_physics SOURCES test_host_physics.c LIBS de_host LABELS unit host)
if(TARGET test_host_physics)
    target_include_directories(test_host_physics PRIVATE "${DE_ROOT_DIR}/src")
    target_compile_definitions(test_host_physics PRIVATE
        DE_HOST_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
        DE_HOST_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_host_physics_tmp")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test_host_physics_tmp")
endif()

# DENG-1233: de_app_argc / de_app_argv.
de_add_test(NAME app_args SOURCES test_app_args.c LIBS de_host)
de_add_test(NAME startup_trace SOURCES test_startup_trace.c LIBS de_host)
if(TARGET test_startup_trace)
    target_include_directories(test_startup_trace PRIVATE "${DE_ROOT_DIR}/src")
endif()
if(TARGET test_app_args)
    target_include_directories(test_app_args PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-1222: audio.preview / audio.previewStop (DIDE protocol 1.39) on the hand-pumped null audio
# backend, with a sound cooked in-process (Debug and Dev only: they link the cooker).
if(NOT DE_IS_SHIPPING AND DE_BUILD_TOOLS AND DE_HAS_AUDIO AND TARGET de_audio
        AND TARGET de_tp_dide_protocol)
    de_add_test(NAME editor_audio SOURCES test_editor_audio.c
        LIBS de_host de_audio de_tp_dide_protocol LABELS unit host CONFIGURATIONS Debug Dev)
    target_include_directories(test_editor_audio PRIVATE "${DE_ROOT_DIR}/src")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/editor-audio-tmp")
    target_compile_definitions(test_editor_audio PRIVATE
        DE_EDITOR_AUDIO_TMP="${CMAKE_CURRENT_BINARY_DIR}/editor-audio-tmp")
    if(WIN32)
        target_compile_definitions(test_editor_audio PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
endif()
