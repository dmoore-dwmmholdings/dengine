# src/image: runtime decode of user PNG and JPEG images (DENG-936, PFL-R87). Public API:
# include/dengine/de_image.h. Decoding uses the vendored stb_image (third_party/stb, the same
# decoder the cooker uses), so ship builds need no new library. image_gpu.c creates the GPU texture
# when the gpu module is built (DE_HAS_GPU); without it de_image_texture_create returns
# DE_ERR_UNSUPPORTED.
de_add_module(NAME image LAYER content
    SOURCES image_decode.c image_orient.c image_resize.c image_gpu.c image_encode.c
    DEPS core platform
    OPTIONAL_DEPS gpu
    LIBS de_tp_stb)
