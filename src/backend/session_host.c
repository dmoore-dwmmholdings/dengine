/* session_host.c: the generic, headless, authoritative session host (DENG-942, Disegno DBE-R16).
 *
 * The host keeps a table of sessions, a table of connections and the tickets it issued itself.
 * A connection is admitted only by a valid single-use join ticket in its first message; until
 * then nothing is sent to it, and anything else disconnects it (DBE-R16.AC1). Joined clients send
 * opaque action bytes, which reach the game only through the plug-in's apply(). After every
 * accepted action the host asks the plug-in for each seat's view and sends a seat the bytes of its
 * own view, and only when they changed: raw state never leaves the host (DBE-R18).
 *
 * A seat whose connection drops is held for the grace period; a new ticket for that seat resumes
 * it with the current view (DBE-R21.AC1). Past the grace period the session ends as abandoned
 * (bot hand-over is DENG-953).
 *
 * Tickets the host issues are 32 bytes from the OS CSPRNG; only their SHA-256 is kept. */
#include "backend_internal.h"

#include <dengine/de_session.h>

#include <string.h>

#define MSG_JOIN    1u
#define MSG_ACTION  2u
#define MSG_WELCOME 0x81u
#define MSG_VIEW    0x82u
#define MSG_REJECT  0x83u
#define MSG_END     0x84u

#define VIEW_HEADER 5u /* type + state_version */

typedef struct sh_seat {
    u64 conn;          /* 0 = no live connection */
    bool held;         /* someone joined this seat at some point */
    u32 away_ms;       /* time since the held seat's connection dropped */
    u8 *view;          /* last view sent to this seat */
    u32 view_size, view_cap;
    bool view_sent;
} sh_seat;

typedef struct sh_session {
    u32 id;
    const de_session_plugin_api *api;
    void *state;
    u32 seats;
    sh_seat *seat;
    u32 actions;
    u32 version;
    u8 seed[DE_SESSION_SEED_BYTES];
} sh_session;

typedef struct sh_conn {
    u64 conn;
    u32 session_id; /* 0 until joined */
    u32 seat;
} sh_conn;

typedef struct sh_ticket {
    u8 hash[32];
    u32 session_id, seat;
    u32 age_ms;
} sh_ticket;

struct de_session_host {
    const de_allocator *alloc;
    de_session_host_desc desc;
    sh_session **sessions; /* max_sessions slots */
    u32 session_count;
    u32 next_id;
    sh_conn *conns;
    u32 conn_count, conn_cap;
    sh_ticket *tickets;
    u32 ticket_count, ticket_cap;
    u8 *buf; /* outgoing message scratch */
    u32 buf_cap;
};

/* ---------- small helpers ---------- */

static void put_u16(u8 *p, u32 v) {
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}
static void put_u32(u8 *p, u32 v) {
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}
static u32 get_u32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static bool grow(const de_allocator *a, void **ptr, u32 *cap, u32 need, size_t elem) {
    if (need <= *cap)
        return true;
    u32 n = *cap ? *cap : 8u;
    while (n < need)
        n *= 2u;
    void *p = DE_REALLOC(a, *ptr, (size_t)*cap * elem, (size_t)n * elem, 16, DE_MEM_NET);
    if (!p)
        return false;
    *ptr = p;
    *cap = n;
    return true;
}

static sh_session *find_session(const de_session_host *h, u32 id) {
    if (!id)
        return NULL;
    for (u32 i = 0; i < h->desc.max_sessions; ++i)
        if (h->sessions[i] && h->sessions[i]->id == id)
            return h->sessions[i];
    return NULL;
}

static sh_conn *find_conn(de_session_host *h, u64 conn) {
    for (u32 i = 0; i < h->conn_count; ++i)
        if (h->conns[i].conn == conn)
            return &h->conns[i];
    return NULL;
}

static void remove_conn(de_session_host *h, u64 conn) {
    for (u32 i = 0; i < h->conn_count; ++i)
        if (h->conns[i].conn == conn) {
            h->conns[i] = h->conns[--h->conn_count];
            return;
        }
}

/* Host-initiated close: tell the transport, forget the connection, keep the seat held. */
static void kick(de_session_host *h, u64 conn) {
    sh_conn *c = find_conn(h, conn);
    if (c && c->session_id) {
        sh_session *s = find_session(h, c->session_id);
        if (s && c->seat < s->seats && s->seat[c->seat].conn == conn) {
            s->seat[c->seat].conn = 0;
            s->seat[c->seat].away_ms = 0;
        }
    }
    remove_conn(h, conn);
    if (h->desc.transport.disconnect)
        h->desc.transport.disconnect(h->desc.transport.user, conn);
}

