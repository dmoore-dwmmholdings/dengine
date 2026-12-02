/* Content types with reflected metadata, game hooks and idempotent POSTs (DENG-954, Disegno
 * DBE-R22, DBE-R24, DBE-R25). The stack is dev mode's, built by hand so the hook clock and the
 * database file are the test's.
 *
 * DBE-R24.AC1 wrong_type_names_field         DBE-R24.AC2 searchable_field_is_a_filter
 * DBE-R24     schema_changes (optional field compatible; other changes need a migration)
 * DBE-R25.AC1 hook_timeout                   DBE-R25.AC3 publish_default_applies
 * DBE-R22.AC3 idempotent_post_creates_one    also: the "hooks" config section, memory limit.
 * DBE-R4.AC3  upload_hook_timeout_rejects (DENG-991). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dengine/de_reflect.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

/* ---------- reflected metadata ---------- */

typedef struct DeckMeta {
    char name[32];
    i32 cards;
    bool ranked;
} DeckMeta;

static const de_field_info k_deck_v1[] = {
    DE_FIELD(DeckMeta, name, DE_FK_STRING, DE_FIELD_SERIALIZE | DE_FIELD_SEARCHABLE),
    DE_FIELD_EX(DeckMeta, cards, DE_FK_I32, DE_FIELD_SERIALIZE | DE_FIELD_FILTER,
                {1, 60, 0, 0, 0, 0}),
    DE_FIELD(DeckMeta, ranked, DE_FK_BOOL, DE_FIELD_SERIALIZE),
};

/* v2 adds an optional field: compatible. */
typedef struct DeckMetaV2 {
    char name[32];
    i32 cards;
    bool ranked;
    char art[16];
} DeckMetaV2;

static const de_field_info k_deck_v2[] = {
    DE_FIELD(DeckMetaV2, name, DE_FK_STRING, DE_FIELD_SERIALIZE | DE_FIELD_SEARCHABLE),
    DE_FIELD_EX(DeckMetaV2, cards, DE_FK_I32, DE_FIELD_SERIALIZE | DE_FIELD_FILTER,
                {1, 60, 0, 0, 0, 0}),
    DE_FIELD(DeckMetaV2, ranked, DE_FK_BOOL, DE_FIELD_SERIALIZE),
    DE_FIELD(DeckMetaV2, art, DE_FK_STRING, DE_FIELD_SERIALIZE),
};

/* v3 renames "cards" to "count": not compatible. */
typedef struct DeckMetaV3 {
    char name[32];
    i32 count;
    bool ranked;
    char art[16];
} DeckMetaV3;

static const de_field_info k_deck_v3[] = {
    DE_FIELD(DeckMetaV3, name, DE_FK_STRING, DE_FIELD_SERIALIZE | DE_FIELD_SEARCHABLE),
    DE_FIELD(DeckMetaV3, count, DE_FK_I32, DE_FIELD_SERIALIZE),
    DE_FIELD(DeckMetaV3, ranked, DE_FK_BOOL, DE_FIELD_SERIALIZE),
    DE_FIELD(DeckMetaV3, art, DE_FK_STRING, DE_FIELD_SERIALIZE),
};

/* Registers one of the versions under the name "DeckMeta". */
static de_type_registry *deck_registry(u32 version) {
    de_type_registry *reg = NULL;
    if (de_type_registry_create(NULL, &reg) != DE_OK)
        return NULL;
    de_type_desc d;
    if (version == 1)
        d = DE_TYPE_DESC(DeckMeta, 1, k_deck_v1);
    else if (version == 2)
        d = DE_TYPE_DESC(DeckMetaV2, 2, k_deck_v2);
    else
        d = DE_TYPE_DESC(DeckMetaV3, 3, k_deck_v3);
    d.name = "DeckMeta";
    if (!de_type_register(reg, &d).id) {
        de_type_registry_destroy(reg);
        return NULL;
    }
    return reg;
}

/* ---------- hooks and the hook clock ---------- */

static u64 g_clock_ns;
static u64 g_hook_takes_ns; /* how far the clock moves while a hook runs */
static bool g_in_hook;
static size_t g_hook_alloc; /* bytes the validator asks for */

static u64 hook_clock(void *user) {
    (void)user;
    if (g_in_hook)
        g_clock_ns += g_hook_takes_ns;
    return g_clock_ns;
}

