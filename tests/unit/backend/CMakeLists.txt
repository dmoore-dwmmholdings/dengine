# Unit tests of the backend service core (src/backend/, DENG-938, Disegno DBE-R1) and its
# authentication (DENG-939, DBE-R2, DBE-R29, DBE-R40). One executable, so CTest names are
# backend.<test>. The HTTP, server and auth tests use the internal header
# src/backend/backend_internal.h; the server tests talk to a loopback socket from the same thread.
# The auth tests sign Apple tokens with a test-only RSA key (auth_test_key.h) and device
# challenges with Monocypher. The rate-limit tests (DENG-940, DBE-R35) use both setups.
# test_play.c covers lobbies, matchmaking, leaderboards and saves (DENG-952, DBE-R13..R15).
# test_api.c covers the API conventions (DENG-955, DBE-R27, DBE-R28); its route-table and spec
# test also runs as backend_api_spec_check (label `check`). test_service.c test_hook_worker.c covers service hosting
# (DENG-995, DBE-R46): health, the service loop, and a forked crash-and-restart run (POSIX).
# test_secrets.c covers the Windows secret-file ACL rules on synthetic ACLs (every host) and real
# files (Windows), and the OS secret store (DENG-1074, DENG-1054, DBE-R31). Its Keychain round
# trip uses a temporary keychain and runs only with DE_TEST_KEYCHAIN=1.
# test_session_pool.c covers online mode (DENG-1087, DBE-R16): the session pool behind lobbies,
# join tickets and leaderboards, playing tests/unit/session/count21_plugin.c linked in, and the
# worker processes with tests/conformance/backend/crashing_plugin.c (DENG-1099, DBE-R17.AC3).
# test_session_worker.c (DENG-1103) covers the worker LOG frame parser; the pool tests with
# logging_plugin.c cover log records from worker processes reaching the parent log sinks.
# test_session_pool_pipeline.c (DENG-1102) plays the same games with and without pipelined worker
# calls and compares bytes, results and logs; and checks crash reaping and the hang timeout.
# test_matches.c covers match history (DENG-1094, DBE-R48): the route, retention, export, purge.
# Skipped with the module (DE_WITH_BACKEND=OFF).
if(TARGET de_backend)
    de_add_test(NAME backend
        SOURCES test_json.c test_http.c test_db.c test_server.c test_crypto.c test_auth.c
                test_ratelimit.c test_audit.c test_tenancy.c test_content.c test_play.c
                test_dev.c test_client.c test_content_meta.c test_profile.c test_api.c test_privacy.c test_backup.c test_service.c test_hook_worker.c test_hook_wire.c
                test_secrets.c test_session_pool.c test_session_pool_pipeline.c test_session_worker.c
                test_matches.c test_content_lookup.c test_db_cache.c
                logging_plugin.c
                "${DE_ROOT_DIR}/tests/unit/session/count21_plugin.c"
                "${DE_ROOT_DIR}/tests/conformance/backend/crashing_plugin.c"
                backend_test_client.c backend_test_client.h
                auth_test_support.c auth_test_support.h auth_test_key.h
        LIBS de_backend de_test_support)
    if(TARGET test_backend)
        target_include_directories(test_backend PRIVATE "${DE_ROOT_DIR}/src")
        target_link_libraries(test_backend PRIVATE de_tp_sqlite de_tp_monocypher)
        if(APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
            target_link_libraries(test_backend PRIVATE "-framework Security"
                "-framework CoreFoundation")
        elseif(WIN32)
            target_link_libraries(test_backend PRIVATE advapi32)
        endif()
        if(NOT CMAKE_CROSSCOMPILING)
            # DBE-R27.AC2: the published API spec and the route table cannot differ.
            add_test(NAME backend_api_spec_check
                COMMAND test_backend --filter=backend_api.spec_matches_route_table)
            set_tests_properties(backend_api_spec_check PROPERTIES LABELS check)
        endif()
    endif()
endif()
