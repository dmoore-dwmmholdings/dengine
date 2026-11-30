/* The headless session host, its plug-in ABI and the loopback transport (DENG-942, Disegno
 * DBE-R16, DBE-R17). The game is the count21 sample plug-in (count21_plugin.c).
 *
 * DBE-R16.AC1 no_ticket_gets_nothing, bad_ticket_gets_nothing
 * DBE-R16.AC2 shared_and_static_plugin_same_host (a non-card plug-in, two build forms, one host)
 * DBE-R16.AC3 idle_sessions_memory_budget
 * DBE-R17.AC1 abi_major_mismatch_refused, shared_bad_abi_refused
 * DBE-R17.AC2 snapshot_restore_same_views
 * also: single-use and expiring tickets, rule rejections, seat cap, hidden views, reconnects,
 * abandonment, the finished-game report and LAN mode. */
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

typedef struct fx {
    de_session_host *host;
    de_session_loopback *lb;
    de_session_plugin *plugin;
    reported rep;
} fx;

static const u8 k_seed[DE_SESSION_SEED_BYTES] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
                                                 12, 13, 14, 15, 16, 17};

static void on_report(void *user, const de_session_report *r) {
    reported *rep = (reported *)user;
    rep->count++;
    rep->session_id = r->session_id;
    rep->seats = r->seats;
    rep->actions = r->actions;
    rep->reason = r->reason;
    for (u32 i = 0; i < r->seats && i < DE_SESSION_SEATS_MAX; ++i)
        rep->scores[i] = r->scores[i];
}

static void fx_open(fx *f, de_session_mode mode, u32 max_seats, const de_allocator *alloc) {
    memset(f, 0, sizeof *f);
    de_session_transport t;
    ASSERT_EQ(de_session_loopback_create(alloc, &f->lb, &t), DE_OK);
    de_session_host_desc d = {.allocator = alloc,
                              .mode = mode,
                              .transport = t,
                              .report = on_report,
                              .report_user = &f->rep,
                              .max_seats = max_seats,
                              .grace_ms = 5000,
                              .ticket_ttl_ms = 1000};
    ASSERT_EQ(de_session_host_create(&d, &f->host), DE_OK);
    de_session_loopback_bind(f->lb, f->host);
    ASSERT_EQ(de_session_plugin_from_entry(count21_plugin_entry, alloc, &f->plugin), DE_OK);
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
    ASSERT_EQ(n, 10u);
    ASSERT_EQ(msg[0], 0x81);
    ASSERT_EQ(msg[1], DE_SESSION_PROTOCOL_VERSION);
    ASSERT_EQ((u32)(msg[2] | (msg[3] << 8)), seat);
    ASSERT_EQ(rd32(msg + 6), sid);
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
        ASSERT_EQ(next(&f, c[i], m, sizeof m), 15u);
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
    ASSERT_EQ(next(&f, c0, m, sizeof m), 15u);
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
