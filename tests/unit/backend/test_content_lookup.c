/* Item lookups and the item's title and description in content hooks (DENG-1249, DENG-1250,
 * from Playfoil PFL-31). The validator of "pf.game" reads its refs from the version's bytes
 * ("type id version" entries split by ','), looks each one up with de_backend_content_lookup()
 * and answers DENY with one reason per answer, so the test reads the answers from the 422 body
 * whether the hook ran in-process or in a forked worker.
 *
 * lookup_answers_by_owner_and_state  owned, public, someone else's private, taken down, unknown
 *                                    id, other type, unlisted version; two runs per call
 * lookup_never_crosses_tenants       another tenant's public item is NOT_FOUND
 * pending_version_lookup_is_owner_only  a pending version: the owner only (DENG-1261)
 * publish_hook_sees_lookups_and_text the publish hook gets the snapshot, title and description
 * lookup_limits                      past DE_BACKEND_CONTENT_LOOKUP_MAX refs: UNAVAILABLE
 * lookup_in_forked_worker            the same answers from a sandboxed worker (POSIX)
 * lookup_without_snapshot            a ctx the server did not make answers UNAVAILABLE */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <monocypher.h>

#include "auth_test_support.h"
#include "backend/backend_internal.h"
#include "de_test.h"

#define LK_T0 1700000100

static i64 lk_clock(void *user) {
    (void)user;
    return LK_T0;
}

static de_result lk_no_fetch(const char *url, char *body, size_t cap, size_t *len, u16 *status,
                             void *user) {
    (void)url, (void)body, (void)cap, (void)len, (void)status, (void)user;
    return DE_ERR_UNSUPPORTED;
}

static const u8 k_lk_secret[32] = {7, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9, 7, 9, 3,
                                   2, 3, 8, 4, 6, 2, 6, 4, 3, 3, 8, 3, 2, 7, 9, 5};

/* ---------- the hooks ---------- */

static char g_lk_want[256];      /* LK_HAS scratch */
static u32 g_lk_runs;            /* validator runs (in-process only) */
static bool g_lk_validate_allow; /* the validator allows; the publish hook reports instead */

static void lk_report_text(const de_backend_content_ctx *x, de_backend_hook_reasons *r) {
    char line[256];
    snprintf(line, sizeof line, "title=%.*s description=%.*s", (int)x->title.len, x->title.ptr,
             (int)x->description.len, x->description.ptr);
    de_backend_hook_reason(r, line);
}

/* Looks up every ref in the version's bytes; one reason per answer (or one summary line for
 * "many:N", which asks for N distinct unknown ids). */
static void lk_report_refs(const de_backend_content_ctx *x, de_backend_hook_reasons *r) {
    char text[1024];
    const size_t n = x->data.len < sizeof text - 1 ? x->data.len : sizeof text - 1;
    memcpy(text, x->data.ptr, n);
    text[n] = '\0';
    if (strncmp(text, "many:", 5) == 0) {
        const int count = atoi(text + 5);
        u32 tally[4] = {0, 0, 0, 0};
        for (int i = 0; i < count; ++i) {
            de_backend_item_info info;
            const de_backend_item_found f =
                de_backend_content_lookup(x, "pf.deck", 900000 + i, 0, &info);
            tally[(u32)f & 3u]++;
        }
        char line[160];
        snprintf(line, sizeof line, "not_found=%u found=%u pending=%u unavailable=%u", tally[0],
                 tally[1], tally[2], tally[3]);
        de_backend_hook_reason(r, line);
        return;
    }
    for (char *ref = text, *next; ref; ref = next) {
        next = strchr(ref, ',');
        if (next)
            *next++ = '\0';
        /* "type id version" */
        char *space = strchr(ref, ' ');
        if (!space || (size_t)(space - ref) >= 40)
            continue;
        char type[40];
        memcpy(type, ref, (size_t)(space - ref));
        type[space - ref] = '\0';
        char *end = NULL;
        const long long id = strtoll(space + 1, &end, 10);
        const long long version = strtoll(end, NULL, 10);
        de_backend_item_info info;
        const de_backend_item_found f = de_backend_content_lookup(x, type, id, version, &info);
        char line[200];
        snprintf(line, sizeof line,
                 "%s %lld %lld: found=%d state=%s owned=%d owner=%lld listed=%lld ok=%d exists=%d", type, id,
                 version, (int)f, de_backend_listing_name(info.state), info.owned ? 1 : 0,
                 (long long)info.owner, (long long)info.listed_version, info.version_ok ? 1 : 0,
                 info.version_exists ? 1 : 0);
        de_backend_hook_reason(r, line);
    }
}

