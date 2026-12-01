/* backup.c: encrypted backups and single-tenant restore (DENG-992, Disegno DBE-R38).
 *
 * One backup is one consistent copy of the whole database, taken with the SQLite online backup
 * API through a separate read-only connection. sqlite3_backup_step(-1) copies every page inside
 * one read transaction, so writers keep going (WAL) and the copy is the state at one commit
 * (DBE-R38.AC2). The blob store (content_blob, DENG-991) and the audit log (audit_log, DENG-957)
 * live in that database, so every backup holds them too: the hourly schedule covers the daily
 * blob and audit backup of the spec.
 *
 * Steps of a run: copy into `work_dir` (a private directory of the service account), run
 * PRAGMA integrity_check on the copy, encrypt it into every destination (the second disk and the
 * off-site copy) as `<prefix>-YYYYMMDDTHHMMSSZ.debk`, then delete the plain copy. A destination
 * file is written as `.part` and renamed, so a cut run never leaves a file that looks complete.
 *
 * File format (all integers little-endian):
 *   header  "DEBACKUP" | u32 version (1) | 24-byte random nonce               (36 bytes)
 *   record  u32 plain length (1..65536) | u8 flags (1 = last) | cipher | 16-byte MAC
 * Records are Monocypher's authenticated stream (XChaCha20-Poly1305, rekeyed per record), with
 * the file header and the record header as associated data. A changed, reordered, dropped or
 * cut record, extra bytes after the last record, or a wrong key all fail with DE_ERR_PARSE.
 *
 * Retention: every backup is kept for `keep_all_hours`; after that only the first backup of each
 * UTC day is kept, up to `retention_days` (30 by default, DBE-R38).
 *
 * Single-tenant restore (DBE-R38.AC3) builds a new database with the whole schema and only one
 * tenant's rows: a table with a `tenant` column keeps that tenant's rows; the account store keeps
 * only the accounts the tenant's rows name; deployment-only tables (operators, refresh tokens,
 * challenges, the sign-in audit, audit anchors) stay empty. A table that has no `tenant` column
 * and no rule here fails the restore, so a new module cannot leak another tenant's data into
 * staging by default.
 *
 * Restore objectives (DENG-996, DBE-R47): the RPO is 1 h, so interval_minutes is at most 60
 * (default 55 with a `tick` every 5 minutes) and status reports whether every destination holds a
 * backup inside it. Every restore, full or single-tenant, ends with a consistency check: each
 * account reference in the restored database names an account in the restored account store.
 * The RTO (4 h to a new server) is met by the runbook in tools/backend_service/README.md. */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* fileno under -std=c11 */
#endif
#define _CRT_SECURE_NO_WARNINGS /* fopen, getenv */
#include "backend_internal.h"

#include "core/de_toml_internal.h"

#include <monocypher.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <io.h>
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define BK_MAGIC        "DEBACKUP"
#define BK_VERSION      1u
#define BK_HEADER       36u
#define BK_RECORD_HEAD  5u
#define BK_MAC          16u
#define BK_CHUNK        65536u
#define BK_SUFFIX       ".debk"
#define BK_STAMP_LEN    16u /* YYYYMMDDTHHMMSSZ */

/* ---------- small helpers ---------- */

static void put_u32(u8 *p, u32 v) {
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

static u32 get_u32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static bool path_join(char *out, size_t cap, const char *dir, const char *name) {
    const size_t dl = strlen(dir);
    const bool sep = dl > 0 && (dir[dl - 1] == '/' || dir[dl - 1] == '\\');
    const int n = snprintf(out, cap, "%s%s%s", dir, sep ? "" : "/", name);
    return n > 0 && (size_t)n < cap;
}

static bool file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    fclose(f);
    return true;
}

static bool dir_exists(const char *path) {
#if defined(_WIN32)
    const DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

/* Removes a SQLite database file and its side files. */
static void remove_db_files(const char *path) {
    char side[DE_BACKEND_BACKUP_PATH_MAX + 16];
    (void)remove(path);
    static const char *const ext[] = {"-journal", "-wal", "-shm"};
    for (u32 i = 0; i < 3; ++i) {
        snprintf(side, sizeof side, "%s%s", path, ext[i]);
        (void)remove(side);
    }
}

static bool flush_close(FILE *f) {
    bool ok = fflush(f) == 0;
#if defined(_WIN32)
    ok = ok && _commit(_fileno(f)) == 0;
#else
    ok = ok && fsync(fileno(f)) == 0;
#endif
    return (fclose(f) == 0) && ok;
}

/* ---------- time stamps (UTC, no locale or time zone) ---------- */

/* Howard Hinnant's days_from_civil and its inverse. */
static i64 days_from_civil(i64 y, u32 m, u32 d) {
    y -= m <= 2;
    const i64 era = (y >= 0 ? y : y - 399) / 400;
    const u32 yoe = (u32)(y - era * 400);
    const u32 doy = (153u * (m + (m > 2 ? (u32)-3 : 9u)) + 2u) / 5u + d - 1u;
    const u32 doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (i64)doe - 719468;
}

static void civil_from_days(i64 z, i64 *y, u32 *m, u32 *d) {
    z += 719468;
    const i64 era = (z >= 0 ? z : z - 146096) / 146097;
    const u32 doe = (u32)(z - era * 146097);
    const u32 yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    const u32 doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const u32 mp = (5u * doy + 2u) / 153u;
    *d = doy - (153u * mp + 2u) / 5u + 1u;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (i64)yoe + era * 400 + (*m <= 2);
}

static void stamp_of(i64 t, char out[BK_STAMP_LEN + 1]) {
    i64 days = t / 86400, rem = t % 86400;
    if (rem < 0) {
        rem += 86400;
        days -= 1;
    }
    i64 y;
    u32 m, d;
    civil_from_days(days, &y, &m, &d);
    snprintf(out, BK_STAMP_LEN + 1, "%04u%02u%02uT%02u%02u%02uZ", (unsigned)(y % 10000),
             (unsigned)m, (unsigned)d, (unsigned)(rem / 3600), (unsigned)(rem / 60 % 60),
             (unsigned)(rem % 60));
}

static bool digits(const char *s, u32 n, u32 *out) {
    u32 v = 0;
    for (u32 i = 0; i < n; ++i) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        v = v * 10 + (u32)(s[i] - '0');
    }
    *out = v;
    return true;
}

static bool parse_stamp(const char *s, i64 *out) {
    u32 y, mo, d, h, mi, se;
    if (!digits(s, 4, &y) || !digits(s + 4, 2, &mo) || !digits(s + 6, 2, &d) || s[8] != 'T' ||
        !digits(s + 9, 2, &h) || !digits(s + 11, 2, &mi) || !digits(s + 13, 2, &se) ||
        s[15] != 'Z')
        return false;
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 59)
        return false;
    *out = days_from_civil(y, mo, d) * 86400 + (i64)h * 3600 + (i64)mi * 60 + se;
    return true;
}

/* The time of `<prefix>-<stamp>.debk`, or false for any other name. */
static bool backup_time_of(const char *name, const char *prefix, i64 *out) {
    const size_t pl = strlen(prefix), nl = strlen(name);
    if (nl != pl + 1 + BK_STAMP_LEN + strlen(BK_SUFFIX) || strncmp(name, prefix, pl) != 0 ||
        name[pl] != '-' || strcmp(name + pl + 1 + BK_STAMP_LEN, BK_SUFFIX) != 0)
        return false;
    return parse_stamp(name + pl + 1, out);
}

/* ---------- directory listing ---------- */

typedef bool (*dir_fn)(const char *name, void *user);

