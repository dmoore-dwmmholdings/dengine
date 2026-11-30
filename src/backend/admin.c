/* admin.c: admin tools (DENG-957, Disegno DBE-R36, DBE-R37).
 *
 * The admin gate runs for every /v1/_admin request before the auth hook: it refuses client
 * addresses outside the allowed networks (DBE-R36.AC1), asks every write for a reason, and after
 * the handler appends an audit record for every write it let in (DBE-R36.AC2). The routes read
 * the audit log (operators: all of it; a tenant admin: that tenant's records only, through the
 * tenant data-access layer, DBE-R37.AC2) and serve a small web view behind the same network
 * check and operator token. */
#include "backend_internal.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#define NETS_MAX     32u
#define PROXIES_MAX  16u
#define REASON_MAX   500u
#define PRUNE_EVERY_S 86400

typedef struct net {
    u8 addr[16];
    u32 bits; /* prefix length over the 16-byte form */
} net;

struct de_backend_admin {
    const de_allocator *alloc;
    u32 tag;
    de_backend_server *srv;
    de_backend_db *db;
    de_backend_tenancy *tc;
    net nets[NETS_MAX];
    u32 net_count;
    u8 trusted[PROXIES_MAX][16];
    u32 trusted_count;
    char fwd_header[64];
    de_backend_clock_fn clock;
    void *clock_user;
    i64 last_prune;
};

static i64 now_s(const de_backend_admin *a) {
    return a->clock ? a->clock(a->clock_user) : (i64)time(NULL);
}

static void fail(de_backend_response *resp, u16 status, const char *code, const char *msg) {
    de_backend_respond_error(resp, status, code, msg, (de_str){NULL, 0});
}

/* ---------- Networks ---------- */

static bool parse_net(const char *text, net *out) {
    const char *slash = strchr(text, '/');
    const size_t alen = slash ? (size_t)(slash - text) : strlen(text);
    if (!de__bs_parse_ip((de_str){text, alen}, out->addr))
        return false;
    static const u8 k_mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    const bool v4 = memcmp(out->addr, k_mapped, 12) == 0 && strchr(text, ':') == NULL;
    const u32 max = v4 ? 32u : 128u;
    u32 bits = max;
    if (slash) {
        const char *p = slash + 1;
        if (!*p || strlen(p) > 3)
            return false;
        bits = 0;
        for (; *p; ++p) {
            if (*p < '0' || *p > '9')
                return false;
            bits = bits * 10 + (u32)(*p - '0');
        }
        if (bits > max)
            return false;
    }
    out->bits = v4 ? bits + 96u : bits;
    return true;
}

static bool in_net(const net *n, const u8 ip[16]) {
    const u32 full = n->bits / 8, rest = n->bits % 8;
    if (memcmp(n->addr, ip, full) != 0)
        return false;
    if (!rest)
        return true;
    const u8 mask = (u8)(0xFFu << (8 - rest));
    return (n->addr[full] & mask) == (ip[full] & mask);
}

static bool client_allowed(const de_backend_admin *a, const de_backend_request *req) {
    const de_str fwd = de__backend_request_last_header(req, a->fwd_header);
    u8 ip[16];
    de__rl_client_addr(de__backend_request_peer(req), fwd, (const u8(*)[16])a->trusted,
                       a->trusted_count, a->trusted_count == 0, ip);
    for (u32 i = 0; i < a->net_count; ++i) {
        if (in_net(&a->nets[i], ip))
            return true;
    }
    return false;
}

static bool network_check(const de_backend_admin *a, const de_backend_request *req,
                          de_backend_response *resp) {
    if (client_allowed(a, req))
        return true;
    fail(resp, 403, "admin_network_denied",
         "the admin tools only answer the allowed networks");
    return false;
}

/* ---------- Gate ---------- */

static bool is_dry_run(const de_backend_request *req) {
    return de_str_eq(de_backend_request_query(req, "dry_run"), DE_STR("true"));
}

static bool is_write(const de_backend_request *req) {
    return de_backend_request_method(req) != DE_BACKEND_GET && !is_dry_run(req);
}

