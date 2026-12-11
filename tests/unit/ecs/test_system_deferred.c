/* test_system_deferred.c: system add / remove from inside a running schedule (DENG-1393).
 *
 * Only the schedule's exclusive system may add or remove systems while the schedule runs. Its
 * calls are deferred: handles change at once, the schedule lists change when the run ends (after
 * the sync point), in call order. These tests pin that order: when a deferred add first runs
 * (this frame or the next), that a removed system is skipped for the rest of the run, that add
 * then remove cancels out, that remove then add of the same name works (a screen swap), cycle
 * errors, owner tags, and that a non-exclusive system still asserts.
 *
 * Every logging system writes TPos, so they all conflict and run in registration order (plus
 * their before / after edges), with or without a task system. A "frame" is UPDATE then
 * POST_UPDATE. */
#include "ecs_test_util.h"

#include "ecs/hot_reload_internal.h"
#include "ecs/system_internal.h"

#include <dengine/de_platform.h>

#include <setjmp.h>
#include <stdio.h>

#if defined(DE_DEBUG) || defined(DE_DEV)
#define CHECKS_ON 1
#else
#define CHECKS_ON 0
#endif

static de_task_system *make_ts(u32 workers) {
    de_fp_env_init_thread();
    de_task_system_desc d;
    memset(&d, 0, sizeof d);
    d.worker_count = workers;
    d.background_worker_count = 1;
    de_task_system *ts = NULL;
    ASSERT_EQ(de_task_system_create(&d, &ts), DE_OK);
    return ts;
}

static void rebuild_world(ecs_fx *f, de_task_system *ts) {
    ecs_fx_destroy_world(f);
    de_world_desc d;
    memset(&d, 0, sizeof d);
    d.tasks = ts;
    ecs_fx_create_world(f, &d);
}

static bool error_has(const char *needle) {
    const de_error *e = de_error_last();
    return e != NULL && strstr(e->message, needle) != NULL;
}

/* ---- The run log ---------------------------------------------------------------------------- */

typedef struct run_log {
    const char *names[64];
    u32 count;
} run_log;

static void log_reset(run_log *l) {
    l->count = 0;
}

/* The log as "a,b,c". */
static const char *log_str(const run_log *l) {
    static char buf[512];
    size_t n = 0;
    buf[0] = '\0';
    for (u32 i = 0; i < l->count; ++i) {
        int w = snprintf(buf + n, sizeof buf - n, "%s%s", i > 0 ? "," : "", l->names[i]);
        if (w < 0 || (size_t)w >= sizeof buf - n)
            break;
        n += (size_t)w;
    }
    return buf;
}

typedef struct log_sys {
    run_log *log;
    const char *name;
} log_sys;

static void log_fn(de_system_ctx *ctx) {
    const log_sys *s = (const log_sys *)ctx->user;
    if (s->log->count < 64u)
        s->log->names[s->log->count++] = s->name;
}

/* Adds a logging system (writes TPos, so it conflicts with every other one). */
static de_system add_logger(ecs_fx *f, log_sys *s, de_schedule sch, const char *const *after,
                            u32 after_count) {
    static de_query_term term;
    term = (de_query_term){f->pos, DE_WRITE};
    const de_query_desc q = {.terms = &term, .term_count = 1};
    return de_system_add(f->w, &(de_system_desc){.name = s->name,
                                                 .schedule = sch,
                                                 .fn = log_fn,
                                                 .user = s,
                                                 .queries = &q,
                                                 .query_count = 1,
                                                 .after = after,
                                                 .after_count = after_count});
}

/* ---- The handover system: an exclusive system that swaps systems on its first run ------------ */

typedef struct swap_state {
    ecs_fx *f;
    run_log *log;
    u32 runs;
    de_system victim;     /* removed on the first run */
    de_system remove_self; /* this system's own handle (self_remove) */
    log_sys late_same;    /* added to UPDATE on the first run */
    log_sys late_post;    /* added to POST_UPDATE on the first run */
    de_system late_same_h, late_post_h;
    /* What the swap saw right after its calls. */
    bool victim_dead_at_once;
    bool added_valid_at_once;
    bool added_enabled_at_once;
} swap_state;

