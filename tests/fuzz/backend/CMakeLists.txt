# tests/fuzz/backend: fuzz targets of module `backend` (DENG-939, Disegno DBE-R2). auth_parse
# runs the Apple identity token verifier, the JWKS parser and the Steam reply parser on untrusted
# bytes; ratelimit_parse (DENG-940, DBE-R35) the tenant rate config, X-Forwarded-For and address
# parsers. DENG-941 (DBE-R34.AC1) adds http_head (request head parser and percent decoder), json
# (JSON parser and writer round trip) and server_request (whole requests through routing, auth,
# rate limits and handlers over an in-process connection). DENG-992 (DBE-R38) adds backup_parse
# (backup config, key and encrypted backup stream). DENG-942 (DBE-R16.AC1) adds session_messages
# (client messages into the session host, with the count21 sample plug-in). DENG-953 (DBE-R19,
# DBE-R20) adds session_log (input logs into de_session_replay, with count21). DENG-1089 (DBE-R16)
# adds session_service_config (the `de-session-host` config file parser). DENG-1103 (DBE-R17) adds
# session_worker_log (the LOG frame a worker process sends to the pool). DENG-1088 (DBE-R16) adds
# session_lan_parse (the DNS-SD TXT record, the LAN advert, the ticket request and the browse list;
# DENG-1112 adds the ticket connection messages of host authentication). Each target runs its seed corpus under CTest (label `fuzz`); see cmake/DeTesting.cmake
# for real fuzzing with libFuzzer. Skipped with the module (DE_WITH_BACKEND=OFF).
if(TARGET de_backend)
    de_add_fuzz_target(NAME auth_parse SOURCES fuzz_auth_parse.c LIBS de_backend de_core de_platform
                       CORPUS corpus/auth_parse)
    if(TARGET fuzz_auth_parse)
        target_include_directories(fuzz_auth_parse PRIVATE "${DE_ROOT_DIR}/src")
    endif()
    de_add_fuzz_target(NAME ratelimit_parse SOURCES fuzz_ratelimit_parse.c
                       LIBS de_backend de_core de_platform CORPUS corpus/ratelimit_parse)
    if(TARGET fuzz_ratelimit_parse)
        target_include_directories(fuzz_ratelimit_parse PRIVATE "${DE_ROOT_DIR}/src")
    endif()
    foreach(t http_head json server_request backup_parse session_service_config
                session_worker_log)
        de_add_fuzz_target(NAME ${t} SOURCES fuzz_${t}.c LIBS de_backend de_core de_platform
                           CORPUS corpus/${t})
        if(TARGET fuzz_${t})
            target_include_directories(fuzz_${t} PRIVATE "${DE_ROOT_DIR}/src")
        endif()
    endforeach()
    de_add_fuzz_target(NAME session_messages
                       SOURCES fuzz_session_messages.c
                               "${DE_ROOT_DIR}/tests/unit/session/count21_plugin.c"
                       LIBS de_backend de_core de_platform CORPUS corpus/session_messages)
    de_add_fuzz_target(NAME session_log
                       SOURCES fuzz_session_log.c
                               "${DE_ROOT_DIR}/tests/unit/session/count21_plugin.c"
                       LIBS de_backend de_core de_platform CORPUS corpus/session_log)
    de_add_fuzz_target(NAME session_lan_parse
                       SOURCES fuzz_session_lan_parse.c
                       LIBS de_backend de_core de_platform CORPUS corpus/session_lan_parse)
    if(TARGET fuzz_session_lan_parse)
        target_include_directories(fuzz_session_lan_parse PRIVATE "${DE_ROOT_DIR}/src")
    endif()
endif()