static void send_msg(de_session_host *h, u64 conn, const u8 *data, u32 size) {
    if (!h->desc.transport.send ||
        h->desc.transport.send(h->desc.transport.user, conn, data, size) != DE_OK)
        kick(h, conn);
}

/* Writes seat's view at h->buf + VIEW_HEADER; returns its size, or U32 max on failure. */
static u32 render_view(de_session_host *h, sh_session *s, u32 seat) {
    for (;;) {
        u32 cap = h->buf_cap - VIEW_HEADER;
        u32 n = s->api->view(s->state, seat, h->buf + VIEW_HEADER, cap);
        if (n <= cap)
            return n;
        if (n > 0x7fffffffu - VIEW_HEADER ||
            !grow(h->alloc, (void **)&h->buf, &h->buf_cap, n + VIEW_HEADER, 1))
            return 0xffffffffu;
    }
}

/* Sends seat its view when it changed (or always, with `force`). */
static void send_view(de_session_host *h, sh_session *s, u32 seat, bool force) {
    sh_seat *st = &s->seat[seat];
    if (!st->conn)
        return;
    u32 n = render_view(h, s, seat);
    if (n == 0xffffffffu) {
        kick(h, st->conn);
        return;
    }
    const u8 *v = h->buf + VIEW_HEADER;
    if (!force && st->view_sent && st->view_size == n && memcmp(st->view, v, n) == 0)
        return;
    if (!grow(h->alloc, (void **)&st->view, &st->view_cap, n ? n : 1, 1)) {
        kick(h, st->conn);
        return;
    }
    if (n)
        memcpy(st->view, v, n);
    st->view_size = n;
    st->view_sent = true;
    h->buf[0] = (u8)MSG_VIEW;
    put_u32(h->buf + 1, s->version);
    send_msg(h, st->conn, h->buf, VIEW_HEADER + n);
}

static void broadcast_views(de_session_host *h, sh_session *s) {
    for (u32 i = 0; i < s->seats; ++i)
        send_view(h, s, i, false);
}

static void free_session(de_session_host *h, sh_session *s) {
    if (s->state)
        s->api->destroy(s->state);
    for (u32 i = 0; i < s->seats; ++i)
        if (s->seat[i].view)
            DE_FREE(h->alloc, s->seat[i].view, s->seat[i].view_cap);
    DE_FREE(h->alloc, s->seat, sizeof(sh_seat) * s->seats);
    memset(s->seed, 0, sizeof s->seed);
    DE_FREE(h->alloc, s, sizeof *s);
}

/* Ends a session: END to every connected seat, the report, then frees everything. */
static void end_session(de_session_host *h, sh_session *s, de_session_end_reason reason,
                        const i32 *scores) {
    i32 zero[DE_SESSION_SEATS_MAX] = {0};
    if (!scores)
        scores = zero;
    u32 size = 1u + 4u + 2u + 4u * s->seats;
    if (grow(h->alloc, (void **)&h->buf, &h->buf_cap, size, 1)) {
        h->buf[0] = (u8)MSG_END;
        put_u32(h->buf + 1, (u32)reason);
        put_u16(h->buf + 5, s->seats);
        for (u32 i = 0; i < s->seats; ++i)
            put_u32(h->buf + 7 + 4 * i, (u32)scores[i]);
        for (u32 i = 0; i < s->seats; ++i)
            if (s->seat[i].conn)
                send_msg(h, s->seat[i].conn, h->buf, size);
    }
    for (u32 i = 0; i < s->seats; ++i) {
        u64 conn = s->seat[i].conn;
        if (!conn)
            continue;
        s->seat[i].conn = 0;
        remove_conn(h, conn);
        if (h->desc.transport.disconnect)
            h->desc.transport.disconnect(h->desc.transport.user, conn);
    }
    if (h->desc.report) {
        de_session_report rep = {.session_id = s->id, .reason = reason, .seats = s->seats,
                                 .scores = scores, .actions = s->actions};
        h->desc.report(h->desc.report_user, &rep);
    }
    for (u32 i = 0; i < h->ticket_count;)
        if (h->tickets[i].session_id == s->id)
            h->tickets[i] = h->tickets[--h->ticket_count];
        else
            ++i;
    for (u32 i = 0; i < h->desc.max_sessions; ++i)
        if (h->sessions[i] == s) {
            h->sessions[i] = NULL;
            break;
        }
    --h->session_count;
    free_session(h, s);
}

/* ---------- host lifetime ---------- */

