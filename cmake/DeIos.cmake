# DeIos.cmake: iOS and iPadOS app bundles (DENG-885, DENG-886, DENG-889).
#
# de_ios_bundle(<target>
#               [DISPLAY_NAME <name>]
#               [BUNDLE_ID <reverse.dns.id>]
#               [VERSION <x.y.z>] [BUILD_NUMBER <n>]
#               [DEVICE_FAMILY iphone|ipad|both]
#               [ORIENTATIONS <o>...] [IPAD_ORIENTATIONS <o>...]
#               [ASSET_CATALOG <dir.xcassets>|NONE] [APP_ICON <name>]
#               [LAUNCH_STORYBOARD <file.storyboard>]
#               [INFO_PLIST <template>] [ENTITLEMENTS <template>]
#               [RESOURCES <file>...] [RESOURCE_DIRS <dir>...])
#
#   Makes the executable <target> a flat iOS .app bundle (<target>.app/<target>):
#     - Info.plist: INFO_PLIST (default cmake/ios/Info.plist.in) configured with the values
#       below, then the asset catalog's partial Info.plist (CFBundleIcons) merged in.
#     - Assets.car and the icon PNGs: ASSET_CATALOG compiled with actool (app icon APP_ICON).
#     - The launch screen: LAUNCH_STORYBOARD compiled with ibtool (UILaunchStoryboardName), or
#       else the UILaunchScreen key, coloured by the catalog's LaunchBackground colour set when
#       it has one.
#     - The entitlements placeholder: ENTITLEMENTS configured to <target>_ios/<target>.entitlements
#       (target property DE_IOS_ENTITLEMENTS). Device signing with DE_IOS_DEVELOPMENT_TEAM adds
#       its keys to the profile's entitlements (DENG-890).
#     - RESOURCES copied to the bundle root; RESOURCE_DIRS copied with their tree (DENG-916).
#   All of it is copied after every link, then simulator bundles are signed ad hoc (the
#   simulator does not launch an unsigned app) and device bundles are signed for the team in
#   DE_IOS_DEVELOPMENT_TEAM, when it is set (DENG-890). The bundle root is the executable's directory,
#   so it is `game:/` at run time: a file in RESOURCES is `game:/<file name>`.
#
#   DISPLAY_NAME      CFBundleDisplayName, the name under the icon (default: <target>).
#   BUNDLE_ID         CFBundleIdentifier (default: ${DE_IOS_BUNDLE_ID_PREFIX}.<target>, with '_'
#                     replaced by '-').
#   VERSION           CFBundleShortVersionString (default: DE_IOS_VERSION, else PROJECT_VERSION,
#                     else 0.1.0).
#   BUILD_NUMBER      CFBundleVersion (default: DE_IOS_BUILD_NUMBER, else VERSION).
#   DEVICE_FAMILY     UIDeviceFamily and the actool/ibtool target devices: iphone, ipad or both
#                     (default: DE_IOS_DEVICE_FAMILY, "1,2" = both; "1" and "2" work too).
#   GAME_TOML         The game's game.toml (de_add_game passes its GAME_TOML): [window]
#                     requires_fullscreen and orientations feed the keys below (DENG-897).
#   REQUIRES_FULLSCREEN ON|OFF  UIRequiresFullScreen, written only when true. Overrides game.toml
#                     (default: game.toml, else false, the run-time default).
#   ORIENTATIONS      UISupportedInterfaceOrientations (iPhone), any of portrait,
#                     portrait_upside_down, landscape_left, landscape_right, and the shorthands
#                     landscape (left and right) and all. Overrides game.toml
#                     (default: game.toml orientations, else DE_IOS_ORIENTATIONS).
#   IPAD_ORIENTATIONS UISupportedInterfaceOrientations~ipad, same names (default: game.toml
#                     orientations, else DE_IOS_IPAD_ORIENTATIONS).
#   ASSET_CATALOG     An .xcassets directory (default: cmake/ios/Assets.xcassets, the engine's
#                     placeholder icon and launch colour). NONE: no catalog and no icon.
#   APP_ICON          The app icon set in the catalog (default: AppIcon).
#   LAUNCH_STORYBOARD A launch .storyboard (cmake/ios/LaunchScreen.storyboard is a plain one).
#   INFO_PLIST        An Info.plist template (configure_file @ONLY, with the DE_IOS_ variables
#                     that the default template uses).
#   ENTITLEMENTS      An entitlements template (default: cmake/ios/Entitlements.plist.in).
#   RESOURCES         Files copied to the bundle root after every link (absolute, or relative to
#                     the calling CMakeLists.txt). Generated files are fine: name their target in
#                     add_dependencies(<target> ...).
#   RESOURCE_DIRS     Directory trees copied into the bundle root after every link, before
#                     signing (DENG-916), so a game keeps `game:/data/layout.toml` and
#                     `game:/assets/...` as on desktop. A relative <dir> keeps its path (relative
#                     to the calling CMakeLists.txt): `data/strings` ends up at
#                     <bundle>/data/strings. An absolute <dir> is copied as <bundle>/<its last
#                     name>. Several directories may share a parent. A change to a file in a
#                     directory relinks the target on the next build (re-run CMake after adding
#                     or removing files). Generated directories are fine: name their target in
#                     add_dependencies(<target> ...).
#
# A no-op on every other platform, so a CMakeLists.txt can call it unconditionally.
# de_add_game() calls it on iOS and passes de_add_game(IOS_BUNDLE <these arguments>) through.
include_guard(GLOBAL)

