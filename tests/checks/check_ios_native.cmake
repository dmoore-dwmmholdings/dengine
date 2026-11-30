# DENG-988: de_ios_native() and tools/ios/merge_plist.py. Script mode.
#   1. merge_plist.py on its own (every host with Python 3): the merge rules, URL schemes, bad
#      input, and no rewrite when nothing changes.
#   2. macOS with the iphonesimulator SDK and ninja: configures and builds a tiny simulator app
#      whose de_ios_native() call comes after de_ios_bundle(), then checks the Info.plist keys, the
#      URL scheme, the linked frameworks (one weak) and the ARC flag. Nothing is launched.
# Inputs: DE_ROOT_DIR, DE_TEST_DIR, DE_GENERATOR_PROGRAM (ninja, optional).
cmake_minimum_required(VERSION 3.28)
find_program(py NAMES python3 python)
if(NOT py)
    message(STATUS "ios_native_modules: SKIPPED (needs Python 3)")
    return()
endif()
set(tool "${DE_ROOT_DIR}/tools/ios/merge_plist.py")
file(REMOVE_RECURSE "${DE_TEST_DIR}")
file(MAKE_DIRECTORY "${DE_TEST_DIR}")

function(fail msg)
    message(FATAL_ERROR "ios_native_modules: ${msg}")
endfunction()

# Runs merge_plist.py; `rc` and `out` in the caller.
function(merge)
    execute_process(COMMAND "${py}" -B "${tool}" ${ARGN} RESULT_VARIABLE r
                    OUTPUT_VARIABLE o ERROR_VARIABLE o)
    set(rc "${r}" PARENT_SCOPE)
    set(out "${o}" PARENT_SCOPE)
endfunction()

# Prints a Python expression over the plist `p` (loaded with plistlib).
function(plist_eval var file expr)
    execute_process(COMMAND "${py}" -B -c
        "import plistlib,sys,json; p=plistlib.load(open(sys.argv[1],'rb')); print(json.dumps(${expr}))"
        "${file}" RESULT_VARIABLE r OUTPUT_VARIABLE o ERROR_VARIABLE e
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT r EQUAL 0)
        fail("cannot read ${file}: ${e}")
    endif()
    set(${var} "${o}" PARENT_SCOPE)
endfunction()

function(expect file expr want)
    plist_eval(got "${file}" "${expr}")
    if(NOT got STREQUAL want)
        fail("${expr} in ${file}: got ${got}, want ${want}")
    endif()
endfunction()