de_result de_session_host_create(const de_session_host_desc *desc, de_session_host **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL out");
    *out = NULL;
    de_session_host_desc d = desc ? *desc : (de_session_host_desc){0};
    if (!d.allocator)
        d.allocator = de_heap_allocator();
    if (!d.max_seats || d.max_seats > DE_SESSION_SEATS_MAX)
        d.max_seats = DE_SESSION_SEATS_MAX;
    if (!d.max_sessions)
        d.max_sessions = 1024u;
    if (!d.grace_ms)
        d.grace_ms = 120000u;
    if (!d.ticket_ttl_ms)
        d.ticket_ttl_ms = 60000u;
    if (d.mode == DE_SESSION_MODE_ONLINE && !d.check_ticket)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "online mode needs a ticket check");
    const de_allocator *a = d.allocator;
    de_session_host *h = DE_NEW(a, de_session_host, DE_MEM_NET);
    if (!h)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "session host");
    *h = (de_session_host){.alloc = a, .desc = d, .next_id = 1};
    h->sessions = (sh_session **)DE_ALLOC(a, sizeof(sh_session *) * d.max_sessions,
                                          DE_ALIGNOF(sh_session *), DE_MEM_NET);
    if (!h->sessions || !grow(a, (void **)&h->buf, &h->buf_cap, 1024u, 1)) {
        de_session_host_destroy(h);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "session host");
    }
    memset(h->sessions, 0, sizeof(sh_session *) * d.max_sessions);
    *out = h;
    return DE_OK;
}

void de_session_host_destroy(de_session_host *h) {
    if (!h)
        return;
    const de_allocator *a = h->alloc;
    if (h->sessions) {
        for (u32 i = 0; i < h->desc.max_sessions; ++i)
            if (h->sessions[i])
                free_session(h, h->sessions[i]);
        DE_FREE(a, h->sessions, sizeof(sh_session *) * h->desc.max_sessions);
    }
    if (h->conns)
        DE_FREE(a, h->conns, sizeof(sh_conn) * h->conn_cap);
    if (h->tickets) {
        memset(h->tickets, 0, sizeof(sh_ticket) * h->ticket_cap);
        DE_FREE(a, h->tickets, sizeof(sh_ticket) * h->ticket_cap);
    }
    if (h->buf)
        DE_FREE(a, h->buf, h->buf_cap);
    DE_FREE(a, h, sizeof *h);
}

/* ---------- sessions ---------- */

de_result de_session_create(de_session_host *h, const de_session_desc *desc, u32 *out_id) {
    if (!h || !desc || !desc->plugin || !out_id)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL host, desc, plug-in or out");
    *out_id = 0;
    const de_session_plugin_api *api = de_session_plugin_get_api(desc->plugin);
    if (desc->seats < api->min_seats || desc->seats > api->max_seats ||
        desc->seats > h->desc.max_seats)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "%u seats: plug-in '%s' allows %u..%u, the host at most %u", desc->seats,
                       api->name, api->min_seats, api->max_seats, h->desc.max_seats);
    if (h->session_count >= h->desc.max_sessions)
        return DE_FAIL(DE_ERR_BUSY, "host runs %u sessions already", h->session_count);
    sh_session *s = DE_NEW(h->alloc, sh_session, DE_MEM_NET);
    if (!s)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "session");
    *s = (sh_session){.api = api, .seats = desc->seats};
    s->seat = (sh_seat *)DE_ALLOC(h->alloc, sizeof(sh_seat) * desc->seats, DE_ALIGNOF(sh_seat),
                                  DE_MEM_NET);
    if (!s->seat) {
        DE_FREE(h->alloc, s, sizeof *s);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "session seats");
    }
    memset(s->seat, 0, sizeof(sh_seat) * desc->seats);
    de_result r = DE_OK;
    if (desc->seed)
        memcpy(s->seed, desc->seed, sizeof s->seed);
    else
        r = de__backend_random(s->seed, sizeof s->seed);
    if (r == DE_OK) {
        de_session_plugin_config cfg = {.seats = desc->seats, .data = desc->config,
                                        .size = desc->config ? desc->config_size : 0};
        s->state = api->create(&cfg, s->seed);
        if (!s->state)
            r = DE_FAIL(DE_ERR_INTERNAL, "plug-in '%s' create() failed", api->name);
    }
    if (r != DE_OK) {
        free_session(h, s);
        return r;
    }
    s->id = h->next_id++;
    if (!h->next_id)
        h->next_id = 1;
    for (u32 i = 0; i < h->desc.max_sessions; ++i)
        if (!h->sessions[i]) {
            h->sessions[i] = s;
            break;
        }
    ++h->session_count;
    *out_id = s->id;
    return DE_OK;
}

