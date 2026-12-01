/* de_image.h — runtime decode of user PNG and JPEG images (DENG-936, PFL-R87, PFL-R9) and PNG
 * encode (DENG-989).
 * SPEC.md §11.6, §12.1.
 *
 * Cooked textures (de_texture.h) come from the cooker. This header is for images that arrive at
 * run time, in a ship build, from the user or the network: a photo, an avatar, a screenshot. It
 * decodes PNG and JPEG from memory or from a virtual path into tightly packed RGBA8, can shrink
 * the result to a maximum size, and can create a sampled GPU texture from it without the cooker:
 *
 *     de_image img;
 *     DE_TRY(de_image_decode_file("user:/avatar.png",
 *                                 &(de_image_decode_desc){.max_size = 1024}, &img));
 *     de_gpu_texture tex;
 *     de_result r = de_image_texture_create(gpu, &img, &(de_image_texture_desc){.mips = true,
 *                                                                              .name = "avatar"},
 *                                           &tex);
 *     de_image_free(&img);
 *
 * Input is untrusted. Every call checks the input size, the dimensions in the header and the
 * decoded size against de_image_limits before it allocates, and every size computation is
 * overflow-checked. A truncated, corrupt or hostile file gives DE_ERR_PARSE or
 * DE_ERR_UNSUPPORTED with a message (de_error_last), never a crash (PFL-R87.AC2; fuzz target
 * tests/fuzz/image). The pixels are not colour-managed: an embedded ICC profile and the PNG gamma
 * chunk are ignored. 16-bit PNGs are reduced to 8 bits.
 *
 * JPEG orientation (DENG-948, PFL-R87): the EXIF Orientation tag (APP1, tag 0x0112, both byte
 * orders) is read with bounds checks and all 8 orientations are applied to the decoded RGBA8
 * before any downscale, so a phone photo comes out upright. de_image.width and height are the
 * upright size (they swap for orientations 5 to 8); source_width and source_height stay the size
 * in the file. de_image_decode_desc.keep_orientation turns this off. A missing, damaged or
 * out-of-range tag means orientation 1 (no change). PNG has no orientation.
 *
 * Threads: every function may be called from any thread, and several threads may decode at once
 * (no global state). de_image_texture_create records and submits its own command list on
 * DE_QUEUE_GRAPHICS; de_gpu allows that from any thread while the device is alive. The decoder
 * (stb_image) uses the C heap for its working memory; the decoded image comes from the given
 * allocator.
 */
#ifndef DE_IMAGE_H
#define DE_IMAGE_H
#include "de_base.h"
#include "de_memory.h"
#include "de_gpu.h"
DE_EXTERN_C_BEGIN

/** Defaults of de_image_limits (a field of 0 takes its default). */
#define DE_IMAGE_DEFAULT_MAX_INPUT_BYTES   (64ull << 20)  /**< 64 MiB of encoded file */
#define DE_IMAGE_DEFAULT_MAX_DIMENSION     16384u         /**< per side; the common GPU limit */
#define DE_IMAGE_DEFAULT_MAX_DECODED_BYTES (256ull << 20) /**< 256 MiB of RGBA8 (8192 x 8192) */

/**
 * Hard limits for untrusted input. `(de_image_limits){0}` gives the defaults above. A file over
 * a limit is refused with DE_ERR_UNSUPPORTED before anything large is allocated.
 *
 * `max_decoded_bytes` limits width * height * 4, the RGBA8 image at its source size. The decoder
 * needs working memory on top of that while it runs: up to about twice as much again for a 16-bit
 * PNG, about as much again for a baseline JPEG, and up to about three times as much for a
 * progressive JPEG (it keeps every coefficient until the last scan).
 */
typedef struct de_image_limits {
    u64 max_input_bytes;   /**< encoded bytes; 0 = DE_IMAGE_DEFAULT_MAX_INPUT_BYTES */
    u32 max_dimension;     /**< width and height; 0 = DE_IMAGE_DEFAULT_MAX_DIMENSION */
    u64 max_decoded_bytes; /**< 0 = DE_IMAGE_DEFAULT_MAX_DECODED_BYTES */
} de_image_limits;

/** The encoded format, from the file's signature (not its name). */
typedef enum de_image_format {
    DE_IMAGE_FORMAT_UNKNOWN = 0,
    DE_IMAGE_FORMAT_PNG,
    DE_IMAGE_FORMAT_JPEG
} de_image_format;

