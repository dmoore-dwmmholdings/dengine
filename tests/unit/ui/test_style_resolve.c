#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "style_theme_bench.h"
#include "asset/hot_reload_internal.h"
TEST_F(ui_style_resolve, specificity_sheet_order_state_and_class_removal, ui_fx) {
    ASSERT_EQ(style_install(f->ui, "[style.button]\nopacity=0.1\n[style.\".danger\"]\nopacity=0."
                                   "2\n[style.\"button.danger:hover\"]\nopacity=0.9"),
              DE_OK);
    ASSERT_EQ(style_install(f->ui, "[style.\".danger\"]\nopacity=0.3"), DE_OK);
    de_entity root = ui_node(f, (de_entity){0}), a = style_button(f, root, NULL),
              b = style_button(f, root, "danger");
    style_step(f, 0);
    EXPECT_FLOAT_EQ(style_get(f, a).opacity, .1f, .00001f);
    EXPECT_FLOAT_EQ(style_get(f, b).opacity, .3f, .00001f);
    style_step(f, 0);
    EXPECT_EQ(de_ui_get_style_stats(f->ui).entities_restyled, 0u);
    DeUiInteractionState *interaction = de_entity_add(f->world, b, f->ui->ids.state);
    interaction->hovered = true;
    style_step(f, 0);
    EXPECT_EQ(de_ui_get_style_stats(f->ui).entities_restyled, 1u);
    EXPECT_FLOAT_EQ(style_get(f, b).opacity, .9f, .00001f);
    ui_node_edit(f, b)->style_class = (de_name){0};
    style_step(f, 0);
    EXPECT_FLOAT_EQ(style_get(f, b).opacity, .1f, .00001f);
}
TEST_F(ui_style_resolve, focus_pressed_disabled_and_preserve_unset_fields, ui_fx) {
    ASSERT_EQ(style_install(f->ui,
                            "[style.\"button:focus\"]\nopacity=0.2\n[style.\"button:pressed\"]"
                            "\nopacity=0.4\n[style.\"button:disabled\"]\nopacity=0.6"),
              DE_OK);
    de_entity e = style_button(f, (de_entity){0}, NULL);
    DeUiStyle *own = de_entity_add(f->world, e, f->ui->ids.style);
    own->corner_radius = 7;
    DeUiInteractionState *s = de_entity_add(f->world, e, f->ui->ids.state);
    s->focused = true;
    style_step(f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, .2f, 0);
    s = de_entity_get(f->world, e, f->ui->ids.state);
    s->pressed = true;
    style_step(f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, .4f, 0);
    s = de_entity_get(f->world, e, f->ui->ids.state);
    s->disabled = true;
    style_step(f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, .6f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).corner_radius, 7, 0);
}
TEST_F(ui_style_resolve, changing_property_masks_preserves_latest_authored_values, ui_fx) {
    ASSERT_EQ(style_install(f->ui, "[style.\".opacity\"]\nopacity=0.2\n"
                                   "[style.\".radius\"]\nradius=20"),
              DE_OK);
    de_entity e = style_button(f, (de_entity){0}, "opacity");
    DeUiStyle *own = de_entity_add(f->world, e, f->ui->ids.style);
    own->opacity = 1;
    own->corner_radius = 3;
    style_step(f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, .2f, 0);
    own = de_entity_get(f->world, e, f->ui->ids.style);
    own->opacity = .8f;     /* Authored edit to a previously controlled property. */
    own->corner_radius = 7; /* Authored edit before this property enters the cascade. */
    ui_node_edit(f, e)->padding[0] = (de_ui_len){DE_UI_PX, 11};
    ui_node_edit(f, e)->style_class = de_name_from("radius");
    style_step(f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, .8f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).corner_radius, 20, 0);
    EXPECT_FLOAT_EQ(ui_node_edit(f, e)->padding[0].value, 11, 0);
    ui_node_edit(f, e)->style_class = (de_name){0};
    style_step(f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, .8f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).corner_radius, 7, 0);
    EXPECT_FLOAT_EQ(ui_node_edit(f, e)->padding[0].value, 11, 0);
}
TEST_F(ui_style_resolve, shared_cascade_keeps_entity_values_and_selector_revision_isolation,
       ui_fx) {
    ASSERT_EQ(style_install(f->ui, "[vars]\nprimary='#000'\n[theme.dark.vars]\nprimary='#fff'\n"
                                   "[style.\".shared\"]\nopacity=0.4\nbackground='$primary'\n"
                                   "[style.\"button.shared\"]\nopacity=0.2\n"
                                   "[style.\"button.shared:hover\"]\nopacity=0.7\n"),
              DE_OK);
    enum { N = 64 };
    de_entity entities[N];
    for (u32 i = 0; i < N; ++i) {
        entities[i] = style_button(f, (de_entity){0}, "shared");
        DeUiStyle *own = de_entity_add(f->world, entities[i], f->ui->ids.style);
        own->opacity = .8f;
        own->corner_radius = (f32)i;
        if (i % 4 == 0) {
            DeUiWidgetType *widget = de_entity_get(f->world, entities[i], f->ui->style->widget);
            widget->type = DE_UI_WIDGET_TEXT;
        } else if (i % 4 == 1) {
            DeUiInteractionState *interaction =
                de_entity_add(f->world, entities[i], f->ui->ids.state);
            interaction->hovered = true;
        }
    }
    for (u32 phase = 0; phase < 3; ++phase) {
        if (phase == 1)
            ASSERT_EQ(de_ui_set_theme(f->ui, "dark"), DE_OK);
        if (phase == 2)
            for (u32 i = 0; i < N; i += 2)
                ui_node_edit(f, entities[i])->style_class = (de_name){0};
        style_step(f, 0);
        for (u32 i = 0; i < N; ++i) {
            DeUiStyle value = style_get(f, entities[i]);
            bool removed = phase == 2 && !(i & 1);
            f32 opacity = removed ? .8f : i % 4 == 0 ? .4f : i % 4 == 1 ? .7f : .2f;
            EXPECT_FLOAT_EQ(value.opacity, opacity, .00001f);
            EXPECT_FLOAT_EQ(value.corner_radius, (f32)i, 0);
            if (!removed)
                EXPECT_FLOAT_EQ(value.background.x, phase ? 1.f : 0.f, 0);
        }
    }
}
TEST_F(ui_style_resolve, theme_2000_node_budget_and_idle_counter, ui_fx) {
    u32 restyled = 0;
    double ms = style_theme_bench_run(f, &restyled);
    ASSERT_TRUE(ms >= 0.0);
    /* The neutral root has no matching rule and needs no style publication. */
    EXPECT_EQ(restyled, 2000u);
    /* Loaded budget; the strict 1 ms check is ui_style_strict (Release/Shipping only). */
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
    (void)ms; /* the simulator shares the host CPU with the build: timed, not budgeted */
#else
    EXPECT_TRUE(ms <= STYLE_THEME_BENCH_LOADED_BUDGET_MS);
#endif
    style_step(f, 0);
    EXPECT_EQ(de_ui_get_style_stats(f->ui).entities_restyled, 0u);
}
TEST_F(ui_style_resolve, visual_theme_changes_preserve_layout_and_authored_border_changes_reflow,
       ui_fx) {
    ASSERT_EQ(style_install(f->ui, "[vars]\nprimary='#000'\n[theme.dark.vars]\nprimary='#fff'\n"
                                   "[style.button]\nbackground='$primary'"),
              DE_OK);
    de_entity root = ui_node(f, (de_entity){0}), child = style_button(f, root, NULL);
    ui_node_edit(f, root)->width = (de_ui_len){DE_UI_PX, 100};
    ui_node_edit(f, root)->height = (de_ui_len){DE_UI_PX, 80};
    ui_node_edit(f, child)->width = (de_ui_len){DE_UI_PX, 20};
    ui_node_edit(f, child)->height = (de_ui_len){DE_UI_PX, 10};
    style_step(f, 0);
    const de_vec4 before = ui_rect(f, child);
    ASSERT_EQ(de_ui_set_theme(f->ui, "dark"), DE_OK);
    style_step(f, 0);
    EXPECT_FLOAT_EQ(style_get(f, child).background.x, 1, 0);
    EXPECT_EQ(de_ui_get_style_stats(f->ui).entities_restyled, 1u);
    EXPECT_EQ(de_ui_get_layout_stats(f->ui).nodes_laid_out, 0u);
    EXPECT_EQ(de_ui_get_layout_stats(f->ui).nodes_measured, 0u);
    expect_rect(ui_rect(f, child), before.x, before.y, before.z, before.w);
    DeUiStyle *style = de_entity_get(f->world, child, f->ui->ids.style);
    style->opacity = .5f;
    style->corner_radius = 7;
    style->border_color = (de_vec4){1, 0, 0, 1};
    style_step(f, 0);
    EXPECT_EQ(de_ui_get_layout_stats(f->ui).nodes_laid_out, 0u);
    EXPECT_FLOAT_EQ(style_get(f, child).opacity, .5f, 0);
    style = de_entity_add(f->world, root, f->ui->ids.style);
    style->border_width = 4;
    style_step(f, 0);
    EXPECT_TRUE(de_ui_get_layout_stats(f->ui).nodes_laid_out > 0);
    expect_rect(ui_rect(f, child), 4, 4, 20, 10);
    style = de_entity_get(f->world, root, f->ui->ids.style);
    style->border_width = 8;
    style_step(f, 0);
    expect_rect(ui_rect(f, child), 8, 8, 20, 10);
    de_entity_remove(f->world, root, f->ui->ids.style);
    style_step(f, 0);
    expect_rect(ui_rect(f, child), 0, 0, 20, 10);
}
TEST_F(ui_style_resolve, themed_border_width_updates_and_restores_content_geometry, ui_fx) {
    ASSERT_EQ(style_install(f->ui, "[vars]\nedge=0\n[theme.dark.vars]\nedge=4\n"
                                   "[style.\".border\"]\nborder_width='$edge'"),
              DE_OK);
    de_entity root = ui_node(f, (de_entity){0}), child = ui_node(f, root);
    ui_node_edit(f, root)->style_class = de_name_from("border");
    ui_node_edit(f, root)->width = (de_ui_len){DE_UI_PX, 100};
    ui_node_edit(f, root)->height = (de_ui_len){DE_UI_PX, 80};
    ui_node_edit(f, child)->width = (de_ui_len){DE_UI_PX, 20};
    ui_node_edit(f, child)->height = (de_ui_len){DE_UI_PX, 10};
    style_step(f, 0);
    expect_rect(ui_rect(f, child), 0, 0, 20, 10);
    ASSERT_EQ(de_ui_set_theme(f->ui, "dark"), DE_OK);
    style_step(f, 0);
    EXPECT_TRUE(de_ui_get_layout_stats(f->ui).nodes_laid_out > 0);
    expect_rect(ui_rect(f, child), 4, 4, 20, 10);
    ASSERT_EQ(de_ui_set_theme(f->ui, ""), DE_OK);
    style_step(f, 0);
    EXPECT_TRUE(de_ui_get_layout_stats(f->ui).nodes_laid_out > 0);
    expect_rect(ui_rect(f, child), 0, 0, 20, 10);
    style_step(f, 0);
    EXPECT_EQ(de_ui_get_layout_stats(f->ui).nodes_laid_out, 0u);
}

