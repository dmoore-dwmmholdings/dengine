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
#
# Profiles (DENG-950, DBE-R3): profile.c keeps one profile per account and tenant (display name,
# avatar item, reflected extra fields), created at the first sign-in to the tenant.
#
# Client library (DENG-954, DBE-R22..R26): game_config.c reads the game.toml [backend] block and
# writes the tenant config, dev.c runs the whole backend in one loopback process with the "dev"
# sign-in provider, and client.c is the game-side C API (include/dengine/de_backend_client.h).
# game.toml is read through core's tomlc17 entry point (core/de_toml_internal.h), so the module
# links de_tp_tomlc17.
#
# Admin tools (DENG-957, DBE-R36, R37): auditlog.c keeps the append-only, hash-chained audit log
# (verify, 2-year prune behind an anchor); admin.c gates /v1/_admin to the allowed networks, asks
# every write for a reason and audits it, and serves the audit routes and the admin web view.
#
# Conformance (DENG-958, DBE-R39): conformance.c checks a deployment's API (auth, scope, errors,
# limits, pagination, idempotency, cross-tenant isolation) and a content type's hooks; the plug-in
# part waits for the plug-in ABI (DENG-953). tools/backend_conformance is its CLI.
#
# Backups (DENG-992, DBE-R38): backup.c takes encrypted online backups of the database (blobs and
# audit log included), keeps them per the retention policy, and restores a whole backup or one
# tenant for staging; `de-backend-admin backup` is its CLI.
#
# Service hosting (DENG-995, DBE-R46): service.c runs a process as a Windows service with
# restart-on-failure recovery (or under systemd on Linux), and server.c's /v1/_health reports
# whether the database can be read. tools/backend_service is the reference host and runbook.
if(WIN32)
    set(_de_backend_os win32)
    set(_de_backend_libs de_tp_sqlite de_tp_monocypher de_tp_tomlc17 ws2_32 advapi32)
else()
    set(_de_backend_os posix)
    set(_de_backend_libs de_tp_sqlite de_tp_monocypher de_tp_tomlc17)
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
        api.c
        crypto.c
        auth.c
        ratelimit.c
        tenancy.c
        auditlog.c
        admin.c
        content.c
        play_common.h
        lobby.c
        leaderboard.c
        saves.c
        profile.c
        admin_cli.c
        game_config.c
        dev.c
        client.c
        secrets.c
        conformance.c
        backup.c
        service.c
        sock_${_de_backend_os}.c
    DEPS core platform task reflect
    OPTIONAL_OPTION DE_WITH_BACKEND
    LIBS ${_de_backend_libs}
)

