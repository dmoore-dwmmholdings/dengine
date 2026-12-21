/* The headless session host, its plug-in ABI and the loopback transport (DENG-942, Disegno
 * DBE-R16, DBE-R17). The game is the count21 sample plug-in (count21_plugin.c).
 *
 * DBE-R16.AC1 no_ticket_gets_nothing, bad_ticket_gets_nothing
 * DBE-R16.AC2 shared_and_static_plugin_same_host (a non-card plug-in, two build forms, one host)
 * DBE-R16.AC3 idle_sessions_memory_budget
 * DBE-R17.AC1 abi_major_mismatch_refused, shared_bad_abi_refused
 * DBE-R17.AC2 snapshot_restore_same_views
 * Host services (DENG-953):
 * DBE-R18.AC1 capture_has_no_state_or_seed
 * DBE-R19.AC1 commitment_matches_revealed_seed
 * DBE-R19.AC2 log_replays_to_final_hash
 * DBE-R20.AC2 crash_cut_log_replays_to_last_action, file_log_survives_without_end
 * DBE-R21.AC1 reconnect_in_grace_resumes_same_view, bot_hands_seat_back
 * DBE-R21.AC2 expired_timer_applies_default_once, session_clock_expires_once_and_replays
 * (the session clock, DENG-1091)
 * DENG-1360 (ABI 1.2) start_timer_expires_without_actions,
 * start_timer_absent_without_config_or_for_older_abi
 * also: single-use and expiring tickets, rule rejections, seat cap, hidden views, reconnects,
 * abandonment, the finished-game report and LAN mode. */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS /* fopen: reads back the file-sink log */
#endif
#include <stddef.h>
#include <string.h>

#include <dengine/de_memory.h>
#include <dengine/de_session.h>

#include "de_test.h"

const de_session_plugin_api *count21_plugin_entry(void);

/* ---- wire helpers ---- */

static u32 rd32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u32 join_msg(u8 *out, const u8 *ticket, u32 size) {
    out[0] = 1;
    out[1] = (u8)size;
    memcpy(out + 2, ticket, size);
    return 2 + size;
}

static u32 action_msg(u8 *out, u32 seq, u8 amount) {
    out[0] = 2;
    out[1] = (u8)seq;
    out[2] = (u8)(seq >> 8);
    out[3] = (u8)(seq >> 16);
    out[4] = (u8)(seq >> 24);
    out[5] = amount;
    return 6;
}

/* ---- fixture ---- */

typedef struct reported {
    u32 count, session_id, seats, actions;
    de_session_end_reason reason;
    i32 scores[DE_SESSION_SEATS_MAX];
} reported;

typedef struct reported_hashes {
    u8 seed[DE_SESSION_SEED_BYTES], commitment[DE_SESSION_HASH_BYTES];
    u8 final_hash[DE_SESSION_HASH_BYTES];
} reported_hashes;

/* An in-memory input log: every record of every session, in order. */
typedef struct mem_log {
    u8 data[16384];
    u32 size, records;
    u32 fail_at; /* refuse record number fail_at (1-based); 0 = never */
} mem_log;

typedef struct fx {
    de_session_host *host;
    de_session_loopback *lb;
    de_session_plugin *plugin;
    reported rep;
    reported_hashes hashes;
    mem_log log;
} fx;

static u8 g_commitment[DE_SESSION_HASH_BYTES]; /* from the last WELCOME */

static de_result mem_log_write(void *user, u32 session_id, const void *record, u32 size) {
    mem_log *l = (mem_log *)user;
    (void)session_id;
    if (++l->records == l->fail_at || l->size + size > sizeof l->data)
        return DE_ERR_IO;
    memcpy(l->data + l->size, record, size);
    l->size += size;
    return DE_OK;
}

static i64 fixed_clock(void *user) {
    (void)user;
    return 1700000000000;
}

static const u8 k_seed[DE_SESSION_SEED_BYTES] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
                                                 12, 13, 14, 15, 16, 17};

static void on_report(void *user, const de_session_report *r) {
    fx *f = (fx *)user;
    reported *rep = &f->rep;
    rep->count++;
    rep->session_id = r->session_id;
    rep->seats = r->seats;
    rep->actions = r->actions;
    rep->reason = r->reason;
    reported_hashes *h = &f->hashes;
    memcpy(h->seed, r->seed, sizeof h->seed);
    memcpy(h->commitment, r->commitment, sizeof h->commitment);
    memcpy(h->final_hash, r->final_state_hash, sizeof h->final_hash);
    for (u32 i = 0; i < r->seats && i < DE_SESSION_SEATS_MAX; ++i)
        rep->scores[i] = r->scores[i];
}

/* Host options of the DENG-953 services; zero = the plain host. */
typedef struct fx_opts {
    bool log;
    de_session_grace_policy grace;
    u32 bot_level;
} fx_opts;

static void fx_open_with(fx *f, de_session_mode mode, u32 max_seats, const de_allocator *alloc,
                         const fx_opts *o) {
    memset(f, 0, sizeof *f);
    de_session_transport t;
    ASSERT_EQ(de_session_loopback_create(alloc, &f->lb, &t), DE_OK);
    de_session_host_desc d = {.allocator = alloc,
                              .mode = mode,
                              .transport = t,
                              .report = on_report,
                              .report_user = f,
                              .max_seats = max_seats,
                              .grace_ms = 5000,
                              .ticket_ttl_ms = 1000};
    if (o) {
        d.log = o->log ? mem_log_write : NULL;
        d.log_user = &f->log;
        d.grace_policy = o->grace;
        d.bot_level = o->bot_level;
        d.clock = fixed_clock;
    }
    ASSERT_EQ(de_session_host_create(&d, &f->host), DE_OK);
    de_session_loopback_bind(f->lb, f->host);
    ASSERT_EQ(de_session_plugin_from_entry(count21_plugin_entry, alloc, &f->plugin), DE_OK);
}

static void fx_open(fx *f, de_session_mode mode, u32 max_seats, const de_allocator *alloc) {
    fx_open_with(f, mode, max_seats, alloc, NULL);
}

static void fx_close(fx *f) {
    de_session_host_destroy(f->host);
    de_session_loopback_destroy(f->lb);
    de_session_plugin_unload(f->plugin);
}

static u32 start(fx *f, const de_session_plugin *p, u32 seats) {
    de_session_desc d = {.plugin = p ? p : f->plugin, .seats = seats, .seed = k_seed};
    u32 id = 0;
    ASSERT_EQ(de_session_create(f->host, &d, &id), DE_OK);
    ASSERT_NE(id, 0u);
    return id;
}

/* Connects and joins `seat`; checks WELCOME, then reads the first VIEW into `view` (20 bytes). */
static u64 join(fx *f, u32 sid, u32 seat, u8 *view) {
    u8 ticket[DE_SESSION_TICKET_BYTES], msg[128];
    ASSERT_EQ(de_session_issue_ticket(f->host, sid, seat, ticket), DE_OK);
    u64 c = 0;
    ASSERT_EQ(de_session_loopback_connect(f->lb, &c), DE_OK);
    ASSERT_EQ(de_session_loopback_send(f->lb, c, msg, join_msg(msg, ticket, sizeof ticket)),
              DE_OK);
    u32 n = de_session_loopback_recv(f->lb, c, msg, sizeof msg);
    ASSERT_EQ(n, 42u);
    ASSERT_EQ(msg[0], 0x81);
    ASSERT_EQ(msg[1], DE_SESSION_PROTOCOL_VERSION);
    ASSERT_EQ((u32)(msg[2] | (msg[3] << 8)), seat);
    ASSERT_EQ(rd32(msg + 6), sid);
    memcpy(g_commitment, msg + 10, sizeof g_commitment);
    n = de_session_loopback_recv(f->lb, c, msg, sizeof msg);
    ASSERT_EQ(n, 25u);
    ASSERT_EQ(msg[0], 0x82);
    if (view)
        memcpy(view, msg + 5, 20);
    return c;
}

/* Pops the next message; returns its size (0 when none). */
static u32 next(fx *f, u64 c, u8 *buf, u32 cap) {
    return de_session_loopback_recv(f->lb, c, buf, cap);
}

static void act(fx *f, u64 c, u32 seq, u8 amount) {
    u8 msg[8];
    ASSERT_EQ(de_session_loopback_send(f->lb, c, msg, action_msg(msg, seq, amount)), DE_OK);
}

