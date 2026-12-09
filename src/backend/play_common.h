/* play_common.h: helpers shared by lobby.c, leaderboard.c and saves.c (DENG-952, Disegno DBE-R13,
 * DBE-R14, DBE-R15).
 *
 * Every tenant statement goes through de_backend_tenant_prepare() with the tenant at ?1 (DBE-R10).
 * The runners are named q, tq and tstmt so that check_backend_sql.cmake checks that each SQL
 * argument in the .c files is a string literal (DBE-R34). */
#ifndef DE_BACKEND_PLAY_COMMON_H
#define DE_BACKEND_PLAY_COMMON_H

#include "backend_internal.h"

#include <string.h>
#include <time.h>

#define PLAY_TENANT_MAX 32u

static inline i64 play_now(de_backend_clock_fn clock, void *user) {
    return clock ? clock(user) : (i64)time(NULL);
}

static inline void play_fail(de_backend_response *resp, u16 status, const char *code,
                             const char *msg) {
    de_backend_respond_error(resp, status, code, msg, (de_str){NULL, 0});
}

static inline void play_fail_db(de_backend_db *db, de_backend_response *resp, bool in_tx) {
    if (in_tx)
        (void)de_backend_db_rollback(db);
    de_error_clear();
    play_fail(resp, 500, "internal_error", "storage error");
}

static inline bool play_cstr(de_str s, char *out, size_t cap) {
    if (s.len + 1 > cap)
        return false;
    if (s.len)
        memcpy(out, s.ptr, s.len);
    out[s.len] = '\0';
    return true;
}

/* A decimal id of 1..18 digits, > 0. */
static inline bool play_parse_id(de_str s, i64 *out) {
    if (s.len < 1 || s.len > 18)
        return false;
    i64 v = 0;
    for (size_t i = 0; i < s.len; ++i) {
        if (s.ptr[i] < '0' || s.ptr[i] > '9')
            return false;
        v = v * 10 + (s.ptr[i] - '0');
    }
    if (v <= 0)
        return false;
    *out = v;
    return true;
}

/* A decimal integer with an optional '-', 1..18 digits. */
static inline bool play_parse_i64(de_str s, i64 *out) {
    bool neg = false;
    if (s.len && s.ptr[0] == '-') {
        neg = true;
        s.ptr++;
        s.len--;
    }
    if (s.len < 1 || s.len > 18)
        return false;
    i64 v = 0;
    for (size_t i = 0; i < s.len; ++i) {
        if (s.ptr[i] < '0' || s.ptr[i] > '9')
            return false;
        v = v * 10 + (s.ptr[i] - '0');
    }
    *out = neg ? -v : v;
    return true;
}

/* `^[a-z0-9][a-z0-9_.-]{0,max-1}$` when `lead_letter` is false; the first character must be a
 * letter when it is true. */
static inline bool play_valid_name(de_str s, size_t max, bool lead_letter) {
    if (s.len < 1 || s.len > max)
        return false;
    for (size_t i = 0; i < s.len; ++i) {
        const char ch = s.ptr[i];
        const bool letter = ch >= 'a' && ch <= 'z';
        const bool digit = ch >= '0' && ch <= '9';
        if (i == 0) {
            if (!(letter || (!lead_letter && digit)))
                return false;
        } else if (!(letter || digit || ch == '_' || ch == '.' || ch == '-')) {
            return false;
        }
    }
    return true;
}

static inline i64 play_caller(const de_backend_request *req) {
    de_backend_principal p;
    return de_backend_auth_principal(req, &p) ? p.account_id : 0;
}

static inline bool play_is_object(const de_backend_json *v) {
    return v && de_backend_json_type_of(v) == DE_BACKEND_JSON_OBJECT;
}

/* 64 lowercase hex characters and a NUL. */
static inline void play_hex32(const u8 h[32], char out[65]) {
    static const char k_hex[] = "0123456789abcdef";
    for (u32 i = 0; i < 32; ++i) {
        out[2 * i] = k_hex[h[i] >> 4];
        out[2 * i + 1] = k_hex[h[i] & 15];
    }
    out[64] = '\0';
}

/* ---------- Tenant-scoped query runner (literal SQL only) ---------- */

typedef enum play_arg_type { A_I64, A_TEXT, A_BLOB, A_NULL } play_arg_type;

typedef struct arg {
    play_arg_type t;
    i64 i;
    de_str s;
} arg;

#define AI(v)    ((arg){A_I64, (i64)(v), {NULL, 0}})
#define AS(v)    ((arg){A_TEXT, 0, (v)})
#define AC(v)    ((arg){A_TEXT, 0, de_str_from_cstr(v)})
#define AB(p, n) ((arg){A_BLOB, 0, (de_str){(const char *)(p), (n)}})
#define ANULL    ((arg){A_NULL, 0, {NULL, 0}})

static inline de_result play_bind(de_backend_stmt *st, u32 first, const arg *args, u32 n) {
    for (u32 i = 0; i < n; ++i) {
        de_result r = DE_OK;
        switch (args[i].t) {
        case A_I64: r = de_backend_stmt_bind_i64(st, first + i, args[i].i); break;
        case A_TEXT: r = de_backend_stmt_bind_text(st, first + i, args[i].s); break;
        case A_BLOB:
            r = de_backend_stmt_bind_blob(st, first + i, args[i].s.ptr, args[i].s.len);
            break;
        case A_NULL: r = de_backend_stmt_bind_null(st, first + i); break;
        }
        if (r != DE_OK)
            return r;
    }
    return DE_OK;
}

