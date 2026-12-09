/*
 * registry_dump.c: the registry dump (DENG-875). Writes every enum and struct type of a registry
 * as TOML, and registers a dump's entries again in another process (de-cook world, DIDE), with
 * every schema hash checked. Format: docs/formats/registry_dump.md.
 */
#include "reflect_internal.h"
#include "ser_internal.h"

#include "core/de_toml_internal.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define DUMP_FORMAT "dengine-registry"

/* The dump's kind names, indexed by de_field_kind. The built-in ones match validate.c. */
static const char *const k_kind_names[DE_FIELD_KIND_COUNT] = {
    [DE_FK_BOOL] = "bool",     [DE_FK_I8] = "i8",
    [DE_FK_I16] = "i16",       [DE_FK_I32] = "i32",
    [DE_FK_I64] = "i64",       [DE_FK_U8] = "u8",
    [DE_FK_U16] = "u16",       [DE_FK_U32] = "u32",
    [DE_FK_U64] = "u64",       [DE_FK_F32] = "f32",
    [DE_FK_F64] = "f64",       [DE_FK_VEC2] = "vec2",
    [DE_FK_VEC3] = "vec3",     [DE_FK_VEC4] = "vec4",
    [DE_FK_DVEC3] = "dvec3",   [DE_FK_QUAT] = "quat",
    [DE_FK_MAT4] = "mat4",     [DE_FK_COLOR] = "color",
    [DE_FK_NAME] = "name",     [DE_FK_STRING] = "string",
    [DE_FK_ENTITY] = "entity", [DE_FK_ASSET] = "asset",
    [DE_FK_ENUM] = "enum",     [DE_FK_FLAGS] = "flags",
    [DE_FK_STRUCT] = "struct", [DE_FK_FIXED_ARRAY] = "array",
};

static const de__type_entry *entry_base(const de_type_registry *r) {
    return (const de__type_entry *)r->entries.data;
}

/* ---- Enumeration and the registry hash ------------------------------------------------------ */

u32 de_type_registry_count(const de_type_registry *r) {
    return r ? (u32)r->entries.count : 0;
}

de_type_id de_type_registry_at(const de_type_registry *r, u32 index) {
    de_type_id id;
    id.id = 0;
    if (r && index < r->entries.count)
        id.id = (entry_base(r)[index].generation << DE__TYPE_INDEX_BITS) | (index + 1);
    return id;
}

static int by_name(const void *a, const void *b) {
    const de__type_entry *const *x = a, *const *y = b;
    return strcmp((*x)->name, (*y)->name);
}

/* Every entry, sorted by name. NULL with *count 0 for an empty registry, or on no memory. */
static const de__type_entry **sorted_entries(const de_type_registry *r, u32 *count, size_t *bytes) {
    *count = (u32)r->entries.count;
    *bytes = (size_t)*count * sizeof(de__type_entry *);
    if (*count == 0)
        return NULL;
    const de__type_entry **v = DE_ALLOC(r->a, *bytes, DE_ALIGNOF(void *), DE_MEM_GENERAL);
    if (!v)
        return NULL;
    for (u32 i = 0; i < *count; ++i)
        v[i] = &entry_base(r)[i];
    if (*count > 1)
        qsort(v, *count, sizeof *v, by_name);
    return v;
}

static u64 hash_one(u64 h, const de__type_entry *e) {
    u8 rec[8];
    for (u32 b = 0; b < 8; ++b)
        rec[b] = (u8)(e->hash >> (8u * b));
    h = de_hash64(e->name, strlen(e->name) + 1, h); /* the name and its NUL */
    return de_hash64(rec, sizeof rec, h);
}

static u64 hash_sorted(const de__type_entry *const *v, u32 count) {
    u64 h = 0;
    for (u32 i = 0; i < count; ++i)
        h = hash_one(h, v[i]);
    return h;
}

u64 de_type_registry_hash(const de_type_registry *r) {
    if (!r)
        return 0;
    u32 count;
    size_t bytes;
    const de__type_entry **v = sorted_entries(r, &count, &bytes);
    if (count && !v) {
        /* No memory for the sort: the same order by repeated selection (names are unique). */
        u64 h = 0;
        const char *last = NULL;
        for (u32 done = 0; done < count; ++done) {
            const de__type_entry *best = NULL;
            for (u32 i = 0; i < count; ++i) {
                const de__type_entry *e = &entry_base(r)[i];
                if ((!last || strcmp(e->name, last) > 0) &&
                    (!best || strcmp(e->name, best->name) < 0))
                    best = e;
            }
            h = hash_one(h, best);
            last = best->name;
        }
        return h;
    }
    u64 h = hash_sorted(v, count);
    if (v)
        DE_FREE(r->a, (void *)v, bytes);
    return h;
}

