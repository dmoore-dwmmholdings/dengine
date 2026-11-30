# src/backend: module `backend` (target de_backend), layer host. Disegno DBE-R1 (DENG-938).
#
# The game-agnostic backend service core: http.c parses request heads, server.c is the
# single-threaded poll server (routing, limits, timeouts, logs), json.c the strict JSON parser and
# writer, db.c SQLite storage with forward migrations, arena.c the request arena, and
# sock_posix.c / sock_win32.c the OS TCP sockets. Public header: include/dengine/de_backend.h.
#
# Authentication (DENG-939, DBE-R2): auth.c verifies Apple, Steam and device credentials, keeps
# accounts and linked credentials, and issues access and refresh tokens; crypto.c holds SHA-256,
# HMAC, base64url and RS256 verification. Device keys use Monocypher (de_tp_monocypher).
if(WIN32)
    set(_de_backend_os win32)
    set(_de_backend_libs de_tp_sqlite de_tp_monocypher ws2_32)
else()
    set(_de_backend_os posix)
    set(_de_backend_libs de_tp_sqlite de_tp_monocypher)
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
        crypto.c
        auth.c
        sock_${_de_backend_os}.c
    DEPS core platform
    OPTIONAL_OPTION DE_WITH_BACKEND
    LIBS ${_de_backend_libs}
)
