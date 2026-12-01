/* profile.c: de_backend player profiles (DENG-950, Disegno DBE-R3, formerly PFL-R102).
 *
 * One row per (tenant, account). The auth module calls join() inside the sign-in transaction when
 * an account first joins a tenant, so the profile exists from the first sign-in, and each tenant
 * has its own profile for the same account (DBE-R3.AC3). Every statement is tenant-scoped (?1 =
 * the request tenant), so a profile in one tenant cannot be read from another (DBE-R3.AC2).
 *
 * Extra fields come from a reflected struct that the game registers per tenant. A field that the
 * schema does not declare, or a value of the wrong type, is 422 invalid_profile with
 * {"field","expected"} (DBE-R3.AC1). Display names pass the tenant's text filter hook, with the
 * content module's hook limits. The avatar is a content item of the tenant's "avatar_type" that
 * the caller owns, so it has the content upload limits and moderation. Other players see the
 * display name, the avatar and the fields named public only. */
#include "play_common.h"

#include <stdio.h>

#define SCHEMAS_MAX       16u
#define NAME_DEFAULT_MAX  32
#define NAME_LIMIT        64
#define TYPE_ID_MAX       32u
#define FIELDS_TEXT_MAX   16384u
#define PROFILE_BODY_MAX  16384u

typedef struct pschema {
    char tenant[PLAY_TENANT_MAX + 1]; /* "" = every tenant */
    de__meta_field fields[DE_BACKEND_CONTENT_META_FIELDS_MAX];
    bool pub[DE_BACKEND_CONTENT_META_FIELDS_MAX];
    u32 count;
    de_backend_content_hook_fn text_filter;
    void *user;
} pschema;

struct de_backend_profiles {
    const de_allocator *alloc;
    u32 tag;
    de_backend_db *db;
    de_backend_tenancy *tc;
    de_backend_content *content;
    de_backend_clock_fn clock;
    void *clock_user;
    pschema schemas[SCHEMAS_MAX];
    u32 schema_count;
};

static const de_backend_migration k_profile_migrations[] = {
    {1, "CREATE TABLE profile(tenant TEXT NOT NULL, account_id INTEGER NOT NULL,"
        " display_name TEXT NOT NULL, avatar_item INTEGER, fields TEXT NOT NULL,"
        " created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL,"
        " PRIMARY KEY(tenant, account_id)) STRICT;"
        "CREATE TABLE profile_config(tenant TEXT PRIMARY KEY, avatar_type TEXT NOT NULL,"
        " display_name_max INTEGER NOT NULL) STRICT;"},
};

/* The schema of `tenant`: its own registration, else the one for every tenant, else NULL. */
static const pschema *schema_of(const de_backend_profiles *p, de_str tenant) {
    const pschema *any = NULL;
    for (u32 i = 0; i < p->schema_count; ++i) {
        const pschema *s = &p->schemas[i];
        if (!s->tenant[0])
            any = s;
        else if (de_str_eq(tenant, de_str_from_cstr(s->tenant)))
            return s;
    }
    return any;
}

/* ---------- Profile creation at first sign-in ---------- */

static de_result insert_default(de_backend_db *db, i64 account, de_str tenant, i64 now) {
    const arg args[] = {AI(account), AI(now), AI(now)};
    return tq(db,
              "INSERT OR IGNORE INTO profile(tenant, account_id, display_name, avatar_item, fields,"
              " created_at, updated_at) VALUES(?1, ?2, '', NULL, '{}', ?3, ?4)",
              tenant, args, 3, NULL, NULL);
}

static de_result join(de_backend_db *db, i64 account_id, de_str tenant, i64 now, void *user) {
    (void)user;
    return insert_default(db, account_id, tenant, now);
}

/* ---------- Config section "profiles" ---------- */