set(DE_IOS_BUNDLE_ID_PREFIX "com.dengine" CACHE STRING
    "iOS: the CFBundleIdentifier prefix of de_ios_bundle() apps")
set(DE_IOS_VERSION "" CACHE STRING
    "iOS: the default CFBundleShortVersionString (empty: the project version)")
set(DE_IOS_BUILD_NUMBER "" CACHE STRING
    "iOS: the default CFBundleVersion, the build number (empty: the version)")
set(DE_IOS_ORIENTATIONS "portrait;landscape_left;landscape_right" CACHE STRING
    "iOS: the default iPhone orientations (portrait, portrait_upside_down, landscape_left, landscape_right)")
set(DE_IOS_IPAD_ORIENTATIONS "portrait;portrait_upside_down;landscape_left;landscape_right"
    CACHE STRING "iOS: the default iPad orientations")
# Device signing (DENG-890, docs/ios/signing.md). With DE_IOS_DEVELOPMENT_TEAM set, a device
# bundle is signed after the link by tools/ios/sign_bundle.sh: Xcode's automatic signing
# (CODE_SIGN_STYLE Automatic, DEVELOPMENT_TEAM) makes the development profile, through the
# one-file Xcode project in tools/ios/provision, because Ninja cannot do it. Empty: device
# bundles stay unsigned, as before. The Team ID is not secret; the presets ios-device-signed-*
# set it. Simulator bundles are always signed ad hoc, never with the team.
set(DE_IOS_DEVELOPMENT_TEAM "" CACHE STRING
    "iOS device builds: the Apple Developer Team ID for automatic signing (empty: unsigned)")
set(DE_IOS_CODESIGN_IDENTITY "" CACHE STRING
    "iOS device builds: the codesign identity (empty: the team profile's certificate; with no team, unsigned)")
set(DE__IOS_DIR "${CMAKE_CURRENT_LIST_DIR}/ios" CACHE INTERNAL "")
set(DE__IOS_PLIST_TEMPLATE "${CMAKE_CURRENT_LIST_DIR}/ios/Info.plist.in" CACHE INTERNAL "")
get_filename_component(_de_ios_tools "${CMAKE_CURRENT_LIST_DIR}/../tools/ios" ABSOLUTE)
set(DE__IOS_TOOLS_DIR "${_de_ios_tools}" CACHE INTERNAL "tools/ios: sign_bundle.sh, provision.sh")
unset(_de_ios_tools)