/* ---- DBE-R16.AC1: nothing reaches a client before a valid ticket ---- */

TEST(session, no_ticket_gets_nothing) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    start(&f, NULL, 2);
    u64 c = 0;
    ASSERT_EQ(de_session_loopback_connect(f.lb, &c), DE_OK);
    act(&f, c, 1, 1); /* an action before JOIN */
    EXPECT_FALSE(de_session_loopback_is_open(f.lb, c));
    EXPECT_EQ(de_session_loopback_bytes_sent(f.lb, c), 0u);
    fx_close(&f);
}

TEST(session, bad_ticket_gets_nothing) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    u32 sid = start(&f, NULL, 2);
    u8 good[DE_SESSION_TICKET_BYTES], bad[DE_SESSION_TICKET_BYTES], msg[64];
    ASSERT_EQ(de_session_issue_ticket(f.host, sid, 0, good), DE_OK);
    memcpy(bad, good, sizeof bad);
    bad[5] ^= 0x40;
    u64 c = 0;
    ASSERT_EQ(de_session_loopback_connect(f.lb, &c), DE_OK);
    ASSERT_EQ(de_session_loopback_send(f.lb, c, msg, join_msg(msg, bad, sizeof bad)), DE_OK);
    EXPECT_FALSE(de_session_loopback_is_open(f.lb, c));
    EXPECT_EQ(de_session_loopback_bytes_sent(f.lb, c), 0u);
    /* malformed JOIN: length byte larger than the message */
    ASSERT_EQ(de_session_loopback_connect(f.lb, &c), DE_OK);
    u8 junk[3] = {1, 60, 0};
    ASSERT_EQ(de_session_loopback_send(f.lb, c, junk, sizeof junk), DE_OK);
    EXPECT_FALSE(de_session_loopback_is_open(f.lb, c));
    EXPECT_EQ(de_session_loopback_bytes_sent(f.lb, c), 0u);
    fx_close(&f);
}

TEST(session, ticket_single_use_and_expires) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    u32 sid = start(&f, NULL, 2);
    u8 t[DE_SESSION_TICKET_BYTES], msg[64];
    ASSERT_EQ(de_session_issue_ticket(f.host, sid, 0, t), DE_OK);
    u64 a = 0, b = 0;
    ASSERT_EQ(de_session_loopback_connect(f.lb, &a), DE_OK);
    ASSERT_EQ(de_session_loopback_send(f.lb, a, msg, join_msg(msg, t, sizeof t)), DE_OK);
    EXPECT_TRUE(de_session_loopback_is_open(f.lb, a));
    ASSERT_EQ(de_session_loopback_connect(f.lb, &b), DE_OK);
    ASSERT_EQ(de_session_loopback_send(f.lb, b, msg, join_msg(msg, t, sizeof t)), DE_OK);
    EXPECT_FALSE(de_session_loopback_is_open(f.lb, b)); /* used up */
    EXPECT_EQ(de_session_loopback_bytes_sent(f.lb, b), 0u);

    ASSERT_EQ(de_session_issue_ticket(f.host, sid, 1, t), DE_OK);
    de_session_host_update(f.host, 1500); /* ttl is 1000 ms */
    ASSERT_EQ(de_session_loopback_connect(f.lb, &b), DE_OK);
    ASSERT_EQ(de_session_loopback_send(f.lb, b, msg, join_msg(msg, t, sizeof t)), DE_OK);
    EXPECT_FALSE(de_session_loopback_is_open(f.lb, b)); /* expired */
    fx_close(&f);
}

/* ---- play ---- */

static de_session_plugin_api g_wide;
static const de_session_plugin_api *wide_entry(void) {
    return &g_wide;
}

TEST(session, views_hide_other_seats) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    u32 sid = start(&f, NULL, 3);
    u8 v0[20], v1[20], v2[20];
    join(&f, sid, 0, v0);
    join(&f, sid, 1, v1);
    join(&f, sid, 2, v2);
    EXPECT_EQ(rd32(v0 + 8), 0u);
    EXPECT_EQ(rd32(v1 + 8), 1u);
    EXPECT_EQ(rd32(v2 + 8), 2u);
    /* each view carries only its own secret; secrets differ by seat for this seed */
    u32 s0 = rd32(v0 + 12), s1 = rd32(v1 + 12), s2 = rd32(v2 + 12);
    EXPECT_TRUE(s0 >= 1 && s0 <= 100);
    EXPECT_TRUE(s0 != s1 || s1 != s2);
    de_session_info info;
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.connected, 3u);
    fx_close(&f);
}

TEST(session, illegal_action_rejected_without_change) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    u32 sid = start(&f, NULL, 2);
    u64 c0 = join(&f, sid, 0, NULL);
    u64 c1 = join(&f, sid, 1, NULL);
    u8 m[64];

    act(&f, c1, 7, 1); /* out of turn */
    ASSERT_EQ(next(&f, c1, m, sizeof m), 13u);
    EXPECT_EQ(m[0], 0x83);
    EXPECT_EQ(rd32(m + 1), 7u);
    EXPECT_EQ(rd32(m + 5), (u32)DE_SESSION_REJECT_RULES);
    EXPECT_EQ(rd32(m + 9), 1u);
    act(&f, c0, 8, 4); /* bad amount */
    ASSERT_EQ(next(&f, c0, m, sizeof m), 13u);
    EXPECT_EQ(rd32(m + 9), 2u);
    EXPECT_EQ(next(&f, c0, m, sizeof m), 0u); /* no view change broadcast */
    EXPECT_EQ(next(&f, c1, m, sizeof m), 0u);

    de_session_info info;
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.actions, 0u);
    EXPECT_EQ(info.state_version, 0u);

    act(&f, c0, 9, 3);
    ASSERT_EQ(next(&f, c0, m, sizeof m), 25u);
    EXPECT_EQ(m[0], 0x82);
    EXPECT_EQ(rd32(m + 5), 3u); /* counter */
    EXPECT_EQ(rd32(m + 9), 1u); /* seat 1 to move */
    ASSERT_EQ(next(&f, c1, m, sizeof m), 25u);
    EXPECT_EQ(rd32(m + 5), 3u);
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.actions, 1u);
    EXPECT_EQ(info.state_version, 1u);

    /* oversized action */
    static u8 big[DE_SESSION_ACTION_MAX + 16];
    memset(big, 0, sizeof big);
    big[0] = 2;
    ASSERT_EQ(de_session_loopback_send(f.lb, c1, big, sizeof big), DE_OK);
    ASSERT_EQ(next(&f, c1, m, sizeof m), 13u);
    EXPECT_EQ(rd32(m + 5), (u32)DE_SESSION_REJECT_TOO_LARGE);
    fx_close(&f);
}

TEST(session, finished_game_reports_scores) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    u32 sid = start(&f, NULL, 2);
    u64 c[2] = {join(&f, sid, 0, NULL), join(&f, sid, 1, NULL)};
    u8 m[64];
    u32 seat = 0, seq = 1, counter = 0;
    while (counter < 21) {
        act(&f, c[seat], seq++, 3);
        counter += 3;
        if (counter < 21) {
            ASSERT_EQ(next(&f, c[0], m, sizeof m), 25u);
            ASSERT_EQ(next(&f, c[1], m, sizeof m), 25u);
            seat ^= 1u;
        }
    }
    /* seat 0 played 3,9,15,21: it reached 21 and lost */
    EXPECT_EQ(f.rep.count, 1u);
    EXPECT_EQ(f.rep.session_id, sid);
    EXPECT_EQ(f.rep.reason, DE_SESSION_END_FINISHED);
    EXPECT_EQ(f.rep.seats, 2u);
    EXPECT_EQ(f.rep.actions, 7u);
    EXPECT_EQ(f.rep.scores[seat], -1);
    EXPECT_EQ(f.rep.scores[seat ^ 1u], 1);
    /* the last view, then END, then the connection closes */
    for (u32 i = 0; i < 2; ++i) {
        ASSERT_EQ(next(&f, c[i], m, sizeof m), 25u);
        EXPECT_EQ(rd32(m + 21), 1u); /* ended */
        ASSERT_EQ(next(&f, c[i], m, sizeof m), 47u);
        EXPECT_EQ(m[0], 0x84);
        EXPECT_EQ(rd32(m + 1), (u32)DE_SESSION_END_FINISHED);
        EXPECT_EQ((i32)rd32(m + 7 + 4 * seat), -1);
        EXPECT_FALSE(de_session_loopback_is_open(f.lb, c[i]));
    }
    de_session_info info;
    EXPECT_EQ(de_session_get_info(f.host, sid, &info), DE_ERR_NOT_FOUND);
    EXPECT_EQ(de_session_host_count(f.host), 0u);
    fx_close(&f);
}