static de_result list_dir(const char *dir, dir_fn fn, void *user) {
#if defined(_WIN32)
    char pattern[DE_BACKEND_BACKUP_PATH_MAX + 8];
    if (!path_join(pattern, sizeof pattern, dir, "*"))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "backup: path too long: %s", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return DE_FAIL(DE_ERR_IO, "backup: cannot list %s", dir);
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !fn(fd.cFileName, user))
            break;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    if (!d)
        return DE_FAIL(DE_ERR_IO, "backup: cannot list %s", dir);
    for (struct dirent *e = readdir(d); e; e = readdir(d)) {
        if (!fn(e->d_name, user))
            break;
    }
    closedir(d);
#endif
    return DE_OK;
}

/* ---------- operator config ---------- */

static bool key_is(const toml_datum_t *tab, int32_t i, const char *name) {
    return strcmp(tab->u.tab.key[i], name) == 0;
}

static de_result cfg_fail(const char *src, const char *key, const char *what) {
    return DE_FAIL(DE_ERR_PARSE, "%s: backup.%s %s", src, key, what);
}

static de_result cfg_path(const char *src, const char *key, const toml_datum_t *v, char *out) {
    if (v->type != TOML_STRING || v->u.str.len < 1 ||
        (size_t)v->u.str.len >= DE_BACKEND_BACKUP_PATH_MAX)
        return cfg_fail(src, key, "must be a path of 1 to 511 bytes");
    for (int32_t i = 0; i < v->u.str.len; ++i) {
        if ((unsigned char)v->u.str.ptr[i] < 0x20)
            return cfg_fail(src, key, "must not hold control characters");
    }
    memcpy(out, v->u.str.ptr, (size_t)v->u.str.len);
    out[v->u.str.len] = '\0';
    return DE_OK;
}

static de_result cfg_int(const char *src, const char *key, const toml_datum_t *v, i64 lo, i64 hi,
                         u32 *out) {
    if (v->type != TOML_INT64 || v->u.int64 < lo || v->u.int64 > hi) {
        char what[96];
        snprintf(what, sizeof what, "must be an integer from %lld to %lld", (long long)lo,
                 (long long)hi);
        return cfg_fail(src, key, what);
    }
    *out = (u32)v->u.int64;
    return DE_OK;
}

static bool prefix_ok(const char *s, size_t n) {
    if (n < 1 || n > DE_BACKEND_BACKUP_PREFIX_MAX)
        return false;
    for (size_t i = 0; i < n; ++i) {
        const char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static de_result cfg_table(const char *src, const toml_datum_t *b, de_backend_backup_config *c) {
    bool have_db = false, have_work = false;
    for (int32_t i = 0; i < b->u.tab.size; ++i) {
        const toml_datum_t *v = &b->u.tab.value[i];
        if (key_is(b, i, "database")) {
            DE_TRY(cfg_path(src, "database", v, c->database));
            have_db = true;
        } else if (key_is(b, i, "work_dir")) {
            DE_TRY(cfg_path(src, "work_dir", v, c->work_dir));
            have_work = true;
        } else if (key_is(b, i, "destinations")) {
            if (v->type != TOML_ARRAY || v->u.arr.size < 1 ||
                v->u.arr.size > (int32_t)DE_BACKEND_BACKUP_DESTINATIONS_MAX)
                return cfg_fail(src, "destinations", "must be an array of 1 to 4 paths");
            for (int32_t j = 0; j < v->u.arr.size; ++j)
                DE_TRY(cfg_path(src, "destinations", &v->u.arr.elem[j], c->destinations[j]));
            c->destination_count = (u32)v->u.arr.size;
        } else if (key_is(b, i, "prefix")) {
            if (v->type != TOML_STRING || !prefix_ok(v->u.str.ptr, (size_t)v->u.str.len))
                return cfg_fail(src, "prefix", "must match ^[a-z0-9_-]{1,32}$");
            memcpy(c->prefix, v->u.str.ptr, (size_t)v->u.str.len);
            c->prefix[v->u.str.len] = '\0';
        } else if (key_is(b, i, "interval_minutes")) {
            DE_TRY(cfg_int(src, "interval_minutes", v, 5, 60, &c->interval_minutes));
        } else if (key_is(b, i, "keep_all_hours")) {
            DE_TRY(cfg_int(src, "keep_all_hours", v, 1, 24 * 30, &c->keep_all_hours));
        } else if (key_is(b, i, "retention_days")) {
            DE_TRY(cfg_int(src, "retention_days", v, 1, 3650, &c->retention_days));
        } else {
            return DE_FAIL(DE_ERR_PARSE, "%s: unknown key backup.%s", src, b->u.tab.key[i]);
        }
    }
    if (!have_db)
        return cfg_fail(src, "database", "is required");
    if (!have_work)
        return cfg_fail(src, "work_dir", "is required");
    if (c->destination_count == 0)
        return cfg_fail(src, "destinations", "is required");
    if ((u64)c->keep_all_hours > (u64)c->retention_days * 24)
        return cfg_fail(src, "keep_all_hours", "must not exceed retention_days * 24");
    return DE_OK;
}

de_result de_backend_backup_config_parse(const char *text, size_t len, const char *source,
                                         de_backend_backup_config *out) {
    if (!out || (!text && len) || len > 0x7fffffffu)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_backup_config_parse: bad arguments");
    memset(out, 0, sizeof *out);
    const char *src = source ? source : "backup.toml";
    toml_result_t res = de__toml_parse(NULL, text ? text : "", (int)len);
    if (!res.ok) {
        const de_result r = DE_FAIL(DE_ERR_PARSE, "%s: %s", src, res.errmsg);
        de__toml_free(res);
        return r;
    }
    const toml_datum_t *top = &res.toptab;
    const toml_datum_t *b = NULL;
    for (int32_t i = 0; i < top->u.tab.size; ++i) {
        if (key_is(top, i, "backup"))
            b = &top->u.tab.value[i];
    }
    memcpy(out->prefix, "de_backend", sizeof "de_backend");
    out->interval_minutes = 55;
    out->keep_all_hours = 48;
    out->retention_days = 30;
    de_result r = DE_OK;
    if (!b)
        r = DE_FAIL(DE_ERR_NOT_FOUND, "%s: no [backup] table", src);
    else if (b->type != TOML_TABLE)
        r = cfg_fail(src, "", "must be a table");
    else
        r = cfg_table(src, b, out);
    de__toml_free(res);
    if (r != DE_OK)
        memset(out, 0, sizeof *out);
    return r;
}

de_result de_backend_backup_key_parse(de_str text, u8 key[DE_BACKEND_BACKUP_KEY_BYTES]) {
    if (!key)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "backup key: NULL out");
    while (text.len && (text.ptr[text.len - 1] == '\n' || text.ptr[text.len - 1] == '\r' ||
                        text.ptr[text.len - 1] == ' '))
        text.len--;
    if (!text.ptr || text.len != 2 * DE_BACKEND_BACKUP_KEY_BYTES)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "backup key: must be 64 hex digits");
    for (u32 i = 0; i < DE_BACKEND_BACKUP_KEY_BYTES; ++i) {
        u32 v = 0;
        for (u32 k = 0; k < 2; ++k) {
            const char c = text.ptr[2 * i + k];
            u32 n;
            if (c >= '0' && c <= '9')
                n = (u32)(c - '0');
            else if (c >= 'a' && c <= 'f')
                n = (u32)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                n = (u32)(c - 'A' + 10);
            else {
                crypto_wipe(key, DE_BACKEND_BACKUP_KEY_BYTES);
                return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "backup key: must be 64 hex digits");
            }
            v = v * 16 + n;
        }
        key[i] = (u8)v;
    }
    return DE_OK;
}