static void section_validate(const char *tenant, const de_backend_json *value,
                             de_backend_config_errors *errs, void *user) {
    (void)tenant;
    (void)user;
    if (!value)
        return;
    if (!play_is_object(value)) {
        de_backend_config_error(errs, "profiles", "must be an object");
        return;
    }
    for (u32 i = 0; i < de_backend_json_count(value); ++i) {
        const de_str key = de_backend_json_key_at(value, i);
        const de_backend_json *v = de_backend_json_at(value, i);
        if (de_str_eq(key, DE_STR("avatar_type"))) {
            if (de_backend_json_type_of(v) != DE_BACKEND_JSON_STRING ||
                !play_valid_name(de_backend_json_string(v), TYPE_ID_MAX, true))
                de_backend_config_error(errs, "profiles.avatar_type",
                                        "must be a content type id");
        } else if (de_str_eq(key, DE_STR("display_name_max"))) {
            i64 n = 0;
            if (!de_backend_json_i64(v, &n) || n < 1 || n > NAME_LIMIT)
                de_backend_config_error(errs, "profiles.display_name_max", "must be 1..64");
        } else {
            de_backend_config_error(
                errs, "profiles", "unknown key (only \"avatar_type\", \"display_name_max\")");
        }
    }
}

static de_result section_apply(const char *tenant, const de_backend_json *value, void *user) {
    de_backend_profiles *p = user;
    i64 name_max = NAME_DEFAULT_MAX;
    de_str avatar = {"", 0};
    if (value) {
        (void)de_backend_json_i64(de_backend_json_get(value, "display_name_max"), &name_max);
        const de_backend_json *a = de_backend_json_get(value, "avatar_type");
        if (de_backend_json_type_of(a) == DE_BACKEND_JSON_STRING)
            avatar = de_backend_json_string(a);
    }
    const arg args[] = {AS(avatar), AI(name_max)};
    return tq(p->db,
              "INSERT OR REPLACE INTO profile_config(tenant, avatar_type, display_name_max)"
              " VALUES(?1,?2,?3)",
              de_str_from_cstr(tenant), args, 2, NULL, NULL);
}

static void section_remove(const char *tenant, void *user) {
    de_backend_profiles *p = user;
    if (tq(p->db, "DELETE FROM profile_config WHERE tenant = ?1", de_str_from_cstr(tenant), NULL,
           0, NULL, NULL) != DE_OK)
        de_error_clear();
}

static de_result config_of(de_backend_profiles *p, de_str tenant, char avatar[TYPE_ID_MAX + 1],
                           i64 *name_max) {
    avatar[0] = '\0';
    *name_max = NAME_DEFAULT_MAX;
    de_backend_stmt *st = NULL;
    DE_TRY(tstmt(p->db,
                 "SELECT avatar_type, display_name_max FROM profile_config WHERE tenant = ?1",
                 tenant, NULL, 0, &st));
    bool row = false;
    const de_result r = de_backend_stmt_step(st, &row);
    if (r == DE_OK && row) {
        if (!play_cstr(de_backend_stmt_column_text(st, 0), avatar, TYPE_ID_MAX + 1))
            avatar[0] = '\0';
        *name_max = de_backend_stmt_column_i64(st, 1);
    }
    de_backend_stmt_finalize(st);
    return r;
}

/* ---------- Tenant data (DBE-R41) ---------- */

static de_result data_export(de_backend_db *db, const char *tenant, de_backend_jw *jw,
                             void *user) {
    de_backend_profiles *p = user;
    static const table_dump tables[] = {
        {"profiles",
         "SELECT account_id, display_name, avatar_item, fields, created_at, updated_at FROM profile"
         " WHERE tenant = ?1 ORDER BY account_id",
         "account_id,display_name,avatar_item,fields,created_at,updated_at", "ittiii"},
        {"config",
         "SELECT avatar_type, display_name_max FROM profile_config WHERE tenant = ?1",
         "avatar_type,display_name_max", "ti"},
    };
    const de_str t = de_str_from_cstr(tenant);
    de_backend_jw_object_begin(jw);
    for (u32 i = 0; i < sizeof tables / sizeof tables[0]; ++i)
        DE_TRY(play_dump(p->alloc, p->tag, db, t, jw, &tables[i]));
    de_backend_jw_object_end(jw);
    return DE_OK;
}

