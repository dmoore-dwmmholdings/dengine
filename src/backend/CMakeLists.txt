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
#
# Rate limits (DENG-940, DBE-R35): ratelimit.c keeps token buckets per IP, account and tenant
# for each route class and refuses with 429 before the auth hook or the body run.
#
# Content (DENG-951, DBE-R5, R6, R8, R9): content.c keeps immutable item versions, listing
# states with publish and validation hooks, ratings, reports, the moderation queue, takedowns,
# tenant bans and the moderation audit log.
#
# Play services (DENG-952, DBE-R13, R14, R15): lobby.c keeps lobbies, invites, join codes,
# matchmaking and join tickets; leaderboard.c keeps periodic boards; saves.c keeps cloud save slots
# with compare-and-set versions. play_common.h holds their shared query helpers.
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
        ratelimit.c
        tenancy.c
        content.c
        play_common.h
        lobby.c
        leaderboard.c
        saves.c
        admin_cli.c
        sock_${_de_backend_os}.c
    DEPS core platform
    OPTIONAL_OPTION DE_WITH_BACKEND
    LIBS ${_de_backend_libs}
)
