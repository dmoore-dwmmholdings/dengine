# Unit tests of the headless session host and its game plug-in ABI (src/backend/session_*.c,
# DENG-942, DENG-953, Disegno DBE-R16 to DBE-R21). CTest names are session.<test>.
# The sample plug-in count21_plugin.c is built three ways: linked into the test (the device form),
# as a loadable module (the server form) and as a module with a wrong ABI major version.
# Skipped with the backend module (DE_WITH_BACKEND=OFF), except session_lan_client.
#
# DENG-1439: the joining side of LAN sessions (codecs, browser, join checks) against module
# session_client alone, so it also builds and runs on the iOS simulator, where de_backend is off.
# No host: the fake DNS-SD of fake_mdns.c and one join to a closed loopback port.
if(TARGET de_session_client)
    de_add_test(NAME session_lan_client
        SOURCES test_session_lan_client.c fake_mdns.c
        LIBS de_session_client
        TIMEOUT 60)
endif()

if(TARGET de_backend)
    foreach(_c21 count21_plugin count21_bad_plugin)
        add_library(${_c21} MODULE count21_plugin.c)
        target_include_directories(${_c21} PRIVATE "${DE_ROOT_DIR}/include")
        target_compile_definitions(${_c21} PRIVATE COUNT21_SHARED=1)
        set_target_properties(${_c21} PROPERTIES PREFIX "" C_VISIBILITY_PRESET hidden)
    endforeach()
    target_compile_definitions(count21_bad_plugin PRIVATE COUNT21_ABI_MAJOR=2u)

    de_add_test(NAME session
        SOURCES test_session.c count21_plugin.c
        LIBS de_backend)
    if(TARGET test_session)
        add_dependencies(test_session count21_plugin count21_bad_plugin)
        target_compile_definitions(test_session PRIVATE
            COUNT21_PLUGIN_PATH="$<TARGET_FILE:count21_plugin>"
            COUNT21_BAD_PLUGIN_PATH="$<TARGET_FILE:count21_bad_plugin>")
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/session_tmp")
        target_compile_definitions(test_session PRIVATE
            "DE_SESSION_TEST_TMP=\"${CMAKE_CURRENT_BINARY_DIR}/session_tmp\"")
    endif()
    # DENG-1086: the session host over the encrypted UDP transport (127.0.0.1, ephemeral ports).
    de_add_test(NAME session_udp
        SOURCES test_session_udp.c count21_plugin.c
        LIBS de_backend
        TIMEOUT 120)
    # DENG-1088: LAN discovery and join tickets. DNS-SD is the in-process fake (fake_mdns.c): no
    # multicast, nothing on port 5353. Ticket and session traffic on 127.0.0.1, ephemeral ports.
    de_add_test(NAME session_lan
        SOURCES test_session_lan.c fake_mdns.c count21_plugin.c
        LIBS de_backend
        TIMEOUT 120)
    # DENG-944, PFL-R89.AC2: real advertise and browse through the OS DNS-SD service on this
    # machine, timed against the 3 s budget. Sends multicast, so it skips unless DE_LAN_LIVE=1, and
    # it has no `unit` label: `DE_LAN_LIVE=1 ctest --preset dev -L lan_live`.
    de_add_test(NAME session_lan_live
        SOURCES test_session_lan_live.c
        LIBS de_backend
        LABELS lan_live network
        TIMEOUT 60)
    # DENG-1089: the session host service and `de-session-host` (config, health, clean stop). The
    # executable is started as a child process on POSIX hosts (127.0.0.1, ephemeral ports).
    de_add_test(NAME session_service
        SOURCES test_session_service.c
                "${DE_ROOT_DIR}/tests/unit/backend/backend_test_client.c"
                "${DE_ROOT_DIR}/tests/unit/backend/auth_test_support.c"
        LIBS de_backend
        TIMEOUT 120)
    if(TARGET test_session_service)
        add_dependencies(test_session_service count21_plugin)
        target_include_directories(test_session_service PRIVATE "${DE_ROOT_DIR}/src"
            "${DE_ROOT_DIR}/tests/unit/backend")
        # DENG-1106: device sign-in for the two-host test.
        target_link_libraries(test_session_service PRIVATE de_tp_monocypher)
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/session_tmp")
        target_compile_definitions(test_session_service PRIVATE
            COUNT21_PLUGIN_PATH="$<TARGET_FILE:count21_plugin>"
            "DE_SESSION_TEST_TMP=\"${CMAKE_CURRENT_BINARY_DIR}/session_tmp\"")
        # tests/ is configured before tools/, so the target is named, not tested with if(TARGET).
        if(DE_BUILD_TOOLS AND NOT CMAKE_CROSSCOMPILING)
            add_dependencies(test_session_service de-session-host)
            target_compile_definitions(test_session_service PRIVATE
                DE_SESSION_HOST_EXE="$<TARGET_FILE:de-session-host>")
        endif()
    endif()
endif()
