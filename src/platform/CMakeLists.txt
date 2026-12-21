# src/platform: module `platform` (target de_platform), layer foundation. SPEC §6.
#
# One source per OS family for each area: *_win32.c on Windows, *_posix.c on macOS and Linux.
# de_atomic.h is an internal header (no source); other modules include "platform/de_atomic.h".
if(WIN32)
    set(_de_platform_os win32)
else()
    set(_de_platform_os posix)
endif()

set(_de_platform_libs "")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Threads REQUIRED)
    # The aggregate `dengine` library (created in src/) links this module's LIBS too, so the
    # imported target must be visible outside this directory.
    set_target_properties(Threads::Threads PROPERTIES IMPORTED_GLOBAL TRUE)
    list(APPEND _de_platform_libs Threads::Threads)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # dlopen/dlsym (dylib_posix.c). glibc 2.34+ has them in libc; older ones need libdl.
    list(APPEND _de_platform_libs ${CMAKE_DL_LIBS})
endif()
if(WIN32)
    # timeBeginPeriod (sleep_pacing.c), the fallback before high-resolution waitable timers.
    list(APPEND _de_platform_libs winmm)
endif()
if(WIN32)
    list(APPEND _de_platform_libs dbghelp) # MiniDumpWriteDump (crash_win32.c, DENG-251)
endif()
if(WIN32)
    list(APPEND _de_platform_libs user32) # SystemParametersInfoW (motion_win32.c, DENG-1004)
endif()
if(WIN32)
    list(APPEND _de_platform_libs dnsapi) # DnsServiceRegister/Browse/Resolve (mdns_win32.c, DENG-1088)
endif()
if(WIN32)
    list(APPEND _de_platform_libs winhttp) # the HTTPS client (http_win32.c, DENG-943)
endif()

de_add_module(
    NAME platform
    LAYER foundation
    SOURCES
        de_atomic.h
        thread_${_de_platform_os}.c
        time_${_de_platform_os}.c
        dylib_${_de_platform_os}.c
        sleep_pacing.c
        present_stats.h
        present_stats.c
        thread_timing.c
        vfs_internal.h
        vfs.c
        file_${_de_platform_os}.c
        known_dirs.c
        async_io.c
        crash_common.c
        crash_internal.h
        crash_${_de_platform_os}.c
        os_random.h
        os_random.c
    DEPS core
    LIBS ${_de_platform_libs}
)

# ---- Platform init, displays, windows, event pump (DENG-245) ----
# SDL3 backend in sdl/. A DE_HEADLESS build does not link SDL at all: sdl/platform_headless.c
# provides the same API (windows report DE_ERR_UNSUPPORTED). SDL headers stay inside sdl/.
if(TARGET de_platform)
    if(DE_HEADLESS)
        target_sources(de_platform PRIVATE sdl/platform_headless.c)
    else()
        target_sources(de_platform PRIVATE
            sdl/sdl_internal.h
            sdl/platform_sdl.c
            sdl/window_sdl.c
            sdl/display_sdl.c
            sdl/events_sdl.c)
        target_link_libraries(de_platform PRIVATE de_tp_sdl3)
        # The aggregate `dengine` library links each module's DE_MODULE_LIBS too.
        set_property(TARGET de_platform APPEND PROPERTY DE_MODULE_LIBS de_tp_sdl3)
    endif()
endif()

# Build ID for crash reports (DENG-251): `git rev-parse --short HEAD` at configure time, or
# "unknown" outside a git checkout. -DDE_BUILD_ID=<id> overrides it (CI, release builds). Only
# crash_common.c gets the definition, so a new commit rebuilds one file after reconfiguring.
set(DE_BUILD_ID "" CACHE STRING "Build ID written into crash reports (empty: git commit)")
set(_de_build_id "${DE_BUILD_ID}")
if(_de_build_id STREQUAL "")
    set(_de_build_id "unknown")
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
            WORKING_DIRECTORY "${DE_ROOT_DIR}"
            OUTPUT_VARIABLE _de_git_head
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
            RESULT_VARIABLE _de_git_rc)
        if(_de_git_rc EQUAL 0 AND _de_git_head MATCHES "^[0-9a-f]+$")
            set(_de_build_id "${_de_git_head}")
        endif()
    endif()
