# examples/packed_game (DENG-889, DENG-893): the packaging example. A game with its own cooked
# assets, built with de_add_game(ASSETS ...): on desktop a game library or executable with
# game.dpak in Release and Shipping (cmake/DeAddGame.cmake); on iOS and iPadOS packed_game.app,
# with its Info.plist, icon, launch screen and game.dpak cooked by the host tools in every build
# type (cmake/DeIos.cmake, cmake/DeHostTools.cmake; docs/building.md, "iOS packaging").

if(NOT TARGET de_gpu_shader)
    return() # DE_HEADLESS, or no shader module: nothing to load the shader with
endif()

de_add_game(NAME packed_game SOURCES packed_game.c
            GAME_TOML game.toml
            ASSETS assets.toml
            IOS_BUNDLE DISPLAY_NAME "Packed Game"
                       DEVICE_FAMILY both
                       ORIENTATIONS portrait landscape_left landscape_right
                       LAUNCH_STORYBOARD "${DE_ROOT_DIR}/cmake/ios/LaunchScreen.storyboard")
foreach(_pg packed_game packed_game_static)
    if(TARGET ${_pg})
        target_link_libraries(${_pg} PRIVATE de_build_flags)
    endif()
endforeach()

# Desktop Debug and Dev cook in-process from the game directory, so the sources go there too
# (as a game like VCC stages them). On iOS de_add_game copies the manifest into the bundle and
# the shader is in game.dpak.
if(NOT IOS)
    get_target_property(_pg_dir packed_game DE_GAME_DIR)
    configure_file(assets.toml "${_pg_dir}/assets.toml" COPYONLY)
    configure_file(shaders/tint.slang "${_pg_dir}/shaders/tint.slang" COPYONLY)
endif()

# The simulator smoke test (tools/ios/sim_smoke.sh): fresh iPhone and iPad simulators, a
# screenshot each, and the "shader ready" line, which only game.dpak can satisfy on iOS.
if(IOS AND DE_IOS_SDK STREQUAL "iphonesimulator")
    add_custom_target(packed_game_sim_smoke
        COMMAND "${DE_ROOT_DIR}/tools/ios/sim_smoke.sh"
                --app "$<TARGET_BUNDLE_DIR:packed_game>"
                --expect "packed_game: shader ready"
                --frames 300
                --out "${CMAKE_BINARY_DIR}/ios-sim-smoke/packed_game"
        DEPENDS packed_game
        COMMENT "Smoke-testing packed_game.app on iPhone and iPad simulators"
        USES_TERMINAL
        VERBATIM)
endif()
