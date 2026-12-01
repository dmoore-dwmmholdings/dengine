/*
 * Pipelined calls from the session pool to its worker processes (DENG-1102, Disegno DBE-R16,
 * DBE-R17.AC3, DBE-R7).
 *
 * With de_session_pool_desc.pipeline the pool writes messages, disconnects and updates to the
 * worker processes without waiting, and takes the replies at the next update in worker order.
 * These tests play the same scripted games with and without it and compare what must not change:
 * every client's bytes, each session's result, each worker's forwarded log records and the
 * session input logs (their CLOCK records come from the pool's clock). They also check that a
 * crash and a hung plug-in are still reaped, and the hang within worker_timeout_ms.
 *
 * The pool here has no backend: tickets are "<lobby>.<account>" text, redeemed by the test hook.
 * POSIX only (worker processes).
 */
#include <dengine/de_base.h>
#include <dengine/de_platform.h>
#include <dengine/de_session.h>
#include <dengine/de_session_pool.h>

#include "backend/backend_internal.h"
#include "de_test.h"

#if !defined(_WIN32)

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

const de_session_plugin_api *crashing_plugin_entry(void);
const de_session_plugin_api *logging_plugin_entry(void);

#define PP_LOG_HELLO 0xF1u
#define PP_HANG      0xF4u
#define PP_CRASH     0xFFu
#define PP_SESSIONS  6u
#define PP_WORKERS   3u
#define PP_SEATS     2u
#define PP_RESULTS   16u
#define PP_LOGS      64u
#define PP_FILES     32u

typedef struct pp_result {
    i64 lobby;
    u32 worker;
    i32 reason;
    bool crashed;
    u32 actions;
    i32 scores[PP_SEATS];
    u8 hash[DE_SESSION_HASH_BYTES];
} pp_result;

typedef struct pp_file {
    char name[128];
    u64 hash;
    u64 size;
} pp_file;

/* What one run produced. */
typedef struct pp_run {
    pp_result results[PP_RESULTS];
    u32 result_count;
    u64 conn_hash[PP_SESSIONS * PP_SEATS]; /* FNV-1a of every byte the client received */
    u64 conn_bytes[PP_SESSIONS * PP_SEATS];
    char logs[PP_LOGS][96]; /* forwarded worker records, in the order the parent logged them */
    u32 log_count;
    pp_file files[PP_FILES]; /* session input logs, sorted by name */
    u32 file_count;
} pp_run;

static i64 g_pp_now;
static pp_run *g_run;

static i64 pp_clock(void *user) {
    (void)user;
    return g_pp_now;
}