/* ---------- encrypted stream ---------- */

typedef struct bk_buf {
    u8 head[BK_RECORD_HEAD];
    u8 plain[BK_CHUNK];
    u8 next[BK_CHUNK];
    u8 cipher[BK_CHUNK];
    u8 mac[BK_MAC];
} bk_buf;

/* Reads up to `n` bytes, retrying short reads; returns the count (less only at the end). */
static size_t read_full(de__backup_read_fn rd, void *user, u8 *p, size_t n) {
    size_t got = 0;
    while (got < n) {
        const size_t k = rd(user, p + got, n - got);
        if (k == 0)
            break;
        got += k;
    }
    return got;
}

de_result de__backup_encrypt(const u8 key[32], const u8 nonce[24], de__backup_read_fn rd,
                             void *rd_user, de__backup_write_fn wr, void *wr_user) {
    bk_buf *b = (bk_buf *)malloc(sizeof *b);
    if (!b)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "backup: no memory");
    u8 header[BK_HEADER];
    memcpy(header, BK_MAGIC, 8);
    put_u32(header + 8, BK_VERSION);
    memcpy(header + 12, nonce, 24);
    de_result r = wr(wr_user, header, sizeof header) ? DE_OK
                                                     : DE_FAIL(DE_ERR_IO, "backup: write failed");
    crypto_aead_ctx ctx;
    crypto_aead_init_x(&ctx, key, nonce);
    u8 ad[BK_HEADER + BK_RECORD_HEAD];
    memcpy(ad, header, BK_HEADER);
    /* Read one chunk ahead, so the last record is known when it is written. An empty input is
     * one empty last record; otherwise every record carries 1..65536 bytes. */
    size_t have = r == DE_OK ? read_full(rd, rd_user, b->plain, BK_CHUNK) : 0;
    while (r == DE_OK) {
        const size_t next_len = have == BK_CHUNK ? read_full(rd, rd_user, b->next, BK_CHUNK) : 0;
        const bool last = next_len == 0;
        put_u32(b->head, (u32)have);
        b->head[4] = last ? 1 : 0;
        memcpy(ad + BK_HEADER, b->head, BK_RECORD_HEAD);
        crypto_aead_write(&ctx, b->cipher, b->mac, ad, sizeof ad, b->plain, have);
        if (!wr(wr_user, b->head, BK_RECORD_HEAD) || !wr(wr_user, b->cipher, have) ||
            !wr(wr_user, b->mac, BK_MAC))
            r = DE_FAIL(DE_ERR_IO, "backup: write failed");
        if (last)
            break;
        memcpy(b->plain, b->next, next_len);
        have = next_len;
    }
    crypto_wipe(&ctx, sizeof ctx);
    crypto_wipe(b, sizeof *b);
    free(b);
    return r;
}

static bool read_exact(de__backup_read_fn rd, void *user, u8 *p, size_t n) {
    return read_full(rd, user, p, n) == n;
}

de_result de__backup_decrypt(const u8 key[32], de__backup_read_fn rd, void *rd_user,
                             de__backup_write_fn wr, void *wr_user, u64 *plain_bytes) {
    if (plain_bytes)
        *plain_bytes = 0;
    u8 header[BK_HEADER];
    if (!read_exact(rd, rd_user, header, BK_HEADER) || memcmp(header, BK_MAGIC, 8) != 0)
        return DE_FAIL(DE_ERR_PARSE, "backup: not a backup file");
    if (get_u32(header + 8) != BK_VERSION)
        return DE_FAIL(DE_ERR_PARSE, "backup: unknown version %u", (unsigned)get_u32(header + 8));
    bk_buf *b = (bk_buf *)malloc(sizeof *b);
    if (!b)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "backup: no memory");
    crypto_aead_ctx ctx;
    crypto_aead_init_x(&ctx, key, header + 12);
    u8 ad[BK_HEADER + BK_RECORD_HEAD];
    memcpy(ad, header, BK_HEADER);
    de_result r = DE_OK;
    u64 total = 0;
    for (;;) {
        if (!read_exact(rd, rd_user, b->head, BK_RECORD_HEAD)) {
            r = DE_FAIL(DE_ERR_PARSE, "backup: the file is cut short");
            break;
        }
        const u32 len = get_u32(b->head);
        const u8 flags = b->head[4];
        if (len > BK_CHUNK || flags > 1 || (len == 0 && flags != 1)) {
            r = DE_FAIL(DE_ERR_PARSE, "backup: bad record header");
            break;
        }
        if (!read_exact(rd, rd_user, b->cipher, len) || !read_exact(rd, rd_user, b->mac, BK_MAC)) {
            r = DE_FAIL(DE_ERR_PARSE, "backup: the file is cut short");
            break;
        }
        memcpy(ad + BK_HEADER, b->head, BK_RECORD_HEAD);
        if (crypto_aead_read(&ctx, b->plain, b->mac, ad, sizeof ad, b->cipher, len) != 0) {
            r = DE_FAIL(DE_ERR_PARSE, "backup: authentication failed (wrong key or damaged file)");
            break;
        }
        if (len && !wr(wr_user, b->plain, len)) {
            r = DE_FAIL(DE_ERR_IO, "backup: write failed");
            break;
        }
        total += len;
        if (flags == 1) {
            u8 extra;
            if (rd(rd_user, &extra, 1) != 0)
                r = DE_FAIL(DE_ERR_PARSE, "backup: bytes after the last record");
            break;
        }
    }
    crypto_wipe(&ctx, sizeof ctx);
    crypto_wipe(b, sizeof *b);
    free(b);
    if (r == DE_OK && plain_bytes)
        *plain_bytes = total;
    return r;
}

static size_t file_rd(void *user, u8 *p, size_t n) {
    return fread(p, 1, n, (FILE *)user);
}

static bool file_wr(void *user, const u8 *p, size_t n) {
    return n == 0 || fwrite(p, 1, n, (FILE *)user) == n;
}

/* Encrypts the file `in` to `out` (written as out.part, then renamed). */
static de_result encrypt_file(const u8 key[32], const u8 nonce[24], const char *in,
                              const char *out) {
    char part[DE_BACKEND_BACKUP_PATH_MAX + 16];
    snprintf(part, sizeof part, "%s.part", out);
    if (file_exists(out))
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, "backup: %s already exists", out);
    FILE *fi = fopen(in, "rb");
    if (!fi)
        return DE_FAIL(DE_ERR_IO, "backup: cannot open %s", in);
    FILE *fo = fopen(part, "wb");
    if (!fo) {
        fclose(fi);
        return DE_FAIL(DE_ERR_IO, "backup: cannot create %s", part);
    }
    de_result r = de__backup_encrypt(key, nonce, file_rd, fi, file_wr, fo);
    if (r == DE_OK && ferror(fi))
        r = DE_FAIL(DE_ERR_IO, "backup: cannot read %s", in);
    fclose(fi);
    if (!flush_close(fo) && r == DE_OK)
        r = DE_FAIL(DE_ERR_IO, "backup: cannot write %s", part);
    if (r == DE_OK && rename(part, out) != 0)
        r = DE_FAIL(DE_ERR_IO, "backup: cannot rename %s", part);
    if (r != DE_OK)
        (void)remove(part);
    return r;
}

