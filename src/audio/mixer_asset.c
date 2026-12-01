/*
 * mixer_asset.c: the mixer asset `*.mixer.toml` (DENG-1223). Reads DIDE's format
 * (crates/dide-assets/src/mixer.rs) with DIDE's messages, but refuses at the first problem
 * where DIDE lists them all. Makes the engine's bus graph match a parsed file.
 */
#include "audio/audio_mixer.h"
#include "audio/audio_internal.h"
#include "audio/audio_preview.h"
#include "core/de_toml_internal.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static const de__mixer_param_info EQ[] = {
    {"low_db", -24, 24, 0},       {"low_hz", 20, 1000, 200},       {"mid_db", -24, 24, 0},
    {"mid_hz", 100, 8000, 1000},  {"high_db", -24, 24, 0},         {"high_hz", 1000, 20000, 6000},
};
static const de__mixer_param_info LOWPASS[] = {
    {"cutoff_hz", 20, 20000, 20000}, {"resonance", 0.1f, 10, 0.707f}};
static const de__mixer_param_info HIGHPASS[] = {
    {"cutoff_hz", 20, 20000, 20}, {"resonance", 0.1f, 10, 0.707f}};
static const de__mixer_param_info COMPRESSOR[] = {
    {"threshold_db", -60, 0, -18}, {"ratio", 1, 20, 4},      {"attack_ms", 0.1f, 200, 10},
    {"release_ms", 5, 2000, 100},  {"makeup_db", 0, 24, 0},
};
static const de__mixer_param_info LIMITER[] = {{"ceiling_db", -24, 0, -1},
                                               {"release_ms", 1, 1000, 50}};
static const de__mixer_param_info REVERB[] = {
    {"decay", 0.1f, 20, 1.5f}, {"pre_delay_ms", 0, 200, 20}, {"damping", 0, 1, 0.5f}, {"wet", 0, 1, 0.3f}};
static const de__mixer_param_info DELAY[] = {
    {"time_ms", 1, 2000, 250}, {"feedback", 0, 0.95f, 0.35f}, {"wet", 0, 1, 0.25f}};
static const de__mixer_param_info DUCK[] = {
    {"depth_db", -60, 0, -12}, {"attack_ms", 0.1f, 1000, 10}, {"release_ms", 5, 5000, 250}};

#define N(x) ((u32)(sizeof(x) / sizeof((x)[0])))
static const struct {
    const char *name;
    de_effect_kind kind;
    const de__mixer_param_info *params;
    u32 count;
} KINDS[] = {
    {"eq", DE_FX_EQ, EQ, N(EQ)},
    {"lowpass", DE_FX_LOWPASS, LOWPASS, N(LOWPASS)},
    {"highpass", DE_FX_HIGHPASS, HIGHPASS, N(HIGHPASS)},
    {"compressor", DE_FX_COMPRESSOR, COMPRESSOR, N(COMPRESSOR)},
    {"limiter", DE_FX_LIMITER, LIMITER, N(LIMITER)},
    {"reverb", DE_FX_REVERB, REVERB, N(REVERB)},
    {"delay", DE_FX_DELAY, DELAY, N(DELAY)},
};

const de__mixer_param_info *de__mixer_effect_params(de_effect_kind kind, u32 *count) {
    for (u32 i = 0; i < N(KINDS); ++i)
        if (KINDS[i].kind == kind) {
            *count = KINDS[i].count;
            return KINDS[i].params;
        }
    *count = 0;
    return NULL;
}

f32 de__mixer_db_to_gain(f32 db) {
    return db <= -80 ? 0 : powf(10, db / 20);
}

typedef struct mx_parser {
    char *err;
    size_t cap;
} mx_parser;

static de_result fail(const mx_parser *p, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (p->err && p->cap)
        vsnprintf(p->err, p->cap, fmt, ap);
    va_end(ap);
    return DE_ERR_PARSE;
}

