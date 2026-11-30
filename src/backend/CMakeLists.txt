# src/backend: module `backend` (target de_backend), layer host. Disegno DBE-R1 (DENG-938).
#
# The game-agnostic backend service core: http.c parses request heads, server.c is the
# single-threaded poll server (routing, limits, timeouts, logs), json.c the strict JSON parser and
# writer, db.c SQLite storage with forward migrations, arena.c the request arena, and
# sock_posix.c / sock_win32.c the OS TCP sockets. Public header: include/dengine/de_backend.h.
if(WIN32)
    set(_de_backend_os win32)
    set(_de_backend_libs de_tp_sqlite ws2_32)
else()
    set(_de_backend_os posix)
    set(_de_backend_libs de_tp_sqlite)
endif()

de_add_module(
    NAME backend
    LAYER host
    SOURCES
        backend_internal.h
        arena.c
        json.c
        http.c
        db.c
        server.c
        sock_${_de_backend_os}.c
    DEPS core platform
    OPTIONAL_OPTION DE_WITH_BACKEND
    LIBS ${_de_backend_libs}
)
