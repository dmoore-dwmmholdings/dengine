/*
 * game_config.c: the [backend] block of game.toml (DENG-954, Disegno DBE-R23).
 *
 * The game declares its backend needs in game.toml; this file checks the block strictly (an
 * unknown key or an out-of-range value fails with "<file>:<line>: backend.<key>: <why>") and turns
 * it into the tenant config that de_backend_tenancy_apply takes. de_backend_game_config_from_tenant
 * reads such a config back, so the generated config round-trips (DBE-R23.AC2).
 */
#include "backend_internal.h"
#include "core/de_toml_internal.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define GC_PATH_MAX 96

typedef struct gc_parser {
    const char *source;
    de_backend_game_config *cfg;
} gc_parser;

static de_result gc_fail(const gc_parser *p, const toml_datum_t *d, const char *path,
                         const char *fmt, ...) DE_PRINTF_FMT(4, 5);
static de_result gc_fail(const gc_parser *p, const toml_datum_t *d, const char *path,
                         const char *fmt, ...) {
    char msg[192];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof msg, fmt, args);
    va_end(args);
    if (d != NULL && d->lineno > 0)
        return DE_FAIL(DE_ERR_PARSE, "%s:%d: %s: %s", p->source, d->lineno, path, msg);
    return DE_FAIL(DE_ERR_PARSE, "%s: %s: %s", p->source, path, msg);
}

static bool key_is(const toml_datum_t *tab, int32_t i, const char *name) {
    const size_t n = strlen(name);
    return (size_t)tab->u.tab.len[i] == n && memcmp(tab->u.tab.key[i], name, n) == 0;
}