static de_backend_hook_result h_validate(const de_backend_content_ctx *x,
                                         de_backend_hook_reasons *r, void *user) {
    (void)r, (void)user;
    g_in_hook = true;
    if (g_hook_alloc) {
        void *p = DE_ALLOC(x->alloc, g_hook_alloc, 16, 0);
        if (p)
            DE_FREE(x->alloc, p, g_hook_alloc);
    }
    return DE_BACKEND_HOOK_ALLOW;
}

static de_backend_hook_result h_publish(const de_backend_content_ctx *x,
                                        de_backend_hook_reasons *r, void *user) {
    (void)x, (void)r, (void)user;
    g_in_hook = true;
    return DE_BACKEND_HOOK_ALLOW;
}

/* ---------- migration ---------- */

static u32 g_migrated_from;
static u32 g_migrations;

static de_result migrate_v3(u32 from_version, de_str old, de_backend_jw *out, void *user) {
    (void)user;
    g_migrated_from = from_version;
    ++g_migrations;
    /* {"name":..,"cards":N,..} -> {"count":N}; enough for the test. */
    char text[512];
    snprintf(text, sizeof text, "%.*s", (int)old.len, old.ptr);
    de_backend_jw_object_begin(out);
    de_backend_jw_key(out, DE_STR("count"));
    de_backend_jw_i64(out, at_int(text, "cards"));
    de_backend_jw_object_end(out);
    return DE_OK;
}

/* ---------- the stack ---------- */

typedef struct stack {
    de_backend_server *srv;
    de_backend_ratelimit *rl;
    de_backend_auth *auth;
    de_backend_tenancy *tc;
    de_backend_content *ct;
    de_type_registry *reg;
    char token[1024];
    bt_resp r;
} stack;

static void stack_close(stack *s) {
    de_backend_content_destroy(s->ct);
    de_backend_tenancy_destroy(s->tc);
    de_backend_auth_destroy(s->auth);
    de_backend_ratelimit_destroy(s->rl);
    de_backend_server_destroy(s->srv);
    de_type_registry_destroy(s->reg);
    memset(s, 0, sizeof *s);
}

/* Builds the stack with "DeckMeta" of `schema_version` on type cards.deck (0: no schema).
 * Returns register_type's result for cards.deck. */
static de_result stack_open(stack *s, const char *db_path, u32 schema_version, bool migrate) {
    memset(s, 0, sizeof *s);
    de_backend_server_desc sd = {0};
    sd.db_path = db_path;
    sd.bind_address = "127.0.0.1";
    if (de_backend_server_create(&sd, &s->srv) != DE_OK)
        return DE_ERR_INTERNAL;
    de_backend_ratelimit_desc rd;
    memset(&rd, 0, sizeof rd);
    if (de_backend_ratelimit_create(s->srv, &rd, &s->rl) != DE_OK)
        return DE_ERR_INTERNAL;
    static const u8 secret[32] = {9, 5, 4};
    const de_backend_signing_key key = {"t1", secret, (u32)sizeof secret};
    de_backend_auth_desc ad;
    memset(&ad, 0, sizeof ad);
    ad.keys = &key;
    ad.key_count = 1;
    ad.allow_dev_provider = true;
    if (de_backend_auth_create(s->srv, &ad, &s->auth) != DE_OK)
        return DE_ERR_INTERNAL;
    de_backend_tenancy_desc td;
    memset(&td, 0, sizeof td);
    td.auth = s->auth;
    td.ratelimit = s->rl;
    if (de_backend_tenancy_create(s->srv, &td, &s->tc) != DE_OK)
        return DE_ERR_INTERNAL;
    de_backend_content_desc cd;
    memset(&cd, 0, sizeof cd);
    cd.auth = s->auth;
    cd.tenancy = s->tc;
    cd.hook_clock = hook_clock;
    if (de_backend_content_create(s->srv, &cd, &s->ct) != DE_OK)
        return DE_ERR_INTERNAL;
    de_backend_content_type_desc level;
    memset(&level, 0, sizeof level);
    level.id = "cards.level";
    level.validate = h_validate;
    level.publish = h_publish;
    if (de_backend_content_register_type(s->ct, &level) != DE_OK)
        return DE_ERR_INTERNAL;
    de_backend_content_type_desc deck;
    memset(&deck, 0, sizeof deck);
    deck.id = "cards.deck";
    if (schema_version) {
        s->reg = deck_registry(schema_version);
        if (!s->reg)
            return DE_ERR_INTERNAL;
        deck.registry = s->reg;
        deck.schema_type = "DeckMeta";
        deck.migrate_metadata = migrate ? migrate_v3 : NULL;
    }
    const de_result typed = de_backend_content_register_type(s->ct, &deck);
    if (typed != DE_OK)
        return typed;
    if (de_backend_tenancy_load(s->tc) != DE_OK || de_backend_server_listen(s->srv) != DE_OK)
        return DE_ERR_INTERNAL;
    return DE_OK;
}