static void swap_fn(de_system_ctx *ctx) {
    swap_state *s = (swap_state *)ctx->user;
    if (s->log->count < 64u)
        s->log->names[s->log->count++] = "swap";
    if (s->runs++ != 0)
        return;
    de_system_remove(ctx->world, s->victim);
    s->victim_dead_at_once = !de_system_enabled(ctx->world, s->victim);
    s->late_same_h = add_logger(s->f, &s->late_same, DE_SCHEDULE_UPDATE, NULL, 0);
    s->late_post_h = add_logger(s->f, &s->late_post, DE_SCHEDULE_POST_UPDATE, NULL, 0);
    s->added_valid_at_once = DE_HANDLE_VALID(s->late_same_h) && DE_HANDLE_VALID(s->late_post_h);
    s->added_enabled_at_once = de_system_enabled(ctx->world, s->late_same_h);
}

static de_system add_swap(ecs_fx *f, void *s, de_system_fn fn, const char *name) {
    return de_system_add(f->w, &(de_system_desc){.name = name,
                                                 .schedule = DE_SCHEDULE_UPDATE,
                                                 .fn = fn,
                                                 .user = s,
                                                 .flags = DE_SYSTEM_EXCLUSIVE,
                                                 .after = (const char *[]){"before"},
                                                 .after_count = 1});
}

static void frame(ecs_fx *f) {
    ASSERT_EQ(de_world_run_schedule(f->w, DE_SCHEDULE_UPDATE, 0.0f, 0.0f), DE_OK);
    ASSERT_EQ(de_world_run_schedule(f->w, DE_SCHEDULE_POST_UPDATE, 0.0f, 0.0f), DE_OK);
}

/* The order: UPDATE is before, swap, victim (after swap), post in POST_UPDATE.
 * Frame 1: the swap removes victim (skipped at once, later in the same run) and adds late_same
 * to UPDATE (first runs next frame) and late_post to POST_UPDATE (runs this frame). */
static void check_order(ecs_fx *f) {
    run_log log = {0};
    log_sys before = {&log, "before"}, victim = {&log, "victim"}, post = {&log, "post"};
    swap_state s;
    memset(&s, 0, sizeof s);
    s.f = f;
    s.log = &log;
    s.late_same = (log_sys){&log, "late_same"};
    s.late_post = (log_sys){&log, "late_post"};
    ASSERT_TRUE(DE_HANDLE_VALID(add_logger(f, &before, DE_SCHEDULE_UPDATE, NULL, 0)));
    ASSERT_TRUE(DE_HANDLE_VALID(add_swap(f, &s, swap_fn, "swap")));
    s.victim = add_logger(f, &victim, DE_SCHEDULE_UPDATE, (const char *[]){"swap"}, 1);
    ASSERT_TRUE(DE_HANDLE_VALID(s.victim));
    ASSERT_TRUE(DE_HANDLE_VALID(add_logger(f, &post, DE_SCHEDULE_POST_UPDATE, NULL, 0)));

    frame(f);
    EXPECT_STREQ(log_str(&log), "before,swap,post,late_post");
    EXPECT_TRUE(s.victim_dead_at_once);
    EXPECT_TRUE(s.added_valid_at_once);
    EXPECT_TRUE(s.added_enabled_at_once);
    EXPECT_FALSE(de_system_enabled(f->w, s.victim));

    log_reset(&log);
    frame(f);
    EXPECT_STREQ(log_str(&log), "before,swap,late_same,post,late_post");

    /* Back outside a run, add and remove are immediate again. */
    de_system_remove(f->w, s.late_same_h);
    log_reset(&log);
    frame(f);
    EXPECT_STREQ(log_str(&log), "before,swap,post,late_post");
}

TEST_F(sysdefer, order_serial, ecs_fx) {
    check_order(f);
}

TEST_F(sysdefer, order_task_system, ecs_fx) {
    de_task_system *ts = make_ts(4);
    rebuild_world(f, ts);
    check_order(f);
    ecs_fx_destroy_world(f);
    de_task_system_destroy(ts);
    rebuild_world(f, NULL);
}

/* ---- Add then remove in one run cancels out; remove then add of a name swaps ----------------- */

typedef struct cancel_state {
    ecs_fx *f;
    run_log *log;
    u32 runs;
    log_sys ghost, screen_b;
    de_system screen_a;
    de_system ghost_h, screen_b_h;
    bool ghost_dead;
} cancel_state;

static void cancel_fn(de_system_ctx *ctx) {
    cancel_state *s = (cancel_state *)ctx->user;
    if (s->runs++ != 0)
        return;
    /* Add then remove: never runs. */
    s->ghost_h = add_logger(s->f, &s->ghost, DE_SCHEDULE_POST_UPDATE, NULL, 0);
    de_system_remove(ctx->world, s->ghost_h);
    s->ghost_dead = !de_system_enabled(ctx->world, s->ghost_h);
    /* Remove then add under the same name ("screen"): a screen swap. */
    de_system_remove(ctx->world, s->screen_a);
    s->screen_b_h = add_logger(s->f, &s->screen_b, DE_SCHEDULE_POST_UPDATE, NULL, 0);
}

