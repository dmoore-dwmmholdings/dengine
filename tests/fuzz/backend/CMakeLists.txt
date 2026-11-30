# tests/fuzz/backend: fuzz targets of module `backend` (DENG-939, Disegno DBE-R2). auth_parse
# runs the Apple identity token verifier, the JWKS parser and the Steam reply parser on untrusted
# bytes; ratelimit_parse (DENG-940, DBE-R35) the tenant rate config, X-Forwarded-For and address
# parsers. Each target runs its seed corpus under CTest (label `fuzz`); see cmake/DeTesting.cmake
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
endif()