static de_result apply(stack *s, const char *hooks) {
    char cfg[512];
    snprintf(cfg, sizeof cfg,
             "{\"id\":\"cards\",\"version\":1,\"environment\":\"dev\","
             "\"auth\":{\"providers\":[\"dev\"]}%s%s}",
             hooks ? ",\"hooks\":" : "", hooks ? hooks : "");
    return de_backend_tenancy_apply(s->tc, de_str_from_cstr(cfg), false, NULL);
}

static void sign_in(stack *s, const char *user) {
    char body[96];
    snprintf(body, sizeof body, "{\"user\":\"%s\"}", user);
    ASSERT_TRUE(at_request(s->srv, "POST", "/v1/cards/auth/dev", NULL, body, &s->r));
    ASSERT_EQ(s->r.status, 200);
    at_str(s->r.body, "access_token", s->token, sizeof s->token);
    ASSERT_TRUE(s->token[0] != '\0');
}

static int req(stack *s, const char *method, const char *path, const char *json) {
    char full[512];
    snprintf(full, sizeof full, "/v1/cards/%s", path);
    if (!at_request(s->srv, method, full, s->token, json, &s->r))
        return 0;
    return s->r.status;
}

static const char *code_of(stack *s, char *buf) { return at_str(s->r.body, "code", buf, 64); }

/* Creates an item with `meta` (NULL: none), adds a version and publishes it public. */
static i64 make_public(stack *s, const char *type, const char *title, const char *meta) {
    char body[512];
    snprintf(body, sizeof body, "{\"type\":\"%s\",\"title\":\"%s\"%s%s}", type, title,
             meta ? ",\"metadata\":" : "", meta ? meta : "");
    EXPECT_EQ(req(s, "POST", "items", body), 201);
    const i64 id = at_int(s->r.body, "id");
    char path[96];
    snprintf(path, sizeof path, "items/%lld/versions", (long long)id);
    EXPECT_EQ(req(s, "POST", path, "{\"data\":\"YWFh\"}"), 201);
    snprintf(path, sizeof path, "items/%lld/publish", (long long)id);
    EXPECT_EQ(req(s, "POST", path, "{\"state\":\"public\"}"), 200);
    return id;
}

static u32 count_of(const char *body, const char *needle) {
    u32 n = 0;
    for (const char *p = strstr(body, needle); p; p = strstr(p + 1, needle))
        ++n;
    return n;
}

static void temp_db(char *out, size_t cap, const char *tag) {
    /* In the test's working directory, like the other backend restart tests. */
    snprintf(out, cap, "de_backend_meta_%s_test.db", tag);
    remove(out);
}

/* ---------- tests ---------- */

