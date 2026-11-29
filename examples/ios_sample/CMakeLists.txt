# examples/ios_sample (DENG-891): the iOS and iPadOS sample game. Touch, a HUD inside the safe
# area, rotation, audio and a cooked game.dpak, in one game built with de_add_game: on iOS
# ios_sample.app (iPhone and iPad); on desktop a game library or executable, which runs with the
# same code (no touch injection, and rotation requests do nothing on a desktop window).
# tools/ios/run_sim_tests.sh runs it on simulators through the `ios-sim` CTest label below.

if(NOT TARGET de_gpu_shader)
    return() # DE_HEADLESS, or no shader module
endif()

de_add_game(NAME ios_sample SOURCES ios_sample.c touch_inject.c sample_texture.c
            GAME_TOML game.toml
            ASSETS assets.toml
            IOS_BUNDLE DISPLAY_NAME "iOS Sample"
                       DEVICE_FAMILY both
                       LAUNCH_STORYBOARD "${DE_ROOT_DIR}/cmake/ios/LaunchScreen.storyboard")
foreach(_is ios_sample ios_sample_static)
    if(TARGET ${_is})
        target_link_libraries(${_is} PRIVATE de_build_flags)
        if(IOS)
            target_link_libraries(${_is} PRIVATE de_tp_sdl3) # touch_inject.c: SDL internals
            # DENG-895: load the ASTC texture of game.dpak (sample_texture.c).
            target_compile_definitions(${_is} PRIVATE IOS_SAMPLE_TEXTURE=1)
        endif()
    endif()
endforeach()

# Desktop Debug and Dev cook in-process from the game directory (as examples/packed_game).
if(NOT IOS)
    get_target_property(_is_dir ios_sample DE_GAME_DIR)
    configure_file(assets.toml "${_is_dir}/assets.toml" COPYONLY)
    configure_file(shaders/rect.slang "${_is_dir}/shaders/rect.slang" COPYONLY)
endif()

# The simulator tests (label ios-sim). They need booted simulators: tools/ios/run_sim_tests.sh
# creates them and passes their UDIDs in DE_IOS_SIM_UDIDS ("<iPhone>;<iPad>"). Without it each
# script creates and deletes its own. RESOURCE_LOCK: one app on the simulators at a time. They are
# added at the end of the top-level directory, once every example target exists.
if(IOS AND DE_IOS_SDK STREQUAL "iphonesimulator")
    function(_de_ios_sample_sim_tests)
        set(_tools "${DE_ROOT_DIR}/tools/ios")
        set(_out "${CMAKE_BINARY_DIR}/ios-sim-tests")
        set(_app "$<TARGET_BUNDLE_DIR:ios_sample>")
        # DENG-907: each smoke test runs under tools/ios/sim_guard.sh, which turns a hang into a
        # FAIL after _limit seconds (HANG.txt in the test's output directory, the app terminated).
        # The CTest TIMEOUT below is only the backstop for the guard itself.
        set(_guard "${_tools}/sim_guard.sh")
        set(_limit 300)
        # Launch, the cooked shader from game.dpak, the safe-area HUD and an injected tap on the
        # button (the tap reaches the game through SDL, de_input and de_gestures).
        add_test(NAME ios_sim.ios_sample.launch_touch
                 COMMAND "${_guard}" --limit ${_limit} -- "${_tools}/sim_smoke.sh" --app "${_app}" --frames 360
                         --args "+sample.tap 120" --expect "ios_sample: button pressed (1)"
                         --out "${_out}/launch_touch")
        # Rotation: landscape at frame 600, portrait at 1200; a screenshot of each.
        add_test(NAME ios_sim.ios_sample.rotate
                 COMMAND "${_guard}" --limit ${_limit} -- "${_tools}/sim_smoke.sh" --app "${_app}" --frames 1900 --rotate 600
                         --args "+sample.rotate 600" --timeout 180
                         --expect "ios_sample: done .*rotations 2" --out "${_out}/rotate")
        # Background and foreground through simctl.
        add_test(NAME ios_sim.ios_sample.lifecycle
                 COMMAND "${_guard}" --limit ${_limit} -- "${_tools}/lifecycle_smoke.sh" --app "${_app}" --out "${_out}/lifecycle")
        # The iOS pack's texture is ASTC and the simulator GPU takes it (DENG-895).
        add_test(NAME ios_sim.ios_sample.astc_texture
                 COMMAND "${_guard}" --limit ${_limit} -- "${_tools}/sim_smoke.sh" --app "${_app}" --frames 240
                         --expect "ios_sample: texture ready: ASTC_4X4_SRGB"
                         --out "${_out}/astc_texture")
        set(_tests ios_sim.ios_sample.launch_touch ios_sim.ios_sample.rotate
                   ios_sim.ios_sample.lifecycle ios_sim.ios_sample.astc_texture)
        if(TARGET hello_triangle)
            add_test(NAME ios_sim.hello_triangle
                     COMMAND "${_guard}" --limit ${_limit} -- "${_tools}/sim_smoke.sh" --app "$<TARGET_BUNDLE_DIR:hello_triangle>"
                             --out "${_out}/hello_triangle")
            list(APPEND _tests ios_sim.hello_triangle)
        endif()
        if(TARGET packed_game)
            add_test(NAME ios_sim.packed_game
                     COMMAND "${_guard}" --limit ${_limit} -- "${_tools}/sim_smoke.sh" --app "$<TARGET_BUNDLE_DIR:packed_game>"
                             --frames 300 --expect "packed_game: shader ready"
                             --out "${_out}/packed_game")
            list(APPEND _tests ios_sim.packed_game)
        endif()
        if(TARGET audio_tone)
            add_test(NAME ios_sim.audio_tone
                     COMMAND "${_guard}" --limit ${_limit} -- "${_tools}/audio_smoke.sh" --app "$<TARGET_BUNDLE_DIR:audio_tone>"
                             --out "${_out}/audio_tone")
            list(APPEND _tests ios_sim.audio_tone)
        endif()
        set_tests_properties(${_tests} PROPERTIES LABELS "ios-sim" RESOURCE_LOCK ios-sim
                                                  TIMEOUT 900)
    endfunction()
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _de_ios_sample_sim_tests)
endif()