TEST_F(sysdefer, add_remove_cancel_and_name_swap, ecs_fx) {
    run_log log = {0};
    log_sys screen_a = {&log, "screen"};
    cancel_state s;
    memset(&s, 0, sizeof s);
    s.f = f;
    s.log = &log;
    s.ghost = (log_sys){&log, "ghost"};
    s.screen_b = (log_sys){&log, "screen"}; /* same name as screen_a */
    ASSERT_TRUE(DE_HANDLE_VALID(add_swap(f, &s, cancel_fn, "swap")));
    s.screen_a = add_logger(f, &screen_a, DE_SCHEDULE_POST_UPDATE, NULL, 0);
    ASSERT_TRUE(DE_HANDLE_VALID(s.screen_a));

    frame(f);
    EXPECT_TRUE(s.ghost_dead);
    EXPECT_TRUE(DE_HANDLE_VALID(s.screen_b_h));
    /* screen_a was removed in UPDATE, so POST_UPDATE runs only the new screen (one entry). */
    EXPECT_STREQ(log_str(&log), "screen");
    EXPECT_FALSE(de_system_enabled(f->w, s.screen_a));
    EXPECT_TRUE(de_system_enabled(f->w, s.screen_b_h));
    EXPECT_FALSE(de_system_enabled(f->w, s.ghost_h));
    /* The cancelled add and the removed system gave their slots back. */
    EXPECT_EQ(f->w->systems->deferred.count, 0u);
    EXPECT_GE(f->w->systems->free_slots.count, 2u);

    log_reset(&log);
    frame(f);
    EXPECT_STREQ(log_str(&log), "screen");
}

/* ---- A system that removes itself runs once ------------------------------------------------- */

static void self_remove_fn(de_system_ctx *ctx) {
    swap_state *s = (swap_state *)ctx->user;
    ++s->runs;
    de_system_remove(ctx->world, s->remove_self);
}

TEST_F(sysdefer, self_remove, ecs_fx) {
    run_log log = {0};
    swap_state s;
    memset(&s, 0, sizeof s);
    s.log = &log;
    s.remove_self = add_swap(f, &s, self_remove_fn, "self");
    ASSERT_TRUE(DE_HANDLE_VALID(s.remove_self));
    frame(f);
    frame(f);
    EXPECT_EQ(s.runs, 1u);
    EXPECT_FALSE(de_system_enabled(f->w, s.remove_self));
}

/* ---- Errors: a deferred add that closes a cycle, or takes a live name ------------------------ */

/* A deferred add whose before / after edges close a cycle with live systems is refused by the
 * add itself, like an immediate one. */
typedef struct cycle_state {
    ecs_fx *f;
    log_sys c;
    de_system h;
    bool done, reported, dup_reported;
} cycle_state;

static void cycle_fn(de_system_ctx *ctx) {
    cycle_state *s = (cycle_state *)ctx->user;
    if (s->done)
        return;
    s->done = true;
    /* Live: x before y. New: z after y, before x -> x -> y -> z -> x. */
    s->h = de_system_add(ctx->world, &(de_system_desc){.name = "z",
                                                       .schedule = DE_SCHEDULE_UPDATE,
                                                       .fn = log_fn,
                                                       .user = &s->c,
                                                       .after = (const char *[]){"y"},
                                                       .after_count = 1,
                                                       .before = (const char *[]){"x"},
                                                       .before_count = 1});
    s->reported = !DE_HANDLE_VALID(s->h) && error_has("->");
    /* "x" is live: the name is taken. */
    const de_system dup = add_logger(s->f, &s->c, DE_SCHEDULE_POST_UPDATE, NULL, 0);
    (void)dup;
    s->dup_reported = !DE_HANDLE_VALID(dup) && error_has("exists");
}