/* DBE-R24.AC1: a wrong-type metadata field is a typed error that names the field. */
TEST(backend_content_meta, wrong_type_names_field) {
    stack s;
    ASSERT_EQ(stack_open(&s, NULL, 1, false), DE_OK);
    ASSERT_EQ(apply(&s, NULL), DE_OK);
    sign_in(&s, "alice");
    char code[64], field[64], expected[64];
    EXPECT_EQ(req(&s, "POST", "items",
                  "{\"type\":\"cards.deck\",\"title\":\"A\",\"metadata\":{\"name\":\"Fire\","
                  "\"cards\":\"forty\"}}"),
              422);
    EXPECT_STREQ(code_of(&s, code), "invalid_metadata");
    EXPECT_STREQ(at_str(s.r.body, "field", field, sizeof field), "cards");
    EXPECT_STREQ(at_str(s.r.body, "expected", expected, sizeof expected), "integer");
    EXPECT_EQ(req(&s, "POST", "items",
                  "{\"type\":\"cards.deck\",\"title\":\"A\",\"metadata\":{\"ranked\":1}}"),
              422);
    EXPECT_STREQ(at_str(s.r.body, "field", field, sizeof field), "ranked");
    EXPECT_EQ(req(&s, "POST", "items",
                  "{\"type\":\"cards.deck\",\"title\":\"A\",\"metadata\":{\"cards\":61}}"),
              422);
    EXPECT_STREQ(at_str(s.r.body, "field", field, sizeof field), "cards");
    EXPECT_EQ(req(&s, "POST", "items",
                  "{\"type\":\"cards.deck\",\"title\":\"A\",\"metadata\":{\"colour\":\"red\"}}"),
              422);
    EXPECT_STREQ(at_str(s.r.body, "field", field, sizeof field), "colour");
    EXPECT_STREQ(at_str(s.r.body, "expected", expected, sizeof expected), "no such field");
    EXPECT_EQ(req(&s, "POST", "items",
                  "{\"type\":\"cards.deck\",\"title\":\"A\",\"metadata\":{\"name\":"
                  "\"0123456789012345678901234567890123\"}}"),
              422);
    EXPECT_STREQ(at_str(s.r.body, "field", field, sizeof field), "name");
    /* A type with no schema takes no metadata. */
    EXPECT_EQ(req(&s, "POST", "items",
                  "{\"type\":\"cards.level\",\"title\":\"A\",\"metadata\":{\"x\":1}}"),
              422);
    EXPECT_STREQ(code_of(&s, code), "invalid_metadata");
    /* Valid metadata is stored and read back. */
    EXPECT_EQ(req(&s, "POST", "items",
                  "{\"type\":\"cards.deck\",\"title\":\"A\",\"metadata\":{\"name\":\"Fire\","
                  "\"cards\":40,\"ranked\":true}}"),
              201);
    const i64 id = at_int(s.r.body, "id");
    char path[64];
    snprintf(path, sizeof path, "items/%lld", (long long)id);
    EXPECT_EQ(req(&s, "GET", path, NULL), 200);
    EXPECT_EQ(at_int(s.r.body, "cards"), 40);
    EXPECT_TRUE(strstr(s.r.body, "\"ranked\":true") != NULL);
    stack_close(&s);
    de_error_clear();
}

/* DBE-R24.AC2: a searchable field is a browse filter with no extra code. */
TEST(backend_content_meta, searchable_field_is_a_filter) {
    stack s;
    ASSERT_EQ(stack_open(&s, NULL, 1, false), DE_OK);
    ASSERT_EQ(apply(&s, NULL), DE_OK);
    sign_in(&s, "alice");
    EXPECT_EQ(req(&s, "GET", "content-types/cards.deck", NULL), 200);
    EXPECT_TRUE(strstr(s.r.body, "\"filters\"") != NULL);
    EXPECT_TRUE(strstr(s.r.body, "\"param\":\"meta.name\"") != NULL);
    EXPECT_TRUE(strstr(s.r.body, "\"match\":\"search\"") != NULL);
    EXPECT_TRUE(strstr(s.r.body, "\"param\":\"meta.cards\"") != NULL);
    EXPECT_TRUE(strstr(s.r.body, "\"param\":\"meta.ranked\"") == NULL);
    EXPECT_TRUE(strstr(s.r.body, "\"maximum\":60") != NULL);
    EXPECT_EQ(req(&s, "GET", "content-types/no.such", NULL), 404);
    make_public(&s, "cards.deck", "One", "{\"name\":\"Starfire\",\"cards\":40}");
    make_public(&s, "cards.deck", "Two", "{\"name\":\"Frost\",\"cards\":30}");
    make_public(&s, "cards.deck", "Three", "{\"name\":\"STAR power\",\"cards\":30}");
    EXPECT_EQ(req(&s, "GET", "items?type=cards.deck", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"title\":"), 3u);
    EXPECT_EQ(req(&s, "GET", "items?type=cards.deck&meta.name=star", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"title\":"), 2u);
    EXPECT_EQ(req(&s, "GET", "items?type=cards.deck&meta.cards=30", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"title\":"), 2u);
    EXPECT_EQ(req(&s, "GET", "items?type=cards.deck&meta.cards=30&meta.name=star", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"title\":"), 1u);
    EXPECT_TRUE(strstr(s.r.body, "\"Three\"") != NULL);
    char code[64];
    EXPECT_EQ(req(&s, "GET", "items?type=cards.deck&meta.ranked=true", NULL), 400);
    EXPECT_STREQ(code_of(&s, code), "invalid_filter");
    EXPECT_EQ(req(&s, "GET", "items?meta.name=star", NULL), 400);
    stack_close(&s);
    de_error_clear();
}

