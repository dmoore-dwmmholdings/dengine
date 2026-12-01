# tests/perf/session: capacity benchmark of ACTIVE session hosts (DENG-1090, Disegno PFL-R58.AC2
# and PFL-R58.AC3). `bench_session` keeps N 4-seat count21 sessions busy with scripted actions in
# process (loopback transport) and prints actions per second, peak RSS and peak host allocation:
#     build/<preset>/tests/perf/session/bench_session            1000 sessions, 10 s
#     build/<preset>/tests/perf/session/bench_session --sessions 2000 --ms 20000
#     build/<preset>/tests/perf/session/bench_session --quick    what CTest runs (label perf)
# The CTest entry fails only when the host rejects an action or loses a session; the numbers are
# printed, never asserted. The runbook (Windows and Linux commands) is docs/testing/session-host.md.
# Skipped with the backend module (DE_WITH_BACKEND=OFF).
if(NOT DE_BUILD_TESTS OR NOT TARGET de_backend)
    return()
endif()
add_executable(bench_session
    bench_session.c
    "${DE_ROOT_DIR}/tests/unit/session/count21_plugin.c")
target_link_libraries(bench_session PRIVATE de_backend de_build_flags)
set_target_properties(bench_session PROPERTIES FOLDER "dengine/tests")
if(NOT (CMAKE_CROSSCOMPILING AND NOT CMAKE_CROSSCOMPILING_EMULATOR))
    add_test(NAME perf.session COMMAND bench_session --quick)
    set_tests_properties(perf.session PROPERTIES LABELS "perf;bench;session" TIMEOUT 120)
endif()

# bench_session_pool (DENG-1102): the same game through de_session_pool with worker PROCESSES
# (DBE-R16, DBE-R17.AC3): `--workers W`, `--sessions N`, `--pipeline` (de_session_pool_desc).
#     build/<preset>/tests/perf/session/bench_session_pool               200 sessions, 4 workers
#     build/<preset>/tests/perf/session/bench_session_pool --pipeline    pipelined worker calls
# POSIX only: Windows has no worker processes yet. The CTest entry runs --quick in both modes.
if(NOT WIN32)
    add_executable(bench_session_pool
        bench_session_pool.c
        "${DE_ROOT_DIR}/tests/unit/session/count21_plugin.c")
    target_include_directories(bench_session_pool PRIVATE "${DE_ROOT_DIR}/src")
    target_link_libraries(bench_session_pool PRIVATE de_backend de_build_flags)
    set_target_properties(bench_session_pool PROPERTIES FOLDER "dengine/tests")
    if(NOT CMAKE_CROSSCOMPILING)
        add_test(NAME perf.session_pool COMMAND bench_session_pool --quick)
        add_test(NAME perf.session_pool_pipeline COMMAND bench_session_pool --quick --pipeline)
        set_tests_properties(perf.session_pool perf.session_pool_pipeline PROPERTIES
            LABELS "perf;bench;session" TIMEOUT 120)
    endif()
endif()