/** What de_image_probe reads from the header, without decoding the pixels. */
typedef struct de_image_info {
    de_image_format format;
    u32 width, height;
    u32 channels; /**< in the file: 1 grey, 2 grey + alpha, 3 RGB, 4 RGBA */
    bool sixteen_bit;
    /** The EXIF orientation in the file, 1 to 8 (see de_image.orientation); 1 when there is none
     * or the tag is damaged. Always 1 for PNG. width and height are the sizes in the file. */
    u32 orientation;
} de_image_info;

/** de_image_decode() parameters. `(de_image_decode_desc){0}` decodes at full size. */
typedef struct de_image_decode_desc {
    de_image_limits limits;
    /**
     * 0 = keep the source size. Otherwise, when the longer side is larger than this, the image is
     * shrunk (de_image_downscale) so the longer side is `max_size`, with the aspect ratio kept.
     * The limits still apply to the source size.
     */
    u32 max_size;
    /** false (default) = apply the JPEG EXIF orientation. true = keep the pixels as stored in the
     * file (de_image.orientation is then 1). */
    bool keep_orientation;
    /** For the pixels; NULL = de_heap_allocator(). Must be thread-safe if used from several
     * threads, and outlive the image. */
    const de_allocator *allocator;
} de_image_decode_desc;

/**
 * A decoded image: `width * height` RGBA8 texels, rows top to bottom with no padding, colour in
 * the file's encoding (sRGB for almost every PNG and JPEG) and straight (not premultiplied)
 * alpha. Opaque formats get alpha 255. Free it with de_image_free.
 */
typedef struct de_image {
    u32 width, height;               /**< the size of `pixels` (after orientation and downscale) */
    u32 source_width, source_height; /**< the size in the file, before orientation */
    de_image_format format;
    bool has_alpha;                /**< some texel has alpha below 255 */
    /** The EXIF orientation that was applied to `pixels`, 1 to 8 (1 = none: no tag, a PNG, or
     * keep_orientation). 2 mirror horizontally, 3 rotate 180, 4 mirror vertically, 5 transpose,
     * 6 rotate 90 clockwise, 7 transverse, 8 rotate 90 counter-clockwise (the EXIF values; the
     * stored image is shown upright by this transform). */
    u32 orientation;
    u8 *pixels;                    /**< `size` bytes */
    u64 size;                      /**< width * height * 4 */
    const de_allocator *allocator; /**< owns `pixels` */
} de_image;

/** The signature of `data`: PNG, JPEG or UNKNOWN. Reads at most 8 bytes. NULL gives UNKNOWN. */
DE_API de_image_format de_image_sniff(const void *data, u64 size);

/**
 * Reads the format, size and channel count from the header. Checks the input size and the
 * dimensions against `limits` (NULL = defaults) but not the pixel data.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL `data` or `out`); DE_ERR_PARSE (not a PNG or
 *         JPEG, or a damaged header); DE_ERR_UNSUPPORTED (over a limit).
 */
DE_API de_result de_image_probe(const void *data, u64 size, const de_image_limits *limits,
                                de_image_info *out);

/**
 * Decodes a PNG or JPEG in memory into RGBA8. `desc` NULL = defaults. `*out` is zeroed first and
 * stays zeroed on failure; `data` is not kept.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT; DE_ERR_PARSE (not a PNG or JPEG, truncated or
 *         corrupt); DE_ERR_UNSUPPORTED (over a limit); DE_ERR_OUT_OF_MEMORY.
 */
DE_API de_result de_image_decode(const void *data, u64 size, const de_image_decode_desc *desc,
                                 de_image *out);

/**
 * Like de_image_decode, for the file at virtual path `vpath` (de_file_open). The file size is
 * checked against `max_input_bytes` before it is read.
 * @return as de_image_decode, and DE_ERR_NOT_FOUND / DE_ERR_IO from the file system.
 */
DE_API de_result de_image_decode_file(const char *vpath, const de_image_decode_desc *desc,
                                      de_image *out);

/**
 * Shrinks `src` so that its longer side is `max_size` (aspect ratio kept, each side at least 1)
 * into a new image `*out` from `a` (NULL = de_heap_allocator()). An image that already fits is
 * copied. The filter is an exact area average (box coverage) in linear light with
 * alpha-weighted colour, so an sRGB photo keeps its brightness and transparent texels do not
 * bleed their colour into the edge. `src` and `out` must differ.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL, an empty image, `max_size` 0);
 *         DE_ERR_OUT_OF_MEMORY.
 */
DE_API de_result de_image_downscale(const de_image *src, u32 max_size, const de_allocator *a,
                                    de_image *out);

/** Frees the pixels of `img` and zeroes it. NULL and a zeroed image are ignored. */
DE_API void de_image_free(de_image *img);