/* Decrypts `in` to a new file `out`. */
static de_result decrypt_file(const u8 key[32], const char *in, const char *out) {
    if (file_exists(out))
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, "backup: %s already exists", out);
    FILE *fi = fopen(in, "rb");
    if (!fi)
        return DE_FAIL(DE_ERR_NOT_FOUND, "backup: cannot open %s", in);
    FILE *fo = fopen(out, "wb");
    if (!fo) {
        fclose(fi);
        return DE_FAIL(DE_ERR_IO, "backup: cannot create %s", out);
    }
    de_result r = de__backup_decrypt(key, file_rd, fi, file_wr, fo, NULL);
    if (r == DE_OK && ferror(fi))
        r = DE_FAIL(DE_ERR_IO, "backup: cannot read %s", in);
    fclose(fi);
    if (!flush_close(fo) && r == DE_OK)
        r = DE_FAIL(DE_ERR_IO, "backup: cannot write %s", out);
    if (r != DE_OK)
        (void)remove(out);
    return r;
}

/* ---------- SQLite helpers ---------- */

static de_result sql_fail(sqlite3 *h, const char *what) {
    return DE_FAIL(DE_ERR_IO, "backup: %s: %s", what, h ? sqlite3_errmsg(h) : "no database");
}

static de_result open_db(const char *path, int flags, sqlite3 **out) {
    *out = NULL;
    sqlite3 *h = NULL;
    const int rc = sqlite3_open_v2(path, &h, flags | SQLITE_OPEN_NOMUTEX, NULL);
    if (rc != SQLITE_OK) {
        const de_result r = DE_FAIL(DE_ERR_IO, "backup: cannot open %s: %s", path,
                                    h ? sqlite3_errmsg(h) : sqlite3_errstr(rc));
        sqlite3_close(h);
        return r;
    }
    (void)sqlite3_busy_timeout(h, 10000);
    *out = h;
    return DE_OK;
}

static de_result integrity_check(sqlite3 *h, const char *what) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(h, "PRAGMA integrity_check", -1, &st, NULL) != SQLITE_OK)
        return sql_fail(h, "integrity_check");
    const int rc = sqlite3_step(st);
    const unsigned char *t = rc == SQLITE_ROW ? sqlite3_column_text(st, 0) : NULL;
    const bool ok = t && strcmp((const char *)t, "ok") == 0;
    de_result r = DE_OK;
    if (!ok)
        r = DE_FAIL(DE_ERR_PARSE, "backup: integrity_check failed on %s: %s", what,
                    t ? (const char *)t : sqlite3_errmsg(h));
    sqlite3_finalize(st);
    return r;
}

de_result de_backend_backup_integrity_check(const char *db_path) {
    if (!db_path)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_backup_integrity_check: NULL path");
    sqlite3 *h = NULL;
    DE_TRY(open_db(db_path, SQLITE_OPEN_READONLY, &h));
    const de_result r = integrity_check(h, db_path);
    sqlite3_close(h);
    return r;
}

/* Online backup of `src_path` into the new file `dst_path` (DBE-R38.AC2). */
static de_result online_copy(const char *src_path, const char *dst_path, u64 *bytes) {
    sqlite3 *src = NULL, *dst = NULL;
    if (!file_exists(src_path))
        return DE_FAIL(DE_ERR_NOT_FOUND, "backup: database %s not found", src_path);
    DE_TRY(open_db(src_path, SQLITE_OPEN_READONLY, &src));
    de_result r = open_db(dst_path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, &dst);
    if (r == DE_OK) {
        sqlite3_backup *bk = sqlite3_backup_init(dst, "main", src, "main");
        if (!bk) {
            r = sql_fail(dst, "backup_init");
        } else {
            int rc;
            u32 tries = 0;
            /* -1: every page in one step, so one read transaction and one consistent state. */
            while ((rc = sqlite3_backup_step(bk, -1)) == SQLITE_BUSY || rc == SQLITE_LOCKED) {
                if (++tries > 200)
                    break;
                sqlite3_sleep(50);
            }
            const int pages = sqlite3_backup_pagecount(bk);
            const int frc = sqlite3_backup_finish(bk);
            if (rc != SQLITE_DONE || frc != SQLITE_OK)
                r = DE_FAIL(DE_ERR_IO, "backup: online backup failed: %s", sqlite3_errstr(rc));
            if (r == DE_OK && bytes) {
                sqlite3_stmt *st = NULL;
                *bytes = 0;
                if (sqlite3_prepare_v2(dst, "PRAGMA page_size", -1, &st, NULL) == SQLITE_OK &&
                    sqlite3_step(st) == SQLITE_ROW)
                    *bytes = (u64)pages * (u64)sqlite3_column_int64(st, 0);
                sqlite3_finalize(st);
            }
        }
        /* The copy is a self-contained file: no WAL beside it. */
        if (r == DE_OK && sqlite3_exec(dst, "PRAGMA journal_mode=DELETE", NULL, NULL, NULL) !=
                              SQLITE_OK)
            r = sql_fail(dst, "journal_mode");
        if (r == DE_OK)
            r = integrity_check(dst, "the backup copy");
    }
    sqlite3_close(dst);
    sqlite3_close(src);
    if (r != DE_OK)
        remove_db_files(dst_path);
    return r;
}

/* ---------- run, status, prune ---------- */

static de_result check_config(const de_backend_backup_config *cfg) {
    if (!cfg || !cfg->database[0] || !cfg->work_dir[0] || cfg->destination_count == 0 ||
        cfg->destination_count > DE_BACKEND_BACKUP_DESTINATIONS_MAX ||
        !prefix_ok(cfg->prefix, strlen(cfg->prefix)) || cfg->interval_minutes == 0 ||
        cfg->retention_days == 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "backup: incomplete config");
    return DE_OK;
}

de_result de_backend_backup_run(const de_backend_backup_config *cfg,
                                const u8 key[DE_BACKEND_BACKUP_KEY_BYTES], i64 now,
                                de_backend_backup_result *out) {
    if (out)
        memset(out, 0, sizeof *out);
    DE_TRY(check_config(cfg));
    if (!key)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_backup_run: no key");
    if (!dir_exists(cfg->work_dir))
        return DE_FAIL(DE_ERR_NOT_FOUND, "backup: work_dir %s does not exist", cfg->work_dir);
    for (u32 i = 0; i < cfg->destination_count; ++i) {
        if (!dir_exists(cfg->destinations[i]))
            return DE_FAIL(DE_ERR_NOT_FOUND, "backup: destination %s does not exist",
                           cfg->destinations[i]);
    }
    char stamp[BK_STAMP_LEN + 1], name[DE_BACKEND_BACKUP_NAME_MAX], plain_name[96];
    stamp_of(now, stamp);
    snprintf(name, sizeof name, "%s-%s%s", cfg->prefix, stamp, BK_SUFFIX);
    snprintf(plain_name, sizeof plain_name, "%s-%s.plain-db", cfg->prefix, stamp);
    char plain[DE_BACKEND_BACKUP_PATH_MAX + 128];
    if (!path_join(plain, sizeof plain, cfg->work_dir, plain_name))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "backup: work_dir path too long");
    remove_db_files(plain); /* a leftover of a cut run */
    u64 bytes = 0;
    DE_TRY(online_copy(cfg->database, plain, &bytes));
    u8 nonce[24];
    de_result r = de__backend_random(nonce, sizeof nonce);
    u32 copies = 0;
    de_result first_err = DE_OK;
    for (u32 i = 0; r == DE_OK && i < cfg->destination_count; ++i) {
        char dst[DE_BACKEND_BACKUP_PATH_MAX + 128];
        de_result e = path_join(dst, sizeof dst, cfg->destinations[i], name)
                          ? encrypt_file(key, nonce, plain, dst)
                          : DE_FAIL(DE_ERR_INVALID_ARGUMENT, "backup: destination path too long");
        if (e == DE_OK)
            copies++;
        else if (first_err == DE_OK)
            first_err = e; /* keep going: one lost destination must not stop the others */
        else
            de_error_clear();
    }
    remove_db_files(plain);
    if (out) {
        memcpy(out->name, name, strlen(name) + 1);
        out->bytes = bytes;
        out->copies = copies;
        out->at = now;
    }
    if (r != DE_OK)
        return r;
    if (first_err != DE_OK)
        return DE_FAIL(first_err, "backup: %u of %u destinations written", (unsigned)copies,
                       (unsigned)cfg->destination_count);
    return DE_OK;
}

