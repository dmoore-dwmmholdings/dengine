/* DENG-1232: focus tracking and de_ui_focused with no window, no swapchain and no renderer, as
 * in an offscreen or headless run. The UI never calls de_ui_set_viewport: the viewport is whatever
 * the headless defaults give, and nothing here depends on a display. */
#include "nav_test_util.h"
#include "render/renderer_internal.h"
static void off_setup(nav_fx *f) {
    f->input = input_test_create(NULL);
    ASSERT_TRUE(f->input);
    ASSERT_EQ(de_type_registry_create(NULL, &f->base.types), DE_OK);
    ASSERT_EQ(de_world_create(&(de_world_desc){.types = f->base.types}, &f->base.world), DE_OK);
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.input = f->input, .max_nodes = 512}, &f->base.ui),
              DE_OK);
    de_ui_attach(f->base.ui, f->base.world);
    ASSERT_TRUE(f->base.ui->focus->capture.id);
    f->root = ui_node(&f->base, DE_ENTITY_NULL);
    f->events = de_event_reader_create(f->base.world, f->base.ui->event);
}
TEST_F(ui_focus_offscreen, programmatic_focus_reads_back, nav_fx) {
    off_setup(f);
    de_ui *ui = f->base.ui;
    de_entity a = nav_node(f, f->root, 0, 0, 0, DE_UI_WIDGET_BUTTON);
    de_entity b = nav_node(f, f->root, 70, 0, 0, DE_UI_WIDGET_BUTTON);
    nav_frame(f);
    EXPECT_EQ(de_ui_focused(ui).bits, 0u);
    de_ui_set_focus(ui, a);
    EXPECT_EQ(de_ui_focused(ui).bits, a.bits);
    nav_frame(f);
    EXPECT_EQ(de_ui_focused(ui).bits, a.bits);
    de_ui_set_focus(ui, b);
    EXPECT_EQ(de_ui_focused(ui).bits, b.bits);
    de_ui_set_focus(ui, DE_ENTITY_NULL);
    EXPECT_EQ(de_ui_focused(ui).bits, 0u);
}
TEST_F(ui_focus_offscreen, keyboard_navigation, nav_fx) {
    off_setup(f);
    de_ui *ui = f->base.ui;
    de_entity a = nav_node(f, f->root, 0, 0, 0, DE_UI_WIDGET_BUTTON);
    de_entity b = nav_node(f, f->root, 0, 70, 0, DE_UI_WIDGET_BUTTON);
    de_entity c = nav_node(f, f->root, 70, 70, 0, DE_UI_WIDGET_BUTTON);
    nav_frame(f);
    nav_key(f, DE_KEY_TAB);
    EXPECT_EQ(de_ui_focused(ui).bits, a.bits);
    nav_key(f, DE_KEY_TAB);
    EXPECT_EQ(de_ui_focused(ui).bits, b.bits);
    nav_key(f, DE_KEY_RIGHT);
    EXPECT_EQ(de_ui_focused(ui).bits, c.bits);
    nav_key(f, DE_KEY_UP);
    EXPECT_NE(de_ui_focused(ui).bits, c.bits);
    EXPECT_TRUE(de_ui_focus_visible(ui));
}
TEST_F(ui_focus_offscreen, controller_navigation, nav_fx) {
    off_setup(f);
    de_ui *ui = f->base.ui;
    de_entity a = nav_node(f, f->root, 0, 0, 0, DE_UI_WIDGET_BUTTON);
    de_entity b = nav_node(f, f->root, 0, 70, 0, DE_UI_WIDGET_BUTTON);
    nav_frame(f);
    input_test_pad_add(f->input, 1, DE_PLATFORM_PAD_XBOX, 0, "pad");
    nav_frame(f);
    input_test_pad_button(f->input, 1, DE_PAD_RSHOULDER, true);
    nav_frame(f);
    input_test_pad_button(f->input, 1, DE_PAD_RSHOULDER, false);
    nav_frame(f);
    EXPECT_EQ(de_ui_focused(ui).bits, a.bits);
    input_test_pad_button(f->input, 1, DE_PAD_DPAD_DOWN, true);
    nav_frame(f);
    input_test_pad_button(f->input, 1, DE_PAD_DPAD_DOWN, false);
    nav_frame(f);
    EXPECT_EQ(de_ui_focused(ui).bits, b.bits);
    input_test_pad_button(f->input, 1, DE_PAD_DPAD_UP, true);
    nav_frame(f);
    EXPECT_EQ(de_ui_focused(ui).bits, a.bits);
}
#if DE_HAS_RENDER
/* An offscreen renderer (no window, null GPU backend) supplies the viewport instead of a window. */
TEST_F(ui_focus_offscreen, renderer_without_window_keyboard_and_controller, nav_fx) {
    de_gpu_device *device = NULL;
    de_renderer *renderer = NULL;
    f->input = input_test_create(NULL);
    ASSERT_TRUE(f->input);
    ASSERT_EQ(de_type_registry_create(NULL, &f->base.types), DE_OK);
    ASSERT_EQ(de_world_create(&(de_world_desc){.types = f->base.types}, &f->base.world), DE_OK);
    ASSERT_EQ(de_gpu_device_create(&(de_gpu_device_desc){.backend = DE_GPU_NULL}, &device), DE_OK);
    ASSERT_EQ(de_renderer_create(&(de_renderer_desc){.device = device, .types = f->base.types},
                                 &renderer),
              DE_OK);
    ASSERT_EQ(de_ui_create(&(de_ui_desc){.input = f->input, .renderer = renderer, .max_nodes = 512},
                           &f->base.ui),
              DE_OK);
    de_ui_attach(f->base.ui, f->base.world);
    f->root = ui_node(&f->base, DE_ENTITY_NULL);
    de_ui *ui = f->base.ui;
    de_entity a = nav_node(f, f->root, 0, 0, 0, DE_UI_WIDGET_BUTTON);
    de_entity b = nav_node(f, f->root, 0, 70, 0, DE_UI_WIDGET_BUTTON);
    nav_frame(f);
    nav_key(f, DE_KEY_TAB);
    EXPECT_EQ(de_ui_focused(ui).bits, a.bits);
    nav_key(f, DE_KEY_DOWN);
    EXPECT_EQ(de_ui_focused(ui).bits, b.bits);
    de_ui_set_focus(ui, a);
    EXPECT_EQ(de_ui_focused(ui).bits, a.bits);
    de_ui_destroy(ui);
    f->base.ui = NULL;
    de_renderer_destroy(renderer);
    de_gpu_device_destroy(device);
}
#endif
