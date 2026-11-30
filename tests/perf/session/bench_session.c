/* bench_session.c: capacity benchmark of ACTIVE sessions on the headless session host (DENG-1090,
 * Disegno PFL-R58.AC2 and PFL-R58.AC3).
 *
 * The unit test session.idle_sessions_memory_budget (DBE-R16.AC3) covers 200 IDLE sessions. This
 * benchmark keeps N four-seat count21 sessions running, in process over the loopback transport:
 * every round, each session takes one scripted action from the seat to move, and its four seats
 * read the replies (VIEW or END). A finished game (21 or more) is replaced at once, so N stays
 * constant. It reports actions per second and memory: the peak bytes of the host and transport
 * (a counting allocator; plug-in state is calloc'd and not counted) and the peak resident set
 * of the process (ru_maxrss on POSIX, PeakWorkingSetSize on Windows).
 *
 *   bench_session                          1000 sessions, 4 seats, 10 s (full run)
 *   bench_session --sessions N --seats S --seconds T
 *   bench_session --quick                  50 sessions, 0.3 s (the CTest entry `perf.session`)
 *
 * Last line: `RESULT sessions=... actions_per_s=... peak_rss_mb=... peak_alloc_mb=...`.
 * Exit code 1 when the host rejects an action or a session count is wrong; timings never fail. */
#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <dengine/de_session.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#if defined(_MSC_VER) || defined(__clang__)
#pragma comment(lib, "psapi.lib")
#endif
#else
#include <sys/resource.h>
#endif

const de_session_plugin_api *count21_plugin_entry(void);

/* ---- memory ---- */

static double peak_rss_mb(void) {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc))
        return -1.0;
    return (double)pmc.PeakWorkingSetSize / (1024.0 * 1024.0);
#else
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0)
        return -1.0;
#if defined(__APPLE__)
    return (double)ru.ru_maxrss / (1024.0 * 1024.0); /* bytes */
#else
    return (double)ru.ru_maxrss / 1024.0; /* kilobytes */
#endif
#endif
}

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

/* ---- the scripted game ---- */

#define SEATS_MAX 8u

typedef struct slot {
    u32 id;
    u64 conn[SEATS_MAX];
    u32 seq[SEATS_MAX];
    u32 counter, turn;
} slot;

static de_session_host *g_host;
static de_session_loopback *g_lb;
static de_session_plugin *g_plugin;
static u32 g_seats = 4;
static u64 g_finished, g_finished_actions, g_replies, g_rejects;

static void on_report(void *user, const de_session_report *r) {
    (void)user;
    if (r->reason == DE_SESSION_END_FINISHED) {
        g_finished++;
        g_finished_actions += r->actions;
    }
}

static u32 rd_msg_join(u8 *out, const u8 *ticket, u32 size) {
    out[0] = 1;
    out[1] = (u8)size;
    memcpy(out + 2, ticket, size);
    return 2 + size;
}

/* Reads and counts every queued message of `c` (VIEW 0x82, REJECT 0x83, END 0x84). */
static void drain(u64 c) {
    u8 buf[256];
    u32 n;
    while ((n = de_session_loopback_recv(g_lb, c, buf, sizeof buf)) != 0) {
        g_replies++;
        if (buf[0] == 0x83)
            g_rejects++;
    }
}

static bool open_slot(slot *s) {
    memset(s, 0, sizeof *s);
    de_session_desc d = {.plugin = g_plugin, .seats = g_seats};
    if (de_session_create(g_host, &d, &s->id) != DE_OK)
        return false;
    for (u32 seat = 0; seat < g_seats; ++seat) {
        u8 ticket[DE_SESSION_TICKET_BYTES], msg[128];
        if (de_session_issue_ticket(g_host, s->id, seat, ticket) != DE_OK ||
            de_session_loopback_connect(g_lb, &s->conn[seat]) != DE_OK ||
            de_session_loopback_send(g_lb, s->conn[seat], msg,
                                     rd_msg_join(msg, ticket, sizeof ticket)) != DE_OK)
            return false;
        drain(s->conn[seat]); /* WELCOME and the first VIEW */
        s->seq[seat] = 1;
    }
    return true;
}

static void close_slot(slot *s) {
    for (u32 seat = 0; seat < g_seats; ++seat)
        if (s->conn[seat])
            de_session_loopback_close(g_lb, s->conn[seat]);
}

/* One scripted action from the seat to move; replaces the session when the game ends. */
static bool step(slot *s, u64 *actions) {
    u32 amount = 1u + (s->counter + s->turn) % 3u;
    u8 msg[8];
    u32 seat = s->turn;
    msg[0] = 2;
    memcpy(msg + 1, &s->seq[seat], 4); /* little-endian hosts only: x64 and arm64 */
    msg[5] = (u8)amount;
    if (de_session_loopback_send(g_lb, s->conn[seat], msg, 6) != DE_OK)
        return false;
    s->seq[seat]++;
    ++*actions;
    for (u32 i = 0; i < g_seats; ++i)
        drain(s->conn[i]);
    s->counter += amount;
    s->turn = (s->turn + 1u) % g_seats;
    if (s->counter >= 21u) { /* finished: the host freed it; open the next game */
        close_slot(s);
        return open_slot(s);
    }
    return true;
}

