# Unit tests of the platform module (src/platform/): threads, sync, TLS, atomics, time.
de_add_test(NAME platform SOURCES test_thread.c test_time.c LIBS de_platform)
if(TARGET test_platform)
    # The atomics test uses the internal header src/platform/de_atomic.h.
    target_include_directories(test_platform PRIVATE "${DE_ROOT_DIR}/src")
endif()

# Dynamic libraries (DENG-249): test_dylib loads the fixture library from dylib_fixture/.
add_subdirectory(dylib_fixture)
de_add_test(NAME dylib SOURCES test_dylib.c LIBS de_platform)
if(TARGET test_dylib)
    add_dependencies(test_dylib dylib_fixture)
    target_compile_definitions(test_dylib PRIVATE
        "DE_DYLIB_FIXTURE_PATH=\"$<TARGET_FILE:dylib_fixture>\""
        "DE_DYLIB_FIXTURE_DIR=\"$<TARGET_FILE_DIR:dylib_fixture>\"")
endif()

# Precise sleep and frame pacing (DENG-249). Label `timing`: wall-clock bounds, loosened when
# DE_CI or CI is set (shared runners).
de_add_test(NAME pacing SOURCES test_pacing.c LIBS de_platform LABELS unit timing)
if(TARGET test_pacing)
    # DENG-726: the contention test uses the internal header src/platform/de_atomic.h.
    target_include_directories(test_pacing PRIVATE "${DE_ROOT_DIR}/src")
endif()
if(TARGET test_pacing AND NOT (CMAKE_CROSSCOMPILING AND NOT CMAKE_CROSSCOMPILING_EMULATOR))
    # Run the timing tests alone: under `ctest -j` the stress tests of other modules preempt the
    # spin for tens of milliseconds. de_add_test() registers one CTest entry per TEST from a
    # generated file whose path its include file leaves in `_de_tests`; this file runs after it
    # (TEST_INCLUDE_FILES keeps the order) and marks every entry in it RUN_SERIAL.
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/test_pacing_serial.cmake" [=[
if(EXISTS "${_de_tests}")
    file(STRINGS "${_de_tests}" _de_pacing_adds REGEX "^add_test\\(")
    foreach(_de_line IN LISTS _de_pacing_adds)
        if(_de_line MATCHES "^add_test\\(\\[==\\[([^]]+)\\]==\\]")
            set_tests_properties("${CMAKE_MATCH_1}" PROPERTIES RUN_SERIAL TRUE)
        endif()
    endforeach()
endif()
]=])
    set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES
                 "${CMAKE_CURRENT_BINARY_DIR}/test_pacing_serial.cmake")
endif()

# DENG-247: virtual file system and async I/O, one executable each, so the CTest names are
# vfs.<test> and aio.<test>. The tests mount directories under the build tree as user:/ and
# never write into the real user profile. aio links de_test_support for the alloc guard.
de_add_test(NAME vfs SOURCES test_vfs.c LIBS de_platform)
de_add_test(NAME aio SOURCES test_async_io.c LIBS de_platform de_test_support
    LABELS unit tsan TIMEOUT 120)
