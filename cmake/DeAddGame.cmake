# DeAddGame.cmake: de_add_game(), the way a game is built (SPEC §10.1, §3.2).
#
# de_add_game(NAME <name>
#             SOURCES <file>...
#             [GAME_TOML <file>]
#             [ASSETS <assets.toml> [PACK_NAME <name>]]
#             [IOS_BUNDLE <de_ios_bundle() arguments>...])
#
#   NAME       The game's target name (lower_snake_case is usual).
#   SOURCES    The game's sources, relative to the calling CMakeLists.txt. One of them defines
#                  DE_GAME_EXPORT const de_game_api *de_game_get_api(void);
#   GAME_TOML  The project file. It is copied to the game directory as game.toml, which is
#              `game:/game.toml` when the game runs.
#   ASSETS     DENG-789: a manifest of assets the game ships cooked, such as its own `.slang`
#              shaders. Release and Shipping have no in-process cooker, so there the build runs
#              `de-cook cook` on it and writes <game dir>/<PACK_NAME>.dpak, which the host mounts
#              from game:/ (Shipping: PACKED mode; Release: over the manifest, see
#              src/host/host_packs.h). Debug and Dev cook in-process and make no pack. The
#              manifest may use engine asset types only (shader, texture, model, material, ...):
#              the cook does not load the game library, so a type the game registers is an
#              error. Shaders are cooked for the targets of this platform (shader_importer.h).
#              Needs DE_BUILD_TOOLS=ON and a build host that runs what it builds (no cross
#              build); otherwise configure warns and no pack is made. The pack is rebuilt when
#              the manifest or a file below its directory changes (re-run configure after adding
#              files). The target <name>_pack builds it; the game target depends on it.
#              iOS (DENG-893): the cook runs in every build type, because an iOS build has no
#              in-process cooker. A cross build cannot run its own de-cook, so it runs the host's
#              (DE_HOST_TOOLS_DIR, cmake/DeHostTools.cmake) with the SDK environment that makes
#              its metallibs iOS ones, and copies the pack into the .app, which is game:/.
#   PACK_NAME  The pack file name without .dpak (default: game). Packs mount in file-name order,
#              later names override earlier ones.
#   IOS_BUNDLE iOS only (ignored elsewhere): arguments passed to de_ios_bundle() as they are,
#              for example IOS_BUNDLE DISPLAY_NAME "Sky Hop" DEVICE_FAMILY iphone
#              ORIENTATIONS portrait (bundle id, version, orientations, device family, icon
#              catalog, launch screen, entitlements: see cmake/DeIos.cmake). On iOS the bundle
#              also gets game.toml, the ASSETS manifest (under its own file name) and the pack.
#
# The game directory is <current binary dir>/<name>. It holds the game binary and game.toml, and
# it is `game:/` at run time: `dengine --game` mounts the library's directory, and a Shipping
# executable's own directory is `game:/` anyway.
#
# Two forms, the same game code (DE_GAME_DYLIB tells which one this configuration builds):
#
#   Library (Debug, Dev, Release): a MODULE library `<name>` (game.dll, libgame.so,
#   libgame.dylib), compiled with hidden visibility, that exports de_game_get_api only. The
#   target `run_<name>` builds it and the host, then runs `dengine --game <library>`.
#
#   Static (Shipping): a static library `<name>_static` with the game's code and an executable
#   `<name>` whose main() (generated from src/host/exe/static_main.c.in) calls de_host_run with
#   de_host_desc.static_api = de_game_get_api(). Nothing is loaded at run time. `run_<name>`
#   runs the executable.
#
#   iOS and iPadOS (DENG-886, DENG-889): always the static form, as a flat app bundle
#   <dir>/<name>.app (de_ios_bundle in cmake/DeIos.cmake). game.toml and the ASSETS pack are
#   copied into the bundle, which is game:/.
#   There is no run_<name> target: install and launch with xcrun simctl (tools/ios/sim_smoke.sh).
#
# Linking rule: the engine is linked into the host, never into a game library. The library
# leaves the engine's DE_API symbols undefined and binds them, when it is loaded, to the copy
# in the process:
#   - macOS: `-undefined dynamic_lookup`; the `dengine` executable links the whole static engine
#     and exports it. With DE_BUILD_SHARED the library links the shared `dengine` instead.
#   - Linux: a shared library may have undefined symbols; the `dengine` executable links the
#     whole static engine and exports it (-rdynamic). With DE_BUILD_SHARED, as on macOS.
#   - Windows: a DLL must link an import library for every symbol it uses, so the library
#     links the `dengine` import library, which needs DE_BUILD_SHARED=ON. Without it the
#     Windows build uses the static form for every build type (DE_GAME_DYLIB is FALSE).
# See the Trama page "Decision: A game library binds to the engine in the host process".
#
# Included from src/host/CMakeLists.txt. CMake functions are global, and tests/ and examples/
# are added after src/, so both can call de_add_game().
include_guard(GLOBAL)
include(DeIos)
include(DeHostTools)