static u64 fnv(u64 h, const void *data, size_t n) {
    const u8 *p = (const u8 *)data;
    for (size_t i = 0; i < n; ++i)
        h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

static void pp_on_result(void *user, const de_session_pool_result *r) {
    (void)user;
    if (!g_run || g_run->result_count >= PP_RESULTS)
        return;
    pp_result *o = &g_run->results[g_run->result_count++];
    memset(o, 0, sizeof *o);
    o->lobby = r->lobby_id;
    o->worker = r->worker;
    o->reason = (i32)r->report->reason;
    o->crashed = r->worker_crashed;
    o->actions = r->report->actions;
    if (r->report->scores)
        for (u32 s = 0; s < PP_SEATS && s < r->report->seats; ++s)
            o->scores[s] = r->report->scores[s];
    if (r->report->final_state_hash)
        memcpy(o->hash, r->report->final_state_hash, sizeof o->hash);
}

static void pp_sink(const de_log_record *rec, void *user) {
    (void)user;
    if (!g_run || g_run->log_count >= PP_LOGS)
        return;
    char line[DE_LOG_MESSAGE_MAX + 1];
    const size_t n = rec->message.len < DE_LOG_MESSAGE_MAX ? rec->message.len : DE_LOG_MESSAGE_MAX;
    memcpy(line, rec->message.ptr, n);
    line[n] = '\0';
    const char *at = strstr(line, "tenant alpha worker ");
    if (at && strstr(at, "hello from the worker child"))
        snprintf(g_run->logs[g_run->log_count++], sizeof g_run->logs[0], "%s", at);
}

static de_result pp_redeem(void *user, const char *tenant, const char *ticket, i64 *lobby,
                           i64 *account) {
    (void)user;
    (void)tenant;
    char *end = NULL;
    *lobby = (i64)strtoll(ticket, &end, 10);
    if (!end || *end != '.')
        return DE_ERR_NOT_FOUND;
    *account = (i64)strtoll(end + 1, NULL, 10);
    return DE_OK;
}

static const u8 k_pp_seed[DE_SESSION_SEED_BYTES] = {7, 1, 0, 2};

typedef struct pp_env {
    de_session_loopback *lb;
    de_session_plugin *plugin;
    de_session_pool *pool;
    u64 conn[PP_SESSIONS][PP_SEATS];
    u32 seq[PP_SESSIONS];
} pp_env;

/* A pool of `workers` worker processes of tenant alpha playing `entry`. */
static void pp_open(pp_env *e, de_session_plugin_entry_fn entry, bool pipeline, u32 workers,
                    const char *log_dir, u32 timeout_ms) {
    memset(e, 0, sizeof *e);
    g_pp_now = 1700000000000;
    de_session_transport tr;
    ASSERT_EQ(de_session_loopback_create(NULL, &e->lb, &tr), DE_OK);
    ASSERT_EQ(de_session_plugin_from_entry(entry, NULL, &e->plugin), DE_OK);
    de_session_pool_desc pd = {0};
    pd.transport = tr;
    pd.on_result = pp_on_result;
    pd.clock = pp_clock;
    pd.isolation = DE_SESSION_POOL_ISOLATION_PROCESS;
    pd.worker_timeout_ms = timeout_ms;
    pd.log_dir = log_dir;
    pd.log_prefix = "pp";
    pd.pipeline = pipeline;
    ASSERT_EQ(de_session_pool_create(&pd, &e->pool), DE_OK);
    de__session_pool_set_test_hooks(e->pool, pp_redeem, NULL, k_pp_seed);
    de_session_pool_tenant_desc td = {0};
    td.tenant = "alpha";
    td.plugin = e->plugin;
    td.pool_size = workers;
    td.sessions_per_worker = 4;
    td.max_seats = PP_SEATS;
    td.grace_ms = 60000;
    ASSERT_EQ(de_session_pool_add_tenant(e->pool, &td), DE_OK);
    de_session_endpoint ep;
    ASSERT_EQ(de_session_pool_endpoint(e->pool, "alpha", &ep), DE_OK);
    de_session_loopback_bind_endpoint(e->lb, &ep);
}

static void pp_close(pp_env *e) {
    de_session_pool_destroy(e->pool);
    de_session_loopback_destroy(e->lb);
    de_session_plugin_unload(e->plugin);
}

/* Lobby 100 + i: assigns it and joins both seats. */
static void pp_start(pp_env *e, u32 i) {
    const i64 lobby = 100 + (i64)i;
    const i64 accounts[PP_SEATS] = {lobby * 16, lobby * 16 + 1};
    (void)de_session_pool_assign_host("alpha", lobby, accounts, PP_SEATS, e->pool);
    ASSERT_EQ(de_session_pool_find(e->pool, "alpha", lobby, NULL, NULL), DE_OK);
    for (u32 s = 0; s < PP_SEATS; ++s) {
        char text[48];
        const int n = snprintf(text, sizeof text, "%lld.%lld", (long long)lobby,
                               (long long)accounts[s]);
        u8 m[2 + 48];
        m[0] = 1;
        m[1] = (u8)n;
        memcpy(m + 2, text, (size_t)n);
        ASSERT_EQ(de_session_loopback_connect(e->lb, &e->conn[i][s]), DE_OK);
        ASSERT_EQ(de_session_loopback_send(e->lb, e->conn[i][s], m, 2u + (u32)n), DE_OK);
    }
}

static void pp_act(pp_env *e, u32 i, u32 seat, u8 amount) {
    const u32 q = e->seq[i]++;
    const u8 m[6] = {2, (u8)q, (u8)(q >> 8), (u8)(q >> 16), (u8)(q >> 24), amount};
    g_pp_now += 7;
    if (de_session_loopback_is_open(e->lb, e->conn[i][seat]))
        ASSERT_EQ(de_session_loopback_send(e->lb, e->conn[i][seat], m, sizeof m), DE_OK);
}

static void pp_drain(pp_env *e, pp_run *r) {
    for (u32 i = 0; i < PP_SESSIONS; ++i)
        for (u32 s = 0; s < PP_SEATS; ++s) {
            u8 buf[512];
            u32 n;
            const u32 k = i * PP_SEATS + s;
            if (!r->conn_hash[k])
                r->conn_hash[k] = 0xcbf29ce484222325ull;
            while (e->conn[i][s] &&
                   (n = de_session_loopback_recv(e->lb, e->conn[i][s], buf, sizeof buf)) != 0) {
                r->conn_hash[k] = fnv(r->conn_hash[k], &n, sizeof n);
                r->conn_hash[k] = fnv(r->conn_hash[k], buf, n < sizeof buf ? n : sizeof buf);
                r->conn_bytes[k] += n;
            }
        }
}

static int pp_file_cmp(const void *a, const void *b) {
    return strcmp(((const pp_file *)a)->name, ((const pp_file *)b)->name);
}

/* Hashes every file of `dir` into r->files, then deletes them and the directory. */
static void pp_collect_files(const char *dir, pp_run *r) {
    DIR *d = opendir(dir);
    ASSERT_TRUE(d != NULL);
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        char path[512];
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        FILE *f = fopen(path, "rb");
        ASSERT_TRUE(f != NULL);
        ASSERT_TRUE(r->file_count < PP_FILES);
        pp_file *o = &r->files[r->file_count++];
        snprintf(o->name, sizeof o->name, "%s", de->d_name);
        o->hash = 0xcbf29ce484222325ull;
        u8 buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) != 0) {
            o->hash = fnv(o->hash, buf, n);
            o->size += n;
        }
        fclose(f);
        (void)remove(path);
    }
    closedir(d);
    (void)remove(dir);
    qsort(r->files, r->file_count, sizeof r->files[0], pp_file_cmp);
}

