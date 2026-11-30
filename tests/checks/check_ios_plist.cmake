# DENG-897 (and DENG-1088, the local network keys): configure-time check of the iOS Info.plist keys that come from game.toml [window]
# (requires_fullscreen, orientations) and the de_ios_bundle() overrides. Runs in script mode:
# it includes cmake/DeIos.cmake, resolves the keys, configures the real cmake/ios/Info.plist.in
# and checks the text. Inputs: DE_ROOT_DIR, DE_TEST_DIR.
cmake_minimum_required(VERSION 3.25)
include("${DE_ROOT_DIR}/cmake/DeIos.cmake")

set(DE_IOS_EXECUTABLE t)
set(DE_IOS_BUNDLE_ID com.dengine.t)
set(DE_IOS_DISPLAY_NAME t)
set(DE_IOS_VERSION 1)
set(DE_IOS_BUILD_NUMBER 1)
set(DE_IOS_PLATFORM_NAME iPhoneSimulator)
set(DE_IOS_MIN_OS 16.0)
set(DE_IOS_DEVICE_FAMILY_XML "<integer>1</integer>")
set(DE_IOS_LAUNCH_XML "")
set(DE_IOS_LOCAL_NETWORK_XML "")

file(REMOVE_RECURSE "${DE_TEST_DIR}")
file(MAKE_DIRECTORY "${DE_TEST_DIR}")
set(_n 0)

