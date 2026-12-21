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
 * it with the current view (DBE-R21.AC1). Past the grace period the session ends as abandoned or
 * a bot plays the seat, as the tenant's grace policy says (DBE-R21).
 *
 * Host services (DENG-953): WELCOME carries SHA-256 of the seed before any action and END reveals
 * the seed (DBE-R19). Every accepted action, whoever chose it (player, expired turn timer, bot),
 * goes through apply_action(), which writes it to the append-only input log before any view of it
 * leaves the host (DBE-R20); a log write that fails aborts the session. Per-seat turn timers come
 * from the plug-in's result and apply default_action exactly once when they expire (DBE-R21.AC2).
 *
 * Tickets the host issues are 32 bytes from the OS CSPRNG; only their SHA-256 is kept. */
#include "backend_internal.h"

#include <dengine/de_session.h>

#include <monocypher.h>

#include <string.h>
#include <time.h>

#define MSG_JOIN    1u
#define MSG_ACTION  2u
#define MSG_WELCOME 0x81u
#define MSG_NAMES   0x85u
#define MSG_VIEW    0x82u
#define MSG_REJECT  0x83u
#define MSG_END     0x84u

#define VIEW_HEADER 5u /* type + state_version */
#define WELCOME_SIZE (1u + 1u + 2u + 2u + 4u + DE_SESSION_HASH_BYTES)

#define LOG_HEADER 1u
#define LOG_ACTION 2u
#define LOG_TICK   3u
#define LOG_END    4u
#define LOG_CLOCK  5u

typedef struct sh_seat {
    u64 conn;          /* 0 = no live connection */
    bool held;         /* someone joined this seat at some point */
    u32 away_ms;       /* time since the held seat's connection dropped */
    u8 *view;          /* last view sent to this seat */
    u32 view_size, view_cap;
    bool view_sent;
    bool bot;          /* a bot plays this seat (grace policy BOT) */
    u32 timer_ms;      /* turn timer left; 0 = none */
    u8 name_len;       /* display name (DENG-1396); 0 = none */
    char name[DE_SESSION_SEAT_NAME_MAX];
} sh_seat;