/* The scripted games: six sessions on three workers, both seats acting in turn with amounts of
 * 1..3, a log record in round 3, a disconnect in round 5, one pool update per round. */
static void pp_play(bool pipeline, pp_run *r) {
    memset(r, 0, sizeof *r);
    g_run = r;
    char dir[64];
    snprintf(dir, sizeof dir, "de-sp-1102-logs-%d", pipeline ? 1 : 0);
    (void)remove(dir);
    ASSERT_EQ(mkdir(dir, 0700), 0);
    ASSERT_EQ(de_log_init(&(de_log_desc){.no_console_sink = true}), DE_OK);
    de_log_add_sink(pp_sink, NULL);
    pp_env e;
    pp_open(&e, logging_plugin_entry, pipeline, PP_WORKERS, dir, 0);
    for (u32 i = 0; i < PP_SESSIONS; ++i)
        pp_start(&e, i);
    de_session_pool_update(e.pool, 10);
    pp_drain(&e, r);
    for (u32 round = 0; round < 12; ++round) {
        for (u32 i = 0; i < PP_SESSIONS; ++i) {
            if (round == 3)
                pp_act(&e, i, round % 2u, (u8)PP_LOG_HELLO);
            if (round == 5 && i == 2) {
                de_session_loopback_close(e.lb, e.conn[i][1]);
                e.conn[i][1] = 0;
            }
            pp_act(&e, i, round % 2u, (u8)(1u + (i + round) % 3u));
        }
        g_pp_now += 10;
        de_session_pool_update(e.pool, 10);
        pp_drain(&e, r);
    }
    pp_close(&e); /* closes the unfinished sessions: they report too */
    de_log_flush();
    de_log_shutdown();
    g_run = NULL;
    pp_collect_files(dir, r);
}

static const pp_result *pp_find(const pp_run *r, i64 lobby) {
    for (u32 i = 0; i < r->result_count; ++i)
        if (r->results[i].lobby == lobby)
            return &r->results[i];
    return NULL;
}

/* Every client's bytes, each session's result, each worker's forwarded log records and every
 * session input log (CLOCK records included) are the same with and without the pipeline; and the
 * pipeline gives the same order of results and log records on every run. */