static bool valid_name(const char *n, int len) {
    if (len <= 0 || len > DE__MIXER_NAME_MAX)
        return false;
    for (int i = 0; i < len; ++i) {
        char c = n[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
            return false;
    }
    return true;
}

static bool num(const toml_datum_t *v, f64 *out) {
    if (v->type == TOML_FP64)
        *out = v->u.fp64;
    else if (v->type == TOML_INT64)
        *out = (f64)v->u.int64;
    else
        return false;
    return true;
}

static bool in_range(f64 v, const de__mixer_param_info *d) {
    return v >= d->min - 1e-6 && v <= d->max + 1e-6;
}

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        de_result r_ = (expr);                                                                     \
        if (r_ != DE_OK)                                                                           \
            return r_;                                                                             \
    } while (0)

static de_result read_effect(const mx_parser *p, const char *bus, u32 i, const toml_datum_t *t,
                             de__mixer_effect *e) {
    char where[96];
    snprintf(where, sizeof where, "bus %s effect %u", bus, i + 1);
    if (t->type != TOML_TABLE)
        return fail(p, "%s: not a table", where);
    toml_datum_t kind = toml_get(*t, "kind");
    const char *ks = kind.type == TOML_STRING ? kind.u.s : "";
    u32 k = 0;
    while (k < N(KINDS) && strcmp(KINDS[k].name, ks) != 0)
        ++k;
    if (k == N(KINDS))
        return fail(p, "%s: unknown kind \"%s\"", where, ks);
    memset(e, 0, sizeof *e);
    e->kind = KINDS[k].kind;
    for (u32 j = 0; j < KINDS[k].count; ++j)
        e->params[j] = KINDS[k].params[j].def;
    for (int32_t j = 0; j < t->u.tab.size; ++j) {
        const char *key = t->u.tab.key[j];
        const toml_datum_t *v = &t->u.tab.value[j];
        if (strcmp(key, "kind") == 0)
            continue;
        if (strcmp(key, "bypass") == 0) {
            if (v->type != TOML_BOOLEAN)
                return fail(p, "%s: bypass is not true or false", where);
            e->bypass = v->u.boolean;
            continue;
        }
        u32 q = 0;
        while (q < KINDS[k].count && strcmp(KINDS[k].params[q].name, key) != 0)
            ++q;
        if (q == KINDS[k].count)
            return fail(p, "%s: %s has no parameter \"%s\"", where, ks, key);
        f64 x;
        if (!num(v, &x))
            return fail(p, "%s: %s is not a number", where, key);
        const de__mixer_param_info *d = &KINDS[k].params[q];
        if (!in_range(x, d))
            return fail(p, "%s: %s %g is outside %g to %g", where, key, x, (f64)d->min,
                        (f64)d->max);
        e->params[q] = (f32)x;
    }
    return DE_OK;
}

static int find_bus(const de__mixer_desc *d, const char *name) {
    for (u32 i = 0; i < d->bus_count; ++i)
        if (strcmp(d->buses[i].name, name) == 0)
            return (int)i;
    return -1;
}

