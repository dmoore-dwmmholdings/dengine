# ios-common.cmake: shared part of the iOS and iPadOS toolchains (DENG-885). Do not use this file
# directly: use ios-arm64.cmake (device) or ios-simulator-arm64.cmake (simulator), which set
# DE_IOS_SDK first.
#
# CMake's own iOS support (CMAKE_SYSTEM_NAME iOS) with the Ninja generator, the same generator as
# every other preset: the build stays single-config, so de_add_game(ASSETS) cooking and the
# CMAKE_BUILD_TYPE based build types (Dev, Shipping) work unchanged. Executables marked
# MACOSX_BUNDLE become flat iOS .app bundles (de_add_game does this on iOS). Signing for a device
# is DENG-890; simulator bundles get an ad-hoc signature after the link (cmake/DeIos.cmake).
#
# This is a cross build: the build host cannot run what it builds, so tools (de-cook, Slang),
# tests and the in-process cooker are off in the iOS presets. Cooked shaders and assets come from
# a host build, named by DE_HOST_TOOLS_DIR (docs/building.md, "iOS and iPadOS").
if(NOT DEFINED DE_IOS_SDK)
    message(FATAL_ERROR "ios-common.cmake: use ios-arm64.cmake or ios-simulator-arm64.cmake")
endif()

set(CMAKE_SYSTEM_NAME iOS)
set(CMAKE_OSX_SYSROOT "${DE_IOS_SDK}" CACHE STRING "iOS SDK: iphoneos or iphonesimulator")
# Apple Silicon only: arm64 devices, and the arm64 simulator on Apple Silicon Macs. Intel Macs
# are out of scope (DENG-2 Q3), so there is no x86_64 simulator slice.
set(CMAKE_OSX_ARCHITECTURES "arm64" CACHE STRING "iOS target architecture (arm64 only)")
# iOS 17: Metal Shading Language 3.1 (the engine's metal sources use -std=metal3.1) and Metal 3
# devices (A13 and later, M1 iPads).
set(CMAKE_OSX_DEPLOYMENT_TARGET "17.0" CACHE STRING "Minimum iOS / iPadOS version")
# Both device families in one bundle: 1 = iPhone, 2 = iPad (UIDeviceFamily in Info.plist).
set(DE_IOS_DEVICE_FAMILY "1,2" CACHE STRING "UIDeviceFamily: 1 iPhone, 2 iPad")
set(DE_IOS_SDK "${DE_IOS_SDK}" CACHE INTERNAL "iphoneos or iphonesimulator")

# CMake's try_compile for iOS links an executable, which would need a bundle and signing; a
# static library is enough to check the compiler.
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

# The Xcode toolchain's Apple Clang (xcrun), as in macos-arm64.cmake.
foreach(_de_lang_tool IN ITEMS "C;clang" "CXX;clang++")
    list(GET _de_lang_tool 0 _de_lang)
    list(GET _de_lang_tool 1 _de_tool)
    if(NOT DEFINED CMAKE_${_de_lang}_COMPILER)
        execute_process(COMMAND xcrun --sdk "${DE_IOS_SDK}" --find ${_de_tool}
            OUTPUT_VARIABLE _de_path OUTPUT_STRIP_TRAILING_WHITESPACE
            RESULT_VARIABLE _de_rc ERROR_QUIET)
        if(_de_rc EQUAL 0 AND EXISTS "${_de_path}")
            set(CMAKE_${_de_lang}_COMPILER "${_de_path}")
            set(CMAKE_OBJ${_de_lang}_COMPILER "${_de_path}")
        endif()
    endif()
endforeach()
unset(_de_lang_tool)
unset(_de_lang)
unset(_de_tool)
unset(_de_path)
unset(_de_rc)

# Find libraries and headers in the iOS SDK only, programs on the build host.
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