static bool reason_ok(de_str r) {
    if (r.len < 1 || r.len > REASON_MAX || !de__utf8_valid(r.ptr, r.len))
        return false;
    for (size_t i = 0; i < r.len; ++i) {
        const u8 c = (u8)r.ptr[i];
        if (c < 0x20 || c == 0x7F)
            return false;
    }
    return true;
}

static bool gate_before(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_admin *a = (de_backend_admin *)user;
    if (!network_check(a, req, resp))
        return false;
    if (is_write(req) && !reason_ok(de_backend_request_query(req, "reason"))) {
        fail(resp, 400, "reason_required",
             "every admin change needs a reason (?reason=, 1 to 500 characters)");
        return false;
    }
    return true;
}

static void maybe_prune(de_backend_admin *a) {
    const i64 now = now_s(a);
    if (a->last_prune && now - a->last_prune < PRUNE_EVERY_S)
        return;
    a->last_prune = now;
    if (de_backend_auditlog_prune(a->db, now - DE_BACKEND_AUDITLOG_RETENTION_S, now, NULL) !=
        DE_OK)
        de_error_clear();
}

static void gate_after(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_admin *a = (de_backend_admin *)user;
    if (!is_write(req))
        return;
    de_backend_principal p;
    const i64 actor = de_backend_auth_principal(req, &p) ? p.account_id : 0;
    const char *route = de__backend_request_route_name(req);
    char method[8] = {0};
    const char *m = de_backend_method_name(de_backend_request_method(req));
    for (size_t i = 0; m[i] && i < sizeof method - 1; ++i)
        method[i] = (char)(m[i] >= 'a' && m[i] <= 'z' ? m[i] - 'a' + 'A' : m[i]);
    char action[160];
    (void)snprintf(action, sizeof action, "admin:%s %s", method, route);
    char detail[32];
    (void)snprintf(detail, sizeof detail, "status=%u",
                   (unsigned)de__backend_response_status(resp));
    de_backend_auditlog_entry e = {0};
    e.actor = actor;
    if (strncmp(route, "tenants/{id}", 12) == 0)
        e.tenant = de_backend_request_param(req, "id");
    e.target = de_backend_request_path(req); /* no query: removal codes stay out */
    e.action = de_str_from_cstr(action);
    e.detail = de_str_from_cstr(detail);
    e.at = now_s(a);
    if (de_backend_auditlog_append(a->db, &e) != DE_OK)
        de_error_clear();
    maybe_prune(a);
}

/* ---------- Audit routes ---------- */