typedef struct scan_ctx {
    const char *prefix;
    i64 newest;
    u32 count;
} scan_ctx;

static bool scan_one(const char *name, void *user) {
    scan_ctx *s = (scan_ctx *)user;
    i64 t;
    if (backup_time_of(name, s->prefix, &t)) {
        s->count++;
        if (t > s->newest)
            s->newest = t;
    }
    return true;
}

de_result de_backend_backup_status_get(const de_backend_backup_config *cfg, i64 now,
                                       de_backend_backup_status *out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_backup_status_get: NULL out");
    memset(out, 0, sizeof *out);
    DE_TRY(check_config(cfg));
    out->destination_count = cfg->destination_count;
    out->due = false;
    out->rpo_met = true;
    out->rpo_age = 0;
    for (u32 i = 0; i < cfg->destination_count; ++i) {
        scan_ctx s = {cfg->prefix, 0, 0};
        de_backend_backup_destination_status *d = &out->destinations[i];
        if (list_dir(cfg->destinations[i], scan_one, &s) != DE_OK) {
            de_error_clear();
            d->reachable = false;
            out->due = true;
            out->rpo_met = false;
            out->rpo_age = -1;
            continue;
        }
        d->reachable = true;
        d->count = s.count;
        d->newest_at = s.newest;
        if (s.count == 0 || now - s.newest >= (i64)cfg->interval_minutes * 60)
            out->due = true;
        if (s.count == 0) {
            out->rpo_met = false;
            out->rpo_age = -1;
        } else if (out->rpo_age >= 0) {
            const i64 age = now > s.newest ? now - s.newest : 0;
            if (age > out->rpo_age)
                out->rpo_age = age;
            if (age > DE_BACKEND_BACKUP_RPO_SECONDS)
                out->rpo_met = false;
        }
    }
    return DE_OK;
}

typedef struct prune_ctx {
    const de_backend_backup_config *cfg;
    i64 now;
    /* Up to this many names per destination are judged; more than enough for 30 days hourly. */
    char (*names)[DE_BACKEND_BACKUP_NAME_MAX];
    i64 *times;
    u32 count, cap;
} prune_ctx;

static bool collect(const char *name, void *user) {
    prune_ctx *p = (prune_ctx *)user;
    i64 t;
    if (!backup_time_of(name, p->cfg->prefix, &t) || p->count == p->cap)
        return true;
    memcpy(p->names[p->count], name, strlen(name) + 1);
    p->times[p->count] = t;
    p->count++;
    return true;
}

bool de__backup_keep(i64 t, i64 now, u32 keep_all_hours, u32 retention_days,
                     bool first_of_day) {
    const i64 age = now - t;
    if (age < (i64)keep_all_hours * 3600)
        return true;
    return first_of_day && age < (i64)retention_days * 86400;
}

#define PRUNE_CAP 8192u

de_result de_backend_backup_prune(const de_backend_backup_config *cfg, i64 now, u32 *removed) {
    if (removed)
        *removed = 0;
    DE_TRY(check_config(cfg));
    prune_ctx p = {cfg, now, NULL, NULL, 0, PRUNE_CAP};
    p.names = (char(*)[DE_BACKEND_BACKUP_NAME_MAX])malloc(sizeof *p.names * PRUNE_CAP);
    p.times = (i64 *)malloc(sizeof *p.times * PRUNE_CAP);
    if (!p.names || !p.times) {
        free(p.names);
        free(p.times);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "backup: no memory");
    }
    de_result r = DE_OK;
    u32 gone = 0;
    for (u32 i = 0; i < cfg->destination_count; ++i) {
        p.count = 0;
        de_result e = list_dir(cfg->destinations[i], collect, &p);
        if (e != DE_OK) {
            if (r == DE_OK)
                r = e;
            else
                de_error_clear();
            continue;
        }
        for (u32 k = 0; k < p.count; ++k) {
            /* The first backup of a UTC day is the oldest one of that day. */
            const i64 day = p.times[k] >= 0 ? p.times[k] / 86400 : (p.times[k] - 86399) / 86400;
            bool first = true;
            for (u32 j = 0; j < p.count && first; ++j) {
                const i64 dj = p.times[j] >= 0 ? p.times[j] / 86400
                                               : (p.times[j] - 86399) / 86400;
                if (j != k && dj == day && p.times[j] < p.times[k])
                    first = false;
            }
            if (de__backup_keep(p.times[k], now, cfg->keep_all_hours, cfg->retention_days, first))
                continue;
            char path[DE_BACKEND_BACKUP_PATH_MAX + 128];
            if (path_join(path, sizeof path, cfg->destinations[i], p.names[k]) &&
                remove(path) == 0)
                gone++;
        }
    }
    free(p.names);
    free(p.times);
    if (removed)
        *removed = gone;
    return r;
}

/* ---------- restore ---------- */

static de_result consistency_check(sqlite3 *h, const char *what,
                                   de_backend_backup_consistency *out);

de_result de_backend_backup_restore(const u8 key[DE_BACKEND_BACKUP_KEY_BYTES], const char *backup,
                                    const char *out_db) {
    if (!key || !backup || !out_db)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_backup_restore: NULL argument");
    DE_TRY(decrypt_file(key, backup, out_db));
    de_result r = de_backend_backup_integrity_check(out_db);
    if (r == DE_OK)
        r = de_backend_backup_consistency_check(out_db, NULL);
    if (r != DE_OK)
        remove_db_files(out_db);
    return r;
}

static bool ident_ok(const char *s) {
    if (!s || !s[0] || strlen(s) > 64)
        return false;
    for (const char *c = s; *c; ++c) {
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
              *c == '_'))
            return false;
    }
    return true;
}

/* How a table without a `tenant` column is restored. */
typedef enum restore_rule {
    RULE_ALL,      /* deployment metadata without personal or tenant data */
    RULE_NONE,     /* deployment-only: created empty */
    RULE_TENANT_ID,/* de_tenant: the row of this tenant */
    RULE_ACCOUNT,  /* account: the accounts the tenant's rows name */
    RULE_ACCOUNT_ID /* rows of those accounts (account_id column) */
} restore_rule;

static const struct {
    const char *table;
    restore_rule rule;
} k_rules[] = {
    {"de_schema", RULE_ALL},
    {"auth_meta", RULE_ALL}, /* deployment id and token family floor; no keys */
    {"de_tenant", RULE_TENANT_ID},
    {"account", RULE_ACCOUNT},
    {"account_credential", RULE_ACCOUNT_ID},
    {"auth_refresh", RULE_NONE},     /* staging never honours production refresh tokens */
    {"auth_challenge", RULE_NONE},
    {"auth_audit", RULE_NONE},       /* deployment sign-in log, not per tenant */
    {"deployment_operator", RULE_NONE},
    {"deployment_ban", RULE_NONE},   /* deployment-wide, never one tenant's (DBE-R45) */
    {"audit_anchor", RULE_NONE},     /* the restored audit log is one tenant's subset */
};

static bool rule_of(const char *table, restore_rule *out) {
    for (u32 i = 0; i < sizeof k_rules / sizeof k_rules[0]; ++i) {
        if (strcmp(k_rules[i].table, table) == 0) {
            *out = k_rules[i].rule;
            return true;
        }
    }
    return false;
}

