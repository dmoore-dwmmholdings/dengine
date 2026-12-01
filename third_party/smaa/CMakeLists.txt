# third_party/smaa: the SMAA 1x lookup tables of the reference SMAA (Jorge Jimenez et al., MIT),
# pinned in third_party/vendor.toml. DENG-1118.
#
# de_tp_smaa (INTERFACE): <Textures/AreaTex.h> (areaTexBytes, 160 x 560 R8G8) and
# <Textures/SearchTex.h> (searchTexBytes, 64 x 16 R8), as SYSTEM includes. Data only: each header
# defines a `static const unsigned char` array, so include each one in a single TU (the renderer's
# src/render/post/smaa.c), which uploads them to the GPU.
add_library(de_tp_smaa INTERFACE)
target_include_directories(de_tp_smaa SYSTEM INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
set_target_properties(de_tp_smaa PROPERTIES FOLDER "dengine/third_party")

# Smoke test, built with the engine's strict flags: the tables compile in engine code and have the
# sizes the renderer expects. CTest entries: de_tp_smoke_smaa.<test>.
de_add_test(NAME de_tp_smoke_smaa
    SOURCES smoke/smoke_smaa.c
    LIBS de_tp_smaa
    LABELS unit third_party)