endif()
if(NOT _de_build_id MATCHES "^[A-Za-z0-9._+-]+$")
    message(FATAL_ERROR "DE_BUILD_ID '${_de_build_id}' may only use A-Z a-z 0-9 . _ + -")
endif()
# The value the build uses, for tests (tests/unit/platform/CMakeLists.txt).
set(DE_BUILD_ID_VALUE "${_de_build_id}" CACHE INTERNAL "Build ID compiled into de_platform")
if(TARGET de_platform)
    set_property(SOURCE crash_common.c APPEND PROPERTY
        COMPILE_DEFINITIONS "DE_BUILD_ID=\"${_de_build_id}\"")
endif()

# ---- Raw input devices, gamepads, sensors, clipboard, cursor, text input, dialogs (DENG-246) ----
# Same split as above: the SDL files, or SDL-free stubs in a DE_HEADLESS build.
if(TARGET de_platform)
    if(DE_HEADLESS)
        target_sources(de_platform PRIVATE sdl/devices_headless.c)
    else()
        target_sources(de_platform PRIVATE
            sdl/input_sdl.c
            sdl/gamepad_sdl.c
            sdl/sensor_sdl.c
            sdl/clipboard_sdl.c
            sdl/cursor_sdl.c
            sdl/dialog_sdl.c)
    endif()
endif()

