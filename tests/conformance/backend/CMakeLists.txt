# The backend conformance suite (src/backend/conformance.c, DENG-958, Disegno DBE-R39) against
# dev mode with two reference tenants, plus the faults it must find. CTest names are
# backend_conformance.<test>. The plug-in part runs the count21 sample game of the session tests
# (DENG-953); crashing_plugin.c is count21 with a crash on one action, for crash_isolation (DENG-1093). Skipped with the module (DE_WITH_BACKEND=OFF).
if(TARGET de_backend)
    de_add_test(NAME backend_conformance
        SOURCES test_backend_conformance.c "${DE_ROOT_DIR}/tests/unit/session/count21_plugin.c"
                crashing_plugin.c
        LIBS de_backend de_test_support
        LABELS unit conformance
        TIMEOUT 600)
    if(TARGET test_backend_conformance)
        target_include_directories(test_backend_conformance PRIVATE "${DE_ROOT_DIR}/src")
    endif()
endif()