TEST_F(ui_style_resolve, new_style_component_does_not_relayout_unchanged_next_frame, ui_fx) {
    de_entity root = ui_node(f, (de_entity){0}), button = style_button(f, root, NULL);
    EXPECT_FALSE(de_entity_has(f->world, button, f->ui->ids.style));
    style_step(f, 0);
    EXPECT_TRUE(de_entity_has(f->world, button, f->ui->ids.style));
    EXPECT_FALSE(de_entity_has(f->world, root, f->ui->ids.style));
    EXPECT_EQ(de_ui_get_layout_stats(f->ui).nodes_laid_out, 2u);
    style_step(f, 0);
    EXPECT_EQ(de_ui_get_layout_stats(f->ui).nodes_laid_out, 0u);
    /* A previously neutral node still starts matching after an authored class edit. */
    ASSERT_EQ(style_install(f->ui, "[style.\".late\"]\nborder_width=3"), DE_OK);
    ui_node_edit(f, root)->style_class = de_name_from("late");
    style_step(f, 0);
    EXPECT_FLOAT_EQ(style_get(f, root).border_width, 3, 0);
    style_step(f, 0);
    EXPECT_EQ(de_ui_get_layout_stats(f->ui).nodes_laid_out, 0u);
}
#include <stdlib.h>
/* DENG-1235: a pinned background beats the widget rule on the first frame, later frames and
 * every interaction state, while the rule keeps controlling the unpinned fields. Defined on every
 * platform: the DENG-1405 test below the non-Windows block uses it too (DENG-1440). */
