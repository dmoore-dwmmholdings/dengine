/* test_screen_handover.c: a screen handover from inside a running system (DENG-1393).
 *
 * A game's exclusive system destroys the current de_ui (screen A) and creates and attaches the
 * next one (screen B) in the middle of a frame, the way Playfoil's LAN lobby hands over to the
 * play table. The ECS defers the system removes and adds of de_ui_destroy / de_ui_attach to the
 * end of the schedule run, so nothing asserts, A's systems never run again, and B lays out:
 *   - from UPDATE: B's layout system (POST_UPDATE) runs in the same frame;
 *   - from POST_UPDATE, ordered before A's layout: A's layout is skipped for the rest of that
 *     run and B's layout first runs on the next frame. */
#include "ui_test_util.h"

typedef struct handover {
    ui_fx *f;
    u32 runs;
    bool done;
    de_entity b_root;
} handover;

static void handover_fn(de_system_ctx *ctx) {
    handover *h = ctx->user;
    ++h->runs;
    if (h->done)
        return;
    h->done = true;
    ui_fx *f = h->f;
    de_ui_destroy(f->ui); /* screen A: removes its systems, query and resource */
    f->ui = NULL;
    de_ui *b = NULL;
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.reference_height = 100, .max_nodes = 64}, &b), DE_OK);
    de_ui_set_viewport(b, 200, 100, (de_window_insets){0});
    de_ui_attach(b, ctx->world); /* screen B: adds its systems (deferred) */
    f->ui = b;
    ASSERT_TRUE(b->world == ctx->world);
    ASSERT_TRUE(de_system_enabled(ctx->world, b->layout_system));
    h->b_root = ui_node(f, (de_entity){0}); /* an exclusive system may spawn at once */
}

static void add_handover(ui_fx *f, handover *h, de_schedule s) {
    const char *before[] = {DE_UI_LAYOUT_SYSTEM};
    ASSERT_TRUE(DE_HANDLE_VALID(
        de_system_add(f->world, &(de_system_desc){.name = "game.handover",
                                                  .schedule = s,
                                                  .fn = handover_fn,
                                                  .user = h,
                                                  .flags = DE_SYSTEM_EXCLUSIVE |
                                                           DE_SYSTEM_MAIN_THREAD,
                                                  .before = before,
                                                  .before_count = 1})));
}

static void frame(ui_fx *f) {
    ASSERT_EQ(de_world_run_schedule(f->world, DE_SCHEDULE_UPDATE, 1.f / 60, 0), DE_OK);
    ui_frame(f);
}

TEST_F(ui_handover, from_update_lays_out_same_frame, ui_fx) {
    de_entity a_root = ui_node(f, (de_entity){0});
    ui_frame(f);
    expect_rect(ui_rect(f, a_root), 0, 0, 400, 100);
    handover h = {.f = f};
    add_handover(f, &h, DE_SCHEDULE_UPDATE);
    frame(f);
    ASSERT_TRUE(h.done);
    expect_rect(ui_rect(f, h.b_root), 0, 0, 200, 100);
    frame(f);
    EXPECT_EQ(h.runs, 2u);
    expect_rect(ui_rect(f, h.b_root), 0, 0, 200, 100);
}

TEST_F(ui_handover, mid_post_update_skips_old_layout, ui_fx) {
    de_entity a_root = ui_node(f, (de_entity){0});
    ui_frame(f);
    expect_rect(ui_rect(f, a_root), 0, 0, 400, 100);
    handover h = {.f = f};
    add_handover(f, &h, DE_SCHEDULE_POST_UPDATE);
    ui_frame(f); /* the handover runs before A's layout; A's layout is skipped */
    ASSERT_TRUE(h.done);
    const DeUiNode *n = de_entity_get_const(f->world, h.b_root, f->ui->ids.node);
    ASSERT_TRUE(n);
    expect_rect(n->computed_rect, 0, 0, 0, 0); /* not laid out yet */
    ui_frame(f); /* B's layout runs */
    expect_rect(ui_rect(f, h.b_root), 0, 0, 200, 100);
    /* Back to a third screen from B, to show the swap repeats. */
    h.done = false;
    ui_frame(f);
    ui_frame(f);
    expect_rect(ui_rect(f, h.b_root), 0, 0, 200, 100);
}