TEST(session, seat_cap_refuses_thirteenth) {
    /* a plug-in table allowing 16 seats; the host's tenant cap is 12 */
    fx f;
    fx_open(&f, DE_SESSION_MODE_LAN, 12, NULL);
    g_wide = *count21_plugin_entry();
    g_wide.max_seats = 16;
    de_session_plugin *wide = NULL;
    ASSERT_EQ(de_session_plugin_from_entry(wide_entry, NULL, &wide), DE_OK);
    de_session_desc d = {.plugin = wide, .seats = 13, .seed = k_seed};
    u32 id = 0;
    EXPECT_EQ(de_session_create(f.host, &d, &id), DE_ERR_INVALID_ARGUMENT);
    d.plugin = f.plugin;
    d.seats = 1; /* below the plug-in's minimum */
    EXPECT_EQ(de_session_create(f.host, &d, &id), DE_ERR_INVALID_ARGUMENT);
    d.seats = 8;
    ASSERT_EQ(de_session_create(f.host, &d, &id), DE_OK);
    u8 t[DE_SESSION_TICKET_BYTES];
    EXPECT_NE(de_session_issue_ticket(f.host, id, 8, t), DE_OK); /* no 9th seat */
    de_session_plugin_unload(wide);
    fx_close(&f);
}

TEST(session, reconnect_in_grace_resumes_same_view) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    u32 sid = start(&f, NULL, 2);
    u8 before[20], after[20], m[64];
    u64 c0 = join(&f, sid, 0, NULL);
    u64 c1 = join(&f, sid, 1, NULL);
    act(&f, c0, 1, 2);
    ASSERT_EQ(next(&f, c0, m, sizeof m), 25u);
    ASSERT_EQ(next(&f, c1, m, sizeof m), 25u);
    memcpy(before, m + 5, 20);

    de_session_loopback_close(f.lb, c1);
    de_session_info info;
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.connected, 1u);
    de_session_host_update(f.host, 4000); /* inside the 5000 ms grace */
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);

    u64 c1b = join(&f, sid, 1, after);
    EXPECT_MEMEQ(before, after, 20);
    act(&f, c1b, 2, 1); /* the resumed seat can play */
    ASSERT_EQ(next(&f, c1b, m, sizeof m), 25u);
    EXPECT_EQ(rd32(m + 5), 3u);
    de_session_host_update(f.host, 4000); /* the away clock reset on rejoin */
    EXPECT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(f.rep.count, 0u);
    fx_close(&f);
}

TEST(session, grace_expiry_abandons) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    u32 sid = start(&f, NULL, 2);
    u64 c0 = join(&f, sid, 0, NULL);
    u64 c1 = join(&f, sid, 1, NULL);
    de_session_loopback_close(f.lb, c1);
    de_session_host_update(f.host, 3000);
    de_session_host_update(f.host, 3000);
    EXPECT_EQ(f.rep.count, 1u);
    EXPECT_EQ(f.rep.reason, DE_SESSION_END_ABANDONED);
    u8 m[64];
    ASSERT_EQ(next(&f, c0, m, sizeof m), 47u);
    EXPECT_EQ(m[0], 0x84);
    EXPECT_EQ(rd32(m + 1), (u32)DE_SESSION_END_ABANDONED);
    EXPECT_FALSE(de_session_loopback_is_open(f.lb, c0));
    EXPECT_EQ(de_session_host_count(f.host), 0u);
    fx_close(&f);
}

/* ---- DBE-R16.AC2: one host runs the shared-library build and the static build ---- */

TEST(session, shared_and_static_plugin_same_host) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    de_session_plugin *shared = NULL;
    ASSERT_EQ(de_session_plugin_load(COUNT21_PLUGIN_PATH, NULL, &shared), DE_OK);
    EXPECT_STREQ(de_session_plugin_get_api(shared)->name, "count21");
    u32 a = start(&f, NULL, 2);
    u32 b = start(&f, shared, 2);
    EXPECT_EQ(de_session_host_count(f.host), 2u);
    u8 va[20], vb[20], m[64];
    u64 ca = join(&f, a, 0, va);
    u64 cb = join(&f, b, 0, vb);
    EXPECT_MEMEQ(va, vb, 20); /* same seed, same game */
    act(&f, ca, 1, 2);
    act(&f, cb, 1, 2);
    ASSERT_EQ(next(&f, ca, m, sizeof m), 25u);
    memcpy(va, m + 5, 20);
    ASSERT_EQ(next(&f, cb, m, sizeof m), 25u);
    EXPECT_MEMEQ(va, m + 5, 20);
    de_session_close(f.host, b); /* states die before the library unloads */
    de_session_plugin_unload(shared);
    fx_close(&f);
}

/* ---- DBE-R16.AC3: 200 idle 4-seat sessions within 512 MB ---- */

typedef struct counting {
    size_t live, peak;
} counting;

static void *c_alloc(void *u, size_t size, size_t align, u32 tag) {
    const de_allocator *h = de_heap_allocator();
    void *p = h->alloc(h->user, size, align, tag);
    counting *c = (counting *)u;
    if (p) {
        c->live += size;
        if (c->live > c->peak)
            c->peak = c->live;
    }
    return p;
}
static void *c_realloc(void *u, void *ptr, size_t old_size, size_t new_size, size_t align,
                       u32 tag) {
    const de_allocator *h = de_heap_allocator();
    void *p = h->realloc(h->user, ptr, old_size, new_size, align, tag);
    counting *c = (counting *)u;
    if (p || new_size == 0) {
        c->live = c->live - old_size + new_size;
        if (c->live > c->peak)
            c->peak = c->live;
    }
    return p;
}
static void c_free(void *u, void *ptr, size_t size) {
    const de_allocator *h = de_heap_allocator();
    if (ptr)
        ((counting *)u)->live -= size;
    h->free(h->user, ptr, size);
}

TEST(session, idle_sessions_memory_budget) {
    counting cnt = {0};
    de_allocator a = {c_alloc, c_realloc, c_free, &cnt};
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, &a);
    for (u32 i = 0; i < 200; ++i) {
        u32 sid = start(&f, NULL, 4);
        for (u32 s = 0; s < 4; ++s)
            join(&f, sid, s, NULL);
    }
    EXPECT_EQ(de_session_host_count(f.host), 200u);
    de_session_host_update(f.host, 1000);
    /* host + transport bytes, plus the plug-in's own state (calloc'd, 160 bytes or less) */
    size_t total = cnt.peak + 200u * 160u;
    EXPECT_LT(total, (size_t)512u * 1024u * 1024u);
    EXPECT_LT(total, (size_t)8u * 1024u * 1024u); /* in practice far below the budget */
    fx_close(&f);
    EXPECT_EQ(cnt.live, (size_t)0);
}

/* ---- DENG-1109: the loopback transport reclaims closed, drained connections ---- */

static de_result null_connect(void *user, u64 conn) {
    (void)user;
    (void)conn;
    return DE_OK;
}
static void null_message(void *user, u64 conn, const void *data, u32 size) {
    (void)user;
    (void)conn;
    (void)data;
    (void)size;
}
static void null_disconnect(void *user, u64 conn) {
    (void)user;
    (void)conn;
}

static de_session_loopback *bare_loopback(const de_allocator *alloc, de_session_transport *t) {
    de_session_loopback *lb = NULL;
    ASSERT_EQ(de_session_loopback_create(alloc, &lb, t), DE_OK);
    de_session_endpoint ep = {null_connect, null_message, null_disconnect, NULL};
    de_session_loopback_bind_endpoint(lb, &ep);
    return lb;
}

