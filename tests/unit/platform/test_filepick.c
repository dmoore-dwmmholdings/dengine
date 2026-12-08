/* Tests for the file picker (de_filepick.h, DENG-1352): argument checks, the request and
 * completion state machine with a mocked backend (success with bytes and with a path, cancel,
 * error, busy, freeing, re-entry from the callback), and the stub backend. Headless. The iOS and
 * macOS backends need a device check. */
#include "de_test.h"

#include <dengine/de_filepick.h>
#include <dengine/de_memory.h>

#include "platform/filepick_internal.h"

#include <stdio.h>
#include <string.h>

/* ---- mock backend ---- */
static int g_present_calls;
static de_result g_present_result;
static de_filepick_delivery g_seen_delivery;
static de_filepick_source g_seen_source;

static de_result mock_present(void *user, const de_filepick_request *req) {
    (void)user;
    g_present_calls++;
    g_seen_delivery = req->delivery;
    g_seen_source = req->source;
    return g_present_result;
}
static const de__filepick_backend k_mock = {.user = NULL, .present = mock_present};

static int g_cb;
static de_filepick_outcome g_out;
static de_result g_res;
static size_t g_size;
static bool g_has_bytes, g_has_path;
static char g_name[32];
static u8 g_first[4];
static bool g_free_in_cb;
static bool g_reenter;
static de_result g_reenter_result;

static void on_pick(de_filepick_result *r, void *user) {
    (void)user;
    g_cb++;
    g_out = r->outcome;
    g_res = r->result;
    g_size = r->size;
    g_has_bytes = r->bytes != NULL;
    g_has_path = r->path != NULL;
    g_name[0] = '\0';
    if (r->name)
        snprintf(g_name, sizeof g_name, "%s", r->name);
    if (r->bytes && r->size >= 4)
        memcpy(g_first, r->bytes, 4);
    if (g_reenter)
        g_reenter_result = de_filepick_present(&(de_filepick_request){.fn = on_pick});
    if (g_free_in_cb)
        de_filepick_result_free(r);
}

static void setup(void) {
    g_present_calls = g_cb = 0;
    g_present_result = DE_OK;
    g_free_in_cb = true;
    g_reenter = false;
    g_size = 0;
    EXPECT_EQ(de__filepick_set_backend(&k_mock), DE_OK);
}
static void teardown(void) {
    EXPECT_EQ(de__filepick_set_backend(NULL), DE_OK);
}

static u8 *make_bytes(size_t n) {
    u8 *b = de__filepick_alloc(n);
    for (size_t i = 0; i < n; i++)
        b[i] = (u8)(i + 1);
    return b;
}

TEST(filepick, validate) {
    EXPECT_EQ(de_filepick_validate(NULL), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_filepick_validate(&(de_filepick_request){0}), DE_ERR_INVALID_ARGUMENT); /* no fn */
    EXPECT_EQ(de_filepick_validate(&(de_filepick_request){.fn = on_pick}), DE_OK);
    EXPECT_EQ(de_filepick_validate(&(de_filepick_request){
                  .fn = on_pick, .types = "public.image,png", .max_bytes = 1024}), DE_OK);
    EXPECT_EQ(de_filepick_validate(&(de_filepick_request){.fn = on_pick, .source = (de_filepick_source)9}),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_filepick_validate(&(de_filepick_request){.fn = on_pick, .delivery = (de_filepick_delivery)9}),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_filepick_validate(&(de_filepick_request){.fn = on_pick, .types = "a/b"}),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_filepick_validate(&(de_filepick_request){
                  .fn = on_pick, .max_bytes = DE_FILEPICK_MAX_BYTES_DEFAULT + 1ull}),
              DE_ERR_INVALID_ARGUMENT);
    char longt[DE_FILEPICK_TYPES_MAX + 2];
    memset(longt, 'a', sizeof longt);
    longt[sizeof longt - 1] = '\0';
    EXPECT_EQ(de_filepick_validate(&(de_filepick_request){.fn = on_pick, .types = longt}),
              DE_ERR_INVALID_ARGUMENT);
}

TEST(filepick, names) {
    EXPECT_STREQ(de_filepick_outcome_name(DE_FILEPICK_PICKED), "picked");
    EXPECT_STREQ(de_filepick_outcome_name(DE_FILEPICK_CANCELLED), "cancelled");
    EXPECT_STREQ(de_filepick_outcome_name(DE_FILEPICK_FAILED), "failed");
    EXPECT_STREQ(de_filepick_outcome_name((de_filepick_outcome)42), "?");
}