/* ---- Writer --------------------------------------------------------------------------------- */

static void put_str(de__ser_out *o, const char *s) {
    de__ser_out_put(o, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; ++p) {
        if (*p == '"' || *p == '\\') {
            char e[2] = {'\\', (char)*p};
            de__ser_out_put(o, e, 2);
        } else if (*p < 0x20 || *p == 0x7f) {
            de__ser_out_putf(o, "\\u%04x", (unsigned)*p);
        } else {
            de__ser_out_put(o, (const char *)p, 1);
        }
    }
    de__ser_out_put(o, "\"", 1);
}

static void put_hex(de__ser_out *o, u64 v) {
    char buf[DE__SER_NUM_CAP];
    size_t n = de__ser_format_hex64(v, buf);
    de__ser_out_put(o, "\"", 1);
    de__ser_out_put(o, buf, n);
    de__ser_out_put(o, "\"", 1);
}

static void put_f64(de__ser_out *o, f64 v) {
    char buf[DE__SER_NUM_CAP];
    size_t n = de__ser_format_f64(v, buf);
    de__ser_out_put(o, buf, n);
}

static void write_enum(de__ser_out *o, const de__type_entry *e) {
    const de_enum_info *ei = e->enum_info;
    de__ser_out_puts(o, "[[enum]]\nname = ");
    put_str(o, e->name);
    de__ser_out_puts(o, "\nhash = ");
    put_hex(o, e->hash);
    de__ser_out_puts(o, ei->is_flags ? "\nflags = true\nvalues = [\n"
                                     : "\nflags = false\nvalues = [\n");
    for (u32 i = 0; i < ei->count; ++i) {
        de__ser_out_puts(o, "  { name = ");
        put_str(o, ei->values[i].name);
        de__ser_out_putf(o, ", value = %lld },\n", (long long)ei->values[i].value);
    }
    de__ser_out_puts(o, "]\n\n");
}

static void write_type(de__ser_out *o, const de__type_entry *e) {
    const de_type_desc *d = &e->cur->desc;
    de__ser_out_puts(o, "[[type]]\nname = ");
    put_str(o, e->name);
    de__ser_out_puts(o, "\nhash = ");
    put_hex(o, e->hash);
    de__ser_out_putf(o, "\nversion = %u\nsize = %u\nalign = %u\npod = %s\nfields = [", d->version,
                     d->size, d->align ? d->align : 1u, d->is_pod ? "true" : "false");
    de__ser_out_puts(o, d->field_count ? "\n" : "");
    for (u32 i = 0; i < d->field_count; ++i) {
        const de_field_info *f = &d->fields[i];
        de__ser_out_puts(o, "  { name = ");
        put_str(o, f->name);
        de__ser_out_puts(o, ", kind = ");
        put_str(o, k_kind_names[f->kind]);
        de__ser_out_putf(o, ", offset = %u, size = %u, flags = %u", f->offset, f->size, f->flags);
        if (f->attrs.nested_type) {
            de__ser_out_puts(o, ", nested = ");
            put_str(o, f->attrs.nested_type);
        }
        if (f->kind == DE_FK_FIXED_ARRAY)
            de__ser_out_putf(o, ", count = %u", f->attrs.array_count);
        if (f->attrs.min < f->attrs.max) {
            de__ser_out_puts(o, ", min = ");
            put_f64(o, f->attrs.min);
            de__ser_out_puts(o, ", max = ");
            put_f64(o, f->attrs.max);
        }
        if (f->attrs.units) {
            de__ser_out_puts(o, ", units = ");
            put_str(o, f->attrs.units);
        }
        if (f->attrs.tooltip) {
            de__ser_out_puts(o, ", tooltip = ");
            put_str(o, f->attrs.tooltip);
        }
        de__ser_out_puts(o, " },\n");
    }
    de__ser_out_puts(o, "]\n\n");
}

/* The struct entry a field depends on (STRUCT, or an array of structs), or NULL. */
static const de__type_entry *field_dep(const de_type_registry *r, const de_field_info *f) {
    if ((f->kind != DE_FK_STRUCT && f->kind != DE_FK_FIXED_ARRAY) || !f->attrs.nested_type)
        return NULL;
    const de__type_entry *e = de__reflect_find_entry(r, f->attrs.nested_type);
    return (e && e->kind == DE__ENTRY_STRUCT) ? e : NULL;
}

