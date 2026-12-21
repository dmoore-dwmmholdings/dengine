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
# The Apple JWKS and Steam Web API fetches run on auth worker threads (de_thread, at most 4);
# a request that needs one is parked by server.c and run again when the fetch ends (DENG-1005).
#
# Hook isolation (DENG-1043, DENG-1030): hook_worker.c runs each content hook call in a forked,
# sandboxed worker process (POSIX: fork; Windows: a low-integrity process in a Job Object,
# DENG-1157), hook_wire.c holds the worker protocol both share, and hook_lane.c gives each tenant its own lane thread that
# runs that tenant's calls one at a time (DBE-R12.AC1, DBE-R25). Content requests wait for their
# call parked (DENG-1005).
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
# matches.c (DENG-1094, DBE-R48) keeps match history from the session pool results.
#
# Session-host routes (DENG-1035): session_host_api.c serves score submit and join-ticket redeem to a
# session host in another process, over the service token that auth.c mints and checks.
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
#
# Secrets (DENG-1074, DENG-1054, DBE-R31): secrets.c reads secret files (POSIX mode bits, Windows
# owner and DACL) and the OS secret store: Keychain (Security framework) on macOS, Credential
# Manager (advapi32) on Windows, and libsecret-1 on Linux when pkg-config finds it at configure
# time. Without libsecret, de_backend_secret_store_read returns DE_ERR_UNSUPPORTED.
#
# Session host (DENG-942, DBE-R16, DBE-R17): session_plugin.c loads and checks game plug-ins (the
# versioned C ABI in include/dengine/de_session.h), session_host.c is the generic headless
# authoritative host (seats, join tickets, view broadcast, reconnects) used online, as a LAN host
# and in tests, session_log.c is the input log file sink and replay (DENG-953), and
# session_loopback.c is its in-process transport. It reuses crypto.c's SHA-256
# and CSPRNG, which is why it lives in this module.
#
# Online mode (DENG-1087, DBE-R16): session_pool.c runs the online hosts as a per-tenant pool
# behind de_backend (include/dengine/de_session_pool.h): it is the lobbies' assign_host hook,
# redeems de_backend join tickets at JOIN, and sends each report back as leaderboard scores, a
# lobby close and an on_result callback. Its workers run in sandboxed child processes (DENG-1099,
# DBE-R17.AC3): session_worker.c forks each worker and talks to it over a socket pair, so a crashing
# plug-in ends only its worker, whose sessions the pool reports as aborted before restarting it.
# On Windows (DENG-1101) the worker is the host executable started again (CreateProcessW, its
# de_session_pool_worker_main() hook) over a named pipe, inside a kill-on-close job object.
#
# Network transport (DENG-1086, DBE-R16): session_udp.c carries session messages over de_net's
# encrypted UDP connection layer and reliable-ordered channel (include/dengine/de_session_net.h),
# for LAN and online clients. It needs the net module (OPTIONAL_DEPS net, `#if DE_HAS_NET`);
# without it the create functions return DE_ERR_UNSUPPORTED.
#
# LAN discovery (DENG-1088, DBE-R16): session_lan.c (the host; the browser and join are in
# session_lan_client.c, module session_client) advertises a LAN session host over DNS-SD
# (de_mdns.h, platform module), browses for hosts, and hands a joining device its join ticket and
# connect token over a direct encrypted connection, in the DENG-1097 ticket reply format, so
# de_session_udp_client_create_from_ticket() joins (include/dengine/de_session_lan.h). The TXT
# advert carries no secret. The host and the join need the net module; the codecs do not.
#
# Session host service (DENG-1089, DBE-R16): session_service.c reads the `de-session-host` config
# file and composes the backend (auth, tenancy, lobbies, leaderboards), the plug-ins, the pool and
# one UDP socket into one headless process (include/dengine/de_session_service.h), run by
# service.c's loop. It adds only GET /v1/_session_health. tools/session_host is the executable.
# The game-side client, JSON parser and game.toml reader are the module backend_client (target
# de_backend_client, DENG-1364), built from client/. It builds on every platform, iOS included
# (DE_WITH_BACKEND_CLIENT); this module, the server side, stays off on iOS (DE_WITH_BACKEND).
# The joining side of sessions (LAN codecs, browser and join; the UDP session client) is the module
# session_client (target de_session_client, DENG-1439), built from session_client/, also on iOS.
add_subdirectory(client)
add_subdirectory(session_client)

set(_de_backend_secret_defs "")
if(WIN32)
    set(_de_backend_os win32)
    set(_de_backend_libs de_tp_sqlite de_tp_monocypher de_tp_tomlc17 ws2_32 advapi32)
else()
    set(_de_backend_os posix)
    set(_de_backend_libs de_tp_sqlite de_tp_monocypher de_tp_tomlc17)
    if(APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
        list(APPEND _de_backend_libs "-framework Security" "-framework CoreFoundation")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        find_package(PkgConfig QUIET)
        if(PKG_CONFIG_FOUND)
            pkg_check_modules(DE_LIBSECRET QUIET IMPORTED_TARGET GLOBAL libsecret-1)
        endif()
        if(DE_LIBSECRET_FOUND)
            list(APPEND _de_backend_libs PkgConfig::DE_LIBSECRET)
            set(_de_backend_secret_defs DE_BACKEND_HAVE_LIBSECRET=1)
            message(STATUS "de_backend: OS secret store uses libsecret-1 ${DE_LIBSECRET_VERSION}")
        else()
            message(STATUS "de_backend: libsecret-1 not found; the OS secret store is unsupported")
        endif()
    endif()
endif()

de_add_module(
    NAME backend
    LAYER host
    SOURCES
        backend_internal.h
        http.c
        db.c
        server.c
        api.c
        auth.c
        ratelimit.c
        tenancy.c
        auditlog.c
        admin.c
        content.c
        hook_worker.c
        hook_lane.c
        hook_wire.c
        play_common.h
        lobby.c
        leaderboard.c
        session_host_api.c
        saves.c
        matches.c
        profile.c
        admin_cli.c
        dev.c
        secrets.c
        conformance.c
        conformance_sandbox.c
        conformance_crash.c
        backup.c
        service.c
        session_plugin.c
        session_host.c
        session_log.c
        session_loopback.c
        session_pool.c
        session_service.c
        session_worker.c
        session_udp.c
        session_lan.c
        session_lan_internal.h
    DEPS core platform task reflect backend_client session_client
    OPTIONAL_DEPS net
    OPTIONAL_OPTION DE_WITH_BACKEND
    LIBS ${_de_backend_libs}
)

if(TARGET de_backend AND _de_backend_secret_defs)
    target_compile_definitions(de_backend PRIVATE ${_de_backend_secret_defs})
endif()