/* DENG-1255: `title=` and `q=` browse filters. Public items only; case folded; every word of q
 * must occur in the title, description or tags; values are bound parameters. */
TEST(backend_content_meta, text_search_filters) {
    stack s;
    ASSERT_EQ(stack_open(&s, NULL, 1, false), DE_OK);
    ASSERT_EQ(apply(&s, NULL), DE_OK);
    sign_in(&s, "alice");
    make_public(&s, "cards.deck", "Starfire Deck", NULL);
    make_public(&s, "cards.deck", "Frost Deck", NULL);
    EXPECT_EQ(req(&s, "POST", "items",
                  "{\"type\":\"cards.deck\",\"title\":\"Plain\",\"description\":\"A glacier "
                  "build\",\"tags\":[\"ice-age\",\"fast\"]}"),
              201);
    const i64 id = at_int(s.r.body, "id");
    char path[96];
    snprintf(path, sizeof path, "items/%lld/versions", (long long)id);
    EXPECT_EQ(req(&s, "POST", path, "{\"data\":\"YWFh\"}"), 201);
    snprintf(path, sizeof path, "items/%lld/publish", (long long)id);
    EXPECT_EQ(req(&s, "POST", path, "{\"state\":\"public\"}"), 200);
    /* A private item never matches. */
    EXPECT_EQ(req(&s, "POST", "items",
                  "{\"type\":\"cards.deck\",\"title\":\"Secret Starfire\"}"),
              201);
    EXPECT_EQ(req(&s, "GET", "items?title=starfire", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"title\":"), 1u);
    EXPECT_TRUE(strstr(s.r.body, "\"Starfire Deck\"") != NULL);
    EXPECT_EQ(req(&s, "GET", "items?type=cards.deck&title=DECK", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"title\":"), 2u);
    /* The title filter does not look at the description or tags. */
    EXPECT_EQ(req(&s, "GET", "items?title=glacier", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"title\":"), 0u);
    /* q looks at all three text fields. */
    EXPECT_EQ(req(&s, "GET", "items?q=glacier", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"title\":"), 1u);
    EXPECT_EQ(req(&s, "GET", "items?q=ICE-AGE", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"title\":"), 1u);
    EXPECT_EQ(req(&s, "GET", "items?q=plain%20fast", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"title\":"), 1u);
    EXPECT_EQ(req(&s, "GET", "items?q=plain%20frost", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"title\":"), 0u);
    /* Combined with the type, the sort and paging. */
    EXPECT_EQ(req(&s, "GET", "items?type=cards.deck&q=deck&sort=top&limit=1", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"title\":"), 1u);
    EXPECT_TRUE(strstr(s.r.body, "next_cursor") != NULL);
    /* SQL metacharacters are data. */
    EXPECT_EQ(req(&s, "GET", "items?q=%27%20OR%201%3D1%20--", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"title\":"), 0u);
    EXPECT_EQ(req(&s, "GET", "items?title=%25", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"title\":"), 0u);
    /* Limits. */
    char code[64];
    EXPECT_EQ(req(&s, "GET", "items?q=a%20b%20c%20d%20e", NULL), 400);
    EXPECT_STREQ(code_of(&s, code), "invalid_filter");
    stack_close(&s);
    de_error_clear();
}

/* DBE-R24: adding an optional field is compatible; another change needs migrate_metadata and a
 * higher version, and the migration rewrites the stored metadata. */