TEST_F(sysdefer, deferred_cycle_refused, ecs_fx) {
    run_log log = {0};
    log_sys x = {&log, "x"}, y = {&log, "y"};
    cycle_state s;
    memset(&s, 0, sizeof s);
    s.f = f;
    s.c = (log_sys){&log, "x"};
    ASSERT_TRUE(DE_HANDLE_VALID(add_logger(f, &x, DE_SCHEDULE_UPDATE, NULL, 0)));
    ASSERT_TRUE(DE_HANDLE_VALID(add_logger(f, &y, DE_SCHEDULE_UPDATE, (const char *[]){"x"}, 1)));
    ASSERT_TRUE(DE_HANDLE_VALID(
        de_system_add(f->w, &(de_system_desc){.name = "cyc",
                                              .schedule = DE_SCHEDULE_UPDATE,
                                              .fn = cycle_fn,
                                              .user = &s,
                                              .flags = DE_SYSTEM_EXCLUSIVE})));
    frame(f);
    EXPECT_TRUE(s.done);
    EXPECT_TRUE(s.reported);
    EXPECT_TRUE(s.dup_reported);
    log_reset(&log);
    frame(f);
    /* The running schedule's order was not disturbed, and z never joined. */
    EXPECT_STREQ(log_str(&log), "x,y");
}

/* ---- Owner tags ----------------------------------------------------------------------------- */

typedef struct owner_state {
    ecs_fx *f;
    log_sys child;
    bool done;
} owner_state;

static void owner_fn(de_system_ctx *ctx) {
    owner_state *s = (owner_state *)ctx->user;
    if (s->done)
        return;
    s->done = true;
    ASSERT_TRUE(DE_HANDLE_VALID(add_logger(s->f, &s->child, DE_SCHEDULE_UPDATE, NULL, 0)));
}

TEST_F(sysdefer, owner_of_adding_system, ecs_fx) {
    run_log log = {0};
    owner_state s;
    memset(&s, 0, sizeof s);
    s.f = f;
    s.child = (log_sys){&log, "child"};
    de__world_set_system_owner(f->w, 7u);
    ASSERT_TRUE(DE_HANDLE_VALID(
        de_system_add(f->w, &(de_system_desc){.name = "game",
                                              .schedule = DE_SCHEDULE_UPDATE,
                                              .fn = owner_fn,
                                              .user = &s,
                                              .flags = DE_SYSTEM_EXCLUSIVE})));
    de__world_set_system_owner(f->w, 0u);
    frame(f);
    EXPECT_EQ(de__world_system_count_by_owner(f->w, 7u), 2u);
    EXPECT_EQ(de__world_remove_systems_by_owner(f->w, 7u), 2u);
}

/* ---- A non-exclusive system still asserts ---------------------------------------------------- */

static jmp_buf g_panic_jmp;
static int g_panic_calls;
static char g_panic_msg[512];

static void longjmp_hook(const de_panic_info *info, void *user) {
    (void)user;
    ++g_panic_calls;
    snprintf(g_panic_msg, sizeof g_panic_msg, "%s", info->message);
    longjmp(g_panic_jmp, 1);
}

static i32 run_update_thread(void *p) {
    de_world *w = (de_world *)p;
    if (setjmp(g_panic_jmp) == 0)
        (void)de_world_run_schedule(w, DE_SCHEDULE_UPDATE, 0.0f, 0.0f);
    return 0;
}

typedef struct shared_state {
    de_system target;
} shared_state;

static void shared_remove_fn(de_system_ctx *ctx) {
    de_system_remove(ctx->world, ((shared_state *)ctx->user)->target);
}

TEST_F(sysdefer, non_exclusive_still_asserts, ecs_fx) {
    if (!CHECKS_ON) {
        SKIP("asserts are compiled out in Release");
        return;
    }
    run_log log = {0};
    log_sys t = {&log, "target"};
    shared_state s;
    s.target = add_logger(f, &t, DE_SCHEDULE_POST_UPDATE, NULL, 0);
    ASSERT_TRUE(DE_HANDLE_VALID(
        de_system_add(f->w, &(de_system_desc){.name = "shared",
                                              .schedule = DE_SCHEDULE_UPDATE,
                                              .fn = shared_remove_fn,
                                              .user = &s})));
    const int before = g_panic_calls;
    g_panic_msg[0] = '\0';
    de_panic_set_hook(longjmp_hook, NULL);
    de_thread *th = NULL;
    ASSERT_EQ(de_thread_create(run_update_thread, f->w, "sysdefer-death", DE_THREAD_NORMAL, 0, &th),
              DE_OK);
    (void)de_thread_join(th);
    de_panic_set_hook(NULL, NULL);
    EXPECT_NE(g_panic_calls, before);
    EXPECT_TRUE(strstr(g_panic_msg, "in_schedule") != NULL);
    rebuild_world(f, NULL); /* the world is left mid-schedule */
}
