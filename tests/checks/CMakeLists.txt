# tests/checks: build-output checks (DENG-364).
#
#   deterministic_asm_check  ctest (label `check`): disassembles every object of the deterministic
#                            code and fails on an FMA or approximate-reciprocal instruction
#                            (SPEC §5.7 rule 1). The objects are those of every DETERMINISTIC
#                            module and every file passed to de_mark_deterministic_sources()
#                            (cmake/DeModule.cmake records both). Uses llvm-objdump or objdump;
#                            without one the test is reported as skipped. It first builds the
#                            targets that own those objects (CI's check job only configures), so
#                            it runs serially: no other test may drive the build at that time.
#
# The object list is written at generate time, after every module is defined (a deferred call at
# the end of the top-level directory), because tools/ and examples/ are added after tests/.

find_program(DE_OBJDUMP NAMES llvm-objdump objdump
    DOC "Disassembler for deterministic_asm_check (llvm-objdump or objdump)")

add_test(NAME linux_pkgconfig_isolation
    COMMAND "${CMAKE_COMMAND}"
        "-DDE_TOOLCHAIN=${DE_ROOT_DIR}/cmake/toolchains/linux-sysroot.cmake"
        "-DDE_TEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/pkgconfig-isolation"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check_linux_pkgconfig.cmake")
set_tests_properties(linux_pkgconfig_isolation PROPERTIES LABELS check
    SKIP_REGULAR_EXPRESSION "linux_pkgconfig_isolation: SKIPPED" TIMEOUT 30)

# DENG-897: the iOS Info.plist keys from game.toml [window] (script mode, runs on every host).
add_test(NAME ios_plist_window_keys
    COMMAND "${CMAKE_COMMAND}" "-DDE_ROOT_DIR=${DE_ROOT_DIR}"
        "-DDE_TEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/ios-plist"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check_ios_plist.cmake")
set_tests_properties(ios_plist_window_keys PROPERTIES LABELS check TIMEOUT 30)

# DENG-916: de_ios_bundle(RESOURCE_DIRS) builds a tiny simulator bundle and checks the nested files
# and the signature. macOS only (skipped elsewhere); builds only, launches nothing.
add_test(NAME ios_resource_dirs
    COMMAND "${CMAKE_COMMAND}" "-DDE_ROOT_DIR=${DE_ROOT_DIR}"
        "-DDE_TEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/ios-resource-dirs"
        "-DDE_GENERATOR_PROGRAM=${CMAKE_MAKE_PROGRAM}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check_ios_resource_dirs.cmake")
set_tests_properties(ios_resource_dirs PROPERTIES LABELS check TIMEOUT 180
    SKIP_REGULAR_EXPRESSION "ios_resource_dirs: SKIPPED")

# DENG-988: tools/ios/merge_plist.py (every host with Python), then de_ios_native() in a tiny
# simulator app: Info.plist fragments, URL schemes, frameworks, ARC. Builds only, launches nothing.
add_test(NAME ios_native_modules
    COMMAND "${CMAKE_COMMAND}" "-DDE_ROOT_DIR=${DE_ROOT_DIR}"
        "-DDE_TEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/ios-native-modules"
        "-DDE_GENERATOR_PROGRAM=${CMAKE_MAKE_PROGRAM}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check_ios_native.cmake")
set_tests_properties(ios_native_modules PROPERTIES LABELS check TIMEOUT 180
    SKIP_REGULAR_EXPRESSION "ios_native_modules: SKIPPED")

# DENG-918: tools/ios/provision.sh's xcodebuild arguments (Xcode 27 needs -scheme with
# -derivedDataPath). A dry run plus `xcodebuild -showBuildSettings`: no Apple account, device,
# signing or network. macOS with Xcode only (skipped elsewhere).
if(CMAKE_HOST_APPLE)
    add_test(NAME ios_provision_args
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/check_ios_provision.sh"
            "${CMAKE_CURRENT_BINARY_DIR}/ios-provision-args")
    set_tests_properties(ios_provision_args PROPERTIES LABELS check TIMEOUT 180
        SKIP_REGULAR_EXPRESSION "ios_provision_args: SKIPPED")
endif()

set(_de_det_list "${CMAKE_CURRENT_BINARY_DIR}/deterministic_objects_$<CONFIG>.txt")

function(de__write_deterministic_objects out)
    get_property(targets GLOBAL PROPERTY DE_DETERMINISTIC_TARGETS)
    get_property(sources GLOBAL PROPERTY DE_DETERMINISTIC_SOURCES)
    # One line per entry: "<kind> <target> <what> <object>|<object>...". The check fails on an
    # entry with no object, so a source the regex cannot find is an error, not a silent pass.
    # The first line, "build <target>...", lists the targets the check builds first.
    set(lines "")
    set(build_targets "")
    foreach(t IN LISTS targets)
        if(TARGET ${t})
            list(APPEND build_targets ${t})
            string(APPEND lines "module ${t} * $<JOIN:$<TARGET_OBJECTS:${t}>,|>\n")
        endif()
    endforeach()
    foreach(entry IN LISTS sources)
        string(REPLACE "|" ";" parts "${entry}")
        list(GET parts 0 t)
        list(GET parts 1 rel)
        if(NOT TARGET ${t})
            continue() # module skipped (DE_WITH_<X>=OFF, headless): nothing was built
        endif()
        list(APPEND build_targets ${t})
        # Ninja and Makefiles name the object <target>.dir/<relative source path>.o (.obj);
        # TARGET_OBJECTS may spell it <target>.dir/./<path>.
        string(REGEX REPLACE "([][.+*?^$()|{}])" "\\\\\\1" t_re "${t}.dir")
        string(REGEX REPLACE "([][.+*?^$()|{}])" "\\\\\\1" rel_re "${rel}")
        set(re "/${t_re}/(\\./)?${rel_re}\\.(o|obj)$")
        string(APPEND lines
            "source ${t} ${rel} $<JOIN:$<FILTER:$<TARGET_OBJECTS:${t}>,INCLUDE,${re}>,|>\n")
    endforeach()
    list(REMOVE_DUPLICATES build_targets)
    # CI can prepare the exact owning targets before the bounded disassembly
    # test. Keep the test's own build step for configure-only local invocations.
    add_custom_target(de_deterministic_objects)
    if(build_targets)
        add_dependencies(de_deterministic_objects ${build_targets})
    endif()
    set_target_properties(de_deterministic_objects PROPERTIES FOLDER "dengine/tests")
    list(JOIN build_targets " " build_targets)
    file(GENERATE OUTPUT "${out}" CONTENT "build ${build_targets}\n${lines}")
endfunction()
# A deferred call expands its arguments when it runs (in the top-level scope), so the path is
# substituted now with EVAL CODE.
cmake_language(EVAL CODE "
    cmake_language(DEFER DIRECTORY [[${CMAKE_SOURCE_DIR}]]
        CALL de__write_deterministic_objects [[${_de_det_list}]])")

add_test(NAME deterministic_asm_check
    COMMAND "${CMAKE_COMMAND}" "-DDE_OBJ_LIST=${_de_det_list}" "-DDE_OBJDUMP=${DE_OBJDUMP}"
            "-DDE_BUILD_DIR=${CMAKE_BINARY_DIR}" "-DDE_CONFIG=$<CONFIG>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_deterministic_asm.cmake")
set_tests_properties(deterministic_asm_check PROPERTIES
    LABELS check
    RUN_SERIAL TRUE
    SKIP_REGULAR_EXPRESSION "deterministic_asm_check: SKIPPED"
    TIMEOUT 120)

# DE_DEPRECATED(msg) (DENG-767): warns with the message on GCC/Clang; expands to nothing elsewhere.
# GNU-style compilers only (the checks pass GNU-style flags); skipped for clang-cl and MSVC.
foreach(_lang C CXX)
    if(CMAKE_${_lang}_COMPILER_ID MATCHES "^(Clang|AppleClang|GNU)$"
       AND NOT CMAKE_${_lang}_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        foreach(_mode warns fallback)
            string(TOLOWER "${_lang}" _l)
            add_test(NAME deprecated_macro_${_mode}_${_l}
                COMMAND "${CMAKE_COMMAND}"
                    "-DDE_COMPILER=${CMAKE_${_lang}_COMPILER}" -DDE_LANG=${_lang}
                    "-DDE_INCLUDE_DIR=${DE_ROOT_DIR}/include"
                    "-DDE_FIXTURE=${CMAKE_CURRENT_SOURCE_DIR}/deprecated/use_deprecated.c"
                    -DDE_MODE=${_mode}
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/check_deprecated_macro.cmake")
            set_tests_properties(deprecated_macro_${_mode}_${_l} PROPERTIES LABELS check TIMEOUT 60)
        endforeach()
    endif()
endforeach()

# DENG-941 (DBE-R34): every backend SQL statement is a literal with `?` parameters. The fixture
# run proves the check catches SQL built from input.
add_test(NAME backend_sql_literal_check
    COMMAND "${CMAKE_COMMAND}" "-DDE_SCAN_DIR=${DE_ROOT_DIR}/src/backend"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check_backend_sql.cmake")
set_tests_properties(backend_sql_literal_check PROPERTIES LABELS check TIMEOUT 30)
add_test(NAME backend_sql_literal_check_fixture
    COMMAND "${CMAKE_COMMAND}" "-DDE_SCAN_DIR=${CMAKE_CURRENT_SOURCE_DIR}/backend_sql"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check_backend_sql.cmake")
set_tests_properties(backend_sql_literal_check_fixture PROPERTIES LABELS check TIMEOUT 30
    WILL_FAIL TRUE)
add_test(NAME backend_error_codes_check
    COMMAND "${CMAKE_COMMAND}" "-DDE_SCAN_DIR=${DE_ROOT_DIR}/src/backend"
        "-DDE_HEADER=${DE_ROOT_DIR}/include/dengine/de_backend_client.h"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check_backend_error_codes.cmake")
set_tests_properties(backend_error_codes_check PROPERTIES LABELS check TIMEOUT 30)
add_test(NAME backend_error_codes_check_fixture
    COMMAND "${CMAKE_COMMAND}" "-DDE_SCAN_DIR=${CMAKE_CURRENT_SOURCE_DIR}/backend_error_codes"
        "-DDE_HEADER=${DE_ROOT_DIR}/include/dengine/de_backend_client.h"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check_backend_error_codes.cmake")
set_tests_properties(backend_error_codes_check_fixture PROPERTIES LABELS check TIMEOUT 30
    WILL_FAIL TRUE)