TEST(session_pool_pipeline, same_bytes_results_and_logs_as_synchronous_calls) {
    static pp_run sync_run, pipe_run, pipe_again;
    pp_play(false, &sync_run);
    pp_play(true, &pipe_run);
    pp_play(true, &pipe_again);

    EXPECT_EQ(sync_run.result_count, PP_SESSIONS);
    EXPECT_EQ(pipe_run.result_count, sync_run.result_count);
    u32 finished = 0;
    for (u32 i = 0; i < PP_SESSIONS; ++i) {
        const pp_result *a = pp_find(&sync_run, 100 + (i64)i);
        const pp_result *b = pp_find(&pipe_run, 100 + (i64)i);
        ASSERT_TRUE(a != NULL);
        ASSERT_TRUE(b != NULL);
        EXPECT_EQ(a->worker, b->worker);
        EXPECT_EQ(a->reason, b->reason);
        EXPECT_EQ(a->actions, b->actions);
        EXPECT_FALSE(b->crashed);
        EXPECT_MEMEQ(a->scores, b->scores, sizeof a->scores);
        EXPECT_MEMEQ(a->hash, b->hash, sizeof a->hash);
        finished += a->reason == (i32)DE_SESSION_END_FINISHED;
    }
    EXPECT_GE(finished, 4u); /* the script plays most games to the end */
    for (u32 k = 0; k < PP_SESSIONS * PP_SEATS; ++k) {
        EXPECT_GT(sync_run.conn_bytes[k], 0u);
        EXPECT_EQ(sync_run.conn_bytes[k], pipe_run.conn_bytes[k]);
        EXPECT_EQ(sync_run.conn_hash[k], pipe_run.conn_hash[k]);
    }
    /* Forwarded log records: the same per worker; with the pipeline, the same order every run. */
    EXPECT_EQ(sync_run.log_count, PP_SESSIONS);
    EXPECT_EQ(pipe_run.log_count, sync_run.log_count);
    for (u32 w = 0; w < PP_WORKERS; ++w) {
        char want[32];
        snprintf(want, sizeof want, "tenant alpha worker %u:", (unsigned)w);
        u32 ia = 0, ib = 0;
        for (;;) {
            while (ia < sync_run.log_count && strncmp(sync_run.logs[ia], want, strlen(want)) != 0)
                ++ia;
            while (ib < pipe_run.log_count && strncmp(pipe_run.logs[ib], want, strlen(want)) != 0)
                ++ib;
            if (ia >= sync_run.log_count || ib >= pipe_run.log_count)
                break;
            EXPECT_STREQ(sync_run.logs[ia++], pipe_run.logs[ib++]);
        }
        EXPECT_EQ(ia >= sync_run.log_count, ib >= pipe_run.log_count);
    }
    EXPECT_EQ(pipe_again.result_count, pipe_run.result_count);
    for (u32 i = 0; i < pipe_run.result_count && i < pipe_again.result_count; ++i)
        EXPECT_EQ(pipe_run.results[i].lobby, pipe_again.results[i].lobby);
    EXPECT_EQ(pipe_again.log_count, pipe_run.log_count);
    for (u32 i = 0; i < pipe_run.log_count && i < pipe_again.log_count; ++i)
        EXPECT_STREQ(pipe_run.logs[i], pipe_again.logs[i]);
    /* Session input logs, byte for byte. */
    EXPECT_GE(sync_run.file_count, 1u);
    ASSERT_EQ(pipe_run.file_count, sync_run.file_count);
    for (u32 i = 0; i < sync_run.file_count; ++i) {
        EXPECT_STREQ(sync_run.files[i].name, pipe_run.files[i].name);
        EXPECT_GT(sync_run.files[i].size, 0u);
        EXPECT_EQ(sync_run.files[i].size, pipe_run.files[i].size);
        EXPECT_EQ(sync_run.files[i].hash, pipe_run.files[i].hash);
    }
}

/* DBE-R17.AC3 with the pipeline: a worker that crashes with requests outstanding ends only its
 * own sessions (as aborted, worker_crashed) and is restarted; the other worker plays on. */