static void count_type(void *ctx, const char *e) {
    char *buf = ctx;
    size_t n = strlen(buf);
    snprintf(buf + n, 128 - n, "%s|", e);
}
TEST(filepick, type_list_split) {
    char b[128] = "";
    de__filepick_each_type(NULL, count_type, b);
    EXPECT_STREQ(b, "public.image|");
    b[0] = 0;
    de__filepick_each_type(" png , ,jpg,com.adobe.pdf ", count_type, b);
    EXPECT_STREQ(b, "png|jpg|com.adobe.pdf|");
}

TEST(filepick, success_bytes) {
    setup();
    de_filepick_request r = {.source = DE_FILEPICK_PHOTOS, .delivery = DE_FILEPICK_BYTES,
                             .fn = on_pick};
    EXPECT_EQ(de_filepick_present(&r), DE_OK);
    EXPECT_EQ(g_present_calls, 1);
    EXPECT_EQ(g_seen_source, DE_FILEPICK_PHOTOS);
    EXPECT_EQ(g_cb, 0); /* never from inside present */
    de__filepick_finish(DE_FILEPICK_PICKED, DE_OK, make_bytes(100), 100, NULL, "a.png");
    EXPECT_EQ(g_cb, 1);
    EXPECT_EQ(g_out, DE_FILEPICK_PICKED);
    EXPECT_EQ(g_res, DE_OK);
    EXPECT_EQ(g_size, 100u);
    EXPECT_TRUE(g_has_bytes);
    EXPECT_FALSE(g_has_path);
    EXPECT_STREQ(g_name, "a.png");
    EXPECT_EQ(g_first[0], 1);
    EXPECT_EQ(g_first[3], 4);
    teardown();
}

TEST(filepick, success_path_and_free_removes_nothing_missing) {
    setup();
    de_filepick_request r = {.delivery = DE_FILEPICK_PATH, .fn = on_pick};
    EXPECT_EQ(de_filepick_present(&r), DE_OK);
    EXPECT_EQ(g_seen_delivery, DE_FILEPICK_PATH);
    /* a path that does not exist: freeing it must not fail or crash */
    de__filepick_finish(DE_FILEPICK_PICKED, DE_OK, NULL, 0, de__filepick_strdup("de_filepick_no_such_file.tmp"), "x");
    EXPECT_EQ(g_cb, 1);
    EXPECT_EQ(g_out, DE_FILEPICK_PICKED);
    EXPECT_TRUE(g_has_path);
    EXPECT_FALSE(g_has_bytes);
    teardown();
}

TEST(filepick, cancel) {
    setup();
    de_filepick_request r = {.fn = on_pick};
    EXPECT_EQ(de_filepick_present(&r), DE_OK);
    de__filepick_finish(DE_FILEPICK_CANCELLED, DE_OK, NULL, 0, NULL, NULL);
    EXPECT_EQ(g_cb, 1);
    EXPECT_EQ(g_out, DE_FILEPICK_CANCELLED);
    EXPECT_EQ(g_res, DE_OK);
    EXPECT_FALSE(g_has_bytes);
    teardown();
}

TEST(filepick, error) {
    setup();
    de_filepick_request r = {.fn = on_pick};
    EXPECT_EQ(de_filepick_present(&r), DE_OK);
    de__filepick_finish(DE_FILEPICK_FAILED, DE_ERR_IO, NULL, 0, NULL, NULL);
    EXPECT_EQ(g_out, DE_FILEPICK_FAILED);
    EXPECT_EQ(g_res, DE_ERR_IO);
    /* a failure without a reason still reports an error */
    EXPECT_EQ(de_filepick_present(&r), DE_OK);
    de__filepick_finish(DE_FILEPICK_FAILED, DE_OK, NULL, 0, NULL, NULL);
    EXPECT_NE(g_res, DE_OK);
    teardown();
}

