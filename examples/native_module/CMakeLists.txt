# examples/native_module (DENG-988): a game with its own Objective-C module, through
# de_ios_native() (cmake/DeIos.cmake) and the de_native.h registry. On iOS native_module.app
# links ios/device_info.m (UIKit), merges ios/Info-extra.plist into its Info.plist and opens for
# nativemod:// URLs. On desktop the same game code runs without the module.
# Guide: docs/ios/native-modules.md.

de_add_game(NAME native_module SOURCES native_module.c
            IOS_BUNDLE DISPLAY_NAME "Native Module")
foreach(_nm native_module native_module_static)
    if(TARGET ${_nm})
        target_link_libraries(${_nm} PRIVATE de_build_flags)
    endif()
endforeach()

# iOS only; a no-op elsewhere. After de_add_game, so `native_module` is the app's executable.
de_ios_native(native_module
              SOURCES ios/device_info.m
              FRAMEWORKS UIKit Foundation
              INFO_PLIST_FRAGMENTS ios/Info-extra.plist
              URL_SCHEMES nativemod)
