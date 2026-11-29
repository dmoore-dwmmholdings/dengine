# DeHostTools.cmake: host tools in a cross build (DENG-893).
#
# A cross build (the iOS presets) cannot run what it builds, so it has no cooker: Slang and the
# cook tools run on the build host only. It imports them from a host build directory instead,
# DE_HOST_TOOLS_DIR (the iOS presets set build/dev: any macOS build directory that has built
# de-cook and de-engine-shaders, for example `cmake --build --preset dev --target de-cook
# de_engine_shaders_tool`).
#
# de_host_tool(<var> <program>)
#   Sets <var> to the host <program> (de-cook, de-engine-shaders) in DE_HOST_TOOLS_DIR, or to
#   "" when there is none. Looks in <dir>, <dir>/tools/cook, <dir>/tools/engine_shaders and
#   <dir>/bin, on the build host only (never in the target SDK).
#
# DE_HOST_COOK_ENV (a list, global)
#   The command prefix that runs a host tool so that its Metal output is for this build's
#   target: on iOS `cmake -E env SDKROOT=<iphoneos|iphonesimulator SDK>
#   IPHONEOS_DEPLOYMENT_TARGET=<CMAKE_OSX_DEPLOYMENT_TARGET>`. Slang runs the Metal compiler
#   without a target triple, so the compiler takes the platform from SDKROOT and the deployment
#   target from the environment: the metallib is `air64-apple-ios17.0.0` (device) or
#   `...-simulator` (simulator), not macOS. Empty on every other platform.
#   The cook cache key holds the platform (ios, ios-simulator) and, for iOS, the deployment
#   target (DENG-895), but not SDKROOT, so a cross build still uses its own cache directory per
#   SDK (in its binary dir), never the host build's.
include_guard(GLOBAL)

set(DE_HOST_TOOLS_DIR "" CACHE PATH
    "Cross builds (iOS): a host (macOS) build directory with de-cook and de-engine-shaders")

function(de_host_tool var program)
    set(${var} "" PARENT_SCOPE)
    if(NOT DE_HOST_TOOLS_DIR)
        return()
    endif()
    string(MAKE_C_IDENTIFIER "DE__HOST_TOOL_${program}" cache_var)
    find_program(${cache_var} ${program} PATHS "${DE_HOST_TOOLS_DIR}"
                 PATH_SUFFIXES tools/cook tools/engine_shaders bin
                 NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    if(${cache_var})
        set(${var} "${${cache_var}}" PARENT_SCOPE)
    else()
        unset(${cache_var} CACHE) # look again on the next configure (the host build may follow)
    endif()
endfunction()

set(DE_HOST_COOK_ENV "")
if(IOS AND DE_IOS_SDK)
    execute_process(COMMAND xcrun --sdk "${DE_IOS_SDK}" --show-sdk-path
                    OUTPUT_VARIABLE _de_ht_sdk OUTPUT_STRIP_TRAILING_WHITESPACE
                    RESULT_VARIABLE _de_ht_rc ERROR_QUIET)
    if(NOT _de_ht_rc EQUAL 0 OR NOT IS_DIRECTORY "${_de_ht_sdk}")
        message(FATAL_ERROR "DeHostTools: `xcrun --sdk ${DE_IOS_SDK} --show-sdk-path` failed")
    endif()
    set(DE_HOST_COOK_ENV "${CMAKE_COMMAND}" -E env --unset=MACOSX_DEPLOYMENT_TARGET
        "SDKROOT=${_de_ht_sdk}" "IPHONEOS_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}")
    unset(_de_ht_sdk)
    unset(_de_ht_rc)
endif()
set(DE_HOST_COOK_ENV "${DE_HOST_COOK_ENV}" CACHE INTERNAL
    "DENG-893: the env prefix that makes host-cooked metallibs target this build's SDK")