TEST(session, loopback_stale_id_after_reuse_finds_nothing) {
    de_session_transport t;
    de_session_loopback *lb = bare_loopback(NULL, &t);
    u64 a = 0, b = 0, c = 0;
    ASSERT_EQ(de_session_loopback_connect(lb, &a), DE_OK);
    ASSERT_EQ(de_session_loopback_connect(lb, &b), DE_OK);
    EXPECT_EQ(a, 1u); /* ids still start at 1 and count up */
    EXPECT_EQ(b, 2u);
    de_session_loopback_close(lb, a);
    ASSERT_EQ(de_session_loopback_connect(lb, &c), DE_OK); /* takes a's slot */
    EXPECT_NE(c, a);
    EXPECT_TRUE(de_session_loopback_is_open(lb, c));
    EXPECT_FALSE(de_session_loopback_is_open(lb, a));
    EXPECT_NE(de_session_loopback_send(lb, a, "x", 1), DE_OK);
    EXPECT_EQ(de_session_loopback_bytes_sent(lb, a), 0u);
    de_session_loopback_close(lb, a); /* a stale close must not close c */
    EXPECT_TRUE(de_session_loopback_is_open(lb, c));
    EXPECT_TRUE(de_session_loopback_is_open(lb, b));
    EXPECT_EQ(t.send(t.user, a, "x", 1), DE_ERR_NETWORK);
    EXPECT_EQ(t.send(t.user, c, "x", 1), DE_OK);
    t.disconnect(t.user, a); /* nor must a stale disconnect */
    EXPECT_TRUE(de_session_loopback_is_open(lb, c));
    de_session_loopback_destroy(lb);
}

TEST(session, loopback_closed_connection_stays_until_drained) {
    de_session_transport t;
    de_session_loopback *lb = bare_loopback(NULL, &t);
    u64 a = 0, b = 0;
    u8 buf[8];
    ASSERT_EQ(de_session_loopback_connect(lb, &a), DE_OK);
    ASSERT_EQ(t.send(t.user, a, "hi", 2), DE_OK);
    t.disconnect(t.user, a); /* the host drops it with a message queued */
    EXPECT_FALSE(de_session_loopback_is_open(lb, a));
    EXPECT_EQ(de_session_loopback_bytes_sent(lb, a), 2u);
    ASSERT_EQ(de_session_loopback_connect(lb, &b), DE_OK); /* a's slot is not free yet */
    EXPECT_NE(b, a);
    EXPECT_EQ(de_session_loopback_recv(lb, a, buf, sizeof buf), 2u);
    EXPECT_EQ(de_session_loopback_recv(lb, a, buf, sizeof buf), 0u);
    u64 c = 0;
    ASSERT_EQ(de_session_loopback_connect(lb, &c), DE_OK); /* now it is reused */
    EXPECT_NE(c, a);
    EXPECT_NE(c, b);
    EXPECT_EQ((u32)c, (u32)a); /* same slot, new generation */
    de_session_loopback_destroy(lb);
}

TEST(session, loopback_table_stays_bounded_across_open_close_cycles) {
    counting cnt = {0};
    de_allocator a = {c_alloc, c_realloc, c_free, &cnt};
    de_session_transport t;
    de_session_loopback *lb = bare_loopback(&a, &t);
    u64 keep[4];
    for (u32 i = 0; i < 4; ++i)
        ASSERT_EQ(de_session_loopback_connect(lb, &keep[i]), DE_OK);
    for (u32 i = 0; i < 100000; ++i) {
        u64 c = 0;
        ASSERT_EQ(de_session_loopback_connect(lb, &c), DE_OK);
        if (i % 2u) {
            de_session_loopback_close(lb, c);
        } else {
            u8 m;
            ASSERT_EQ(t.send(t.user, c, "y", 1), DE_OK);
            t.disconnect(t.user, c);
            EXPECT_EQ(de_session_loopback_recv(lb, c, &m, 1), 1u);
        }
    }
    EXPECT_LT(cnt.peak, (size_t)4096); /* a handful of slots, not 100,000 */
    for (u32 i = 0; i < 4; ++i)
        EXPECT_TRUE(de_session_loopback_is_open(lb, keep[i]));
    de_session_loopback_destroy(lb);
    EXPECT_EQ(cnt.live, (size_t)0);
}

/* ---- DBE-R17: ABI checks and snapshot/restore ---- */

static de_session_plugin_api g_bad;
static const de_session_plugin_api *bad_entry(void) {
    return &g_bad;
}

TEST(session, abi_major_mismatch_refused) {
    g_bad = *count21_plugin_entry();
    g_bad.abi_major = DE_SESSION_PLUGIN_ABI_MAJOR + 1u;
    de_session_plugin *p = (de_session_plugin *)1;
    EXPECT_EQ(de_session_plugin_from_entry(bad_entry, NULL, &p), DE_ERR_VERSION_MISMATCH);
    EXPECT_TRUE(p == NULL);
    g_bad = *count21_plugin_entry();
    g_bad.struct_size = 16; /* a truncated table */
    EXPECT_EQ(de_session_plugin_from_entry(bad_entry, NULL, &p), DE_ERR_VERSION_MISMATCH);
    g_bad = *count21_plugin_entry();
    g_bad.apply = NULL;
    EXPECT_EQ(de_session_plugin_from_entry(bad_entry, NULL, &p), DE_ERR_INVALID_ARGUMENT);
    g_bad = *count21_plugin_entry();
    g_bad.max_seats = DE_SESSION_SEATS_MAX + 1u;
    EXPECT_EQ(de_session_plugin_from_entry(bad_entry, NULL, &p), DE_ERR_INVALID_ARGUMENT);
    /* a newer minor with a larger table is accepted */
    g_bad = *count21_plugin_entry();
    g_bad.abi_minor = DE_SESSION_PLUGIN_ABI_MINOR + 3u;
    ASSERT_EQ(de_session_plugin_from_entry(bad_entry, NULL, &p), DE_OK);
    de_session_plugin_unload(p);
}

TEST(session, shared_bad_abi_refused) {
    de_session_plugin *p = NULL;
    EXPECT_EQ(de_session_plugin_load(COUNT21_BAD_PLUGIN_PATH, NULL, &p), DE_ERR_VERSION_MISMATCH);
    EXPECT_TRUE(p == NULL);
    EXPECT_NE(de_session_plugin_load("/nonexistent/plugin.so", NULL, &p), DE_OK);
}

TEST(session, snapshot_restore_same_views) {
    const de_session_plugin_api *api = count21_plugin_entry();
    de_session_plugin_config cfg = {.seats = 3};
    void *s = api->create(&cfg, k_seed);
    ASSERT_TRUE(s != NULL);
    de_session_plugin_result r;
    u8 a1 = 2, a2 = 3;
    memset(&r, 0, sizeof r);
    api->apply(s, 0, &a1, 1, &r);
    EXPECT_EQ(r.status, (u32)DE_SESSION_APPLY_ACCEPTED);
    memset(&r, 0, sizeof r);
    api->apply(s, 1, &a2, 1, &r);
    u8 snap[256];
    u32 n = api->snapshot(s, snap, 4); /* too small: reports the size it needs */
    ASSERT_GT(n, 4u);
    ASSERT_EQ(api->snapshot(s, snap, sizeof snap), n);
    void *t = api->restore(snap, n);
    ASSERT_TRUE(t != NULL);
    for (u32 seat = 0; seat < 3; ++seat) {
        u8 v1[32], v2[32];
        u32 n1 = api->view(s, seat, v1, sizeof v1), n2 = api->view(t, seat, v2, sizeof v2);
        ASSERT_EQ(n1, n2);
        EXPECT_MEMEQ(v1, v2, n1);
    }
    EXPECT_TRUE(api->restore(snap, n - 1) == NULL); /* corrupt size */
    api->destroy(s);
    api->destroy(t);
}

/* ---- LAN mode: the host device plays too, over the same host code ---- */