/** de_image_texture_create() parameters. `(de_image_texture_desc){0}`: sRGB, one mip. */
typedef struct de_image_texture_desc {
    /** false = DE_FMT_RGBA8_SRGB (colour); true = DE_FMT_RGBA8_UNORM (masks, data). */
    bool linear;
    /** Build the full mip chain (at most DE_GPU_MAX_MIPS) on the CPU: 2x2 averages in linear
     * light with alpha-weighted colour (an exact area average for odd sizes). */
    bool mips;
    /** Usage bits added to DE_USAGE_SAMPLED | DE_USAGE_COPY_DST (e.g. DE_USAGE_COPY_SRC). */
    u32 extra_usage;
    const char *name; /**< debug name, copied; NULL = "de_image" */
    /** Optional: set to `signal_value` when the upload has finished on the GPU. */
    de_gpu_fence signal;
    u64 signal_value;
} de_image_texture_desc;

/**
 * Creates a 2D texture from `img`, uploads it (and its mips) and leaves it in
 * DE_ACCESS_SHADER_READ. The upload is one command list submitted to DE_QUEUE_GRAPHICS: work
 * submitted to that queue after this call returns sees the texels; work on other queues waits on
 * `desc->signal`. The staging buffer is released by the device when the GPU is done. `img` can
 * be freed as soon as the call returns. Any thread. Destroy the texture with
 * de_gpu_texture_destroy.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL, an empty image, bad usage); DE_ERR_OUT_OF_MEMORY
 *         and the de_gpu errors; DE_ERR_UNSUPPORTED in builds without a GPU module (DE_HEADLESS).
 */
DE_API de_result de_image_texture_create(de_gpu_device *gpu, const de_image *img,
                                         const de_image_texture_desc *desc, de_gpu_texture *out);

/* ---- PNG encode (DENG-989) ------------------------------------------------------------------ */

/** The pixel layout given to the PNG encoder. */
typedef enum de_image_pixels {
    DE_IMAGE_PIXELS_RGBA8 = 1, /**< 4 bytes per texel: R, G, B, A (straight alpha) */
    DE_IMAGE_PIXELS_RGB8  = 2  /**< 3 bytes per texel: R, G, B */
} de_image_pixels;

/** Largest raw pixel data (height * row bytes) the encoder accepts: 1 GiB. */
#define DE_IMAGE_ENCODE_MAX_BYTES (1ull << 30)

/** PNG encode parameters. `(de_image_encode_desc){0}`: tight rows, heap allocator. */
typedef struct de_image_encode_desc {
    /** Bytes from the start of one row to the next. 0 = tight (width * bytes per texel). Must be
     * at least the tight size. */
    u64 row_pitch;
    /** For the encoded bytes (de_image_encode_png only); NULL = de_heap_allocator(). */
    const de_allocator *allocator;
} de_image_encode_desc;

/** An encoded PNG in memory. Free it with de_image_png_free. */
typedef struct de_image_png {
    u8 *data;                      /**< `size` bytes */
    u64 size;
    const de_allocator *allocator; /**< owns `data` */
} de_image_png;

/**
 * Encodes `width * height` texels in layout `fmt` (rows top to bottom) as an 8-bit PNG, RGBA or
 * RGB colour type. The colour is stored as given (the encoder does no colour conversion and
 * writes no gamma or ICC chunk). `*out` is zeroed first and stays zeroed on failure; `pixels`
 * is not kept. `desc` NULL = defaults. Any thread; no global state is changed.
 * @return DE_OK; DE_ERR_INVALID_ARGUMENT (NULL `pixels` or `out`, zero or oversized size, bad
 *         `fmt`, `row_pitch` below the tight row size); DE_ERR_UNSUPPORTED (raw data over
 *         DE_IMAGE_ENCODE_MAX_BYTES); DE_ERR_OUT_OF_MEMORY.
 */
DE_API de_result de_image_encode_png(const void *pixels, u32 width, u32 height, de_image_pixels fmt,
                                     const de_image_encode_desc *desc, de_image_png *out);

/**
 * Like de_image_encode_png, written to the file at virtual path `vpath` (de_file_write_all_atomic:
 * the file appears whole or not at all). `desc->allocator` is used for the scratch buffer.
 * @return as de_image_encode_png (NULL `vpath` is DE_ERR_INVALID_ARGUMENT), and the file-system
 *         errors (DE_ERR_IO, ...).
 */
DE_API de_result de_image_encode_png_file(const char *vpath, const void *pixels, u32 width,
                                          u32 height, de_image_pixels fmt,
                                          const de_image_encode_desc *desc);

/** Frees the bytes of `png` and zeroes it. NULL and a zeroed value are ignored. */
DE_API void de_image_png_free(de_image_png *png);

DE_EXTERN_C_END
#endif /* DE_IMAGE_H */