# DENG-890: the DT* keys Xcode writes into every Info.plist it builds (the SDK, the platform
# and the Xcode that made the bundle). `xcodebuild -exportArchive` (tools/ios/archive.sh) and
# App Store Connect need them; without them the export writes no .ipa. Read once per build tree.
function(de__ios_dt_plist out)
    set(path "${CMAKE_BINARY_DIR}/ios-dt-${DE_IOS_SDK}.plist")
    if(NOT EXISTS "${path}")
        macro(_de_q var)
            execute_process(COMMAND ${ARGN} OUTPUT_VARIABLE ${var}
                            OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        endmacro()
        _de_q(sdk_ver xcrun --sdk ${DE_IOS_SDK} --show-sdk-version)
        _de_q(sdk_build xcrun --sdk ${DE_IOS_SDK} --show-sdk-build-version)
        _de_q(plat_ver xcrun --sdk ${DE_IOS_SDK} --show-sdk-platform-version)
        _de_q(xc xcodebuild -version)
        string(REGEX MATCH "Xcode ([0-9]+)\\.?([0-9]*)\\.?([0-9]*)" _m "${xc}")
        set(xmaj "${CMAKE_MATCH_1}")
        set(xmin "${CMAKE_MATCH_2}")
        set(xpat "${CMAKE_MATCH_3}")
        if(xmin STREQUAL "")
            set(xmin 0)
        endif()
        if(xpat STREQUAL "")
            set(xpat 0)
        endif()
        string(REGEX MATCH "Build version ([0-9A-Za-z]+)" _m "${xc}")
        set(xbuild "${CMAKE_MATCH_1}")
        if(sdk_ver STREQUAL "" OR xmaj STREQUAL "")
            set(${out} "" PARENT_SCOPE)
            return()
        endif()
        if(DE_IOS_SDK STREQUAL "iphonesimulator")
            set(plat iphonesimulator)
        else()
            set(plat iphoneos)
        endif()
        set(kv DTPlatformName "${plat}" DTPlatformVersion "${plat_ver}"
               DTSDKName "${plat}${sdk_ver}" DTSDKBuild "${sdk_build}"
               DTPlatformBuild "${sdk_build}" DTCompiler "com.apple.compilers.llvm.clang.1_0"
               DTXcode "${xmaj}${xmin}${xpat}" DTXcodeBuild "${xbuild}")
        set(xml "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n<dict>\n")
        list(LENGTH kv n)
        math(EXPR last "${n} - 1")
        foreach(i RANGE 0 ${last} 2)
            math(EXPR j "${i} + 1")
            list(GET kv ${i} k)
            list(GET kv ${j} v)
            string(APPEND xml "\t<key>${k}</key>\n\t<string>${v}</string>\n")
        endforeach()
        string(APPEND xml "</dict>\n</plist>\n")
        file(WRITE "${path}" "${xml}")
    endif()
    set(${out} "${path}" PARENT_SCOPE)
endfunction()

# "portrait;landscape_left" -> <string>UIInterfaceOrientation...</string>... in <out>.
function(de__ios_orientations_xml out target list)
    set(xml "")
    # The shorthands of game.toml: landscape (left and right) and all (four).
    set(expanded "")
    foreach(o IN LISTS list)
        string(TOLOWER "${o}" o)
        if(o STREQUAL "landscape")
            list(APPEND expanded landscape_left landscape_right)
        elseif(o STREQUAL "all")
            list(APPEND expanded portrait portrait_upside_down landscape_left landscape_right)
        else()
            list(APPEND expanded "${o}")
        endif()
    endforeach()
    list(REMOVE_DUPLICATES expanded)
    foreach(o IN LISTS expanded)
        if(o STREQUAL "portrait")
            set(name Portrait)
        elseif(o STREQUAL "portrait_upside_down")
            set(name PortraitUpsideDown)
        elseif(o STREQUAL "landscape_left")
            set(name LandscapeLeft)
        elseif(o STREQUAL "landscape_right")
            set(name LandscapeRight)
        else()
            message(FATAL_ERROR "de_ios_bundle(${target}): unknown orientation '${o}' (portrait, "
                                "portrait_upside_down, landscape_left, landscape_right, landscape, all)")
        endif()
        string(APPEND xml "<string>UIInterfaceOrientation${name}</string>")
    endforeach()
    if(xml STREQUAL "")
        message(FATAL_ERROR "de_ios_bundle(${target}): no orientations")
    endif()
    set(${out} "${xml}" PARENT_SCOPE)
endfunction()

# DENG-897: reads [window] requires_fullscreen and orientations from a game.toml (the same keys
# and names as src/host/game_toml.c). Sets <prefix>_FULLSCREEN (TRUE, FALSE or empty: not set)
# and <prefix>_ORIENTATIONS (a list, empty: not set) in the caller's scope. A small reader, not
# a TOML parser: it handles the one-line and multi-line forms of these two keys.
function(de__ios_read_game_toml prefix file)
    set(fullscreen "")
    set(orients "")
    file(READ "${file}" content)
    string(REPLACE "\r" "" content "${content}")
    string(REGEX REPLACE "#[^\n]*" "" content "${content}")
    set(content "\n${content}\n")
    if(content MATCHES "\n[ \t]*\\[window\\][ \t]*\n(.*)$")
        set(body "\n${CMAKE_MATCH_1}")
        # The section ends at the next table header.
        if(body MATCHES "^(.*)\n[ \t]*\\[\\[?[A-Za-z_\"]")
            set(body "${CMAKE_MATCH_1}")
        endif()
        if(body MATCHES "\n[ \t]*requires_fullscreen[ \t]*=[ \t]*(true|false)")
            if(CMAKE_MATCH_1 STREQUAL "true")
                set(fullscreen TRUE)
            else()
                set(fullscreen FALSE)
            endif()
        endif()
        if(body MATCHES "\n[ \t]*orientations[ \t]*=[ \t]*(\\[[^]]*\\]|\"[^\"]*\")")
            string(REGEX MATCHALL "\"[^\"]*\"" quoted "${CMAKE_MATCH_1}")
            foreach(q IN LISTS quoted)
                string(REPLACE "\"" "" q "${q}")
                list(APPEND orients "${q}")
            endforeach()
        endif()
    endif()
    set(${prefix}_FULLSCREEN "${fullscreen}" PARENT_SCOPE)
    set(${prefix}_ORIENTATIONS "${orients}" PARENT_SCOPE)
endfunction()

# DENG-897: resolves the window keys of the Info.plist. Per value, the first that is set wins:
#   1. the explicit argument (REQUIRES_FULLSCREEN, ORIENTATIONS, IPAD_ORIENTATIONS),
#   2. game.toml [window] (GAME_TOML <file>), the same values the game reads at run time,
#   3. the default: requires_fullscreen = false (as at run time), and the DE_IOS_ORIENTATIONS /
#      DE_IOS_IPAD_ORIENTATIONS cache variables.
# game.toml `orientations` applies to the iPhone and the iPad list alike (iOS never rotates an
# iPhone to upside-down portrait, whatever the list says). Sets DE_IOS_REQUIRES_FULLSCREEN_XML,
# DE_IOS_ORIENTATIONS_XML and DE_IOS_IPAD_ORIENTATIONS_XML in the caller's scope.
function(de__ios_window_plist target)
    cmake_parse_arguments(PARSE_ARGV 1 W "" "GAME_TOML;REQUIRES_FULLSCREEN"
                          "ORIENTATIONS;IPAD_ORIENTATIONS")
    set(toml_fullscreen "")
    set(toml_orients "")
    if(W_GAME_TOML)
        if(NOT EXISTS "${W_GAME_TOML}")
            message(FATAL_ERROR "de_ios_bundle(${target}): GAME_TOML '${W_GAME_TOML}' does not exist")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${W_GAME_TOML}")
        de__ios_read_game_toml(toml "${W_GAME_TOML}")
        set(toml_fullscreen "${toml_FULLSCREEN}")
        set(toml_orients "${toml_ORIENTATIONS}")
    endif()

    set(fullscreen FALSE)
    if(NOT "${W_REQUIRES_FULLSCREEN}" STREQUAL "")
        if(W_REQUIRES_FULLSCREEN)
            set(fullscreen TRUE)
        endif()
    elseif(NOT "${toml_fullscreen}" STREQUAL "")
        set(fullscreen ${toml_fullscreen})
    endif()
    set(xml "")
    if(fullscreen)
        message(WARNING "de_ios_bundle(${target}): UIRequiresFullScreen is deprecated and "
                        "iPadOS 26 ignores it (the app still gets a resizable window)")
        set(xml "\t<key>UIRequiresFullScreen</key>\n\t<true/>")
    endif()
    set(DE_IOS_REQUIRES_FULLSCREEN_XML "${xml}" PARENT_SCOPE)

    foreach(_k ORIENTATIONS IPAD_ORIENTATIONS)
        if(W_${_k})
            set(list "${W_${_k}}")
        elseif(toml_orients)
            set(list "${toml_orients}")
        else()
            set(list "${DE_IOS_${_k}}")
        endif()
        de__ios_orientations_xml(_xml ${target} "${list}")
        set(DE_IOS_${_k}_XML "${_xml}" PARENT_SCOPE)
    endforeach()
endfunction()

function(de_ios_bundle target)
    if(NOT IOS)
        return()
    endif()
    cmake_parse_arguments(PARSE_ARGV 1 B ""
        "DISPLAY_NAME;BUNDLE_ID;VERSION;BUILD_NUMBER;DEVICE_FAMILY;ASSET_CATALOG;APP_ICON;LAUNCH_STORYBOARD;INFO_PLIST;ENTITLEMENTS;GAME_TOML;REQUIRES_FULLSCREEN"
        "ORIENTATIONS;IPAD_ORIENTATIONS;RESOURCES;RESOURCE_DIRS")
    if(B_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "de_ios_bundle(${target}): unknown arguments: ${B_UNPARSED_ARGUMENTS}")
    endif()
    if(NOT B_DISPLAY_NAME)
        set(B_DISPLAY_NAME "${target}")
    endif()
    if(NOT B_BUNDLE_ID)
        string(REPLACE "_" "-" _id "${target}")
        set(B_BUNDLE_ID "${DE_IOS_BUNDLE_ID_PREFIX}.${_id}")
    endif()
    if(NOT B_BUNDLE_ID MATCHES "^[A-Za-z0-9.-]+$")
        message(FATAL_ERROR "de_ios_bundle(${target}): BUNDLE_ID '${B_BUNDLE_ID}' may use "
                            "A-Z a-z 0-9 . - only")
    endif()
    foreach(_pair "VERSION;DE_IOS_VERSION" "BUILD_NUMBER;DE_IOS_BUILD_NUMBER"
                  "DEVICE_FAMILY;DE_IOS_DEVICE_FAMILY")
        list(GET _pair 0 _k)
        list(GET _pair 1 _d)
        if(NOT B_${_k})
            set(B_${_k} "${${_d}}")
        endif()
    endforeach()
    if(NOT B_VERSION)
        set(B_VERSION "${PROJECT_VERSION}")
    endif()
    if(NOT B_VERSION)
        set(B_VERSION "0.1.0")
    endif()
    if(NOT B_BUILD_NUMBER)
        set(B_BUILD_NUMBER "${B_VERSION}")
    endif()
    if(NOT B_DEVICE_FAMILY)
        set(B_DEVICE_FAMILY "1,2")
    endif()
    if(NOT B_APP_ICON)
        set(B_APP_ICON AppIcon)
    endif()
    if(NOT B_ASSET_CATALOG)
        set(B_ASSET_CATALOG "${DE__IOS_DIR}/Assets.xcassets")
    endif()
    if(NOT B_INFO_PLIST)
        set(B_INFO_PLIST "${DE__IOS_PLIST_TEMPLATE}")
    endif()
    if(NOT B_ENTITLEMENTS)
        set(B_ENTITLEMENTS "${DE__IOS_DIR}/Entitlements.plist.in")
    endif()
    foreach(_v INFO_PLIST ENTITLEMENTS)
        cmake_path(ABSOLUTE_PATH B_${_v} BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
        if(NOT EXISTS "${B_${_v}}")
            message(FATAL_ERROR "de_ios_bundle(${target}): ${_v} '${B_${_v}}' does not exist")
        endif()
    endforeach()

    if(DE_IOS_SDK STREQUAL "iphonesimulator")
        set(DE_IOS_PLATFORM_NAME "iPhoneSimulator")
    else()
        set(DE_IOS_PLATFORM_NAME "iPhoneOS")
    endif()

    # UIDeviceFamily: iphone -> 1, ipad -> 2, both -> 1,2. actool and ibtool get the same.
    string(TOLOWER "${B_DEVICE_FAMILY}" _fam)
    string(REPLACE "both" "1,2" _fam "${_fam}")
    string(REPLACE "iphone" "1" _fam "${_fam}")
    string(REPLACE "ipad" "2" _fam "${_fam}")
    string(REPLACE "," ";" _families "${_fam}")
    set(DE_IOS_DEVICE_FAMILY_XML "")
    set(_target_devices "")
    foreach(_f IN LISTS _families)
        string(STRIP "${_f}" _f)
        if(_f STREQUAL "1")
            list(APPEND _target_devices --target-device iphone)
        elseif(_f STREQUAL "2")
            list(APPEND _target_devices --target-device ipad)
        else()
            message(FATAL_ERROR "de_ios_bundle(${target}): DEVICE_FAMILY '${B_DEVICE_FAMILY}' "
                                "(iphone, ipad, both, or 1 and 2)")
        endif()
        string(APPEND DE_IOS_DEVICE_FAMILY_XML "<integer>${_f}</integer>")
    endforeach()
    if(B_GAME_TOML)
        cmake_path(ABSOLUTE_PATH B_GAME_TOML BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
    endif()
    set(_win_args "")
    if(B_GAME_TOML)
        list(APPEND _win_args GAME_TOML "${B_GAME_TOML}")
    endif()
    if(NOT "${B_REQUIRES_FULLSCREEN}" STREQUAL "")
        list(APPEND _win_args REQUIRES_FULLSCREEN "${B_REQUIRES_FULLSCREEN}")
    endif()
    de__ios_window_plist(${target} ${_win_args}
                         ORIENTATIONS ${B_ORIENTATIONS} IPAD_ORIENTATIONS ${B_IPAD_ORIENTATIONS})

    set(work "${CMAKE_CURRENT_BINARY_DIR}/${target}_ios")
    file(MAKE_DIRECTORY "${work}")
    set(tool_args --minimum-deployment-target "${CMAKE_OSX_DEPLOYMENT_TARGET}" ${_target_devices}
                  --errors --warnings --output-format human-readable-text)
    set(outputs "")

    # The asset catalog: Assets.car, the icon PNGs and a partial Info.plist (CFBundleIcons).
    set(partial "")
    set(_has_catalog FALSE)
    if(NOT B_ASSET_CATALOG STREQUAL "NONE")
        cmake_path(ABSOLUTE_PATH B_ASSET_CATALOG BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                   NORMALIZE)
        if(NOT IS_DIRECTORY "${B_ASSET_CATALOG}")
            message(FATAL_ERROR "de_ios_bundle(${target}): ASSET_CATALOG '${B_ASSET_CATALOG}' "
                                "is not a directory")
        endif()
        set(_has_catalog TRUE)
        file(GLOB_RECURSE _cat_inputs CONFIGURE_DEPENDS LIST_DIRECTORIES false
             "${B_ASSET_CATALOG}/*")
        set(partial "${work}/assets_partial.plist")
        set(_icon_args "")
        if(IS_DIRECTORY "${B_ASSET_CATALOG}/${B_APP_ICON}.appiconset")
            set(_icon_args --app-icon "${B_APP_ICON}")
        else()
            message(WARNING "de_ios_bundle(${target}): no ${B_APP_ICON}.appiconset in "
                            "'${B_ASSET_CATALOG}': the app has no icon")
        endif()
        add_custom_command(
            OUTPUT "${partial}"
            COMMAND "${CMAKE_COMMAND}" -E rm -rf "${work}/catalog"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${work}/catalog"
            COMMAND xcrun actool --compile "${work}/catalog" --platform "${DE_IOS_SDK}"
                    ${_icon_args} --output-partial-info-plist "${partial}" --compress-pngs
                    ${tool_args} "${B_ASSET_CATALOG}"
            DEPENDS ${_cat_inputs}
            COMMENT "Compiling the asset catalog of ${target}.app (actool)"
            VERBATIM)
        list(APPEND outputs "${partial}")
    endif()

    # The launch screen: a storyboard, or UILaunchScreen (iOS 14 and later).
    if(B_LAUNCH_STORYBOARD)
        cmake_path(ABSOLUTE_PATH B_LAUNCH_STORYBOARD BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                   NORMALIZE)
        cmake_path(GET B_LAUNCH_STORYBOARD STEM _sb)
        set(_sbc "${work}/storyboard/${_sb}.storyboardc")
        add_custom_command(
            OUTPUT "${_sbc}"
            COMMAND "${CMAKE_COMMAND}" -E rm -rf "${_sbc}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${work}/storyboard"
            COMMAND xcrun ibtool --compile "${_sbc}" "${B_LAUNCH_STORYBOARD}" ${tool_args}
            DEPENDS "${B_LAUNCH_STORYBOARD}"
            COMMENT "Compiling the launch screen of ${target}.app (ibtool)"
            VERBATIM)
        list(APPEND outputs "${_sbc}")
        set(DE_IOS_LAUNCH_XML "\t<key>UILaunchStoryboardName</key>\n\t<string>${_sb}</string>")
    elseif(_has_catalog AND IS_DIRECTORY "${B_ASSET_CATALOG}/LaunchBackground.colorset")
        set(DE_IOS_LAUNCH_XML "\t<key>UILaunchScreen</key>\n\t<dict>\n\t\t<key>UIColorName</key>\n\t\t<string>LaunchBackground</string>\n\t</dict>")
    else()
        set(DE_IOS_LAUNCH_XML "\t<key>UILaunchScreen</key>\n\t<dict/>")
    endif()

    set(DE_IOS_EXECUTABLE "${target}")
    set(DE_IOS_DISPLAY_NAME "${B_DISPLAY_NAME}")
    set(DE_IOS_BUNDLE_ID "${B_BUNDLE_ID}")
    set(DE_IOS_VERSION "${B_VERSION}")
    set(DE_IOS_BUILD_NUMBER "${B_BUILD_NUMBER}")
    set(DE_IOS_MIN_OS "${CMAKE_OSX_DEPLOYMENT_TARGET}")
    set(base_plist "${work}/Info.base.plist")
    configure_file("${B_INFO_PLIST}" "${base_plist}" @ONLY)
    set(entitlements "${work}/${target}.entitlements")
    configure_file("${B_ENTITLEMENTS}" "${entitlements}" @ONLY)

    # The final Info.plist: the configured template plus the catalog's keys, checked by plutil.
    set(plist "${work}/Info.plist")
    set(_merge "")
    if(partial)
        set(_merge COMMAND /usr/libexec/PlistBuddy -c "Merge ${partial}" "${plist}")
    endif()
    de__ios_dt_plist(_dt)
    if(_dt)
        list(APPEND _merge COMMAND /usr/libexec/PlistBuddy -c "Merge ${_dt}" "${plist}")
    endif()
    add_custom_command(
        OUTPUT "${plist}"
        COMMAND "${CMAKE_COMMAND}" -E copy "${base_plist}" "${plist}"
        ${_merge}
        COMMAND plutil -lint -s "${plist}"
        DEPENDS "${base_plist}" ${partial} ${_dt}
        COMMENT "Writing the Info.plist of ${target}.app"
        VERBATIM)
    add_custom_target(${target}_ios_bundle DEPENDS "${plist}" ${outputs})
    set_target_properties(${target}_ios_bundle PROPERTIES FOLDER "dengine/games")
    add_dependencies(${target} ${target}_ios_bundle)

    set_target_properties(${target} PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_INFO_PLIST "${base_plist}"
        XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${B_BUNDLE_ID}"
        XCODE_ATTRIBUTE_CODE_SIGN_STYLE "Automatic"
        XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "${DE_IOS_DEVELOPMENT_TEAM}"
        DE_IOS_BUNDLE_ID "${B_BUNDLE_ID}"
        DE_IOS_ENTITLEMENTS "${entitlements}")

    # After the link: the final Info.plist (CMake writes the base one when it generates), the
    # compiled catalog and storyboard, then RESOURCES.
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy "${plist}" "$<TARGET_BUNDLE_DIR:${target}>/Info.plist"
        VERBATIM)
    if(_has_catalog)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_directory "${work}/catalog"
                    "$<TARGET_BUNDLE_DIR:${target}>"
            VERBATIM)
    endif()
    if(B_LAUNCH_STORYBOARD)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_directory "${work}/storyboard"
                    "$<TARGET_BUNDLE_DIR:${target}>"
            VERBATIM)
    endif()
    foreach(_r IN LISTS B_RESOURCES)
        cmake_path(ABSOLUTE_PATH _r BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_r}" "$<TARGET_BUNDLE_DIR:${target}>/"
            VERBATIM)
    endforeach()

    # DENG-916: whole directory trees, keeping the relative path under the bundle root.
    set(_dir_files "")
    foreach(_d IN LISTS B_RESOURCE_DIRS)
        cmake_path(IS_ABSOLUTE _d _abs)
        if(_abs)
            cmake_path(GET _d FILENAME _rel)
        else()
            set(_rel "${_d}")
        endif()
        cmake_path(ABSOLUTE_PATH _d BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
        cmake_path(NORMAL_PATH _rel)
        if(_rel MATCHES "^\\.\\.(/|$)" OR _rel STREQUAL "")
            message(FATAL_ERROR "de_ios_bundle(${target}): RESOURCE_DIRS '${_d}' must be below the "
                                "calling directory, or absolute")
        endif()
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_directory "${_d}"
                    "$<TARGET_BUNDLE_DIR:${target}>/${_rel}"
            VERBATIM)
        file(GLOB_RECURSE _found CONFIGURE_DEPENDS LIST_DIRECTORIES false "${_d}/*")
        list(APPEND _dir_files ${_found})
    endforeach()

    # Signing runs last: POST_BUILD commands run in the order they were added, and a bundle
    # changed after signing no longer verifies. So put every bundle file in RESOURCES or
    # RESOURCE_DIRS, not in a POST_BUILD command added after this call.
    de__ios_bundle_sign(${target})

    # DENG-890: the POST_BUILD steps run only when the executable links. A changed resource or
    # Info.plist does not relink by itself, and each CMake generate writes the base Info.plist
    # over the bundle's, which breaks the signature. So the link also depends on the final
    # Info.plist, the resources and, with Ninja, build.ninja (written by each generate). Not on
    # the bundle's own files: Ninja would see them as newer than the link and relink every time.
    set(_link_deps "${plist}")
    foreach(_r IN LISTS B_RESOURCES)
        cmake_path(ABSOLUTE_PATH _r BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
        list(APPEND _link_deps "${_r}")
    endforeach()
    list(APPEND _link_deps ${_dir_files})
    if(CMAKE_GENERATOR STREQUAL "Ninja")
        list(APPEND _link_deps "${CMAKE_BINARY_DIR}/build.ninja")
    endif()
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS ${_link_deps})
endfunction()