TEST(session, lan_mode_plays) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LAN, 12, NULL);
    u32 sid = start(&f, NULL, 2);
    u64 host_player = join(&f, sid, 0, NULL);
    u64 guest = join(&f, sid, 1, NULL);
    u8 m[64];
    act(&f, host_player, 1, 1);
    ASSERT_EQ(next(&f, guest, m, sizeof m), 25u);
    EXPECT_EQ(rd32(m + 5), 1u);
    act(&f, guest, 1, 3);
    ASSERT_EQ(next(&f, host_player, m, sizeof m), 25u);
    ASSERT_EQ(next(&f, host_player, m, sizeof m), 25u);
    EXPECT_EQ(rd32(m + 5), 4u);
    /* LAN mode without a ticket callback still refuses unknown tickets */
    u8 junk[DE_SESSION_TICKET_BYTES] = {0}, msg[64];
    u64 c = 0;
    ASSERT_EQ(de_session_loopback_connect(f.lb, &c), DE_OK);
    ASSERT_EQ(de_session_loopback_send(f.lb, c, msg, join_msg(msg, junk, sizeof junk)), DE_OK);
    EXPECT_FALSE(de_session_loopback_is_open(f.lb, c));
    fx_close(&f);
}

TEST(session, online_needs_ticket_check) {
    de_session_transport t = {0};
    de_session_loopback *lb = NULL;
    ASSERT_EQ(de_session_loopback_create(NULL, &lb, &t), DE_OK);
    de_session_host_desc d = {.mode = DE_SESSION_MODE_ONLINE, .transport = t};
    de_session_host *h = NULL;
    EXPECT_EQ(de_session_host_create(&d, &h), DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(h == NULL);
    de_session_loopback_destroy(lb);
}

/* ---- DENG-953 host services ---- */

/* Everything the clients received, for the capture checks. */
typedef struct capture {
    u8 data[8192];
    u32 size;
} capture;

/* Pops every pending message of `c` into `cap` (when given); returns how many. */
static u32 drain(fx *f, u64 c, capture *cap) {
    u8 m[128];
    u32 count = 0, n;
    while ((n = next(f, c, m, sizeof m)) != 0) {
        if (cap && cap->size + n <= sizeof cap->data) {
            memcpy(cap->data + cap->size, m, n);
            cap->size += n;
        }
        ++count;
    }
    return count;
}

static bool contains(const u8 *hay, u32 n, const u8 *needle, u32 k) {
    for (u32 i = 0; i + k <= n; ++i)
        if (memcmp(hay + i, needle, k) == 0)
            return true;
    return false;
}

/* Two seats play 3 each turn until seat 0 reaches 21 (7 actions). */
static void play_out(fx *f, u64 c[2], capture *cap) {
    u32 seat = 0, seq = 1, counter = 0;
    while (counter < 21) {
        act(f, c[seat], seq++, 3);
        counter += 3;
        if (counter < 21) {
            drain(f, c[0], cap);
            drain(f, c[1], cap);
            seat ^= 1u;
        }
    }
}

TEST(session, commitment_matches_revealed_seed) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    u32 sid = start(&f, NULL, 2);
    u64 c[2] = {join(&f, sid, 0, NULL), join(&f, sid, 1, NULL)};
    u8 commitment[DE_SESSION_HASH_BYTES];
    memcpy(commitment, g_commitment, sizeof commitment); /* sent before any action */
    play_out(&f, c, NULL);
    u8 m[128];
    ASSERT_EQ(next(&f, c[0], m, sizeof m), 25u);
    ASSERT_EQ(next(&f, c[0], m, sizeof m), 47u);
    ASSERT_EQ(m[0], 0x84);
    const u8 *seed = m + 7 + 4 * 2;
    EXPECT_MEMEQ(seed, k_seed, DE_SESSION_SEED_BYTES);
    u8 check[DE_SESSION_HASH_BYTES];
    de_session_seed_commitment(seed, check);
    EXPECT_MEMEQ(check, commitment, DE_SESSION_HASH_BYTES);
    EXPECT_MEMEQ(f.hashes.commitment, commitment, DE_SESSION_HASH_BYTES);
    EXPECT_MEMEQ(f.hashes.seed, k_seed, DE_SESSION_SEED_BYTES);
    /* another seed gives another commitment */
    u8 other[DE_SESSION_SEED_BYTES] = {9};
    de_session_seed_commitment(other, check);
    EXPECT_FALSE(memcmp(check, commitment, DE_SESSION_HASH_BYTES) == 0);
    fx_close(&f);
}

TEST(session, capture_has_no_state_or_seed) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    u32 sid = start(&f, NULL, 2);
    capture cap = {0};
    u8 v[20];
    u64 c[2] = {join(&f, sid, 0, v), join(&f, sid, 1, NULL)};
    u8 snap[64];
    const de_session_plugin_api *api = de_session_plugin_get_api(f.plugin);
    de_session_plugin_config cfg = {.seats = 2};
    void *st = api->create(&cfg, k_seed);
    ASSERT_TRUE(st != NULL);
    u32 sn = api->snapshot(st, snap, sizeof snap);
    api->destroy(st);
    act(&f, c[0], 1, 2);
    drain(&f, c[0], &cap);
    drain(&f, c[1], &cap);
    act(&f, c[1], 1, 1);
    drain(&f, c[0], &cap);
    drain(&f, c[1], &cap);
    ASSERT_GT(cap.size, 0u);
    EXPECT_FALSE(contains(cap.data, cap.size, k_seed, DE_SESSION_SEED_BYTES));
    EXPECT_FALSE(contains(cap.data, cap.size, snap, sn));
    EXPECT_FALSE(contains(cap.data, cap.size, snap + 16, 8)); /* both secrets together */
    fx_close(&f);
}

TEST(session, log_replays_to_final_hash) {
    fx f;
    fx_opts o = {.log = true};
    fx_open_with(&f, DE_SESSION_MODE_LOCAL, 0, NULL, &o);
    u32 sid = start(&f, NULL, 2);
    u64 c[2] = {join(&f, sid, 0, NULL), join(&f, sid, 1, NULL)};
    act(&f, c[0], 1, 2);
    de_session_host_update(f.host, 30000); /* seat 1 times out: default action 1 */
    drain(&f, c[0], NULL);
    drain(&f, c[1], NULL);
    u32 seq = 2, counter = 3, seat = 0;
    while (counter < 21) {
        act(&f, c[seat], seq++, 3);
        counter += 3;
        drain(&f, c[0], NULL);
        drain(&f, c[1], NULL);
        seat ^= 1u;
    }
    ASSERT_EQ(f.rep.count, 1u);
    EXPECT_EQ(f.rep.actions, 8u);
    ASSERT_GT(f.log.size, 0u);

    de_session_replay_result r;
    ASSERT_EQ(de_session_replay(f.plugin, f.log.data, f.log.size, NULL, &r), DE_OK);
    EXPECT_TRUE(r.ended);
    EXPECT_FALSE(r.truncated);
    EXPECT_EQ(r.session_id, sid);
    EXPECT_EQ(r.seats, 2u);
    EXPECT_EQ(r.actions, 8u);
    EXPECT_EQ(r.reason, DE_SESSION_END_FINISHED);
    EXPECT_MEMEQ(r.final_state_hash, f.hashes.final_hash, DE_SESSION_HASH_BYTES);
    EXPECT_MEMEQ(r.commitment, f.hashes.commitment, DE_SESSION_HASH_BYTES);
    ASSERT_EQ(de_session_replay(f.plugin, f.log.data, f.log.size, k_seed, &r), DE_OK);

    /* the seed must match the commitment */
    u8 wrong[DE_SESSION_SEED_BYTES] = {7};
    EXPECT_EQ(de_session_replay(f.plugin, f.log.data, f.log.size, wrong, &r),
              DE_ERR_VERSION_MISMATCH);
    /* a changed action no longer replays */
    static u8 bad[sizeof f.log.data];
    memcpy(bad, f.log.data, f.log.size);
    u32 first = rd32(bad); /* the header record */
    ASSERT_EQ(bad[4 + first + 4], 2u); /* the first ACTION */
    bad[4 + first + 4 + 24] = 9;
    EXPECT_EQ(de_session_replay(f.plugin, bad, f.log.size, NULL, &r), DE_ERR_INTERNAL);
    /* another plug-in version is refused */
    g_wide = *count21_plugin_entry();
    g_wide.version = "2.0.0";
    de_session_plugin *v2 = NULL;
    ASSERT_EQ(de_session_plugin_from_entry(wide_entry, NULL, &v2), DE_OK);
    EXPECT_EQ(de_session_replay(v2, f.log.data, f.log.size, NULL, &r), DE_ERR_VERSION_MISMATCH);
    de_session_plugin_unload(v2);
    fx_close(&f);
}

