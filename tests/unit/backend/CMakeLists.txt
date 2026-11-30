# Unit tests of the backend service core (src/backend/, DENG-938, Disegno DBE-R1). One executable,
# so CTest names are backend.<test>. The HTTP and server tests use the internal header
# src/backend/backend_internal.h; the server tests talk to a loopback socket from the same thread.
# Skipped with the module (DE_WITH_BACKEND=OFF).
if(TARGET de_backend)
    de_add_test(NAME backend
        SOURCES test_json.c test_http.c test_db.c test_server.c backend_test_client.c backend_test_client.h
        LIBS de_backend de_test_support)
    if(TARGET test_backend)
        target_include_directories(test_backend PRIVATE "${DE_ROOT_DIR}/src")
        target_link_libraries(test_backend PRIVATE de_tp_sqlite)
    endif()
endif()