static de_backend_hook_result lk_validate(const de_backend_content_ctx *x,
                                          de_backend_hook_reasons *r, void *user) {
    (void)user;
    ++g_lk_runs;
    if (g_lk_validate_allow) {
        lk_report_refs(x, r); /* the lookups still run: the snapshot then reaches publish */
        return DE_BACKEND_HOOK_ALLOW;
    }
    lk_report_refs(x, r);
    lk_report_text(x, r);
    return DE_BACKEND_HOOK_DENY;
}

static de_backend_hook_result lk_publish(const de_backend_content_ctx *x,
                                         de_backend_hook_reasons *r, void *user) {
    (void)user;
    lk_report_refs(x, r);
    lk_report_text(x, r);
    return DE_BACKEND_HOOK_DENY;
}

/* ---------- the environment ---------- */

typedef struct lk_device {
    u8 sk[64];
    u8 pk[32];
} lk_device;

typedef struct lk_env {
    de_backend_server *srv;
    de_backend_auth *auth;
    de_backend_ratelimit *rl;
    de_backend_tenancy *tc;
    de_backend_content *ct;
    bt_resp r;
    char owner[512], player[512], mod[512], beta_player[512];
    i64 owner_acc, player_acc, mod_acc;
} lk_env;

static int lk_sign_in(lk_env *e, const char *tenant, u8 seed_byte, char access[512], i64 *account) {
    lk_device d;
    u8 seed[32];
    memset(seed, seed_byte, sizeof seed);
    crypto_eddsa_key_pair(d.sk, d.pk, seed);
    char path[96], ch[64];
    snprintf(path, sizeof path, "/v1/%s/auth/device/challenge", tenant);
    ASSERT_TRUE(at_request(e->srv, "POST", path, NULL, "{}", &e->r));
    if (e->r.status != 200)
        return e->r.status;
    at_str(e->r.body, "challenge", ch, sizeof ch);
    char msg[128];
    snprintf(msg, sizeof msg, "%s%s", DE_BACKEND_DEVICE_SIGN_PREFIX, ch);
    u8 sig[64];
    crypto_eddsa_sign(sig, d.sk, (const u8 *)msg, strlen(msg));
    char pk64[64], sig64[96], body[512];
    de__b64url_encode(d.pk, 32, pk64);
    de__b64url_encode(sig, 64, sig64);
    snprintf(body, sizeof body, "{\"public_key\":\"%s\",\"challenge\":\"%s\",\"signature\":\"%s\"}",
             pk64, ch, sig64);
    snprintf(path, sizeof path, "/v1/%s/auth/device", tenant);
    ASSERT_TRUE(at_request(e->srv, "POST", path, NULL, body, &e->r));
    if (access)
        at_str(e->r.body, "access_token", access, 512);
    if (account)
        *account = at_int(e->r.body, "account_id");
    return e->r.status;
}

static de_result lk_apply(lk_env *e, const char *id) {
    char cfg[256];
    snprintf(cfg, sizeof cfg, "{\"id\":\"%s\",\"version\":1,\"auth\":{\"providers\":[\"device\"]}}",
             id);
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    const de_result r = de_backend_tenancy_apply(e->tc, de_str_from_cstr(cfg), false, jw);
    de_backend_jw_destroy(jw);
    de_error_clear();
    return r;
}