static de_result exec(sqlite3 *h, const char *sql, const char *what) {
    char *msg = NULL;
    if (sqlite3_exec(h, sql, NULL, NULL, &msg) != SQLITE_OK) {
        const de_result r = DE_FAIL(DE_ERR_IO, "backup restore: %s: %s", what,
                                    msg ? msg : sqlite3_errmsg(h));
        sqlite3_free(msg);
        return r;
    }
    return DE_OK;
}

/* Runs `sql` with ?1 = tenant. */
static de_result exec_tenant(sqlite3 *h, const char *sql, const char *tenant, const char *what) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(h, sql, -1, &st, NULL) != SQLITE_OK)
        return DE_FAIL(DE_ERR_IO, "backup restore: %s: %s", what, sqlite3_errmsg(h));
    sqlite3_bind_text(st, 1, tenant, -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE)
        return DE_FAIL(DE_ERR_IO, "backup restore: %s: %s", what, sqlite3_errmsg(h));
    return DE_OK;
}

/* SQLite cannot bind a table name, so the copy statements are literal templates in which each
 * `@` stands for the table. The name comes from the backup's own schema, never from a request, and
 * must pass ident_ok (letters, digits, `_`), so it cannot close the quotes around it. This is the
 * one place the backend puts a statement together; check_backend_sql still sees no format. */
static bool ident_sql(char *out, size_t cap, const char *tmpl, const char *name) {
    if (!ident_ok(name))
        return false;
    const size_t nl = strlen(name);
    size_t o = 0;
    for (const char *c = tmpl; *c; ++c) {
        const size_t need = *c == '@' ? nl : 1;
        if (o + need + 1 > cap)
            return false;
        if (*c == '@') {
            memcpy(out + o, name, nl);
        } else {
            out[o] = *c;
        }
        o += need;
    }
    out[o] = '\0';
    return true;
}

/* `schema` is "src" (the attached backup) or "main". */
static bool has_column_in(sqlite3 *h, const char *schema, const char *table, const char *column) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(h, "SELECT 1 FROM pragma_table_info(?1, ?3) WHERE name = ?2", -1,
                           &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_text(st, 1, table, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, column, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, schema, -1, SQLITE_STATIC);
    const bool yes = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return yes;
}

static bool has_column(sqlite3 *h, const char *table, const char *column) {
    return has_column_in(h, "src", table, column);
}

#define RESTORE_TABLES_MAX 256u

typedef struct table_list {
    char name[RESTORE_TABLES_MAX][65];
    u32 count;
} table_list;

/* Tables of the attached backup (`in_main` false) or of the main database. */
static de_result list_tables_in(sqlite3 *h, bool in_main, table_list *t) {
    t->count = 0;
    sqlite3_stmt *st = NULL;
    const int rc =
        in_main ? sqlite3_prepare_v2(h,
                                     "SELECT name FROM main.sqlite_master WHERE type = 'table' AND "
                                     "name NOT LIKE 'sqlite\\_%' ESCAPE '\\' ORDER BY name",
                                     -1, &st, NULL)
                : sqlite3_prepare_v2(h,
                                     "SELECT name FROM src.sqlite_master WHERE type = 'table' AND "
                                     "name NOT LIKE 'sqlite\\_%' ESCAPE '\\' ORDER BY name",
                                     -1, &st, NULL);
    if (rc != SQLITE_OK)
        return sql_fail(h, "list tables");
    de_result r = DE_OK;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char *n = (const char *)sqlite3_column_text(st, 0);
        if (!ident_ok(n)) {
            r = DE_FAIL(DE_ERR_UNSUPPORTED, "backup restore: unexpected table name");
            break;
        }
        if (t->count == RESTORE_TABLES_MAX) {
            r = DE_FAIL(DE_ERR_UNSUPPORTED, "backup restore: more than %u tables",
                        RESTORE_TABLES_MAX);
            break;
        }
        memcpy(t->name[t->count++], n, strlen(n) + 1);
    }
    sqlite3_finalize(st);
    return r;
}

static de_result list_tables(sqlite3 *h, table_list *t) {
    return list_tables_in(h, false, t);
}

/* Replays the CREATE statements of `type` from src into main. */
static de_result copy_schema(sqlite3 *h, const char *type) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(h,
                           "SELECT sql FROM src.sqlite_master WHERE type = ?1 AND sql IS NOT NULL"
                           " AND name NOT LIKE 'sqlite\\_%' ESCAPE '\\' ORDER BY rowid",
                           -1, &st, NULL) != SQLITE_OK)
        return sql_fail(h, "read schema");
    sqlite3_bind_text(st, 1, type, -1, SQLITE_STATIC);
    de_result r = DE_OK;
    while (r == DE_OK && sqlite3_step(st) == SQLITE_ROW)
        r = exec(h, (const char *)sqlite3_column_text(st, 0), "create schema");
    sqlite3_finalize(st);
    return r;
}

static de_result restore_tenant_rows(sqlite3 *h, const char *tenant) {
    table_list *t = (table_list *)malloc(sizeof *t);
    if (!t)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "backup restore: no memory");
    de_result r = list_tables(h, t);
    /* Fail closed before writing anything: every table needs a tenant column or a rule. */
    for (u32 i = 0; r == DE_OK && i < t->count; ++i) {
        restore_rule rule;
        if (!has_column(h, t->name[i], "tenant") && !rule_of(t->name[i], &rule))
            r = DE_FAIL(DE_ERR_UNSUPPORTED,
                        "backup restore: table %s has no tenant column and no restore rule",
                        t->name[i]);
    }
    if (r == DE_OK)
        r = exec(h, "CREATE TEMP TABLE restore_account(id INTEGER PRIMARY KEY)", "accounts");
    if (r == DE_OK)
        r = copy_schema(h, "table");
    char sql[512];
    /* The accounts this tenant's rows name. */
    for (u32 i = 0; r == DE_OK && i < t->count; ++i) {
        if (!has_column(h, t->name[i], "tenant") || !has_column(h, t->name[i], "account_id"))
            continue;
        if (!ident_sql(sql, sizeof sql,
                       "INSERT OR IGNORE INTO temp.restore_account(id) SELECT account_id FROM "
                       "src.\"@\" WHERE tenant = ?1 AND account_id IS NOT NULL",
                       t->name[i]))
            r = DE_FAIL(DE_ERR_UNSUPPORTED, "backup restore: table name %s", t->name[i]);
        else
            r = exec_tenant(h, sql, tenant, "collect accounts");
    }
    /* Item owners are account references too (DBE-R47.AC2). */
    if (r == DE_OK && has_column(h, "content_item", "tenant") &&
        has_column(h, "content_item", "owner"))
        r = exec_tenant(h,
                        "INSERT OR IGNORE INTO temp.restore_account(id) SELECT owner FROM "
                        "src.content_item WHERE tenant = ?1 AND owner IS NOT NULL",
                        tenant, "collect owners");
    for (u32 i = 0; r == DE_OK && i < t->count; ++i) {
        const char *n = t->name[i];
        restore_rule rule = RULE_NONE;
        const char *tmpl = NULL;
        if (has_column(h, n, "tenant")) {
            tmpl = "INSERT INTO main.\"@\" SELECT * FROM src.\"@\" WHERE tenant = ?1";
        } else {
            (void)rule_of(n, &rule);
            switch (rule) {
            case RULE_ALL:
                tmpl = "INSERT INTO main.\"@\" SELECT * FROM src.\"@\" WHERE ?1 IS NOT NULL";
                break;
            case RULE_TENANT_ID:
                tmpl = "INSERT INTO main.\"@\" SELECT * FROM src.\"@\" WHERE id = ?1";
                break;
            case RULE_ACCOUNT:
                tmpl = "INSERT INTO main.\"@\" SELECT * FROM src.\"@\" WHERE id IN "
                       "(SELECT id FROM temp.restore_account) AND ?1 IS NOT NULL";
                break;
            case RULE_ACCOUNT_ID:
                tmpl = "INSERT INTO main.\"@\" SELECT * FROM src.\"@\" WHERE account_id IN "
                       "(SELECT id FROM temp.restore_account) AND ?1 IS NOT NULL";
                break;
            case RULE_NONE:
            default: continue;
            }
        }
        if (!ident_sql(sql, sizeof sql, tmpl, n)) {
            r = DE_FAIL(DE_ERR_UNSUPPORTED, "backup restore: table name %s", n);
            break;
        }
        r = exec_tenant(h, sql, tenant, n);
    }
    if (r == DE_OK)
        r = copy_schema(h, "index");
    if (r == DE_OK)
        r = copy_schema(h, "view");
    if (r == DE_OK)
        r = copy_schema(h, "trigger");
    free(t);
    return r;
}

