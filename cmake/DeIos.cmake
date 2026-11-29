# DeIos.cmake: iOS and iPadOS app bundles (DENG-885, DENG-886).
#
# de_ios_bundle(<target>
#               [DISPLAY_NAME <name>]
#               [BUNDLE_ID <reverse.dns.id>]
#               [RESOURCES <file>...])
#
#   Makes the executable <target> a flat iOS .app bundle (<target>.app/<target>) with an
#   Info.plist made from cmake/ios/Info.plist.in, copies RESOURCES to the bundle root after the
#   link, and signs simulator bundles ad hoc (the simulator does not launch an unsigned app).
#   The bundle root is the executable's directory, so it is `game:/` at run time: a file in
#   RESOURCES is `game:/<file name>`.
#
#   DISPLAY_NAME  CFBundleDisplayName (default: <target>).
#   BUNDLE_ID     CFBundleIdentifier (default: ${DE_IOS_BUNDLE_ID_PREFIX}.<target>, with '_'
#                 replaced by '-').
#   RESOURCES     Files copied to the bundle root after every link (absolute, or relative to
#                 the calling CMakeLists.txt). Generated files are fine: name their target in
#                 add_dependencies(<target> ...).
#
# A no-op on every other platform, so a CMakeLists.txt can call it unconditionally.
#
# Extension points for later issues (minimal on purpose):
#   - DENG-889 (bundle and Info.plist): app icons, asset catalogs, launch storyboards and extra
#     Info.plist keys go into cmake/ios/Info.plist.in or a per-target template.
#   - DENG-890 (signing): device bundles are unsigned unless DE_IOS_CODESIGN_IDENTITY is set;
#     then they are signed with that identity (no entitlements or provisioning profile yet).
include_guard(GLOBAL)

set(DE_IOS_BUNDLE_ID_PREFIX "com.dengine" CACHE STRING
    "iOS: the CFBundleIdentifier prefix of de_ios_bundle() apps")
set(DE_IOS_CODESIGN_IDENTITY "" CACHE STRING
    "iOS device builds: the codesign identity (empty: unsigned, DENG-890)")
set(DE__IOS_PLIST_TEMPLATE "${CMAKE_CURRENT_LIST_DIR}/ios/Info.plist.in" CACHE INTERNAL "")

function(de_ios_bundle target)
    if(NOT IOS)
        return()
    endif()
    cmake_parse_arguments(PARSE_ARGV 1 B "" "DISPLAY_NAME;BUNDLE_ID" "RESOURCES")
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
    if(DE_IOS_SDK STREQUAL "iphonesimulator")
        set(DE_IOS_PLATFORM_NAME "iPhoneSimulator")
    else()
        set(DE_IOS_PLATFORM_NAME "iPhoneOS")
    endif()

    # UIDeviceFamily: "1,2" -> <integer>1</integer><integer>2</integer>.
    set(DE_IOS_DEVICE_FAMILY_XML "")
    string(REPLACE "," ";" _families "${DE_IOS_DEVICE_FAMILY}")
    foreach(_f IN LISTS _families)
        string(STRIP "${_f}" _f)
        string(APPEND DE_IOS_DEVICE_FAMILY_XML "<integer>${_f}</integer>")
    endforeach()
    set(DE_IOS_EXECUTABLE "${target}")
    set(DE_IOS_DISPLAY_NAME "${B_DISPLAY_NAME}")
    set(DE_IOS_BUNDLE_ID "${B_BUNDLE_ID}")
    set(DE_IOS_VERSION "${PROJECT_VERSION}")
    if(NOT DE_IOS_VERSION)
        set(DE_IOS_VERSION "0.1.0")
    endif()
    set(DE_IOS_MIN_OS "${CMAKE_OSX_DEPLOYMENT_TARGET}")
    set(plist "${CMAKE_CURRENT_BINARY_DIR}/${target}_Info.plist")
    configure_file("${DE__IOS_PLIST_TEMPLATE}" "${plist}" @ONLY)

    set_target_properties(${target} PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_INFO_PLIST "${plist}"
        XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${B_BUNDLE_ID}")

    foreach(_r IN LISTS B_RESOURCES)
        cmake_path(ABSOLUTE_PATH _r BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_r}" "$<TARGET_BUNDLE_DIR:${target}>/"
            VERBATIM)
    endforeach()

    # Signing runs last: POST_BUILD commands run in the order they were added, and a bundle
    # changed after signing no longer verifies. So put every bundle file in RESOURCES, not in a
    # POST_BUILD command added after this call.
    de__ios_bundle_sign(${target})
endfunction()

function(de__ios_bundle_sign target)
    if(DE_IOS_SDK STREQUAL "iphonesimulator")
        set(identity "-") # ad hoc: enough for the simulator
    elseif(DE_IOS_CODESIGN_IDENTITY)
        set(identity "${DE_IOS_CODESIGN_IDENTITY}")
    else()
        return() # device build, unsigned (DENG-890)
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND codesign --force --sign "${identity}" --timestamp=none
                "$<TARGET_BUNDLE_DIR:${target}>"
        COMMENT "Signing ${target}.app (${identity})"
        VERBATIM)
endfunction()