static de_result data_purge(de_backend_db *db, const char *tenant, void *user) {
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    DE_TRY(tq(db, "DELETE FROM profile WHERE tenant = ?1", t, NULL, 0, NULL, NULL));
    return tq(db, "DELETE FROM profile_config WHERE tenant = ?1", t, NULL, 0, NULL, NULL);
}

/* One player's profile (DBE-R43, DBE-R44). Deleting it means the next sign-in to the tenant
 * starts a fresh profile (DBE-R43.AC3). */
static de_result account_export(de_backend_db *db, const char *tenant, i64 account,
                                de_backend_jw *jw, void *user) {
    de_backend_profiles *p = user;
    static const table_dump tables[] = {
        {"profile",
         "SELECT display_name, avatar_item, fields, created_at, updated_at FROM profile"
         " WHERE tenant = ?1 AND account_id = ?2",
         "display_name,avatar_item,fields,created_at,updated_at", "tiiii"},
    };
    return play_dump_account(p->alloc, p->tag, db, tenant, account, jw, tables, 1);
}

static de_result account_purge(de_backend_db *db, const char *tenant, i64 account, bool whole,
                               void *user) {
    (void)whole;
    (void)user;
    const arg args[] = {AI(account)};
    return tq(db, "DELETE FROM profile WHERE tenant = ?1 AND account_id = ?2",
              de_str_from_cstr(tenant), args, 1, NULL, NULL);
}

/* A merge gives the account's records in the tenant to the surviving account (DBE-R42). */
static de_result account_merge(de_backend_db *db, const char *tenant, i64 from, i64 to,
                               void *user) {
    (void)user;
    const de_str t = de_str_from_cstr(tenant);
    const arg a[] = {AI(from), AI(to)};
    DE_TRY(tq(db,
              "UPDATE OR IGNORE profile SET account_id = ?3 WHERE tenant = ?1 AND account_id = ?2",
              t, a, 2, NULL, NULL));
    return DE_OK;
}

/* ---------- Routes ---------- */

typedef struct reqctx {
    de_backend_profiles *p;
    de_str tenant;
    char tenant_c[PLAY_TENANT_MAX + 1];
    i64 caller;
} reqctx;

static bool start(de_backend_profiles *p, de_backend_request *req, de_backend_response *resp,
                  reqctx *rc) {
    rc->p = p;
    rc->tenant = de_backend_request_tenant(req);
    rc->caller = play_caller(req);
    if (!rc->caller || !rc->tenant.len || !play_cstr(rc->tenant, rc->tenant_c,
                                                     sizeof rc->tenant_c)) {
        play_fail(resp, 401, "unauthenticated", "sign in first");
        return false;
    }
    return true;
}

/* The avatar id when the item is still shown: link_shared or public, not taken down. */
static i64 shown_avatar(reqctx *rc, i64 item) {
    if (item <= 0 || !rc->p->content)
        return 0;
    bool found = false;
    i64 owner = 0;
    char type[33];
    de_backend_listing state = DE_BACKEND_LISTING_DRAFT;
    if (de__content_item_brief(rc->p->content, rc->tenant, item, &found, &owner, type, &state) !=
        DE_OK) {
        de_error_clear();
        return 0;
    }
    if (!found || (state != DE_BACKEND_LISTING_LINK_SHARED && state != DE_BACKEND_LISTING_PUBLIC))
        return 0;
    return item;
}

static bool field_public(const pschema *s, de_str name) {
    for (u32 i = 0; s && i < s->count; ++i) {
        if (de_str_eq(name, de_str_from_cstr(s->fields[i].name)))
            return s->pub[i];
    }
    return false;
}

/* Writes {"account_id","display_name","avatar_item","fields",...} from a row of
 * account_id, display_name, avatar_item, fields, created_at, updated_at. */
