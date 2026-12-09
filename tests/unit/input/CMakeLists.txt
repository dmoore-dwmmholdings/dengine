# tests/unit/input: unit tests of module `input` (de_input, SPEC §15). Shared file (append-only
# within S21): later S21 tasks add their own de_add_test() blocks below, one per task.
#
# One executable per suite, so the CTest names are input_state.<test>, ... The tests include the
# internal header "input/input_internal.h" (src/ is an include root) and the shared injection
# helpers input_test_util.h, so they need no device and no SDL.

# DENG-83: input state from platform events.
if(TARGET de_input)
    de_add_test(NAME input_state SOURCES test_input_state.c LIBS de_input de_test_support)
    foreach(_de_input_test test_input_state)
        if(TARGET ${_de_input_test})
            target_include_directories(${_de_input_test} PRIVATE "${DE_ROOT_DIR}/src")
        endif()
    endforeach()
endif()

# DENG-84: action maps (bindings, composites, modifiers, interactions, tick view, TOML files).
# DE_INPUT_TEST_DATA_DIR holds the action-map files of data/, which test_action_toml mounts as
# game:/.
if(TARGET de_input)
    de_add_test(NAME action_map SOURCES test_action_map.c LIBS de_input de_test_support)
    de_add_test(NAME action_interactions SOURCES test_action_interactions.c
                LIBS de_input de_test_support)
    de_add_test(NAME action_toml SOURCES test_action_toml.c LIBS de_input de_test_support)
    foreach(_de_input_test test_action_map test_action_interactions test_action_toml)
        if(TARGET ${_de_input_test})
            target_include_directories(${_de_input_test} PRIVATE "${DE_ROOT_DIR}/src")
            target_compile_definitions(${_de_input_test} PRIVATE
                DE_INPUT_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
        endif()
    endforeach()
endif()

# DENG-87: haptics (rumble, trigger rumble, adaptive triggers) and gyro (calibration, aiming).
# They use the mock device sink of haptics_internal.h, so no pad or SDL is needed.
if(TARGET de_input)
    de_add_test(NAME haptics SOURCES test_haptics.c LIBS de_input de_test_support)
    de_add_test(NAME gyro SOURCES test_gyro.c LIBS de_input de_test_support)
    foreach(_de_input_test test_haptics test_gyro)
        if(TARGET ${_de_input_test})
            target_include_directories(${_de_input_test} PRIVATE "${DE_ROOT_DIR}/src")
        endif()
    endforeach()
endif()

# DENG-85: context stacks (order, blocking, passthrough, transitions, named sets, [contexts] in
# files). data/contexts.toml is mounted as game:/.
if(TARGET de_input)
    de_add_test(NAME context_stack SOURCES test_context_stack.c LIBS de_input de_test_support)
    if(TARGET test_context_stack)
        target_include_directories(test_context_stack PRIVATE "${DE_ROOT_DIR}/src")
        target_compile_definitions(test_context_stack PRIVATE
            DE_INPUT_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
    endif()
endif()

# DENG-86: runtime rebinding (listen mode, conflicts, policies) and the user bindings file.
# test_bindings_io mounts its own directories under DE_INPUT_TEST_TMP_DIR as user:/.
if(TARGET de_input)
    de_add_test(NAME rebind SOURCES test_rebind.c LIBS de_input de_test_support)
    de_add_test(NAME bindings_io SOURCES test_bindings_io.c LIBS de_input de_test_support)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test_bindings_io_tmp")
    foreach(_de_input_test test_rebind test_bindings_io)
        if(TARGET ${_de_input_test})
            target_include_directories(${_de_input_test} PRIVATE "${DE_ROOT_DIR}/src")
            target_compile_definitions(${_de_input_test} PRIVATE
                DE_INPUT_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_bindings_io_tmp")
        endif()
    endforeach()
endif()

# DENG-89: recording / replay (.deir) and netcode packing. test_record_replay also compiles the
# scripted session of the determinism test vector (tests/determinism/input/input_script.c) and
# checks the checked-in recording there (DE_INPUT_GOLDEN_DIR) with de_det_harness's checksum-file
# reader. DE_INPUT_TEST_OUT_DIR is a scratch directory in the build tree, mounted writable.
if(TARGET de_input)
    set(_de_input_rec_out "${CMAKE_CURRENT_BINARY_DIR}/record_out")
    file(MAKE_DIRECTORY "${_de_input_rec_out}")
    de_add_test(NAME record_replay
                SOURCES test_record_replay.c "${DE_ROOT_DIR}/tests/determinism/input/input_script.c"
                LIBS de_input de_test_support de_det_harness)
    de_add_test(NAME pack SOURCES test_pack.c LIBS de_input de_test_support)
    foreach(_de_input_test test_record_replay test_pack)
        if(TARGET ${_de_input_test})
            target_include_directories(${_de_input_test} PRIVATE "${DE_ROOT_DIR}/src")
        endif()
    endforeach()
    if(TARGET test_record_replay)
        target_include_directories(test_record_replay PRIVATE
            "${DE_ROOT_DIR}/tests/determinism/input")
        target_compile_options(test_record_replay PRIVATE ${DE_DETERMINISTIC_FLAGS})
        target_compile_definitions(test_record_replay PRIVATE
            DE_INPUT_TEST_OUT_DIR="${_de_input_rec_out}"
            DE_INPUT_GOLDEN_DIR="${DE_ROOT_DIR}/tests/determinism/input")
    endif()
endif()

# DENG-88: prompt glyphs. test_ids_documented reads docs/input/glyph-ids.md (DE_GLYPH_DOC).
if(TARGET de_input)
    de_add_test(NAME glyphs SOURCES test_glyphs.c LIBS de_input de_test_support)
    if(TARGET test_glyphs)
        target_include_directories(test_glyphs PRIVATE "${DE_ROOT_DIR}/src")
        target_compile_definitions(test_glyphs PRIVATE
            DE_GLYPH_DOC="${DE_ROOT_DIR}/docs/input/glyph-ids.md")
    endif()
endif()

# DENG-606: real native focus/handoff coverage; no synthetic motion is hardware proof.
if(TARGET de_input AND TARGET de_tp_sdl3)
    de_add_test(NAME input_capture_window SOURCES test_capture_window.c
        LIBS de_input de_test_support de_tp_sdl3 LABELS unit window)
    if(TARGET test_input_capture_window)
        target_include_directories(test_input_capture_window PRIVATE "${DE_ROOT_DIR}/src")
    endif()
endif()

# These tests own OS keyboard focus. Parallel processes can steal focus from each other,
# including between the two cases in this executable (CTest launches one process per case).
# Keep the native assertions and deadlines intact; isolate the desktop resource instead.
if(TARGET test_input_capture_window AND
   NOT (CMAKE_CROSSCOMPILING AND NOT CMAKE_CROSSCOMPILING_EMULATOR))
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/test_input_capture_window_serial.cmake" [=[
if(EXISTS "${_de_tests}")
    file(STRINGS "${_de_tests}" _de_capture_adds REGEX "^add_test\\(")
    foreach(_de_line IN LISTS _de_capture_adds)
        if(_de_line MATCHES "^add_test\\(\\[==\\[([^]]+)\\]==\\]")
            set_tests_properties("${CMAKE_MATCH_1}" PROPERTIES RUN_SERIAL TRUE)
        endif()
    endforeach()
endif()
]=])
    set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES
                 "${CMAKE_CURRENT_BINARY_DIR}/test_input_capture_window_serial.cmake")
endif()

# DENG-887: touchscreen touches, pointer emulation, gestures and text input options.
if(TARGET de_input)
    de_add_test(NAME input_touch SOURCES test_touch.c LIBS de_input de_test_support)
    if(TARGET test_input_touch)
        target_include_directories(test_input_touch PRIVATE "${DE_ROOT_DIR}/src")
    endif()
endif()

# DENG-1238: the public injection API (de_input_inject_*), with the same frame semantics as
# platform events. The equivalence test reads the internal frame event list, so src/ is on the
# include path.
if(TARGET de_input)
    de_add_test(NAME input_inject_public SOURCES test_inject_public.c LIBS de_input de_test_support)
    if(TARGET test_input_inject_public)
        target_include_directories(test_input_inject_public PRIVATE "${DE_ROOT_DIR}/src")
    endif()
endif()

# DENG-961: native pen (pressure, tilt, hover, pointer emulation); synthetic DE_RAW_PEN events.
if(TARGET de_input)
    de_add_test(NAME input_pen SOURCES test_pen.c LIBS de_input de_test_support)
    if(TARGET test_input_pen)
        target_include_directories(test_input_pen PRIVATE "${DE_ROOT_DIR}/src")
    endif()
endif()