typedef struct sh_session {
    u32 id;
    const de_session_plugin_api *api;
    void *state;
    u32 seats;
    sh_seat *seat;
    u32 actions;
    u32 version;
    u64 time_ms; /* session time */
    u32 clock_ms; /* session clock left (DENG-1091); 0 = none */
    bool log_failed;
    u8 seed[DE_SESSION_SEED_BYTES];
    u8 commitment[DE_SESSION_HASH_BYTES];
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

/* Open-addressing id index (DENG-1108): key -> value, value 0 = empty slot, so callers store
 * index + 1. Linear probing with backward-shift deletion (no tombstones). It only speeds up
 * lookups: the `sessions` and `conns` arrays stay the source of truth and keep their order, so
 * iteration, logging and replay are unchanged. */
typedef struct sh_idmap {
    u64 *keys;
    u32 *vals;
    u32 cap; /* power of two, or 0 before the first insert */
    u32 count;
} sh_idmap;

struct de_session_host {
    const de_allocator *alloc;
    de_session_host_desc desc;
    sh_session **sessions; /* max_sessions slots */
    u32 session_count;
    u32 next_id;
    sh_conn *conns;
    u32 conn_count, conn_cap;
    sh_idmap session_map; /* session id -> slot in `sessions` (DENG-1108) */
    sh_idmap conn_map;    /* connection id -> index in `conns` */
    sh_ticket *tickets;
    u32 ticket_count, ticket_cap;
    u8 *buf; /* outgoing message scratch */
    u32 buf_cap;
    u8 *rec; /* log record scratch */
    u32 rec_cap;
    u8 act[DE_SESSION_ACTION_MAX]; /* host-chosen action scratch (timers, bots) */
};

/* ---------- small helpers ---------- */

#define NAMES_MAX (DE_SESSION_SEATS_MAX * (1u + DE_SESSION_SEAT_NAME_MAX))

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
static void put_u64(u8 *p, u64 v) {
    put_u32(p, (u32)v);
    put_u32(p + 4, (u32)(v >> 32));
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

static u32 idmap_home(const sh_idmap *m, u64 key) {
    return (u32)((key * 0x9e3779b97f4a7c15ull) >> 32) & (m->cap - 1u);
}

/* Returns the stored value for key, or 0. */
static u32 idmap_get(const sh_idmap *m, u64 key) {
    if (!m->cap)
        return 0;
    for (u32 i = idmap_home(m, key);; i = (i + 1u) & (m->cap - 1u)) {
        if (!m->vals[i])
            return 0;
        if (m->keys[i] == key)
            return m->vals[i];
    }
}

static void idmap_free(const de_allocator *a, sh_idmap *m) {
    if (m->keys)
        DE_FREE(a, m->keys, sizeof(u64) * m->cap);
    if (m->vals)
        DE_FREE(a, m->vals, sizeof(u32) * m->cap);
    *m = (sh_idmap){0};
}

static void idmap_insert(sh_idmap *m, u64 key, u32 val) {
    u32 i = idmap_home(m, key);
    while (m->vals[i] && m->keys[i] != key)
        i = (i + 1u) & (m->cap - 1u);
    if (!m->vals[i])
        ++m->count;
    m->keys[i] = key;
    m->vals[i] = val;
}

/* Sets key to val (non-zero), growing the table to keep it at most half full. */
static bool idmap_put(const de_allocator *a, sh_idmap *m, u64 key, u32 val) {
    if ((m->count + 1u) * 2u > m->cap) {
        u32 n = m->cap ? m->cap * 2u : 16u;
        u64 *keys = (u64 *)DE_ALLOC(a, sizeof(u64) * n, DE_ALIGNOF(u64), DE_MEM_NET);
        u32 *vals = (u32 *)DE_ALLOC(a, sizeof(u32) * n, DE_ALIGNOF(u32), DE_MEM_NET);
        if (!keys || !vals) {
            if (keys)
                DE_FREE(a, keys, sizeof(u64) * n);
            if (vals)
                DE_FREE(a, vals, sizeof(u32) * n);
            return false;
        }
        memset(vals, 0, sizeof(u32) * n);
        sh_idmap old = *m;
        *m = (sh_idmap){.keys = keys, .vals = vals, .cap = n};
        for (u32 i = 0; i < old.cap; ++i)
            if (old.vals[i])
                idmap_insert(m, old.keys[i], old.vals[i]);
        idmap_free(a, &old);
    }
    idmap_insert(m, key, val);
    return true;
}

static void idmap_erase(sh_idmap *m, u64 key) {
    if (!m->cap)
        return;
    u32 mask = m->cap - 1u, i = idmap_home(m, key);
    while (m->vals[i] && m->keys[i] != key)
        i = (i + 1u) & mask;
    if (!m->vals[i])
        return;
    /* backward shift: pull later entries of the cluster into the hole */
    for (u32 j = i;;) {
        j = (j + 1u) & mask;
        if (!m->vals[j])
            break;
        u32 home = idmap_home(m, m->keys[j]);
        if (((j - home) & mask) >= ((j - i) & mask)) {
            m->keys[i] = m->keys[j];
            m->vals[i] = m->vals[j];
            i = j;
        }
    }
    m->vals[i] = 0;
    --m->count;
}

static sh_session *find_session(const de_session_host *h, u32 id) {
    if (!id)
        return NULL;
    u32 slot = idmap_get(&h->session_map, id);
    return slot ? h->sessions[slot - 1u] : NULL;
}

/* Writes the seat-name block (u8 len + bytes per seat) and returns its size; 0 and nothing written
 * when no seat has a name, so a session without names sends the old 42-byte WELCOME. */
static u32 put_names(const sh_session *s, u8 *out) {
    bool any = false;
    for (u32 i = 0; i < s->seats; ++i)
        any = any || s->seat[i].name_len;
    if (!any)
        return 0;
    u32 at = 0;
    for (u32 i = 0; i < s->seats; ++i) {
        out[at++] = s->seat[i].name_len;
        memcpy(out + at, s->seat[i].name, s->seat[i].name_len);
        at += s->seat[i].name_len;
    }
    return at;
}

static bool seat_name_ok(const char *p, size_t n) {
    if (n > DE_SESSION_SEAT_NAME_MAX)
        return false;
    for (size_t i = 0; i < n; ++i)
        if ((u8)p[i] < 0x20u || (u8)p[i] == 0x7Fu)
            return false;
    return de__utf8_valid(p, n);
}

static sh_conn *find_conn(de_session_host *h, u64 conn) {
    u32 idx = idmap_get(&h->conn_map, conn);
    return idx ? &h->conns[idx - 1u] : NULL;
}

static void remove_conn(de_session_host *h, u64 conn) {
    u32 idx = idmap_get(&h->conn_map, conn);
    if (!idx)
        return;
    idmap_erase(&h->conn_map, conn);
    u32 last = --h->conn_count;
    if (idx - 1u != last) {
        h->conns[idx - 1u] = h->conns[last]; /* the last entry moves into the hole */
        idmap_insert(&h->conn_map, h->conns[idx - 1u].conn, idx);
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

/* ---------- state hash and input log (DBE-R19, DBE-R20) ---------- */

static i64 now_unix_ms(const de_session_host *h) {
    return h->desc.clock ? h->desc.clock(h->desc.clock_user) : (i64)time(NULL) * 1000;
}

/* SHA-256 of snapshot(), using the log scratch. All zero when the snapshot cannot be taken. */
static void state_hash(de_session_host *h, const sh_session *s, u8 out[DE_SESSION_HASH_BYTES]) {
    memset(out, 0, DE_SESSION_HASH_BYTES);
    for (;;) {
        u32 n = s->api->snapshot(s->state, h->rec, h->rec_cap);
        if (n <= h->rec_cap) {
            de__sha256(h->rec, n, out);
            return;
        }
        if (n > 0x7fffffffu || !grow(h->alloc, (void **)&h->rec, &h->rec_cap, n, 1))
            return;
    }
}

/* Starts a record of `body` bytes in the log scratch; returns its body, or NULL on no memory. */
static u8 *log_begin(de_session_host *h, u32 body) {
    if (body > DE_SESSION_LOG_RECORD_MAX ||
        !grow(h->alloc, (void **)&h->rec, &h->rec_cap, body + 4u, 1))
        return NULL;
    put_u32(h->rec, body);
    return h->rec + 4;
}

/* Hands the record to the sink. A failure marks the session: it must end. */
static bool log_commit(de_session_host *h, sh_session *s, u32 body) {
    if (h->desc.log(h->desc.log_user, s->id, h->rec, body + 4u) == DE_OK)
        return true;
    s->log_failed = true;
    return false;
}

static u32 put_str8(u8 *p, const char *str) {
    u32 n = str ? (u32)strlen(str) : 0u;
    p[0] = (u8)n;
    if (n)
        memcpy(p + 1, str, n);
    return 1u + n;
}

static de_result log_header(de_session_host *h, sh_session *s, const de_session_desc *d) {
    const char *cv = d->content_version ? d->content_version : "";
    u32 cfg = d->config ? d->config_size : 0u;
    u32 body = 1u + 1u + 4u + 2u + DE_SESSION_HASH_BYTES + 8u + 3u + (u32)strlen(s->api->name) +
               (u32)strlen(s->api->version) + (u32)strlen(cv) + 4u;
    if (cfg > DE_SESSION_LOG_RECORD_MAX - body)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "config of %u bytes is too large to log", cfg);
    body += cfg;
    u8 *b = log_begin(h, body);
    if (!b)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "log header");
    b[0] = (u8)LOG_HEADER;
    b[1] = 1u;
    put_u32(b + 2, s->id);
    put_u16(b + 6, s->seats);
    memcpy(b + 8, s->commitment, DE_SESSION_HASH_BYTES);
    put_u64(b + 8 + DE_SESSION_HASH_BYTES, (u64)now_unix_ms(h));
    u32 at = 16u + DE_SESSION_HASH_BYTES;
    at += put_str8(b + at, s->api->name);
    at += put_str8(b + at, s->api->version);
    at += put_str8(b + at, cv);
    put_u32(b + at, cfg);
    if (cfg)
        memcpy(b + at + 4, d->config, cfg);
    if (!log_commit(h, s, body))
        return DE_FAIL(DE_ERR_IO, "the input log refused session %u", s->id);
    return DE_OK;
}

static bool log_action(de_session_host *h, sh_session *s, de_session_action_source src, u32 seat,
                       const u8 *action, u32 n) {
    u32 body = 24u + n;
    u8 *b = log_begin(h, body);
    if (!b) {
        s->log_failed = true;
        return false;
    }
    b[0] = (u8)LOG_ACTION;
    b[1] = (u8)src;
    put_u16(b + 2, seat);
    put_u32(b + 4, s->version);
    put_u64(b + 8, s->time_ms);
    put_u64(b + 16, (u64)now_unix_ms(h));
    if (n)
        memcpy(b + 24, action, n);
    return log_commit(h, s, body);
}

static bool log_tick(de_session_host *h, sh_session *s, u32 dt_ms) {
    u8 *b = log_begin(h, 13u);
    if (!b) {
        s->log_failed = true;
        return false;
    }
    b[0] = (u8)LOG_TICK;
    put_u32(b + 1, dt_ms);
    put_u64(b + 5, s->time_ms);
    return log_commit(h, s, 13u);
}

static bool log_clock(de_session_host *h, sh_session *s) {
    u8 *b = log_begin(h, 9u);
    if (!b) {
        s->log_failed = true;
        return false;
    }
    b[0] = (u8)LOG_CLOCK;
    put_u64(b + 1, s->time_ms);
    return log_commit(h, s, 9u);
}

static void log_end(de_session_host *h, sh_session *s, de_session_end_reason reason,
                    const i32 *scores, const u8 *hash) {
    u32 body = 1u + 4u + DE_SESSION_SEED_BYTES + DE_SESSION_HASH_BYTES + 2u + 4u * s->seats;
    u8 *b = log_begin(h, body);
    if (!b)
        return;
    b[0] = (u8)LOG_END;
    put_u32(b + 1, (u32)reason);
    memcpy(b + 5, s->seed, DE_SESSION_SEED_BYTES);
    memcpy(b + 5 + DE_SESSION_SEED_BYTES, hash, DE_SESSION_HASH_BYTES);
    u32 at = 5u + DE_SESSION_SEED_BYTES + DE_SESSION_HASH_BYTES;
    put_u16(b + at, s->seats);
    for (u32 i = 0; i < s->seats; ++i)
        put_u32(b + at + 2 + 4 * i, (u32)scores[i]);
    (void)log_commit(h, s, body);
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
    u8 hash[DE_SESSION_HASH_BYTES];
    state_hash(h, s, hash);
    if (h->desc.log && !s->log_failed)
        log_end(h, s, reason, scores, hash);
    u32 size = 1u + 4u + 2u + 4u * s->seats + DE_SESSION_SEED_BYTES;
    if (grow(h->alloc, (void **)&h->buf, &h->buf_cap, size, 1)) {
        h->buf[0] = (u8)MSG_END;
        put_u32(h->buf + 1, (u32)reason);
        put_u16(h->buf + 5, s->seats);
        for (u32 i = 0; i < s->seats; ++i)
            put_u32(h->buf + 7 + 4 * i, (u32)scores[i]);
        /* The game is over: reveal the seed so clients can check the commitment (DBE-R19). */
        memcpy(h->buf + 7 + 4 * s->seats, s->seed, DE_SESSION_SEED_BYTES);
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
                                 .scores = scores, .actions = s->actions, .seed = s->seed,
                                 .commitment = s->commitment, .final_state_hash = hash};
        h->desc.report(h->desc.report_user, &rep);
    }
    for (u32 i = 0; i < h->ticket_count;)
        if (h->tickets[i].session_id == s->id)
            h->tickets[i] = h->tickets[--h->ticket_count];
        else
            ++i;
    u32 slot = idmap_get(&h->session_map, s->id);
    if (slot && h->sessions[slot - 1u] == s) {
        h->sessions[slot - 1u] = NULL;
        idmap_erase(&h->session_map, s->id);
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
    idmap_free(a, &h->session_map);
    idmap_free(a, &h->conn_map);
    if (h->tickets) {
        memset(h->tickets, 0, sizeof(sh_ticket) * h->ticket_cap);
        DE_FREE(a, h->tickets, sizeof(sh_ticket) * h->ticket_cap);
    }
    if (h->buf)
        DE_FREE(a, h->buf, h->buf_cap);
    if (h->rec)
        DE_FREE(a, h->rec, h->rec_cap);
    DE_FREE(a, h, sizeof *h);
}

/* ---------- sessions ---------- */

static void take_timer(sh_session *s, const de_session_plugin_result *res);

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
    if (strlen(api->name) > 255u || strlen(api->version) > 255u ||
        (desc->content_version && strlen(desc->content_version) > 255u))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "plug-in name, plug-in version or content version over 255 bytes");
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
    if (r == DE_OK) {
        de_session_seed_commitment(s->seed, s->commitment);
        s->id = h->next_id++;
        if (!h->next_id)
            h->next_id = 1;
        if (h->desc.log)
            r = log_header(h, s, desc);
    }
    if (r != DE_OK) {
        free_session(h, s);
        return r;
    }
    if (api->on_started) {
        /* ABI 1.2 (DENG-1360): timers asked for at the start, read like those of apply() */
        de_session_plugin_result res;
        memset(&res, 0, sizeof res);
        res.timer_seat = DE_SESSION_NO_SEAT;
        api->on_started(s->state, &res);
        take_timer(s, &res);
    }
    for (u32 i = 0; i < h->desc.max_sessions; ++i)
        if (!h->sessions[i]) {
            if (!idmap_put(h->alloc, &h->session_map, s->id, i + 1u)) {
                free_session(h, s);
                return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "session index");
            }
            h->sessions[i] = s;
            break;
        }
    ++h->session_count;
    *out_id = s->id;
    return DE_OK;
}

