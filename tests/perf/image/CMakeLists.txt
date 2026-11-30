# tests/perf/image: runtime image decode and upload benchmark (DENG-936, toward PFL-R87.AC1).
#     build/<preset>/tests/perf/image/bench_image            4096 x 4096, best of 3
#     build/<preset>/tests/perf/image/bench_image --quick    what CTest runs (label perf)
# `perf.image` checks results only. `bench.image` (label bench) times the 4096 x 4096 PNG decode
# and null-GPU upload against a 300 ms host budget; it is registered only with DE_IMAGE_BENCH=ON,
# so the default ctest run never includes it. The AC1 figure itself is an A14 device number.
if(NOT DE_BUILD_TESTS)
    return()
endif()
option(DE_IMAGE_BENCH "Register the bench.image CTest entry (4096x4096 decode + upload)" OFF)
add_executable(bench_image bench_image.c)
target_link_libraries(bench_image PRIVATE de_image de_platform de_tp_stb de_build_flags)
if(DE_HAS_GPU)
    target_link_libraries(bench_image PRIVATE de_gpu)
endif()
set_target_properties(bench_image PROPERTIES FOLDER "dengine/tests")
if(NOT (CMAKE_CROSSCOMPILING AND NOT CMAKE_CROSSCOMPILING_EMULATOR))
    add_test(NAME perf.image COMMAND bench_image --quick)
    set_tests_properties(perf.image PROPERTIES LABELS "perf;image" TIMEOUT 120)
    if(DE_IMAGE_BENCH)
        add_test(NAME bench.image COMMAND bench_image --size 4096 --runs 3 --budget-ms 300)
        set_tests_properties(bench.image PROPERTIES LABELS "bench;image" TIMEOUT 300)
    endif()
endif()