TEST(filepick, busy_until_done_and_backend_refusal) {
    setup();
    de_filepick_request r = {.fn = on_pick};
    EXPECT_EQ(de_filepick_present(&r), DE_OK);
    EXPECT_EQ(de_filepick_present(&r), DE_ERR_BUSY);
    EXPECT_EQ(g_present_calls, 1);
    EXPECT_EQ(de__filepick_set_backend(NULL), DE_ERR_BUSY);
    de__filepick_finish(DE_FILEPICK_CANCELLED, DE_OK, NULL, 0, NULL, NULL);
    /* the backend cannot open: no callback, and the next request is accepted */
    g_present_result = DE_ERR_NOT_FOUND;
    EXPECT_EQ(de_filepick_present(&r), DE_ERR_NOT_FOUND);
    EXPECT_EQ(g_cb, 1);
    g_present_result = DE_OK;
    EXPECT_EQ(de_filepick_present(&r), DE_OK);
    de__filepick_finish(DE_FILEPICK_CANCELLED, DE_OK, NULL, 0, NULL, NULL);
    EXPECT_EQ(g_cb, 2);
    teardown();
}

TEST(filepick, callback_runs_once_and_late_finish_is_ignored) {
    setup();
    /* no request open: a stray finish frees its data and calls nothing */
    de__filepick_finish(DE_FILEPICK_PICKED, DE_OK, make_bytes(8), 8, NULL, NULL);
    EXPECT_EQ(g_cb, 0);
    de_filepick_request r = {.fn = on_pick};
    EXPECT_EQ(de_filepick_present(&r), DE_OK);
    de__filepick_finish(DE_FILEPICK_CANCELLED, DE_OK, NULL, 0, NULL, NULL);
    de__filepick_finish(DE_FILEPICK_CANCELLED, DE_OK, NULL, 0, NULL, NULL);
    EXPECT_EQ(g_cb, 1);
    teardown();
}

TEST(filepick, callback_may_open_next_picker) {
    setup();
    g_reenter = true;
    de_filepick_request r = {.fn = on_pick};
    EXPECT_EQ(de_filepick_present(&r), DE_OK);
    de__filepick_finish(DE_FILEPICK_CANCELLED, DE_OK, NULL, 0, NULL, NULL);
    EXPECT_EQ(g_reenter_result, DE_OK);
    EXPECT_EQ(g_present_calls, 2);
    g_reenter = false;
    de__filepick_finish(DE_FILEPICK_CANCELLED, DE_OK, NULL, 0, NULL, NULL);
    EXPECT_EQ(g_cb, 2);
    teardown();
}

TEST(filepick, unused_data_is_freed_and_result_free_is_idempotent) {
    setup();
    de_filepick_request r = {.delivery = DE_FILEPICK_PATH, .fn = on_pick};
    EXPECT_EQ(de_filepick_present(&r), DE_OK);
    /* PATH delivery: the stray bytes are freed by the engine (leak checks catch a miss) */
    de__filepick_finish(DE_FILEPICK_PICKED, DE_OK, make_bytes(16), 16, de__filepick_strdup("de_filepick_none.tmp"), NULL);
    EXPECT_EQ(g_cb, 1);
    EXPECT_FALSE(g_has_bytes);
    de_filepick_result res = {.bytes = make_bytes(5), .size = 5};
    de_filepick_result_free(&res);
    EXPECT_TRUE(res.bytes == NULL);
    de_filepick_result_free(&res);
    de_filepick_result_free(NULL);
    teardown();
}

TEST(filepick, limit) {
    EXPECT_EQ(de__filepick_limit(&(de_filepick_request){0}), (u64)DE_FILEPICK_MAX_BYTES_DEFAULT);
    EXPECT_EQ(de__filepick_limit(&(de_filepick_request){.max_bytes = 77}), 77u);
}

#if defined(__APPLE__)
#include <TargetConditionals.h>
#define TEST_FILEPICK_STUB 0
#elif defined(_WIN32) || defined(__linux__) || defined(__ANDROID__)
#define TEST_FILEPICK_STUB 1
#else
#define TEST_FILEPICK_STUB 1
#endif

#if TEST_FILEPICK_STUB
TEST(filepick, stub_reports_unsupported) {
    EXPECT_FALSE(de_filepick_is_supported());
    g_cb = 0;
    EXPECT_EQ(de_filepick_present(&(de_filepick_request){.fn = on_pick}), DE_ERR_UNSUPPORTED);
    EXPECT_EQ(de_filepick_present(&(de_filepick_request){0}), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(g_cb, 0);
}
#else
TEST(filepick, system_backend_is_supported) {
    EXPECT_TRUE(de_filepick_is_supported());
}
#endif