static bool tenant_id_ok(const char *s) {
    const size_t n = strlen(s);
    if (n < 2 || n > 32 || !(s[0] >= 'a' && s[0] <= 'z'))
        return false;
    for (size_t i = 1; i < n; ++i) {
        const char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static de_result tenant_present(sqlite3 *h, const char *tenant) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(h, "SELECT 1 FROM src.de_tenant WHERE id = ?1", -1, &st, NULL) !=
        SQLITE_OK)
        return sql_fail(h, "find tenant");
    sqlite3_bind_text(st, 1, tenant, -1, SQLITE_TRANSIENT);
    const bool yes = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return yes ? DE_OK : DE_FAIL(DE_ERR_NOT_FOUND, "backup restore: no tenant %s in the backup",
                                 tenant);
}

de_result de_backend_backup_restore_tenant(const u8 key[DE_BACKEND_BACKUP_KEY_BYTES],
                                           const char *backup, const char *tenant,
                                           const char *out_db) {
    if (!key || !backup || !tenant || !out_db)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_backup_restore_tenant: NULL argument");
    if (!tenant_id_ok(tenant))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "backup restore: bad tenant id");
    if (file_exists(out_db))
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, "backup restore: %s already exists", out_db);
    char full[DE_BACKEND_BACKUP_PATH_MAX + 32];
    if (snprintf(full, sizeof full, "%s.full-tmp", out_db) >= (int)sizeof full)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "backup restore: path too long");
    remove_db_files(full);
    DE_TRY(de_backend_backup_restore(key, backup, full));
    sqlite3 *h = NULL;
    de_result r = open_db(out_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, &h);
    if (r == DE_OK) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(h, "ATTACH DATABASE ?1 AS src", -1, &st, NULL) != SQLITE_OK) {
            r = sql_fail(h, "attach");
        } else {
            sqlite3_bind_text(st, 1, full, -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st) != SQLITE_DONE)
                r = sql_fail(h, "attach");
            sqlite3_finalize(st);
        }
    }
    if (r == DE_OK)
        r = tenant_present(h, tenant);
    if (r == DE_OK)
        r = exec(h, "PRAGMA foreign_keys=OFF; BEGIN", "begin");
    if (r == DE_OK)
        r = restore_tenant_rows(h, tenant);
    if (r == DE_OK)
        r = exec(h, "COMMIT", "commit");
    else if (h)
        (void)sqlite3_exec(h, "ROLLBACK", NULL, NULL, NULL);
    if (h) {
        (void)sqlite3_exec(h, "DETACH DATABASE src", NULL, NULL, NULL);
        if (r == DE_OK)
            r = integrity_check(h, out_db);
        if (r == DE_OK)
            r = consistency_check(h, out_db, NULL);
    }
    sqlite3_close(h);
    remove_db_files(full);
    if (r != DE_OK)
        remove_db_files(out_db);
    return r;
}

/* ---------- consistency (DBE-R47.AC2) ---------- */

/* Adds one table's reference count and orphan count. `sql` returns (references, orphans). */
static de_result count_refs(sqlite3 *h, const char *sql, const char *table,
                            de_backend_backup_consistency *c) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(h, sql, -1, &st, NULL) != SQLITE_OK)
        return sql_fail(h, "consistency check");
    de_result r = DE_OK;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const i64 refs = sqlite3_column_int64(st, 0), orphans = sqlite3_column_int64(st, 1);
        c->tables++;
        c->references += refs > 0 ? (u64)refs : 0u;
        if (orphans > 0) {
            if (c->orphans == 0)
                snprintf(c->first_orphan_table, sizeof c->first_orphan_table, "%s", table);
            c->orphans += (u64)orphans;
        }
    } else {
        r = sql_fail(h, "consistency check");
    }
    sqlite3_finalize(st);
    return r;
}

/* Checks the main database of `h`. Every `account_id` column and content_item.owner must name a
 * row of `account`. Without an account table, every reference is an orphan. */
static de_result consistency_check(sqlite3 *h, const char *what,
                                   de_backend_backup_consistency *out) {
    de_backend_backup_consistency c;
    memset(&c, 0, sizeof c);
    table_list *t = (table_list *)malloc(sizeof *t);
    if (!t)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "backup: no memory");
    de_result r = list_tables_in(h, true, t);
    bool have_account = false;
    for (u32 i = 0; r == DE_OK && i < t->count; ++i)
        have_account = have_account || strcmp(t->name[i], "account") == 0;
    char sql[512];
    for (u32 i = 0; r == DE_OK && i < t->count; ++i) {
        const char *n = t->name[i];
        if (!has_column_in(h, "main", n, "account_id"))
            continue;
        const char *tmpl =
            have_account
                ? "SELECT count(*), coalesce(sum(NOT EXISTS (SELECT 1 FROM main.account a WHERE "
                  "a.id = t.account_id)), 0) FROM main.\"@\" t WHERE t.account_id IS NOT NULL"
                : "SELECT count(*), count(*) FROM main.\"@\" WHERE account_id IS NOT NULL";
        if (!ident_sql(sql, sizeof sql, tmpl, n))
            r = DE_FAIL(DE_ERR_UNSUPPORTED, "backup: table name %s", n);
        else
            r = count_refs(h, sql, n, &c);
    }
    if (r == DE_OK && has_column_in(h, "main", "content_item", "owner"))
        r = count_refs(h,
                       have_account
                           ? "SELECT count(*), coalesce(sum(NOT EXISTS (SELECT 1 FROM main.account"
                             " a WHERE a.id = t.owner)), 0) FROM main.content_item t WHERE "
                             "t.owner IS NOT NULL"
                           : "SELECT count(*), count(*) FROM main.content_item WHERE owner IS "
                             "NOT NULL",
                       "content_item", &c);
    free(t);
    if (r == DE_OK && c.orphans > 0)
        r = DE_FAIL(DE_ERR_PARSE,
                    "backup: %s is not consistent: %llu account references have no account "
                    "(first in table %s)",
                    what, (unsigned long long)c.orphans, c.first_orphan_table);
    if (out)
        *out = c;
    return r;
}

de_result de_backend_backup_consistency_check(const char *db_path,
                                              de_backend_backup_consistency *out) {
    if (out)
        memset(out, 0, sizeof *out);
    if (!db_path)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_backup_consistency_check: NULL path");
    sqlite3 *h = NULL;
    DE_TRY(open_db(db_path, SQLITE_OPEN_READONLY, &h));
    const de_result r = consistency_check(h, db_path, out);
    sqlite3_close(h);
    return r;
}

/* ---------- command line (de-backend-admin backup ...) ---------- */

