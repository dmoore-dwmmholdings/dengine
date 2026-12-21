# tests/perf/backend: prepared-statement cache benchmark of the backend SQLite layer (DENG-1427).
# `bench_backend_db` runs a request-shaped mix of statements (tenant-scoped read, keyed read,
# insert, update, count; prepare, bind, step, finalize each) against a WAL database in a temporary
# directory, with the statement cache off and then on, and prints microseconds per request:
#     build/<preset>/tests/perf/backend/bench_backend_db            20000 requests per mode
#     build/<preset>/tests/perf/backend/bench_backend_db --requests 100000
#     build/<preset>/tests/perf/backend/bench_backend_db --quick    what CTest runs (label perf)
# The CTest entry fails only when a statement fails or the two modes read different results; the
# numbers are printed, never asserted. Skipped with the backend module (DE_WITH_BACKEND=OFF).
if(NOT DE_BUILD_TESTS OR NOT TARGET de_backend)
    return()
endif()
add_executable(bench_backend_db bench_backend_db.c)
target_include_directories(bench_backend_db PRIVATE "${DE_ROOT_DIR}/src")
target_link_libraries(bench_backend_db PRIVATE de_backend de_build_flags)
set_target_properties(bench_backend_db PROPERTIES FOLDER "dengine/tests")
if(NOT (CMAKE_CROSSCOMPILING AND NOT CMAKE_CROSSCOMPILING_EMULATOR))
    add_test(NAME perf.backend_db COMMAND bench_backend_db --quick)
    set_tests_properties(perf.backend_db PROPERTIES LABELS "perf;bench;backend" TIMEOUT 120)
endif()
