# DeOptions.cmake: user-facing build options (SPEC §3.2, §4.2, §21.1).
#
# Each module that can be switched off has a DE_HAS_<MOD> variable (TRUE/FALSE) computed here
# from the options. de_add_module() skips a module whose DE_HAS_<NAME> is FALSE, and every
# enabled one is exported to C code as DE_HAS_<MOD>=1 through the `de_config` target.
# Include after DeBuildTypes.cmake.
include_guard(GLOBAL)

# ---- Build products ----
option(DE_BUILD_SHARED "Build the aggregate dengine library as a shared library" OFF)
option(DE_BUILD_TESTS "Build tests (tests/)" ON)
option(DE_BUILD_TOOLS "Build tools (tools/)" ON)
if(DE_IS_SHIPPING)
    set(_de_examples_default OFF)
else()
    set(_de_examples_default ON)
endif()
option(DE_BUILD_EXAMPLES "Build examples (examples/)" ${_de_examples_default})
option(DE_BUILD_DOCS "Build documentation (docs/CMakeLists.txt, if present)" OFF)

# Shipping is always a static link (SPEC §3.2). A plain variable shadows the cache entry, so the
# user's cached choice is kept for other build directories but ignored here.
if(DE_IS_SHIPPING AND DE_BUILD_SHARED)
    message(STATUS "dengine: Shipping build forces DE_BUILD_SHARED=OFF (static link)")
    set(DE_BUILD_SHARED OFF)
endif()

# ---- mpack debug checks (DENG-805) ----
# mpack turns on MPACK_DEBUG (asserts, and read/write tracking that breaks on an unclosed map or
# array) only when DEBUG or _DEBUG is defined. MSVC Debug defines _DEBUG; Clang and GCC do not, so
# without this a missing mpack_done_map() fails only on Windows. MPACK_DEBUG changes the layout of
# mpack_reader_t and mpack_writer_t, so it is defined for every target in the build, never one.
#   Debug  on in the Debug config only, the same as MSVC (default)
#   ON     on in every config except Shipping (for example Dev)
#   OFF    not forced; mpack's own DEBUG/_DEBUG detection still applies
set(DE_MPACK_DEBUG "Debug" CACHE STRING "Define MPACK_DEBUG=1 for every target: Debug, ON or OFF")
set_property(CACHE DE_MPACK_DEBUG PROPERTY STRINGS Debug ON OFF)
if(NOT DE_MPACK_DEBUG MATCHES "^(Debug|ON|OFF)$")
    message(FATAL_ERROR "DE_MPACK_DEBUG must be Debug, ON or OFF (got '${DE_MPACK_DEBUG}')")
endif()
if(DE_MPACK_DEBUG STREQUAL "ON")
    add_compile_definitions($<$<NOT:$<CONFIG:Shipping>>:MPACK_DEBUG=1>)
elseif(DE_MPACK_DEBUG STREQUAL "Debug")
    add_compile_definitions($<$<CONFIG:Debug>:MPACK_DEBUG=1>)
endif()

# ---- Server build ----
option(DE_HEADLESS "Headless server build: no renderer, GPU, audio or UI (SPEC §4.2)" OFF)

# ---- Removable modules (SPEC §4.2) ----
option(DE_WITH_AUDIO "Build the audio module" ON)
option(DE_WITH_NET "Build the networking module" ON)
option(DE_WITH_PHYSICS "Build the physics module" ON)
option(DE_WITH_UI "Build the in-game UI module" ON)
option(DE_WITH_VFX "Build the VFX module" ON)
option(DE_WITH_NAV "Build the navigation module" ON)
option(DE_WITH_VIDEO "Build the video module" ON)
# Off by default: the Steamworks SDK is never vendored; the user supplies its path (§21.1).
option(DE_WITH_STEAM "Build the Steam services module (needs the Steamworks SDK)" OFF)
# The backend service core (DENG-938, DBE-R1): a server-side module, so it is off on iOS.
# The game-side client, JSON and game.toml parts are the separate module backend_client
# (DE_WITH_BACKEND_CLIENT, DENG-1364); it builds everywhere, iOS included.
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(_de_backend_default OFF)
else()
    set(_de_backend_default ON)
