/* Tests for the share sheet (de_share.h, DENG-984): argument checks, names and the stub backend
 * (every platform but iOS and iPadOS, so every host that runs these tests). Headless. The iOS
 * backend needs a device check. */
#include "de_test.h"

#include <dengine/de_share.h>

#include "platform/share_internal.h"

#include <math.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(TARGET_OS_IOS) && TARGET_OS_IOS
#define TEST_SHARE_STUB 0
#else
#define TEST_SHARE_STUB 1
#endif

static const u8 k_px[4 * 2 * 2] = {0};

TEST(share, validate_accepts_good_requests) {
    EXPECT_EQ(de_share_validate(&(de_share_request){.text = "hello"}), DE_OK);
    EXPECT_EQ(de_share_validate(&(de_share_request){.url = "https://example.com/x"}), DE_OK);
    EXPECT_EQ(de_share_validate(&(de_share_request){.url = "my-app+v1.x://open"}), DE_OK);
    EXPECT_EQ(de_share_validate(&(de_share_request){.image_path = "/tmp/a.png"}), DE_OK);
    EXPECT_EQ(de_share_validate(&(de_share_request){
                  .image_rgba = k_px, .image_width = 2, .image_height = 2}), DE_OK);
    EXPECT_EQ(de_share_validate(&(de_share_request){
                  .text = "t", .url = "https://e.com", .image_path = "a.png",
                  .anchor = {.valid = true, .x = 1, .y = 2, .w = 30, .h = 40}}), DE_OK);
}

TEST(share, validate_rejects_empty_requests) {
    EXPECT_EQ(de_share_validate(NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_share_validate(&(de_share_request){0}), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_share_validate(&(de_share_request){.text = "", .url = "", .image_path = ""}),
              DE_ERR_INVALID_ARGUMENT);
}

TEST(share, validate_rejects_bad_urls) {
    EXPECT_EQ(de_share_validate(&(de_share_request){.url = "example.com"}),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_share_validate(&(de_share_request){.url = "://x"}), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_share_validate(&(de_share_request){.url = "1http://x"}), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_share_validate(&(de_share_request){.url = "https://"}), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_share_validate(&(de_share_request){.text = "t", .url = ""}),
              DE_ERR_INVALID_ARGUMENT);
}

TEST(share, validate_rejects_bad_images) {
    EXPECT_EQ(de_share_validate(&(de_share_request){
                  .image_rgba = k_px, .image_width = 0, .image_height = 2}),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_share_validate(&(de_share_request){
                  .image_rgba = k_px, .image_width = 2, .image_height = DE_SHARE_IMAGE_SIDE_MAX + 1}),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_share_validate(&(de_share_request){
                  .image_rgba = k_px, .image_width = 2, .image_height = 2, .image_path = "a.png"}),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_share_validate(&(de_share_request){
                  .text = "t", .image_width = 2, .image_height = 2}),
              DE_ERR_INVALID_ARGUMENT);
}

TEST(share, validate_rejects_long_strings) {
    static char text[DE_SHARE_TEXT_MAX + 2];
    for (size_t i = 0; i < sizeof text - 1; i++)
        text[i] = 'a';
    EXPECT_EQ(de_share_validate(&(de_share_request){.text = text}), DE_ERR_INVALID_ARGUMENT);
    text[DE_SHARE_TEXT_MAX] = '\0';
    EXPECT_EQ(de_share_validate(&(de_share_request){.text = text}), DE_OK);
    static char path[DE_SHARE_PATH_MAX + 2];
    for (size_t i = 0; i < sizeof path - 1; i++)
        path[i] = 'p';
    EXPECT_EQ(de_share_validate(&(de_share_request){.image_path = path}),
              DE_ERR_INVALID_ARGUMENT);
}

TEST(share, validate_rejects_bad_anchors) {
    de_share_request r = {.text = "t", .anchor = {.valid = true, .w = -1.0f}};
    EXPECT_EQ(de_share_validate(&r), DE_ERR_INVALID_ARGUMENT);
    r.anchor = (de_share_anchor){.valid = true, .x = NAN};
    EXPECT_EQ(de_share_validate(&r), DE_ERR_INVALID_ARGUMENT);
    r.anchor = (de_share_anchor){.valid = true, .h = INFINITY};
    EXPECT_EQ(de_share_validate(&r), DE_ERR_INVALID_ARGUMENT);
    /* An anchor that is not marked valid is ignored. */
    r.anchor = (de_share_anchor){.valid = false, .x = NAN};
    EXPECT_EQ(de_share_validate(&r), DE_OK);
}

TEST(share, names) {
    EXPECT_STREQ(de_share_outcome_name(DE_SHARE_COMPLETED), "completed");
    EXPECT_STREQ(de_share_outcome_name(DE_SHARE_CANCELLED), "cancelled");
    EXPECT_STREQ(de_share_outcome_name((de_share_outcome)99), "?");
}

#if TEST_SHARE_STUB
static int g_called;
static void on_done(de_share_outcome o, const char *type, void *user) {
    (void)o; (void)type; (void)user;
    g_called++;
}

TEST(share, stub_reports_unsupported) {
    EXPECT_FALSE(de_share_is_supported());
    g_called = 0;
    de_share_request r = {.text = "hi", .fn = on_done};
    EXPECT_EQ(de_share_present(&r), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(g_called, 0);
}

TEST(share, stub_checks_arguments_first) {
    EXPECT_EQ(de_share_present(NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_share_present(&(de_share_request){0}), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_share_present(&(de_share_request){.url = "nope"}), DE_ERR_INVALID_ARGUMENT);
}
#endif