static void write_profile(reqctx *rc, de_backend_jw *jw, de_backend_stmt *st, bool own) {
    de_backend_jw_object_begin(jw);
    de_backend_jw_key(jw, DE_STR("account_id"));
    de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 0));
    de_backend_jw_key(jw, DE_STR("display_name"));
    de_backend_jw_string(jw, de_backend_stmt_column_text(st, 1));
    de_backend_jw_key(jw, DE_STR("avatar_item"));
    const i64 avatar = de_backend_stmt_column_is_null(st, 2)
                           ? 0
                           : shown_avatar(rc, de_backend_stmt_column_i64(st, 2));
    if (avatar)
        de_backend_jw_i64(jw, avatar);
    else
        de_backend_jw_null(jw);
    de_backend_jw_key(jw, DE_STR("fields"));
    de_backend_json_doc *doc = NULL;
    const pschema *s = schema_of(rc->p, rc->tenant);
    if (de_backend_json_parse(rc->p->alloc, de_backend_stmt_column_text(st, 3), 4, &doc, NULL) ==
        DE_OK) {
        const de_backend_json *f = de_backend_json_doc_root(doc);
        de_backend_jw_object_begin(jw);
        for (u32 i = 0; play_is_object(f) && i < de_backend_json_count(f); ++i) {
            const de_str k = de_backend_json_key_at(f, i);
            if (!own && !field_public(s, k))
                continue;
            de_backend_jw_key(jw, k);
            de_backend_jw_value(jw, de_backend_json_at(f, i));
        }
        de_backend_jw_object_end(jw);
    } else {
        de_error_clear();
        de_backend_jw_object_begin(jw);
        de_backend_jw_object_end(jw);
    }
    de_backend_json_doc_destroy(doc);
    if (own) {
        de_backend_jw_key(jw, DE_STR("created_at"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 4));
        de_backend_jw_key(jw, DE_STR("updated_at"));
        de_backend_jw_i64(jw, de_backend_stmt_column_i64(st, 5));
    }
    de_backend_jw_object_end(jw);
}

/* Answers 200 with the profile of `account`, or 404 profile_not_found. */
static void respond_profile(reqctx *rc, de_backend_response *resp, i64 account, bool own) {
    de_backend_stmt *st = NULL;
    bool row = false;
    const arg args[] = {AI(account)};
    if (tstmt(rc->p->db,
              "SELECT account_id, display_name, avatar_item, fields, created_at, updated_at"
              " FROM profile WHERE tenant = ?1 AND account_id = ?2",
              rc->tenant, args, 1, &st) != DE_OK ||
        de_backend_stmt_step(st, &row) != DE_OK) {
        de_backend_stmt_finalize(st);
        play_fail_db(rc->p->db, resp, false);
        return;
    }
    if (!row) {
        de_backend_stmt_finalize(st);
        play_fail(resp, 404, "profile_not_found", "no profile for this account in this tenant");
        return;
    }
    write_profile(rc, de_backend_respond_writer(resp, 200), st, own);
    de_backend_stmt_finalize(st);
}

static void h_me(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    /* A tenant that existed before this module has members without a profile row. */
    if (insert_default(rc.p->db, rc.caller, rc.tenant, play_now(rc.p->clock, rc.p->clock_user)) !=
        DE_OK) {
        play_fail_db(rc.p->db, resp, false);
        return;
    }
    respond_profile(&rc, resp, rc.caller, true);
}

static void h_get(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    i64 id = 0;
    if (!play_parse_id(de_backend_request_param(req, "id"), &id)) {
        play_fail(resp, 422, "invalid_account_id", "the account id must be a positive integer");
        return;
    }
    respond_profile(&rc, resp, id, id == rc.caller);
}

/* 1..max code points, no control characters, no space at either end. */
static bool display_name_ok(de_str s, i64 max) {
    if (!s.len || s.ptr[0] == ' ' || s.ptr[s.len - 1] == ' ')
        return false;
    i64 points = 0;
    for (size_t i = 0; i < s.len; ++i) {
        const unsigned char ch = (unsigned char)s.ptr[i];
        if (ch < 0x20 || ch == 0x7f)
            return false;
        if ((ch & 0xC0) != 0x80)
            ++points;
    }
    return points <= max && de__utf8_valid(s.ptr, s.len);
}

