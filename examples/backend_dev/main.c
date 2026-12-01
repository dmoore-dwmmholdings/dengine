/*
 * backend_dev: the walkthrough game's backend code (DENG-1045, Disegno DBE-R26.AC1).
 * Guide: docs/backend/dev-walkthrough.md.
 *
 *   backend_dev serve  <game.toml> [--port N] [--stop-file F]
 *   backend_dev client <game.toml> --port N [--user NAME]
 *   backend_dev export <game.toml>
 *
 * serve   runs dev mode (de_backend_dev_create) on 127.0.0.1 from the game's [backend] block,
 *         with the game's content type "cards.deck" (reflected metadata, a validator hook). It
 *         runs until the stop file F exists (default: backend_dev.stop), then shuts down.
 * client  is the game side: signs in with the dev provider, creates an item, uploads a version
 *         and publishes it. Exit 0 only when every call succeeded.
 * export  prints the tenant config for the operator (walkthrough step 8).
 */
#define _CRT_SECURE_NO_WARNINGS /* fopen, getenv */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dengine/de_backend.h>
#include <dengine/de_backend_client.h>
#include <dengine/de_math.h>
#include <dengine/de_platform.h>
#include <dengine/de_reflect.h>
#include <dengine/de_task.h>

/* ---- step 2: a content type is a reflected struct ---------------------------------------- */

typedef struct DeckMeta {
    char name[32];
    i32 cards;
    bool ranked;
} DeckMeta;

static const de_field_info k_deck_fields[] = {
    DE_FIELD(DeckMeta, name, DE_FK_STRING, DE_FIELD_SERIALIZE | DE_FIELD_SEARCHABLE),
    DE_FIELD_EX(DeckMeta, cards, DE_FK_I32, DE_FIELD_SERIALIZE | DE_FIELD_FILTER,
                {1, 60, 0, 0, 0, 0}),
    DE_FIELD(DeckMeta, ranked, DE_FK_BOOL, DE_FIELD_SERIALIZE),
};

/* ---- step 3: the validator hook: a deck file starts with "DECK1" ------------------------- */

static de_backend_hook_result validate_deck(const de_backend_content_ctx *ctx,
                                            de_backend_hook_reasons *reasons, void *user) {
    (void)user;
    if (ctx->data.len < 5 || memcmp(ctx->data.ptr, "DECK1", 5) != 0) {
        de_backend_hook_reason(reasons, "a deck file starts with DECK1");
        return DE_BACKEND_HOOK_DENY;
    }
    return DE_BACKEND_HOOK_ALLOW;
}

/* ---- helpers ------------------------------------------------------------------------------ */

static bool read_text(const char *path, char **out, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    size_t cap = 4096, n = 0;
    char *buf = (char *)malloc(cap);
    while (buf) {
        if (n == cap) {
            char *nb = (char *)realloc(buf, cap *= 2);
            if (!nb) {
                free(buf);
                buf = NULL;
                break;
            }
            buf = nb;
        }
        const size_t k = fread(buf + n, 1, cap - n, f);
        if (k == 0)
            break;
        n += k;
    }
    fclose(f);
    *out = buf;
    *len = n;
    return buf != NULL;
}

static bool load_game(const char *path, de_backend_game_config *cfg) {
    char *text = NULL;
    size_t len = 0;
    if (!read_text(path, &text, &len)) {
        fprintf(stderr, "cannot read %s\n", path);
        return false;
    }
    const de_result r = de_backend_game_config_parse(text, len, path, cfg);
    free(text);
    if (r != DE_OK) {
        fprintf(stderr, "%s\n", de_error_last()->message); /* "<file>:<line>: backend.<key>: ..." */
        return false;
    }
    return true;
}

static bool file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f)
        fclose(f);
    return f != NULL;
}

/* ---- serve --------------------------------------------------------------------------------- */