function(de__ios_bundle_sign target)
    if(DE_IOS_SDK STREQUAL "iphonesimulator")
        set(identity "-") # ad hoc: enough for the simulator
    elseif(DE_IOS_DEVELOPMENT_TEAM)
        # Development signing for the team (DENG-890): profile, entitlements, then codesign.
        if(NOT DE_IOS_DEVELOPMENT_TEAM MATCHES "^[A-Z0-9][A-Z0-9][A-Z0-9][A-Z0-9][A-Z0-9][A-Z0-9][A-Z0-9][A-Z0-9][A-Z0-9][A-Z0-9]$")
            message(FATAL_ERROR "DE_IOS_DEVELOPMENT_TEAM '${DE_IOS_DEVELOPMENT_TEAM}' is not a "
                "Team ID (10 letters and digits, developer.apple.com > Membership details)")
        endif()
        get_target_property(_bid ${target} DE_IOS_BUNDLE_ID)
        get_target_property(_ent ${target} DE_IOS_ENTITLEMENTS)
        set(_id_args "")
        if(DE_IOS_CODESIGN_IDENTITY)
            set(_id_args --identity "${DE_IOS_CODESIGN_IDENTITY}")
        endif()
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${DE__IOS_TOOLS_DIR}/sign_bundle.sh"
                    --app "$<TARGET_BUNDLE_DIR:${target}>" --team "${DE_IOS_DEVELOPMENT_TEAM}"
                    --bundle-id "${_bid}" --entitlements "${_ent}" ${_id_args}
                    --provision-dir "${CMAKE_BINARY_DIR}/ios-provision/${_bid}"
            COMMENT "Signing ${target}.app for team ${DE_IOS_DEVELOPMENT_TEAM}"
            VERBATIM)
        return()
    elseif(DE_IOS_CODESIGN_IDENTITY)
        set(identity "${DE_IOS_CODESIGN_IDENTITY}")
    else()
        return() # device build, unsigned: set DE_IOS_DEVELOPMENT_TEAM to sign (DENG-890)
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND codesign --force --sign "${identity}" --timestamp=none
                "$<TARGET_BUNDLE_DIR:${target}>"
        COMMENT "Signing ${target}.app (${identity})"
        VERBATIM)
endfunction()
