/* Fuzz target: the LAN discovery parsers (DENG-1088, Disegno DBE-R16).
 *
 * The first input byte picks the parser, the rest is its input:
 *   0: a DNS-SD TXT record into de_mdns_txt_valid(), de_mdns_txt_find() and
 *      de_session_lan_advert_decode(); a decoded advert must encode again and decode the same
 *   1: a TICKET_REQUEST (version 1 or the authenticated version 2 of DENG-1112) into
 *      de_session_lan_request_decode(); a parsed request must encode again to the same bytes
 *   2: an advert as a browse event through a browser (a fake DNS-SD backend that replays it)
 *   3: a ticket connection message (TICKET_REPLY, REFUSED, CHALLENGE, CONFIRM, SEALED_REPLY) into
 *      de__session_lan_msg_parse(); every pointer it returns must lie inside the input */
#include <stdlib.h>
#include <string.h>

#include <dengine/de_session_lan.h>

#include "backend/backend_internal.h"

static const u8 *g_txt;
static u32 g_len;
static de_mdns_event_fn g_fn;
static void *g_fn_user;

static de_result fb_browse(void *user, const char *type, de_mdns_event_fn fn, void *fn_user,
                           u64 *out_id) {
    (void)user, (void)type;
    g_fn = fn;
    g_fn_user = fn_user;
    *out_id = 1;
    return DE_OK;
}

static void fb_poll(void *user) {
    (void)user;
    const de_mdns_event found = {DE_MDNS_FOUND, "fuzz", "10.0.0.1:7", g_txt, g_len};
    g_fn(g_fn_user, &found);
    const de_mdns_event lost = {DE_MDNS_LOST, "fuzz", NULL, NULL, 0};
    g_fn(g_fn_user, &lost);
}

int LLVMFuzzerTestOneInput(const u8 *data, size_t size);
int LLVMFuzzerTestOneInput(const u8 *data, size_t size) {
    if (size < 1 || size > 4096)
        return 0;
    const u8 mode = data[0];
    const u8 *in = data + 1;
    const u32 n = (u32)(size - 1);
    if (mode == 0) {
        de_str v;
        const bool valid = de_mdns_txt_valid(in, n);
        if (de_mdns_txt_find(in, n, "g", &v) && (!valid || v.len > n))
            abort();
        de_session_lan_advert a, b;
        if (de_session_lan_advert_decode(in, n, &a) == DE_OK) {
            if (!a.protocol) /* encode writes 0 as the current version */
                a.protocol = DE_SESSION_PROTOCOL_VERSION;
            u8 txt[DE_MDNS_TXT_MAX];
            u32 len = 0;
            if (!valid || de_session_lan_advert_encode(&a, txt, sizeof txt, &len) != DE_OK ||
                de_session_lan_advert_decode(txt, len, &b) != DE_OK ||
                memcmp(&a, &b, sizeof a) != 0)
                abort();
        }
    } else if (mode == 1) {
        de_session_lan_request r;
        if (de_session_lan_request_decode(in, n, &r) == DE_OK) {
            u8 m[DE_SESSION_LAN_REQUEST_MAX];
            u32 len = 0;
            const de_result e =
                r.version == 2u
                    ? de_session_lan_request_encode_auth(r.address, r.player_name, r.sid, r.share,
                                                         m, sizeof m, &len)
                    : de_session_lan_request_encode(r.address, r.player_name, m, sizeof m, &len);
            if (e != DE_OK || len != n || memcmp(m, in, n) != 0)
                abort();
        }
    } else if (mode == 2) {
        g_txt = in;
        g_len = n;
        const de_mdns_backend fb = {.browse = fb_browse, .poll = fb_poll};
        const de_session_lan_browser_desc bd = {.mdns = fb};
        de_session_lan_browser *b = NULL;
        if (de_session_lan_browser_create(&bd, &b) == DE_OK) {
            de_session_lan_browser_poll(b);
            if (de_session_lan_browser_count(b) != 0)
                abort();
            de_session_lan_browser_destroy(b);
        }
    } else if (mode == 3) {
        de__session_lan_msg m;
        if (de__session_lan_msg_parse(in, n, &m)) {
            const u8 *end = in + n;
#define FZ_IN(p, len) ((p) >= in && (p) + (len) <= end)
            if (m.type != in[0] || (m.key && !FZ_IN(m.key, 32u)) ||
                (m.nonce && !FZ_IN(m.nonce, 24u)) || (m.tag && !FZ_IN(m.tag, 16u)) ||
                (m.body && !FZ_IN(m.body, m.body_len)) || m.body_len > DE__SESSION_LAN_BODY_MAX)
                abort();
#undef FZ_IN
        }
    }
    de_error_clear();
    return 0;
}