#define PIN_RULES                                                                                  \
    "[style.button]\nbackground='#ff0000'\nradius=4\n"                                          \
    "[style.\"button:hover\"]\nbackground='#0000ff'\nopacity=0.5\n"                           \
    "[style.\"button:pressed\"]\nbackground='#00ff00'\nopacity=0.25"
#if !defined(_WIN32)
#include <unistd.h>
TEST_F(ui_style_resolve, pinned_background_survives_theme_and_later_frames, ui_fx) {
    ASSERT_EQ(style_install(f->ui, PIN_RULES), DE_OK);
    de_entity e = style_button(f, (de_entity){0}, NULL);
    const de_vec4 own = {0.f, .5f, 0.f, 1.f};
    ASSERT_EQ(de_ui_set_background(f->ui, e, own), DE_OK);
    for (u32 i = 0; i < 4; ++i) {
        style_step(f, 1.f / 60.f);
        EXPECT_FLOAT_EQ(style_get(f, e).background.x, 0.f, 0);
        EXPECT_FLOAT_EQ(style_get(f, e).background.y, .5f, 0);
        EXPECT_FLOAT_EQ(style_get(f, e).background.z, 0.f, 0);
        EXPECT_FLOAT_EQ(style_get(f, e).corner_radius, 4.f, 0); /* unpinned field still themed */
    }
    /* A later explicit write is kept, not reverted to the first value or the rule. */
    const de_vec4 next = {.25f, .25f, .75f, 1.f};
    ASSERT_EQ(de_ui_set_background(f->ui, e, next), DE_OK);
    style_step(f, 1.f / 60.f);
    EXPECT_FLOAT_EQ(style_get(f, e).background.z, .75f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).corner_radius, 4.f, 0);
}
TEST_F(ui_style_resolve, pinned_background_before_first_resolve_and_after_theme_applied, ui_fx) {
    ASSERT_EQ(style_install(f->ui, PIN_RULES), DE_OK);
    de_entity themed = style_button(f, (de_entity){0}, NULL);
    style_step(f, 1.f / 60.f);
    EXPECT_FLOAT_EQ(style_get(f, themed).background.x, 1.f, 0);
    /* Pinned after the rule applied, with the value the rule produced overwritten. */
    ASSERT_EQ(de_ui_set_background(f->ui, themed, (de_vec4){0.f, 1.f, 1.f, 1.f}), DE_OK);
    style_step(f, 1.f / 60.f);
    EXPECT_FLOAT_EQ(style_get(f, themed).background.x, 0.f, 0);
    EXPECT_FLOAT_EQ(style_get(f, themed).background.y, 1.f, 0);
    /* Writing the very colour the rule produced still sticks once the rule changes. */
    ASSERT_EQ(de_ui_pin_style(f->ui, themed, "background", false), DE_OK);
    style_step(f, 1.f / 60.f);
    EXPECT_FLOAT_EQ(style_get(f, themed).background.x, 1.f, 0); /* rule is back */
    EXPECT_FLOAT_EQ(style_get(f, themed).background.y, 0.f, 0);
}
TEST_F(ui_style_resolve, theme_still_applies_when_nothing_is_pinned, ui_fx) {
    ASSERT_EQ(style_install(f->ui, PIN_RULES), DE_OK);
    de_entity pinned = style_button(f, (de_entity){0}, NULL);
    de_entity plain = style_button(f, (de_entity){0}, NULL);
    ASSERT_EQ(de_ui_set_background(f->ui, pinned, (de_vec4){0.f, .5f, 0.f, 1.f}), DE_OK);
    style_step(f, 1.f / 60.f);
    EXPECT_FLOAT_EQ(style_get(f, plain).background.x, 1.f, 0);
    EXPECT_FLOAT_EQ(style_get(f, plain).background.z, 0.f, 0);
    EXPECT_FLOAT_EQ(style_get(f, plain).corner_radius, 4.f, 0);
    EXPECT_FLOAT_EQ(style_get(f, pinned).background.y, .5f, 0);
    EXPECT_EQ(de_ui_pin_style(f->ui, plain, "no_such_property", true), DE_ERR_INVALID_ARGUMENT);
}
TEST_F(ui_style_resolve, pinned_background_holds_through_hover_and_pressed, ui_fx) {
    ASSERT_EQ(style_install(f->ui, PIN_RULES), DE_OK);
    de_entity e = style_button(f, (de_entity){0}, NULL);
    ASSERT_EQ(de_ui_set_background(f->ui, e, (de_vec4){0.f, .5f, 0.f, 1.f}), DE_OK);
    DeUiInteractionState *s = de_entity_add(f->world, e, f->ui->ids.state);
    style_step(f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, 1.f, 0);
    s->hovered = true;
    style_step(f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).background.y, .5f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).background.z, 0.f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, .5f, 0); /* state rule still drives unpinned fields */
    s = de_entity_get(f->world, e, f->ui->ids.state);
    s->pressed = true;
    style_step(f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).background.y, .5f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, .25f, 0);
    s = de_entity_get(f->world, e, f->ui->ids.state);
    s->hovered = s->pressed = false;
    style_step(f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).background.y, .5f, 0);
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, 1.f, 0);
}
TEST_F(ui_style_resolve, registered_asset_blob_and_real_hot_reload_keep_old_on_error, ui_fx) {
    char directory[] = "/tmp/deng-ui-style-XXXXXX";
    ASSERT_TRUE(mkdtemp(directory) != NULL);
    ASSERT_EQ(de_fs_mount("uistyle", directory, DE_MOUNT_WRITABLE, 0), DE_OK);
    const char *manifest = "[project]\nasset_root='.'\nversion=1\n[assets]\n'ui/"
                           "style'={type='ui_style',source='style.toml'}\n'ui/"
                           "blobstyle'={type='blob',source='blob.toml'}\n";
    const char *first = "[style.button]\nopacity=0.2\n", *blob = "[style.\".danger\"]\nradius=9\n";
    ASSERT_EQ(de_file_write_all_atomic("uistyle:/assets.toml", manifest, strlen(manifest)), DE_OK);
    ASSERT_EQ(de_file_write_all_atomic("uistyle:/style.toml", first, strlen(first)), DE_OK);
    ASSERT_EQ(de_file_write_all_atomic("uistyle:/blob.toml", blob, strlen(blob)), DE_OK);
    de_ui_destroy(f->ui);
    f->ui = NULL;
    ASSERT_EQ(de_asset_system_create(&(de_asset_system_desc){.hot_reload = true}, &f->assets),
              DE_OK);
    ASSERT_EQ(
        de_ui_create(&(de_ui_desc){.assets = f->assets, .max_nodes = 6000, .reference_height = 100},
                     &f->ui),
        DE_OK);
    de_ui_attach(f->ui, f->world);
    de_ui_set_viewport(f->ui, 400, 100, (de_window_insets){0});
    ASSERT_EQ(de_asset_manifest_load(f->assets, "uistyle:/assets.toml"), DE_OK);
    de_asset_id ids[] = {de_asset_id_from("ui/style"), de_asset_id_from("ui/blobstyle")};
    de_blob sheet = de_ui_stylesheet(f->ui, ids[0]), blobhandle = de_asset_blob(f->assets, ids[1]);
    ASSERT_TRUE(sheet.id);
    ASSERT_TRUE(blobhandle.id);
    f->load = de_asset_load_many(f->assets, ids, 2, 0);
    ASSERT_EQ(de_asset_wait(f->assets, f->load, 30000000000ULL), DE_LOAD_READY);
    ASSERT_EQ(de_ui_load_stylesheet(f->ui, sheet), DE_OK);
    ASSERT_EQ(de_ui_load_stylesheet(f->ui, blobhandle), DE_OK);
    de_entity e = style_button(f, (de_entity){0}, "danger");
    style_step(f, 1.f / 60.f);
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, .2f, .00001f);
    EXPECT_FLOAT_EQ(style_get(f, e).corner_radius, 9, 0);
    // The asset system creates source watches on the update following publication.
    de_asset_system_update(f->assets, f->world);
    de_sleep_ns(200000000);
    const char *updated = "[style.button]\nopacity=0.8\n";
    ASSERT_EQ(de_file_write_all_atomic("uistyle:/style.toml", updated, strlen(updated)), DE_OK);