static bool tenant_id_ok(const char *s, size_t n) {
    if (n < 2 || n > 32 || s[0] < 'a' || s[0] > 'z' || (n == 7 && memcmp(s, "account", 7) == 0))
        return false;
    for (size_t i = 1; i < n; ++i) {
        const char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static bool ascii_ok(const char *s, size_t n, size_t max) {
    if (n < 1 || n > max)
        return false;
    for (size_t i = 0; i < n; ++i) {
        if ((unsigned char)s[i] < 0x20 || (unsigned char)s[i] > 0x7e)
            return false;
    }
    return true;
}

static de_result gc_int(const gc_parser *p, const toml_datum_t *v, const char *path, i64 lo,
                        i64 hi, i64 *out) {
    if (v->type != TOML_INT64)
        return gc_fail(p, v, path, "must be an integer");
    if (v->u.int64 < lo || v->u.int64 > hi)
        return gc_fail(p, v, path, "must be %lld to %lld, found %lld", (long long)lo,
                       (long long)hi, (long long)v->u.int64);
    *out = v->u.int64;
    return DE_OK;
}

static de_result gc_str(const gc_parser *p, const toml_datum_t *v, const char *path, size_t max,
                        char *dst) {
    if (v->type != TOML_STRING)
        return gc_fail(p, v, path, "must be a string");
    if (!ascii_ok(v->u.str.ptr, (size_t)v->u.str.len, max))
        return gc_fail(p, v, path, "must be 1 to %u printable ASCII characters", (unsigned)max);
    memcpy(dst, v->u.str.ptr, (size_t)v->u.str.len);
    dst[v->u.str.len] = 0;
    return DE_OK;
}

static u32 provider_bit(const char *s, size_t n) {
    static const struct {
        const char *name;
        u32 bit;
    } k[] = {{"apple", DE_BACKEND_AUTH_APPLE},
             {"steam", DE_BACKEND_AUTH_STEAM},
             {"device", DE_BACKEND_AUTH_DEVICE},
             {"dev", DE_BACKEND_AUTH_DEV}};
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
        if (strlen(k[i].name) == n && memcmp(k[i].name, s, n) == 0)
            return k[i].bit;
    }
    return 0;
}

/* One JSON cap: its key in [backend.json_limits] (tenant) and as max_json_* in [backend] (server),
 * its upper bound and its field in de_backend_json_caps. */
typedef struct gc_json_cap {
    const char *tenant_key;
    const char *server_key;
    i64 hi;
    size_t off;
} gc_json_cap;

static const gc_json_cap k_json_caps[] = {
    {"max_depth", "max_json_depth", DE_BACKEND_JSON_DEPTH_MAX,
     offsetof(de_backend_json_caps, max_depth)},
    {"max_string_bytes", "max_json_string_bytes", 0xffffffffll,
     offsetof(de_backend_json_caps, max_string_bytes)},
    {"max_array_len", "max_json_array_len", 0xffffffffll,
     offsetof(de_backend_json_caps, max_array_len)},
    {"max_members", "max_json_members", 0xffffffffll,
     offsetof(de_backend_json_caps, max_members)},
    {"max_values", "max_json_values", 0xffffffffll, offsetof(de_backend_json_caps, max_values)},
};
#define GC_JSON_CAPS (sizeof k_json_caps / sizeof k_json_caps[0])

static u32 *json_cap_field(de_backend_json_caps *c, const gc_json_cap *k) {
    return (u32 *)(void *)((char *)c + k->off);
}

static u32 json_cap_get(const de_backend_json_caps *c, const gc_json_cap *k) {
    return *(const u32 *)(const void *)((const char *)c + k->off);
}

static de_result gc_json_limits(gc_parser *p, const toml_datum_t *t) {
    for (int32_t i = 0; i < t->u.tab.size; ++i) {
        const toml_datum_t *v = &t->u.tab.value[i];
        char path[GC_PATH_MAX];
        snprintf(path, sizeof path, "backend.json_limits.%.*s",
                 t->u.tab.len[i] > 48 ? 48 : t->u.tab.len[i], t->u.tab.key[i]);
        const gc_json_cap *k = NULL;
        for (size_t c = 0; c < GC_JSON_CAPS; ++c) {
            if (key_is(t, i, k_json_caps[c].tenant_key))
                k = &k_json_caps[c];
        }
        if (!k)
            return gc_fail(p, v, path, "unknown key");
        i64 n = 0;
        DE_TRY(gc_int(p, v, path, 1, k->hi, &n));
        *json_cap_field(&p->cfg->json_limits, k) = (u32)n;
    }
    return DE_OK;
}

static de_result gc_hooks(gc_parser *p, const toml_datum_t *t) {
    de_backend_game_config *c = p->cfg;
    c->has_hooks = true;
    for (int32_t i = 0; i < t->u.tab.size; ++i) {
        const toml_datum_t *v = &t->u.tab.value[i];
        char path[GC_PATH_MAX];
        snprintf(path, sizeof path, "backend.hooks.%.*s", t->u.tab.len[i] > 48 ? 48 : t->u.tab.len[i],
                 t->u.tab.key[i]);
        i64 n = 0;
        if (key_is(t, i, "timeout_ms")) {
            DE_TRY(gc_int(p, v, path, 1, 60000, &n));
            c->hook_timeout_ms = (u32)n;
        } else if (key_is(t, i, "cpu_ms")) {
            DE_TRY(gc_int(p, v, path, 1, 60000, &n));
            c->hook_cpu_ms = (u32)n;
        } else if (key_is(t, i, "memory_bytes")) {
            DE_TRY(gc_int(p, v, path, 65536, 1073741824, &n));
            c->hook_memory_bytes = (u32)n;
        } else if (key_is(t, i, "publish_default")) {
            DE_TRY(gc_str(p, v, path, 6, c->publish_default));
            if (strcmp(c->publish_default, "allow") != 0 &&
                strcmp(c->publish_default, "review") != 0 && strcmp(c->publish_default, "deny") != 0)
                return gc_fail(p, v, path, "must be \"allow\", \"review\" or \"deny\"");
        } else if (key_is(t, i, "module")) {
            DE_TRY(gc_str(p, v, path, 64, c->hook_module));
        } else if (key_is(t, i, "session_plugin")) {
            DE_TRY(gc_str(p, v, path, 64, c->session_plugin));
        } else {
            return gc_fail(p, v, path, "unknown key");
        }
    }
    return DE_OK;
}

static de_result gc_dev(gc_parser *p, const toml_datum_t *t) {
    for (int32_t i = 0; i < t->u.tab.size; ++i) {
        const toml_datum_t *v = &t->u.tab.value[i];
        char path[GC_PATH_MAX];
        snprintf(path, sizeof path, "backend.dev.%.*s", t->u.tab.len[i] > 48 ? 48 : t->u.tab.len[i],
                 t->u.tab.key[i]);
        i64 n = 0;
        if (key_is(t, i, "port")) {
            DE_TRY(gc_int(p, v, path, 1024, 65535, &n));
            p->cfg->dev_port = (u16)n;
        } else {
            return gc_fail(p, v, path, "unknown key");
        }
    }
    return DE_OK;
}

static de_result gc_backend(gc_parser *p, const toml_datum_t *b) {
    de_backend_game_config *c = p->cfg;
    bool has_tenant = false, has_providers = false;
    for (int32_t i = 0; i < b->u.tab.size; ++i) {
        const toml_datum_t *v = &b->u.tab.value[i];
        char path[GC_PATH_MAX];
        snprintf(path, sizeof path, "backend.%.*s", b->u.tab.len[i] > 48 ? 48 : b->u.tab.len[i],
                 b->u.tab.key[i]);
        i64 n = 0;
        if (key_is(b, i, "tenant")) {
            if (v->type != TOML_STRING || !tenant_id_ok(v->u.str.ptr, (size_t)v->u.str.len))
                return gc_fail(p, v, path,
                               "must be a tenant id: ^[a-z][a-z0-9_-]{1,31}$, not \"account\"");
            memcpy(c->tenant, v->u.str.ptr, (size_t)v->u.str.len);
            has_tenant = true;
        } else if (key_is(b, i, "environment")) {
            char env[16] = {0};
            DE_TRY(gc_str(p, v, path, 10, env));
            if (strcmp(env, "dev") == 0)
                c->dev = true;
            else if (strcmp(env, "production") != 0)
                return gc_fail(p, v, path, "must be \"production\" or \"dev\"");
        } else if (key_is(b, i, "providers")) {
            if (v->type != TOML_ARRAY || v->u.arr.size < 1)
                return gc_fail(p, v, path, "must be a non-empty array of provider names");
            for (int32_t j = 0; j < v->u.arr.size; ++j) {
                const toml_datum_t *e = &v->u.arr.elem[j];
                const u32 bit = e->type == TOML_STRING
                                    ? provider_bit(e->u.str.ptr, (size_t)e->u.str.len)
                                    : 0;
                if (!bit)
                    return gc_fail(p, e, path,
                                   "must be \"apple\", \"steam\", \"device\" or \"dev\"");
                if (c->providers & bit)
                    return gc_fail(p, e, path, "\"%s\" is listed twice", e->u.str.ptr);
                c->providers |= bit;
            }
            has_providers = true;
        } else if (key_is(b, i, "apple_audiences")) {
            if (v->type != TOML_ARRAY || v->u.arr.size < 1 ||
                v->u.arr.size > (int32_t)DE_BACKEND_GAME_AUDIENCES_MAX)
                return gc_fail(p, v, path, "must be an array of 1 to %u strings",
                               DE_BACKEND_GAME_AUDIENCES_MAX);
            for (int32_t j = 0; j < v->u.arr.size; ++j)
                DE_TRY(gc_str(p, &v->u.arr.elem[j], path, 255, c->apple_audiences[j]));
            c->apple_audience_count = (u32)v->u.arr.size;
        } else if (key_is(b, i, "steam_app_id")) {
            DE_TRY(gc_int(p, v, path, 1, 0xffffffffll, &n));
            c->steam_app_id = (u32)n;
        } else if (key_is(b, i, "max_body_bytes")) {
            DE_TRY(gc_int(p, v, path, 1, 67108864, &n));
            c->max_body_bytes = (u32)n;
        } else if (key_is(b, i, "json_limits")) {
            if (v->type != TOML_TABLE)
                return gc_fail(p, v, path, "must be a table");
            DE_TRY(gc_json_limits(p, v));
        } else if (key_is(b, i, "hooks")) {
            if (v->type != TOML_TABLE)
                return gc_fail(p, v, path, "must be a table");
            DE_TRY(gc_hooks(p, v));
        } else if (key_is(b, i, "dev")) {
            if (v->type != TOML_TABLE)
                return gc_fail(p, v, path, "must be a table");
            DE_TRY(gc_dev(p, v));
        } else {
            const gc_json_cap *k = NULL;
            for (size_t ci = 0; ci < GC_JSON_CAPS; ++ci) {
                if (key_is(b, i, k_json_caps[ci].server_key))
                    k = &k_json_caps[ci];
            }
            if (!k)
                return gc_fail(p, v, path, "unknown key");
            DE_TRY(gc_int(p, v, path, 1, k->hi, &n));
            *json_cap_field(&c->server_json, k) = (u32)n;
        }
    }
    if (!has_tenant)
        return gc_fail(p, b, "backend.tenant", "is required");
    if (!has_providers)
        return gc_fail(p, b, "backend.providers", "is required");
    if ((c->providers & DE_BACKEND_AUTH_DEV) && !c->dev)
        return gc_fail(p, b, "backend.providers", "\"dev\" needs environment = \"dev\"");
    if ((c->providers & DE_BACKEND_AUTH_APPLE) && c->apple_audience_count == 0)
        return gc_fail(p, b, "backend.apple_audiences", "\"apple\" needs an audience");
    if ((c->providers & DE_BACKEND_AUTH_STEAM) && c->steam_app_id == 0)
        return gc_fail(p, b, "backend.steam_app_id", "\"steam\" needs an app id");
    return DE_OK;
}

de_result de_backend_game_config_parse(const char *text, size_t len, const char *source,
                                       de_backend_game_config *out) {
    if (!out || (!text && len) || len > 0x7fffffffu)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_game_config_parse: bad arguments");
    memset(out, 0, sizeof *out);
    gc_parser p = {source ? source : "game.toml", out};
    toml_result_t res = de__toml_parse(NULL, text ? text : "", (int)len);
    if (!res.ok) {
        const de_result r = DE_FAIL(DE_ERR_PARSE, "%s: %s", p.source, res.errmsg);
        de__toml_free(res);
        return r;
    }
    const toml_datum_t *top = &res.toptab;
    const toml_datum_t *b = NULL;
    for (int32_t i = 0; i < top->u.tab.size; ++i) {
        if (key_is(top, i, "backend"))
            b = &top->u.tab.value[i];
    }
    de_result r = DE_OK;
    if (!b)
        r = DE_FAIL(DE_ERR_NOT_FOUND, "%s: no [backend] table", p.source);
    else if (b->type != TOML_TABLE)
        r = gc_fail(&p, b, "backend", "must be a table");
    else
        r = gc_backend(&p, b);
    de__toml_free(res);
    if (r != DE_OK)
        memset(out, 0, sizeof *out);
    return r;
}

de_result de_backend_game_config_write_tenant(const de_backend_game_config *c, de_backend_jw *jw) {
    if (!c || !jw || !tenant_id_ok(c->tenant, strlen(c->tenant)))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_game_config_write_tenant: bad config");
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("id"));
    de_backend_jw_cstr(jw, c->tenant);
    de_backend_jw_key(jw, DE_STR("version"));
    de_backend_jw_i64(jw, 1);
    de_backend_jw_key(jw, DE_STR("environment"));
    de_backend_jw_cstr(jw, c->dev ? "dev" : "production");
    if (c->max_body_bytes) {
        de_backend_jw_key(jw, DE_STR("max_body_bytes"));
        de_backend_jw_i64(jw, c->max_body_bytes);
    }
    de_backend_jw_key(jw, DE_STR("auth"));
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("providers"));
    de_backend_jw_array_begin(jw);
    static const char *const names[] = {"apple", "steam", "device", "dev"};
    for (u32 i = 0; i < 4; ++i) {
        if (c->providers & (1u << i))
            de_backend_jw_cstr(jw, names[i]);
    }
    de_backend_jw_array_end(jw);
    if (c->apple_audience_count) {
        de_backend_jw_key(jw, DE_STR("apple_audiences"));
        de_backend_jw_array_begin(jw);
        for (u32 i = 0; i < c->apple_audience_count && i < DE_BACKEND_GAME_AUDIENCES_MAX; ++i)
            de_backend_jw_cstr(jw, c->apple_audiences[i]);
        de_backend_jw_array_end(jw);
    }
    if (c->steam_app_id) {
        de_backend_jw_key(jw, DE_STR("steam_app_id"));
        de_backend_jw_i64(jw, c->steam_app_id);
    }
    de_backend_jw_object_end(jw);
    bool any_cap = false;
    for (size_t i = 0; i < GC_JSON_CAPS; ++i) {
        any_cap = any_cap || json_cap_get(&c->json_limits, &k_json_caps[i]) != 0;
    }
    if (any_cap) {
        de_backend_jw_key(jw, DE_STR("json_limits"));
        de_backend_jw_object_begin(jw);
        for (size_t i = 0; i < GC_JSON_CAPS; ++i) {
            const u32 val = json_cap_get(&c->json_limits, &k_json_caps[i]);
            if (val) {
                de_backend_jw_key(jw, de_str_from_cstr(k_json_caps[i].tenant_key));
                de_backend_jw_i64(jw, val);
            }
        }
        de_backend_jw_object_end(jw);
    }
    if (c->has_hooks) {
        de_backend_jw_key(jw, DE_STR("hooks"));
        de_backend_jw_object_begin(jw);
        if (c->hook_timeout_ms) {
            de_backend_jw_key(jw, DE_STR("timeout_ms"));
            de_backend_jw_i64(jw, c->hook_timeout_ms);
        }
        if (c->hook_cpu_ms) {
            de_backend_jw_key(jw, DE_STR("cpu_ms"));
            de_backend_jw_i64(jw, c->hook_cpu_ms);
        }
        if (c->hook_memory_bytes) {
            de_backend_jw_key(jw, DE_STR("memory_bytes"));
            de_backend_jw_i64(jw, c->hook_memory_bytes);
        }
        if (c->publish_default[0]) {
            de_backend_jw_key(jw, DE_STR("publish_default"));
            de_backend_jw_cstr(jw, c->publish_default);
        }
        if (c->hook_module[0]) {
            de_backend_jw_key(jw, DE_STR("module"));
            de_backend_jw_cstr(jw, c->hook_module);
        }
        if (c->session_plugin[0]) {
            de_backend_jw_key(jw, DE_STR("session_plugin"));
            de_backend_jw_cstr(jw, c->session_plugin);
        }
        de_backend_jw_object_end(jw);
    }
    de_backend_jw_object_end(jw);
    return DE_OK;
}

