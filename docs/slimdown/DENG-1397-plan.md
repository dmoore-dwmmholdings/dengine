# DENG-1397: engine slim-down and speed-up plan

## Aims and rules

- Find and fix bugs. Each bug gets its own DENG issue and a regression test.
- Make the code smaller with the same behaviour and speed: remove dead code, merge duplicated
  code, generate bulk at build time, and simplify verbose code.
- Make rendering and general processing faster, measured with the repo's own benches.
- Keep every feature, quality level, platform and backend (Metal, Vulkan, D3D12, null). Do not
  upscale or lower a test bar. The public API keeps its behaviour.

## Method

- **Lines:** `git ls-files <dir> | xargs wc -l` on the tracked files of each top-level directory.
  Tests and `third_party/` are counted on their own.
- **Dead code:** a token scan over every tracked source of the engine and of Playfoil. A
  function is removed only when no target, tool, test, example or game refers to it.
- **Duplicates:** a scan for repeated normalised 12-line windows across `src/` and `tools/`.
- **Proof of no change:** a merged or moved function is compiled before and after with the dev
  build flags. The `objdump -d` and `objdump -s` outputs must match, apart from `__LINE__`
  immediates and the `__FILE__` string.
- **Speed:** the CPU benches (`bench_ecs`, `bench_math`, `bench_session`,
  `bench_session_pool` and `bench_image`) and the GPU benches (`bench_table_frame`,
  `bench_vis_resolve` and `bench_table_pacing`). The machine load is high (18-35). Each change
  is therefore measured A/B: the old and new binaries are built from the same objects except the
  changed ones, run interleaved on the same machine with the same settings, and compared with
  best and median over several runs. `sample(1)` profiles pick the hotspots first.
- **Checks per PR:** dev `ctest`, `ctest -L check`, byte-identical goldens, an `ios-sim` build
  for Metal changes, and a `windows-xwin-dev` build for Windows, D3D12, Vulkan or shared shader
  changes.

## Line baseline (origin/main 83f12153)

| Area | Lines |
| :- | -: |
| src | 368,514 |
| include | 23,719 |
| tools | 49,799 |
| shaders | 20,402 |
| examples | 6,892 |
| cmake | 3,052 |
| tests | 346,777 |
| third_party | 1,541,443 |

The engine has little duplication: the scan found about 300 duplicated window-lines in 440k
hand-written lines, and the dead-code scan found 141 lines. Most of the savings come from
merging 2D/3D and platform twins and from generating embedded data at build time.

## Module order

1. physics: the 3D and 2D AABB trees, the broadphases and the sleep code, each written once as a
   shared `.inl`. The 2D/3D checksum pair is left as it is: sharing it saves about 40 lines and
   changes the 2D object code.
2. Dead functions across `src/` and `tools/`.
3. render: one screen-space trace for SSR and SSGI.
4. Build: one `de_embed_file` CMake helper replaces four embed scripts, and the generated
   6,077-line splash header becomes a build step.
5. platform: one OS random source (`de__os_random`) for net, backend and reflect. Hotspot:
   `getentropy` took 49% of the `bench_session` samples.
6. ecs: the world checksum fast path.
7. image: the opaque-alpha check fast path.
8. backend: SHA-256 with the ARMv8 SHA instructions on Apple targets. Hotspot: `sha256_block`
   took 15% of the `bench_session` samples.

The rest are candidates that need more evidence: the net/backend socket twins (about 100
lines), the AppKit/UIKit accessibility twins (about 50 lines), and the PNG decode copy in
`image_decode.c`.

## Perf baseline and results

Each PR body records its A/B numbers. Summary (best of runs, interleaved A/B):

| Bench | Before | After |
| :- | -: | -: |
| `bench_ecs` `de_world_checksum`, 1M entities | 27.1-28.9 ns/entity | 13.2-13.9 ns/entity |
| OS random, 32 bytes per call | 1,165-1,262 ns (`getentropy`) | 193-222 ns (`arc4random_buf`) |
| `de__image_has_alpha`, opaque 4096x4096 | 5.6-6.3 ms | 1.0 ms |
| `bench_image` decode 4096 (median of 3) | 200.8 ms | 191.5 ms |
| `sha256_block`, one 64-byte block | 249-271 ns | 23-58 ns |

All themes together against origin/main 83f12153 (3 interleaved rounds of every CPU bench,
best and median over the rounds):

| Bench | Before (median) | After (median) | Change |
| :- | -: | -: | -: |
| `bench_session` actions/s | 989,673 | 2,404,094 | x2.43 |
| `bench_ecs` `de_world_checksum`, ns/entity | 23.2 | 11.6 | x0.50 |
| `bench_ecs` add+remove, ms | 6.87 | 5.56 | x0.81 |
| `bench_image` decode 4096, ms | 164.0 | 158.1 | x0.96 |
| `bench_math`, `bench_session_pool`, other `bench_ecs` lines | | | within noise |

The ECS `de_query_par_each` medians moved by up to 20% in both directions between rounds while
their best values stayed equal (0.163 against 0.164 ms). The query code is not changed, so this
is load noise in the threaded benches.

## Size result (all themes merged on origin/main)

`git diff --numstat` against origin/main:

| Area | Change |
| :- | -: |
| src (hand-written) | -1,495 |
| tools | -27 |
| cmake and CMakeLists.txt | +54 |
| tests | +17 |
| Generated splash header, now a build step | -6,077 |

The hand-written engine is about 0.4% smaller. A 100x reduction is not possible without
removing features: the scans found no large dead or duplicated areas.