/* Writes `e` after the struct types it nests (depth-first). `done` is indexed by entry. */
static void write_type_deps(de__ser_out *o, const de_type_registry *r, const de__type_entry *e,
                            u8 *done, u32 depth) {
    u32 index = (u32)(e - entry_base(r));
    if (done[index] || depth > DE__TYPE_MAX_DEPTH)
        return;
    done[index] = 1;
    const de_type_desc *d = &e->cur->desc;
    for (u32 i = 0; i < d->field_count; ++i) {
        const de__type_entry *dep = field_dep(r, &d->fields[i]);
        if (dep)
            write_type_deps(o, r, dep, done, depth + 1);
    }
    write_type(o, e);
}

de_result de_type_registry_dump(const de_type_registry *r, de_writer *w) {
    if (!r || !w || !w->write)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "registry dump: registry and writer required");
    u32 count;
    size_t bytes;
    const de__type_entry **v = sorted_entries(r, &count, &bytes);
    u8 *done = count ? DE_ALLOC(r->a, count, 1, DE_MEM_GENERAL) : NULL;
    if (count && (!v || !done)) {
        if (v)
            DE_FREE(r->a, (void *)v, bytes);
        if (done)
            DE_FREE(r->a, done, count);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "registry dump: sorted entries");
    }
    if (done)
        memset(done, 0, count);
    de__ser_out o;
    de__ser_out_init(&o, w);
    de__ser_out_puts(&o, "# DEngine reflected type registry. Generated; do not edit.\n"
                         "# Format: docs/formats/registry_dump.md\n");
    de__ser_out_putf(&o, "format = \"%s\"\nformat_version = %u\nregistry_hash = ", DUMP_FORMAT,
                     DE_REGISTRY_DUMP_VERSION);
    put_hex(&o, hash_sorted(v, count));
    de__ser_out_puts(&o, "\n\n");
    for (u32 i = 0; i < count; ++i)
        if (v[i]->kind == DE__ENTRY_ENUM)
            write_enum(&o, v[i]);
    for (u32 i = 0; i < count; ++i)
        if (v[i]->kind == DE__ENTRY_STRUCT)
            write_type_deps(&o, r, v[i], done, 0);
    de_result res = de__ser_out_flush(&o);
    if (v)
        DE_FREE(r->a, (void *)v, bytes);
    if (done)
        DE_FREE(r->a, done, count);
    return res;
}

/* ---- Loader --------------------------------------------------------------------------------- */

typedef struct dump_load {
    de_type_registry *r;
    const char *where; /* the entry being read, for messages */
} dump_load;

static de_result need(const dump_load *L, toml_datum_t t, const char *key, toml_type_t type,
                      toml_datum_t *out) {
    *out = toml_get(t, key);
    if (out->type != type)
        return DE_FAIL(DE_ERR_PARSE, "registry dump: %s: '%s' is missing or has the wrong type",
                       L->where, key);
    return DE_OK;
}

static de_result need_u32(const dump_load *L, toml_datum_t t, const char *key, u32 *out) {
    toml_datum_t d;
    DE_TRY(need(L, t, key, TOML_INT64, &d));
    if (d.u.int64 < 0 || d.u.int64 > (i64)UINT32_MAX)
        return DE_FAIL(DE_ERR_PARSE, "registry dump: %s: '%s' is out of range", L->where, key);
    *out = (u32)d.u.int64;
    return DE_OK;
}

static de_result need_hex(const dump_load *L, toml_datum_t t, const char *key, u64 *out) {
    toml_datum_t d;
    DE_TRY(need(L, t, key, TOML_STRING, &d));
    if (!de__ser_parse_hex64(d.u.str.ptr, (size_t)d.u.str.len, out))
        return DE_FAIL(DE_ERR_PARSE, "registry dump: %s: '%s' is not a 0x hex value", L->where,
                       key);
    return DE_OK;
}

static const char *opt_str(toml_datum_t t, const char *key) {
    toml_datum_t d = toml_get(t, key);
    return d.type == TOML_STRING ? d.u.str.ptr : NULL;
}

static bool opt_f64(toml_datum_t t, const char *key, f64 *out) {
    toml_datum_t d = toml_get(t, key);
    if (d.type == TOML_FP64)
        *out = d.u.fp64;
    else if (d.type == TOML_INT64)
        *out = (f64)d.u.int64;
    else
        return false;
    return true;
}