void de_session_close(de_session_host *h, u32 session_id) {
    sh_session *s = h ? find_session(h, session_id) : NULL;
    if (s)
        end_session(h, s, DE_SESSION_END_ABORTED, NULL);
}

de_result de_session_issue_ticket(de_session_host *h, u32 session_id, u32 seat,
                                  u8 out[DE_SESSION_TICKET_BYTES]) {
    if (!h || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL host or out");
    sh_session *s = find_session(h, session_id);
    if (!s)
        return DE_FAIL(DE_ERR_NOT_FOUND, "no session %u", session_id);
    if (seat >= s->seats)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "seat %u of %u", seat, s->seats);
    if (!grow(h->alloc, (void **)&h->tickets, &h->ticket_cap, h->ticket_count + 1,
              sizeof(sh_ticket)))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "ticket");
    de_result r = de__backend_random(out, DE_SESSION_TICKET_BYTES);
    if (r != DE_OK)
        return r;
    sh_ticket *t = &h->tickets[h->ticket_count++];
    de__sha256(out, DE_SESSION_TICKET_BYTES, t->hash);
    t->session_id = session_id;
    t->seat = seat;
    t->age_ms = 0;
    return DE_OK;
}

/* Uses up a host-issued ticket. Every entry is compared, so timing does not show which matched. */
static bool redeem_own(de_session_host *h, const u8 *ticket, u32 size, de_session_ticket_info *out) {
    if (size != DE_SESSION_TICKET_BYTES)
        return false;
    u8 hash[32];
    de__sha256(ticket, size, hash);
    u32 found = 0xffffffffu;
    for (u32 i = 0; i < h->ticket_count; ++i)
        if (de__ct_equal(h->tickets[i].hash, hash, sizeof hash))
            found = i;
    if (found == 0xffffffffu)
        return false;
    *out = (de_session_ticket_info){.session_id = h->tickets[found].session_id,
                                    .seat = h->tickets[found].seat};
    h->tickets[found] = h->tickets[--h->ticket_count];
    return true;
}

/* ---------- connections ---------- */

de_result de_session_host_on_connect(de_session_host *h, u64 conn) {
    if (!h || !conn)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL host or connection 0");
    if (find_conn(h, conn))
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, "connection %llu is open",
                       (unsigned long long)conn);
    if (!grow(h->alloc, (void **)&h->conns, &h->conn_cap, h->conn_count + 1, sizeof(sh_conn)))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "connection");
    h->conns[h->conn_count++] = (sh_conn){.conn = conn};
    return DE_OK;
}

static void on_join(de_session_host *h, sh_conn *c, const u8 *m, u32 size) {
    u64 conn = c->conn;
    if (size < 2 || m[1] == 0 || m[1] > DE_SESSION_TICKET_MAX || size != 2u + m[1]) {
        kick(h, conn);
        return;
    }
    de_session_ticket_info info = {0};
    bool ok = redeem_own(h, m + 2, m[1], &info);
    if (!ok && h->desc.check_ticket)
        ok = h->desc.check_ticket(h->desc.check_ticket_user, m + 2, m[1], &info) == DE_OK;
    sh_session *s = ok ? find_session(h, info.session_id) : NULL;
    if (!s || info.seat >= s->seats) {
        kick(h, conn);
        return;
    }
    sh_seat *st = &s->seat[info.seat];
    if (st->conn && st->conn != conn)
        kick(h, st->conn); /* a reconnect replaces a connection the transport has not dropped */
    c = find_conn(h, conn); /* kick() may have moved entries */
    if (!c)
        return;
    c->session_id = s->id;
    c->seat = info.seat;
    st->conn = conn;
    st->held = true;
    st->away_ms = 0;
    u8 w[1 + 1 + 2 + 2 + 4];
    w[0] = (u8)MSG_WELCOME;
    w[1] = (u8)DE_SESSION_PROTOCOL_VERSION;
    put_u16(w + 2, info.seat);
    put_u16(w + 4, s->seats);
    put_u32(w + 6, s->id);
    send_msg(h, conn, w, sizeof w);
    if (st->conn == conn)
        send_view(h, s, info.seat, true);
}

static void reject(de_session_host *h, u64 conn, u32 seq, de_session_reject why, u32 game) {
    u8 m[13];
    m[0] = (u8)MSG_REJECT;
    put_u32(m + 1, seq);
    put_u32(m + 5, (u32)why);
    put_u32(m + 9, game);
    send_msg(h, conn, m, sizeof m);
}