if(DE_IS_SHIPPING)
    set(_de_game_dylib FALSE)
elseif(IOS)
    # iOS loads no code at run time: an app may not dlopen a library it did not ship signed in
    # its bundle, so every build type uses the static form, built as an .app (DENG-886).
    set(_de_game_dylib FALSE)
elseif(WIN32 AND NOT DE_BUILD_SHARED)
    set(_de_game_dylib FALSE)
    message(STATUS "dengine: de_add_game() builds static game executables: a Windows game DLL "
                   "needs DE_BUILD_SHARED=ON")
else()
    set(_de_game_dylib TRUE)
endif()
# Global (tests/ and examples/ read it): TRUE when de_add_game() builds game libraries.
set(DE_GAME_DYLIB ${_de_game_dylib} CACHE INTERNAL "de_add_game() builds a game library")

# The export list of a game library on ELF platforms (macOS uses -exported_symbol). Global
# paths only below: de_add_game() runs in other directories, where variables set here are unset.
set(DE__GAME_EXPORTS_MAP "${CMAKE_BINARY_DIR}/de_game_exports.map" CACHE INTERNAL "")
set(DE__STATIC_MAIN_TEMPLATE "${DE_ROOT_DIR}/src/host/exe/static_main.c.in" CACHE INTERNAL "")
if(NOT WIN32 AND NOT APPLE)
    file(CONFIGURE OUTPUT "${DE__GAME_EXPORTS_MAP}"
         CONTENT "/* Generated by cmake/DeAddGame.cmake: a game library exports only this. */\n{\n  global: de_game_get_api;\n  local: *;\n};\n")
endif()

# Makes `target` (a MODULE library) a game library: platform file name in `dir`, hidden
# visibility, only de_game_get_api exported, and the engine's symbols bound at load time.
# Internal: de_add_game() uses it, and so do the host tests for their fixture libraries.
function(de__game_library target dir)
    set_target_properties(${target} PROPERTIES
        PREFIX "${CMAKE_SHARED_LIBRARY_PREFIX}"
        SUFFIX "${CMAKE_SHARED_LIBRARY_SUFFIX}"
        LIBRARY_OUTPUT_DIRECTORY "$<1:${dir}>"
        C_VISIBILITY_PRESET hidden
        CXX_VISIBILITY_PRESET hidden
        OBJC_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        FOLDER "dengine/games")
    if(DE_BUILD_SHARED)
        target_link_libraries(${target} PRIVATE dengine)
    else()
        target_link_libraries(${target} PRIVATE de_config)
        if(APPLE)
            target_link_options(${target} PRIVATE "LINKER:-undefined,dynamic_lookup")
        endif()
    endif()
    if(APPLE)
        target_link_options(${target} PRIVATE "LINKER:-exported_symbol,_de_game_get_api")
    elseif(NOT WIN32)
        target_link_options(${target} PRIVATE "LINKER:--version-script=${DE__GAME_EXPORTS_MAP}")
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${DE__GAME_EXPORTS_MAP}")
    endif()
endfunction()