foreach(_de_io_test test_vfs test_aio)
    if(TARGET ${_de_io_test})
        target_include_directories(${_de_io_test} PRIVATE "${DE_ROOT_DIR}/src")
        target_compile_definitions(${_de_io_test} PRIVATE
            DE_IO_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/${_de_io_test}_tmp")
    endif()
endforeach()

# Window, display and event-pump tests (DENG-245): their own executable, so they carry the
# `window` label (`ctest -L window`). They skip when no video driver can start. The tests that
# push SDL events use the internal header src/platform/sdl/sdl_internal.h and link SDL; a
# DE_HEADLESS build compiles them out and checks the stubs instead.
de_add_test(NAME window SOURCES test_window.c LIBS de_platform LABELS unit window)
if(TARGET test_window)
    target_include_directories(test_window PRIVATE "${DE_ROOT_DIR}/src")
    if(TARGET de_tp_sdl3)
        target_link_libraries(test_window PRIVATE de_tp_sdl3)
    endif()
endif()

# Crash handler (DENG-251): its own executable, so CTest names are crash.<test>. It uses the
# internal header src/platform/crash_internal.h and the alloc guard (handler_no_malloc).
de_add_test(NAME crash SOURCES test_crash.c LIBS de_platform de_test_support)
if(TARGET test_crash)
    target_include_directories(test_crash PRIVATE "${DE_ROOT_DIR}/src")
    target_compile_definitions(test_crash PRIVATE "DE_TEST_BUILD_ID=\"${DE_BUILD_ID_VALUE}\"")
endif()

# Local notifications (DENG-982): argument checks, the stub backend and the opened-id queue.
# Headless; uses the internal header src/platform/notify_internal.h.
de_add_test(NAME notify SOURCES test_notify.c LIBS de_platform)
if(TARGET test_notify)
    target_include_directories(test_notify PRIVATE "${DE_ROOT_DIR}/src")
endif()

# Device haptics (DENG-983): argument checks and the stub backend. Headless.
de_add_test(NAME device_haptics SOURCES test_device_haptics.c LIBS de_platform)
if(TARGET test_device_haptics)
    target_include_directories(test_device_haptics PRIVATE "${DE_ROOT_DIR}/src")
endif()

# Share sheet (DENG-984): argument checks and the stub backend. Headless.
de_add_test(NAME share SOURCES test_share.c LIBS de_platform)
if(TARGET test_share)
    target_include_directories(test_share PRIVATE "${DE_ROOT_DIR}/src")
endif()

# File picker (DENG-1352): argument checks and the request and completion state machine with a
# mocked backend. Headless.
de_add_test(NAME filepick SOURCES test_filepick.c LIBS de_platform)
if(TARGET test_filepick)
    target_include_directories(test_filepick PRIVATE "${DE_ROOT_DIR}/src")
endif()

# Game native modules (DENG-988): the registry, lookup, the generic call, lifecycle and URL
# dispatch, late-registration replay and DE_NATIVE_MODULE. Headless; the iOS observers need a
# device check.
de_add_test(NAME native_modules SOURCES test_native.c LIBS de_platform)
if(TARGET test_native_modules)
    target_include_directories(test_native_modules PRIVATE "${DE_ROOT_DIR}/src")
endif()

# Raw input devices (DENG-246): raw events, virtual gamepads, sensors, clipboard, cursor, text
# input and file dialogs. Its own executable, labelled `window` too (needs video for most tests,
# which skip without a driver). Uses the internal header to push SDL events and drive SDL virtual
# gamepads.
de_add_test(NAME devices SOURCES test_devices.c LIBS de_platform LABELS unit window)
if(TARGET test_devices)
    target_include_directories(test_devices PRIVATE "${DE_ROOT_DIR}/src")
    if(TARGET de_tp_sdl3)
        target_link_libraries(test_devices PRIVATE de_tp_sdl3)
    endif()
endif()

# Native window handles and graphics surfaces (DENG-250). Skips without a video driver; the Vulkan
# tests skip without a Vulkan loader (set SDL_VULKAN_LIBRARY to point at one). The test builds a
# minimal Vulkan instance with the Vulkan headers SDL ships (no loader is linked). On macOS a
# small Objective-C helper checks the layer's class.
de_add_test(NAME surface SOURCES test_surface.c LIBS de_platform LABELS unit window)
if(TARGET test_surface)
    target_include_directories(test_surface PRIVATE "${DE_ROOT_DIR}/src")
    if(TARGET SDL3-static)
        get_target_property(_de_sdl3_src SDL3-static SOURCE_DIR)
        target_include_directories(test_surface SYSTEM PRIVATE "${_de_sdl3_src}/src/video/khronos")
    endif()
    if(APPLE AND NOT DE_HEADLESS)
        target_sources(test_surface PRIVATE test_surface_metal.m)
        set_source_files_properties(test_surface_metal.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(test_surface PRIVATE "$<LINK_LIBRARY:FRAMEWORK,QuartzCore>")
    endif()
endif()

# File watching (DENG-248): its own executable, so CTest names are watch.<test>. Each test
# mounts its own directory under the build tree as scratch:/ and uses the internal header
# src/platform/watch_internal.h (pending-count hook). The tests wait for OS notifications in
# poll loops, hence the generous timeout.
de_add_test(NAME watch SOURCES test_watch.c LIBS de_platform TIMEOUT 120)
if(TARGET test_watch)
    target_include_directories(test_watch PRIVATE "${DE_ROOT_DIR}/src")
    target_compile_definitions(test_watch PRIVATE
        DE_IO_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}/test_watch_tmp")
endif()

# DENG-715: the DPI oracle reads AppKit backing coordinates, not SDL's pixel-size cache.
if(TARGET test_window AND APPLE AND NOT DE_HEADLESS)
    target_sources(test_window PRIVATE window_cocoa.m)
    set_source_files_properties(window_cocoa.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(test_window PRIVATE "$<LINK_LIBRARY:FRAMEWORK,AppKit>")
endif()

# DENG-1111: the address choice and format of the DNS-SD backends (no system API, no multicast).
de_add_test(NAME mdns_address SOURCES test_mdns_address.c LIBS de_platform de_net)
if(TARGET test_mdns_address)
    target_include_directories(test_mdns_address PRIVATE "${DE_ROOT_DIR}/src")
endif()

# DENG-1110: the Linux Avahi backend without avahi-daemon: missing libraries or symbols give
# DE_ERR_UNSUPPORTED, and the address, TXT and error translations. No multicast. On Linux the
# backend is in de_platform; elsewhere on POSIX the test compiles mdns_avahi.c itself.
if(NOT WIN32)
    de_add_test(NAME mdns_avahi SOURCES test_mdns_avahi.c LIBS de_platform)
    if(TARGET test_mdns_avahi)
        target_include_directories(test_mdns_avahi PRIVATE "${DE_ROOT_DIR}/src")
        if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_sources(test_mdns_avahi PRIVATE "${DE_ROOT_DIR}/src/platform/mdns_avahi.c")
        endif()
        target_link_libraries(test_mdns_avahi PRIVATE ${CMAKE_DL_LIBS})
    endif()
endif()

# Device motion and Reduce Motion (DENG-1004): fusion, Reduce Motion events, argument checks.
# Headless.
de_add_test(NAME motion SOURCES test_motion.c LIBS de_platform)
if(TARGET test_motion)
    target_include_directories(test_motion PRIVATE "${DE_ROOT_DIR}/src")
endif()

# Frame pacing statistics and the present time ring (DENG-1321): fake-clock timestamps, no waits.
de_add_test(NAME present_stats SOURCES test_present_stats.c LIBS de_platform LABELS unit timing)
if(TARGET test_present_stats)
    target_include_directories(test_present_stats PRIVATE "${DE_ROOT_DIR}/src")
endif()

# HTTPS client (DENG-943, PFL-R89). test_http drives the client core with a fake backend.
de_add_test(NAME http SOURCES test_http.c LIBS de_platform)
if(TARGET test_http)
    target_include_directories(test_http PRIVATE "${DE_ROOT_DIR}/src")
    target_compile_definitions(test_http PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
# test_http_loopback runs the platform backend against http_test_server.py on 127.0.0.1: the happy
# path over plain http, and the refusal of a self-signed certificate (PFL-R89.AC1). No internet.
if(NOT Python3_EXECUTABLE)
    find_package(Python3 3.9 QUIET COMPONENTS Interpreter)
endif()
if(Python3_EXECUTABLE)
    de_add_test(NAME http_loopback SOURCES test_http_loopback.c LIBS de_platform)
    if(TARGET test_http_loopback)
        target_compile_definitions(test_http_loopback PRIVATE _CRT_SECURE_NO_WARNINGS
            "DE_HTTP_TEST_PYTHON=\"${Python3_EXECUTABLE}\""
            "DE_HTTP_TEST_SERVER=\"${CMAKE_CURRENT_SOURCE_DIR}/http_test_server.py\"")
    endif()
endif()
# Public-host checks (example.com, badssl.com). Off by default: the default ctest needs no network.
option(DE_TEST_INTERNET "Build tests that need internet access (label: internet)" OFF)
if(DE_TEST_INTERNET)
    de_add_test(NAME http_internet SOURCES test_http_internet.c LIBS de_platform
                LABELS internet TIMEOUT 180)
endif()
