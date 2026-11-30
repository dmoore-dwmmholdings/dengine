# Unit tests of the backend service core (src/backend/, DENG-938, Disegno DBE-R1) and its
# authentication (DENG-939, DBE-R2, DBE-R29, DBE-R40). One executable, so CTest names are
# backend.<test>. The HTTP, server and auth tests use the internal header
# src/backend/backend_internal.h; the server tests talk to a loopback socket from the same thread.
# The auth tests sign Apple tokens with a test-only RSA key (auth_test_key.h) and device
# challenges with Monocypher. The rate-limit tests (DENG-940, DBE-R35) use both setups.
# test_play.c covers lobbies, matchmaking, leaderboards and saves (DENG-952, DBE-R13..R15).
# Skipped with the module (DE_WITH_BACKEND=OFF).
if(TARGET de_backend)
    de_add_test(NAME backend
        SOURCES test_json.c test_http.c test_db.c test_server.c test_crypto.c test_auth.c
                test_ratelimit.c test_audit.c test_tenancy.c test_content.c test_play.c
                test_dev.c test_client.c test_content_meta.c test_profile.c
                backend_test_client.c backend_test_client.h
                auth_test_support.c auth_test_support.h auth_test_key.h
        LIBS de_backend de_test_support)
    if(TARGET test_backend)
        target_include_directories(test_backend PRIVATE "${DE_ROOT_DIR}/src")
        target_link_libraries(test_backend PRIVATE de_tp_sqlite de_tp_monocypher)
    endif()
endif()