static int cmd_serve(const char *toml, u16 port, const char *stop_file) {
    de_backend_game_config game;
    if (!load_game(toml, &game))
        return 2;
    de_type_registry *reg = NULL;
    if (de_type_registry_create(NULL, &reg) != DE_OK)
        return 1;
    de_type_desc td = DE_TYPE_DESC(DeckMeta, 1, k_deck_fields);
    if (!de_type_register(reg, &td).id) {
        fprintf(stderr, "cannot register DeckMeta\n");
        return 1;
    }
    de_backend_content_type_desc deck;
    memset(&deck, 0, sizeof deck);
    deck.id = "cards.deck";
    deck.validate = validate_deck;
    deck.registry = reg;
    deck.schema_type = "DeckMeta";
    de_backend_dev_desc d;
    memset(&d, 0, sizeof d);
    d.game = &game;
    d.port = port;
    d.types = &deck;
    d.type_count = 1;
    de_backend_dev *dev = NULL;
    if (de_backend_dev_create(&d, &dev) != DE_OK) {
        fprintf(stderr, "%s\n", de_error_last()->message);
        de_type_registry_destroy(reg);
        return 1;
    }
    de_backend_server *srv = de_backend_dev_server(dev);
    printf("listening 127.0.0.1:%u tenant=%s stop-file=%s\n",
           (unsigned)de_backend_server_port(srv), game.tenant, stop_file);
    fflush(stdout);
    while (!file_exists(stop_file))
        (void)de_backend_server_poll(srv, 20);
    de_backend_dev_destroy(dev);
    de_type_registry_destroy(reg);
    printf("stopped\n");
    return 0;
}

/* ---- client -------------------------------------------------------------------------------- */

static const char k_b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

static void base64url(const char *in, size_t n, char *out) {
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        const u32 v = ((u32)(unsigned char)in[i] << 16) |
                      (i + 1 < n ? (u32)(unsigned char)in[i + 1] << 8 : 0u) |
                      (i + 2 < n ? (u32)(unsigned char)in[i + 2] : 0u);
        out[o++] = k_b64[(v >> 18) & 63];
        out[o++] = k_b64[(v >> 12) & 63];
        if (i + 1 < n)
            out[o++] = k_b64[(v >> 6) & 63];
        if (i + 2 < n)
            out[o++] = k_b64[v & 63];
    }
    out[o] = '\0';
}

/* Runs one call to the end and prints "<method> <path>: <status> <body>". */
static bool run_call(de_backend_client *c, const char *method, const char *path, const char *body,
                     char *reply, size_t reply_cap) {
    de_backend_call *call = NULL;
    const de_str b = {body, body ? strlen(body) : 0};
    if (de_backend_client_call(c, method, path, b, &call) != DE_OK)
        return false;
    de_backend_call_wait(call);
    de_backend_call_result res;
    const bool got = de_backend_call_result_get(call, &res) == DE_OK;
    const bool ok = got && res.error == DE_BACKEND_CLIENT_OK;
    printf("%s %s: %u %.*s\n", method, path, got ? (unsigned)res.status : 0u,
           got ? (int)(res.body.len > 200 ? 200 : res.body.len) : 0, got ? res.body.ptr : "");
    if (got && reply && reply_cap) {
        const size_t k = res.body.len < reply_cap - 1 ? res.body.len : reply_cap - 1;
        memcpy(reply, res.body.ptr, k);
        reply[k] = '\0';
    }
    de_backend_call_release(call);
    return ok;
}

