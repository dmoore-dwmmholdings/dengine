/*
 * Session input log (DENG-953, DBE-R19, DBE-R20): the file sink that keeps one append-only log per
 * session, and de_session_replay(), which runs a log back through the plug-in and checks the seed
 * commitment and the final state hash. The record format is in include/dengine/de_session.h; the
 * host writes the records (session_host.c).
 */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS /* fopen: the file sink */
#endif
#include "backend_internal.h"

#include <dengine/de_memory.h>
#include <dengine/de_session.h>

#include <stdio.h>
#include <string.h>

enum { LOG_HEADER = 1, LOG_ACTION = 2, LOG_TICK = 3, LOG_END = 4, LOG_CLOCK = 5 };

static u16 get_u16(const u8 *p) {
    return (u16)(p[0] | (p[1] << 8));
}

static u32 get_u32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* ---------- file sink ---------- */

typedef struct log_file {
    u32 session_id;
    FILE *f;
} log_file;

struct de_session_log_files {
    const de_allocator *alloc;
    char *dir;
    char *prefix;
    log_file *open;
    u32 count, cap;
};

static char *dup_str(const de_allocator *a, const char *s) {
    size_t n = strlen(s) + 1;
    char *d = (char *)DE_ALLOC(a, n, 1, DE_MEM_NET);
    if (d)
        memcpy(d, s, n);
    return d;
}

static log_file *find_file(de_session_log_files *f, u32 id) {
    for (u32 i = 0; i < f->count; ++i)
        if (f->open[i].session_id == id)
            return &f->open[i];
    return NULL;
}

static void close_file(de_session_log_files *f, log_file *lf) {
    fclose(lf->f);
    *lf = f->open[--f->count];
}

static de_result open_file(de_session_log_files *f, u32 id, FILE **out) {
    if (f->count == f->cap) {
        u32 cap = f->cap ? f->cap * 2u : 8u;
        log_file *n = (log_file *)DE_ALLOC(f->alloc, sizeof(log_file) * cap, DE_ALIGNOF(log_file),
                                           DE_MEM_NET);
        if (!n)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "log file table");
        if (f->open) {
            memcpy(n, f->open, sizeof(log_file) * f->count);
            DE_FREE(f->alloc, f->open, sizeof(log_file) * f->cap);
        }
        f->open = n;
        f->cap = cap;
    }
    char path[1024];
    int n = snprintf(path, sizeof path, "%s/%s-%u.delog", f->dir, f->prefix, id);
    if (n < 0 || (size_t)n >= sizeof path)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "log path too long");
    /* "x": never write over an earlier log (C11 exclusive create). */
    FILE *file = fopen(path, "wbx");
    if (!file)
        return DE_FAIL(DE_ERR_IO, "cannot create session log %u", id);
    f->open[f->count++] = (log_file){.session_id = id, .f = file};
    *out = file;
    return DE_OK;
}

static de_result files_write(void *user, u32 session_id, const void *record, u32 size) {
    de_session_log_files *f = (de_session_log_files *)user;
    const u8 *r = (const u8 *)record;
    if (!f || !r || size < 5u)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "empty log record");
    log_file *lf = find_file(f, session_id);
    FILE *file = lf ? lf->f : NULL;
    if (r[4] == LOG_HEADER) {
        if (lf)
            return DE_FAIL(DE_ERR_ALREADY_EXISTS, "session %u already has a log", session_id);
        de_result e = open_file(f, session_id, &file);
        if (e != DE_OK)
            return e;
        lf = find_file(f, session_id);
    } else if (!lf) {
        return DE_FAIL(DE_ERR_NOT_FOUND, "no open log for session %u", session_id);
    }
    /* Flushed after each record: a host crash loses at most the record being written. */
    bool ok = fwrite(r, 1, size, file) == size && fflush(file) == 0;
    if (r[4] == LOG_END || !ok)
        close_file(f, lf);
    return ok ? DE_OK : DE_FAIL(DE_ERR_IO, "session log %u write failed", session_id);
}

de_result de_session_log_files_create(const de_session_log_files_desc *desc,
                                      de_session_log_files **out, de_session_log_fn *out_fn,
                                      void **out_user) {
    if (!desc || !desc->dir || !*desc->dir || !out || !out_fn || !out_user)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL desc, dir or out");
    const char *prefix = desc->prefix ? desc->prefix : "session";
    for (const char *c = prefix; *c; ++c)
        if (*c == '/' || *c == '\\')
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "log prefix must not contain a path separator");
    const de_allocator *a = desc->allocator ? desc->allocator : de_heap_allocator();
    de_session_log_files *f = DE_NEW(a, de_session_log_files, DE_MEM_NET);
    if (!f)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "log sink");
    *f = (de_session_log_files){.alloc = a};
    f->dir = dup_str(a, desc->dir);
    f->prefix = dup_str(a, prefix);
    if (!f->dir || !f->prefix) {
        de_session_log_files_destroy(f);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "log sink");
    }
    *out = f;
    *out_fn = files_write;
    *out_user = f;
    return DE_OK;
}