/* Prepares `sql` for `tenant` (?1) with `args` at ?2... */
static inline de_result tstmt(de_backend_db *db, const char *sql, de_str tenant, const arg *args,
                              u32 n, de_backend_stmt **out) {
    de_backend_stmt *st = NULL;
    DE_TRY(de_backend_tenant_prepare(db, sql, tenant, &st));
    const de_result r = play_bind(st, 2, args, n);
    if (r != DE_OK) {
        de_backend_stmt_finalize(st);
        return r;
    }
    *out = st;
    return DE_OK;
}

/* Runs a tenant statement; `*out` gets column 0 of the first row (INT64_MIN for NULL). */
static inline de_result tq(de_backend_db *db, const char *sql, de_str tenant, const arg *args,
                           u32 n, i64 *out, bool *found) {
    de_backend_stmt *st = NULL;
    DE_TRY(tstmt(db, sql, tenant, args, n, &st));
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row && out)
        *out = de_backend_stmt_column_is_null(st, 0) ? INT64_MIN
                                                     : de_backend_stmt_column_i64(st, 0);
    de_backend_stmt_finalize(st);
    if (found)
        *found = row;
    return r;
}

/* ---------- Tenant data export (DBE-R41) ---------- */

typedef struct table_dump {
    const char *key;
    const char *sql;
    const char *cols;  /* comma-separated names */
    const char *types; /* one per column: i integer, t text, b blob (base64url) */
} table_dump;

/* Dumps one table; `args` bind at ?2... (the account for a player's own export, DBE-R43). */
static inline de_result play_dump_args(const de_allocator *alloc, u32 tag, de_backend_db *db,
                                       de_str tenant, const arg *args, u32 n, de_backend_jw *jw,
                                       const table_dump *t) {
    de_backend_stmt *st = NULL;
    DE_TRY(tstmt(db, t->sql, tenant, args, n, &st));
    de_backend_jw_key(jw, de_str_from_cstr(t->key));
    de_backend_jw_array_begin(jw);
    de_result r = DE_OK;
    for (;;) {
        bool row = false;
        r = de_backend_stmt_step(st, &row);
        if (r != DE_OK || !row)
            break;
        de_backend_jw_object_begin(jw);
        const char *name = t->cols;
        for (u32 col = 0; t->types[col]; ++col) {
            const char *end = strchr(name, ',');
            const size_t len = end ? (size_t)(end - name) : strlen(name);
            de_backend_jw_key(jw, (de_str){name, len});
            name = end ? end + 1 : name + len;
            if (de_backend_stmt_column_is_null(st, col)) {
                de_backend_jw_null(jw);
                continue;
            }
            if (t->types[col] == 'i') {
                de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, col));
            } else if (t->types[col] == 't') {
                de_backend_jw_string(jw, de_backend_stmt_column_text(st, col));
            } else {
                const de_str b = de_backend_stmt_column_blob(st, col);
                const size_t cap = de__b64url_encoded_len(b.len) + 1;
                char *buf = (char *)DE_ALLOC(alloc, cap, 1, tag);
                if (!buf) {
                    r = DE_FAIL(DE_ERR_OUT_OF_MEMORY, "backend export: no memory");
                    break;
                }
                const size_t enc_len = de__b64url_encode(b.ptr, b.len, buf);
                de_backend_jw_string(jw, (de_str){buf, enc_len});
                DE_FREE(alloc, buf, cap);
            }
        }
        de_backend_jw_object_end(jw);
        if (r != DE_OK)
            break;
    }
    de_backend_jw_array_end(jw);
    de_backend_stmt_finalize(st);
    return r;
}

static inline de_result play_dump(const de_allocator *alloc, u32 tag, de_backend_db *db,
                                  de_str tenant, de_backend_jw *jw, const table_dump *t) {
    return play_dump_args(alloc, tag, db, tenant, NULL, 0, jw, t);
}

/* Writes one object with `n` tables of `account` in `tenant` (each SQL binds it at ?2). */
static inline de_result play_dump_account(const de_allocator *alloc, u32 tag, de_backend_db *db,
                                          const char *tenant, i64 account, de_backend_jw *jw,
                                          const table_dump *tables, u32 n) {
    const arg args[] = {AI(account)};
    const de_str t = de_str_from_cstr(tenant);
    de_backend_jw_object_begin(jw);
    for (u32 i = 0; i < n; ++i)
        DE_TRY(play_dump_args(alloc, tag, db, t, args, 1, jw, &tables[i]));
    de_backend_jw_object_end(jw);
    return DE_OK;
}

/* Adds tenant-scope routes with `user`. */
typedef struct play_route {
    de_backend_method m;
    const char *pattern;
    de_backend_handler_fn fn;
    u32 body;
    de_backend_route_class cls;
} play_route;

static inline de_result play_add_routes(de_backend_server *srv, const play_route *routes, u32 n,
                                        void *user) {
    for (u32 i = 0; i < n; ++i) {
        de_backend_route_desc rd = {0};
        rd.method = routes[i].m;
        rd.scope = DE_BACKEND_SCOPE_TENANT;
        rd.pattern = routes[i].pattern;
        rd.handler = routes[i].fn;
        rd.user = user;
        rd.max_body_bytes = routes[i].body ? routes[i].body : 4096u;
        rd.route_class = routes[i].cls;
        DE_TRY(de_backend_server_add_route(srv, &rd));
    }
    return DE_OK;
}

#endif /* DE_BACKEND_PLAY_COMMON_H */