TEST(session, crash_cut_log_replays_to_last_action) {
    fx f;
    fx_opts o = {.log = true};
    fx_open_with(&f, DE_SESSION_MODE_LOCAL, 0, NULL, &o);
    u32 sid = start(&f, NULL, 2);
    u64 c[2] = {join(&f, sid, 0, NULL), join(&f, sid, 1, NULL)};
    act(&f, c[0], 1, 1);
    act(&f, c[1], 1, 2);
    act(&f, c[0], 2, 3);
    u8 live[DE_SESSION_HASH_BYTES];
    ASSERT_EQ(de_session_get_state_hash(f.host, sid, live), DE_OK);
    /* "crash": the host is gone, only the log and the seed (kept by the operator) remain */
    de_session_replay_result r;
    ASSERT_EQ(de_session_replay(f.plugin, f.log.data, f.log.size, k_seed, &r), DE_OK);
    EXPECT_FALSE(r.ended);
    EXPECT_FALSE(r.truncated);
    EXPECT_EQ(r.actions, 3u);
    EXPECT_MEMEQ(r.final_state_hash, live, DE_SESSION_HASH_BYTES);
    /* without END there is no revealed seed */
    EXPECT_EQ(de_session_replay(f.plugin, f.log.data, f.log.size, NULL, &r),
              DE_ERR_INVALID_ARGUMENT);
    /* a record cut in half by the crash: everything before it still replays */
    for (u32 cut = 1; cut < 4 + 25; ++cut) {
        ASSERT_EQ(de_session_replay(f.plugin, f.log.data, f.log.size - cut, k_seed, &r), DE_OK);
        EXPECT_TRUE(r.truncated);
        EXPECT_EQ(r.actions, 2u);
    }
    fx_close(&f);
}

TEST(session, log_failure_aborts_session) {
    fx f;
    fx_opts o = {.log = true};
    fx_open_with(&f, DE_SESSION_MODE_LOCAL, 0, NULL, &o);
    f.log.fail_at = 1;
    de_session_desc d = {.plugin = f.plugin, .seats = 2, .seed = k_seed};
    u32 id = 0;
    EXPECT_EQ(de_session_create(f.host, &d, &id), DE_ERR_IO); /* no header, no session */
    EXPECT_EQ(de_session_host_count(f.host), 0u);
    f.log.fail_at = 3; /* header 2, then the first action fails */
    u32 sid = start(&f, NULL, 2);
    u64 c[2] = {join(&f, sid, 0, NULL), join(&f, sid, 1, NULL)};
    act(&f, c[0], 1, 1);
    EXPECT_EQ(f.rep.count, 1u);
    EXPECT_EQ(f.rep.reason, DE_SESSION_END_ABORTED);
    u8 m[128];
    ASSERT_EQ(next(&f, c[1], m, sizeof m), 47u); /* END, and no view of the unlogged action */
    EXPECT_EQ(m[0], 0x84);
    fx_close(&f);
}

TEST(session, expired_timer_applies_default_once) {
    fx f;
    fx_opts o = {.log = true};
    fx_open_with(&f, DE_SESSION_MODE_LOCAL, 0, NULL, &o);
    u32 sid = start(&f, NULL, 2);
    u64 c[2] = {join(&f, sid, 0, NULL), join(&f, sid, 1, NULL)};
    de_session_info info;
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.timers, 0u);
    act(&f, c[0], 1, 2); /* seat 1 now has 30 s */
    EXPECT_EQ(drain(&f, c[1], NULL), 1u);
    drain(&f, c[0], NULL);
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.timers, 1u);
    de_session_host_update(f.host, 29999);
    EXPECT_EQ(drain(&f, c[1], NULL), 0u);
    de_session_host_update(f.host, 1); /* expires: default action (1) for seat 1 */
    u8 m[128];
    ASSERT_EQ(next(&f, c[1], m, sizeof m), 25u);
    EXPECT_EQ(rd32(m + 5), 3u); /* counter 2 + 1 */
    EXPECT_EQ(rd32(m + 9), 0u); /* seat 0 to move */
    EXPECT_EQ(drain(&f, c[1], NULL), 0u);
    drain(&f, c[0], NULL);
    de_session_host_update(f.host, 0);
    de_session_host_update(f.host, 1000);
    EXPECT_EQ(drain(&f, c[1], NULL), 0u); /* applied once only */
    /* a seat that acts in time stops its own timer: seat 0's timer started at the expiry */
    act(&f, c[0], 2, 1);
    drain(&f, c[0], NULL);
    drain(&f, c[1], NULL);
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.timers, 1u); /* only seat 1's new one */
    EXPECT_EQ(info.actions, 3u);
    EXPECT_EQ(info.time_ms, 31000u);
    /* the log tells the timer's action from the players' */
    u32 at = rd32(f.log.data) + 4u, sources[3], k = 0;
    while (at < f.log.size && k < 3) {
        if (f.log.data[at + 4] == 2u)
            sources[k++] = f.log.data[at + 5];
        at += rd32(f.log.data + at) + 4u;
    }
    ASSERT_EQ(k, 3u);
    EXPECT_EQ(sources[0], (u32)DE_SESSION_SOURCE_PLAYER);
    EXPECT_EQ(sources[1], (u32)DE_SESSION_SOURCE_TIMER);
    EXPECT_EQ(sources[2], (u32)DE_SESSION_SOURCE_PLAYER);
    fx_close(&f);
}

TEST(session, session_clock_expires_once_and_replays) {
    fx f;
    fx_opts o = {.log = true};
    fx_open_with(&f, DE_SESSION_MODE_LOCAL, 0, NULL, &o);
    const u8 cfg = 1; /* count21 runs a 90 s round clock */
    de_session_desc d = {.plugin = f.plugin, .seats = 2, .seed = k_seed, .config = &cfg,
                         .config_size = 1};
    u32 sid = 0;
    ASSERT_EQ(de_session_create(f.host, &d, &sid), DE_OK);
    u64 c[2] = {join(&f, sid, 0, NULL), join(&f, sid, 1, NULL)};
    de_session_info info;
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.clock_ms, 0u);
    act(&f, c[0], 1, 1); /* the first action starts the clock; the seat timers are separate */
    drain(&f, c[0], NULL);
    drain(&f, c[1], NULL);
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.clock_ms, 90000u);
    EXPECT_EQ(info.timers, 1u);
    de_session_host_update(f.host, 30000); /* seat 1's turn timer fires; the clock keeps running */
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.clock_ms, 60000u);
    EXPECT_EQ(info.actions, 2u);
    de_session_host_update(f.host, 59999);
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.clock_ms, 1u);
    EXPECT_EQ(f.rep.count, 0u);
    de_session_host_update(f.host, 1); /* the clock expires: the game ends */
    ASSERT_EQ(f.rep.count, 1u);
    EXPECT_EQ(f.rep.reason, DE_SESSION_END_FINISHED);
    de_session_host_update(f.host, 100000);
    EXPECT_EQ(f.rep.count, 1u); /* once only */
    u32 clocks = 0, at = 0;
    while (at < f.log.size) {
        if (f.log.data[at + 4] == 5u)
            ++clocks;
        at += rd32(f.log.data + at) + 4u;
    }
    EXPECT_EQ(clocks, 1u);
    de_session_replay_result r;
    ASSERT_EQ(de_session_replay(f.plugin, f.log.data, f.log.size, NULL, &r), DE_OK);
    EXPECT_TRUE(r.ended);
    EXPECT_EQ(r.clocks, 1u);
    EXPECT_MEMEQ(r.final_state_hash, f.hashes.final_hash, DE_SESSION_HASH_BYTES);
    fx_close(&f);
}

/* A table as a 1.1 plug-in built it: the older minor version, and no on_started (DENG-1360). The
 * host must load it and start no timer, even when the config asks for one. */
static de_session_plugin_api g_old;
static const de_session_plugin_api *old_entry(void) {
    return &g_old;
}

static u32 start_with_config(fx *f, const de_session_plugin *p, u8 cfg) {
    de_session_desc d = {.plugin = p ? p : f->plugin, .seats = 2, .seed = k_seed, .config = &cfg,
                         .config_size = 1};
    u32 sid = 0;
    ASSERT_EQ(de_session_create(f->host, &d, &sid), DE_OK);
    return sid;
}

