/* DENG-1195: exposed particle effect params. An effect TOML declares
 * `[[param]] name = "...", default = 1 to 4 floats`; DeParticleSystem.params overrides them per
 * entity. This file reads the declarations and resolves the values a simulation uses. */
#include <dengine/de_reflect.h>
#include <dengine/de_render.h>
#include <math.h>
#include <stddef.h>
#include <string.h>

/* A declaration as read: `default` as an array, or (decl_one) as one float. Unset components
 * stay NaN, which TOML values can only be on purpose (and are rejected). */
typedef struct decl_arr {
    char name[DE_PARTICLE_PARAM_NAME];
    f32 def[4];
} decl_arr;
typedef struct decl_one {
    char name[DE_PARTICLE_PARAM_NAME];
    f32 def;
} decl_one;

static bool finite_f32(f32 v) {
    return isfinite(v) != 0;
}

/* Registers decl_arr and decl_one in a private registry, so any thread can parse. */
static de_result decl_types(de_type_registry *r, de_type_id *arr, de_type_id *one) {
    static const de_field_info k_arr[] = {
        {"name",
         (u32)offsetof(decl_arr, name),
         DE_PARTICLE_PARAM_NAME,
         DE_FK_STRING,
         DE_FIELD_DEFAULT,
         {0, 0, 0, 0, 0, 0}},
        {"default",
         (u32)offsetof(decl_arr, def),
         (u32)sizeof(f32[4]),
         DE_FK_FIXED_ARRAY,
         DE_FIELD_DEFAULT,
         {0, 0, 0, 0, "f32", 4}},
    };
    static const de_field_info k_one[] = {
        {"name",
         (u32)offsetof(decl_one, name),
         DE_PARTICLE_PARAM_NAME,
         DE_FK_STRING,
         DE_FIELD_DEFAULT,
         {0, 0, 0, 0, 0, 0}},
        {"default",
         (u32)offsetof(decl_one, def),
         (u32)sizeof(f32),
         DE_FK_F32,
         DE_FIELD_DEFAULT,
         {0, 0, 0, 0, 0, 0}},
    };
    const de_type_desc da = DE_TYPE_DESC(decl_arr, 1, k_arr);
    const de_type_desc d1 = DE_TYPE_DESC(decl_one, 1, k_one);
    DE_TRY(de_type_register_ex(r, &da, arr, NULL));
    return de_type_register_ex(r, &d1, one, NULL);
}

/* Reads `[[param]]` entry `i` into `p`. */
static de_result read_decl(const de_text_doc *doc, const de_type_registry *r, de_type_id arr,
                           de_type_id one, u32 i, de_particle_param *p) {
    decl_arr a;
    memset(&a, 0, sizeof a);
    for (u32 c = 0; c < 4u; ++c)
        a.def[c] = NAN;
    de_result res = de_text_doc_read_object(doc, "param", i, r, arr, &a, NULL);
    if (res == DE_ERR_PARSE) { /* `default` may be a single float */
        decl_one o;
        memset(&o, 0, sizeof o);
        o.def = NAN;
        if (de_text_doc_read_object(doc, "param", i, r, one, &o, NULL) == DE_OK) {
            memcpy(a.name, o.name, sizeof a.name);
            a.def[0] = o.def;
            res = DE_OK;
        }
    }
    if (res != DE_OK)
        return DE_FAIL_WRAP(res, "de_particle_effect_params: param %u", (unsigned)i);
    if (a.name[0] == '\0')
        return DE_FAIL(DE_ERR_PARSE, "de_particle_effect_params: param %u has no name",
                       (unsigned)i);
    u32 n = 0;
    while (n < 4u && finite_f32(a.def[n]))
        ++n;
    for (u32 c = n; c < 4u; ++c)
        if (!isnan(a.def[c]))
            n = 0; /* a non-finite value inside the list */
    if (n == 0)
        return DE_FAIL(DE_ERR_PARSE,
                       "de_particle_effect_params: param %s needs a default of 1 to 4 finite "
                       "floats",
                       a.name);
    memset(p, 0, sizeof *p);
    memcpy(p->name, a.name, sizeof p->name);
    p->count = (u8)n;
    p->value.x = a.def[0];
    p->value.y = n > 1u ? a.def[1] : 0.0f;
    p->value.z = n > 2u ? a.def[2] : 0.0f;
    p->value.w = n > 3u ? a.def[3] : 0.0f;
    return DE_OK;
}