endif()
option(DE_WITH_BACKEND "Build the backend service core (HTTP/JSON server and SQLite)"
    ${_de_backend_default})
option(DE_WITH_BACKEND_CLIENT
    "Build the backend client, JSON and game config parts (de_backend_client)" ON)
# The backend service core links the client part, so it cannot be built without it.
if(DE_WITH_BACKEND AND NOT DE_WITH_BACKEND_CLIENT)
    message(STATUS "DE_WITH_BACKEND needs the client part: DE_WITH_BACKEND_CLIENT forced ON")
    set(DE_WITH_BACKEND_CLIENT ON)
endif()

# ---- GPU backends, defaulted per platform (SPEC §3.1) ----
set(_de_d3d12_default OFF)
set(_de_metal_default OFF)
# Vulkan builds everywhere (DENG-283): the headers are vendored (third_party/vulkan_headers) and
# the backend opens libvulkan at run time, so no SDK is needed. It is the platform default only on
# Linux; on Windows and macOS (MoltenVK) it is there for tests and for DE_GPU_VULKAN devices.
set(_de_vulkan_default ON)
if(WIN32)
    set(_de_d3d12_default ON)
elseif(APPLE)
    set(_de_metal_default ON)
endif()
option(DE_GPU_D3D12 "Build the D3D12 RHI backend" ${_de_d3d12_default})
option(DE_GPU_VULKAN "Build the Vulkan RHI backend" ${_de_vulkan_default})
option(DE_GPU_METAL "Build the Metal RHI backend" ${_de_metal_default})

# ---- Effective module switches ----
macro(de__has var)
    if(${ARGN})
        set(${var} TRUE)
    else()
        set(${var} FALSE)
    endif()
endmacro()

de__has(DE_HAS_GPU NOT DE_HEADLESS)
de__has(DE_HAS_RENDER NOT DE_HEADLESS)
de__has(DE_HAS_GPU_D3D12 DE_HAS_GPU AND DE_GPU_D3D12)
de__has(DE_HAS_GPU_VULKAN DE_HAS_GPU AND DE_GPU_VULKAN)
de__has(DE_HAS_GPU_METAL DE_HAS_GPU AND DE_GPU_METAL)
de__has(DE_HAS_AUDIO DE_WITH_AUDIO AND NOT DE_HEADLESS)
de__has(DE_HAS_UI DE_WITH_UI AND NOT DE_HEADLESS)
de__has(DE_HAS_NET DE_WITH_NET)
de__has(DE_HAS_PHYSICS DE_WITH_PHYSICS)
de__has(DE_HAS_VFX DE_WITH_VFX)
de__has(DE_HAS_NAV DE_WITH_NAV)
de__has(DE_HAS_VIDEO DE_WITH_VIDEO)
de__has(DE_HAS_STEAM DE_WITH_STEAM)
de__has(DE_HAS_BACKEND DE_WITH_BACKEND)
de__has(DE_HAS_BACKEND_CLIENT DE_WITH_BACKEND_CLIENT)

set(DE_OPTIONAL_MODULES
    GPU RENDER GPU_D3D12 GPU_VULKAN GPU_METAL AUDIO UI NET PHYSICS VFX NAV VIDEO STEAM BACKEND BACKEND_CLIENT)

foreach(_m IN LISTS DE_OPTIONAL_MODULES)
    if(DE_HAS_${_m})
        target_compile_definitions(de_config INTERFACE DE_HAS_${_m}=1)
    endif()
endforeach()
if(DE_HEADLESS)
    target_compile_definitions(de_config INTERFACE DE_HEADLESS=1)
endif()

# Static build: DE_STATIC turns DE_API into nothing for the engine and its consumers. Without it a
# Windows consumer of the static library would see __declspec(dllimport) (de_base.h).
if(NOT DE_BUILD_SHARED)
    target_compile_definitions(de_config INTERFACE DE_STATIC)
endif()
