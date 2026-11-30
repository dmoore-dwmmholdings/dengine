/*
 * fuzz_backup_parse: the backup parsers (DENG-992, DBE-R38) on untrusted bytes.
 *
 * The first byte selects the parser; the rest is the input:
 *   0  de_backend_backup_config_parse (the operator's TOML)
 *   1  de__backup_decrypt              (a backup file, with a fixed key)
 *   2  de_backend_backup_key_parse     (a key file)
 * Besides "no crash, no sanitizer report", each result is checked; a broken check aborts.
 */
#include "de_fuzz.h"

#include "backend/backend_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const u8 k_key[32] = {7, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9, 7, 9, 3,
                             2, 3, 8, 4, 6, 2, 6, 4, 3, 3, 8, 3, 2, 7, 9, 5};

static void check(int ok, const char *what) {
    if (ok)
        return;
    fprintf(stderr, "fuzz_backup_parse: %s\n", what);
    abort();
}

static void fuzz_config(const u8 *p, size_t n) {
    de_backend_backup_config c;
    const de_result r = de_backend_backup_config_parse((const char *)p, n, "fuzz", &c);
    de_error_clear();
    if (r != DE_OK) {
        check(r == DE_ERR_PARSE || r == DE_ERR_NOT_FOUND || r == DE_ERR_INVALID_ARGUMENT,
              "unexpected config result");
        return;
    }
    check(c.destination_count >= 1 && c.destination_count <= DE_BACKEND_BACKUP_DESTINATIONS_MAX,
          "destination count");
    check(c.database[0] != '\0' && c.work_dir[0] != '\0', "empty path");
    check(c.interval_minutes >= 5 && c.interval_minutes <= 1440, "interval range");
    check(c.keep_all_hours <= c.retention_days * 24u, "keep_all_hours over retention");
}

typedef struct cursor {
    const u8 *p;
    size_t n, pos;
    u64 out;
} cursor;

static size_t rd(void *user, u8 *buf, size_t cap) {
    cursor *c = (cursor *)user;
    size_t k = c->n - c->pos;
    if (k > cap)
        k = cap;
    memcpy(buf, c->p + c->pos, k);
    c->pos += k;
    return k;
}

static bool wr(void *user, const u8 *buf, size_t len) {
    (void)buf;
    ((cursor *)user)->out += len;
    return true;
}

static void fuzz_decrypt(const u8 *p, size_t n) {
    cursor in = {p, n, 0, 0}, out = {NULL, 0, 0, 0};
    u64 plain = 0;
    const de_result r = de__backup_decrypt(k_key, rd, &in, wr, &out, &plain);
    de_error_clear();
    if (r != DE_OK) {
        check(r == DE_ERR_PARSE || r == DE_ERR_IO || r == DE_ERR_UNSUPPORTED, "unexpected result");
        return;
    }
    check(plain == out.out, "plain byte count");
    check(plain < n, "more plain bytes than input");
}

static void fuzz_key(const u8 *p, size_t n) {
    u8 key[32];
    de_str s = {(const char *)p, n};
    const de_result r = de_backend_backup_key_parse(s, key);
    de_error_clear();
    check(r == DE_OK || r == DE_ERR_INVALID_ARGUMENT, "unexpected key result");
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1)
        return 0;
    switch (data[0] % 3) {
    case 0: fuzz_config(data + 1, size - 1); break;
    case 1: fuzz_decrypt(data + 1, size - 1); break;
    default: fuzz_key(data + 1, size - 1); break;
    }
    return 0;
}