TEST(session_pool_pipeline, crash_with_requests_outstanding_is_reaped) {
    static pp_run r;
    memset(&r, 0, sizeof r);
    g_run = &r;
    pp_env e;
    pp_open(&e, crashing_plugin_entry, true, 2, NULL, 0);
    pp_start(&e, 0);
    pp_start(&e, 1);
    de_session_pool_update(e.pool, 10);
    u32 w0 = 99, w1 = 99;
    ASSERT_EQ(de_session_pool_find(e.pool, "alpha", 100, &w0, NULL), DE_OK);
    ASSERT_EQ(de_session_pool_find(e.pool, "alpha", 101, &w1, NULL), DE_OK);
    ASSERT_NE(w0, w1);
    pp_act(&e, 0, 0, 3);
    pp_act(&e, 0, 1, (u8)PP_CRASH);
    pp_act(&e, 0, 1, 3); /* written after the crash, or refused: either way never answered */
    pp_act(&e, 1, 0, 3);
    de_session_pool_update(e.pool, 10);
    ASSERT_EQ(r.result_count, 1u);
    EXPECT_EQ(r.results[0].lobby, 100);
    EXPECT_EQ(r.results[0].worker, w0);
    EXPECT_EQ(r.results[0].reason, (i32)DE_SESSION_END_ABORTED);
    EXPECT_TRUE(r.results[0].crashed);
    EXPECT_FALSE(de_session_loopback_is_open(e.lb, e.conn[0][0]));
    EXPECT_FALSE(de_session_loopback_is_open(e.lb, e.conn[0][1]));
    de_session_pool_stats st;
    ASSERT_EQ(de_session_pool_get_stats(e.pool, "alpha", &st), DE_OK);
    EXPECT_EQ(st.crashes, 1u);
    EXPECT_EQ(st.restarts, 1u);
    EXPECT_EQ(st.sessions, 1u);
    /* The other worker's game goes on to the end: 3 + 3 + ... reaches 21 on the 7th action. */
    for (u32 k = 1; k < 7; ++k)
        pp_act(&e, 1, k % 2u, 3);
    de_session_pool_update(e.pool, 10);
    ASSERT_EQ(r.result_count, 2u);
    EXPECT_EQ(r.results[1].lobby, 101);
    EXPECT_EQ(r.results[1].reason, (i32)DE_SESSION_END_FINISHED);
    EXPECT_FALSE(r.results[1].crashed);
    pp_close(&e);
    g_run = NULL;
}

/* A hung plug-in: the worker is killed once it has not answered for worker_timeout_ms, with or
 * without the pipeline, and its session ends as a crash. */
static void pp_hang(bool pipeline) {
    static pp_run r;
    memset(&r, 0, sizeof r);
    g_run = &r;
    pp_env e;
    pp_open(&e, logging_plugin_entry, pipeline, 2, NULL, 300);
    pp_start(&e, 0);
    pp_start(&e, 1);
    de_session_pool_update(e.pool, 10);
    u32 w0 = 99;
    ASSERT_EQ(de_session_pool_find(e.pool, "alpha", 100, &w0, NULL), DE_OK);
    const u64 t0 = de_time_now_ns();
    pp_act(&e, 0, 0, (u8)PP_HANG);
    pp_act(&e, 1, 0, 3);
    de_session_pool_update(e.pool, 10);
    const u64 ms = (de_time_now_ns() - t0) / 1000000u;
    EXPECT_GE(ms, 250u);
    EXPECT_LT(ms, 5000u);
    ASSERT_EQ(r.result_count, 1u);
    EXPECT_EQ(r.results[0].lobby, 100);
    EXPECT_EQ(r.results[0].worker, w0);
    EXPECT_TRUE(r.results[0].crashed);
    de_session_pool_stats st;
    ASSERT_EQ(de_session_pool_get_stats(e.pool, "alpha", &st), DE_OK);
    EXPECT_EQ(st.crashes, 1u);
    EXPECT_EQ(st.restarts, 1u);
    EXPECT_EQ(st.sessions, 1u);
    EXPECT_EQ(de_session_pool_find(e.pool, "alpha", 101, NULL, NULL), DE_OK);
    pp_close(&e);
    g_run = NULL;
}

TEST(session_pool_pipeline, hung_worker_is_killed_after_the_timeout_synchronous) {
    pp_hang(false);
}

TEST(session_pool_pipeline, hung_worker_is_killed_after_the_timeout_pipelined) {
    pp_hang(true);
}

#endif /* !_WIN32 */