TEST(backend_content_meta, schema_changes) {
    char db[512];
    temp_db(db, sizeof db, "schema");
    stack s;
    ASSERT_EQ(stack_open(&s, db, 1, false), DE_OK);
    ASSERT_EQ(apply(&s, NULL), DE_OK);
    sign_in(&s, "alice");
    EXPECT_EQ(req(&s, "POST", "items",
                  "{\"type\":\"cards.deck\",\"title\":\"Old\",\"metadata\":{\"name\":\"Fire\","
                  "\"cards\":20}}"),
              201);
    const i64 id = at_int(s.r.body, "id");
    stack_close(&s);
    /* v2 adds "art": compatible, no migration. */
    ASSERT_EQ(stack_open(&s, db, 2, false), DE_OK);
    stack_close(&s);
    /* v3 renames a field: refused without a migration... */
    EXPECT_EQ(stack_open(&s, db, 3, false), DE_ERR_VERSION_MISMATCH);
    de_error_clear();
    stack_close(&s);
    /* ...and runs it with one. */
    g_migrations = 0;
    ASSERT_EQ(stack_open(&s, db, 3, true), DE_OK);
    EXPECT_EQ(g_migrations, 1u);
    EXPECT_EQ(g_migrated_from, 2u);
    ASSERT_EQ(apply(&s, NULL), DE_OK);
    sign_in(&s, "alice");
    char path[64];
    snprintf(path, sizeof path, "items/%lld", (long long)id);
    EXPECT_EQ(req(&s, "GET", path, NULL), 200);
    EXPECT_TRUE(strstr(s.r.body, "\"metadata\":{\"count\":20}") != NULL);
    if (!strstr(s.r.body, "\"metadata\":{\"count\":20}"))
        fprintf(stderr, "item: %s\n", s.r.body);
    EXPECT_EQ(req(&s, "GET", "content-types/cards.deck", NULL), 200);
    EXPECT_EQ(at_int(s.r.body, "version"), 3);
    stack_close(&s);
    /* Going back to v2 is not compatible with v3 and has no higher version. */
    EXPECT_EQ(stack_open(&s, db, 2, true), DE_ERR_VERSION_MISMATCH);
    de_error_clear();
    stack_close(&s);
    remove(db);
}

/* DBE-R25.AC1: a hook that runs past the tenant's timeout_ms is 503 hook_timeout. Also the
 * memory limit. */
TEST(backend_content_meta, hook_timeout) {
    stack s;
    ASSERT_EQ(stack_open(&s, NULL, 0, false), DE_OK);
    ASSERT_EQ(apply(&s, "{\"timeout_ms\":50,\"memory_bytes\":65536}"), DE_OK);
    sign_in(&s, "alice");
    EXPECT_EQ(req(&s, "POST", "items", "{\"type\":\"cards.level\",\"title\":\"L\"}"), 201);
    const i64 id = at_int(s.r.body, "id");
    char path[96], code[64];
    snprintf(path, sizeof path, "items/%lld/versions", (long long)id);
    g_hook_alloc = 0;
    g_hook_takes_ns = 60ull * 1000000ull;
    g_in_hook = false;
    EXPECT_EQ(req(&s, "POST", path, "{\"data\":\"YWFh\"}"), 503);
    EXPECT_STREQ(code_of(&s, code), "hook_timeout");
    g_in_hook = false;
    g_hook_takes_ns = 40ull * 1000000ull;
    EXPECT_EQ(req(&s, "POST", path, "{\"data\":\"YWFh\"}"), 201);
    g_in_hook = false;
    g_hook_alloc = 1u << 20;
    EXPECT_EQ(req(&s, "POST", path, "{\"data\":\"YWJj\"}"), 503);
    EXPECT_STREQ(code_of(&s, code), "hook_memory_limit");
    g_hook_alloc = 0;
    /* The publish hook has the same limit. */
    g_in_hook = false;
    g_hook_takes_ns = 60ull * 1000000ull;
    snprintf(path, sizeof path, "items/%lld/publish", (long long)id);
    EXPECT_EQ(req(&s, "POST", path, "{\"state\":\"public\"}"), 503);
    EXPECT_STREQ(code_of(&s, code), "hook_timeout");
    g_in_hook = false;
    g_hook_takes_ns = 0;
    /* The hook runs in its worker (DENG-1043): its call counter changes there, not here. */
    EXPECT_EQ(req(&s, "POST", path, "{\"state\":\"public\"}"), 200);
    g_in_hook = false;
    stack_close(&s);
    de_error_clear();
}

/* DBE-R4.AC3: a validator that runs past timeout_ms rejects an upload at complete; nothing is
 * stored and the upload stays, so complete can be sent again. */
