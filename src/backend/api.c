/* api.c: de_backend API conventions (DENG-955, Disegno DBE-R27, DBE-R28).
 *
 * - The API spec (OpenAPI 3.1 JSON) is made from the route table, so the published spec and the
 *   routes cannot differ (DBE-R27.AC2). GET /v1/_api serves it (enable_api_spec).
 * - Cursor pagination: `limit` and an opaque keyset `cursor` ("c1." and the sort keys of the last
 *   item sent, joined with '.'). A keyset page starts after an item, not at an offset, so items
 *   added between pages cause no duplicates (DBE-R28.AC1). */
#include "backend_internal.h"

#include <stdio.h>
#include <string.h>

/* ---------- Cursors ---------- */

#define CURSOR_PREFIX "c1."

bool de__cursor_parse(de_str s, u32 key_count, i64 *keys) {
    const size_t plen = sizeof CURSOR_PREFIX - 1;
    if (key_count == 0 || key_count > DE_BACKEND_CURSOR_MAX_KEYS || s.len <= plen ||
        memcmp(s.ptr, CURSOR_PREFIX, plen) != 0)
        return false;
    size_t i = plen;
    for (u32 k = 0; k < key_count; ++k) {
        if (k > 0) {
            if (i >= s.len || s.ptr[i] != '.')
                return false;
            ++i;
        }
        bool neg = false;
        if (i < s.len && s.ptr[i] == '-') {
            neg = true;
            ++i;
        }
        const size_t start = i;
        u64 v = 0;
        while (i < s.len && s.ptr[i] >= '0' && s.ptr[i] <= '9') {
            const u64 d = (u64)(s.ptr[i] - '0');
            if (v > (9223372036854775807ull - d) / 10)
                return false;
            v = v * 10 + d;
            ++i;
        }
        if (i == start || i - start > 19)
            return false;
        keys[k] = neg ? -(i64)v : (i64)v;
    }
    return i == s.len;
}

de_result de_backend_page_read(de_backend_request *req, de_backend_response *resp,
                               u32 default_limit, u32 max_limit, u32 key_count,
                               de_backend_page *out) {
    if (!req || !resp || !out || max_limit == 0 || key_count == 0 ||
        key_count > DE_BACKEND_CURSOR_MAX_KEYS)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_page_read: bad argument");
    memset(out, 0, sizeof *out);
    out->limit = default_limit < 1 ? 1 : default_limit > max_limit ? max_limit : default_limit;
    out->key_count = key_count;
    const de_str ls = de_backend_request_query(req, "limit");
    if (ls.len) {
        u64 n = 0;
        bool ok = ls.len <= 6;
        for (size_t i = 0; ok && i < ls.len; ++i) {
            ok = ls.ptr[i] >= '0' && ls.ptr[i] <= '9';
            n = n * 10 + (u64)(ls.ptr[i] - '0');
        }
        if (!ok || n < 1) {
            char msg[64];
            snprintf(msg, sizeof msg, "limit must be 1..%u", (unsigned)max_limit);
            de_backend_respond_error(resp, 400, "invalid_limit", msg, (de_str){NULL, 0});
            return DE_ERR_INVALID_ARGUMENT;
        }
        out->limit = n > max_limit ? max_limit : (u32)n;
    }
    const de_str cs = de_backend_request_query(req, "cursor");
    if (cs.len) {
        if (!de__cursor_parse(cs, key_count, out->keys)) {
            de_backend_respond_error(resp, 400, "invalid_cursor",
                                     "cursor is not one this list gave", (de_str){NULL, 0});
            return DE_ERR_INVALID_ARGUMENT;
        }
        out->has_cursor = true;
    }
    return DE_OK;
}

void de_backend_page_write_next(de_backend_jw *w, bool more, const i64 *keys, u32 key_count) {
    if (!w)
        return;
    de_backend_jw_key(w, DE_STR("next_cursor"));
    if (!more || !keys || key_count == 0 || key_count > DE_BACKEND_CURSOR_MAX_KEYS) {
        de_backend_jw_null(w);
        return;
    }
    char buf[sizeof CURSOR_PREFIX + DE_BACKEND_CURSOR_MAX_KEYS * 21];
    size_t len = (size_t)snprintf(buf, sizeof buf, "%s", CURSOR_PREFIX);
    for (u32 k = 0; k < key_count; ++k)
        len += (size_t)snprintf(buf + len, sizeof buf - len, k ? ".%lld" : "%lld",
                                (long long)keys[k]);
    de_backend_jw_cstr(w, buf);
}

/* ---------- API spec (DBE-R27.AC2) ---------- */