static de_result load_enum(dump_load *L, toml_datum_t t) {
    toml_datum_t name, vals, flags;
    L->where = "[[enum]]";
    DE_TRY(need(L, t, "name", TOML_STRING, &name));
    L->where = name.u.str.ptr;
    DE_TRY(need(L, t, "flags", TOML_BOOLEAN, &flags));
    DE_TRY(need(L, t, "values", TOML_ARRAY, &vals));
    u32 n = (u32)vals.u.arr.size;
    size_t bytes = (size_t)(n ? n : 1) * sizeof(de_enum_value);
    de_enum_value *v = DE_ALLOC(L->r->a, bytes, DE_ALIGNOF(de_enum_value), DE_MEM_GENERAL);
    if (!v)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "registry dump: enum %s", L->where);
    de_result res = DE_OK;
    for (u32 i = 0; i < n && res == DE_OK; ++i) {
        toml_datum_t e = vals.u.arr.elem[i], vn = {0}, vv = {0};
        res = e.type == TOML_TABLE
                  ? need(L, e, "name", TOML_STRING, &vn)
                  : DE_FAIL(DE_ERR_PARSE, "registry dump: %s: bad value", L->where);
        if (res == DE_OK)
            res = need(L, e, "value", TOML_INT64, &vv);
        if (res == DE_OK) {
            v[i].name = vn.u.str.ptr;
            v[i].value = vv.u.int64;
        }
    }
    if (res == DE_OK)
        res = de_enum_register(L->r, name.u.str.ptr, v, n, flags.u.boolean);
    DE_FREE(L->r->a, v, bytes);
    return res;
}

static de_result load_field(dump_load *L, toml_datum_t t, de_field_info *f) {
    toml_datum_t name, kind;
    if (t.type != TOML_TABLE)
        return DE_FAIL(DE_ERR_PARSE, "registry dump: %s: a field is not a table", L->where);
    DE_TRY(need(L, t, "name", TOML_STRING, &name));
    DE_TRY(need(L, t, "kind", TOML_STRING, &kind));
    memset(f, 0, sizeof *f);
    f->name = name.u.str.ptr;
    u32 k = 0;
    while (k < DE_FIELD_KIND_COUNT && strcmp(k_kind_names[k], kind.u.str.ptr) != 0)
        ++k;
    if (k == DE_FIELD_KIND_COUNT)
        return DE_FAIL(DE_ERR_PARSE, "registry dump: %s field '%s': unknown kind '%s'", L->where,
                       f->name, kind.u.str.ptr);
    f->kind = (de_field_kind)k;
    DE_TRY(need_u32(L, t, "offset", &f->offset));
    DE_TRY(need_u32(L, t, "size", &f->size));
    DE_TRY(need_u32(L, t, "flags", &f->flags));
    f->attrs.nested_type = opt_str(t, "nested");
    f->attrs.units = opt_str(t, "units");
    f->attrs.tooltip = opt_str(t, "tooltip");
    if (f->kind == DE_FK_FIXED_ARRAY)
        DE_TRY(need_u32(L, t, "count", &f->attrs.array_count));
    f64 mn, mx;
    if (opt_f64(t, "min", &mn) && opt_f64(t, "max", &mx)) {
        f->attrs.min = mn;
        f->attrs.max = mx;
    }
    return DE_OK;
}

static de_result load_type(dump_load *L, toml_datum_t t) {
    toml_datum_t name, fields, pod;
    L->where = "[[type]]";
    DE_TRY(need(L, t, "name", TOML_STRING, &name));
    L->where = name.u.str.ptr;
    de_type_desc d;
    memset(&d, 0, sizeof d);
    d.name = name.u.str.ptr;
    DE_TRY(need_u32(L, t, "version", &d.version));
    DE_TRY(need_u32(L, t, "size", &d.size));
    DE_TRY(need_u32(L, t, "align", &d.align));
    DE_TRY(need(L, t, "pod", TOML_BOOLEAN, &pod));
    d.is_pod = pod.u.boolean;
    DE_TRY(need(L, t, "fields", TOML_ARRAY, &fields));
    u32 n = (u32)fields.u.arr.size;
    size_t bytes = (size_t)(n ? n : 1) * sizeof(de_field_info);
    de_field_info *fi = DE_ALLOC(L->r->a, bytes, DE_ALIGNOF(de_field_info), DE_MEM_GENERAL);
    if (!fi)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "registry dump: type %s", L->where);
    de_result res = DE_OK;
    for (u32 i = 0; i < n && res == DE_OK; ++i)
        res = load_field(L, fields.u.arr.elem[i], &fi[i]);
    if (res == DE_OK) {
        d.fields = fi;
        d.field_count = n;
        res = de_type_register_ex(L->r, &d, NULL, NULL);
        if (res != DE_OK)
            res = DE_FAIL_WRAP(res, "registry dump: registering type %s", L->where);
    }
    DE_FREE(L->r->a, fi, bytes);
    return res;
}