de_result de_particle_effect_params(const char *toml, size_t len, de_particle_param *out, u32 cap,
                                    u32 *out_count) {
    if (toml == NULL || out_count == NULL || (out == NULL && cap > 0u))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_particle_effect_params: NULL argument");
    *out_count = 0;
    de_type_registry *r = NULL;
    de_text_doc *doc = NULL;
    de_result res = de_type_registry_create(NULL, &r);
    de_type_id arr = {0}, one = {0};
    if (res == DE_OK)
        res = decl_types(r, &arr, &one);
    if (res == DE_OK)
        res = de_text_doc_parse(NULL, toml, len, "particle effect", &doc);
    u32 n = res == DE_OK ? de_text_doc_count(doc, "param") : 0u;
    if (res == DE_OK && n > DE_PARTICLE_EFFECT_PARAMS)
        res = DE_FAIL(DE_ERR_PARSE, "de_particle_effect_params: %u params (at most %u)",
                      (unsigned)n, (unsigned)DE_PARTICLE_EFFECT_PARAMS);
    de_particle_param decls[DE_PARTICLE_EFFECT_PARAMS];
    for (u32 i = 0; res == DE_OK && i < n; ++i) {
        res = read_decl(doc, r, arr, one, i, &decls[i]);
        for (u32 j = 0; res == DE_OK && j < i; ++j)
            if (strcmp(decls[j].name, decls[i].name) == 0)
                res = DE_FAIL(DE_ERR_PARSE, "de_particle_effect_params: param %s declared twice",
                              decls[i].name);
    }
    if (res == DE_OK) {
        memcpy(out, decls, sizeof decls[0] * (n < cap ? n : cap));
        *out_count = n;
    }
    de_text_doc_destroy(doc);
    de_type_registry_destroy(r);
    return res;
}

u32 de_particle_resolve_params(const de_particle_param *declared, u32 count,
                               const DeParticleSystem *ps, de_particle_param *out) {
    if (declared == NULL || out == NULL || count == 0u)
        return 0;
    if (out != declared)
        memmove(out, declared, sizeof *out * count);
    if (ps == NULL)
        return 0;
    u32 applied = 0;
    for (u32 s = 0; s < DE_PARTICLE_PARAMS; ++s) {
        const de_particle_param *o = &ps->params[s];
        if (o->count == 0u || o->name[0] == '\0' || memchr(o->name, '\0', sizeof o->name) == NULL)
            continue;
        for (u32 i = 0; i < count; ++i) {
            if (strcmp(out[i].name, o->name) != 0)
                continue;
            const u32 n = o->count < out[i].count ? o->count : out[i].count;
            const f32 src[4] = {o->value.x, o->value.y, o->value.z, o->value.w};
            f32 dst[4] = {out[i].value.x, out[i].value.y, out[i].value.z, out[i].value.w};
            for (u32 c = 0; c < n && c < 4u; ++c)
                if (finite_f32(src[c]))
                    dst[c] = src[c];
            out[i].value.x = dst[0];
            out[i].value.y = dst[1];
            out[i].value.z = dst[2];
            out[i].value.w = dst[3];
            ++applied;
            break;
        }
    }
    return applied;
}

static bool name_ok(const char *name) {
    return name != NULL && name[0] != '\0' && strlen(name) < DE_PARTICLE_PARAM_NAME;
}

de_result de_particle_system_set_param(DeParticleSystem *ps, const char *name, const f32 *v,
                                       u32 n) {
    if (ps == NULL || v == NULL || !name_ok(name) || n == 0u || n > 4u)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_particle_system_set_param: bad argument");
    for (u32 c = 0; c < n; ++c)
        if (!finite_f32(v[c]))
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "de_particle_system_set_param: %s value %u is not finite", name,
                           (unsigned)c);
    de_particle_param *slot = NULL;
    for (u32 s = 0; s < DE_PARTICLE_PARAMS && slot == NULL; ++s)
        if (ps->params[s].count != 0u &&
            strncmp(ps->params[s].name, name, sizeof ps->params[s].name) == 0)
            slot = &ps->params[s];
    for (u32 s = 0; s < DE_PARTICLE_PARAMS && slot == NULL; ++s)
        if (ps->params[s].count == 0u || ps->params[s].name[0] == '\0')
            slot = &ps->params[s];
    if (slot == NULL)
        return DE_FAIL(DE_ERR_BUSY, "de_particle_system_set_param: no free slot for %s (%u)", name,
                       (unsigned)DE_PARTICLE_PARAMS);
    memset(slot, 0, sizeof *slot);
    memcpy(slot->name, name, strlen(name) + 1u);
    slot->count = (u8)n;
    slot->value.x = v[0];
    slot->value.y = n > 1u ? v[1] : 0.0f;
    slot->value.z = n > 2u ? v[2] : 0.0f;
    slot->value.w = n > 3u ? v[3] : 0.0f;
    return DE_OK;
}

bool de_particle_system_clear_param(DeParticleSystem *ps, const char *name) {
    if (ps == NULL || !name_ok(name))
        return false;
    bool found = false;
    for (u32 s = 0; s < DE_PARTICLE_PARAMS; ++s)
        if (ps->params[s].count != 0u &&
            strncmp(ps->params[s].name, name, sizeof ps->params[s].name) == 0) {
            memset(&ps->params[s], 0, sizeof ps->params[s]);
            found = true;
        }
    return found;
}
