# examples/ime_test (DENG-1002): a text-input test surface for the manual iOS keyboard and IME
# check of DENG-978. It runs on iOS (ime_test.app, ios-device-debug) and on the desktop. The
# logic that turns the IME composition into log events is ime_log.c, tested headless by
# tests/unit/ui/test_ime_log.c.
if(NOT TARGET de_ui OR NOT TARGET de_render)
    return()
endif()

de_add_game(NAME ime_test SOURCES ime_test.c ime_log.c
            GAME_TOML game.toml
            ASSETS assets.toml
            IOS_BUNDLE DISPLAY_NAME "IME Test"
                       DEVICE_FAMILY iphone
                       ORIENTATIONS portrait
                       LAUNCH_STORYBOARD "${DE_ROOT_DIR}/cmake/ios/LaunchScreen.storyboard")
foreach(_it ime_test ime_test_static)
    if(TARGET ${_it})
        target_link_libraries(${_it} PRIVATE de_build_flags)
        # Desktop: the font is cooked in-process from the checkout (as examples/terminal_demo).
        # iOS: it comes from game.dpak in the bundle.
        if(NOT IOS)
            target_compile_definitions(${_it} PRIVATE "IME_TEST_ROOT=\"${DE_ROOT_DIR}\"")
        endif()
    endif()
endforeach()