void de_session_log_files_destroy(de_session_log_files *f) {
    if (!f)
        return;
    const de_allocator *a = f->alloc;
    while (f->count)
        close_file(f, &f->open[0]);
    if (f->open)
        DE_FREE(a, f->open, sizeof(log_file) * f->cap);
    if (f->dir)
        DE_FREE(a, f->dir, strlen(f->dir) + 1);
    if (f->prefix)
        DE_FREE(a, f->prefix, strlen(f->prefix) + 1);
    DE_FREE(a, f, sizeof *f);
}

/* ---------- replay ---------- */

typedef struct log_reader {
    const u8 *p;
    size_t left;
    bool truncated;
} log_reader;

/* Next whole record body, or false at the end. A cut-off record sets `truncated`. */
static bool next_record(log_reader *r, const u8 **body, u32 *size, de_result *err) {
    *err = DE_OK;
    if (!r->left)
        return false;
    if (r->left < 4u) {
        r->truncated = true;
        return false;
    }
    u32 n = get_u32(r->p);
    if (n == 0 || n > DE_SESSION_LOG_RECORD_MAX) {
        *err = DE_FAIL(DE_ERR_PARSE, "log record of %u bytes", n);
        return false;
    }
    if (r->left - 4u < n) {
        r->truncated = true;
        return false;
    }
    *body = r->p + 4;
    *size = n;
    r->p += 4u + n;
    r->left -= 4u + n;
    return true;
}

typedef struct log_header {
    u32 session_id;
    u32 seats;
    const u8 *commitment;
    const u8 *config;
    u32 config_size;
} log_header;

static bool take_str8(const u8 *b, u32 n, u32 *at, const char **s, u32 *len) {
    if (*at >= n || n - *at - 1u < b[*at])
        return false;
    *len = b[*at];
    *s = (const char *)b + *at + 1;
    *at += 1u + *len;
    return true;
}

static bool str_is(const char *s, u32 len, const char *want) {
    return strlen(want) == len && memcmp(s, want, len) == 0;
}

static de_result parse_header(const de_session_plugin_api *api, const u8 *b, u32 n,
                              log_header *h) {
    if (n < 16u + DE_SESSION_HASH_BYTES || b[0] != LOG_HEADER)
        return DE_FAIL(DE_ERR_PARSE, "log does not start with a header");
    if (b[1] != 1u)
        return DE_FAIL(DE_ERR_VERSION_MISMATCH, "log version %u", b[1]);
    h->session_id = get_u32(b + 2);
    h->seats = get_u16(b + 6);
    h->commitment = b + 8;
    u32 at = 16u + DE_SESSION_HASH_BYTES;
    const char *name, *version, *content;
    u32 name_n, version_n, content_n;
    if (!take_str8(b, n, &at, &name, &name_n) || !take_str8(b, n, &at, &version, &version_n) ||
        !take_str8(b, n, &at, &content, &content_n) || n - at < 4u)
        return DE_FAIL(DE_ERR_PARSE, "short log header");
    h->config_size = get_u32(b + at);
    if (h->config_size != n - at - 4u)
        return DE_FAIL(DE_ERR_PARSE, "log header config size");
    h->config = h->config_size ? b + at + 4 : NULL;
    if (!str_is(name, name_n, api->name) || !str_is(version, version_n, api->version))
        return DE_FAIL(DE_ERR_VERSION_MISMATCH, "log is of another plug-in or plug-in version");
    if (h->seats < api->min_seats || h->seats > api->max_seats)
        return DE_FAIL(DE_ERR_PARSE, "log has %u seats", h->seats);
    return DE_OK;
}

typedef struct replay_ctx {
    const de_allocator *alloc;
    u8 *buf;
    u32 cap;
} replay_ctx;

static de_result hash_state(replay_ctx *c, const de_session_plugin_api *api, const void *state,
                            u8 out[DE_SESSION_HASH_BYTES]) {
    for (;;) {
        u32 n = api->snapshot(state, c->buf, c->cap);
        if (n <= c->cap) {
            de__sha256(c->buf, n, out);
            return DE_OK;
        }
        if (n > 0x7fffffffu)
            return DE_FAIL(DE_ERR_INTERNAL, "snapshot of %u bytes", n);
        u8 *b = (u8 *)DE_ALLOC(c->alloc, n, 1, DE_MEM_NET);
        if (!b)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "snapshot buffer");
        if (c->buf)
            DE_FREE(c->alloc, c->buf, c->cap);
        c->buf = b;
        c->cap = n;
    }
}

/* Finds the seed in the END record, for a replay without a given seed. */
static const u8 *find_end_seed(const u8 *log, size_t size) {
    log_reader r = {.p = log, .left = size};
    const u8 *b;
    u32 n;
    de_result err;
    while (next_record(&r, &b, &n, &err))
        if (b[0] == LOG_END && n >= 5u + DE_SESSION_SEED_BYTES)
            return b + 5;
    return NULL;
}