TEST(backend_content_meta, upload_hook_timeout_rejects) {
    stack s;
    ASSERT_EQ(stack_open(&s, NULL, 0, false), DE_OK);
    ASSERT_EQ(apply(&s, "{\"timeout_ms\":50,\"memory_bytes\":65536}"), DE_OK);
    sign_in(&s, "alice");
    EXPECT_EQ(req(&s, "POST", "items", "{\"type\":\"cards.level\",\"title\":\"L\"}"), 201);
    const i64 id = at_int(s.r.body, "id");
    char path[128], body[160], code[64], hex[65];
    u8 d[32];
    de__sha256("abc", 3, d);
    for (u32 i = 0; i < 32; ++i)
        snprintf(hex + 2 * i, 3, "%02x", d[i]);
    snprintf(body, sizeof body, "{\"size\":3,\"sha256\":\"%s\"}", hex);
    snprintf(path, sizeof path, "items/%lld/uploads", (long long)id);
    ASSERT_EQ(req(&s, "POST", path, body), 201);
    const i64 up = at_int(s.r.body, "upload");
    snprintf(path, sizeof path, "/v1/cards/items/%lld/uploads/%lld/chunks/0", (long long)id,
             (long long)up);
    ASSERT_TRUE(at_request_raw(s.srv, "PUT", path, s.token, "application/octet-stream", "abc", 3,
                               &s.r));
    EXPECT_EQ(s.r.status, 200);
    snprintf(path, sizeof path, "items/%lld/uploads/%lld/complete", (long long)id, (long long)up);
    g_hook_alloc = 0;
    g_hook_takes_ns = 60ull * 1000000ull;
    g_in_hook = false;
    EXPECT_EQ(req(&s, "POST", path, "{}"), 503);
    EXPECT_STREQ(code_of(&s, code), "hook_timeout");
    snprintf(path, sizeof path, "items/%lld/versions", (long long)id);
    EXPECT_EQ(req(&s, "GET", path, NULL), 200);
    EXPECT_TRUE(strstr(s.r.body, "\"version\":") == NULL);
    g_in_hook = false;
    g_hook_takes_ns = 0;
    snprintf(path, sizeof path, "items/%lld/uploads/%lld/complete", (long long)id, (long long)up);
    EXPECT_EQ(req(&s, "POST", path, "{}"), 201);
    g_in_hook = false;
    stack_close(&s);
    de_error_clear();
}

/* DBE-R25.AC3: with no publish hook, the tenant's publish_default decides. */
TEST(backend_content_meta, publish_default_applies) {
    stack s;
    ASSERT_EQ(stack_open(&s, NULL, 0, false), DE_OK);
    ASSERT_EQ(apply(&s, NULL), DE_OK);
    sign_in(&s, "alice");
    char state[32], code[64];
    /* The built-in default is allow. */
    const i64 a = make_public(&s, "cards.deck", "Allowed", NULL);
    EXPECT_STREQ(at_str(s.r.body, "state", state, sizeof state), "public");
    (void)a;
    ASSERT_EQ(apply(&s, "{\"publish_default\":\"review\"}"), DE_OK);
    EXPECT_EQ(req(&s, "POST", "items", "{\"type\":\"cards.deck\",\"title\":\"R\"}"), 201);
    i64 id = at_int(s.r.body, "id");
    char path[96];
    snprintf(path, sizeof path, "items/%lld/versions", (long long)id);
    EXPECT_EQ(req(&s, "POST", path, "{\"data\":\"YWFh\"}"), 201);
    snprintf(path, sizeof path, "items/%lld/publish", (long long)id);
    EXPECT_EQ(req(&s, "POST", path, "{\"state\":\"public\"}"), 202);
    EXPECT_STREQ(at_str(s.r.body, "state", state, sizeof state), "pending_review");
    ASSERT_EQ(apply(&s, "{\"publish_default\":\"deny\"}"), DE_OK);
    EXPECT_EQ(req(&s, "POST", "items", "{\"type\":\"cards.deck\",\"title\":\"D\"}"), 201);
    id = at_int(s.r.body, "id");
    snprintf(path, sizeof path, "items/%lld/versions", (long long)id);
    EXPECT_EQ(req(&s, "POST", path, "{\"data\":\"YWFh\"}"), 201);
    snprintf(path, sizeof path, "items/%lld/publish", (long long)id);
    EXPECT_EQ(req(&s, "POST", path, "{\"state\":\"public\"}"), 422);
    EXPECT_STREQ(code_of(&s, code), "publish_denied");
    /* A type with a publish hook ignores the default. */
    g_in_hook = false;
    g_hook_takes_ns = 0;
    make_public(&s, "cards.level", "Hooked", NULL);
    EXPECT_STREQ(at_str(s.r.body, "state", state, sizeof state), "public");
    g_in_hook = false;
    stack_close(&s);
    de_error_clear();
}