static void lk_open(lk_env *e, de_backend_hook_isolation iso) {
    memset(e, 0, sizeof *e);
    g_lk_runs = 0;
    g_lk_validate_allow = false;
    de_backend_server_desc d = {0};
    ASSERT_EQ(de_backend_server_create(&d, &e->srv), DE_OK);
    de_backend_ratelimit_desc rd = {0};
    for (u32 c = 0; c < DE_BACKEND_CLASS_COUNT_; ++c)
        for (u32 s = 0; s < DE_BACKEND_RATE_SCOPE_COUNT_; ++s) {
            rd.defaults.rules[c][s].per_minute = 100000;
            rd.defaults.rules[c][s].burst = 100000;
        }
    ASSERT_EQ(de_backend_ratelimit_create(e->srv, &rd, &e->rl), DE_OK);
    const de_backend_signing_key key = {"k1", k_lk_secret, sizeof k_lk_secret};
    de_backend_auth_desc ad = {0};
    ad.keys = &key;
    ad.key_count = 1;
    ad.clock = lk_clock;
    ad.fetch = lk_no_fetch;
    ASSERT_EQ(de_backend_auth_create(e->srv, &ad, &e->auth), DE_OK);
    de_backend_tenancy_desc td = {0};
    td.auth = e->auth;
    td.ratelimit = e->rl;
    td.clock = lk_clock;
    ASSERT_EQ(de_backend_tenancy_create(e->srv, &td, &e->tc), DE_OK);
    de_backend_content_desc cd = {0};
    cd.auth = e->auth;
    cd.tenancy = e->tc;
    cd.clock = lk_clock;
    cd.hook_isolation = iso;
    ASSERT_EQ(de_backend_content_create(e->srv, &cd, &e->ct), DE_OK);
    de_backend_content_type_desc game = {0};
    game.id = "pf.game";
    game.validate = lk_validate;
    game.publish = lk_publish;
    ASSERT_EQ(de_backend_content_register_type(e->ct, &game), DE_OK);
    de_backend_content_type_desc deck = {0};
    deck.id = "pf.deck"; /* every tenant */
    ASSERT_EQ(de_backend_content_register_type(e->ct, &deck), DE_OK);
    de_backend_content_type_desc art = {0};
    art.id = "pf.art";
    ASSERT_EQ(de_backend_content_register_type(e->ct, &art), DE_OK);
    ASSERT_EQ(de_backend_tenancy_load(e->tc), DE_OK);
    ASSERT_EQ(de_backend_server_listen(e->srv), DE_OK);
    ASSERT_EQ(lk_apply(e, "alpha"), DE_OK);
    ASSERT_EQ(lk_apply(e, "beta"), DE_OK);
    ASSERT_EQ(lk_sign_in(e, "alpha", 11, e->owner, &e->owner_acc), 200);
    ASSERT_EQ(lk_sign_in(e, "alpha", 22, e->player, &e->player_acc), 200);
    ASSERT_EQ(lk_sign_in(e, "alpha", 33, e->mod, &e->mod_acc), 200);
    ASSERT_EQ(lk_sign_in(e, "beta", 22, e->beta_player, NULL), 200);
    ASSERT_EQ(de_backend_tenancy_grant_role(e->tc, "alpha", e->mod_acc, DE_BACKEND_ROLE_MODERATOR),
              DE_OK);
}

static void lk_close(lk_env *e) {
    de_backend_content_destroy(e->ct);
    de_backend_tenancy_destroy(e->tc);
    de_backend_auth_destroy(e->auth);
    de_backend_ratelimit_destroy(e->rl);
    de_backend_server_destroy(e->srv);
}

static int lk_req(lk_env *e, const char *tenant, const char *method, const char *path,
                  const char *token, const char *json) {
    char full[256];
    snprintf(full, sizeof full, "/v1/%s/%s", tenant, path);
    ASSERT_TRUE(at_request(e->srv, method, full, token, json, &e->r));
    return e->r.status;
}

