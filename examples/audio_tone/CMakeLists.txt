# examples/audio_tone (DENG-892): a 440 Hz tone through de_audio, with the app lifecycle forwarded
# to de_audio_app_event(). The root CMakeLists.txt adds this directory when DE_BUILD_EXAMPLES is
# ON. On iOS it is audio_tone.app, the app of tools/ios/audio_smoke.sh.

if(NOT TARGET de_audio)
    return()
endif()

add_executable(audio_tone main.c)
target_link_libraries(audio_tone PRIVATE de_audio de_platform de_core de_build_flags)
set_target_properties(audio_tone PROPERTIES FOLDER "dengine/examples")

if(IOS)
    target_sources(audio_tone PRIVATE ios_fake.m)
    set_source_files_properties(ios_fake.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(audio_tone PRIVATE "-framework AVFoundation" "-framework Foundation")
    de_ios_bundle(audio_tone DISPLAY_NAME "Audio Tone")
    if(DE_IOS_SDK STREQUAL "iphonesimulator")
        add_custom_target(ios_audio_smoke
            COMMAND "${DE_ROOT_DIR}/tools/ios/audio_smoke.sh"
                    --app "$<TARGET_BUNDLE_DIR:audio_tone>"
                    --out "${CMAKE_BINARY_DIR}/ios-audio-smoke"
            DEPENDS audio_tone
            COMMENT "Smoke-testing audio_tone.app on an iPhone simulator"
            USES_TERMINAL
            VERBATIM)
    endif()
endif()

# A headless run on the null device: the tone plays for a second and the clock moves.
if(DE_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
    add_test(NAME example_audio_tone_null
             COMMAND audio_tone --headless --backend null --seconds 1)
    set_tests_properties(example_audio_tone_null PROPERTIES
        LABELS "example;audio"
        TIMEOUT 30
        PASS_REGULAR_EXPRESSION "audio_tone: done")
endif()