function(de_add_game)
    cmake_parse_arguments(PARSE_ARGV 0 G "" "NAME;GAME_TOML;ASSETS;PACK_NAME"
                          "SOURCES;IOS_BUNDLE")
    if(G_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "de_add_game: unknown arguments: ${G_UNPARSED_ARGUMENTS}")
    endif()
    if(NOT G_NAME OR NOT G_NAME MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
        message(FATAL_ERROR "de_add_game: NAME must be an identifier (got '${G_NAME}')")
    endif()
    if(NOT G_SOURCES)
        message(FATAL_ERROR "de_add_game(${G_NAME}): SOURCES is empty")
    endif()
    if(TARGET ${G_NAME})
        message(FATAL_ERROR "de_add_game: a target named '${G_NAME}' exists already")
    endif()

    set(dir "${CMAKE_CURRENT_BINARY_DIR}/${G_NAME}")
    file(MAKE_DIRECTORY "${dir}")
    if(G_GAME_TOML)
        cmake_path(ABSOLUTE_PATH G_GAME_TOML BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                   NORMALIZE OUTPUT_VARIABLE toml)
        if(NOT EXISTS "${toml}")
            message(FATAL_ERROR "de_add_game(${G_NAME}): GAME_TOML '${toml}' does not exist")
        endif()
        # Copied again whenever the source changes (configure_file re-runs configure).
        configure_file("${toml}" "${dir}/game.toml" COPYONLY)
    endif()

    if(DE_GAME_DYLIB)
        add_library(${G_NAME} MODULE ${G_SOURCES})
        de__game_library(${G_NAME} "${dir}")
        if(TARGET dengine_exe)
            add_custom_target(run_${G_NAME}
                COMMAND dengine_exe --game "$<TARGET_FILE:${G_NAME}>"
                DEPENDS ${G_NAME} dengine_exe
                WORKING_DIRECTORY "${dir}"
                COMMENT "Running ${G_NAME} in the dengine host"
                USES_TERMINAL
                VERBATIM)
        endif()
        set(form library)
    else()
        add_library(${G_NAME}_static STATIC ${G_SOURCES})
        target_link_libraries(${G_NAME}_static PUBLIC dengine)
        set_target_properties(${G_NAME}_static PROPERTIES FOLDER "dengine/games")

        set(DE_GAME_NAME "${G_NAME}")
        set(main_c "${CMAKE_CURRENT_BINARY_DIR}/${G_NAME}_static_main.c")
        configure_file("${DE__STATIC_MAIN_TEMPLATE}" "${main_c}" @ONLY)
        add_executable(${G_NAME} "${main_c}")
        target_link_libraries(${G_NAME} PRIVATE ${G_NAME}_static dengine)
        # The D3D12 Agility SDK runtime next to the game (DENG-285): main() exports
        # D3D12SDKVersion / D3D12SDKPath. A no-op without the D3D12 backend.
        if(COMMAND de_d3d12_agility_deploy)
            de_d3d12_agility_deploy(${G_NAME})
        endif()
        set_target_properties(${G_NAME} PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "$<1:${dir}>"
            FOLDER "dengine/games")
        if(IOS)
            set(resources "")
            if(G_GAME_TOML)
                list(APPEND resources "${dir}/game.toml")
            endif()
            # The pack first: it is a bundle resource, and the bundle is signed after the
            # resources are copied.
            if(G_ASSETS)
                de__game_pack(${G_NAME} "${dir}" "${G_ASSETS}" "${G_PACK_NAME}")
                get_target_property(_pack ${G_NAME} DE_GAME_PACK)
                if(_pack)
                    list(APPEND resources "${_pack}")
                endif()
                # The manifest too: the game loads it (game:/<file name>) for the asset ids and
                # types, and the pack overrides its sources. Nothing else from the source tree.
                get_target_property(_manifest ${G_NAME} DE_GAME_ASSETS)
                list(APPEND resources "${_manifest}")
            endif()
            # IOS_BUNDLE RESOURCES are added to these (one RESOURCES list for de_ios_bundle).
            cmake_parse_arguments(_ib "" "" "RESOURCES" ${G_IOS_BUNDLE})
            # DENG-897: the plist takes [window] requires_fullscreen and orientations from
            # game.toml; IOS_BUNDLE arguments override them (the last GAME_TOML wins).
            set(_ib_toml "")
            if(G_GAME_TOML)
                set(_ib_toml GAME_TOML "${toml}")
            endif()
            de_ios_bundle(${G_NAME} ${_ib_toml} ${_ib_UNPARSED_ARGUMENTS}
                          RESOURCES ${resources} ${_ib_RESOURCES})
        else()
            add_custom_target(run_${G_NAME}
                COMMAND ${G_NAME}
                DEPENDS ${G_NAME}
                WORKING_DIRECTORY "${dir}"
                COMMENT "Running ${G_NAME}"
                USES_TERMINAL
                VERBATIM)
        endif()
        set(form static)
    endif()
    set_target_properties(${G_NAME} PROPERTIES DE_GAME_DIR "${dir}" DE_GAME_FORM ${form})
    if(G_ASSETS)
        if(NOT IOS) # iOS cooked it above, before the bundle
            de__game_pack(${G_NAME} "${dir}" "${G_ASSETS}" "${G_PACK_NAME}")
        endif()
    elseif(G_PACK_NAME)
        message(FATAL_ERROR "de_add_game(${G_NAME}): PACK_NAME needs ASSETS")
    endif()
endfunction()

# DENG-789: the build-time cook of de_add_game(ASSETS): `de-cook cook <manifest>` into
# <dir>/<pack>.dpak, in the build types without the in-process cooker (Release, Shipping). The
# target <game>_pack runs it and the game target depends on it. de-cook is a host tool: tools/
# may be added after this call (the engine's own tests), so it is named in generator expressions
# and target-level dependencies only. The cook cache is in the binary dir, never the source tree.
function(de__game_pack game dir manifest pack)
    cmake_path(ABSOLUTE_PATH manifest BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
    if(NOT EXISTS "${manifest}" OR IS_DIRECTORY "${manifest}")
        message(FATAL_ERROR "de_add_game(${game}): ASSETS '${manifest}' is not a file")
    endif()
    if(NOT pack)
        set(pack game)
    endif()
    if(NOT pack MATCHES "^[A-Za-z0-9_][A-Za-z0-9_.-]*$")
        message(FATAL_ERROR "de_add_game(${game}): PACK_NAME must be 1 to 64 of A-Z a-z 0-9 _ - . "
                            "(not first), got '${pack}'")
    endif()
    set_target_properties(${game} PROPERTIES DE_GAME_ASSETS "${manifest}" DE_GAME_PACK "")

    # Only the build types without the in-process cooker (src/asset/CMakeLists.txt). The presets
    # are single-config (Ninja). A multi-config generator is not supported: it gets a status line
    # and no pack. Global property, not DE_MULTI_CONFIG: a game calls this from its own
    # directory, where the engine's directory variables are not set.
    if(IOS)
        de__game_pack_ios(${game} "${dir}" "${manifest}" "${pack}")
        return()
    endif()
    get_property(multi GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    if(multi)
        message(STATUS "de_add_game(${game}): ASSETS is not cooked with a multi-config "
                       "generator; use a single-config generator (the presets use Ninja)")
        return()
    endif()
    if(NOT CMAKE_BUILD_TYPE MATCHES "^([Rr][Ee][Ll][Ee][Aa][Ss][Ee]|[Ss][Hh][Ii][Pp][Pp][Ii][Nn][Gg])$")
        return() # Debug, Dev: the in-process cooker cooks the sources
    endif()
    if(NOT DE_BUILD_TOOLS OR (CMAKE_CROSSCOMPILING AND NOT CMAKE_CROSSCOMPILING_EMULATOR))
        message(WARNING "de_add_game(${game}): ASSETS is not cooked (DE_BUILD_TOOLS is OFF or "
                        "this is a cross build): this ${CMAKE_BUILD_TYPE} build has no "
                        "${pack}.dpak, so the game's own shaders will not load")
        return()
    endif()
    if(APPLE)
        set(platform macos)
    elseif(WIN32)
        set(platform windows)
    else()
        set(platform linux)
    endif()

    cmake_path(GET manifest PARENT_PATH manifest_dir)
    file(GLOB_RECURSE inputs CONFIGURE_DEPENDS LIST_DIRECTORIES false "${manifest_dir}/*")
    list(FILTER inputs EXCLUDE REGEX "/\\.decache/|/\\.git/|/\\.DS_Store$")
    set(out "${dir}/${pack}.dpak")
    set(cache "${CMAKE_CURRENT_BINARY_DIR}/${game}_decache")
    add_custom_command(
        OUTPUT "${out}"
        COMMAND "$<TARGET_FILE:de-cook>" cook "${manifest}" --platform ${platform}
                --out "${dir}" --pack-name "${pack}" --cache "${cache}" --quiet
        DEPENDS de-cook ${inputs}
        COMMENT "Cooking ${game} assets into ${pack}.dpak"
        VERBATIM)
    add_custom_target(${game}_pack DEPENDS "${out}")
    set_target_properties(${game}_pack PROPERTIES FOLDER "dengine/games")
    add_dependencies(${game} ${game}_pack)
    if(TARGET ${game}_static)
        add_dependencies(${game}_static ${game}_pack)
    endif()
    set_target_properties(${game} PROPERTIES DE_GAME_PACK "${out}")
endfunction()

# DENG-893: the iOS form of de__game_pack(), in every build type (iOS has no in-process cooker).
# The host de-cook runs under DE_HOST_COOK_ENV so that its metallibs are for this SDK. DENG-895:
# the pack is cooked as `--platform ios` (iphoneos) or `--platform ios-simulator`
# (iphonesimulator), with ASTC textures; the runtime rejects a pack for another platform. Each
# SDK keeps its own cache directory (the cache key also holds the platform and the deployment
# target).
function(de__game_pack_ios game dir manifest pack)
    de_host_tool(host_cook de-cook)
    if(NOT host_cook)
        message(WARNING "de_add_game(${game}): ASSETS is not cooked: no host de-cook in "
                        "DE_HOST_TOOLS_DIR ('${DE_HOST_TOOLS_DIR}'). Build it first "
                        "(cmake --build --preset dev --target de-cook de_engine_shaders_tool) "
                        "and re-run configure; without ${pack}.dpak the game's own assets "
                        "will not load")
        return()
    endif()
    cmake_path(GET manifest PARENT_PATH manifest_dir)
    file(GLOB_RECURSE inputs CONFIGURE_DEPENDS LIST_DIRECTORIES false "${manifest_dir}/*")
    list(FILTER inputs EXCLUDE REGEX "/\\.decache/|/\\.git/|/\\.DS_Store$")
    set(out "${dir}/${pack}.dpak")
    set(cache "${CMAKE_CURRENT_BINARY_DIR}/${game}_decache_${DE_IOS_SDK}")
    file(MAKE_DIRECTORY "${cache}")
    if(DE_IOS_SDK STREQUAL "iphonesimulator")
        set(platform ios-simulator)
    else()
        set(platform ios)
    endif()
    add_custom_command(
        OUTPUT "${out}"
        COMMAND ${DE_HOST_COOK_ENV} "${host_cook}" cook "${manifest}" --platform ${platform}
                --out "${dir}" --pack-name "${pack}" --cache "${cache}" --quiet
        DEPENDS "${host_cook}" ${inputs}
        COMMENT "Cooking ${game} assets into ${pack}.dpak (host de-cook, ${platform})"
        VERBATIM)
    add_custom_target(${game}_pack DEPENDS "${out}")
    set_target_properties(${game}_pack PROPERTIES FOLDER "dengine/games")
    add_dependencies(${game} ${game}_pack)
    if(TARGET ${game}_static)
        add_dependencies(${game}_static ${game}_pack)
    endif()
    set_target_properties(${game} PROPERTIES DE_GAME_PACK "${out}")
endfunction()