#if DE__ASSET_RELOAD_ENABLED
    STYLE_TEST_NOTIFY_CHANGE(f->assets, "uistyle:/style.toml");
    u64 end = de_time_now_ns() + STYLE_TEST_RELOAD_WAIT_NS;
    do {
        de_asset_system_update(f->assets, f->world);
        style_step(f, 1.f / 60.f);
        if (fabsf(style_get(f, e).opacity - .8f) < .00001f)
            break;
        de_sleep_ns(1000000);
    } while (de_time_now_ns() < end);
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, .8f, .00001f);
    const char *broken = "[style.button]\nopacity='broken'\n";
    ASSERT_EQ(de_file_write_all_atomic("uistyle:/style.toml", broken, strlen(broken)), DE_OK);
    STYLE_TEST_NOTIFY_CHANGE(f->assets, "uistyle:/style.toml");
    end = de_time_now_ns() + STYLE_TEST_RELOAD_WAIT_NS;
    char error[256] = {0};
    de_result reload_error = DE_OK;
    do {
        de_asset_system_update(f->assets, f->world);
        style_step(f, 1.f / 60.f);
        reload_error = de_asset_last_error(f->assets, ids[0], error, sizeof error);
        if (reload_error != DE_OK)
            break;
        de_sleep_ns(1000000);
    } while (de_time_now_ns() < end);
    EXPECT_EQ(reload_error, DE_ERR_PARSE);
    EXPECT_TRUE(strstr(error, "line") != NULL);
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, .8f, .00001f);
#else
    /* Cooked runtime configurations intentionally ignore source changes. Drive
     * notifications explicitly so the no-reload assertion needs no watch delay. */
    de__asset_reload_on_change(f->assets, "uistyle:/style.toml", DE_WATCH_MODIFIED, false);
    for (u32 i = 0; i < 8; ++i) {
        de_asset_system_update(f->assets, f->world);
        style_step(f, 1.f / 60.f);
    }
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, .2f, .00001f);
    const char *broken = "[style.button]\nopacity='broken'\n";
    ASSERT_EQ(de_file_write_all_atomic("uistyle:/style.toml", broken, strlen(broken)), DE_OK);
    de__asset_reload_on_change(f->assets, "uistyle:/style.toml", DE_WATCH_MODIFIED, false);
    for (u32 i = 0; i < 8; ++i) {
        de_asset_system_update(f->assets, f->world);
        style_step(f, 1.f / 60.f);
    }
    char error[256] = {0};
    EXPECT_EQ(de_asset_last_error(f->assets, ids[0], error, sizeof error), DE_OK);
    EXPECT_FLOAT_EQ(style_get(f, e).opacity, .2f, .00001f);
    EXPECT_FLOAT_EQ(style_get(f, e).corner_radius, 9, 0);
    de__asset_reload_stats stats;
    de__asset_reload_get_stats(f->assets, &stats);
    EXPECT_EQ(stats.started, 0u);
