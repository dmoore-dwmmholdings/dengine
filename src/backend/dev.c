/*
 * dev.c: dev mode, the whole backend in one local process (DENG-954, Disegno DBE-R26).
 *
 * de_backend_dev_create wires the server, rate limits, auth with the "dev" sign-in provider,
 * tenancy and content, then applies the game's tenant config with environment "dev". It binds
 * loopback only, whatever the caller asks (DBE-R26.AC2). The "dev" provider exists only here: the
 * auth module registers POST auth/dev only with allow_dev_provider, and tenancy refuses the
 * provider in a config whose environment is not "dev" (DBE-R26.AC3).
 */
#include "backend_internal.h"

#include <stdio.h>
#include <string.h>

struct de_backend_dev {
    const de_allocator *alloc;
    u32 tag;
    de_backend_server *srv;
    de_backend_ratelimit *rl;
    de_backend_auth *auth;
    de_backend_tenancy *tc;
    de_backend_content *content;
    de_backend_lobbies *lobbies;
    de_backend_saves *saves;
};

void de_backend_dev_destroy(de_backend_dev *d) {
    if (!d)
        return;
    de_backend_saves_destroy(d->saves);
    de_backend_lobbies_destroy(d->lobbies);
    de_backend_content_destroy(d->content);
    de_backend_tenancy_destroy(d->tc);
    de_backend_auth_destroy(d->auth);
    de_backend_ratelimit_destroy(d->rl);
    de_backend_server_destroy(d->srv);
    DE_FREE(d->alloc, d, sizeof *d);
}

de_backend_server *de_backend_dev_server(de_backend_dev *d) { return d ? d->srv : NULL; }
de_backend_content *de_backend_dev_content(de_backend_dev *d) { return d ? d->content : NULL; }
de_backend_tenancy *de_backend_dev_tenancy(de_backend_dev *d) { return d ? d->tc : NULL; }
de_backend_auth *de_backend_dev_auth(de_backend_dev *d) { return d ? d->auth : NULL; }
de_backend_lobbies *de_backend_dev_lobbies(de_backend_dev *d) { return d ? d->lobbies : NULL; }
de_backend_ratelimit *de_backend_dev_ratelimit(de_backend_dev *d) { return d ? d->rl : NULL; }

/* Applies the game's tenant config, forced to environment "dev" and given the dev provider. */
static de_result apply_config(de_backend_dev *d, const de_backend_game_config *game) {
    de_backend_game_config cfg = *game;
    cfg.dev = true;
    cfg.providers |= DE_BACKEND_AUTH_DEV;
    de_backend_jw *jw = NULL, *errs = NULL;
    DE_TRY(de_backend_jw_create(d->alloc, &jw));
    de_result r = de_backend_jw_create(d->alloc, &errs);
    de_str text = {NULL, 0};
    if (r == DE_OK)
        r = de_backend_game_config_write_tenant(&cfg, jw);
    if (r == DE_OK)
        r = de_backend_jw_text(jw, &text);
    if (r == DE_OK)
        r = de_backend_tenancy_apply(d->tc, text, false, errs);
    if (r != DE_OK) {
        de_str e = {NULL, 0};
        if (de_backend_jw_text(errs, &e) != DE_OK)
            e = DE_STR("[]");
        r = DE_FAIL(r, "de_backend_dev_create: the tenant config is invalid: %.*s",
                    (int)(e.len > 400 ? 400 : e.len), e.ptr);
    }
    de_backend_jw_destroy(errs);
    de_backend_jw_destroy(jw);
    return r;
}

