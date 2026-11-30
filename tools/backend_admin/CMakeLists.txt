# tools/backend_admin: the `de-backend-admin` CLI (DENG-949, Disegno DBE-R11). The commands are in
# src/backend/admin_cli.c (de_backend_admin_run), so tests run them in-process; main.c gives the
# file, console and HTTP I/O. Built only when the backend is (DE_WITH_BACKEND).
if(TARGET de_backend)
    add_executable(de-backend-admin main.c)
    target_link_libraries(de-backend-admin PRIVATE de_backend de_build_flags)
    set_target_properties(de-backend-admin PROPERTIES FOLDER "dengine/tools")
endif()