de_result de_session_set_seat_name(de_session_host *h, u32 session_id, u32 seat,
                                   const char *utf8) {
    if (!h)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL host");
    sh_session *s = find_session(h, session_id);
    if (!s)
        return DE_FAIL(DE_ERR_NOT_FOUND, "no session %u", session_id);
    if (seat >= s->seats)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "seat %u of %u", seat, s->seats);
    const size_t n = utf8 ? strnlen(utf8, DE_SESSION_SEAT_NAME_MAX + 1u) : 0;
    if (!seat_name_ok(utf8, n))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "seat name: too long, not UTF-8 or has controls");
    s->seat[seat].name_len = (u8)n;
    if (n)
        memcpy(s->seat[seat].name, utf8, n);
    return DE_OK;
}

de_result de_session_announce_names(de_session_host *h, u32 session_id) {
    if (!h)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL host");
    sh_session *s = find_session(h, session_id);
    if (!s)
        return DE_FAIL(DE_ERR_NOT_FOUND, "no session %u", session_id);
    u8 m[1u + NAMES_MAX];
    m[0] = (u8)MSG_NAMES;
    const u32 n = put_names(s, m + 1);
    if (!n)
        return DE_OK;
    for (u32 i = 0; i < s->seats; ++i) {
        const u64 conn = s->seat[i].conn;
        if (conn)
            send_msg(h, conn, m, 1u + n); /* a failed send kicks that connection only */
    }
    return DE_OK;
}