/* 422 invalid_profile {"field","expected"} (DBE-R3.AC1). */
static void fail_fields(de_backend_profiles *p, de_backend_response *resp, de_str field,
                        const char *expected) {
    de_backend_jw *jw = NULL;
    de_str details = {NULL, 0};
    if (de_backend_jw_create(p->alloc, &jw) == DE_OK) {
        de_backend_jw_object_begin(jw);
        de_backend_jw_key(jw, DE_STR("field"));
        if (field.len)
            de_backend_jw_string(jw, field);
        else
            de_backend_jw_null(jw);
        de_backend_jw_key(jw, DE_STR("expected"));
        de_backend_jw_cstr(jw, expected);
        de_backend_jw_object_end(jw);
        if (de_backend_jw_text(jw, &details) != DE_OK)
            details = (de_str){NULL, 0};
    }
    de_error_clear();
    de_backend_respond_error(resp, 422, "invalid_profile",
                             "a profile field is not declared or has the wrong type", details);
    de_backend_jw_destroy(jw);
}

/* The avatar must be the tenant's avatar type, owned by the caller and shown. */
static bool avatar_ok(reqctx *rc, de_backend_response *resp, i64 item, const char *avatar_type) {
    if (!avatar_type[0] || !rc->p->content) {
        play_fail(resp, 422, "invalid_avatar", "this tenant has no avatar type");
        return false;
    }
    bool found = false;
    i64 owner = 0;
    char type[33];
    de_backend_listing state = DE_BACKEND_LISTING_DRAFT;
    if (de__content_item_brief(rc->p->content, rc->tenant, item, &found, &owner, type, &state) !=
        DE_OK) {
        play_fail_db(rc->p->db, resp, false);
        return false;
    }
    if (!found || owner != rc->caller || strcmp(type, avatar_type) != 0 ||
        (state != DE_BACKEND_LISTING_LINK_SHARED && state != DE_BACKEND_LISTING_PUBLIC)) {
        play_fail(resp, 422, "invalid_avatar",
                  "avatar_item must be your own shared or public item of the avatar type");
        return false;
    }
    return true;
}