/* A new item of `type` with `versions` versions ("YWFh" each), published to `state` (NULL:
 * left private). */
static i64 lk_item(lk_env *e, const char *tenant, const char *token, const char *type, u32 versions,
                   const char *state) {
    char body[256], path[96];
    snprintf(body, sizeof body, "{\"type\":\"%s\",\"title\":\"Deck\"}", type);
    ASSERT_EQ(lk_req(e, tenant, "POST", "items", token, body), 201);
    const i64 id = at_int(e->r.body, "id");
    snprintf(path, sizeof path, "items/%lld/versions", (long long)id);
    for (u32 i = 0; i < versions; ++i)
        ASSERT_EQ(lk_req(e, tenant, "POST", path, token, "{\"data\":\"YWFh\"}"), 201);
    if (state) {
        snprintf(path, sizeof path, "items/%lld/publish", (long long)id);
        snprintf(body, sizeof body, "{\"state\":\"%s\"}", state);
        ASSERT_EQ(lk_req(e, tenant, "POST", path, token, body), 200);
    }
    return id;
}

/* POSTs a version of game `game` whose bytes are `refs`; returns the status. */
static int lk_post_refs(lk_env *e, i64 game, const char *refs) {
    char b64[1600], body[1700], path[96];
    de__b64url_encode(refs, strlen(refs), b64);
    snprintf(body, sizeof body, "{\"data\":\"%s\"}", b64);
    snprintf(path, sizeof path, "items/%lld/versions", (long long)game);
    return lk_req(e, "alpha", "POST", path, e->owner, body);
}

static bool lk_has(const lk_env *e, const char *want) {
    const bool found = strstr(e->r.body, want) != NULL;
    if (!found)
        fprintf(stderr, "missing \"%s\" in %s\n", want, e->r.body);
    return found;
}

/* True when the last response holds the line made from the format and arguments. */
#define LK_HAS(e, ...) (snprintf(g_lk_want, sizeof g_lk_want, __VA_ARGS__), lk_has((e), g_lk_want))

static i64 lk_game(lk_env *e) {
    ASSERT_EQ(lk_req(e, "alpha", "POST", "items", e->owner,
                     "{\"type\":\"pf.game\",\"title\":\"Galaxy\","
                     "\"description\":\"Space duel for two\"}"),
              201);
    return at_int(e->r.body, "id");
}

