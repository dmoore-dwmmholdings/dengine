# Building DEngine

DEngine builds with CMake presets. Each preset is a platform, a compiler and one of the four
build types from SPEC §3.2. The presets are in `CMakePresets.json` and the toolchain files are in
`cmake/toolchains/`.

## Quick start

```sh
cmake --preset dev            # configure (dev = macos-dev on the macOS build host)
cmake --build --preset dev    # build
ctest --preset dev            # run every test
```

Use the same preset name for the configure, build and test steps. Each preset builds into
`build/<preset>/`.

Run the repository checks before you ask for a review:

```sh
ctest --preset dev -L check
```

| CTest entry | What it checks |
|---|---|
| `header_check` | Builds the target `de_header_check`: every `include/dengine/*.h` compiles on its own as C11 and as C++17. It is also part of the default build. |
| `layering_check` | `tools/check_layers/check_layers.py`: every `#include` in `src/`, `tools/cook/lib/` and `include/dengine/` follows the module layers in `tools/check_layers/layers.toml` (SPEC §4.1). It writes the module graph to `build/<preset>/tools/check_layers/layers.dot`. |
| `layering_selftest` | The layering checker on its own fixture trees. |
| `vendor_selftest` | `tools/vendor/vendor.py` on a local fake archive: fetch, excludes, patches and verify. No network. It needs `git` on `PATH` (`git apply` applies the patches). |
| `deterministic_asm_check` | Builds the deterministic targets, then disassembles every object of a `DETERMINISTIC` module and every file passed to `de_mark_deterministic_sources()`, and fails on an FMA or approximate-reciprocal instruction (SPEC §5.7). It needs `llvm-objdump` or `objdump` at configure time; without one it is reported as skipped. It runs serially, because it drives the build. |
| `check_determinism_src` | `tools/check_determinism_src.py` over the deterministic code listed in `tools/determinism_modules.toml`: no `<math.h>` or libm calls (use `de_dmath`), no approximate-reciprocal intrinsics, no fast-math pragmas or flags, no fast `de_v3_*`-style math, no hash-map iteration, no `rand()` (SPEC §5.7). It also checks `compile_commands.json` (every translation unit of those modules is compiled with `-ffp-contract=off`, `/clang:-ffp-contract=off` or `/fp:precise`) and that the table equals the `DETERMINISTIC` modules and `de_mark_deterministic_sources()` files of the build. A new deterministic module or file needs an entry in the table. |
| `check_determinism_src_selftest` | The source checker on planted violations in a temporary tree. |
| `check_det_registered` | `tools/check_det_registered.py`: every de_test case (`TEST`, `TEST_F`, and registration macros such as `DE_PHYS_DET_REGISTER`) of a `tests/determinism/` source that the build compiles has a CTest entry in its directory whose `--filter=` selects it, and every such entry selects a case. A case left out of `de_det_add_tests()` would never run. It reads `compile_commands.json` (and evaluates `#if` blocks with the file's `-D` definitions) and the `CTestTestfile.cmake` files, so it needs no build. |
| `check_det_registered_selftest` | The registration checker on planted trees: a left-out entry, a stale entry, `#if` blocks, macro expansion. |

CI runs the same entries (`docs/ci.md`).

Some useful variations:

```sh
ctest --preset dev -L unit                      # unit tests only
ctest --preset dev -L check                     # the repository checks (see below)
ctest --preset dev -R <regex>                   # tests whose name matches
cmake --build --preset dev --target de_core     # one target
cmake --preset dev -DDE_SANITIZE=address        # a preset plus one extra cache variable
cmake --list-presets=all                        # the presets this host can use
```

### Parallel runs and shared resources

`ctest -j` runs most tests at the same time. Some tests share a resource, so CTest keeps them apart:

- Metal goldens (`golden.metal.*`) hold the resource lock `de_golden_metal_gpu`. Only one runs at
  a time; other tests still run beside it. With `MTL_SHADER_VALIDATION=1` and several Metal
  goldens on the GPU at once, frames could lose their CSM shadows and fail FLIP (DENG-906).
- Strict timing checks are in separate tests with the label `bench` that run only in `Release`
  and `Shipping` (`ctest -C Release -L bench` on an idle host). The default tests use a loaded
  budget. Examples: `ui_style_strict` (DENG-903) and `audio_streaming_strict`, the 8x streaming
  pace (DENG-906) plus zero-underrun 1x playback (DENG-910; the default allows 1% underrun
  blocks), and `text_shape_cache_strict` (DENG-910). `render_taa` drains the GPU each frame
  in its steady-allocation loop, because the command-list pool grows while a loaded host retires
  frames late.

## Prerequisites

Every host needs:

- **CMake 3.28 or newer.**
- **Ninja.** Every preset uses the Ninja generator.
- **Python 3.10 or newer.** Configure stops without it: the repository checks in `tools/`
  (`check_layers`, `vendor`) are CTest entries and need it (`find_package(Python3 3.10
  REQUIRED)`). Python 3.11 or newer is better: the tools then read TOML with `tomllib` instead of
  their own minimal reader. CI uses 3.11.
- **Vulkan SDK** (optional). On macOS it enables the Vulkan backend through MoltenVK, for tests
  only. On Linux it is needed for the Vulkan backend.

The other requirements depend on the host:

| Host | You need | Notes |
|---|---|---|
| macOS 14+ (arm64) | Xcode or the Xcode Command Line Tools (`xcode-select --install`); `brew install cmake ninja` | Apple Clang is the compiler. Intel Macs are not supported (DENG-2 Q3). |
| macOS, for the Windows cross build | `brew install llvm lld`, and `xwin` (`cargo install xwin --locked`) | Apple's toolchain has no `clang-cl` or `lld-link`. Homebrew `llvm` gives `clang-cl`, `llvm-lib`, `llvm-rc` and `llvm-mt`. Homebrew `lld` gives `lld-link`. See [Windows from macOS or Linux (xwin)](#windows-from-macos-or-linux-xwin). |
| Linux x86-64 (glibc 2.31+) | `clang`, `lld`, `cmake`, `ninja-build`; `gcc`/`g++` for the GCC presets | Clang is the primary compiler. GCC must also build cleanly (SPEC §3.2). |
| Linux, for the Windows cross build | `clang`, `lld`, `llvm` (for `clang-cl`, `lld-link`, `llvm-lib`, `llvm-rc`, `llvm-mt`), and `xwin` | The toolchain also looks in `/usr/lib/llvm-*/bin`. |
| Windows 10/11 x64 | Visual Studio 2022 (or the Build Tools) with the "Desktop development with C++" workload, its "C++ Clang tools for Windows" component, and the Windows SDK; CMake; Ninja | Run CMake from an **x64 Native Tools / Developer prompt**, because Ninja needs the MSVC environment. |

## Presets

The configure, build and test presets have the same names. A preset is shown only on the host
that can use it (a `condition` on the host system), so `cmake --list-presets` on macOS shows the
`macos-*`, `windows-xwin-*` and `dev` presets.

| Family | Presets | Host | Toolchain | Notes |
|---|---|---|---|---|
| macOS | `macos-debug`, `macos-dev`, `macos-release`, `macos-shipping` | macOS | `macos-arm64.cmake` | Apple Clang, arm64, deployment target 14.0 |
| Linux Clang | `linux-clang-debug`, `linux-clang-dev`, `linux-clang-release`, `linux-clang-shipping` | Linux | `linux-x64-clang.cmake` | primary Linux compiler |
| Linux GCC | `linux-gcc-debug`, `linux-gcc-dev`, `linux-gcc-release` | Linux | `linux-x64-gcc.cmake` | portability check |
| Linux headless | `linux-headless-dev`, `linux-headless-release` | Linux | `linux-x64-clang.cmake` | `DE_HEADLESS=ON` (server) |
| Windows clang-cl | `windows-clang-cl-debug`, `windows-clang-cl-dev`, `windows-clang-cl-release`, `windows-clang-cl-shipping` | Windows | none (`clang-cl` from the VS prompt) | primary Windows compiler |
| Windows MSVC | `windows-msvc-debug`, `windows-msvc-release` | Windows | none (`cl` from the VS prompt) | portability check |
| Windows headless | `windows-headless-release` | Windows | none (`clang-cl`) | `DE_HEADLESS=ON` (server) |
| Windows cross | `windows-xwin-debug`, `windows-xwin-dev`, `windows-xwin-shipping` | macOS, Linux | `windows-clang-cl-xwin.cmake` | build only: no test presets, the output is a Windows binary |
| Linux cross | `linux-sysroot-debug`, `linux-sysroot-dev`, `linux-sysroot-shipping` (x86_64); `linux-sysroot-arm64-debug`, `linux-sysroot-arm64-dev`, `linux-sysroot-arm64-shipping` (aarch64) | macOS, Windows | `linux-sysroot.cmake` | build only: needs `DE_LINUX_SYSROOT` ([Linux from a sysroot](#linux-from-a-sysroot)); the output is a Linux binary |
| iOS / iPadOS | `ios-sim-debug`, `ios-sim-dev`, `ios-device-debug`, `ios-device-release` | macOS | `ios-simulator-arm64.cmake`, `ios-arm64.cmake` | build only: no tests or tools; see [iOS and iPadOS](#ios-and-ipados) |
| Host alias | `dev` | macOS | `macos-arm64.cmake` | same settings as `macos-dev`, built in `build/dev/` |

`dev` is the host-native Dev preset of the agent build host, which is macOS. On Linux, use
`linux-clang-dev`. On Windows, use `windows-clang-cl-dev`.

### What each build type sets

| Setting | Debug | Dev | Release | Shipping |
|---|---|---|---|---|
| `CMAKE_BUILD_TYPE` | `Debug` | `Dev` | `Release` | `Shipping` |
| Optimized | no | yes | yes | yes |
| Defines (`de_config`) | `DE_DEBUG=1` | `DE_DEV=1`, `DE_PROFILE=1` | `DE_PROFILE=1` (if `DE_ENABLE_PROFILE`) | `DE_SHIPPING=1` |
| `DE_BUILD_EXAMPLES` | `ON` | `ON` | `ON` | `OFF` |
| `DE_BUILD_SHARED` | default (`OFF`) | default (`OFF`) | default (`OFF`) | forced `OFF`: Shipping is a static link (SPEC §3.2) |
| `DE_BUILD_TESTS` | `ON` | `ON` | `ON` | `ON` |

`cmake/DeBuildTypes.cmake` defines the four build types. `cmake/DeOptions.cmake` defines the
options. Every preset uses Ninja, sets `DE_BUILD_TESTS=ON`, and builds into `build/<preset>/`.
The warnings are always `-Wall -Wextra -Wpedantic -Wvla -Werror` (Clang, GCC) or `/W4 /WX`
(MSVC, clang-cl), from `cmake/DeCompiler.cmake`.

Debug information with MSVC and clang-cl: Debug and Dev use `/Zi` (one `.pdb` per target that
every compile writes into). When a compiler launcher is set (`CMAKE_C_COMPILER_LAUNCHER` or
`CMAKE_CXX_COMPILER_LAUNCHER`, as a cache variable or an environment variable), they use `/Z7`
instead: the debug info goes into each `.obj`, so a compiler cache such as sccache can cache the
compile. The linker writes the `.pdb` in both cases. To choose yourself, pass
`-DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=<value>` (`cmake/DeBuildTypes.cmake`).

### Adding a preset

`CMakePresets.json` is grouped by family: first the hidden bases, then one block per family in
the order of the table above, then `dev`. Add a new family as a new block at the end. Do not
reorder the existing presets. A new preset inherits one OS base (`os-*`), any feature bases
(`headless`), and one build-type base (`cfg-*`), in that order. Its build and test presets
inherit the matching `host-*` base, which repeats the host condition.

## Headless server build

The headless presets set `DE_HEADLESS=ON`. The build then has no renderer, GPU, audio or UI
module (SPEC §4.2): the targets `de_render`, `de_gpu`, `de_gpu_*`, `de_audio` and `de_ui` do not
exist, and C code sees `DE_HEADLESS=1` and no `DE_HAS_RENDER`, `DE_HAS_GPU*`, `DE_HAS_AUDIO` or
`DE_HAS_UI`.

```sh
cmake --preset linux-headless-dev
cmake --build --preset linux-headless-dev
ctest --preset linux-headless-dev
```

On another host, add `-DDE_HEADLESS=ON` to any preset, for example
`cmake --preset macos-dev -B build/macos-headless -DDE_HEADLESS=ON`.

## Cross-compiling

### Windows from macOS or Linux (xwin)

The `windows-xwin-*` presets build the Windows x86-64 code paths (D3D12, Win32, WASAPI) with
`clang-cl`, `lld-link`, `llvm-lib`, `llvm-rc` and `llvm-mt`. The headers and import libraries of
the Windows SDK and the MSVC CRT come from [xwin](https://github.com/Jake-Shadle/xwin).

The Windows SDK and the CRT are licensed by Microsoft. **You** download them and accept the
license. The repository never contains them, and the build never downloads them (CONVENTIONS §6).

1. Install the LLVM tools (see [Prerequisites](#prerequisites)). On macOS:
   `brew install llvm lld`.
2. Install xwin, then download and unpack the SDK and the CRT. The `--accept-license` flag means
   you accept Microsoft's license:

   ```sh
   cargo install xwin --locked
   xwin --accept-license splat --output ~/.xwin
   ```

   Add `--include-debug-libs` if you want the debug CRT (`msvcrtd.lib`) for
   `windows-xwin-debug`. Without it, the toolchain links the release CRT in every config.
3. If the output is not in `~/.xwin`, set `DE_XWIN_DIR`:

   ```sh
   export DE_XWIN_DIR=/path/to/xwin-output
   ```

4. Configure and build:

   ```sh
   cmake --preset windows-xwin-dev
   cmake --build --preset windows-xwin-dev
   file build/windows-xwin-dev/<target>.exe     # PE32+ executable ... x86-64
   ```

For a Shipping binary (static link, no dev tooling), use `windows-xwin-shipping` in the same way.
The Linux cross family has `linux-sysroot-shipping` and `linux-sysroot-arm64-shipping`. A client
such as DIDE calls `cmake --preset <name>` and `cmake --build --preset <name>` with these names.
The Linux presets need `DE_LINUX_SYSROOT`.

The test executables are Windows programs, so there is no `ctest` preset for this family. Run
them on Windows or in CI.

Settings of `cmake/toolchains/windows-clang-cl-xwin.cmake`:

| Variable | Default | Meaning |
|---|---|---|
| `DE_XWIN_DIR` (environment or `-D`) | `~/.xwin` | The xwin output directory. Both the default `splat` layout and the `--use-winsysroot-style` layout work. |
| `DE_LLVM_DIR` (environment or `-D`) | search `PATH`, Homebrew `llvm`/`lld`, `/usr/lib/llvm-*` | An LLVM install whose `bin/` has `clang-cl`. |

If the SDK or a tool is missing, configure stops with a message that names the missing piece and
this section.

### Linux from a sysroot

The toolchain restricts pkg-config searches to the sysroot and clears host
`PKG_CONFIG_PATH` entries and pkg-config's automatic host `CMAKE_PREFIX_PATH` lookup.
On Windows it also disables automatic package-prefix rewriting: Linux `.pc` files
keep their declared prefixes before pkg-config applies the target sysroot.
Target `.pc` files belong under the sysroot's normal
`usr/lib/<triple>/pkgconfig`, `usr/lib/pkgconfig`, `usr/lib64/pkgconfig`, or
`usr/share/pkgconfig` directories (the corresponding `lib` and `usr/local` directories
are included too).

`cmake/toolchains/linux-sysroot.cmake` cross-compiles to Linux x86-64 or aarch64 with `clang
--target=<arch>-linux-gnu` and `lld`, against a Linux sysroot (SPEC §3.2: Windows host to
Linux). The sysroot must have glibc 2.31 or newer and the development packages the build needs
(for example a Debian 11 or Ubuntu 20.04 root made with `debootstrap`, or the Steam Runtime SDK).

On a macOS host, `tools/sysroot/fetch_linux_sysroot.py` builds such a sysroot with no root and no
Docker. It downloads the Debian 12 (bookworm, glibc 2.36) `libc6`, `libc6-dev`, `linux-libc-dev`,
`libgcc`, `libstdc++` and `libcrypt` packages from `snapshot.debian.org` (the only host it uses),
checks each `.deb` against the sha256 in `tools/sysroot/debian-bookworm-amd64.json`, and
extracts them with `bsdtar`. Absolute symlinks in the result are rewritten as relative ones. The
output goes to `/Volumes/Code/research/dengine/.sysroots/debian-bookworm-amd64` (outside the
repository; never commit it) unless you pass `--out DIR`. It is about 70 MB. `libavahi` is not
needed: `mdns_avahi.c` loads it with `dlopen` (DENG-1110).

```sh
tools/sysroot/fetch_linux_sysroot.py
export DE_LINUX_SYSROOT=/Volumes/Code/research/dengine/.sysroots/debian-bookworm-amd64
brew install llvm lld                  # clang, ld.lld, llvm-ar, llvm-ranlib
cmake --preset linux-sysroot-dev       # also: linux-sysroot-debug (hosts that are not Linux)
cmake --build --preset linux-sysroot-dev --target de_platform test_mdns_avahi
file build/linux-sysroot-dev/tests/unit/platform/test_mdns_avahi   # ELF 64-bit ... x86-64
```

For aarch64 (arm64) Linux, build the arm64 sysroot with `--arch arm64`. The script reads
`tools/sysroot/debian-bookworm-arm64.json` (the same Debian snapshot and package versions, each
`.deb` pinned by sha256). Then use the `linux-sysroot-arm64-*` presets. They set the cache variable `DE_LINUX_ARCH=aarch64`:

```sh
tools/sysroot/fetch_linux_sysroot.py --arch arm64
export DE_LINUX_SYSROOT=/Volumes/Code/research/dengine/.sysroots/debian-bookworm-arm64
cmake --preset linux-sysroot-arm64-dev   # also: linux-sysroot-arm64-debug
cmake --build --preset linux-sysroot-arm64-dev
file build/linux-sysroot-arm64-dev/tests/unit/platform/test_mdns_avahi   # ELF 64-bit ... ARM aarch64
```

`--arch` is `amd64` (the default) or `arm64`. `--manifest FILE` names a manifest directly; its
`arch` must match `--arch` if both are given. `DE_LINUX_ARCH` is `x86_64` (the default, so the x86-64 presets are unchanged) or `aarch64`. The
sysroot must match it: `DE_LINUX_SYSROOT` for an arm64 preset must be the arm64 sysroot. To
configure directly, add `-DDE_LINUX_ARCH=aarch64`. The arm64 binaries are built and linked only;
running them on arm64 Linux is not verified.

To update the pins, change `snapshot_base` and the `path` and `sha256` of each package in the
manifest (from the `Packages.xz` index of that snapshot), then run the script again. The
toolchain uses `llvm-ar` and `llvm-ranlib` when it finds them, because Apple's `ar` does not
index ELF objects. Update both manifests together. The binaries cannot run on the macOS host.

The presets above are shortcuts. To configure the toolchain directly:

```sh
export DE_LINUX_SYSROOT=/path/to/sysroot      # Windows: set DE_LINUX_SYSROOT=C:\sysroots\linux
cmake -S . -B build/linux-sysroot-dev -G Ninja \
      --toolchain cmake/toolchains/linux-sysroot.cmake \
      -DCMAKE_BUILD_TYPE=Dev -DDE_BUILD_EXAMPLES=ON
cmake --build build/linux-sysroot-dev
```

The output is a Linux program. Run the tests on Linux or in CI. The whole tree builds under
`-std=c11` with glibc (DENG-1135). `-std=c11` hides POSIX names such as `strnlen`, `sigaction`,
`mkdtemp`, `setenv`, `O_CLOEXEC` and `mode_t`. A file that uses one defines the feature-test
macro before its first `#include`:

```c
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* strnlen under -std=c11 */
#endif
```

### iOS and iPadOS

DENG-885 and DENG-886. A macOS host with Xcode (the iOS SDK and the simulator runtimes) builds
for iOS 17 and later, iPhone and iPad in one bundle (`UIDeviceFamily` 1 and 2), arm64 only.

| Preset | Toolchain | SDK | Output |
|---|---|---|---|
| `ios-sim-debug`, `ios-sim-dev` | `cmake/toolchains/ios-simulator-arm64.cmake` | `iphonesimulator` | simulator `.app`, signed ad hoc |
| `ios-device-debug`, `ios-device-release` | `cmake/toolchains/ios-arm64.cmake` | `iphoneos` | device `.app`, unsigned |
| `ios-device-signed-debug`, `ios-device-signed-release` | `cmake/toolchains/ios-arm64.cmake` | `iphoneos` | device `.app`, signed for development ([`ios/signing.md`](ios/signing.md)) |

```sh
cmake --preset dev && cmake --build --preset dev   # the host build: de-cook cooks the iOS packs
cmake --preset ios-sim-debug && cmake --build --preset ios-sim-debug
tools/ios/sim_smoke.sh                             # or: ninja -C build/ios-sim-debug ios_sim_smoke
cmake --preset ios-device-debug && cmake --build --preset ios-device-debug
```

**Generator.** The iOS presets use Ninja, like every other preset, and CMake's own iOS support
(`CMAKE_SYSTEM_NAME iOS`). The Xcode generator is multi-config, and the build types that this
engine sets from `CMAKE_BUILD_TYPE` (Dev, Shipping) and the build-time cook of
`de_add_game(ASSETS)` need a single-config generator. Ninja also keeps the iOS build the same
as the macOS build, so a change that breaks one is visible in the other. An Xcode project for
on-device debugging can come later. Device signing works with Ninja through a one-file Xcode
stub project ([`ios/signing.md`](ios/signing.md), DENG-890).

**What the build makes.**

- `de_add_game()` builds the static form on iOS for every build type (iOS does not load code at
  run time), as a flat bundle `<game dir>/<name>.app`, with `game.toml` in the bundle. The bundle
  is `game:/` at run time. The generated `main()` calls `de_platform_run_main()`, which starts
  `UIApplicationMain` through SDL3 and then runs the game. The process exits when the game's
  main function returns (SDL3 alone would leave the app running with no loop).
- `de_ios_bundle()` (`cmake/DeIos.cmake`) makes any executable a bundle: an `Info.plist` from
  `cmake/ios/Info.plist.in`, a compiled asset catalog (the app icon), the launch screen, an
  entitlements file, the `RESOURCES` files at the bundle root, the `RESOURCE_DIRS` trees, and the signature. See
  "iOS packaging" below.
- With `ASSETS`, `de_add_game()` cooks the manifest with the host `de-cook` in every iOS build
  type and puts `<PACK_NAME>.dpak` and the manifest in the bundle. Pass bundle options with
  `IOS_BUNDLE`.
- `examples/hello_triangle` is the sample: `hello_triangle.app` renders full screen at the
  device's native scale (@3x on iPhone, @2x on iPad). On a device at the Base tier (A14 and
  later) it draws the textured quad scene from `hello.dpak` in the bundle. The iOS simulator's
  Metal device is below the Base tier (no Metal 3, argument buffers tier 1), so there the sample
  draws clear-only frames (an animated colour) through the same swapchain. It reads nothing from
  the source tree.

**Shaders and packs (DENG-893).** A cross build has no cooker (Slang runs on the build host),
so it cannot cook in-process. It runs the host tools from the build that `DE_HOST_TOOLS_DIR`
names (default in the presets: `build/dev`; any macOS build directory that has built `de-cook`
and `de-engine-shaders`). `cmake/DeHostTools.cmake` finds them (`de_host_tool()`) and sets
`DE_HOST_COOK_ENV`, the command prefix that runs a host tool with `SDKROOT` set to the iOS SDK
and `IPHONEOS_DEPLOYMENT_TARGET` set: Slang calls the Metal compiler without a target triple,
so the metallibs it writes are for iOS (`air64-apple-ios17.0.0`, or `...-simulator` in a
simulator build), not macOS. The cook cache key holds the platform and, for an iOS platform,
`IPHONEOS_DEPLOYMENT_TARGET` (the Metal target; DENG-895), but not `SDKROOT`, so each cross
build still keeps its own cache (`<game>_decache_<sdk>` in its binary dir), never the host's.

- Game packs: `de_add_game(ASSETS)` cooks with the host `de-cook` in every build type, because
  the iOS app cannot cook at run time: `--platform ios` for the device, `--platform
  ios-simulator` for the simulator (DENG-895). The pack header has the platform, and an iOS app
  refuses a pack cooked for another platform (also the other iOS one). Without `SDKROOT`,
  `de-cook --platform ios|ios-simulator` sets it with `xcrun --sdk iphoneos|iphonesimulator`, and
  sets `IPHONEOS_DEPLOYMENT_TARGET` to 17.0 when it is unset.
- Textures: an iOS cook stores the compressed textures as ASTC LDR (Arm's astc-encoder,
  `third_party/astcenc`), where a desktop cook stores BC. sRGB colour textures (BC1, BC3, BC7)
  become ASTC sRGB; linear BC7, BC4 masks and BC5 normal maps become ASTC UNORM (BC4 stores r in
  r, g and b; BC5 stores r and g, b 0). The block is 4x4 (8 bits a texel, about the quality of
  BC7); the texture setting `astc_block = "6x6"` or `"8x8"` trades quality for size, and desktop
  cooks ignore it. HDR textures and environments (BC6H on desktop) become RGBA16F, because ASTC
  HDR is not in every Apple GPU family. Every Apple GPU from the A8 (`MTLGPUFamilyApple2`) samples
  ASTC LDR, the iOS simulator on Apple silicon too; the Metal backend refuses an ASTC texture on
  a GPU without it. A KTX2 source that is already BC cannot be cooked for iOS. The encode uses
  `quality` (`fast`, `normal`, `high`: astcenc presets fast, medium, thorough) and is the same
  for any number of cook threads. `examples/ios_sample` loads its texture as ASTC and logs
  `ios_sample: texture ready: ASTC_4X4_SRGB ...` (CTest `ios_sim.ios_sample.astc_texture`). It
  reads the cooked blob with the public `include/dengine/de_texture.h` (DENG-901), which code
  without a renderer can use to parse a cooked texture and upload its mips with de_gpu. At engine create the host mounts every `*.dpak` in `game:/` (the bundle root) and
  logs `mounted N pack(s) from game:/`.
- Engine shaders: the renderer's Slang shaders are cooked by the host `de-engine-shaders` and
  embedded in the binary, the same as on macOS.
- The engine's own Metal sources (ray tracing and path tracing in `src/render`) are compiled with
  `xcrun -sdk iphonesimulator|iphoneos metal` and the iOS deployment target.
- Without the host tools, configure warns, the game has no pack and the renderer has no embedded
  shaders. Build the host first: `cmake --build --preset dev --target de-cook
  de_engine_shaders_tool`.

The simulator mounts the packs, but below the Base tier it makes no pipelines from them.

**Platform layer.** SDL3's UIKit backend gives the window (always full screen, borderless, at
the screen's native scale with `SDL_WINDOW_HIGH_PIXEL_DENSITY`) and the `CAMetalLayer` that the
Metal swapchain draws to. iOS always presents in sync with the display, ProMotion included
(`CADisableMinimumFrameDurationOnPhone` is in the `Info.plist`). macOS-only APIs are behind
`TARGET_OS_OSX`. On iOS there is no file watching.

**App lifecycle.** The platform reports `DE_EV_APP_BACKGROUND` (`a` = 1 leaving the
foreground, 0 back), `DE_EV_APP_TERMINATING` and `DE_EV_LOW_MEMORY`. SDL3 sends these from the
UIKit callbacks to event watches only, so the platform layer watches for them. A callback set
with `de_platform_set_app_event_callback()` gets them synchronously, inside the UIKit callback,
before iOS can suspend the app; events that the callback does not handle come out of
`de_platform_pump()`. The host main loop sets that callback: it waits for the GPU and pauses
on `a` = 1 (it pumps events only, every 50 ms), resumes on `a` = 0, quits on terminate, and
frees unused assets on low memory. Engine services can hook these through the host's
lifecycle hooks (`de__loop_add_lifecycle_hook`, `src/host/loop_internal.h`): a save service
flushes there, inside the UIKit callback. Pause and resume were checked on the simulator by
hand (`xcrun simctl launch <udid> com.apple.Preferences`, then launch the app again); the unit
tests cover the event paths.

**Signing.** Simulator bundles are signed ad hoc (`codesign --sign -`) after the link: the
simulator does not launch an unsigned app. Device bundles are unsigned unless
`DE_IOS_DEVELOPMENT_TEAM` is set (the `ios-device-signed-*` presets): then Xcode's automatic
signing provisions them for that team, with the entitlements (DENG-890,
[`ios/signing.md`](ios/signing.md)). Simulator runs: `tools/ios/sim_run.sh`; device installs:
`tools/ios/device_install.sh`; TestFlight: [`ios/testflight.md`](ios/testflight.md).

**Game native code.** `de_ios_native()` adds a game's own Objective-C, Swift or C sources,
frameworks, Info.plist keys and URL schemes to its app, and `de_native.h` lets game code call
that code (DENG-988, [`ios/native-modules.md`](ios/native-modules.md)).

#### iOS packaging (DENG-889)

`de_add_game()` passes its `IOS_BUNDLE` arguments to `de_ios_bundle()`; other platforms ignore
them, so one `de_add_game` call serves every platform:

```cmake
de_add_game(NAME my_game SOURCES game.c GAME_TOML game.toml ASSETS assets.toml
            IOS_BUNDLE DISPLAY_NAME "My Game" DEVICE_FAMILY both
                       ORIENTATIONS portrait landscape_left landscape_right
                       LAUNCH_STORYBOARD "${DE_ROOT_DIR}/cmake/ios/LaunchScreen.storyboard")
```

**Resource directories (DENG-916).** `RESOURCES` copies files flat to the bundle root. A game that
reads `game:/data/layout.toml` or `game:/assets/...`, as on desktop, uses `RESOURCE_DIRS <dir>...`
(in `IOS_BUNDLE` too): each directory tree is copied into the bundle root after the link and
before signing, so the signature covers it and no second signing step is needed. A relative
directory keeps its path (`data/strings` becomes `<app>/data/strings`); an absolute directory is
copied under its last name (`/x/staged/data` becomes `<app>/data`). Files added or removed need a
CMake re-run, a changed file relinks. The CTest check `ios_resource_dirs` (label `check`, macOS)
builds a tiny simulator bundle and verifies the nested files and the signature; it launches nothing.

```cmake
de_add_game(NAME my_game SOURCES game.c IOS_BUNDLE RESOURCE_DIRS data assets)
```

| `de_ios_bundle` option | Default | `Info.plist` key |
|---|---|---|
| `BUNDLE_ID` | `<DE_IOS_BUNDLE_ID_PREFIX>.<target>` (prefix `com.dengine`) | `CFBundleIdentifier` |
| `DISPLAY_NAME` | the target name | `CFBundleDisplayName` |
| `VERSION`, `BUILD_NUMBER` | `DE_IOS_VERSION` (`1.0.0`), `DE_IOS_BUILD_NUMBER` (`1`) | `CFBundleShortVersionString`, `CFBundleVersion` |
| `DEVICE_FAMILY iphone\|ipad\|both` | `both` | `UIDeviceFamily` |
| `ORIENTATIONS ...` | `game.toml` `[window] orientations`, else `DE_IOS_ORIENTATIONS` (portrait, landscape left and right) | `UISupportedInterfaceOrientations` |
| `IPAD_ORIENTATIONS ...` | `game.toml` `[window] orientations`, else `DE_IOS_IPAD_ORIENTATIONS` (all four) | `UISupportedInterfaceOrientations~ipad` |
| `REQUIRES_FULLSCREEN ON\|OFF` | `game.toml` `[window] requires_fullscreen`, else off | `UIRequiresFullScreen` (written only when true) |
| `GAME_TOML <file>` | the `GAME_TOML` of `de_add_game()` | none: the file `[window]` is read from |
| `ASSET_CATALOG <dir>\|NONE` | `cmake/ios/Assets.xcassets` | `CFBundleIcons` (from `actool`) |
| `APP_ICON` | `AppIcon` | the icon set in the catalog |
| `LAUNCH_STORYBOARD <file>` | none: the `UILaunchScreen` keys | `UILaunchStoryboardName` |
| `INFO_PLIST <file>` | `cmake/ios/Info.plist.in` | the template |
| `ENTITLEMENTS <file>` | `cmake/ios/Entitlements.plist.in` | not in the plist |
| `RESOURCES ...` | none | files at the bundle root |

Orientation names are `portrait`, `portrait_upside_down`, `landscape_left` and
`landscape_right`, plus the shorthands `landscape` (left and right) and `all` (four), the same
names as `game.toml`.

**`game.toml` and the plist (DENG-897).** `de_add_game()` hands its `GAME_TOML` to
`de_ios_bundle()`, which reads `[window] requires_fullscreen` and `orientations` at configure
time (and re-runs configure when the file changes). So one file drives the run-time defaults and
the plist. For each value the first of these that is set wins: the `de_ios_bundle()` argument
(`REQUIRES_FULLSCREEN`, `ORIENTATIONS`, `IPAD_ORIENTATIONS`), then `game.toml`, then the default
(`requires_fullscreen = false`, as at run time, and the `DE_IOS_*` lists). A `game.toml`
`orientations` list goes to the iPhone and the iPad keys alike; iOS never rotates an iPhone to
upside-down portrait. `UIRequiresFullScreen` is written only when true, with a configure warning:
iPadOS 26 deprecates it. `de_window_set_orientations()` can only narrow the plist list, so list
every orientation the game will ask for. A custom `INFO_PLIST` template gets
`@DE_IOS_REQUIRES_FULLSCREEN_XML@` for the key. The check `ios_plist_window_keys`
(`ctest -L check`) covers the default, `requires_fullscreen = true`, `landscape`, `all` and the
overrides.

- **Info.plist.** CMake configures the template (`@DE_IOS_...@` variables) into
  `<target>_ios/Info.base.plist`. The build merges `actool`'s partial plist (the icon keys) into
  it with `PlistBuddy`, checks the result with `plutil -lint`, and copies it into the bundle.
  A custom template must keep the `@...@` keys it needs.
- **Asset catalog.** `actool` compiles the catalog for the device family and the deployment
  target into `Assets.car` and the icon PNGs. The default catalog has a placeholder 1024 pt
  `AppIcon` and the `LaunchBackground` colour. Give a game its own catalog with an `AppIcon`
  icon set (one 1024x1024 PNG is enough for iOS 17).
- **Launch screen.** With `LAUNCH_STORYBOARD`, `ibtool` compiles it to
  `<name>.storyboardc` in the bundle. Without it, the `Info.plist` has a `UILaunchScreen`
  dictionary that uses `LaunchBackground` from the catalog (or an empty one with
  `ASSET_CATALOG NONE`). `cmake/ios/LaunchScreen.storyboard` is a plain black one.
- **Entitlements.** The file is configured to `<target>_ios/<target>.entitlements` and stored in
  the target's `DE_IOS_ENTITLEMENTS` property. Device signing with `DE_IOS_DEVELOPMENT_TEAM`
  adds its keys to the profile's entitlements (DENG-890); simulator ad hoc signing uses none.
- **Game data.** With `ASSETS`, the pack and the manifest go to the bundle root next to
  `game.toml`, after the caller's `RESOURCES`. The game loads `game:/<manifest>` as on desktop.
- `examples/packed_game` is the sample: it loads one shader from its pack and logs
  `packed_game: shader ready`. `ninja -C build/ios-sim-debug packed_game_sim_smoke` runs it on
  the simulators.

**Smoke test.** `tools/ios/sim_smoke.sh` creates a new iPhone and iPad simulator
(`dengine-ios-ci-iphone-1`, `dengine-ios-ci-ipad-2`), boots them headless (no Simulator app),
installs and launches the app with `--frames 600`, takes a screenshot of each while it renders
(`xcrun simctl io <udid> screenshot`), checks that the app printed `hello_triangle: done`, and
deletes the simulators. `--app`, `--expect` and `--frames` run another app (see
`packed_game_sim_smoke`). The screenshot waits for a `window ... pixels` line in the app's log,
so a game that is smoke tested should print one. Logs and screenshots go to `build/ios-sim-smoke/`. The
same script runs as a CTest of the `ios-sim` label (see "iOS simulator tests" below).
`--args "<arguments>"` passes more arguments to the app (for a host game, `+name value` cvars),
and `--udids "<iPhone>;<iPad>"` (or `DE_IOS_SIM_UDIDS`) uses simulators that the caller booted
instead of creating them.

**Audio (DENG-892).** `DE_AUDIO_COREAUDIO` (and `DE_AUDIO_DEFAULT`) on iOS is the RemoteIO
audio unit (`src/audio/backend/coreaudio_ios.c`). It shares the render callback body with the
macOS HAL backend (`coreaudio_render.c`): the same float32 interleaved format, ring copy and
counters. The OS picks the route, so there is one device, `system`. Before the stream starts,
the audio system sets up and activates the app's `AVAudioSession` (`ios_session.m`) from
`de_audio_desc.session`:

| `category` | AVAudioSession category | Other apps' audio | Silent switch and screen lock |
| :- | :- | :- | :- |
| `DE_AUDIO_SESSION_AMBIENT` (default) | Ambient | mixes | silences the game |
| `DE_AUDIO_SESSION_SOLO_AMBIENT` | SoloAmbient | stops it | silences the game |
| `DE_AUDIO_SESSION_PLAYBACK` | Playback | stops it; mixes with `mix_with_others` | the game still plays |

`mode` picks `AVAudioSessionModeDefault`, `MoviePlayback` or `SpokenAudio`. The output pauses
(the stream stops, the mixer waits on its full ring and `de_audio_clock()` stands still; nothing
is flushed) while any reason in `de_audio_output_paused()` is set:

- **Background.** The app leaves the foreground. Forward lifecycle events with
  `de_audio_app_event()` from the `de_platform_set_app_event_callback()` callback: the output
  stops and the session deactivates inside the UIKit callback. The host does this for games
  (`src/host/loop.c`). With `background_audio` the game keeps playing in the background. It
  needs `DE_AUDIO_SESSION_PLAYBACK` and `UIBackgroundModes` = `audio` in the app's
  `Info.plist` (give `de_ios_bundle()` an `INFO_PLIST` template that has it).
- **Interruption.** A call, Siri, an alarm or a solo app takes the audio. The output resumes when
  the interruption ends, with or without the OS's "should resume" hint (game audio is part of
  the game), or when the app comes back to the foreground. A failed activation (another app
  holds the audio) is treated as an interruption.
- **Route.** The headphones or another output go away (Apple's guidelines: do not switch to the
  speaker by surprise). The output resumes on `de_audio_resume_output()` (for example when the
  player unpauses) or when a new output is plugged in. `keep_playing_on_route_loss` turns this
  off.

A media services reset sets the session up again and reopens the stream. Desktop platforms have
no session: `de_audio_app_event()` and `de_audio_resume_output()` do nothing there, and
`de_audio_output_paused()` is 0. `tools/ios/audio_smoke.sh` (or the `ios_audio_smoke` target of
the `ios-sim-debug` build) plays `examples/audio_tone` on a fresh iPhone simulator with a fake
interruption and a trip to the background, and checks the `audio:` log lines.

**Touch.** Touch input comes through the DENG-887 path only: SDL finger events become
`DE_RAW_TOUCH` events, and the engine's `de_input` turns on pointer emulation by default on iOS
(see `docs/input/touch.md`). The iOS host adds no touch code of its own.

**Safe areas, orientation and multitasking (DENG-888).** All of it is in
`include/dengine/de_platform.h`. On desktop the insets are zero, the orientation is
`DE_ORIENTATION_UNKNOWN`, and the orientation, home indicator and status bar setters only store
their value.

- *Safe area.* `de_window_safe_area()` gives the insets in pixels (for the renderer and the
  viewport), `de_window_safe_area_points()` in points (for touch and UI layout). They change on
  rotation, on a resize (Split View, Slide Over, Stage Manager) and when the status bar or home
  indicator changes; `DE_EV_WINDOW_SAFE_AREA` says when. Example insets (points, l,t,r,b):
  iPhone 17 Pro portrait 0,62,0,34, landscape 62,0,62,20; iPad Pro 13-inch 0,0,0,25 in both.
- *Orientation.* `de_window_desc.orientations` (or `[window] orientations` in `game.toml`) is a
  mask of `DE_ORIENTATION_BIT()` values; 0 means the bundle's `UISupportedInterfaceOrientations`.
  `de_window_set_orientations()` changes it at run time and rotates at once if the current
  orientation is no longer allowed (`requestGeometryUpdate`). `de_window_lock_orientation()`
  holds the current orientation until unlocked or until a new mask is set. The OS only
  rotates to orientations that the `Info.plist` also lists, and never to upside-down portrait
  on iPhone. `DE_EV_WINDOW_ORIENTATION` (`a` new, `b` old) comes after the rotation's
  `DE_EV_WINDOW_RESIZED` and `DE_EV_WINDOW_SAFE_AREA`, so the swapchain has the new size first.
- *No stretched frames.* On iOS the `CAMetalLayer` has `contentsGravity = center`: while UIKit
  animates a rotation or a resize, a drawable of the old size is shown unscaled (cropped or with
  a border) until the next frame at the new size, never stretched.
- *Multitasking.* The window can take any size; the swapchain follows `DE_EV_WINDOW_RESIZED`.
  A game that needs the full screen sets `[window] requires_fullscreen = true` (default false)
  for the bundle's `UIRequiresFullScreen` (the bundle step writes it from `game.toml`, DENG-897). iPadOS 26
  deprecates `UIRequiresFullScreen` and runs every app in a resizable window: there, a
  landscape request while the iPad is held in portrait gives a landscape-shaped window.
- *System UI.* `de_window_set_home_indicator()` (`[window] home_indicator`: `default`,
  `shown`, `auto_hide`, `defer_gestures`; default: edge gestures deferred, as SDL does for
  full-screen windows) and `de_window_set_status_bar()` (`[window] status_bar`, default
  hidden). Showing the status bar makes the window bordered, which is how SDL decides it.

`tools/ios/sim_smoke.sh --frames 2000 --rotate 600` checks rotation on the simulators: simctl
cannot rotate a device, so the sample rotates itself through `de_window_set_orientations()`
(landscape at frame 600, portrait at 1200), prints the orientation and the insets on every
change, and the script takes `<device>-portrait.png`, `<device>-landscape.png` and
`<device>-portrait-again.png`. The unit tests (`window.safe_area_*`, `window.orientation_*`,
`mtl.swapchain_multitasking_resizes`, `game_toml.window_orientations_and_system_ui`) cover the
API on macOS, with a test hook in place of UIKit for the orientation.

#### iOS simulator tests (DENG-891)

`tools/ios/run_sim_tests.sh` is the one command that tests iOS on the simulators. It:

1. creates an iPhone and an iPad simulator (`dengine-ios-ci-run-<iphone|ipad>-<pid>`, default
   types `iPhone 17 Pro` and `iPad Pro 13-inch (M5)`, the newest runtime that supports each)
   and boots them headless;
2. builds the host tools in `build/dev` if they are missing, the `ios-sim-debug` preset, and a
   separate simulator build of the engine unit tests;
3. runs the unit tests (`ctest -L unit`) in the iPhone simulator, except the tests in
   `tools/ios/sim_unit_exclude.txt`;
4. runs the smoke tests (`ctest -L ios-sim` in `build/ios-sim-debug`) on both simulators;
5. writes the logs, `unit.xml`, `smoke.xml` and the screenshots to `build/ios-sim-results/`
   (`--out`);
6. deletes the simulators, also on failure or Ctrl-C (`--keep-sims` keeps them).

It prints one summary line per step and exits 0 (all passed), 1 (a test or a build failed) or 2
(a setup error). It stops the run when no log grows for 10 minutes (`--idle`), and refuses to
start with under 20 GB free. `--skip-unit` and `--skip-smoke` run one half. A full run with warm build
directories takes about 8 minutes on an M-series Mac (4 for the unit tests, 2.5 for the smoke tests); a cold unit test build adds most of the time.

**Unit tests on the simulator.** On iOS `de_add_test()` builds each test as an `.app` bundle.
The unit test build sets `CMAKE_CROSSCOMPILING_EMULATOR` to `tools/ios/sim_exec.sh`, which runs
the bundle's executable in the simulator named by `DE_IOS_SIM_UDID` with `xcrun simctl spawn`
and passes the `DE_TEST_*` and `DE_LOG*` variables on (`SIMCTL_CHILD_*`). Test discovery runs
the tests at build time, so `DE_IOS_SIM_UDID` must be set for the build too. The build
directory must be on the internal disk (default `$TMPDIR/dengine-ios-sim-test-<hash>`,
`--build-dir`): a simulator process cannot open files on an external volume such as `/Volumes`,
so tests built there fail to load their libraries. This also keeps the rule that a test on the
simulator never reads repository files by path. The build runs with `-k 0`; the tests that do not
compile for iOS get a failing `<name>_NOT_BUILT` entry, so a newly broken test fails the run.

**Test data in the bundle (DENG-899).** Tests find their data through path macros
(`DE_TEST_DATA_DIR="..."` and the like). On iOS, `de_add_test()` copies each such path that is
under the repository into `<test>.app/test_data/<path from the repository root>` after the build,
and rewrites the macro to point there, so the test reads its own bundle. A macro that names the
repository root itself is left alone unless the target sets `DE_IOS_TEST_ROOT_PATHS` to the
subpaths to copy. A test made with plain `add_executable()` calls `de_ios_test_data(<target>)`.
Script tests (`cmake -P`) that run a test executable pass `${DE_TEST_RUN_EMULATOR_ARG}`, which
runs it through `sim_exec.sh` in a cross build. Tests that need what the simulator does not have
SKIP: a Base-tier GPU (`de_test_require_base_device`, `tests/support/render_device.h`), the
in-process cooker (`DE_HAS_COOKER`), an OS file watcher (the UI hot-reload tests send the change
notification themselves).

`tools/ios/sim_unit_exclude.txt` lists, by exact name and grouped by reason, the 14 of the 3369
unit tests that do not run on the simulator: 5 that do not compile for iOS (macOS-only
frameworks or tools libraries), 5 that need a desktop platform feature and 4 host-only tests. Remove a name when its test is ported.

**Smoke tests (`ios-sim` label).** `examples/ios_sample` registers them in the `ios-sim-debug`
build (`RESOURCE_LOCK ios-sim`, so they run one at a time). Without `DE_IOS_SIM_UDIDS` each
creates and deletes its own simulators, so `ctest -L ios-sim` also works alone.

| Test | What it checks |
| :- | :- |
| `ios_sim.ios_sample.launch_touch` | iPhone and iPad: the sample launches, loads its shader from `game.dpak`, lays out the HUD in the safe area, and a tap injected on the button reaches the game (`ios_sample: button pressed (1)`) |
| `ios_sim.ios_sample.rotate` | iPhone and iPad: landscape at frame 600 and portrait at 1200 (`+sample.rotate 600`), a screenshot in each orientation, and two rotations counted at exit |
| `ios_sim.ios_sample.lifecycle` | `tools/ios/lifecycle_smoke.sh`: Settings sends the app to the background (`app suspended`), launching it again resumes it (`app resumed`), and the game sees the pause |
| `ios_sim.hello_triangle` | `sim_smoke.sh` defaults |
| `ios_sim.packed_game` | `packed_game: shader ready` (the cooked pack) |
| `ios_sim.audio_tone` | `tools/ios/audio_smoke.sh`: the audio session, an interruption and a background trip |

**The sample (`examples/ios_sample`).** A host game built with `de_add_game(... IOS_BUNDLE
DEVICE_FAMILY both)`, its orientations in `game.toml` `[window] orientations`. It draws a top
bar, a bottom bar and a button inside `de_window_safe_area_points()`, and lays them out again on
every orientation or safe-area change; a tap on the button (`de_gestures()`) plays a beep through
`de_audio` and changes the colours. The simulator GPU is below the Base tier, so there it draws
clear-only frames (the clear colour still follows the taps and the orientation) and logs the HUD
rectangles. Cvars: `+sample.rotate N` (landscape at frame N, portrait at 2N) and `+sample.tap N`
(inject a tap on the button at frame N). simctl cannot touch the screen, so the injection sends
a finger down and up through SDL's internal touch entry points (`SDL_AddTouch`,
`SDL_SendTouch`), the path a UIKit touch takes; it is in `touch_inject.c`, on iOS only. The
lines the tests look for start with `ios_sample: `.

**CI.** GitHub Actions has no workflow for these tests; run the script on a Mac with Xcode and
the iOS simulator runtimes.

**Devices.** Device signing, installs and TestFlight are in [`ios/signing.md`](ios/signing.md)
and [`ios/testflight.md`](ios/testflight.md) (DENG-890).

## Options

The options most often set on top of a preset:

| Option | Default | Meaning |
|---|---|---|
| `DE_BUILD_TESTS` | `ON` | Build `tests/`. |
| `DE_BUILD_TOOLS` | `ON` | Build `tools/`. |
| `DE_BUILD_EXAMPLES` | `ON`, `OFF` in Shipping | Build `examples/`. |
| `DE_BUILD_SHARED` | `OFF` | Build `dengine` as a shared library. Forced `OFF` in Shipping. |
| `DE_HEADLESS` | `OFF` | Server build without renderer, GPU, audio or UI. |
| `DE_WITH_<MOD>` | `ON` (`DE_WITH_STEAM`: `OFF`) | Removable modules: `AUDIO`, `NET`, `PHYSICS`, `UI`, `VFX`, `NAV`, `VIDEO`, `STEAM`. |
| `DE_GPU_D3D12`, `DE_GPU_VULKAN`, `DE_GPU_METAL` | per platform; `DE_GPU_VULKAN` ON everywhere | RHI backends. Vulkan needs no SDK to build (vendored headers; libvulkan is opened at run time, `DE_VULKAN_LIBRARY` overrides which library). |
| `DE_WARNINGS_AS_ERRORS` | `ON` | `-Werror` / `/WX`. Keep it on. |
| `DE_ENABLE_PROFILE` | `ON` | Define `DE_PROFILE=1` (profiler zones) in Release. Debug never defines it, Dev always does, Shipping never does. |
| `DE_TRACY` | `ON` | Use the vendored Tracy client (`third_party/tracy/`) as the profiler backend of the builds that define `DE_PROFILE`. `OFF` keeps the profiling calls but links no backend (`de_prof_init` returns `DE_ERR_UNSUPPORTED`) and no C++. Debug and Shipping never build Tracy. |
| `DE_FUZZ_LIBFUZZER` | `ON` | Build the fuzz targets (`tests/fuzz/`) with libFuzzer (`-fsanitize=fuzzer,address`) when the compiler supports it: upstream or Homebrew Clang (not Apple Clang, not clang-cl), and not with `thread` in `DE_SANITIZE`. Otherwise, or when `OFF`, each target links a standalone driver that only replays its corpus. Either way `ctest -L fuzz` replays the corpora. The cache variable `DE_HAVE_LIBFUZZER` shows which build you got. |
| `DE_MPACK_DEBUG` | `Debug` | Defines `MPACK_DEBUG=1` for every target, which turns on mpack asserts and read/write tracking (a reader or writer destroyed with an open map or array traps). `Debug`: Debug config only, the same as MSVC, which gets it from `_DEBUG`. `ON`: every config except Shipping. `OFF`: not forced. `ctest -R editor_mpack_config` checks it (DENG-805). |
| `DE_SANITIZE` | empty | `address`, `undefined`, `thread`, or a comma list such as `address,undefined` (`address` and `thread` do not combine; MSVC and clang-cl: `address` only). The `ci-*` presets use it, see `docs/ci.md`. |

`cmake --build --preset <name> --target de_print_config` prints the resolved configuration of a
build directory (from `build/<preset>/de_config_dump.txt`).

## A game in a separate repository

Pin the engine source as a submodule (for example `engine/`). There is currently no installed
`find_package` SDK; source integration uses the engine's CMake helpers:

```cmake
cmake_minimum_required(VERSION 3.28)
project(my_game LANGUAGES C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(DE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(DE_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(DE_BUILD_TOOLS ON CACHE BOOL "" FORCE) # source asset cooking in Debug/Dev
add_subdirectory(engine)
de_add_game(NAME my_game SOURCES game.c GAME_TOML game.toml)
```

Configure with Ninja and `-DCMAKE_BUILD_TYPE=Dev`, then build `my_game` and `dengine_exe`.
`game.c` exports `DE_GAME_EXPORT const de_game_api *de_game_get_api(void)` with
`api_version = DE_GAME_API_VERSION`, `init`, `register_types`, `register_systems` and optional
shutdown/reload callbacks. Public headers are under `<dengine/...>`; a game does not need `src/` includes.
`de_add_game` copies `game.toml` beside the game binary. It does not copy the manifest or sources.
Run the built host with `--game <path-to-game-library> --dev-dir <game-source-directory>` and load
`dev:/assets.toml` explicitly in `init`. `run_my_game` also starts the host, but does not supply
`--dev-dir`; stage your data next to the binary and use `game:/`, or mount its source directory.
On macOS the library is normally `build/my_game/libmy_game.dylib`, and the host is
`build/engine/src/host/dengine`. Windows static-engine builds and Shipping build a game executable
instead of a dynamic game library. Shipping uses cooked `.dpak` files beside that executable;
`--dev-dir` is ignored there.

### Cooked assets in Release and Shipping

Release and Shipping builds have no cooker, so they cannot read `.slang` shaders or other
source assets. Name the game's manifest in `de_add_game` and the build cooks it for you:

```cmake
de_add_game(NAME my_game SOURCES game.c GAME_TOML game.toml
            ASSETS data/assets.toml [PACK_NAME my_game])
```

- In a Release or Shipping build, the `my_game_pack` target runs `de-cook cook` on the manifest
  and writes `<game dir>/<PACK_NAME>.dpak` (default `game.dpak`). `my_game` depends on it, and
  the cook cache stays in the build tree. Debug and Dev cook nothing: they cook in-process.
- At engine create, Release and Shipping mount every `*.dpak` in `game:/`. A mounted pack
  overrides the manifests' sources, so the same `de_asset_manifest_load` and asset IDs work in
  every build type.
- The cook needs the host-built `de-cook`: keep `DE_BUILD_TOOLS ON`. An iOS build cooks with
  the host tools in `DE_HOST_TOOLS_DIR` in every build type (see "iOS and iPadOS"). Another
  cross build without an emulator, or `DE_BUILD_TOOLS OFF`, prints a warning and cooks nothing. Cook on the host and
  copy the `.dpak` into the game directory. Multi-config generators are not supported yet.
- Shaders: the renderer does not register the `shader` type on `e->assets`. A game that loads
  its own `.slang` assets calls `de_shader_register_type(e->assets, NULL)` once in `init`,
  before it loads the manifest (see `include/dengine/de_shader.h`).
- The asset types the manifest uses must be ones `de-cook` knows (the built-in importers).
  Assets of the game's own types still need the game library: cook those with
  `de-cook cook --game <library>`, as `examples/flappy` does.

The host provides the window, tasks, ECS world/types, input, assets and text. For a rendered game,
create a device with `de_gpu_device_create` and assign `e->gpu`; create a renderer with that device,
`e->window`, `e->assets` and `e->types`, assign `e->renderer`, then call `de_renderer_attach`.
These non-NULL assignments transfer final teardown ownership to the host. Assign immediately
when creation succeeds so failed `init` also unwinds them. Optional UI follows the same rule
(`de_ui_create`, assign `e->ui`, `de_ui_attach`). The host creates none of these optional objects
automatically. If you destroy an assigned object yourself, obey its dependency requirements and
set the corresponding field to NULL. In particular, assets must unload before their renderer.
Do not destroy a renderer in ordinary game shutdown while `e->assets` still owns render assets.
The host waits for the final render frame, calls game shutdown, then releases its modules and
only afterward unloads the game library.

Register render/game component types before loading scene assets. Use a manifest containing your
models/materials/textures, font and scene; poll `de_asset_status` until READY, then instantiate
with `de_asset_scene`/`de_model_prefab` and `de_prefab_instantiate` on the main thread outside a
running ECS schedule. A 3D scene needs a transformed `DeCamera`, mesh renderers and lighting.
`de_component_find(world, "DeCamera")` and the other public ECS calls avoid private render IDs.
Add your movement/camera systems and read `de_key_down`/`de_key_pressed`, or load/push action maps
on `e->input`; the host already pumps input and runs Update/FixedUpdate/Extract.
For a text HUD, load a font, call `de_text_attach`, build a public `de_text_layout`, obtain its
quads with `de_text_layout_quads`, and submit `de_text_draw` during a main-thread game system.
Keep game state and load handles alive until shutdown, release game-owned loads/layouts there,
and implement reload callbacks when enabling development hot reload. See the public-only
`tests/unit/host/fixtures/owned_game.c` for module creation and host-owned cleanup.

## Engine and IDE workspace

The engine and [DIDE](https://github.com/dmoore-dwmmholdings/dide) remain separate repositories.
Keep them together as `engine/` and `dide/` under one workspace folder, with both on `main`.
From `engine/`, build the development host and the IDE example:

```sh
cmake --preset dev
cmake --build --preset dev
```

From `dide/`, run `DIDE_DENGINE_DIR=../engine cargo xtask check --no-audit` to check the IDE
against this engine checkout, and `pnpm tauri dev` to start it. Open
`engine/examples/flappy/Flappy.dproj` in DIDE; its build presets select the host platform.
The editor IPC protocol is vendored into the engine, so engine builds do not require DIDE.

The editor service supports native views on Windows and macOS. Windows shares D3D12 textures;
macOS presents Metal readbacks through a protected shared-frame ring and an AppKit layer.
The combined DIDE installer includes this engine, the shader compiler, CMake and Ninja. Installed
users select New Project without locating a checkout; native game compilation requires Xcode
with Metal tools on macOS or Visual Studio C++ developer tools on Windows. See DIDE
`packaging/README.md` for building the combined installer.

The October 2026 integration builds natively on macOS, including the Flappy executable and
the embedded-frontend IDE. UI unit tests, focused engine integration checks, Rust workspace
linting, and the IDE dependency license checks pass. The wider suites are not green: Metal
golden tests timed out, engine performance budgets failed, and IDE tests expose additional
platform and mock-service issues. The initial merge's real-engine IPC conformance run reported 12 passed,
8 failed, and 2 skipped; remaining failures include snapshot diffs, subscription limits,
disconnect handling, round-trip timing, and shutdown. Run the suite from `dide/` with:

```sh
cargo run --locked -p dide-conformance -- --json -- ../engine/build/dev/examples/flappy/flappy/flappy
```

The protocol archive is pinned to a private DIDE commit. To verify it with an authenticated
GitHub CLI session, from `engine/`, read the current pin and cache name from `vendor.toml`
instead of copying an older protocol revision. The temporary download is checked against
the pinned SHA-256 and committed vendor tree (including declared patches) before caching:

```sh
python3 - <<'PY'
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile

vendor = runpy.run_path("tools/vendor/vendor.py")
pin = next(lib for lib in vendor["load_config"]("third_party/vendor.toml")
           if lib.name == "dide_protocol")
cache = Path("build/vendor-cache")
cache.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(dir=cache) as staging:
    archive = Path(staging) / pin.archive_name
    with archive.open("wb") as output:
        subprocess.run(["gh", "api", pin.url], stdout=output, check=True)
    subprocess.run([sys.executable, "tools/vendor/vendor.py", "--cache", staging,
                    "verify", "dide_protocol", "--offline"], check=True)
    shutil.move(archive, cache / pin.archive_name)
PY
python3 tools/vendor/vendor.py --cache build/vendor-cache verify dide_protocol --offline
```

This verifies only the pinned source archive and vendored files. It does not change the pin,
regenerate bindings, verify another protocol revision, or qualify the running editor service.