static bool arg_u32(int argc, char **argv, int *i, const char *name, u32 *out) {
    if (strcmp(argv[*i], name) != 0 || *i + 1 >= argc)
        return false;
    *out = (u32)strtoul(argv[++*i], NULL, 10);
    return true;
}

int main(int argc, char **argv) {
    u32 sessions = 1000, seats = 4, ms = 10000;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--quick") == 0) {
            sessions = 50;
            ms = 300;
        } else if (!arg_u32(argc, argv, &i, "--sessions", &sessions) &&
                   !arg_u32(argc, argv, &i, "--seats", &seats) &&
                   !arg_u32(argc, argv, &i, "--ms", &ms)) {
            fputs("usage: bench_session [--quick] [--sessions N] [--seats 2..8] [--ms T]\n",
                  stderr);
            return 2;
        }
    }
    if (sessions < 1 || seats < 2 || seats > SEATS_MAX || ms < 1) {
        fputs("bench_session: bad arguments\n", stderr);
        return 2;
    }
    g_seats = seats;

    counting cnt = {0};
    de_allocator a = {c_alloc, c_realloc, c_free, &cnt};
    de_session_transport t;
    if (de_session_loopback_create(&a, &g_lb, &t) != DE_OK)
        return 1;
    de_session_host_desc d = {.allocator = &a,
                              .mode = DE_SESSION_MODE_LOCAL,
                              .transport = t,
                              .report = on_report,
                              .max_seats = seats,
                              .max_sessions = sessions + 8u,
                              .grace_ms = 5000,
                              .ticket_ttl_ms = 60000};
    if (de_session_host_create(&d, &g_host) != DE_OK ||
        de_session_plugin_from_entry(count21_plugin_entry, &a, &g_plugin) != DE_OK)
        return 1;
    de_session_loopback_bind(g_lb, g_host);

    slot *slots = (slot *)calloc(sessions, sizeof *slots);
    if (!slots)
        return 1;
    double rss_before = peak_rss_mb();
    u64 t_open0 = de_time_now_ns();
    for (u32 i = 0; i < sessions; ++i)
        if (!open_slot(&slots[i])) {
            fputs("bench_session: cannot open a session\n", stderr);
            return 1;
        }
    double open_s = (double)(de_time_now_ns() - t_open0) / 1e9;
    bool ok = de_session_host_count(g_host) == sessions;
    double rss_open = peak_rss_mb();

    /* Timed loop: rounds of one action per session, a host update every round. */
    u64 actions = 0, t0 = de_time_now_ns(), limit = (u64)ms * 1000000ull, now = t0;
    u64 rounds = 0;
    while (now - t0 < limit) {
        for (u32 i = 0; i < sessions; ++i)
            if (!step(&slots[i], &actions)) {
                fputs("bench_session: send or reopen failed\n", stderr);
                return 1;
            }
        de_session_host_update(g_host, 20);
        ++rounds;
        now = de_time_now_ns();
    }
    double secs = (double)(now - t0) / 1e9;
    ok = ok && de_session_host_count(g_host) == sessions && g_rejects == 0;
    double rss_peak = peak_rss_mb();
    size_t alloc_peak = cnt.peak;

    for (u32 i = 0; i < sessions; ++i)
        close_slot(&slots[i]);
    free(slots);
    de_session_host_destroy(g_host);
    de_session_loopback_destroy(g_lb);
    de_session_plugin_unload(g_plugin);

    printf("sessions open: %u x %u seats in %.3f s; %llu games finished (%llu actions), "
           "%llu rounds\n",
           sessions, seats, open_s, (unsigned long long)g_finished,
           (unsigned long long)g_finished_actions, (unsigned long long)rounds);
    printf("rss mb: start %.1f, after open %.1f, peak %.1f; replies %llu, rejects %llu\n",
           rss_before, rss_open, rss_peak, (unsigned long long)g_replies,
           (unsigned long long)g_rejects);
    printf("RESULT sessions=%u seats=%u seconds=%.3f actions=%llu actions_per_s=%.0f "
           "peak_rss_mb=%.1f peak_alloc_mb=%.2f\n",
           sessions, seats, secs, (unsigned long long)actions, (double)actions / secs, rss_peak,
           (double)alloc_peak / (1024.0 * 1024.0));
    if (!ok)
        fputs("bench_session: FAILED (session count or a rejected action)\n", stderr);
    return ok ? 0 : 1;
}