TEST(session, start_timer_expires_without_actions) {
    fx f;
    fx_opts o = {.log = true};
    fx_open_with(&f, DE_SESSION_MODE_LOCAL, 0, NULL, &o);
    u32 sid = start_with_config(&f, NULL, 2); /* on_started asks for seat 0's turn timer */
    de_session_info info;
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.timers, 1u);
    EXPECT_EQ(info.actions, 0u);
    u64 c[2] = {join(&f, sid, 0, NULL), join(&f, sid, 1, NULL)};
    de_session_host_update(f.host, 29999);
    EXPECT_EQ(drain(&f, c[1], NULL), 0u);
    de_session_host_update(f.host, 1); /* nobody acted: default action (1) for seat 0 */
    u8 m[128];
    ASSERT_EQ(next(&f, c[1], m, sizeof m), 25u);
    EXPECT_EQ(rd32(m + 5), 1u); /* counter */
    EXPECT_EQ(rd32(m + 9), 1u); /* seat 1 to move */
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.actions, 1u);
    EXPECT_EQ(info.timers, 1u); /* apply() set seat 1's timer: the same path as any timer */
    de_session_host_update(f.host, 1000);
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.actions, 1u); /* the start timer fired once only */
    /* the log holds the timer's action, and replay needs no start request */
    u32 at = rd32(f.log.data) + 4u, timer_actions = 0;
    while (at < f.log.size) {
        if (f.log.data[at + 4] == 2u && f.log.data[at + 5] == (u8)DE_SESSION_SOURCE_TIMER)
            ++timer_actions;
        at += rd32(f.log.data + at) + 4u;
    }
    EXPECT_EQ(timer_actions, 1u);
    de_session_close(f.host, sid);
    de_session_replay_result r;
    ASSERT_EQ(de_session_replay(f.plugin, f.log.data, f.log.size, NULL, &r), DE_OK);
    EXPECT_TRUE(r.ended);
    EXPECT_EQ(r.actions, 1u);
    EXPECT_MEMEQ(r.final_state_hash, f.hashes.final_hash, DE_SESSION_HASH_BYTES);
    fx_close(&f);
}

TEST(session, start_timer_absent_without_config_or_for_older_abi) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    de_session_info info;
    u32 sid = start_with_config(&f, NULL, 0); /* a 1.2 plug-in that asks for nothing */
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.timers, 0u);
    /* a table of ABI 1.1: older minor, and the size of the 1.1 table */
    g_old = *count21_plugin_entry();
    g_old.abi_minor = 1u;
    g_old.struct_size = (u32)offsetof(de_session_plugin_api, on_started);
    de_session_plugin *old = NULL;
    ASSERT_EQ(de_session_plugin_from_entry(old_entry, NULL, &old), DE_OK);
    sid = start_with_config(&f, old, 2);
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.timers, 0u);
    de_session_plugin_unload(old);
    /* a 1.1 table that is full size with a stray on_started is not called either */
    g_old = *count21_plugin_entry();
    g_old.abi_minor = 1u;
    ASSERT_EQ(de_session_plugin_from_entry(old_entry, NULL, &old), DE_OK);
    sid = start_with_config(&f, old, 2);
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.timers, 0u);
    de_session_plugin_unload(old);
    fx_close(&f);
}

TEST(session, bot_hands_seat_back) {
    fx f;
    fx_opts o = {.log = true, .grace = DE_SESSION_GRACE_BOT, .bot_level = 1};
    fx_open_with(&f, DE_SESSION_MODE_LOCAL, 0, NULL, &o);
    u32 sid = start(&f, NULL, 2);
    u64 c0 = join(&f, sid, 0, NULL);
    u64 c1 = join(&f, sid, 1, NULL);
    de_session_loopback_close(f.lb, c1);
    act(&f, c0, 1, 2); /* seat 1 (away) to move */
    drain(&f, c0, NULL);
    de_session_host_update(f.host, 4999);
    EXPECT_EQ(drain(&f, c0, NULL), 0u); /* still in grace */
    de_session_host_update(f.host, 1);  /* grace over: the bot takes seat 1 and plays */
    u8 m[128];
    ASSERT_EQ(next(&f, c0, m, sizeof m), 25u);
    EXPECT_EQ(rd32(m + 9), 0u); /* back to seat 0 */
    de_session_info info;
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.bots, 1u);
    EXPECT_EQ(f.rep.count, 0u);
    /* the player comes back: the seat is theirs again, with the current view */
    u8 v[20];
    u64 c1b = join(&f, sid, 1, v);
    EXPECT_EQ(rd32(v), rd32(m + 5));
    ASSERT_EQ(de_session_get_info(f.host, sid, &info), DE_OK);
    EXPECT_EQ(info.bots, 0u);
    act(&f, c0, 2, 1);
    drain(&f, c0, NULL);
    drain(&f, c1b, NULL);
    de_session_host_update(f.host, 100);
    EXPECT_EQ(drain(&f, c1b, NULL), 0u); /* no bot move for a seat with a player */
    /* with only bots left the session ends */
    de_session_loopback_close(f.lb, c0);
    de_session_loopback_close(f.lb, c1b);
    de_session_host_update(f.host, 5000);
    EXPECT_EQ(f.rep.count, 1u);
    EXPECT_EQ(f.rep.reason, DE_SESSION_END_ABANDONED);
    de_session_replay_result r;
    EXPECT_EQ(de_session_replay(f.plugin, f.log.data, f.log.size, NULL, &r), DE_OK);
    EXPECT_TRUE(r.ended);
    fx_close(&f);
}

#ifdef DE_SESSION_TEST_TMP
#include <stdio.h>

TEST(session, file_log_survives_without_end) {
    const char *path = DE_SESSION_TEST_TMP "/t953-1.delog";
    remove(path);
    de_session_log_files *sink = NULL;
    de_session_log_fn fn = NULL;
    void *user = NULL;
    de_session_log_files_desc fd = {.dir = DE_SESSION_TEST_TMP, .prefix = "t953"};
    ASSERT_EQ(de_session_log_files_create(&fd, &sink, &fn, &user), DE_OK);
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    de_session_host_destroy(f.host);
    de_session_transport t;
    de_session_loopback_destroy(f.lb);
    ASSERT_EQ(de_session_loopback_create(NULL, &f.lb, &t), DE_OK);
    de_session_host_desc d = {.transport = t, .grace_ms = 5000, .ticket_ttl_ms = 1000,
                              .log = fn, .log_user = user};
    ASSERT_EQ(de_session_host_create(&d, &f.host), DE_OK);
    de_session_loopback_bind(f.lb, f.host);
    u32 sid = start(&f, NULL, 2);
    ASSERT_EQ(sid, 1u);
    u64 c[2] = {join(&f, sid, 0, NULL), join(&f, sid, 1, NULL)};
    act(&f, c[0], 1, 3);
    act(&f, c[1], 1, 3);
    u8 live[DE_SESSION_HASH_BYTES];
    ASSERT_EQ(de_session_get_state_hash(f.host, sid, live), DE_OK);
    /* read the file while the session still runs, as after a host crash */
    static u8 buf[4096];
    FILE *in = fopen(path, "rb");
    ASSERT_TRUE(in != NULL);
    size_t n = fread(buf, 1, sizeof buf, in);
    fclose(in);
    de_session_replay_result r;
    ASSERT_EQ(de_session_replay(f.plugin, buf, n, k_seed, &r), DE_OK);
    EXPECT_EQ(r.actions, 2u);
    EXPECT_MEMEQ(r.final_state_hash, live, DE_SESSION_HASH_BYTES);
    /* a second sink with the same prefix never writes over the file: session create fails */
    de_session_log_files *sink2 = NULL;
    de_session_log_fn fn2 = NULL;
    void *user2 = NULL;
    ASSERT_EQ(de_session_log_files_create(&fd, &sink2, &fn2, &user2), DE_OK);
    u8 rec[8] = {4, 0, 0, 0, 1, 0, 0, 0};
    EXPECT_EQ(fn2(user2, 1, rec, sizeof rec), DE_ERR_IO);
    de_session_log_files_destroy(sink2);
    fx_close(&f);
    de_session_log_files_destroy(sink);
    EXPECT_EQ(remove(path), 0);
}
#endif

/* ---- seat names in WELCOME (DENG-1396) ---- */

