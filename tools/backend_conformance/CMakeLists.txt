# tools/backend_conformance: the `de-backend-conformance` CLI (DENG-958, Disegno DBE-R39). The
# checks are in src/backend/conformance.c, so tests run them in-process; main.c reads the options
# and files and prints one line per check. Built only when the backend is (DE_WITH_BACKEND).
if(TARGET de_backend)
    add_executable(de-backend-conformance main.c)
    target_link_libraries(de-backend-conformance PRIVATE de_backend de_build_flags)
    set_target_properties(de-backend-conformance PROPERTIES FOLDER "dengine/tools")
endif()