# ---- Native window handles and graphics surfaces (DENG-250) ----
# surface_sdl.c: Win32 window handle, Metal view, Vulkan surfaces through SDL (SDL opens the Vulkan
# loader at run time; nothing links it). surface_metal.m (macOS): the CAMetalLayer property that C
# cannot set, with ARC. Root CMakeLists.txt enables OBJC on Apple.
if(TARGET de_platform AND NOT DE_HEADLESS)
    target_sources(de_platform PRIVATE sdl/surface_sdl.c)
    if(APPLE)
        target_sources(de_platform PRIVATE sdl/surface_metal.m)
        set_source_files_properties(sdl/surface_metal.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set(_de_surface_frameworks
            "$<LINK_LIBRARY:FRAMEWORK,QuartzCore>" "$<LINK_LIBRARY:FRAMEWORK,Foundation>")
        target_link_libraries(de_platform PRIVATE ${_de_surface_frameworks})
        set_property(TARGET de_platform APPEND PROPERTY DE_MODULE_LIBS ${_de_surface_frameworks})
    endif()
    # window_uikit.m (iOS and iPadOS, DENG-888): the window scene's orientation and rotation
    # requests, which C cannot reach.
    if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        target_sources(de_platform PRIVATE sdl/window_uikit.m)
        set_source_files_properties(sdl/window_uikit.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set(_de_uikit_frameworks "$<LINK_LIBRARY:FRAMEWORK,UIKit>")
        target_link_libraries(de_platform PRIVATE ${_de_uikit_frameworks})
        set_property(TARGET de_platform APPEND PROPERTY DE_MODULE_LIBS ${_de_uikit_frameworks})
    endif()
endif()

# ---- Accessibility bridge (DENG-1327) ----
# a11y_appkit.m (macOS): NSAccessibilityElement tree in a transparent view over the content view,
# with ARC. iOS and iPadOS: a11y_uikit.m (UIAccessibilityElement, DENG-1337). Every other: a11y_stub.c (DE_ERR_UNSUPPORTED). The window variant is
# sdl/a11y_sdl.c (headless builds: platform_headless.c).
if(TARGET de_platform)
    if(APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
        target_sources(de_platform PRIVATE a11y_internal.h a11y_appkit.m)
        set_source_files_properties(a11y_appkit.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set(_de_a11y_frameworks "$<LINK_LIBRARY:FRAMEWORK,AppKit>")
        target_link_libraries(de_platform PRIVATE ${_de_a11y_frameworks})
        set_property(TARGET de_platform APPEND PROPERTY DE_MODULE_LIBS ${_de_a11y_frameworks})
    elseif(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        # DENG-1337: UIAccessibilityElement tree in a transparent view over the game view.
        target_sources(de_platform PRIVATE a11y_internal.h a11y_uikit.m)
        set_source_files_properties(a11y_uikit.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set(_de_a11y_frameworks "$<LINK_LIBRARY:FRAMEWORK,UIKit>")
        target_link_libraries(de_platform PRIVATE ${_de_a11y_frameworks})
        set_property(TARGET de_platform APPEND PROPERTY DE_MODULE_LIBS ${_de_a11y_frameworks})
    else()
        target_sources(de_platform PRIVATE a11y_internal.h a11y_stub.c)
    endif()
    if(NOT DE_HEADLESS)
        target_sources(de_platform PRIVATE sdl/a11y_sdl.c)
    endif()
endif()

# ---- Local notifications (DENG-982) ----
# notify_common.c (argument checks, permission cache, the opened-id queue the pump drains) on every
# platform. The backend is notify_uikit.m (UNUserNotificationCenter) on iOS and iPadOS, and
# notify_stub.c (DE_ERR_UNSUPPORTED after the same checks) everywhere else, headless included.
if(TARGET de_platform)
    target_sources(de_platform PRIVATE notify_internal.h notify_common.c)
    if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        target_sources(de_platform PRIVATE notify_uikit.m)
        set_source_files_properties(notify_uikit.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set(_de_notify_frameworks
            "$<LINK_LIBRARY:FRAMEWORK,UserNotifications>" "$<LINK_LIBRARY:FRAMEWORK,UIKit>"
            "$<LINK_LIBRARY:FRAMEWORK,Foundation>")
        target_link_libraries(de_platform PRIVATE ${_de_notify_frameworks})
        set_property(TARGET de_platform APPEND PROPERTY DE_MODULE_LIBS ${_de_notify_frameworks})
    else()
        target_sources(de_platform PRIVATE notify_stub.c)
    endif()
endif()

# ---- Device haptics (DENG-983) ----
# haptics_common.c (argument checks, names) on every platform. The backend is haptics_uikit.m
# (UIFeedbackGenerator) on iOS and iPadOS, and haptics_stub.c (DE_ERR_UNSUPPORTED after the same
# checks) everywhere else, headless included.
if(TARGET de_platform)
    target_sources(de_platform PRIVATE haptics_internal.h haptics_common.c)
    if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        target_sources(de_platform PRIVATE haptics_uikit.m)
        set_source_files_properties(haptics_uikit.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set(_de_haptics_frameworks "$<LINK_LIBRARY:WEAK_FRAMEWORK,CoreHaptics>"
                                   "$<LINK_LIBRARY:FRAMEWORK,UIKit>"
                                   "$<LINK_LIBRARY:FRAMEWORK,Foundation>")
        target_link_libraries(de_platform PRIVATE ${_de_haptics_frameworks})
        set_property(TARGET de_platform APPEND PROPERTY DE_MODULE_LIBS ${_de_haptics_frameworks})
    else()
        target_sources(de_platform PRIVATE haptics_stub.c)
    endif()
endif()

# ---- Device motion and Reduce Motion (DENG-1004) ----
# motion_common.c (sensor fusion, the Reduce Motion cache the pump reports) on every platform.
# Device motion: motion_uikit.m (CoreMotion) on iOS and iPadOS, sdl/sensor_sdl.c plus the fusion
# elsewhere, sdl/devices_headless.c (DE_ERR_UNSUPPORTED) in headless builds. The Reduce Motion
# query: motion_uikit.m (UIAccessibility), motion_appkit.m (NSWorkspace), motion_win32.c
# (SPI_GETCLIENTAREAANIMATION), or motion_stub.c (false) on Linux, Android and headless builds.
if(TARGET de_platform)
    target_sources(de_platform PRIVATE motion_internal.h motion_common.c)
    if(DE_HEADLESS)
        target_sources(de_platform PRIVATE motion_stub.c)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        target_sources(de_platform PRIVATE motion_uikit.m)
        set_source_files_properties(motion_uikit.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set(_de_motion_frameworks "$<LINK_LIBRARY:FRAMEWORK,CoreMotion>"
                                  "$<LINK_LIBRARY:FRAMEWORK,UIKit>"
                                  "$<LINK_LIBRARY:FRAMEWORK,Foundation>")
        target_link_libraries(de_platform PRIVATE ${_de_motion_frameworks})
        set_property(TARGET de_platform APPEND PROPERTY DE_MODULE_LIBS ${_de_motion_frameworks})
    elseif(APPLE)
        target_sources(de_platform PRIVATE motion_appkit.m)
        set_source_files_properties(motion_appkit.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set(_de_motion_frameworks "$<LINK_LIBRARY:FRAMEWORK,AppKit>"
                                  "$<LINK_LIBRARY:FRAMEWORK,Foundation>")
        target_link_libraries(de_platform PRIVATE ${_de_motion_frameworks})
        set_property(TARGET de_platform APPEND PROPERTY DE_MODULE_LIBS ${_de_motion_frameworks})
    elseif(WIN32)
        target_sources(de_platform PRIVATE motion_win32.c) # user32: _de_platform_libs above
    else()
        target_sources(de_platform PRIVATE motion_stub.c)
    endif()
endif()

# ---- Share sheet (DENG-984) ----
# share_common.c (argument checks, names) on every platform. The backend is share_uikit.m
# (UIActivityViewController) on iOS and iPadOS, and share_stub.c (DE_ERR_UNSUPPORTED after the same
# checks) everywhere else, headless included.
if(TARGET de_platform)
    target_sources(de_platform PRIVATE share_internal.h share_common.c)
    if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        target_sources(de_platform PRIVATE share_uikit.m)
        set_source_files_properties(share_uikit.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set(_de_share_frameworks "$<LINK_LIBRARY:FRAMEWORK,UIKit>"
                                 "$<LINK_LIBRARY:FRAMEWORK,CoreGraphics>"
                                 "$<LINK_LIBRARY:FRAMEWORK,Foundation>")
        target_link_libraries(de_platform PRIVATE ${_de_share_frameworks})
        set_property(TARGET de_platform APPEND PROPERTY DE_MODULE_LIBS ${_de_share_frameworks})
    else()
        target_sources(de_platform PRIVATE share_stub.c)
    endif()
endif()

# ---- File picker (DENG-1352) ----
# filepick_common.c (argument checks, request and completion state machine) on every platform. The
# backend is filepick_uikit.m (PHPicker, UIDocumentPicker) on iOS and iPadOS, filepick_appkit.m
# (NSOpenPanel) on macOS and filepick_stub.c (DE_ERR_UNSUPPORTED after the same checks) everywhere
# else. Tests inject their own backend.
if(TARGET de_platform)
    target_sources(de_platform PRIVATE filepick_internal.h filepick_common.c)
    if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        target_sources(de_platform PRIVATE filepick_apple.h filepick_apple.m filepick_uikit.m)
        set_source_files_properties(filepick_apple.m filepick_uikit.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set(_de_filepick_frameworks "$<LINK_LIBRARY:FRAMEWORK,UIKit>"
                                    "$<LINK_LIBRARY:FRAMEWORK,PhotosUI>"
                                    "$<LINK_LIBRARY:WEAK_FRAMEWORK,UniformTypeIdentifiers>"
                                    "$<LINK_LIBRARY:FRAMEWORK,Foundation>")
    elseif(APPLE)
        target_sources(de_platform PRIVATE filepick_apple.h filepick_apple.m filepick_appkit.m)
        set_source_files_properties(filepick_apple.m filepick_appkit.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set(_de_filepick_frameworks "$<LINK_LIBRARY:FRAMEWORK,AppKit>"
                                    "$<LINK_LIBRARY:WEAK_FRAMEWORK,UniformTypeIdentifiers>"
                                    "$<LINK_LIBRARY:FRAMEWORK,Foundation>")
    else()
        target_sources(de_platform PRIVATE filepick_stub.c)
    endif()
    if(_de_filepick_frameworks)
        target_link_libraries(de_platform PRIVATE ${_de_filepick_frameworks})
        set_property(TARGET de_platform APPEND PROPERTY DE_MODULE_LIBS ${_de_filepick_frameworks})
    endif()
endif()

# ---- DNS-SD service discovery (DENG-1088) ----
# mdns_common.c (name and type checks, TXT helpers) on every platform. The system backend is
# mdns_dnssd.c (dns_sd in libSystem, no extra link) on Apple platforms, mdns_win32.c (dnsapi) on
# Windows, mdns_avahi.c on Linux (DENG-1110: libavahi-client loaded with dlopen at run time, so no
# Avahi headers or link; the dl library is linked above), and mdns_stub.c (DE_ERR_UNSUPPORTED)
# everywhere else. Tests inject their own backend.
if(TARGET de_platform)
    target_sources(de_platform PRIVATE mdns_internal.h mdns_common.c)
    if(APPLE)
        target_sources(de_platform PRIVATE mdns_dnssd.c)
    elseif(WIN32)
        target_sources(de_platform PRIVATE mdns_win32.c)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_sources(de_platform PRIVATE mdns_avahi.h mdns_avahi.c)
        set_source_files_properties(mdns_avahi.c PROPERTIES COMPILE_DEFINITIONS
                                    DE_MDNS_AVAHI_SYSTEM=1)
    else()
        target_sources(de_platform PRIVATE mdns_stub.c)
    endif()
endif()

# ---- HTTPS client (DENG-943) ----
# http_common.c (request checks, worker threads, retries, cancellation, completion queue) on every
# platform. The backend is http_apple.m (NSURLSession, system trust) on Apple platforms,
# http_win32.c (WinHTTP, system trust; winhttp is linked above) on Windows and http_stub.c
# (DE_ERR_UNSUPPORTED) everywhere else. Tests inject their own backend.
if(TARGET de_platform)
    target_sources(de_platform PRIVATE http_internal.h http_common.c)
    if(APPLE)
        target_sources(de_platform PRIVATE http_apple.m)
        set_source_files_properties(http_apple.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set(_de_http_frameworks "$<LINK_LIBRARY:FRAMEWORK,Foundation>")
        target_link_libraries(de_platform PRIVATE ${_de_http_frameworks})
        set_property(TARGET de_platform APPEND PROPERTY DE_MODULE_LIBS ${_de_http_frameworks})
    elseif(WIN32)
        target_sources(de_platform PRIVATE http_win32.c)
    else()
        target_sources(de_platform PRIVATE http_stub.c)
    endif()
endif()

# ---- Game native modules (DENG-988) ----
# native_common.c (the registry and the dispatch) on every platform, headless included. The
# backend is native_uikit.m (UIApplication notifications to the modules) on iOS and iPadOS, and
# native_stub.c (no events) everywhere else. Games add their own native sources with
# de_ios_native() (cmake/DeIos.cmake); opened URLs reach the modules from sdl/events_sdl.c.
if(TARGET de_platform)
    target_sources(de_platform PRIVATE native_internal.h native_common.c)
    if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        target_sources(de_platform PRIVATE native_uikit.m)
        set_source_files_properties(native_uikit.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set(_de_native_frameworks "$<LINK_LIBRARY:FRAMEWORK,UIKit>"
                                  "$<LINK_LIBRARY:FRAMEWORK,Foundation>")
        target_link_libraries(de_platform PRIVATE ${_de_native_frameworks})
        set_property(TARGET de_platform APPEND PROPERTY DE_MODULE_LIBS ${_de_native_frameworks})
    else()
        target_sources(de_platform PRIVATE native_stub.c)
    endif()
endif()

# ---- File watching (DENG-248) ----
# watch_common.c (pending table, debounce, delivery) plus one backend per OS. Only Debug and
# Dev builds watch; the sources compile to stubs (DE_ERR_UNSUPPORTED) in Release and Shipping.
if(TARGET de_platform)
    target_sources(de_platform PRIVATE watch_internal.h watch_common.c)
    if(APPLE)
        target_sources(de_platform PRIVATE watch_fsevents.c)
        # FSEvents lives in CoreServices; CFArray/CFString in CoreFoundation.
        set(_de_watch_libs "-framework CoreServices" "-framework CoreFoundation")
        target_link_libraries(de_platform PRIVATE ${_de_watch_libs})
        # The aggregate `dengine` library links each module's DE_MODULE_LIBS too.
        set_property(TARGET de_platform APPEND PROPERTY DE_MODULE_LIBS ${_de_watch_libs})
    elseif(WIN32)
        target_sources(de_platform PRIVATE watch_win32.c)
    else()
        target_sources(de_platform PRIVATE watch_inotify.c)
    endif()
endif()