/* Copies string `v` into `dst` (cap bytes with the NUL); false when it is not a fitting string. */
static bool copy_str(const de_backend_json *v, char *dst, size_t cap) {
    const de_str s = de_backend_json_string(v);
    if (!s.ptr || s.len == 0 || s.len >= cap || memchr(s.ptr, 0, s.len))
        return false;
    memcpy(dst, s.ptr, s.len);
    dst[s.len] = 0;
    return true;
}

static bool get_u32(const de_backend_json *v, i64 lo, i64 hi, u32 *out) {
    i64 n = 0;
    if (!de_backend_json_i64(v, &n) || n < lo || n > hi)
        return false;
    *out = (u32)n;
    return true;
}

de_result de_backend_game_config_from_tenant(de_str json, de_backend_game_config *out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_game_config_from_tenant: NULL out");
    memset(out, 0, sizeof *out);
    de_backend_json_doc *doc = NULL;
    DE_TRY(de_backend_json_parse(NULL, json, 0, &doc, NULL));
    const de_backend_json *root = de_backend_json_doc_root(doc);
    bool ok = de_backend_json_type_of(root) == DE_BACKEND_JSON_OBJECT &&
              copy_str(de_backend_json_get(root, "id"), out->tenant, sizeof out->tenant);
    const de_backend_json *env = de_backend_json_get(root, "environment");
    if (ok && env) {
        char e[16];
        ok = copy_str(env, e, sizeof e) && (strcmp(e, "dev") == 0 || strcmp(e, "production") == 0);
        out->dev = ok && strcmp(e, "dev") == 0;
    }
    const de_backend_json *mb = de_backend_json_get(root, "max_body_bytes");
    if (ok && mb)
        ok = get_u32(mb, 1, 67108864, &out->max_body_bytes);
    const de_backend_json *auth = de_backend_json_get(root, "auth");
    const de_backend_json *prov = de_backend_json_get(auth, "providers");
    for (u32 i = 0; ok && i < de_backend_json_count(prov); ++i) {
        const de_str s = de_backend_json_string(de_backend_json_at(prov, i));
        const u32 bit = s.ptr ? provider_bit(s.ptr, s.len) : 0;
        ok = bit != 0 && !(out->providers & bit);
        out->providers |= bit;
    }
    const de_backend_json *aud = de_backend_json_get(auth, "apple_audiences");
    const u32 an = de_backend_json_count(aud);
    ok = ok && an <= DE_BACKEND_GAME_AUDIENCES_MAX;
    for (u32 i = 0; ok && i < an; ++i)
        ok = copy_str(de_backend_json_at(aud, i), out->apple_audiences[i], 256);
    out->apple_audience_count = an;
    const de_backend_json *app = de_backend_json_get(auth, "steam_app_id");
    if (ok && app)
        ok = get_u32(app, 1, 0xffffffffll, &out->steam_app_id);
    const de_backend_json *h = de_backend_json_get(root, "hooks");
    if (ok && h) {
        out->has_hooks = true;
        const de_backend_json *v;
        if (ok && (v = de_backend_json_get(h, "timeout_ms")) != NULL)
            ok = get_u32(v, 1, 60000, &out->hook_timeout_ms);
        if (ok && (v = de_backend_json_get(h, "cpu_ms")) != NULL)
            ok = get_u32(v, 1, 60000, &out->hook_cpu_ms);
        if (ok && (v = de_backend_json_get(h, "memory_bytes")) != NULL)
            ok = get_u32(v, 65536, 1073741824, &out->hook_memory_bytes);
        if (ok && (v = de_backend_json_get(h, "publish_default")) != NULL)
            ok = copy_str(v, out->publish_default, sizeof out->publish_default);
        if (ok && (v = de_backend_json_get(h, "module")) != NULL)
            ok = copy_str(v, out->hook_module, sizeof out->hook_module);
        if (ok && (v = de_backend_json_get(h, "session_plugin")) != NULL)
            ok = copy_str(v, out->session_plugin, sizeof out->session_plugin);
    }
    const de_backend_json *jl = de_backend_json_get(root, "json_limits");
    for (size_t i = 0; ok && jl && i < GC_JSON_CAPS; ++i) {
        const de_backend_json *v = de_backend_json_get(jl, k_json_caps[i].tenant_key);
        u32 n = 0;
        if (v) {
            ok = get_u32(v, 1, k_json_caps[i].hi, &n);
            *json_cap_field(&out->json_limits, &k_json_caps[i]) = n;
        }
    }
    de_backend_json_doc_destroy(doc);
    if (!ok) {
        memset(out, 0, sizeof *out);
        return DE_FAIL(DE_ERR_PARSE, "de_backend_game_config_from_tenant: not a config it wrote");
    }
    return DE_OK;
}