static de_result read_buses(const mx_parser *p, const toml_datum_t *t, de__mixer_desc *out) {
    de__mixer_bus raw[DE__MIXER_MAX_BUSES];
    char parent[DE__MIXER_MAX_BUSES][DE__MIXER_NAME_MAX + 1];
    bool has_parent[DE__MIXER_MAX_BUSES];
    u32 n = 0;
    if (t->type == TOML_TABLE) {
        for (int32_t i = 0; i < t->u.tab.size; ++i) {
            const char *name = t->u.tab.key[i];
            const toml_datum_t *b = &t->u.tab.value[i];
            if (!valid_name(name, t->u.tab.len[i]))
                return fail(p, "bus \"%s\": names are a-z, 0-9 and _, at most %d", name,
                            DE__MIXER_NAME_MAX);
            if (b->type != TOML_TABLE)
                return fail(p, "bus %s: not a table", name);
            if (n == DE__MIXER_MAX_BUSES)
                return fail(p, "more than %d buses", DE__MIXER_MAX_BUSES);
            de__mixer_bus *o = &raw[n];
            memset(o, 0, sizeof *o);
            memcpy(o->name, name, (size_t)t->u.tab.len[i] + 1);
            toml_datum_t v = toml_get(*b, "volume_db");
            f64 db = 0;
            if (v.type != TOML_UNKNOWN && !num(&v, &db))
                return fail(p, "bus %s: volume_db is not a number", name);
            if (!(db >= -80 && db <= 12))
                return fail(p, "bus %s: volume_db %g is outside -80 to 12", name, db);
            o->volume_db = (f32)db;
            toml_datum_t fx = toml_get(*b, "effects");
            if (fx.type != TOML_UNKNOWN && fx.type != TOML_ARRAY)
                return fail(p, "bus %s: effects is not a list", name);
            if (fx.type == TOML_ARRAY) {
                if (fx.u.arr.size > DE__MIXER_MAX_EFFECTS)
                    return fail(p, "bus %s: more than %d effects", name, DE__MIXER_MAX_EFFECTS);
                for (int32_t e = 0; e < fx.u.arr.size; ++e)
                    CHECK(read_effect(p, name, (u32)e, &fx.u.arr.elem[e], &o->effects[e]));
                o->effect_count = (u32)fx.u.arr.size;
            }
            toml_datum_t pv = toml_get(*b, "parent");
            has_parent[n] = pv.type != TOML_UNKNOWN;
            parent[n][0] = 0;
            if (has_parent[n]) {
                if (pv.type != TOML_STRING || pv.u.str.len > DE__MIXER_NAME_MAX)
                    return fail(p, "bus %s: parent is not a bus name", name);
                memcpy(parent[n], pv.u.s, (size_t)pv.u.str.len + 1);
            }
            ++n;
        }
    }
    /* Sort by name (DIDE reads a sorted table), then check the parents. */
    u32 idx[DE__MIXER_MAX_BUSES];
    for (u32 i = 0; i < n; ++i) {
        u32 at = i;
        while (at > 0 && strcmp(raw[idx[at - 1]].name, raw[i].name) > 0) {
            idx[at] = idx[at - 1];
            --at;
        }
        idx[at] = i;
    }
    bool master = false;
    for (u32 i = 0; i < n; ++i)
        master |= strcmp(raw[i].name, "master") == 0;
    if (!master)
        return fail(p, "no master bus");
    for (u32 j = 0; j < n; ++j) {
        u32 i = idx[j];
        bool is_master = strcmp(raw[i].name, "master") == 0;
        if (has_parent[i] && is_master)
            return fail(p, "bus master: has a parent");
        if (!has_parent[i] && !is_master)
            return fail(p, "bus %s: no parent (only master has none)", raw[i].name);
        if (has_parent[i]) {
            bool known = false;
            for (u32 k = 0; k < n && !known; ++k)
                known = strcmp(raw[k].name, parent[i]) == 0;
            if (!known)
                return fail(p, "bus %s: no parent bus \"%s\"", raw[i].name, parent[i]);
        }
    }
    /* Waves: a bus is ready once its parent is placed. */
    bool placed[DE__MIXER_MAX_BUSES] = {0};
    out->bus_count = 0;
    while (out->bus_count < n) {
        u32 wave[DE__MIXER_MAX_BUSES], w = 0;
        for (u32 j = 0; j < n; ++j) {
            u32 i = idx[j];
            if (!placed[i] && (!has_parent[i] || find_bus(out, parent[i]) >= 0))
                wave[w++] = i;
        }
        if (w == 0) {
            for (u32 j = 0; j < n; ++j)
                if (!placed[idx[j]])
                    return fail(p, "bus %s: its parents form a cycle", raw[idx[j]].name);
        }
        for (u32 k = 0; k < w; ++k) {
            u32 i = wave[k];
            de__mixer_bus *o = &out->buses[out->bus_count];
            *o = raw[i];
            o->parent = has_parent[i] ? (u32)find_bus(out, parent[i]) : out->bus_count;
            out->effect_total += o->effect_count;
            placed[i] = true;
            ++out->bus_count;
        }
    }
    return DE_OK;
}