static bool tenant_id_ok(de_str s) {
    if (s.len < 2 || s.len > 32 || !(s.ptr[0] >= 'a' && s.ptr[0] <= 'z'))
        return false;
    for (size_t i = 1; i < s.len; ++i) {
        const char c = s.ptr[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static void list_into(de_backend_admin *a, de_backend_request *req, de_backend_response *resp,
                      int which, de_str tenant) {
    de_backend_page page;
    if (de_backend_page_read(req, resp, 50, 200, 1, &page) != DE_OK) {
        de_error_clear();
        return;
    }
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(w);
    if (de__auditlog_list(a->db, which, tenant, page.has_cursor ? page.keys[0] : 0, page.limit,
                          w) != DE_OK) {
        de_error_clear();
        fail(resp, 500, "internal_error", "storage error");
        return;
    }
    de_backend_jw_object_end(w);
}

static void h_admin_audit(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_admin *a = (de_backend_admin *)user;
    const de_str t = de_backend_request_query(req, "tenant");
    if (!t.ptr) {
        list_into(a, req, resp, DE__AUDITLOG_ALL, t);
    } else if (de_str_eq(t, DE_STR("deployment"))) {
        list_into(a, req, resp, DE__AUDITLOG_DEPLOYMENT, (de_str){NULL, 0});
    } else if (tenant_id_ok(t)) {
        list_into(a, req, resp, DE__AUDITLOG_TENANT, t);
    } else {
        fail(resp, 400, "invalid_tenant", "tenant must be a tenant id or \"deployment\"");
    }
}

static void h_admin_verify(de_backend_request *req, de_backend_response *resp, void *user) {
    (void)req;
    de_backend_admin *a = (de_backend_admin *)user;
    de_backend_auditlog_check chk;
    if (de_backend_auditlog_verify(a->db, &chk) != DE_OK) {
        de_error_clear();
        fail(resp, 500, "internal_error", "storage error");
        return;
    }
    de_backend_jw *w = de_backend_respond_writer(resp, 200);
    de_backend_jw_object_begin(w);
    de_backend_jw_key(w, DE_STR("ok"));
    de_backend_jw_bool(w, chk.ok);
    de_backend_jw_key(w, DE_STR("checked"));
    de_backend_jw_i64(w, (i64)chk.checked);
    de_backend_jw_key(w, DE_STR("pruned_through"));
    de_backend_jw_i64(w, chk.pruned_through);
    de_backend_jw_key(w, DE_STR("first_bad_id"));
    if (chk.ok)
        de_backend_jw_null(w);
    else
        de_backend_jw_i64(w, chk.first_bad_id);
    de_backend_jw_key(w, DE_STR("problem"));
    de_backend_jw_cstr(w, chk.ok ? NULL : chk.problem);
    de_backend_jw_object_end(w);
}

static void h_tenant_audit(de_backend_request *req, de_backend_response *resp, void *user) {
    de_backend_admin *a = (de_backend_admin *)user;
    if (!de_backend_tenancy_require_role(a->tc, req, resp, DE_BACKEND_ROLE_ADMIN))
        return;
    list_into(a, req, resp, DE__AUDITLOG_TENANT, de_backend_request_tenant(req));
}

/* ---------- Web view ---------- */

static const char k_page[] =
    "<!doctype html>\n"
    "<html lang=\"en\">\n"
    "<head>\n"
    "<meta charset=\"utf-8\">\n"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
    "<meta name=\"referrer\" content=\"no-referrer\">\n"
    "<title>Backend admin</title>\n"
    "<style>\n"
    "body{font:14px/1.4 system-ui,sans-serif;margin:16px;max-width:960px;color:#1a1a1a;background:#fafafa}\n"
    "fieldset{border:1px solid #ccc;margin:0 0 12px;padding:8px 12px}\n"
    "label{display:block;margin:4px 0}\n"
    "input{font:inherit;padding:4px;width:100%;max-width:420px;box-sizing:border-box}\n"
    "button{font:inherit;margin:4px 4px 4px 0;padding:4px 10px}\n"
    "pre{background:#fff;border:1px solid #ccc;padding:8px;overflow:auto;white-space:pre-wrap;word-break:break-word}\n"
    "@media (prefers-color-scheme:dark){body{color:#eee;background:#161616}pre{background:#222;border-color:#444}fieldset{border-color:#444}}\n"
    "</style>\n"
    "</head>\n"
    "<body>\n"
    "<h1>Backend admin</h1>\n"
    "<p>Operator access only. Every change needs a reason and is written to the audit log.</p>\n"
    "<fieldset><legend>Sign-in</legend>\n"
    "<label for=\"token\">Operator access token (kept in this tab only)</label>\n"
    "<input id=\"token\" type=\"password\" autocomplete=\"off\">\n"
    "</fieldset>\n"
    "<fieldset><legend>Tenants</legend>\n"
    "<label for=\"tenant\">Tenant id</label>\n"
    "<input id=\"tenant\" autocomplete=\"off\">\n"
    "<label for=\"reason\">Reason (required for changes)</label>\n"
    "<input id=\"reason\" maxlength=\"500\" autocomplete=\"off\">\n"
    "<button id=\"list\" type=\"button\">List tenants</button>\n"
    "<button id=\"show\" type=\"button\">Show tenant</button>\n"
    "<button id=\"suspend\" type=\"button\">Suspend tenant</button>\n"
    "<button id=\"resume\" type=\"button\">Resume tenant</button>\n"
    "</fieldset>\n"
    "<fieldset><legend>Audit log</legend>\n"
    "<button id=\"audit\" type=\"button\">Show audit log (tenant above, or all)</button>\n"
    "<button id=\"deployment\" type=\"button\">Deployment records</button>\n"
    "<button id=\"verify\" type=\"button\">Verify chain</button>\n"
    "</fieldset>\n"
    "<pre id=\"out\" aria-live=\"polite\"></pre>\n"
    "<script src=\"/v1/_admin-ui/app.js\"></script>\n"
    "</body>\n"
    "</html>\n";

static const char k_script[] =
    "(function () {\n"
    "'use strict';\n"
    "var $ = function (id) { return document.getElementById(id); };\n"
    "var tok = $('token');\n"
    "try { tok.value = sessionStorage.getItem('de_admin_token') || ''; } catch (e) {}\n"
    "tok.addEventListener('change', function () {\n"
    "  try { sessionStorage.setItem('de_admin_token', tok.value); } catch (e) {}\n"
    "});\n"
    "function show(t) { $('out').textContent = t; }\n"
    "function pretty(t) { try { return JSON.stringify(JSON.parse(t), null, 2); } catch (e) { return t; } }\n"
    "function tenant() {\n"
    "  var t = $('tenant').value.trim();\n"
    "  if (!/^[a-z][a-z0-9_-]{1,31}$/.test(t)) { show('Enter a valid tenant id.'); return null; }\n"
    "  return t;\n"
    "}\n"
    "function call(method, path, change) {\n"
    "  var url = '/v1/_admin/' + path;\n"
    "  if (change) {\n"
    "    var r = $('reason').value.trim();\n"
    "    if (!r) { show('A reason is required for every change.'); return; }\n"
    "    url += (url.indexOf('?') < 0 ? '?' : '&') + 'reason=' + encodeURIComponent(r);\n"
    "  }\n"
    "  show('...');\n"
    "  fetch(url, { method: method, cache: 'no-store', credentials: 'omit',\n"
    "               headers: { 'Authorization': 'Bearer ' + tok.value } })\n"
    "    .then(function (res) {\n"
    "      return res.text().then(function (t) { show(res.status + '\\n' + pretty(t)); });\n"
    "    })\n"
    "    .catch(function (e) { show('request failed: ' + e); });\n"
    "}\n"
    "$('list').addEventListener('click', function () { call('GET', 'tenants', false); });\n"
    "$('show').addEventListener('click', function () {\n"
    "  var t = tenant(); if (t) call('GET', 'tenants/' + t, false);\n"
    "});\n"
    "$('suspend').addEventListener('click', function () {\n"
    "  var t = tenant(); if (t) call('POST', 'tenants/' + t + '/suspend', true);\n"
    "});\n"
    "$('resume').addEventListener('click', function () {\n"
    "  var t = tenant(); if (t) call('POST', 'tenants/' + t + '/resume', true);\n"
    "});\n"
    "$('audit').addEventListener('click', function () {\n"
    "  var t = $('tenant').value.trim();\n"
    "  if (t && !/^[a-z][a-z0-9_-]{1,31}$/.test(t)) { show('Enter a valid tenant id.'); return; }\n"
    "  call('GET', 'audit' + (t ? '?tenant=' + t : ''), false);\n"
    "});\n"
    "$('deployment').addEventListener('click', function () { call('GET', 'audit?tenant=deployment', false); });\n"
    "$('verify').addEventListener('click', function () { call('GET', 'audit/verify', false); });\n"
    "})();\n";

static void web_headers(de_backend_response *resp) {
    (void)de_backend_response_header(
        resp, "Content-Security-Policy",
        "default-src 'none'; script-src 'self'; connect-src 'self'; style-src 'unsafe-inline'; "
        "frame-ancestors 'none'; base-uri 'none'; form-action 'none'");
    (void)de_backend_response_header(resp, "X-Frame-Options", "DENY");
    (void)de_backend_response_header(resp, "Referrer-Policy", "no-referrer");
}

static void h_page(de_backend_request *req, de_backend_response *resp, void *user) {
    if (!network_check((const de_backend_admin *)user, req, resp))
        return;
    de__backend_respond_text(resp, 200, "text/html; charset=utf-8",
                             (de_str){k_page, sizeof k_page - 1});
    web_headers(resp);
}

static void h_script(de_backend_request *req, de_backend_response *resp, void *user) {
    if (!network_check((const de_backend_admin *)user, req, resp))
        return;
    de__backend_respond_text(resp, 200, "text/javascript; charset=utf-8",
                             (de_str){k_script, sizeof k_script - 1});
    web_headers(resp);
}

/* ---------- Lifetime ---------- */

de_result de_backend_admin_create(de_backend_server *srv, const de_backend_admin_desc *desc,
                                  de_backend_admin **out) {
    if (!srv || !desc || !desc->tenancy || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_admin_create: NULL argument");
    if (desc->allowed_network_count > NETS_MAX || desc->trusted_proxy_count > PROXIES_MAX ||
        (desc->allowed_network_count && !desc->allowed_networks) ||
        (desc->trusted_proxy_count && !desc->trusted_proxies))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_admin_create: bad network lists");
    const char *hdr = desc->forwarded_header ? desc->forwarded_header : "X-Forwarded-For";
    const de_allocator *alloc = de__backend_server_alloc(srv);
    const u32 tag = de__backend_tag();
    de_backend_admin *a =
        (de_backend_admin *)DE_ALLOC(alloc, sizeof *a, DE_ALIGNOF(de_backend_admin), tag);
    if (!a)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_admin_create: no memory");
    memset(a, 0, sizeof *a);
    a->alloc = alloc;
    a->tag = tag;
    a->srv = srv;
    a->db = de_backend_server_db(srv);
    a->tc = desc->tenancy;
    a->clock = desc->clock;
    a->clock_user = desc->clock_user;
    de_result r = DE_OK;
    if (strlen(hdr) >= sizeof a->fwd_header)
        r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_admin_create: forwarded_header too long");
    else
        memcpy(a->fwd_header, hdr, strlen(hdr) + 1);
    if (desc->allowed_network_count == 0) {
        (void)parse_net("127.0.0.0/8", &a->nets[0]);
        (void)parse_net("::1", &a->nets[1]);
        a->net_count = 2;
    }
    for (u32 i = 0; r == DE_OK && i < desc->allowed_network_count; ++i) {
        const char *n = desc->allowed_networks[i];
        if (!n || !parse_net(n, &a->nets[a->net_count]))
            r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_admin_create: bad network '%s'",
                        n ? n : "(null)");
        else
            a->net_count++;
    }
    for (u32 i = 0; r == DE_OK && i < desc->trusted_proxy_count; ++i) {
        const char *n = desc->trusted_proxies[i];
        if (!n || !de__bs_parse_ip(de_str_from_cstr(n), a->trusted[i]))
            r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_admin_create: bad proxy '%s'",
                        n ? n : "(null)");
        else
            a->trusted_count++;
    }
    if (r == DE_OK)
        r = de__backend_server_set_admin_gate(srv, gate_before, gate_after, a);
    const struct {
        de_backend_scope s;
        const char *pattern;
        de_backend_handler_fn fn;
        bool web;
    } routes[] = {
        {DE_BACKEND_SCOPE_ADMIN, "audit", h_admin_audit, false},
        {DE_BACKEND_SCOPE_ADMIN, "audit/verify", h_admin_verify, false},
        {DE_BACKEND_SCOPE_TENANT, "audit", h_tenant_audit, false},
        {DE_BACKEND_SCOPE_PUBLIC, "_admin-ui", h_page, true},
        {DE_BACKEND_SCOPE_PUBLIC, "_admin-ui/app.js", h_script, true},
    };
    bool gate_set = r == DE_OK;
    for (u32 i = 0; r == DE_OK && i < sizeof routes / sizeof routes[0]; ++i) {
        if (routes[i].web && !desc->enable_web_view)
            continue;
        de_backend_route_desc rd = {0};
        rd.method = DE_BACKEND_GET;
        rd.scope = routes[i].s;
        rd.pattern = routes[i].pattern;
        rd.handler = routes[i].fn;
        rd.user = a;
        rd.max_body_bytes = 1024u;
        rd.route_class = DE_BACKEND_CLASS_API;
        r = de_backend_server_add_route(srv, &rd);
    }
    if (r == DE_OK) {
        maybe_prune(a);
    } else {
        if (gate_set)
            (void)de__backend_server_set_admin_gate(srv, NULL, NULL, NULL);
        DE_FREE(alloc, a, sizeof *a);
        return r;
    }
    *out = a;
    return DE_OK;
}

void de_backend_admin_destroy(de_backend_admin *a) {
    if (!a)
        return;
    (void)de__backend_server_set_admin_gate(a->srv, NULL, NULL, NULL);
    DE_FREE(a->alloc, a, sizeof *a);
}