static void h_patch(de_backend_request *req, de_backend_response *resp, void *user) {
    reqctx rc;
    if (!start(user, req, resp, &rc))
        return;
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    if (!play_is_object(body)) {
        play_fail(resp, 422, "invalid_body", "body must be an object");
        return;
    }
    for (u32 i = 0; i < de_backend_json_count(body); ++i) {
        const de_str k = de_backend_json_key_at(body, i);
        if (!de_str_eq(k, DE_STR("display_name")) && !de_str_eq(k, DE_STR("avatar_item")) &&
            !de_str_eq(k, DE_STR("fields"))) {
            play_fail(resp, 422, "invalid_body",
                      "unknown key (only \"display_name\", \"avatar_item\", \"fields\")");
            return;
        }
    }
    de_backend_profiles *p = rc.p;
    char avatar_type[TYPE_ID_MAX + 1];
    i64 name_max = 0;
    if (config_of(p, rc.tenant, avatar_type, &name_max) != DE_OK) {
        play_fail_db(p->db, resp, false);
        return;
    }
    const pschema *s = schema_of(p, rc.tenant);

    const de_backend_json *name_v = de_backend_json_get(body, "display_name");
    const de_str name = de_backend_json_string(name_v);
    if (name_v && (de_backend_json_type_of(name_v) != DE_BACKEND_JSON_STRING ||
                   !display_name_ok(name, name_max))) {
        char msg[96];
        snprintf(msg, sizeof msg,
                 "display_name must be 1..%lld characters, no control characters or edge spaces",
                 (long long)name_max);
        play_fail(resp, 422, "invalid_display_name", msg);
        return;
    }

    const de_backend_json *avatar_v = de_backend_json_get(body, "avatar_item");
    i64 avatar = 0;
    if (avatar_v && de_backend_json_type_of(avatar_v) != DE_BACKEND_JSON_NULL) {
        if (!de_backend_json_i64(avatar_v, &avatar) || avatar <= 0) {
            play_fail(resp, 422, "invalid_avatar", "avatar_item must be an item id or null");
            return;
        }
        if (!avatar_ok(&rc, resp, avatar, avatar_type))
            return;
    }

    const de_backend_json *fields_v = de_backend_json_get(body, "fields");
    de_str fields_text = {NULL, 0};
    de_backend_jw *fw = NULL;
    if (fields_v) {
        de_str field = {NULL, 0};
        const char *expected = "object";
        if (!de__meta_valid(s ? s->fields : NULL, s ? s->count : 0, fields_v, &field,
                            &expected)) {
            fail_fields(p, resp, field, expected);
            return;
        }
        if (de_backend_jw_create(p->alloc, &fw) != DE_OK) {
            play_fail_db(p->db, resp, false);
            return;
        }
        de_backend_jw_value(fw, fields_v);
        if (de_backend_jw_text(fw, &fields_text) != DE_OK || fields_text.len > FIELDS_TEXT_MAX) {
            de_backend_jw_destroy(fw);
            de_error_clear();
            play_fail(resp, 422, "invalid_profile", "the fields are too large");
            return;
        }
    }

    /* The text filter runs last: it can be the slowest check (DBE-R25 limits apply). */
    bool filter_parked = false;
    if (name_v && s && s->text_filter && p->content &&
        !de__content_filter_text(p->content, req, s->text_filter, s->user, rc.tenant_c,
                                 rc.caller, name, resp, "display_name_rejected",
                                 "the display name was refused", &filter_parked)) {
        de_backend_jw_destroy(fw); /* refused, or parked on the hook lane (DENG-1030) */
        return;
    }

    de_backend_db *db = p->db;
    const i64 now = play_now(p->clock, p->clock_user);
    de_result r = de_backend_db_begin(db);
    if (r == DE_OK)
        r = insert_default(db, rc.caller, rc.tenant, now);
    if (r == DE_OK && name_v) {
        const arg args[] = {AI(rc.caller), AS(name), AI(now)};
        r = tq(db,
               "UPDATE profile SET display_name = ?3, updated_at = ?4 WHERE tenant = ?1"
               " AND account_id = ?2",
               rc.tenant, args, 3, NULL, NULL);
    }
    if (r == DE_OK && avatar_v) {
        const arg args[] = {AI(rc.caller), avatar ? AI(avatar) : ANULL, AI(now)};
        r = tq(db,
               "UPDATE profile SET avatar_item = ?3, updated_at = ?4 WHERE tenant = ?1"
               " AND account_id = ?2",
               rc.tenant, args, 3, NULL, NULL);
    }
    if (r == DE_OK && fields_v) {
        const arg args[] = {AI(rc.caller), AS(fields_text), AI(now)};
        r = tq(db,
               "UPDATE profile SET fields = ?3, updated_at = ?4 WHERE tenant = ?1"
               " AND account_id = ?2",
               rc.tenant, args, 3, NULL, NULL);
    }
    de_backend_jw_destroy(fw);
    if (r == DE_OK)
        r = de_backend_db_commit(db);
    if (r != DE_OK) {
        play_fail_db(db, resp, true);
        return;
    }
    respond_profile(&rc, resp, rc.caller, true);
}

/* ---------- Lifetime ---------- */

