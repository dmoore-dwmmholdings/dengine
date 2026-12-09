# src/backend/client: module `backend_client` (target de_backend_client), layer host. DENG-1364.
#
# The game-side part of de_backend, split out so it builds on iOS, where the server side
# (module backend, DE_WITH_BACKEND) is off since DENG-938:
#   client.c       de_backend_client_* and de_backend_call_* (include/dengine/de_backend_client.h)
#   json.c         de_backend_json_*, de_backend_jw_* (include/dengine/de_backend.h)
#   game_config.c  de_backend_game_config_parse and the tenant config writer (game.toml [backend])
# and the helpers they share with the server: arena.c (request arena), crypto.c (OS randomness for
# idempotency keys; SHA-256, HMAC, base64url, RS256) and sock_*.c (the OS TCP sockets: the client's
# loopback transport is de__bc_exchange). None of these needs SQLite, Monocypher or the server.
# The sources stay in src/backend/ (the public headers and the internal header too); this module
# only lists them. The module backend links this one, so desktop builds are unchanged.
if(WIN32)
    set(_de_backend_client_os win32)
    set(_de_backend_client_libs de_tp_tomlc17 ws2_32)
else()
    set(_de_backend_client_os posix)
    set(_de_backend_client_libs de_tp_tomlc17)
endif()

de_add_module(
    NAME backend_client
    LAYER host
    SOURCES
        ../arena.c
        ../json.c
        ../crypto.c
        ../game_config.c
        ../client.c
        ../sock_${_de_backend_client_os}.c
        ../backend_internal.h
    DEPS core platform task reflect
    OPTIONAL_OPTION DE_WITH_BACKEND_CLIENT
    LIBS ${_de_backend_client_libs}
)
