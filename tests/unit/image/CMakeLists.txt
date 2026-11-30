# tests/unit/image: unit tests of module `image` (de_image, DENG-936, PFL-R87). Headless: the
# decode, limit, downscale and mip tests need no GPU; test_image_gpu.c uses the null device.
# data/ holds the small fixtures that make_fixtures.py writes (mounted as imgfixtures:/).
de_add_test(NAME image SOURCES test_image.c LIBS de_image de_platform)
if(TARGET test_image)
    target_include_directories(test_image PRIVATE "${DE_ROOT_DIR}/src")
    target_compile_definitions(test_image PRIVATE
        "DE_IMAGE_DATA_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/data\"")
    if(WIN32)
        target_compile_definitions(test_image PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
endif()

# DENG-989: PNG encode (headless; the file test writes under the build tree).
de_add_test(NAME image_encode SOURCES test_image_encode.c LIBS de_image de_platform)
if(TARGET test_image_encode)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test_image_encode_tmp")
    target_compile_definitions(test_image_encode PRIVATE
        "DE_IMAGE_ENCODE_TMP_DIR=\"${CMAKE_CURRENT_BINARY_DIR}/test_image_encode_tmp\"")
endif()

if(DE_HAS_GPU)
    de_add_test(NAME image_gpu SOURCES test_image_gpu.c LIBS de_image de_gpu de_platform)
    if(TARGET test_image_gpu)
        target_include_directories(test_image_gpu PRIVATE "${DE_ROOT_DIR}/src")
    endif()
endif()