static de_result read_ducking(const mx_parser *p, const toml_datum_t *top, de__mixer_desc *out) {
    toml_datum_t mixer = toml_get(*top, "mixer");
    if (mixer.type != TOML_TABLE)
        return DE_OK;
    toml_datum_t rows = toml_get(mixer, "ducking");
    if (rows.type == TOML_UNKNOWN)
        return DE_OK;
    if (rows.type != TOML_ARRAY)
        return fail(p, "mixer: ducking is not a list");
    for (int32_t i = 0; i < rows.u.arr.size; ++i) {
        char where[32];
        snprintf(where, sizeof where, "ducking %d", i + 1);
        const toml_datum_t *r = &rows.u.arr.elem[i];
        if (r->type != TOML_TABLE)
            return fail(p, "%s: not a table", where);
        if (out->duck_count == DE__MIXER_MAX_DUCKS)
            return fail(p, "more than %d ducking rows", DE__MIXER_MAX_DUCKS);
        de__mixer_duck *d = &out->ducks[out->duck_count];
        const char *names[2] = {"target", "key"};
        int bus[2];
        for (int k = 0; k < 2; ++k) {
            toml_datum_t s = toml_get(*r, names[k]);
            const char *v = s.type == TOML_STRING ? s.u.s : "";
            bus[k] = find_bus(out, v);
            if (bus[k] < 0)
                return fail(p, "%s: no %s bus \"%s\"", where, names[k], v);
        }
        if (bus[0] == bus[1])
            return fail(p, "%s: a bus can't duck itself", where);
        d->target = (u32)bus[0];
        d->key = (u32)bus[1];
        f32 *dst[3] = {&d->depth_db, &d->attack_ms, &d->release_ms};
        for (u32 k = 0; k < 3; ++k) {
            toml_datum_t v = toml_get(*r, DUCK[k].name);
            f64 x = DUCK[k].def;
            if (v.type != TOML_UNKNOWN && !num(&v, &x))
                return fail(p, "%s: %s is not a number", where, DUCK[k].name);
            if (!in_range(x, &DUCK[k]))
                return fail(p, "%s: %s %g is outside %g to %g", where, DUCK[k].name, x,
                            (f64)DUCK[k].min, (f64)DUCK[k].max);
            *dst[k] = (f32)x;
        }
        ++out->duck_count;
    }
    return DE_OK;
}