/* Checks the stored hash of every entry of array `key` against the registry. */
static de_result check_hashes(dump_load *L, toml_datum_t top, const char *key) {
    toml_datum_t arr = toml_get(top, key);
    if (arr.type != TOML_ARRAY)
        return DE_OK;
    for (i32 i = 0; i < arr.u.arr.size; ++i) {
        toml_datum_t t = arr.u.arr.elem[i];
        L->where = toml_get(t, "name").u.str.ptr;
        u64 stored;
        DE_TRY(need_hex(L, t, "hash", &stored));
        u64 now = de_type_schema_hash(L->r, de_type_find(L->r, L->where));
        if (now != stored) {
            char a[DE__SER_NUM_CAP], b[DE__SER_NUM_CAP];
            de__ser_format_hex64(stored, a);
            de__ser_format_hex64(now, b);
            return DE_FAIL(DE_ERR_VERSION_MISMATCH,
                           "registry dump: %s '%s': stored hash %s, but its fields hash to %s "
                           "(the dump was edited or is corrupt)",
                           key, L->where, a, b);
        }
    }
    return DE_OK;
}

static de_result load_array(dump_load *L, toml_datum_t top, const char *key, u32 *count,
                            de_result (*fn)(dump_load *, toml_datum_t)) {
    toml_datum_t arr = toml_get(top, key);
    *count = 0;
    if (arr.type == TOML_UNKNOWN)
        return DE_OK;
    if (arr.type != TOML_ARRAY)
        return DE_FAIL(DE_ERR_PARSE, "registry dump: '%s' is not an array of tables", key);
    for (i32 i = 0; i < arr.u.arr.size; ++i) {
        if (arr.u.arr.elem[i].type != TOML_TABLE)
            return DE_FAIL(DE_ERR_PARSE, "registry dump: '%s' is not an array of tables", key);
        DE_TRY(fn(L, arr.u.arr.elem[i]));
        ++*count;
    }
    return DE_OK;
}

static de_result load_top(dump_load *L, toml_datum_t top, de_registry_dump_info *info) {
    toml_datum_t fmt;
    L->where = "header";
    DE_TRY(need(L, top, "format", TOML_STRING, &fmt));
    if (strcmp(fmt.u.str.ptr, DUMP_FORMAT) != 0)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "registry dump: format is '%s', not '" DUMP_FORMAT "'",
                       fmt.u.str.ptr);
    DE_TRY(need_u32(L, top, "format_version", &info->format_version));
    if (info->format_version != DE_REGISTRY_DUMP_VERSION)
        return DE_FAIL(DE_ERR_UNSUPPORTED,
                       "registry dump: format_version %u is not supported (this build reads %u); "
                       "regenerate the dump with this engine",
                       info->format_version, DE_REGISTRY_DUMP_VERSION);
    DE_TRY(need_hex(L, top, "registry_hash", &info->registry_hash));
    DE_TRY(load_array(L, top, "enum", &info->enum_count, load_enum));
    DE_TRY(load_array(L, top, "type", &info->type_count, load_type));
    DE_TRY(check_hashes(L, top, "enum"));
    DE_TRY(check_hashes(L, top, "type"));
    u64 now = de_type_registry_hash(L->r);
    if (now != info->registry_hash) {
        char a[DE__SER_NUM_CAP], b[DE__SER_NUM_CAP];
        de__ser_format_hex64(info->registry_hash, a);
        de__ser_format_hex64(now, b);
        return DE_FAIL(DE_ERR_VERSION_MISMATCH,
                       "registry dump: registry_hash is %s, but the registry hashes to %s (the "
                       "dump was edited, or the registry was not empty)",
                       a, b);
    }
    return DE_OK;
}

de_result de_type_registry_load_dump(de_type_registry *r, const char *text, size_t len,
                                     de_registry_dump_info *out_info) {
    if (!r || (!text && len) || len > (size_t)INT_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "registry dump: registry and text required");
    de_registry_dump_info info;
    memset(&info, 0, sizeof info);
    toml_result_t res = de__toml_parse(r->a, text ? text : "", (int)len);
    de_result out;
    if (!res.ok) {
        out = DE_FAIL(DE_ERR_PARSE, "registry dump: line %d: %s", res.errline, res.errmsg);
    } else {
        dump_load L;
        L.r = r;
        L.where = "";
        out = load_top(&L, res.toptab, &info);
    }
    de__toml_free(res);
    if (out_info)
        *out_info = info;
    return out;
}