/* The "hooks" section is checked like every other config section. */
TEST(backend_content_meta, hooks_config_checked) {
    stack s;
    ASSERT_EQ(stack_open(&s, NULL, 0, false), DE_OK);
    EXPECT_NE(apply(&s, "{\"timeout_ms\":0}"), DE_OK);
    de_error_clear();
    EXPECT_NE(apply(&s, "{\"timeout_ms\":60001}"), DE_OK);
    de_error_clear();
    EXPECT_NE(apply(&s, "{\"memory_bytes\":1024}"), DE_OK);
    de_error_clear();
    EXPECT_NE(apply(&s, "{\"publish_default\":\"maybe\"}"), DE_OK);
    de_error_clear();
    EXPECT_NE(apply(&s, "{\"sandbox\":true}"), DE_OK);
    de_error_clear();
    EXPECT_NE(apply(&s, "[]"), DE_OK);
    de_error_clear();
    EXPECT_EQ(apply(&s, "{\"timeout_ms\":200,\"memory_bytes\":1048576,\"publish_default\":"
                        "\"review\",\"module\":\"cards_hooks\",\"session_plugin\":\"cards\"}"),
              DE_OK);
    stack_close(&s);
}

/* DBE-R22.AC3 (server side): a retried POST with the same Idempotency-Key creates one item and
 * replays the first answer; the key on another route or with another body is 409 (DBE-R28.AC2). */
TEST(backend_content_meta, idempotent_post_creates_one) {
    stack s;
    ASSERT_EQ(stack_open(&s, NULL, 0, false), DE_OK);
    ASSERT_EQ(apply(&s, NULL), DE_OK);
    sign_in(&s, "alice");
    static const char body[] = "{\"type\":\"cards.deck\",\"title\":\"Once\"}";
    char raw[2048];
    snprintf(raw, sizeof raw,
             "POST /v1/cards/items HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer %s\r\n"
             "Content-Type: application/json\r\nIdempotency-Key: k-0001\r\n"
             "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
             s.token, sizeof body - 1, body);
    bt_resp first, again;
    ASSERT_TRUE(bt_roundtrip(s.srv, raw, &first));
    EXPECT_EQ(first.status, 201);
    ASSERT_TRUE(bt_roundtrip(s.srv, raw, &again));
    EXPECT_EQ(again.status, 201);
    EXPECT_EQ(at_int(again.body, "id"), at_int(first.body, "id"));
    char hv[16];
    EXPECT_TRUE(bt_header(&again, "Idempotent-Replayed", hv, sizeof hv) != NULL);
    EXPECT_EQ(req(&s, "GET", "items/mine", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"Once\""), 1u);
    /* The same key on another route. */
    snprintf(raw, sizeof raw,
             "POST /v1/cards/items/%lld/versions HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer "
             "%s\r\nContent-Type: application/json\r\nIdempotency-Key: k-0001\r\n"
             "Content-Length: 15\r\nConnection: close\r\n\r\n{\"data\":\"YWFh\"}",
             (long long)at_int(first.body, "id"), s.token);
    ASSERT_TRUE(bt_roundtrip(s.srv, raw, &again));
    EXPECT_EQ(again.status, 409);
    char code[64];
    EXPECT_STREQ(at_str(again.body, "code", code, sizeof code), "idempotency_key_reused");
    /* DBE-R28.AC2: the same key and route with another body is 409 and creates nothing. */
    static const char other[] = "{\"type\":\"cards.deck\",\"title\":\"Twice\"}";
    snprintf(raw, sizeof raw,
             "POST /v1/cards/items HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer %s\r\n"
             "Content-Type: application/json\r\nIdempotency-Key: k-0001\r\n"
             "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
             s.token, sizeof other - 1, other);
    ASSERT_TRUE(bt_roundtrip(s.srv, raw, &again));
    EXPECT_EQ(again.status, 409);
    EXPECT_STREQ(at_str(again.body, "code", code, sizeof code), "idempotency_key_mismatch");
    EXPECT_EQ(req(&s, "GET", "items/mine", NULL), 200);
    EXPECT_EQ(count_of(s.r.body, "\"Twice\""), 0u);
    /* A bad key. */
    snprintf(raw, sizeof raw,
             "POST /v1/cards/items HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer %s\r\n"
             "Content-Type: application/json\r\nIdempotency-Key: has space\r\n"
             "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
             s.token, sizeof body - 1, body);
    ASSERT_TRUE(bt_roundtrip(s.srv, raw, &again));
    EXPECT_EQ(again.status, 400);
    EXPECT_STREQ(at_str(again.body, "code", code, sizeof code), "invalid_idempotency_key");
    EXPECT_EQ(de_backend_server_audit_routes(s.srv, NULL, NULL), 0u);
    stack_close(&s);
}