static int cmd_client(const char *toml, u16 port, const char *user) {
    de_backend_game_config game;
    if (!load_game(toml, &game))
        return 2;
    if (!port) {
        fprintf(stderr, "client needs --port N (the port serve printed)\n");
        return 2;
    }
    de_fp_env_init_thread(); /* the task system needs the creating thread's FP mode set */
    de_task_system_desc tsd;
    memset(&tsd, 0, sizeof tsd);
    tsd.worker_count = 1;
    tsd.background_worker_count = 2;
    de_task_system *ts = NULL;
    if (de_task_system_create(&tsd, &ts) != DE_OK)
        return 1;
    char url[64];
    snprintf(url, sizeof url, "http://127.0.0.1:%u", (unsigned)port);
    de_backend_client_desc cd;
    memset(&cd, 0, sizeof cd);
    cd.tasks = ts;
    cd.base_url = url;
    cd.tenant = game.tenant;
    de_backend_client *c = NULL;
    int rc = 1;
    if (de_backend_client_create(&cd, &c) != DE_OK) {
        fprintf(stderr, "%s\n", de_error_last()->message);
        de_task_system_destroy(ts);
        return 1;
    }
    char body[256], reply[1024], data[64], path[96], b64[96];
    de_backend_call *call = NULL;
    de_backend_call_result res;
    bool signed_in = false;
    /* step 6: sign in (dev provider: any user name) */
    snprintf(body, sizeof body, "{\"user\":\"%s\"}", user);
    const de_str sb = {body, strlen(body)};
    if (de_backend_client_sign_in(c, "dev", sb, &call) != DE_OK)
        goto done;
    de_backend_call_wait(call);
    signed_in = de_backend_call_result_get(call, &res) == DE_OK && res.error == DE_BACKEND_CLIENT_OK;
    printf("sign in as %s: %s\n", user, signed_in ? "ok" : "FAILED");
    de_backend_call_release(call);
    if (!signed_in)
        goto done;
    /* step 6: create an item, upload a version, publish it */
    if (!run_call(c, "POST", "items",
                  "{\"type\":\"cards.deck\",\"title\":\"Starter\","
                  "\"metadata\":{\"name\":\"Starter\",\"cards\":30,\"ranked\":false}}",
                  reply, sizeof reply))
        goto done;
    const char *idp = strstr(reply, "\"id\":");
    const long id = idp ? strtol(idp + 5, NULL, 10) : 0;
    if (id <= 0) {
        fprintf(stderr, "no item id in the reply\n");
        goto done;
    }
    base64url("DECK1 ace king queen", 20, b64);
    snprintf(body, sizeof body, "{\"changelog\":\"first upload\",\"data\":\"%s\"}", b64);
    snprintf(path, sizeof path, "items/%ld/versions", id);
    if (!run_call(c, "POST", path, body, reply, sizeof reply))
        goto done;
    snprintf(path, sizeof path, "items/%ld/publish", id);
    if (!run_call(c, "POST", path, "{\"state\":\"public\"}", reply, sizeof reply))
        goto done;
    /* the validator hook refuses a file that is not a deck: expect 422 */
    base64url("not a deck", 10, data);
    snprintf(body, sizeof body, "{\"changelog\":\"bad\",\"data\":\"%s\"}", data);
    snprintf(path, sizeof path, "items/%ld/versions", id);
    printf("(the next call must fail: the validator hook refuses it)\n");
    if (run_call(c, "POST", path, body, reply, sizeof reply)) {
        fprintf(stderr, "the validator hook accepted a bad file\n");
        goto done;
    }
    printf("upload ok\n");
    rc = 0;
done:
    de_backend_client_destroy(c);
    de_task_system_destroy(ts);
    return rc;
}

/* ---- export -------------------------------------------------------------------------------- */

static int cmd_export(const char *toml) {
    de_backend_game_config game;
    if (!load_game(toml, &game))
        return 2;
    game.dev = false; /* the operator's config is for production */
    game.providers &= ~(u32)DE_BACKEND_AUTH_DEV;
    de_backend_jw *jw = NULL;
    de_str text = {NULL, 0};
    if (de_backend_jw_create(NULL, &jw) != DE_OK)
        return 1;
    if (de_backend_game_config_write_tenant(&game, jw) != DE_OK ||
        de_backend_jw_text(jw, &text) != DE_OK) {
        fprintf(stderr, "%s\n", de_error_last()->message);
        de_backend_jw_destroy(jw);
        return 1;
    }
    printf("%.*s\n", (int)text.len, text.ptr);
    de_backend_jw_destroy(jw);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fputs("usage: backend_dev serve|client|export <game.toml> [--port N] [--user NAME] "
              "[--stop-file F]\n",
              stderr);
        return 2;
    }
    u16 port = 0;
    const char *user = "alice", *stop = "backend_dev.stop";
    for (int i = 3; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--port") == 0)
            port = (u16)atoi(argv[i + 1]);
        else if (strcmp(argv[i], "--user") == 0)
            user = argv[i + 1];
        else if (strcmp(argv[i], "--stop-file") == 0)
            stop = argv[i + 1];
        else {
            fprintf(stderr, "unknown option %s\n", argv[i]);
            return 2;
        }
    }
    if (strcmp(argv[1], "serve") == 0)
        return cmd_serve(argv[2], port, stop);
    if (strcmp(argv[1], "client") == 0)
        return cmd_client(argv[2], port, user);
    if (strcmp(argv[1], "export") == 0)
        return cmd_export(argv[2]);
    fprintf(stderr, "unknown command %s\n", argv[1]);
    return 2;
}