/* Builds the alpha items of lookup_answers_by_owner_and_state and checks every answer. */
static void lk_check_answers(lk_env *e, bool count_runs) {
    const i64 own = lk_item(e, "alpha", e->owner, "pf.deck", 1, NULL);      /* draft */
    const i64 pub = lk_item(e, "alpha", e->player, "pf.deck", 2, "public"); /* listed 2 */
    const i64 hidden = lk_item(e, "alpha", e->player, "pf.deck", 1, "private");
    const i64 shared = lk_item(e, "alpha", e->player, "pf.deck", 1, "link_shared"); /* unlisted */
    const i64 down = lk_item(e, "alpha", e->player, "pf.deck", 1, "public");
    const i64 art = lk_item(e, "alpha", e->owner, "pf.art", 1, "public");
    char path[96];
    snprintf(path, sizeof path, "moderation/items/%lld/takedown", (long long)down);
    ASSERT_EQ(lk_req(e, "alpha", "POST", path, e->mod, "{\"reason\":\"stolen art\"}"), 200);
    const i64 game = lk_game(e);
    char refs[512];
    snprintf(refs, sizeof refs,
             "pf.deck %lld 1,pf.deck %lld 7,pf.deck %lld 2,pf.deck %lld 1,pf.deck %lld 0,"
             "pf.deck %lld 0,pf.deck %lld 1,pf.deck 999999 1,pf.deck %lld 1",
             (long long)own, (long long)own, (long long)pub, (long long)pub, (long long)hidden,
             (long long)shared, (long long)down, (long long)art);
    g_lk_runs = 0;
    ASSERT_EQ(lk_post_refs(e, game, refs), 422);
    if (count_runs)
        EXPECT_EQ(g_lk_runs, 2u); /* once noting the refs, once with the answers */
    const long long o = (long long)e->owner_acc, p = (long long)e->player_acc;
    /* Owned: the owner, and whether the version is stored. */
    EXPECT_TRUE(LK_HAS(e, "pf.deck %lld 1: found=1 state=draft owned=1 owner=%lld listed=0 ok=1",
                       (long long)own, o));
    EXPECT_TRUE(LK_HAS(e, "pf.deck %lld 7: found=1 state=draft owned=1 owner=%lld listed=0 ok=0",
                       (long long)own, o));
    /* Someone else's public item: only the listed version can be used. */
    EXPECT_TRUE(LK_HAS(e, "pf.deck %lld 2: found=1 state=public owned=0 owner=%lld listed=2 ok=1",
                       (long long)pub, p));
    EXPECT_TRUE(LK_HAS(e, "pf.deck %lld 1: found=1 state=public owned=0 owner=%lld listed=2 ok=0",
                       (long long)pub, p));
    /* Someone else's private, link-shared and taken-down items: the state, nothing more. */
    EXPECT_TRUE(LK_HAS(e, "pf.deck %lld 0: found=1 state=private owned=0 owner=0 listed=0 ok=0",
                       (long long)hidden));
    EXPECT_TRUE(LK_HAS(e, "pf.deck %lld 0: found=1 state=link_shared owned=0 owner=0 listed=0 ok=0",
                       (long long)shared));
    EXPECT_TRUE(LK_HAS(e, "pf.deck %lld 1: found=1 state=taken_down owned=0 owner=0 listed=0 ok=0",
                       (long long)down));
    /* An unknown id, and an item of another type, are not found. */
    EXPECT_TRUE(lk_has(e, "pf.deck 999999 1: found=0 state=draft owned=0 owner=0 listed=0 ok=0"));
    EXPECT_TRUE(LK_HAS(e, "pf.deck %lld 1: found=0 state=draft owned=0 owner=0 listed=0 ok=0",
                       (long long)art));
    /* DENG-1250: the item's title and description. */
    EXPECT_TRUE(lk_has(e, "title=Galaxy description=Space duel for two"));
}

/* ---------- tests ---------- */

TEST(backend_content_lookup, lookup_answers_by_owner_and_state) {
    lk_env e;
    lk_open(&e, DE_BACKEND_HOOK_ISOLATION_IN_PROCESS);
    lk_check_answers(&e, true);
    /* A hook with no lookups runs once. */
    const i64 game = lk_game(&e);
    g_lk_runs = 0;
    EXPECT_EQ(lk_post_refs(&e, game, "none"), 422);
    EXPECT_EQ(g_lk_runs, 1u);
    lk_close(&e);
}

/* DENG-1261: while a new version of a public item waits for review, other players' lookups see
 * only the listed version; the owner's lookup of the pending version works. */