#endif
    de_ui_destroy(f->ui);
    f->ui = NULL;
    de_asset_release(f->assets, f->load);
    f->load = (de_load_handle){0};
    de_asset_system_destroy(f->assets);
    f->assets = NULL;
    ASSERT_EQ(de_file_delete("uistyle:/assets.toml"), DE_OK);
    ASSERT_EQ(de_file_delete("uistyle:/style.toml"), DE_OK);
    ASSERT_EQ(de_file_delete("uistyle:/blob.toml"), DE_OK);
    ASSERT_EQ(de_fs_unmount("uistyle", directory), DE_OK);
    EXPECT_EQ(rmdir(directory), 0);
}
#endif
/* DENG-1405: the cache probe must run past a dead entity's slot, so a live entity whose entry sits
 * later in the same chain keeps its pins and authored snapshot and gets no duplicate entry. */
static u32 style_cache_entries_for(const de_ui_style_system *s, u32 capacity, de_entity e) {
    u32 n = 0;
    for (u32 i = 0; i < capacity; ++i)
        n += s->cache[i].entity.bits == e.bits;
    return n;
}
static u32 style_cache_bucket(u32 capacity, de_entity e) {
    u64 h = e.bits;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return (u32)h & (capacity - 1);
}
TEST_F(ui_style_resolve, live_entry_after_dead_slot_keeps_pin_and_has_no_duplicate, ui_fx) {
    ASSERT_EQ(style_install(f->ui, PIN_RULES), DE_OK);
    u32 cap = f->ui->hash_capacity;
    /* Spawn buttons until two start in the same bucket: D is inserted first, E lands after it. */
    de_entity d = {0}, e = {0};
    de_entity *first = calloc(cap, sizeof *first);
    ASSERT_TRUE(first != NULL);
    const de_vec4 own = {0.f, .5f, 0.f, 1.f};
    for (u32 i = 0; i < cap * 4 && !e.bits; ++i) {
        de_entity n = style_button(f, (de_entity){0}, NULL);
        u32 b = style_cache_bucket(cap, n);
        if (!first[b].bits)
            first[b] = n;
        else {
            d = first[b];
            e = n;
        }
    }
    free(first);
    ASSERT_TRUE(e.bits != 0);
    ASSERT_EQ(de_ui_set_background(f->ui, e, own), DE_OK);
    style_step(f, 1.f / 60.f);
    de_ui_style_system *s = f->ui->style;
    ASSERT_EQ(style_cache_entries_for(s, cap, e), 1u);
    /* Cache insertion follows query order, so make E the entry that sits later in the chain. */
    u32 di = cap, ei = cap;
    for (u32 i = 0; i < cap; ++i) {
        if (s->cache[i].entity.bits == d.bits)
            di = i;
        if (s->cache[i].entity.bits == e.bits)
            ei = i;
    }
    ASSERT_TRUE(di < cap && ei < cap);
    if (ei < di) {
        de_entity t = d;
        d = e;
        e = t;
        ASSERT_EQ(de_ui_set_background(f->ui, e, own), DE_OK);
        style_step(f, 1.f / 60.f);
    }
    de_entity_despawn(f->world, d);
    for (u32 frame = 0; frame < 3; ++frame) {
        style_step(f, 1.f / 60.f);
        EXPECT_FLOAT_EQ(style_get(f, e).background.x, 0.f, 0);
        EXPECT_FLOAT_EQ(style_get(f, e).background.y, .5f, 0);
        EXPECT_EQ(style_cache_entries_for(s, cap, e), 1u);
    }
    /* Hover on and off restores the pinned value, not a stylesheet-polluted snapshot. */
    ((DeUiInteractionState *)de_entity_add(f->world, e, f->ui->ids.state))->hovered = true;
    style_step(f, 1.f / 60.f);
    ((DeUiInteractionState *)de_entity_get(f->world, e, f->ui->ids.state))->hovered = false;
    style_step(f, 1.f / 60.f);
    EXPECT_FLOAT_EQ(style_get(f, e).background.y, .5f, 0);
    EXPECT_EQ(style_cache_entries_for(s, cap, e), 1u);
}
/* DENG-1406: an unchanged node never reaches the cascade; every input change does. */
static u32 style_visits(ui_fx *f) { return de_ui_get_style_stats(f->ui).cascade_rules_visited; }
TEST_F(ui_style_resolve, unchanged_tick_skips_cascade_and_each_change_does_not, ui_fx) {
    ASSERT_EQ(style_install(f->ui, "[style.button]\nopacity=0.1\n[style.\".a\"]\nopacity=0.2\n"
                                   "[style.\"button:hover\"]\nopacity=0.9\n[style.panel]\n"
                                   "radius=3"),
              DE_OK);
    de_entity root = ui_node(f, (de_entity){0}), b = style_button(f, root, NULL),
              p = ui_node(f, root);
    style_step(f, 0);
    EXPECT_TRUE(style_visits(f) > 0u);
    EXPECT_FLOAT_EQ(style_get(f, b).opacity, .1f, .00001f);
    style_step(f, 0); /* Nothing changed. */
    EXPECT_EQ(style_visits(f), 0u);
    EXPECT_EQ(de_ui_get_style_stats(f->ui).entities_restyled, 0u);
    /* State change. */
    ((DeUiInteractionState *)de_entity_add(f->world, b, f->ui->ids.state))->hovered = true;
    style_step(f, 0);
    EXPECT_TRUE(style_visits(f) > 0u);
    EXPECT_FLOAT_EQ(style_get(f, b).opacity, .9f, .00001f);
    style_step(f, 0);
    EXPECT_EQ(style_visits(f), 0u);
    /* Class change. */
    ui_node_edit(f, b)->style_class = de_name_from("a");
    style_step(f, 0);
    EXPECT_TRUE(style_visits(f) > 0u);
    EXPECT_FLOAT_EQ(style_get(f, b).opacity, .2f, .00001f);
    style_step(f, 0);
    EXPECT_EQ(style_visits(f), 0u);
    /* Pin change. */
    ASSERT_EQ(de_ui_set_background(f->ui, p, (de_vec4){1, 0, 0, 1}), DE_OK);
    style_step(f, 0); /* The cascade may come from the memo, but the node restyles. */
    EXPECT_EQ(de_ui_get_style_stats(f->ui).entities_restyled, 1u);
    EXPECT_FLOAT_EQ(style_get(f, p).background.x, 1.f, 0);
    style_step(f, 0);
    EXPECT_EQ(style_visits(f), 0u);
    /* Sheet (revision) change, as a hot reload or theme switch does. */
    ASSERT_EQ(style_install(f->ui, "[style.\".a\"]\nopacity=0.4"), DE_OK);
    style_step(f, 0);
    EXPECT_TRUE(style_visits(f) > 0u);
    EXPECT_FLOAT_EQ(style_get(f, b).opacity, .4f, .00001f);
    style_step(f, 0);
    EXPECT_EQ(style_visits(f), 0u);
}
