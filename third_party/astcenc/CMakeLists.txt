# third_party/astcenc: Arm astc-encoder 5.7.1 (Apache-2.0), pinned in third_party/vendor.toml. The
# ASTC LDR encoder of the texture importer's iOS cooks (tools/cook/importers/texture/, DENG-895).
# Tools only: only the cooker library links it, and Release and Shipping never link the cooker.
# C++ behind the importer's C shim texture_astc_enc.cpp (DENG-2 Q1); include <astcenc.h> from C++
# only. The tests also use its decompressor.
#
# Configuration (the upstream CMake is not used; these are the defines it sets):
#   ASTCENC_BLOCK_MAX_TEXELS=144  2D block sizes only (up to 12x12); smaller working buffers.
#   ISA                           NEON on arm64, SSE2 on x86-64, scalar elsewhere. Upstream builds
#                                 are invariant by default (ASTCENC_NO_INVARIANCE is not set): every
#                                 compiler and ISA gives the same bits, so a cook does not depend on
#                                 the host. That needs FMA contraction off (DE_DETERMINISTIC_FLAGS)
#                                 and no fast math, as upstream's invariant build uses.
file(GLOB _de_astcenc_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/Source/astcenc_*.cpp")
add_library(de_tp_astcenc STATIC ${_de_astcenc_sources})
target_include_directories(de_tp_astcenc SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Source")
target_compile_features(de_tp_astcenc PRIVATE cxx_std_14)

set(_de_astcenc_proc "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    list(GET CMAKE_OSX_ARCHITECTURES 0 _de_astcenc_proc)
endif()
string(TOLOWER "${_de_astcenc_proc}" _de_astcenc_proc)
if(_de_astcenc_proc MATCHES "^(arm64|aarch64)$")
    set(_de_astcenc_isa ASTCENC_NEON=1 ASTCENC_SSE=0)
elseif(_de_astcenc_proc MATCHES "^(x86_64|amd64)$")
    set(_de_astcenc_isa ASTCENC_NEON=0 ASTCENC_SSE=20)
else()
    set(_de_astcenc_isa ASTCENC_NEON=0 ASTCENC_SSE=0)
endif()
target_compile_definitions(de_tp_astcenc PRIVATE
    ASTCENC_BLOCK_MAX_TEXELS=144
    ${_de_astcenc_isa} ASTCENC_SVE=0 ASTCENC_AVX=0 ASTCENC_POPCNT=0 ASTCENC_F16C=0
    ASTCENC_X86_GATHERS=0
    $<$<STREQUAL:${DE_COMPILER_FRONTEND},MSVC>:_CRT_SECURE_NO_WARNINGS>)
# Vendored code: no engine warning flags, and its own warnings are off (CONVENTIONS §6).
target_compile_options(de_tp_astcenc PRIVATE
    $<IF:$<STREQUAL:${DE_COMPILER_FRONTEND},MSVC>,/w,-w>
    $<$<AND:$<NOT:$<STREQUAL:${DE_COMPILER_FRONTEND},MSVC>>,$<CXX_COMPILER_ID:Clang,AppleClang>>:-fno-unsafe-math-optimizations>
    $<$<AND:$<NOT:$<STREQUAL:${DE_COMPILER_FRONTEND},MSVC>>,$<CXX_COMPILER_ID:GNU>>:-fno-math-errno>
    $<$<AND:$<NOT:$<STREQUAL:${DE_COMPILER_FRONTEND},MSVC>>,$<STREQUAL:${_de_astcenc_proc},x86_64>>:-msse2;-mno-sse4.1>
    ${DE_DETERMINISTIC_FLAGS})
set_target_properties(de_tp_astcenc PROPERTIES
    POSITION_INDEPENDENT_CODE ${DE_BUILD_SHARED}
    LINKER_LANGUAGE CXX
    FOLDER "dengine/third_party")

# Smoke test: the C test calls a small C++ helper (smoke/de_smoke_astcenc.cpp, built with the
# engine's strict flags) that compresses an 8x8 gradient to 4x4 blocks and decompresses it again.
# CTest entries: de_tp_smoke_astcenc.<test>.
de_add_test(NAME de_tp_smoke_astcenc
    SOURCES smoke/smoke_astcenc.c smoke/de_smoke_astcenc.cpp
    LIBS de_tp_astcenc
    LABELS unit third_party)