static de_result replay_records(replay_ctx *c, const de_session_plugin_api *api, log_reader *r,
                                const log_header *hdr, const u8 *seed, void *state,
                                de_session_replay_result *out) {
    u32 version = 0;
    bool finished = false;
    const u8 *b;
    u32 n;
    de_result err;
    while (next_record(r, &b, &n, &err)) {
        if (out->ended)
            return DE_FAIL(DE_ERR_PARSE, "record after END");
        de_session_plugin_result res;
        memset(&res, 0, sizeof res);
        res.timer_seat = DE_SESSION_NO_SEAT;
        switch (b[0]) {
        case LOG_ACTION: {
            if (n < 24u || b[1] > DE_SESSION_SOURCE_BOT)
                return DE_FAIL(DE_ERR_PARSE, "malformed action record");
            u32 seat = get_u16(b + 2);
            if (seat >= hdr->seats || get_u32(b + 4) != version || finished)
                return DE_FAIL(DE_ERR_PARSE, "action record out of order");
            api->apply(state, seat, b + 24, n - 24u, &res);
            if (res.status != DE_SESSION_APPLY_ACCEPTED)
                return DE_FAIL(DE_ERR_INTERNAL, "the plug-in rejected logged action %u",
                               out->actions);
            ++version;
            ++out->actions;
            finished = res.ended;
            break;
        }
        case LOG_TICK:
            if (n != 13u || !api->tick || finished)
                return DE_FAIL(DE_ERR_PARSE, "malformed tick record");
            api->tick(state, get_u32(b + 1), &res);
            if (res.status == DE_SESSION_APPLY_ACCEPTED)
                ++version;
            ++out->ticks;
            finished = res.ended;
            break;
        case LOG_CLOCK:
            if (n != 9u || !api->clock || finished)
                return DE_FAIL(DE_ERR_PARSE, "malformed clock record");
            api->clock(state, &res);
            if (res.status == DE_SESSION_APPLY_ACCEPTED)
                ++version;
            ++out->clocks;
            finished = res.ended;
            break;
        case LOG_END: {
            u32 want = 1u + 4u + DE_SESSION_SEED_BYTES + DE_SESSION_HASH_BYTES + 2u;
            if (n < want || get_u16(b + want - 2u) != hdr->seats ||
                n != want + 4u * hdr->seats)
                return DE_FAIL(DE_ERR_PARSE, "malformed end record");
            if (!de__ct_equal(b + 5, seed, DE_SESSION_SEED_BYTES))
                return DE_FAIL(DE_ERR_VERSION_MISMATCH, "END reveals another seed");
            de_result e = hash_state(c, api, state, out->final_state_hash);
            if (e != DE_OK)
                return e;
            if (memcmp(out->final_state_hash, b + 5 + DE_SESSION_SEED_BYTES,
                       DE_SESSION_HASH_BYTES) != 0)
                return DE_FAIL(DE_ERR_INTERNAL, "replayed state hash differs from the log's");
            out->reason = (de_session_end_reason)get_u32(b + 1);
            out->ended = true;
            break;
        }
        default:
            return DE_FAIL(DE_ERR_PARSE, "log record kind %u", b[0]);
        }
    }
    if (err != DE_OK)
        return err;
    out->truncated = r->truncated;
    return out->ended ? DE_OK : hash_state(c, api, state, out->final_state_hash);
}

de_result de_session_replay(const de_session_plugin *plugin, const void *log, size_t size,
                            const u8 *seed, de_session_replay_result *out) {
    const de_session_plugin_api *api = de_session_plugin_get_api(plugin);
    if (!api || !log || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL plug-in, log or out");
    memset(out, 0, sizeof *out);
    log_reader r = {.p = (const u8 *)log, .left = size};
    const u8 *b;
    u32 n;
    de_result err;
    if (!next_record(&r, &b, &n, &err))
        return err != DE_OK ? err : DE_FAIL(DE_ERR_PARSE, "log has no header");
    log_header hdr;
    de_result e = parse_header(api, b, n, &hdr);
    if (e != DE_OK)
        return e;
    out->session_id = hdr.session_id;
    out->seats = hdr.seats;
    memcpy(out->commitment, hdr.commitment, DE_SESSION_HASH_BYTES);
    if (!seed)
        seed = find_end_seed((const u8 *)log, size);
    if (!seed)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "no seed given and the log has no END record");
    u8 commit[DE_SESSION_HASH_BYTES];
    de_session_seed_commitment(seed, commit);
    if (!de__ct_equal(commit, hdr.commitment, DE_SESSION_HASH_BYTES))
        return DE_FAIL(DE_ERR_VERSION_MISMATCH, "the seed does not match the log's commitment");
    de_session_plugin_config cfg = {.seats = hdr.seats, .data = hdr.config,
                                    .size = hdr.config_size};
    void *state = api->create(&cfg, seed);
    if (!state)
        return DE_FAIL(DE_ERR_INTERNAL, "plug-in '%s' create() failed", api->name);
    replay_ctx c = {.alloc = de_heap_allocator()};
    e = replay_records(&c, api, &r, &hdr, seed, state, out);
    api->destroy(state);
    if (c.buf)
        DE_FREE(c.alloc, c.buf, c.cap);
    return e;
}