static void say(const de_backend_admin_io *io, bool to_err, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

static void say(const de_backend_admin_io *io, bool to_err, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (to_err && io->err)
        io->err(io->user, buf);
    else if (!to_err && io->out)
        io->out(io->user, buf);
}

static const char *err_text(void) {
    const de_error *e = de_error_last();
    return e ? e->message : "unknown error";
}

static const char *opt(int argc, const char *const *argv, const char *name) {
    for (int i = 0; i + 1 < argc; ++i) {
        if (strcmp(argv[i], name) == 0)
            return argv[i + 1];
    }
    return NULL;
}

static int usage(const de_backend_admin_io *io) {
    say(io, true,
        "usage: backup run|tick|status|prune --config <backup.toml>\n"
        "       backup restore --from <file.debk> --to <new.db>\n"
        "       backup restore-tenant --from <file.debk> --tenant <id> --to <new.db>\n"
        "       backup verify --from <file.debk>\n"
        "The key is 64 hex digits from --key-file (owner-only file) or $DE_BACKEND_BACKUP_KEY.\n");
    return 2;
}

static void fmt_time(i64 t, char out[BK_STAMP_LEN + 1]) {
    if (t <= 0)
        memcpy(out, "never", 6);
    else
        stamp_of(t, out);
}

int de_backend_backup_cli(int argc, const char *const *argv, const de_backend_admin_io *io,
                          const char *key_hex, i64 now) {
    if (!io || argc < 2)
        return io ? usage(io) : 2;
    const char *cmd = argv[1];
    const char *cfg_path = opt(argc, argv, "--config");
    const char *key_file = opt(argc, argv, "--key-file");
    const bool needs_cfg = strcmp(cmd, "run") == 0 || strcmp(cmd, "tick") == 0 ||
                           strcmp(cmd, "status") == 0 || strcmp(cmd, "prune") == 0;
    const bool needs_key = strcmp(cmd, "run") == 0 || strcmp(cmd, "tick") == 0 ||
                           strcmp(cmd, "restore") == 0 || strcmp(cmd, "restore-tenant") == 0 ||
                           strcmp(cmd, "verify") == 0;
    if (!needs_cfg && !needs_key)
        return usage(io);
    de_backend_backup_config cfg;
    memset(&cfg, 0, sizeof cfg);
    if (needs_cfg) {
        char *text = NULL;
        size_t len = 0;
        if (!cfg_path)
            return usage(io);
        if (!io->read_file || io->read_file(io->user, cfg_path, &text, &len) != DE_OK) {
            de_error_clear();
            say(io, true, "error: cannot read %s\n", cfg_path);
            return 1;
        }
        const de_result r = de_backend_backup_config_parse(text, len, cfg_path, &cfg);
        io->free_file(io->user, text, len);
        if (r != DE_OK) {
            say(io, true, "error: %s\n", err_text());
            de_error_clear();
            return 1;
        }
    }
    u8 key[DE_BACKEND_BACKUP_KEY_BYTES];
    memset(key, 0, sizeof key);
    if (needs_key) {
        de_result r;
        if (key_file) {
            u8 buf[128];
            u32 len = 0;
            r = de_backend_secret_file_read(key_file, buf, sizeof buf, &len);
            if (r == DE_OK)
                r = de_backend_backup_key_parse((de_str){(const char *)buf, len}, key);
            crypto_wipe(buf, sizeof buf);
        } else if (key_hex) {
            r = de_backend_backup_key_parse(de_str_from_cstr(key_hex), key);
        } else {
            r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "no key: set --key-file or DE_BACKEND_BACKUP_KEY");
        }
        if (r != DE_OK) {
            say(io, true, "error: %s\n", err_text());
            de_error_clear();
            return 1;
        }
    }
    int rc = 0;
    if (strcmp(cmd, "status") == 0 || strcmp(cmd, "tick") == 0) {
        de_backend_backup_status st;
        if (de_backend_backup_status_get(&cfg, now, &st) != DE_OK) {
            say(io, true, "error: %s\n", err_text());
            de_error_clear();
            crypto_wipe(key, sizeof key);
            return 1;
        }
        if (strcmp(cmd, "status") == 0) {
            for (u32 i = 0; i < st.destination_count; ++i) {
                char t[BK_STAMP_LEN + 1];
                fmt_time(st.destinations[i].newest_at, t);
                if (st.destinations[i].reachable)
                    say(io, false, "%s: %u backups, newest %s\n", cfg.destinations[i],
                        (unsigned)st.destinations[i].count, t);
                else
                    say(io, false, "%s: unreachable\n", cfg.destinations[i]);
            }
            say(io, false, "due: %s\n", st.due ? "yes" : "no");
            if (st.rpo_age < 0)
                say(io, false, "rpo: missed (a destination has no backup)\n");
            else
                say(io, false, "rpo: %s (oldest newest copy %lld min, limit %d min)\n",
                    st.rpo_met ? "met" : "missed", (long long)(st.rpo_age / 60),
                    DE_BACKEND_BACKUP_RPO_SECONDS / 60);
            return st.rpo_met ? 0 : 3;
        }
        if (!st.due) {
            say(io, false, "not due\n");
            crypto_wipe(key, sizeof key);
            return 0;
        }
    }
    if (strcmp(cmd, "run") == 0 || strcmp(cmd, "tick") == 0) {
        de_backend_backup_result res;
        if (de_backend_backup_run(&cfg, key, now, &res) != DE_OK) {
            say(io, true, "error: %s\n", err_text());
            de_error_clear();
            rc = 1;
        }
        if (res.copies)
            say(io, false, "backup %s: %llu bytes, %u of %u destinations\n", res.name,
                (unsigned long long)res.bytes, (unsigned)res.copies,
                (unsigned)cfg.destination_count);
    }
    if (strcmp(cmd, "run") == 0 || strcmp(cmd, "tick") == 0 || strcmp(cmd, "prune") == 0) {
        u32 removed = 0;
        if (de_backend_backup_prune(&cfg, now, &removed) != DE_OK) {
            say(io, true, "error: prune: %s\n", err_text());
            de_error_clear();
            rc = 1;
        }
        say(io, false, "pruned %u old backups\n", (unsigned)removed);
    }
    if (strcmp(cmd, "restore") == 0 || strcmp(cmd, "restore-tenant") == 0 ||
        strcmp(cmd, "verify") == 0) {
        const char *from = opt(argc, argv, "--from");
        const char *to = opt(argc, argv, "--to");
        const char *tenant = opt(argc, argv, "--tenant");
        const bool verify = strcmp(cmd, "verify") == 0;
        const bool one = strcmp(cmd, "restore-tenant") == 0;
        char tmp[DE_BACKEND_BACKUP_PATH_MAX + 32];
        if (!from || (!verify && !to) || (one && !tenant)) {
            crypto_wipe(key, sizeof key);
            return usage(io);
        }
        if (verify) {
            snprintf(tmp, sizeof tmp, "%s.verify-tmp", from);
            remove_db_files(tmp);
            to = tmp;
        }
        const de_result r = one ? de_backend_backup_restore_tenant(key, from, tenant, to)
                                : de_backend_backup_restore(key, from, to);
        if (verify)
            remove_db_files(tmp);
        if (r != DE_OK) {
            say(io, true, "error: %s\n", err_text());
            de_error_clear();
            rc = 1;
        } else if (verify) {
            say(io, false,
                "%s: ok (decrypts, integrity_check passes, every account reference resolves)\n",
                from);
        } else {
            say(io, false, "restored %s%s into %s\n", one ? "tenant " : "backup ",
                one ? tenant : from, to);
        }
    }
    crypto_wipe(key, sizeof key);
    return rc;
}
