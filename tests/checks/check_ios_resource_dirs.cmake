# DENG-916: build check of de_ios_bundle(RESOURCE_DIRS). Configures and builds a tiny iOS simulator
# bundle with the real toolchain and cmake/DeIos.cmake, then checks that nested files are in the
# .app, that RESOURCES still land flat, and that the ad hoc signature is valid (signing is the last
# step, so the copies must be inside it). Nothing is launched: no simulator, no UI. Script mode.
# Inputs: DE_ROOT_DIR, DE_TEST_DIR, DE_GENERATOR_PROGRAM (ninja, optional).
cmake_minimum_required(VERSION 3.25)
if(NOT CMAKE_HOST_APPLE)
    message(STATUS "ios_resource_dirs: SKIPPED (needs macOS)")
    return()
endif()
execute_process(COMMAND xcrun --sdk iphonesimulator --show-sdk-path
                RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)
if(DE_GENERATOR_PROGRAM MATCHES "ninja")
    set(ninja "${DE_GENERATOR_PROGRAM}")
else()
    find_program(ninja NAMES ninja)
endif()
if(NOT rc EQUAL 0 OR NOT ninja)
    message(STATUS "ios_resource_dirs: SKIPPED (needs the iphonesimulator SDK and ninja)")
    return()
endif()

file(REMOVE_RECURSE "${DE_TEST_DIR}")
set(src "${DE_TEST_DIR}/src")
set(bld "${DE_TEST_DIR}/build")
file(MAKE_DIRECTORY "${src}/data/strings" "${src}/assets/ui/icons" "${DE_TEST_DIR}/abs/staged")
file(WRITE "${src}/data/layout.toml" "a = 1\n")
file(WRITE "${src}/data/strings/en.toml" "hello = \"hi\"\n")
file(WRITE "${src}/assets/ui/icons/x.txt" "x\n")
file(WRITE "${src}/flat.txt" "flat\n")
file(WRITE "${DE_TEST_DIR}/abs/staged/abs.txt" "abs\n")
file(WRITE "${src}/main.c" "int main(void) { return 0; }\n")
file(WRITE "${src}/CMakeLists.txt" "
cmake_minimum_required(VERSION 3.25)
project(rd C)
include(\"${DE_ROOT_DIR}/cmake/DeIos.cmake\")
add_executable(rd MACOSX_BUNDLE main.c)
de_ios_bundle(rd ASSET_CATALOG NONE RESOURCES flat.txt
              RESOURCE_DIRS data assets/ui \"${DE_TEST_DIR}/abs/staged\")
")

set(log "${DE_TEST_DIR}/log.txt")
foreach(step
        "configure|${CMAKE_COMMAND};-G;Ninja;-S;${src};-B;${bld};-DCMAKE_MAKE_PROGRAM=${ninja};-DCMAKE_TOOLCHAIN_FILE=${DE_ROOT_DIR}/cmake/toolchains/ios-simulator-arm64.cmake"
        "build|${CMAKE_COMMAND};--build;${bld}")
    string(REGEX MATCH "^([a-z]+)\\|(.*)$" _ "${step}")
    execute_process(COMMAND ${CMAKE_MATCH_2} RESULT_VARIABLE rc
                    OUTPUT_FILE "${log}" ERROR_FILE "${log}")
    if(NOT rc EQUAL 0)
        file(READ "${log}" text)
        message(FATAL_ERROR "ios_resource_dirs: ${CMAKE_MATCH_1} failed (${rc})\n${text}")
    endif()
endforeach()

set(app "${bld}/rd.app")
foreach(f flat.txt data/layout.toml data/strings/en.toml assets/ui/icons/x.txt staged/abs.txt)
    if(NOT EXISTS "${app}/${f}")
        message(FATAL_ERROR "ios_resource_dirs: ${f} is missing from rd.app")
    endif()
endforeach()
# A directory keeps its relative path, never flattened to the bundle root.
foreach(f layout.toml en.toml x.txt abs.txt)
    if(EXISTS "${app}/${f}")
        message(FATAL_ERROR "ios_resource_dirs: ${f} was flattened to the bundle root")
    endif()
endforeach()
# Signing is the last step: the copied files are covered by the signature.
execute_process(COMMAND codesign --verify --strict "${app}" RESULT_VARIABLE rc
                OUTPUT_VARIABLE out ERROR_VARIABLE out)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "ios_resource_dirs: rd.app does not verify after the copy: ${out}")
endif()
message(STATUS "ios_resource_dirs: OK")