set(xml_head "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n")
set(base "${DE_TEST_DIR}/Info.plist")
file(WRITE "${base}" "${xml_head}<dict>
<key>CFBundleIdentifier</key><string>com.example.game</string>
<key>UIRequiresFullScreen</key><false/>
<key>LSApplicationQueriesSchemes</key><array><string>a</string></array>
<key>UIApplicationSceneManifest</key><dict><key>UIApplicationSupportsMultipleScenes</key><false/></dict>
</dict></plist>\n")
file(WRITE "${DE_TEST_DIR}/f1.plist" "${xml_head}<dict>
<key>NSCameraUsageDescription</key><string>Scans cards.</string>
<key>UIRequiresFullScreen</key><true/>
<key>LSApplicationQueriesSchemes</key><array><string>a</string><string>b</string></array>
<key>UIApplicationSceneManifest</key><dict><key>Extra</key><integer>3</integer></dict>
</dict></plist>\n")
file(WRITE "${DE_TEST_DIR}/f2.plist" "${xml_head}<dict>
<key>LSApplicationQueriesSchemes</key><array><string>c</string></array>
</dict></plist>\n")

merge("${base}" --fragment "${DE_TEST_DIR}/f1.plist" "--fragment=${DE_TEST_DIR}/f2.plist"
      --url-scheme mygame "--url-scheme=mygame-dev" --url-scheme mygame)
if(NOT rc EQUAL 0)
    fail("merge failed: ${out}")
endif()
expect("${base}" "p['NSCameraUsageDescription']" "\"Scans cards.\"")
expect("${base}" "p['UIRequiresFullScreen']" "true")
expect("${base}" "p['LSApplicationQueriesSchemes']" "[\"a\", \"b\", \"c\"]")
expect("${base}" "p['UIApplicationSceneManifest']"
       "{\"UIApplicationSupportsMultipleScenes\": false, \"Extra\": 3}")
expect("${base}" "p['CFBundleURLTypes']"
       "[{\"CFBundleURLName\": \"com.example.game\", \"CFBundleURLSchemes\": [\"mygame\", \"mygame-dev\"]}]")

# Merging the same input again changes nothing, and the file is not rewritten.
file(TIMESTAMP "${base}" t0 "%s")
file(READ "${base}" before)
execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 1.1)
merge("${base}" --fragment "${DE_TEST_DIR}/f1.plist" --url-scheme mygame --url-scheme mygame-dev)
file(READ "${base}" after)
file(TIMESTAMP "${base}" t1 "%s")
if(NOT rc EQUAL 0 OR NOT before STREQUAL after OR NOT t0 STREQUAL t1)
    fail("a second identical merge changed or rewrote the file (${rc}) ${out}")
endif()

# Bad input fails with a message.
file(WRITE "${DE_TEST_DIR}/bad.plist" "not a plist")
foreach(args "--url-scheme;9bad" "--url-scheme;a b" "--fragment;${DE_TEST_DIR}/bad.plist"
             "--fragment;${DE_TEST_DIR}/missing.plist")
    merge("${base}" ${args})
    if(rc EQUAL 0 OR NOT out MATCHES "merge_plist: ")
        fail("merge_plist.py ${args} should fail with a message (rc ${rc}): ${out}")
    endif()
endforeach()
message(STATUS "ios_native_modules: merge_plist OK")

# ---- 2. A simulator app built with de_ios_native() ---------------------------------------------
if(NOT CMAKE_HOST_APPLE)
    message(STATUS "ios_native_modules: build part SKIPPED (needs macOS)")
    message(STATUS "ios_native_modules: OK")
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
    message(STATUS "ios_native_modules: build part SKIPPED (needs the iphonesimulator SDK and ninja)")
    message(STATUS "ios_native_modules: OK")
    return()
endif()

set(src "${DE_TEST_DIR}/src")
set(bld "${DE_TEST_DIR}/build")
file(MAKE_DIRECTORY "${src}/native")
file(WRITE "${src}/main.c" "int nm_answer(void);\nint main(void) { return nm_answer() == 42 ? 0 : 1; }\n")
file(WRITE "${src}/native/answer.m" "#import <Foundation/Foundation.h>
#if !__has_feature(objc_arc)
#error de_ios_native must build .m files with ARC
#endif
int nm_answer(void) { NSNumber *n = @42; return (int)n.integerValue; }
")
file(COPY_FILE "${DE_TEST_DIR}/f1.plist" "${src}/native/keys.plist")
file(WRITE "${src}/CMakeLists.txt" "
cmake_minimum_required(VERSION 3.28)
project(nm C OBJC)
include(\"${DE_ROOT_DIR}/cmake/DeIos.cmake\")
add_executable(nm MACOSX_BUNDLE main.c)
de_ios_bundle(nm ASSET_CATALOG NONE BUNDLE_ID com.example.nm)
# After de_ios_bundle on purpose: the Info.plist reads the properties at generate time.
de_ios_native(nm SOURCES native/answer.m FRAMEWORKS Foundation WEAK_FRAMEWORKS GameKit
              INFO_PLIST_FRAGMENTS native/keys.plist URL_SCHEMES nmgame)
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
        fail("${CMAKE_MATCH_1} failed (${rc})\n${text}")
    endif()
endforeach()

set(app "${bld}/nm.app")
expect("${app}/Info.plist" "p['NSCameraUsageDescription']" "\"Scans cards.\"")
expect("${app}/Info.plist" "p['UIRequiresFullScreen']" "true")
expect("${app}/Info.plist" "p['CFBundleURLTypes']"
       "[{\"CFBundleURLName\": \"com.example.nm\", \"CFBundleURLSchemes\": [\"nmgame\"]}]")
# The template's keys are still there, and the DT* keys merged after the fragments.
expect("${app}/Info.plist" "p['CFBundleIdentifier']" "\"com.example.nm\"")
expect("${app}/Info.plist" "'DTPlatformName' in p" "true")

execute_process(COMMAND xcrun otool -l "${app}/nm" OUTPUT_VARIABLE lc RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    fail("otool -l failed")
endif()
if(NOT lc MATCHES "LC_LOAD_WEAK_DYLIB[^\n]*\n[^\n]*\n[^\n]*name [^\n]*GameKit.framework")
    fail("GameKit is not weakly linked")
endif()
if(NOT lc MATCHES "LC_LOAD_DYLIB[^\n]*\n[^\n]*\n[^\n]*name [^\n]*Foundation.framework")
    fail("Foundation is not linked")
endif()

# Info.plist follows a fragment edit.
file(WRITE "${src}/native/keys.plist" "${xml_head}<dict>
<key>NSCameraUsageDescription</key><string>Changed.</string>
</dict></plist>\n")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${bld}" RESULT_VARIABLE rc
                OUTPUT_FILE "${log}" ERROR_FILE "${log}")
if(NOT rc EQUAL 0)
    file(READ "${log}" text)
    fail("rebuild failed (${rc})\n${text}")
endif()
expect("${app}/Info.plist" "p['NSCameraUsageDescription']" "\"Changed.\"")
message(STATUS "ios_native_modules: OK")
