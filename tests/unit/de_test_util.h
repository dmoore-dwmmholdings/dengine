/*
 * de_test_util.h: generic helpers that several tests used to copy (DENG-1426). Test-only.
 *
 * Every function is static inline and keeps the exact algorithm of the copies it replaces, so a
 * seeded sequence or a checksum does not change. A test that needs a different variant (another
 * generator, another hash) keeps its own helper under its own name. Include after "de_test.h".
 */
#ifndef DE_TEST_UTIL_H
#define DE_TEST_UTIL_H

#include <dengine/de_math.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef _WIN32
#include <dirent.h>
#include <unistd.h>

/** Remove a file, or a directory and everything under it. Missing paths are ignored. */
static inline void rm_tree(const char *path) {
    DIR *dir = opendir(path);
    if (dir == NULL) {
        (void)unlink(path);
        return;
    }
    struct dirent *e;
    char p[1024];
    while ((e = readdir(dir)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        snprintf(p, sizeof p, "%s/%s", path, e->d_name);
        rm_tree(p);
    }
    closedir(dir);
    (void)rmdir(path);
}
#endif

/** xorshift64 step (13, 7, 17). Returns the new state. */
static inline uint64_t rng_next(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

/** FNV-1a 64-bit over a byte range. Seed the first call with 0xcbf29ce484222325. */
static inline uint64_t fnv(uint64_t h, const void *data, size_t size) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < size; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

/** Uniform f32 in [lo, hi) from a de_rng stream. */
static inline f32 rnd(de_rng *r, f32 lo, f32 hi) {
    return lo + (hi - lo) * de_rng_f32(r);
}

#endif /* DE_TEST_UTIL_H */
