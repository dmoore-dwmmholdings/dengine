/* session_host_api.c: HTTP routes for a session host in another process (DENG-1035, Disegno
 * DBE-R14, DBE §8). Score submit and join-ticket redeem over a service token; the auth hook
 * (auth.c) checks the token before these handlers run. The in-process host calls
 * de_backend_leaderboards_submit() and de_backend_lobbies_redeem_ticket() directly and does not
 * use these routes. */
#include <monocypher.h>

#include "play_common.h"

struct de_backend_session_host_api {
    const de_allocator *alloc;
    de_backend_auth *auth;
    de_backend_lobbies *lobbies;
    de_backend_leaderboards *boards;
};

#define BOARD_MAX  64u
#define TICKET_MAX 128u

static bool tenant_cstr(const de_backend_request *req, char out[PLAY_TENANT_MAX + 1]) {
    return play_cstr(de_backend_request_tenant(req), out, PLAY_TENANT_MAX + 1);
}

static void h_scores(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_session_host_api *api = user;
    char tenant[PLAY_TENANT_MAX + 1];
    if (!tenant_cstr(req, tenant)) {
        play_fail(resp, 500, "internal_error", "bad tenant");
        return;
    }
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    const de_backend_json *ci = de_backend_json_get(body, "content_item");
    i64 account = 0, score = 0, item = 0;
    const de_str board = de_backend_json_string(de_backend_json_get(body, "board"));
    char board_c[BOARD_MAX + 1];
    if (!play_is_object(body) || de_backend_json_count(body) != (ci ? 4u : 3u) ||
        !play_valid_name(board, BOARD_MAX, false) || !play_cstr(board, board_c, sizeof board_c) ||
        !de_backend_json_i64(de_backend_json_get(body, "account_id"), &account) || account <= 0 ||
        !de_backend_json_i64(de_backend_json_get(body, "score"), &score) || score == INT64_MIN ||
        (ci && (!de_backend_json_i64(ci, &item) || item < 0))) {
        play_fail(resp, 422, "invalid_body",
                  "body must be {\"board\",\"content_item\"?,\"account_id\",\"score\"}");
        return;
    }
    bool member = false;
    if (de__auth_account_in_tenant(api->auth, account, tenant, &member) != DE_OK) {
        de_error_clear();
        play_fail(resp, 500, "internal_error", "storage error");
        return;
    }
    if (!member) {
        play_fail(resp, 422, "unknown_account", "the account has not signed in to this tenant");
        return;
    }
    const de_result r =
        de_backend_leaderboards_submit(api->boards, tenant, board_c, item, account, score);
    if (r == DE_ERR_NOT_FOUND) {
        de_error_clear();
        play_fail(resp, 404, "board_not_found", "the tenant has no such board");
        return;
    }
    if (r == DE_ERR_INVALID_ARGUMENT) {
        de_error_clear();
        play_fail(resp, 422, "invalid_body", "content_item does not fit the board");
        return;
    }
    if (r != DE_OK) {
        de_error_clear();
        play_fail(resp, 500, "internal_error", "storage error");
        return;
    }
    de_backend_respond_empty(resp, 204);
}

static void h_redeem(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_session_host_api *api = user;
    char tenant[PLAY_TENANT_MAX + 1];
    if (!tenant_cstr(req, tenant)) {
        play_fail(resp, 500, "internal_error", "bad tenant");
        return;
    }
    const de_backend_json *body = NULL;
    if (de_backend_request_json(req, resp, &body) != DE_OK)
        return;
    const de_str ticket = de_backend_json_string(de_backend_json_get(body, "ticket"));
    char ticket_c[TICKET_MAX + 1];
    if (!play_is_object(body) || de_backend_json_count(body) != 1 || ticket.len == 0 ||
        !play_cstr(ticket, ticket_c, sizeof ticket_c)) {
        play_fail(resp, 422, "invalid_body", "body must be {\"ticket\"}");
        return;
    }
    de_backend_join_ticket jt;
    const de_result r = de_backend_lobbies_redeem_ticket(api->lobbies, tenant, ticket_c, &jt);
    crypto_wipe(ticket_c, sizeof ticket_c);
    if (r == DE_ERR_NOT_FOUND) {
        de_error_clear();
        play_fail(resp, 404, "ticket_not_found", "the ticket is unknown, used or expired");
        return;
    }
    if (r != DE_OK) {
        de_error_clear();
        play_fail(resp, 500, "internal_error", "storage error");
        return;
    }
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("lobby_id"));
    de_backend_jw_i64(w, jt.lobby_id);
    de_backend_jw_key(w, DE_STR("account_id"));
    de_backend_jw_i64(w, jt.account_id);
    de_backend_jw_key(w, DE_STR("seat"));
    de_backend_jw_i64(w, jt.seat);
    de_backend_jw_object_end(w);
    (void)de_backend_response_header(resp, "Cache-Control", "no-store");
}

de_result de_backend_session_host_api_create(de_backend_server *srv,
                                             const de_backend_session_host_api_desc *desc,
                                             de_backend_session_host_api **out) {
    if (!srv || !desc || !out || !desc->auth || !desc->lobbies || !desc->leaderboards)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_session_host_api_create: missing argument");
    *out = NULL;
    const de_allocator *alloc = de__backend_server_alloc(srv);
    de_backend_session_host_api *api = (de_backend_session_host_api *)DE_ALLOC(
        alloc, sizeof *api, DE_ALIGNOF(de_backend_session_host_api), de__backend_tag());
    if (!api)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_session_host_api_create: no memory");
    memset(api, 0, sizeof *api);
    api->alloc = alloc;
    api->auth = desc->auth;
    api->lobbies = desc->lobbies;
    api->boards = desc->leaderboards;
    const struct {
        const char *pattern;
        de_backend_handler_fn fn;
        const char *name;
    } routes[] = {
        {"session-host/scores", h_scores, "session_host_submit_score"},
        {"session-host/tickets/redeem", h_redeem, "session_host_redeem_ticket"},
    };
    de_result r = DE_OK;
    for (u32 i = 0; r == DE_OK && i < sizeof routes / sizeof routes[0]; ++i) {
        de_backend_route_desc rd = {0};
        rd.method = DE_BACKEND_POST;
        rd.scope = DE_BACKEND_SCOPE_TENANT;
        rd.pattern = routes[i].pattern;
        rd.handler = routes[i].fn;
        rd.user = api;
        rd.name = routes[i].name;
        rd.max_body_bytes = 1024u;
        rd.service = DE_BACKEND_SERVICE_SESSION_HOST;
        rd.route_class = DE_BACKEND_CLASS_API;
        r = de_backend_server_add_route(srv, &rd);
    }
    if (r != DE_OK) {
        DE_FREE(alloc, api, sizeof *api);
        return r;
    }
    *out = api;
    return DE_OK;
}

void de_backend_session_host_api_destroy(de_backend_session_host_api *api) {
    if (!api)
        return;
    const de_allocator *alloc = api->alloc;
    DE_FREE(alloc, api, sizeof *api);
}