static de_result read_snapshots(const mx_parser *p, const toml_datum_t *top, de__mixer_desc *out) {
    toml_datum_t t = toml_get(*top, "snapshots");
    if (t.type == TOML_UNKNOWN)
        return DE_OK;
    if (t.type != TOML_TABLE)
        return fail(p, "snapshots is not a table");
    for (int32_t i = 0; i < t.u.tab.size; ++i) {
        const char *name = t.u.tab.key[i];
        const toml_datum_t *s = &t.u.tab.value[i];
        if (!valid_name(name, t.u.tab.len[i]))
            return fail(p, "snapshot \"%s\": names are a-z, 0-9 and _, at most %d", name,
                        DE__MIXER_NAME_MAX);
        if (s->type != TOML_TABLE)
            return fail(p, "snapshot %s: not a table", name);
        if (out->snapshot_count == DE__MIXER_MAX_SNAPSHOTS)
            return fail(p, "more than %d snapshots", DE__MIXER_MAX_SNAPSHOTS);
        de__mixer_snapshot *snap = &out->snapshots[out->snapshot_count];
        memcpy(snap->name, name, (size_t)t.u.tab.len[i] + 1);
        snap->first = out->override_count;
        for (int32_t j = 0; j < s->u.tab.size; ++j) {
            const char *bus = s->u.tab.key[j];
            const toml_datum_t *o = &s->u.tab.value[j];
            int b = find_bus(out, bus);
            if (b < 0)
                return fail(p, "snapshot %s: no bus \"%s\"", name, bus);
            if (o->type != TOML_TABLE)
                return fail(p, "snapshot %s: %s is not a table", name, bus);
            if (out->override_count == DE__MIXER_MAX_OVERRIDES)
                return fail(p, "more than %d snapshot rows", DE__MIXER_MAX_OVERRIDES);
            de__mixer_override *ov = &out->overrides[out->override_count];
            memset(ov, 0, sizeof *ov);
            ov->bus = (u32)b;
            toml_datum_t v = toml_get(*o, "volume_db");
            if (v.type != TOML_UNKNOWN) {
                f64 x;
                if (!num(&v, &x))
                    return fail(p, "snapshot %s: %s volume_db is not a number", name, bus);
                if (!(x >= -80 && x <= 12))
                    return fail(p, "snapshot %s: %s volume_db %g is out of range", name, bus, x);
                ov->has_volume = true;
                ov->volume_db = (f32)x;
            }
            toml_datum_t m = toml_get(*o, "mute");
            if (m.type != TOML_UNKNOWN) {
                if (m.type != TOML_BOOLEAN)
                    return fail(p, "snapshot %s: %s mute is not true or false", name, bus);
                ov->has_mute = true;
                ov->mute = m.u.boolean;
            }
            ++out->override_count;
        }
        snap->count = out->override_count - snap->first;
        ++out->snapshot_count;
    }
    return DE_OK;
}

de_result de__mixer_parse(const char *text, size_t len, de__mixer_desc *out, char *err,
                          size_t err_cap) {
    mx_parser p = {err, err_cap};
    if (err && err_cap)
        err[0] = 0;
    if (!out || (!text && len) || len > 0x7fffffff)
        return fail(&p, "no text");
    memset(out, 0, sizeof *out);
    toml_result_t res = de__toml_parse(NULL, text ? text : "", (int)len);
    if (!res.ok) {
        de_result r = fail(&p, "the file isn't valid TOML: %s", res.errmsg);
        de__toml_free(res);
        return r;
    }
    toml_datum_t buses = toml_get(res.toptab, "buses");
    de_result r = buses.type != TOML_UNKNOWN && buses.type != TOML_TABLE
                      ? fail(&p, "buses is not a table")
                      : read_buses(&p, &buses, out);
    if (r == DE_OK)
        r = read_ducking(&p, &res.toptab, out);
    if (r == DE_OK)
        r = read_snapshots(&p, &res.toptab, out);
    de__toml_free(res);
    return r;
}

de_result de__mixer_apply_buses(de_audio *a, const de__mixer_desc *d, de_bus *out) {
    if (!a || !d || !out || d->bus_count == 0)
        return DE_ERR_INVALID_ARGUMENT;
    u32 missing = 0;
    for (u32 i = 1; i < d->bus_count; ++i)
        missing += de__audio_bus_find(a, d->buses[i].name).id == 0;
    if (de_atomic_load_u32(&a->bus_count, DE_ATOMIC_ACQUIRE) + missing > 64)
        return DE_ERR_BUSY;
    out[0] = de_audio_master(a);
    /* Parents first, so each parent already hangs where the file puts it: no loop can form. */
    for (u32 i = 1; i < d->bus_count; ++i) {
        de_bus parent = out[d->buses[i].parent];
        de_bus b = de__audio_bus_find(a, d->buses[i].name);
        if (b.id)
            de__audio_bus_parent(a, b, parent);
        else
            b = de_audio_bus_create(a, d->buses[i].name, parent);
        if (!b.id)
            return DE_ERR_BUSY;
        out[i] = b;
    }
    return DE_OK;
}