de_result de_backend_profiles_create(de_backend_server *srv, const de_backend_profiles_desc *desc,
                                     de_backend_profiles **out) {
    if (!srv || !desc || !desc->auth || !desc->tenancy || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_profiles_create: NULL argument");
    const de_allocator *alloc = de__backend_server_alloc(srv);
    const u32 tag = de__backend_tag();
    de_backend_profiles *p = (de_backend_profiles *)DE_ALLOC(
        alloc, sizeof *p, DE_ALIGNOF(de_backend_profiles), tag);
    if (!p)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_profiles_create: no memory");
    memset(p, 0, sizeof *p);
    p->alloc = alloc;
    p->tag = tag;
    p->db = de_backend_server_db(srv);
    p->tc = desc->tenancy;
    p->content = desc->content;
    p->clock = desc->clock;
    p->clock_user = desc->clock_user;
    de_result r = de_backend_db_migrate(
        p->db, "profiles", k_profile_migrations,
        (u32)(sizeof k_profile_migrations / sizeof k_profile_migrations[0]));
    if (r == DE_OK) {
        const de_backend_tenant_section_desc sec = {"profiles", section_validate, section_apply,
                                                    section_remove, p};
        r = de_backend_tenancy_add_section(p->tc, &sec);
    }
    if (r == DE_OK) {
        const de_backend_tenant_data_desc data = {
            .name = "profiles",
            .export_fn = data_export,
            .purge_fn = data_purge,
            .user = p,
            .account_export_fn = account_export,
            .account_purge_fn = account_purge,
            .account_merge_fn = account_merge,
        };
        r = de_backend_tenancy_add_data(p->tc, &data);
    }
    const play_route routes[] = {
        {DE_BACKEND_GET, "me/profile", h_me, 0, DE_BACKEND_CLASS_API},
        {DE_BACKEND_PATCH, "me/profile", h_patch, PROFILE_BODY_MAX, DE_BACKEND_CLASS_API},
        {DE_BACKEND_GET, "profiles/{id}", h_get, 0, DE_BACKEND_CLASS_API},
    };
    if (r == DE_OK)
        r = play_add_routes(srv, routes, (u32)(sizeof routes / sizeof routes[0]), p);
    if (r != DE_OK) {
        DE_FREE(alloc, p, sizeof *p);
        return r;
    }
    de__auth_set_join_hook(desc->auth, join, p);
    *out = p;
    return DE_OK;
}

de_result de_backend_profiles_register(de_backend_profiles *p,
                                       const de_backend_profile_schema_desc *d) {
    static const char who[] = "de_backend_profiles_register";
    if (!p || !d)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: NULL argument", who);
    if (p->schema_count >= SCHEMAS_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: at most 16 schemas", who);
    if (d->tenant && (!d->tenant[0] || strlen(d->tenant) > PLAY_TENANT_MAX))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: bad tenant id", who);
    if (!d->registry != !d->schema_type)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: registry and schema_type go together", who);
    if (d->text_filter && !p->content)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "%s: a text filter needs de_backend_profiles_desc.content", who);
    for (u32 i = 0; i < p->schema_count; ++i) {
        const char *t = d->tenant ? d->tenant : "";
        if (strcmp(p->schemas[i].tenant, t) == 0)
            return DE_FAIL(DE_ERR_ALREADY_EXISTS, "%s: tenant '%s' already has a schema", who,
                           d->tenant ? d->tenant : "*");
    }
    pschema *s = &p->schemas[p->schema_count];
    memset(s, 0, sizeof *s);
    if (d->tenant)
        snprintf(s->tenant, sizeof s->tenant, "%s", d->tenant);
    if (d->registry) {
        u32 version = 0;
        DE_TRY(de__meta_derive(d->registry, d->schema_type, who, s->fields,
                               DE_BACKEND_CONTENT_META_FIELDS_MAX, &s->count, &version));
    }
    /* "a,b,c": every name must be a declared field. */
    for (const char *at = d->public_fields; at && *at;) {
        const char *end = strchr(at, ',');
        const size_t n = end ? (size_t)(end - at) : strlen(at);
        bool found = false;
        for (u32 i = 0; i < s->count; ++i) {
            if (strlen(s->fields[i].name) == n && memcmp(s->fields[i].name, at, n) == 0) {
                s->pub[i] = true;
                found = true;
            }
        }
        if (!found)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: public field '%.*s' is not in '%s'", who,
                           (int)n, at, d->schema_type ? d->schema_type : "(no schema)");
        at = end ? end + 1 : at + n;
    }
    s->text_filter = d->text_filter;
    s->user = d->user;
    p->schema_count++;
    return DE_OK;
}

void de_backend_profiles_destroy(de_backend_profiles *p) {
    if (!p)
        return;
    DE_FREE(p->alloc, p, sizeof *p);
}