TEST(backend_content_lookup, pending_version_lookup_is_owner_only) {
    lk_env e;
    lk_open(&e, DE_BACKEND_HOOK_ISOLATION_IN_PROCESS);
    const i64 mine = lk_item(&e, "alpha", e.owner, "pf.deck", 1, "public");
    const i64 other = lk_item(&e, "alpha", e.player, "pf.deck", 1, "public");
    de_backend_jw *jw = NULL;
    ASSERT_EQ(de_backend_jw_create(NULL, &jw), DE_OK);
    ASSERT_EQ(de_backend_tenancy_apply(
                  e.tc,
                  DE_STR("{\"id\":\"alpha\",\"version\":1,\"auth\":{\"providers\":[\"device\"]},"
                         "\"content\":{\"types\":{\"pf.deck\":{\"review\":[\"public\"]}}}}"),
                  false, jw),
              DE_OK);
    de_backend_jw_destroy(jw);
    char path[96];
    const struct {
        i64 id;
        const char *token;
    } items[] = {{mine, e.owner}, {other, e.player}};
    for (u32 i = 0; i < 2; ++i) {
        snprintf(path, sizeof path, "items/%lld/versions", (long long)items[i].id);
        ASSERT_EQ(lk_req(&e, "alpha", "POST", path, items[i].token, "{\"data\":\"YmJi\"}"), 201);
        snprintf(path, sizeof path, "items/%lld/publish", (long long)items[i].id);
        ASSERT_EQ(lk_req(&e, "alpha", "POST", path, items[i].token, "{\"state\":\"public\"}"), 202);
        EXPECT_EQ(at_int(e.r.body, "pending_version"), 2);
    }
    const i64 game = lk_game(&e);
    char refs[256];
    snprintf(refs, sizeof refs, "pf.deck %lld 2,pf.deck %lld 2,pf.deck %lld 1", (long long)mine,
             (long long)other, (long long)other);
    ASSERT_EQ(lk_post_refs(&e, game, refs), 422);
    const long long o = (long long)e.owner_acc, p = (long long)e.player_acc;
    EXPECT_TRUE(LK_HAS(&e, "pf.deck %lld 2: found=1 state=public owned=1 owner=%lld listed=1 ok=1",
                       (long long)mine, o));
    EXPECT_TRUE(LK_HAS(&e, "pf.deck %lld 2: found=1 state=public owned=0 owner=%lld listed=1 ok=0",
                       (long long)other, p));
    EXPECT_TRUE(LK_HAS(&e, "pf.deck %lld 1: found=1 state=public owned=0 owner=%lld listed=1 ok=1",
                       (long long)other, p));
    lk_close(&e);
}

/* DENG-1258: for someone else's link-shared item a lookup reports whether the version exists,
 * and nothing else about the versions; a private item stays "exists, state only". */
TEST(backend_content_lookup, link_shared_lookup_reports_version_existence) {
    lk_env e;
    lk_open(&e, DE_BACKEND_HOOK_ISOLATION_IN_PROCESS);
    const i64 shared = lk_item(&e, "alpha", e.player, "pf.deck", 2, "link_shared");
    const i64 hidden = lk_item(&e, "alpha", e.player, "pf.deck", 2, "private");
    const i64 game = lk_game(&e);
    char refs[256];
    snprintf(refs, sizeof refs, "pf.deck %lld 2,pf.deck %lld 9,pf.deck %lld 0,pf.deck %lld 2",
             (long long)shared, (long long)shared, (long long)shared, (long long)hidden);
    ASSERT_EQ(lk_post_refs(&e, game, refs), 422);
    /* Existing version: exists, but not usable and no owner or listed version. */
    EXPECT_TRUE(LK_HAS(&e,
                       "pf.deck %lld 2: found=1 state=link_shared owned=0 owner=0 listed=0 ok=0"
                       " exists=1",
                       (long long)shared));
    EXPECT_TRUE(LK_HAS(&e,
                       "pf.deck %lld 9: found=1 state=link_shared owned=0 owner=0 listed=0 ok=0"
                       " exists=0",
                       (long long)shared));
    EXPECT_TRUE(LK_HAS(&e,
                       "pf.deck %lld 0: found=1 state=link_shared owned=0 owner=0 listed=0 ok=0"
                       " exists=1",
                       (long long)shared));
    /* Private item of another player: state only, existence of a version is not shown. */
    EXPECT_TRUE(LK_HAS(&e,
                       "pf.deck %lld 2: found=1 state=private owned=0 owner=0 listed=0 ok=0"
                       " exists=0",
                       (long long)hidden));
    lk_close(&e);
}