de_result de_backend_dev_create(const de_backend_dev_desc *desc, de_backend_dev **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_dev_create: NULL out");
    *out = NULL;
    if (!desc || !desc->game || (desc->type_count && !desc->types))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_dev_create: a game config is required");
    const char *addr = desc->bind_address ? desc->bind_address : "127.0.0.1";
    if (strcmp(addr, "localhost") == 0)
        addr = "127.0.0.1";
    bool loopback = false;
    if (de__bs_check_address(addr, &loopback) != DE_OK || !loopback) {
        de_error_clear();
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_dev_create: dev mode binds localhost only, not '%s'", addr);
    }
    const de_allocator *alloc = desc->allocator ? desc->allocator : de_heap_allocator();
    const u32 tag = de__backend_tag();
    de_backend_dev *d = DE_NEW(alloc, de_backend_dev, tag);
    if (!d)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_dev_create: no memory");
    memset(d, 0, sizeof *d);
    d->alloc = alloc;
    d->tag = tag;

    de_backend_server_desc sd = {0};
    sd.allocator = alloc;
    sd.db_path = desc->db_path;
    sd.bind_address = addr;
    sd.port = desc->port ? desc->port : desc->game->dev_port;
    sd.allow_non_loopback = false;
    sd.limits.max_json_depth = desc->game->server_json.max_depth;
    sd.limits.max_json_string_bytes = desc->game->server_json.max_string_bytes;
    sd.limits.max_json_array_len = desc->game->server_json.max_array_len;
    sd.limits.max_json_members = desc->game->server_json.max_members;
    sd.limits.max_json_values = desc->game->server_json.max_values;
    sd.enable_health = true;
    sd.enable_api_spec = true; /* GET /v1/_api for local tools and the conformance suite (DBE-R39) */
    de_result r = de_backend_server_create(&sd, &d->srv);
    if (r == DE_OK) {
        de_backend_ratelimit_desc rd;
        memset(&rd, 0, sizeof rd);
        if (desc->ratelimit)
            rd = *desc->ratelimit; /* DENG-1349: tests raise the limits (one loopback IP) */
        r = de_backend_ratelimit_create(d->srv, &rd, &d->rl);
    }
    if (r == DE_OK) {
        /* A fresh signing key per run: dev tokens never outlive the process. */
        u8 secret[32];
        r = de__backend_random(secret, sizeof secret);
        if (r == DE_OK) {
            const de_backend_signing_key key = {"dev", secret, (u32)sizeof secret};
            de_backend_auth_desc ad;
            memset(&ad, 0, sizeof ad);
            ad.keys = &key;
            ad.key_count = 1;
            ad.allow_dev_provider = true;
            r = de_backend_auth_create(d->srv, &ad, &d->auth);
        }
        memset(secret, 0, sizeof secret);
    }
    if (r == DE_OK) {
        de_backend_tenancy_desc td;
        memset(&td, 0, sizeof td);
        td.auth = d->auth;
        td.ratelimit = d->rl;
        r = de_backend_tenancy_create(d->srv, &td, &d->tc);
    }
    if (r == DE_OK) {
        de_backend_content_desc cd;
        memset(&cd, 0, sizeof cd);
        cd.auth = d->auth;
        cd.tenancy = d->tc;
        r = de_backend_content_create(d->srv, &cd, &d->content);
    }
    if (r == DE_OK) {
        /* Lobbies, like every module, are created before the tenancy load. The dev lobby host
         * takes the lobby host's seat as session host and issues no connect tokens. */
        de_backend_lobbies_desc ld;
        memset(&ld, 0, sizeof ld);
        ld.auth = d->auth;
        ld.tenancy = d->tc;
        ld.content = d->content;
        r = de_backend_lobbies_create(d->srv, &ld, &d->lobbies);
    }
    if (r == DE_OK) {
        /* Cloud saves (DENG-1356); the ceilings are the desc's, so a test can raise them. */
        de_backend_saves_desc vd;
        memset(&vd, 0, sizeof vd);
        vd.tenancy = d->tc;
        if (desc->saves)
            vd.limits = *desc->saves;
        r = de_backend_saves_create(d->srv, &vd, &d->saves);
    }
    for (u32 i = 0; r == DE_OK && i < desc->type_count; ++i)
        r = de_backend_content_register_type(d->content, &desc->types[i]);
    if (r == DE_OK)
        r = de_backend_tenancy_load(d->tc);
    if (r == DE_OK)
        r = apply_config(d, desc->game);
    if (r == DE_OK)
        r = de_backend_server_listen(d->srv);
    if (r != DE_OK) {
        de_backend_dev_destroy(d);
        return r;
    }
    *out = d;
    return DE_OK;
}