/* "/v1/{tenant}/items/{id}" and friends. False when it does not fit. */
static bool route_path(const de_backend_route_info *ri, char *out, size_t cap) {
    const char *prefix = "/v1/";
    const char *mid = "";
    switch (ri->scope) {
    case DE_BACKEND_SCOPE_TENANT:
        mid = ri->tenant ? ri->tenant : "{tenant}";
        break;
    case DE_BACKEND_SCOPE_ACCOUNT:
        mid = "account";
        break;
    case DE_BACKEND_SCOPE_ADMIN:
        mid = "_admin";
        break;
    default:
        break;
    }
    const int n = snprintf(out, cap, "%s%s%s%s", prefix, mid, mid[0] && ri->pattern[0] ? "/" : "", ri->pattern);
    return n > 0 && (size_t)n < cap;
}

static void kv_str(de_backend_jw *w, const char *k, const char *v) {
    de_backend_jw_key(w, de_str_from_cstr(k));
    de_backend_jw_cstr(w, v);
}

static void write_param(de_backend_jw *w, de_str name, const char *in, bool required) {
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("name"));
    de_backend_jw_string(w, name);
    kv_str(w, "in", in);
    de_backend_jw_key(w, DE_STR("required"));
    de_backend_jw_bool(w, required);
    de_backend_jw_key(w, DE_STR("schema"));
    de_backend_jw_object_begin(w);
    kv_str(w, "type", "string");
    de_backend_jw_object_end(w);
    de_backend_jw_object_end(w);
}

static void write_operation(de_backend_jw *w, const de_backend_route_info *ri) {
    de_backend_jw_key(w, de_str_from_cstr(de_backend_method_name(ri->method)));
    de_backend_jw_object_begin(w);
    kv_str(w, "x-route-name", ri->name);
    if (ri->scope == DE_BACKEND_SCOPE_TENANT) {
        de_backend_jw_key(w, DE_STR("x-tenant"));
        de_backend_jw_cstr(w, ri->tenant); /* null = every tenant */
    }
    if (ri->service)
        kv_str(w, "x-service-token", ri->service); /* takes only this service's token */
    kv_str(w, "x-rate-class", de_backend_route_class_name(ri->route_class));
    de_backend_jw_key(w, DE_STR("x-max-body-bytes"));
    de_backend_jw_i64(w, ri->max_body_bytes);
    if (ri->sunset) {
        de_backend_jw_key(w, DE_STR("deprecated"));
        de_backend_jw_bool(w, true);
        kv_str(w, "x-sunset", ri->sunset);
    }
    /* Parameters: the tenant, every {name} segment, and Idempotency-Key on a POST. */
    de_backend_jw_key(w, DE_STR("parameters"));
    de_backend_jw_array_begin(w);
    if (ri->scope == DE_BACKEND_SCOPE_TENANT && !ri->tenant)
        write_param(w, DE_STR("tenant"), "path", true);
    for (const char *p = ri->pattern; *p;) {
        const char *e = strchr(p, '/');
        const size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len >= 3 && p[0] == '{' && p[len - 1] == '}')
            write_param(w, (de_str){p + 1, len - 2}, "path", true);
        p += len;
        if (*p == '/')
            ++p;
    }
    if (ri->method == DE_BACKEND_POST &&
        (ri->scope == DE_BACKEND_SCOPE_TENANT || ri->scope == DE_BACKEND_SCOPE_ACCOUNT))
        write_param(w, DE_STR("Idempotency-Key"), "header", false);
    de_backend_jw_array_end(w);
    de_backend_jw_key(w, DE_STR("security"));
    de_backend_jw_array_begin(w);
    if (ri->scope != DE_BACKEND_SCOPE_PUBLIC && !ri->skip_auth) {
        de_backend_jw_object_begin(w);
        de_backend_jw_key(w, DE_STR("bearer"));
        de_backend_jw_array_begin(w);
        de_backend_jw_array_end(w);
        de_backend_jw_object_end(w);
    }
    de_backend_jw_array_end(w);
    if (ri->method == DE_BACKEND_POST || ri->method == DE_BACKEND_PUT ||
        ri->method == DE_BACKEND_PATCH) {
        de_backend_jw_key(w, DE_STR("requestBody"));
        de_backend_jw_object_begin(w);
        de_backend_jw_key(w, DE_STR("content"));
        de_backend_jw_object_begin(w);
        de_backend_jw_key(w, DE_STR("application/json"));
        de_backend_jw_object_begin(w);
        de_backend_jw_object_end(w);
        de_backend_jw_object_end(w);
        de_backend_jw_object_end(w);
    }
    de_backend_jw_key(w, DE_STR("responses"));
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("default"));
    de_backend_jw_object_begin(w);
    kv_str(w, "description", "an error (status 400 and up) has the Error body");
    de_backend_jw_key(w, DE_STR("content"));
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("application/json"));
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("schema"));
    de_backend_jw_object_begin(w);
    kv_str(w, "$ref", "#/components/schemas/Error");
    de_backend_jw_object_end(w);
    de_backend_jw_object_end(w);
    de_backend_jw_object_end(w);
    de_backend_jw_object_end(w);
    de_backend_jw_object_end(w);
    de_backend_jw_object_end(w);
}