/* ---------- client side: WELCOME and NAMES parsing ---------- */

/* Reads the name block at p (n bytes) into names; all-or-nothing. */
static bool names_read(const u8 *p, u32 n, u32 seats,
                       char names[DE_SESSION_SEATS_MAX][DE_SESSION_SEAT_NAME_MAX + 1]) {
    u32 at = 0;
    for (u32 i = 0; i < seats; ++i) {
        if (at >= n)
            return false;
        const u32 l = p[at++];
        if (l > DE_SESSION_SEAT_NAME_MAX || l > n - at ||
            !seat_name_ok((const char *)p + at, l))
            return false;
        memcpy(names[i], p + at, l);
        names[i][l] = '\0';
        at += l;
    }
    return at == n;
}

de_result de_session_welcome_parse(const void *msg, u32 size, de_session_welcome *out) {
    if (!msg || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL argument");
    const u8 *m = (const u8 *)msg;
    if (size < WELCOME_SIZE || m[0] != MSG_WELCOME)
        return DE_FAIL(DE_ERR_PARSE, "not a WELCOME message");
    const u32 seats = m[4] | ((u32)m[5] << 8);
    if (seats == 0 || seats > DE_SESSION_SEATS_MAX)
        return DE_FAIL(DE_ERR_PARSE, "WELCOME: bad seat count");
    de_session_welcome w;
    memset(&w, 0, sizeof w);
    w.protocol = m[1];
    w.seat = m[2] | ((u32)m[3] << 8);
    w.seats = seats;
    w.session_id = m[6] | ((u32)m[7] << 8) | ((u32)m[8] << 16) | ((u32)m[9] << 24);
    memcpy(w.commitment, m + 10, DE_SESSION_HASH_BYTES);
    if (w.seat >= seats)
        return DE_FAIL(DE_ERR_PARSE, "WELCOME: seat out of range");
    if (size > WELCOME_SIZE) {
        if (!names_read(m + WELCOME_SIZE, size - WELCOME_SIZE, seats, w.names))
            return DE_FAIL(DE_ERR_PARSE, "WELCOME: bad seat name block");
        w.has_names = true;
    }
    *out = w;
    return DE_OK;
}

de_result de_session_names_parse(const void *msg, u32 size, de_session_welcome *w) {
    if (!msg || !w)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL argument");
    const u8 *m = (const u8 *)msg;
    if (size < 2u || m[0] != MSG_NAMES)
        return DE_FAIL(DE_ERR_PARSE, "not a NAMES message");
    if (w->seats == 0 || w->seats > DE_SESSION_SEATS_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NAMES: w holds no parsed WELCOME");
    char tmp[DE_SESSION_SEATS_MAX][DE_SESSION_SEAT_NAME_MAX + 1];
    memset(tmp, 0, sizeof tmp);
    if (!names_read(m + 1, size - 1u, w->seats, tmp))
        return DE_FAIL(DE_ERR_PARSE, "NAMES: bad seat name block");
    memcpy(w->names, tmp, sizeof tmp);
    w->has_names = true;
    return DE_OK;
}

const char *de_session_welcome_seat_name(const de_session_welcome *w, u32 seat) {
    return (w && seat < w->seats && seat < DE_SESSION_SEATS_MAX) ? w->names[seat] : "";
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

/* Uses up a host-issued ticket, as its 32 bytes or as their 43-character base64url text (the form
 * the DENG-1105 ticket reply carries, DENG-1088). Every entry is compared, so timing does not show
 * which matched. */
static bool redeem_own(de_session_host *h, const u8 *ticket, u32 size, de_session_ticket_info *out) {
    if (size == DE_SESSION_TICKET_TEXT_BYTES) {
        u8 raw[DE_SESSION_TICKET_BYTES];
        size_t n = 0;
        bool ok = de__b64url_decode((de_str){(const char *)ticket, size}, raw, sizeof raw, &n) &&
                  n == DE_SESSION_TICKET_BYTES && redeem_own(h, raw, DE_SESSION_TICKET_BYTES, out);
        crypto_wipe(raw, sizeof raw);
        return ok;
    }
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
    if (!idmap_put(h->alloc, &h->conn_map, conn, h->conn_count + 1u))
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "connection index");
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
    st->bot = false; /* the player takes the seat back from the bot */
    u8 w[WELCOME_SIZE + NAMES_MAX];
    w[0] = (u8)MSG_WELCOME;
    w[1] = (u8)DE_SESSION_PROTOCOL_VERSION;
    put_u16(w + 2, info.seat);
    put_u16(w + 4, s->seats);
    put_u32(w + 6, s->id);
    /* The commitment comes before any view, so before any action can be seen (DBE-R19). */
    memcpy(w + 10, s->commitment, DE_SESSION_HASH_BYTES);
    send_msg(h, conn, w, WELCOME_SIZE + put_names(s, w + WELCOME_SIZE));
    if (st->conn == conn)
        send_view(h, s, info.seat, true);
}

typedef enum applied { APPLIED_REJECTED, APPLIED_OK, APPLIED_ENDED } applied;

static void take_timer(sh_session *s, const de_session_plugin_result *res) {
    if (res->timer_seat < s->seats)
        s->seat[res->timer_seat].timer_ms = res->timer_ms;
    if (res->clock_ms == DE_SESSION_CLOCK_CLEAR)
        s->clock_ms = 0;
    else if (res->clock_ms && s->api->clock)
        s->clock_ms = res->clock_ms;
}

/*
 * The one path by which an action changes a session, whoever chose it. The action is logged
 * before any view of it is sent; a log failure aborts the session. APPLIED_ENDED means `s` is freed.
 */
static applied apply_action(de_session_host *h, sh_session *s, u32 seat, const u8 *action, u32 n,
                            de_session_action_source src, de_session_plugin_result *res) {
    memset(res, 0, sizeof *res);
    res->timer_seat = DE_SESSION_NO_SEAT;
    s->api->apply(s->state, seat, action, n, res);
    if (res->status != DE_SESSION_APPLY_ACCEPTED)
        return APPLIED_REJECTED;
    if (h->desc.log && !log_action(h, s, src, seat, action, n)) {
        end_session(h, s, DE_SESSION_END_ABORTED, NULL);
        return APPLIED_ENDED;
    }
    ++s->actions;
    ++s->version;
    s->seat[seat].timer_ms = 0;
    take_timer(s, res);
    broadcast_views(h, s);
    if (res->ended) {
        end_session(h, s, DE_SESSION_END_FINISHED, res->scores);
        return APPLIED_ENDED;
    }
    return APPLIED_OK;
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
    if (apply_action(h, s, c->seat, m + 5, n, DE_SESSION_SOURCE_PLAYER, &res) ==
        APPLIED_REJECTED)
        reject(h, conn, seq, DE_SESSION_REJECT_RULES, res.reason);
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

static u32 add_sat(u32 a, u32 b) {
    return a + b < a ? 0xffffffffu : a + b;
}

/* Grace period: true when the session ended. */
static bool run_grace(de_session_host *h, sh_session *s, u32 dt_ms) {
    bool abandoned = false, human = false, bots = false;
    for (u32 k = 0; k < s->seats; ++k) {
        sh_seat *st = &s->seat[k];
        if (!st->held)
            continue;
        if (!st->conn && !st->bot) {
            st->away_ms = add_sat(st->away_ms, dt_ms);
            if (st->away_ms >= h->desc.grace_ms) {
                if (h->desc.grace_policy == DE_SESSION_GRACE_BOT)
                    st->bot = true;
                else
                    abandoned = true;
            }
        }
        if (st->bot)
            bots = true;
        else
            human = true; /* connected, or still within the grace period */
    }
    if (abandoned || (bots && !human)) {
        end_session(h, s, DE_SESSION_END_ABANDONED, NULL);
        return true;
    }
    return false;
}

/* Turn timers (DBE-R21.AC2): true when the session ended. A timer that expires applies
 * default_action once. Expiries are found first and applied after, so a timer that an earlier
 * default action sets, clears or restarts in this step is neither run down nor fired by it. */
static bool run_timers(de_session_host *h, sh_session *s, u32 dt_ms) {
    u8 due[DE_SESSION_SEATS_MAX];
    u32 due_count = 0;
    for (u32 k = 0; k < s->seats; ++k) {
        sh_seat *st = &s->seat[k];
        if (!st->timer_ms)
            continue;
        if (st->timer_ms > dt_ms) {
            st->timer_ms -= dt_ms;
            continue;
        }
        st->timer_ms = 0;
        due[due_count++] = (u8)k;
    }
    for (u32 i = 0; i < due_count; ++i) {
        u32 k = due[i];
        if (s->seat[k].timer_ms)
            continue; /* an earlier default action gave this seat a new timer */
        u32 n = s->api->default_action(s->state, k, h->act, (u32)sizeof h->act);
        if (n > sizeof h->act)
            continue;
        de_session_plugin_result res;
        if (apply_action(h, s, k, h->act, n, DE_SESSION_SOURCE_TIMER, &res) == APPLIED_ENDED)
            return true;
    }
    return false;
}

/* The session clock (DBE-R21): true when the session ended. An expiry is logged, then clock() runs
 * once; the clock stays stopped unless clock() starts it again. Replay calls clock() at the logged
 * point, so it needs no timer of its own. */
static bool run_clock(de_session_host *h, sh_session *s, u32 dt_ms) {
    if (!s->clock_ms)
        return false;
    if (s->clock_ms > dt_ms) {
        s->clock_ms -= dt_ms;
        return false;
    }
    s->clock_ms = 0;
    if (h->desc.log && !log_clock(h, s)) {
        end_session(h, s, DE_SESSION_END_ABORTED, NULL);
        return true;
    }
    de_session_plugin_result res;
    memset(&res, 0, sizeof res);
    res.timer_seat = DE_SESSION_NO_SEAT;
    s->api->clock(s->state, &res);
    take_timer(s, &res);
    if (res.status == DE_SESSION_APPLY_ACCEPTED) {
        ++s->version;
        broadcast_views(h, s);
    }
    if (res.ended) {
        end_session(h, s, DE_SESSION_END_FINISHED, res.scores);
        return true;
    }
    return false;
}

/* Bot seats (DBE-R21): true when the session ended. */
static bool run_bots(de_session_host *h, sh_session *s) {
    for (u32 k = 0; k < s->seats; ++k) {
        sh_seat *st = &s->seat[k];
        if (!st->bot)
            continue;
        bool turn = s->api->legal_moves ? s->api->legal_moves(s->state, k, h->act, 0) > 0
                                        : st->timer_ms > 0;
        if (!turn)
            continue;
        u32 cap = (u32)sizeof h->act;
        u32 n = s->api->bot_action
                    ? s->api->bot_action(s->state, k, h->desc.bot_level, h->act, cap)
                    : s->api->default_action(s->state, k, h->act, cap);
        if (n > cap)
            continue;
        de_session_plugin_result res;
        if (apply_action(h, s, k, h->act, n, DE_SESSION_SOURCE_BOT, &res) == APPLIED_ENDED)
            return true;
    }
    return false;
}

void de_session_host_update(de_session_host *h, u32 dt_ms) {
    if (!h)
        return;
    for (u32 i = 0; i < h->ticket_count;) {
        sh_ticket *t = &h->tickets[i];
        t->age_ms = add_sat(t->age_ms, dt_ms);
        if (t->age_ms >= h->desc.ticket_ttl_ms)
            h->tickets[i] = h->tickets[--h->ticket_count];
        else
            ++i;
    }
    for (u32 i = 0; i < h->desc.max_sessions; ++i) {
        sh_session *s = h->sessions[i];
        if (!s)
            continue;
        s->time_ms += dt_ms;
        if (run_grace(h, s, dt_ms) || run_timers(h, s, dt_ms) || run_clock(h, s, dt_ms) ||
            run_bots(h, s))
            continue;
        if (s->api->tick && dt_ms) {
            if (h->desc.log && !log_tick(h, s, dt_ms)) {
                end_session(h, s, DE_SESSION_END_ABORTED, NULL);
                continue;
            }
            de_session_plugin_result res;
            memset(&res, 0, sizeof res);
            res.timer_seat = DE_SESSION_NO_SEAT;
            s->api->tick(s->state, dt_ms, &res);
            take_timer(s, &res);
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
    out->time_ms = s->time_ms;
    out->clock_ms = s->clock_ms;
    for (u32 i = 0; i < s->seats; ++i) {
        out->connected += s->seat[i].conn ? 1u : 0u;
        out->bots += s->seat[i].bot ? 1u : 0u;
        out->timers += s->seat[i].timer_ms ? 1u : 0u;
    }
    return DE_OK;
}

de_result de_session_get_state_hash(const de_session_host *h, u32 session_id,
                                    u8 out[DE_SESSION_HASH_BYTES]) {
    if (!h || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "NULL host or out");
    const sh_session *s = find_session(h, session_id);
    if (!s)
        return DE_FAIL(DE_ERR_NOT_FOUND, "no session %u", session_id);
    state_hash((de_session_host *)h, s, out);
    return DE_OK;
}

u32 de_session_host_count(const de_session_host *h) {
    return h ? h->session_count : 0;
}

void de_session_seed_commitment(const u8 seed[DE_SESSION_SEED_BYTES],
                                u8 out[DE_SESSION_HASH_BYTES]) {
    static const char tag[] = "dengine.session.seed.v1";
    de__sha256_ctx c;
    de__sha256_init(&c);
    de__sha256_update(&c, tag, sizeof tag - 1);
    de__sha256_update(&c, seed, DE_SESSION_SEED_BYTES);
    de__sha256_final(&c, out);
}

/* ---------- endpoint (DENG-1087) ---------- */

static de_result ep_connect(void *user, u64 conn) {
    return de_session_host_on_connect((de_session_host *)user, conn);
}
static void ep_message(void *user, u64 conn, const void *data, u32 size) {
    de_session_host_on_message((de_session_host *)user, conn, data, size);
}
static void ep_disconnect(void *user, u64 conn) {
    de_session_host_on_disconnect((de_session_host *)user, conn);
}

de_session_endpoint de_session_host_endpoint(de_session_host *h) {
    return (de_session_endpoint){.on_connect = ep_connect, .on_message = ep_message,
                                 .on_disconnect = ep_disconnect, .user = h};
}
