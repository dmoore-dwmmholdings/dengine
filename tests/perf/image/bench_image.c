/* bench_image.c — runtime image decode and upload timing (DENG-936, toward PFL-R87.AC1).
 *
 *     bench_image [--quick] [--size N] [--runs K]
 *
 * Writes a photo-like N x N RGBA PNG in memory (stb_image_write), then times de_image_decode,
 * de_image_texture_create on the null GPU device (staging write and command recording, no driver),
 * and the two together, the best of K runs each. With --quick (the CTest entry `perf.image`) the
 * image is 256 x 256 and only the results are checked. The 4096 x 4096 run is the CTest entry
 * `bench.image` (label bench; DE_IMAGE_BENCH=ON only), which prints the times and fails when the
 * decode and upload together take more than the --budget-ms limit. AC1 itself is an A14 device
 * figure; a host number is a lower bound only. */
#include <dengine/de_image.h>
#include <dengine/de_platform.h>

#include <stb_image_write.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct mem_out {
    u8 *data;
    size_t size, cap;
} mem_out;

static void write_cb(void *ctx, void *data, int n) {
    mem_out *m = (mem_out *)ctx;
    if (m->size + (size_t)n > m->cap) {
        size_t cap = m->cap ? m->cap * 2u : 1u << 20;
        while (cap < m->size + (size_t)n)
            cap *= 2u;
        u8 *p = (u8 *)realloc(m->data, cap);
        if (p == NULL)
            abort();
        m->data = p;
        m->cap = cap;
    }
    memcpy(m->data + m->size, data, (size_t)n);
    m->size += (size_t)n;
}

/* Smooth gradients plus a little noise: compresses like a photo, not like a flat fill. */
static u8 *make_pixels(u32 n) {
    u8 *px = (u8 *)malloc((size_t)n * n * 4u);
    u32 seed = 1u;
    for (u32 y = 0; y < n; ++y)
        for (u32 x = 0; x < n; ++x) {
            seed = seed * 1664525u + 1013904223u;
            u8 *p = px + 4u * ((size_t)y * n + x);
            u32 noise = (seed >> 28) & 7u;
            p[0] = (u8)((x * 255u / n + noise) & 255u);
            p[1] = (u8)((y * 255u / n + noise) & 255u);
            p[2] = (u8)(((x + y) * 127u / n + noise) & 255u);
            p[3] = 255;
        }
    return px;
}

static double ms_since(u64 t0) {
    return (double)(de_time_now_ns() - t0) / 1e6;
}

int main(int argc, char **argv) {
    u32 n = 4096u, runs = 3u;
    double budget = 0.0;
    bool quick = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--quick") == 0)
            quick = true;
        else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc)
            n = (u32)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--runs") == 0 && i + 1 < argc)
            runs = (u32)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--budget-ms") == 0 && i + 1 < argc)
            budget = strtod(argv[++i], NULL);
    }
    if (quick) {
        n = 256u;
        runs = 1u;
    }
    if (n == 0u || runs == 0u)
        return 2;

    u8 *px = make_pixels(n);
    mem_out png = {0};
    stbi_write_png_compression_level = 6;
    if (!stbi_write_png_to_func(write_cb, &png, (int)n, (int)n, 4, px, (int)n * 4)) {
        fprintf(stderr, "bench_image: PNG encode failed\n");
        return 1;
    }

    de_gpu_device *gpu = NULL;
#if DE_HAS_GPU
    if (de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_NULL}, &gpu) != DE_OK)
        gpu = NULL;
#endif

    double best_dec = 1e30, best_up = 1e30, best_mip = 1e30;
    int fail = 0;
    for (u32 k = 0; k < runs; ++k) {
        de_image img;
        u64 t0 = de_time_now_ns();
        de_result r = de_image_decode(png.data, png.size, NULL, &img);
        double dec = ms_since(t0);
        if (r != DE_OK || img.width != n || memcmp(img.pixels, px, (size_t)n * n * 4u) != 0) {
            fprintf(stderr, "bench_image: decode failed or differs (%d)\n", (int)r);
            fail = 1;
            de_image_free(&img);
            break;
        }
        best_dec = dec < best_dec ? dec : best_dec;
        if (gpu != NULL) {
            de_gpu_texture t;
            t0 = de_time_now_ns();
            r = de_image_texture_create(gpu, &img, NULL, &t);
            double up = ms_since(t0);
            if (r != DE_OK)
                fail = 1;
            else
                de_gpu_texture_destroy(gpu, t);
            best_up = up < best_up ? up : best_up;
            t0 = de_time_now_ns();
            r = de_image_texture_create(gpu, &img, &(de_image_texture_desc){.mips = true}, &t);
            double mip = ms_since(t0);
            if (r != DE_OK)
                fail = 1;
            else
                de_gpu_texture_destroy(gpu, t);
            best_mip = mip < best_mip ? mip : best_mip;
        }
        de_image_free(&img);
    }

    printf("bench_image: %ux%u RGBA PNG, %zu bytes, best of %u\n", n, n, png.size, runs);
    printf("  decode                     %8.2f ms\n", best_dec);
    if (gpu != NULL) {
        printf("  upload (null GPU, no mips) %8.2f ms\n", best_up);
        printf("  upload (null GPU, mips)    %8.2f ms\n", best_mip);
        printf("  decode + upload            %8.2f ms\n", best_dec + best_up);
    }
    if (!fail && budget > 0.0 && best_dec + (gpu != NULL ? best_up : 0.0) > budget) {
        printf("bench_image: over the budget of %.1f ms\n", budget);
        fail = 1;
    }
#if DE_HAS_GPU
    if (gpu != NULL)
        de_gpu_device_destroy(gpu);
#endif
    free(png.data);
    free(px);
    return fail;
}
