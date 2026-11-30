# tests/fuzz/image: fuzz target of the runtime image decoder (DENG-936, PFL-R87.AC2). Unlike
# tests/fuzz/import, this runs in every build (the decoder ships), not only tools builds.
de_add_fuzz_target(NAME image_decode SOURCES fuzz_image_decode.c LIBS de_image de_platform
                   CORPUS corpus DICT ../import/dict/image.dict)
if(TARGET fuzz_image_decode)
    target_include_directories(fuzz_image_decode PRIVATE "${DE_ROOT_DIR}/src")
endif()