static void write_string_prop(de_backend_jw *w, const char *name, const char *pattern) {
    de_backend_jw_key(w, de_str_from_cstr(name));
    de_backend_jw_object_begin(w);
    kv_str(w, "type", "string");
    if (pattern)
        kv_str(w, "pattern", pattern);
    de_backend_jw_object_end(w);
}

static void write_components(de_backend_jw *w) {
    de_backend_jw_key(w, DE_STR("components"));
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("securitySchemes"));
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("bearer"));
    de_backend_jw_object_begin(w);
    kv_str(w, "type", "http");
    kv_str(w, "scheme", "bearer");
    de_backend_jw_object_end(w);
    de_backend_jw_object_end(w);
    de_backend_jw_key(w, DE_STR("schemas"));
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("Error"));
    de_backend_jw_object_begin(w);
    kv_str(w, "type", "object");
    de_backend_jw_key(w, DE_STR("required"));
    de_backend_jw_array_begin(w);
    de_backend_jw_cstr(w, "error");
    de_backend_jw_array_end(w);
    de_backend_jw_key(w, DE_STR("properties"));
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("error"));
    de_backend_jw_object_begin(w);
    kv_str(w, "type", "object");
    de_backend_jw_key(w, DE_STR("required"));
    de_backend_jw_array_begin(w);
    de_backend_jw_cstr(w, "code");
    de_backend_jw_cstr(w, "message");
    de_backend_jw_cstr(w, "request_id");
    de_backend_jw_cstr(w, "details");
    de_backend_jw_array_end(w);
    de_backend_jw_key(w, DE_STR("properties"));
    de_backend_jw_object_begin(w);
    write_string_prop(w, "code", "^[a-z][a-z0-9_]*$");
    write_string_prop(w, "message", NULL);
    write_string_prop(w, "request_id", "^req_[0-9a-f]{16}$");
    de_backend_jw_key(w, DE_STR("details"));
    de_backend_jw_object_begin(w);
    kv_str(w, "type", "object");
    de_backend_jw_object_end(w);
    de_backend_jw_object_end(w);
    de_backend_jw_object_end(w);
    de_backend_jw_object_end(w);
    de_backend_jw_object_end(w);
    de_backend_jw_object_end(w);
    de_backend_jw_object_end(w);
}

#define SPEC_PATH_MAX 640

de_result de_backend_server_api_spec(const de_backend_server *srv, de_backend_jw *w) {
    if (!srv || !w)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_api_spec: NULL argument");
    const u32 n = de_backend_server_route_count(srv);
    de_backend_jw_object_begin(w);
    kv_str(w, "openapi", "3.1.0");
    de_backend_jw_key(w, DE_STR("info"));
    de_backend_jw_object_begin(w);
    kv_str(w, "title", "DEngine backend");
    kv_str(w, "version", "1");
    kv_str(w, "description",
           "Made from the server's route table. Lists take limit (1..100) and cursor and answer "
           "next_cursor; a POST may send Idempotency-Key (kept 24 hours; another body is 409); a "
           "deprecated route answers with a Sunset header.");
    de_backend_jw_object_end(w);
    de_backend_jw_key(w, DE_STR("paths"));
    de_backend_jw_object_begin(w);
    char path[SPEC_PATH_MAX], other[SPEC_PATH_MAX];
    for (u32 i = 0; i < n; ++i) {
        de_backend_route_info ri;
        if (de_backend_server_route_info(srv, i, &ri) != DE_OK || !route_path(&ri, path, sizeof path))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_server_api_spec: route %u", i);
        /* One path object per path: skip a path an earlier route already wrote. */
        bool seen = false;
        for (u32 j = 0; j < i && !seen; ++j) {
            de_backend_route_info rj;
            seen = de_backend_server_route_info(srv, j, &rj) == DE_OK &&
                   route_path(&rj, other, sizeof other) && strcmp(path, other) == 0;
        }
        if (seen)
            continue;
        de_backend_jw_key(w, de_str_from_cstr(path));
        de_backend_jw_object_begin(w);
        for (u32 j = i; j < n; ++j) {
            de_backend_route_info rj;
            if (de_backend_server_route_info(srv, j, &rj) == DE_OK &&
                route_path(&rj, other, sizeof other) && strcmp(path, other) == 0)
                write_operation(w, &rj);
        }
        de_backend_jw_object_end(w);
    }
    de_backend_jw_object_end(w);
    write_components(w);
    de_backend_jw_object_end(w);
    return DE_OK;
}