/* Connects and joins `seat` with a fresh ticket; returns WELCOME's size and bytes. */
static u32 join_raw(fx *f, u32 sid, u32 seat, u8 *welcome, u32 cap, u64 *conn) {
    u8 ticket[DE_SESSION_TICKET_BYTES], msg[64];
    ASSERT_EQ(de_session_issue_ticket(f->host, sid, seat, ticket), DE_OK);
    ASSERT_EQ(de_session_loopback_connect(f->lb, conn), DE_OK);
    ASSERT_EQ(de_session_loopback_send(f->lb, *conn, msg, join_msg(msg, ticket, sizeof ticket)),
              DE_OK);
    return de_session_loopback_recv(f->lb, *conn, welcome, cap);
}

TEST(session, welcome_without_names_is_the_old_42_bytes) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    u32 sid = start(&f, NULL, 2);
    u8 w[256];
    u64 c = 0;
    ASSERT_EQ(join_raw(&f, sid, 0, w, sizeof w, &c), 42u);
    de_session_welcome p;
    ASSERT_EQ(de_session_welcome_parse(w, 42, &p), DE_OK);
    EXPECT_FALSE(p.has_names);
    EXPECT_EQ(p.seats, 2u);
    EXPECT_EQ(p.seat, 0u);
    EXPECT_EQ(p.session_id, sid);
    EXPECT_EQ(p.protocol, DE_SESSION_PROTOCOL_VERSION);
    ASSERT_STREQ(de_session_welcome_seat_name(&p, 1), "");
    ASSERT_STREQ(de_session_welcome_seat_name(&p, 99), "");
    fx_close(&f);
}

TEST(session, welcome_names_round_trip) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    u32 sid = start(&f, NULL, 3);
    ASSERT_EQ(de_session_set_seat_name(f.host, sid, 0, "Ana"), DE_OK);
    ASSERT_EQ(de_session_set_seat_name(f.host, sid, 2, "Zo\xC3\xAB \xE6\x97\xA5\xE6\x9C\xAC"), DE_OK);
    u8 w[512];
    u64 c = 0;
    u32 n = join_raw(&f, sid, 1, w, sizeof w, &c);
    ASSERT_GT(n, 42u);
    de_session_welcome p;
    ASSERT_EQ(de_session_welcome_parse(w, n, &p), DE_OK);
    EXPECT_TRUE(p.has_names);
    EXPECT_EQ(p.seat, 1u);
    ASSERT_STREQ(de_session_welcome_seat_name(&p, 0), "Ana");
    ASSERT_STREQ(de_session_welcome_seat_name(&p, 1), "");
    ASSERT_STREQ(de_session_welcome_seat_name(&p, 2), "Zo\xC3\xAB \xE6\x97\xA5\xE6\x9C\xAC");
    /* seat 1 names itself later; announce_names sends everyone the full set */
    ASSERT_EQ(de_session_set_seat_name(f.host, sid, 1, "Ben"), DE_OK);
    u8 v[64];
    ASSERT_GT(de_session_loopback_recv(f.lb, c, v, sizeof v), 0u); /* the first VIEW */
    ASSERT_EQ(de_session_announce_names(f.host, sid), DE_OK);
    u8 m[512];
    n = de_session_loopback_recv(f.lb, c, m, sizeof m);
    ASSERT_GT(n, 1u);
    EXPECT_EQ(m[0], 0x85);
    ASSERT_EQ(de_session_names_parse(m, n, &p), DE_OK);
    ASSERT_STREQ(de_session_welcome_seat_name(&p, 1), "Ben");
    ASSERT_STREQ(de_session_welcome_seat_name(&p, 0), "Ana");
    /* clearing a name */
    ASSERT_EQ(de_session_set_seat_name(f.host, sid, 0, NULL), DE_OK);
    ASSERT_EQ(de_session_announce_names(f.host, sid), DE_OK);
    n = de_session_loopback_recv(f.lb, c, m, sizeof m);
    ASSERT_EQ(de_session_names_parse(m, n, &p), DE_OK);
    ASSERT_STREQ(de_session_welcome_seat_name(&p, 0), "");
    fx_close(&f);
}

TEST(session, seat_name_bad_input_refused_and_keeps_old_name) {
    fx f;
    fx_open(&f, DE_SESSION_MODE_LOCAL, 0, NULL);
    u32 sid = start(&f, NULL, 2);
    ASSERT_EQ(de_session_set_seat_name(f.host, sid, 0, "Keep"), DE_OK);
    char longname[DE_SESSION_SEAT_NAME_MAX + 2];
    memset(longname, 'a', sizeof longname);
    longname[sizeof longname - 1] = '\0'; /* 33 bytes */
    EXPECT_EQ(de_session_set_seat_name(f.host, sid, 0, longname), DE_ERR_INVALID_ARGUMENT);
    longname[DE_SESSION_SEAT_NAME_MAX] = '\0'; /* exactly 32 bytes is fine */
    EXPECT_EQ(de_session_set_seat_name(f.host, sid, 1, longname), DE_OK);
    EXPECT_EQ(de_session_set_seat_name(f.host, sid, 0, "\xC3\x28"), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_set_seat_name(f.host, sid, 0, "\xC0\xAF"), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_set_seat_name(f.host, sid, 0, "\xED\xA0\x80"), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_set_seat_name(f.host, sid, 0, "a\nb"), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_set_seat_name(f.host, sid, 2, "x"), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_session_set_seat_name(f.host, sid + 9, 0, "x"), DE_ERR_NOT_FOUND);
    de_error_clear();
    u8 w[512];
    u64 c = 0;
    u32 n = join_raw(&f, sid, 1, w, sizeof w, &c);
    de_session_welcome p;
    ASSERT_EQ(de_session_welcome_parse(w, n, &p), DE_OK);
    ASSERT_STREQ(de_session_welcome_seat_name(&p, 0), "Keep");
    fx_close(&f);
}

TEST(session, welcome_parse_refuses_malformed_name_blocks) {
    u8 w[42 + 64];
    memset(w, 0, sizeof w);
    w[0] = 0x81;
    w[1] = (u8)DE_SESSION_PROTOCOL_VERSION;
    w[4] = 2; /* two seats, we are seat 0 */
    de_session_welcome p;
    ASSERT_EQ(de_session_welcome_parse(w, 42, &p), DE_OK); /* old form accepted */
    EXPECT_FALSE(p.has_names);
    /* valid block: "ab", "" */
    u8 *b = w + 42;
    b[0] = 2, b[1] = 'a', b[2] = 'b', b[3] = 0;
    ASSERT_EQ(de_session_welcome_parse(w, 42 + 4, &p), DE_OK);
    ASSERT_STREQ(de_session_welcome_seat_name(&p, 0), "ab");
    /* truncated, one byte too many, length over the maximum, invalid UTF-8, control byte */
    EXPECT_EQ(de_session_welcome_parse(w, 42 + 3, &p), DE_ERR_PARSE);
    EXPECT_EQ(de_session_welcome_parse(w, 42 + 5, &p), DE_ERR_PARSE);
    b[0] = 33;
    EXPECT_EQ(de_session_welcome_parse(w, 42 + 4, &p), DE_ERR_PARSE);
    memset(b, 'x', 40);
    b[0] = 33;
    EXPECT_EQ(de_session_welcome_parse(w, 42 + 36, &p), DE_ERR_PARSE);
    b[0] = 2, b[1] = 0xC3, b[2] = 0x28, b[3] = 0;
    EXPECT_EQ(de_session_welcome_parse(w, 42 + 4, &p), DE_ERR_PARSE);
    b[1] = 'a', b[2] = 0x01;
    EXPECT_EQ(de_session_welcome_parse(w, 42 + 4, &p), DE_ERR_PARSE);
    /* too short for even the old form, wrong type, bad seat counts */
    EXPECT_EQ(de_session_welcome_parse(w, 41, &p), DE_ERR_PARSE);
    w[0] = 0x82;
    EXPECT_EQ(de_session_welcome_parse(w, 42, &p), DE_ERR_PARSE);
    w[0] = 0x81, w[4] = 0;
    EXPECT_EQ(de_session_welcome_parse(w, 42, &p), DE_ERR_PARSE);
    w[4] = 65;
    EXPECT_EQ(de_session_welcome_parse(w, 42, &p), DE_ERR_PARSE);
    de_error_clear();
}