# check(<toml text, or NONE> <extra de__ios_window_plist args, as one string> expectations...)
# Each expectation is "fullscreen=yes|no", "phone=<names>" or "ipad=<names>" (names: P PD LL LR).
function(check name toml args)
    math(EXPR n "${_n} + 1")
    set(_n ${n} PARENT_SCOPE)
    set(toml_arg "")
    if(NOT toml STREQUAL "NONE")
        set(f "${DE_TEST_DIR}/${n}.toml")
        file(WRITE "${f}" "${toml}")
        set(toml_arg GAME_TOML "${f}")
    endif()
    de__ios_window_plist(t ${toml_arg} ${args})
    configure_file("${DE_ROOT_DIR}/cmake/ios/Info.plist.in" "${DE_TEST_DIR}/${n}.plist" @ONLY)
    file(READ "${DE_TEST_DIR}/${n}.plist" plist)
    foreach(e IN LISTS ARGN)
        string(REGEX MATCH "^([a-z]+)=(.*)$" _ "${e}")
        set(kind "${CMAKE_MATCH_1}")
        set(want "${CMAKE_MATCH_2}")
        if(kind STREQUAL "fullscreen")
            string(FIND "${plist}" "<key>UIRequiresFullScreen</key>" at)
            if((want STREQUAL "yes" AND at EQUAL -1) OR (want STREQUAL "no" AND NOT at EQUAL -1))
                message(FATAL_ERROR "${name}: UIRequiresFullScreen should be ${want}\n${plist}")
            endif()
        else()
            if(kind STREQUAL "phone")
                set(key "<key>UISupportedInterfaceOrientations</key>")
            else()
                set(key "<key>UISupportedInterfaceOrientations~ipad</key>")
            endif()
            string(REGEX MATCH "${key}[ \t\n]*<array>([^\n]*)</array>" _ "${plist}")
            set(got "${CMAKE_MATCH_1}")
            string(REGEX REPLACE "<string>UIInterfaceOrientation([A-Za-z]*)</string>" "\\1;" got "${got}")
            list(REMOVE_ITEM got "")
            list(SORT got)
            string(REPLACE "," ";" want "${want}")
            list(SORT want)
            if(NOT got STREQUAL want)
                message(FATAL_ERROR "${name}: ${kind} orientations '${got}', expected '${want}'")
            endif()
        endif()
    endforeach()
    # A well formed plist, where plutil exists (macOS).
    find_program(_plutil plutil)
    if(_plutil)
        execute_process(COMMAND "${_plutil}" -lint -s "${DE_TEST_DIR}/${n}.plist"
                        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
        if(NOT rc EQUAL 0)
            message(FATAL_ERROR "${name}: plutil -lint failed: ${out}")
        endif()
    endif()
    message(STATUS "ok: ${name}")
endfunction()

set(P Portrait)
set(ALL "Portrait,PortraitUpsideDown,LandscapeLeft,LandscapeRight")
set(PHONE_DEFAULT "Portrait,LandscapeLeft,LandscapeRight")

# The default: no game.toml, no arguments. Multitasking on, the DE_IOS_* lists.
check(default NONE "" fullscreen=no phone=${PHONE_DEFAULT} ipad=${ALL})
# A game.toml with no [window] keys: the same.
check(toml_empty "[game]\nname = \"x\"\n" "" fullscreen=no phone=${PHONE_DEFAULT} ipad=${ALL})
# requires_fullscreen = true (a comment and other keys around it).
check(fullscreen "[window]\nwidth = 800 # w\nrequires_fullscreen = true # keep\n\n[timing]\nfixed_hz = 60\n" ""
      fullscreen=yes phone=${PHONE_DEFAULT} ipad=${ALL})
# A key outside [window] does not count.
check(other_section "[game]\nrequires_fullscreen = true\norientations = [\"portrait\"]\n[window]\nwidth = 1\n" ""
      fullscreen=no phone=${PHONE_DEFAULT} ipad=${ALL})
# The shorthand landscape, alone and as a string.
check(landscape "[window]\norientations = \"landscape\"\n" ""
      fullscreen=no phone=LandscapeLeft,LandscapeRight ipad=LandscapeLeft,LandscapeRight)
check(landscape_array "[window]\norientations = [\"landscape\"]\n" ""
      fullscreen=no phone=LandscapeLeft,LandscapeRight ipad=LandscapeLeft,LandscapeRight)
# The shorthand all, also mixed with names and over several lines.
check(all "[window]\norientations = \"all\"\n" "" fullscreen=no phone=${ALL} ipad=${ALL})
check(mixed "[window]\norientations = [\n  \"portrait\", # up\n  \"landscape\",\n]\n" ""
      fullscreen=no phone=Portrait,LandscapeLeft,LandscapeRight ipad=Portrait,LandscapeLeft,LandscapeRight)
# Arguments override game.toml, in both directions, and take the shorthands.
check(arg_overrides "[window]\nrequires_fullscreen = true\norientations = \"all\"\n"
      "REQUIRES_FULLSCREEN;OFF;ORIENTATIONS;landscape;IPAD_ORIENTATIONS;portrait"
      fullscreen=no phone=LandscapeLeft,LandscapeRight ipad=Portrait)
check(arg_fullscreen NONE "REQUIRES_FULLSCREEN;ON;ORIENTATIONS;all" fullscreen=yes phone=${ALL} ipad=${ALL})

# DENG-1088: the local network keys of de_ios_bundle(LAN_DISCOVERY ...).
de__ios_window_plist(t)
function(check_lan name args)
    math(EXPR n "${_n} + 1")
    set(_n ${n} PARENT_SCOPE)
    de__ios_local_network_plist(t "My Game" ${args})
    configure_file("${DE_ROOT_DIR}/cmake/ios/Info.plist.in" "${DE_TEST_DIR}/${n}.plist" @ONLY)
    file(READ "${DE_TEST_DIR}/${n}.plist" plist)
    foreach(e IN LISTS ARGN)
        if(e MATCHES "^!(.*)$")
            string(FIND "${plist}" "${CMAKE_MATCH_1}" at)
            if(NOT at EQUAL -1)
                message(FATAL_ERROR "${name}: unexpected '${CMAKE_MATCH_1}'\n${plist}")
            endif()
        else()
            string(FIND "${plist}" "${e}" at)
            if(at EQUAL -1)
                message(FATAL_ERROR "${name}: missing '${e}'\n${plist}")
            endif()
        endif()
    endforeach()
    find_program(_plutil plutil)
    if(_plutil)
        execute_process(COMMAND "${_plutil}" -lint -s "${DE_TEST_DIR}/${n}.plist"
                        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
        if(NOT rc EQUAL 0)
            message(FATAL_ERROR "${name}: plutil -lint failed: ${out}")
        endif()
    endif()
    message(STATUS "ok: ${name}")
endfunction()
check_lan(lan_off "" "!NSLocalNetworkUsageDescription" "!NSBonjourServices")
check_lan(lan_default "LAN_DISCOVERY"
          "<key>NSLocalNetworkUsageDescription</key>"
          "<string>My Game finds and hosts games on your local network.</string>"
          "<key>NSBonjourServices</key>" "<string>_dengine-lan._udp</string>")
check_lan(lan_custom "LOCAL_NETWORK_USAGE;Play with friends <nearby> & more;BONJOUR_SERVICES;_a-game._udp;_b._tcp"
          "Play with friends &lt;nearby&gt; &amp; more" "<string>_a-game._udp</string>"
          "<string>_b._tcp</string>" "!_dengine-lan._udp")
message(STATUS "check_ios_plist: all ${_n} cases passed")