TEST(backend_content_lookup, lookup_never_crosses_tenants) {
    lk_env e;
    lk_open(&e, DE_BACKEND_HOOK_ISOLATION_IN_PROCESS);
    /* Public in beta, of a type alpha has too: still not found from alpha. */
    const i64 beta_pub = lk_item(&e, "beta", e.beta_player, "pf.deck", 1, "public");
    const i64 alpha_pub = lk_item(&e, "alpha", e.player, "pf.deck", 1, "public");
    const i64 game = lk_game(&e);
    char refs[128];
    snprintf(refs, sizeof refs, "pf.deck %lld 1,pf.deck %lld 1", (long long)beta_pub,
             (long long)alpha_pub);
    ASSERT_EQ(lk_post_refs(&e, game, refs), 422);
    EXPECT_TRUE(LK_HAS(&e, "pf.deck %lld 1: found=0 state=draft owned=0 owner=0 listed=0 ok=0",
                       (long long)beta_pub));
    EXPECT_TRUE(LK_HAS(&e, "pf.deck %lld 1: found=1 state=public owned=0 owner=%lld listed=1 ok=1",
                       (long long)alpha_pub, (long long)e.player_acc));
    lk_close(&e);
}

TEST(backend_content_lookup, publish_hook_sees_lookups_and_text) {
    lk_env e;
    lk_open(&e, DE_BACKEND_HOOK_ISOLATION_IN_PROCESS);
    const i64 pub = lk_item(&e, "alpha", e.player, "pf.deck", 1, "public");
    const i64 game = lk_game(&e);
    char refs[64];
    snprintf(refs, sizeof refs, "pf.deck %lld 1", (long long)pub);
    g_lk_validate_allow = true;
    ASSERT_EQ(lk_post_refs(&e, game, refs), 201);
    char path[96];
    snprintf(path, sizeof path, "items/%lld/publish", (long long)game);
    ASSERT_EQ(lk_req(&e, "alpha", "POST", path, e.owner, "{\"state\":\"public\"}"), 422);
    char code[64];
    EXPECT_STREQ(at_str(e.r.body, "code", code, sizeof code), "publish_denied");
    EXPECT_TRUE(LK_HAS(&e, "pf.deck %lld 1: found=1 state=public owned=0 owner=%lld listed=1 ok=1",
                       (long long)pub, (long long)e.player_acc));
    EXPECT_TRUE(lk_has(&e, "title=Galaxy description=Space duel for two"));
    lk_close(&e);
}

TEST(backend_content_lookup, lookup_limits) {
    lk_env e;
    lk_open(&e, DE_BACKEND_HOOK_ISOLATION_IN_PROCESS);
    const i64 game = lk_game(&e);
    /* 70 distinct refs: 64 are answered (none exist), the 6 past the limit are UNAVAILABLE. */
    g_lk_runs = 0;
    ASSERT_EQ(lk_post_refs(&e, game, "many:70"), 422);
    EXPECT_TRUE(lk_has(&e, "not_found=64 found=0 pending=0 unavailable=6"));
    EXPECT_EQ(g_lk_runs, 2u);
    lk_close(&e);
}

TEST(backend_content_lookup, lookup_in_forked_worker) {
    if (!de__hook_worker_available())
        SKIP("no hook workers on this platform");
    lk_env e;
    lk_open(&e, DE_BACKEND_HOOK_ISOLATION_PROCESS);
    lk_check_answers(&e, false); /* the runs happen in workers: not counted here */
    lk_close(&e);
}

TEST(backend_content_lookup, lookup_without_snapshot) {
    de_backend_content_ctx x;
    memset(&x, 0, sizeof x);
    de_backend_item_info info;
    EXPECT_EQ(de_backend_content_lookup(&x, "pf.deck", 1, 0, &info), DE_BACKEND_ITEM_UNAVAILABLE);
    EXPECT_EQ(info.found, DE_BACKEND_ITEM_UNAVAILABLE);
    EXPECT_FALSE(info.owned);
    EXPECT_EQ(de_backend_content_lookup(NULL, "pf.deck", 1, 0, NULL), DE_BACKEND_ITEM_UNAVAILABLE);
}