static void on_action(de_session_host *h, sh_conn *c, const u8 *m, u32 size) {
    u64 conn = c->conn;
    if (size < 5) {
        kick(h, conn);
        return;
    }
    u32 seq = get_u32(m + 1);
    sh_session *s = find_session(h, c->session_id);
    if (!s) {
        reject(h, conn, seq, DE_SESSION_REJECT_ENDED, 0);
        return;
    }
    u32 n = size - 5u;
    if (n > DE_SESSION_ACTION_MAX) {
        reject(h, conn, seq, DE_SESSION_REJECT_TOO_LARGE, 0);
        return;
    }
    de_session_plugin_result res;
    memset(&res, 0, sizeof res);
    res.timer_seat = DE_SESSION_NO_SEAT;
    s->api->apply(s->state, c->seat, m + 5, n, &res);
    if (res.status != DE_SESSION_APPLY_ACCEPTED) {
        reject(h, conn, seq, DE_SESSION_REJECT_RULES, res.reason);
        return;
    }
    ++s->actions;
    ++s->version;
    broadcast_views(h, s);
    if (res.ended)
        end_session(h, s, DE_SESSION_END_FINISHED, res.scores);
}

void de_session_host_on_message(de_session_host *h, u64 conn, const void *data, u32 size) {
    if (!h)
        return;
    sh_conn *c = find_conn(h, conn);
    if (!c)
        return;
    const u8 *m = (const u8 *)data;
    if (!m || size == 0) {
        kick(h, conn);
        return;
    }
    if (!c->session_id) {
        if (m[0] == MSG_JOIN)
            on_join(h, c, m, size);
        else
            kick(h, conn); /* nothing but a ticket before joining (DBE-R16.AC1) */
        return;
    }
    if (m[0] == MSG_ACTION)
        on_action(h, c, m, size);
    else
        kick(h, conn);
}

void de_session_host_on_disconnect(de_session_host *h, u64 conn) {
    if (!h)
        return;
    sh_conn *c = find_conn(h, conn);
    if (!c)
        return;
    sh_session *s = find_session(h, c->session_id);
    if (s && c->seat < s->seats && s->seat[c->seat].conn == conn) {
        s->seat[c->seat].conn = 0;
        s->seat[c->seat].away_ms = 0;
    }
    remove_conn(h, conn);
}

/* ---------- time ---------- */

void de_session_host_update(de_session_host *h, u32 dt_ms) {
    if (!h)
        return;
    for (u32 i = 0; i < h->ticket_count;) {
        sh_ticket *t = &h->tickets[i];
        t->age_ms = t->age_ms + dt_ms < t->age_ms ? 0xffffffffu : t->age_ms + dt_ms;
        if (t->age_ms >= h->desc.ticket_ttl_ms)
            h->tickets[i] = h->tickets[--h->ticket_count];
        else
            ++i;
    }
    for (u32 i = 0; i < h->desc.max_sessions; ++i) {
        sh_session *s = h->sessions[i];
        if (!s)
            continue;
        bool abandoned = false;
        for (u32 k = 0; k < s->seats; ++k) {
            sh_seat *st = &s->seat[k];
            if (!st->held || st->conn)
                continue;
            st->away_ms = st->away_ms + dt_ms < st->away_ms ? 0xffffffffu : st->away_ms + dt_ms;
            if (st->away_ms >= h->desc.grace_ms)
                abandoned = true;
        }
        if (abandoned) {
            end_session(h, s, DE_SESSION_END_ABANDONED, NULL);
            continue;
        }
        if (s->api->tick && dt_ms) {
            de_session_plugin_result res;
            memset(&res, 0, sizeof res);
            res.timer_seat = DE_SESSION_NO_SEAT;
            s->api->tick(s->state, dt_ms, &res);
            if (res.status == DE_SESSION_APPLY_ACCEPTED) {
                ++s->version;
                broadcast_views(h, s);
            }
            if (res.ended)
                end_session(h, s, DE_SESSION_END_FINISHED, res.scores);
        }
    }
}

/* ---------- queries ---------- */

de_result de_session_get_info(const de_session_host *h, u32 session_id, de_session_info *out) {
    if (!h || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL host or out");
    const sh_session *s = find_session(h, session_id);
    if (!s)
        return DE_FAIL(DE_ERR_NOT_FOUND, "no session %u", session_id);
    *out = (de_session_info){.seats = s->seats, .actions = s->actions,
                             .state_version = s->version};
    for (u32 i = 0; i < s->seats; ++i)
        out->connected += s->seat[i].conn ? 1u : 0u;
    return DE_OK;
}

u32 de_session_host_count(const de_session_host *h) {
    return h ? h->session_count : 0;
}
