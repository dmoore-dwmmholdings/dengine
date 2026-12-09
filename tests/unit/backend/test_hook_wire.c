/* The hook worker protocol shared by every platform (DENG-1157, Disegno DBE-R25): the outcome
 * frame and the CALL request the Windows worker decodes. Round trips, and the strict checks that
 * refuse a malformed frame or request. Runs on every platform: no worker is started. */
#include <string.h>

#include "backend/backend_internal.h"
#include "de_test.h"

static de__hook_outcome g_out, g_back;
static de__hook_frame g_fr;
static de__hook_call_view g_view;
static struct de_backend_content_lookups g_lk;

static de__hook_call_head head_for_test(void) {
    de__hook_call_head h;
    memset(&h, 0, sizeof h);
    h.fn_rva = 0x1000;
    h.user_rva = 0x2000;
    h.image_size = 0x10000;
    h.image_stamp = 0x5eed;
    h.timeout_ms = 1500;
    h.cpu_ms = 900;
    h.memory_bytes = 1u << 20;
    h.module_len = 4;
    return h;
}

static de_backend_content_ctx ctx_for_test(void) {
    de_backend_content_ctx c;
    memset(&c, 0, sizeof c);
    c.tenant = "cards";
    c.type = "cards.level";
    c.item_id = 7;
    c.account_id = 9;
    c.version = 3;
    c.data = DE_STR("aaa");
    c.changelog = DE_STR("first");
    c.target = DE_BACKEND_LISTING_PUBLIC;
    c.title = DE_STR("L");
    return c;
}

/* Encodes the test call; returns the body (after the size word) in *body / *n. */
static u8 *encode(const de_backend_content_ctx *c, const u8 **body, size_t *n) {
    const de__hook_call_head h = head_for_test();
    u8 *buf = NULL;
    size_t size = 0;
    if (de__hook_call_encode(&h, (const u8 *)"mod\0", c, de_heap_allocator(), &buf, &size) !=
        DE_OK)
        return NULL;
    u32 word = 0;
    memcpy(&word, buf, sizeof word);
    if ((size_t)word + sizeof word != size)
        return NULL;
    *body = buf + sizeof word;
    *n = word;
    return buf;
}

static void release(u8 *buf, const u8 *body, size_t n) {
    DE_FREE(de_heap_allocator(), buf, n + (size_t)(body - buf));
}

TEST(backend_hook_wire, frame_round_trip) {
    memset(&g_out, 0, sizeof g_out);
    g_out.result = DE_BACKEND_HOOK_DENY;
    de_backend_hook_reason(&g_out.reasons, "too_short");
    de_backend_hook_reason(&g_out.reasons, "no \"start\" tile");
    g_out.miss_count = 1;
    memcpy(g_out.misses[0].type, "cards.level", sizeof "cards.level");
    g_out.misses[0].item_id = 4;
    de__hook_frame_put(&g_out, &g_fr);
    ASSERT_TRUE(de__hook_frame_take(&g_fr, &g_back));
    EXPECT_EQ((int)g_back.result, (int)DE_BACKEND_HOOK_DENY);
    EXPECT_EQ(g_back.reasons.count, 2u);
    EXPECT_STREQ(g_back.reasons.text[1], "no \"start\" tile");
    EXPECT_EQ(g_back.miss_count, 1u);
    EXPECT_STREQ(g_back.misses[0].type, "cards.level");
    EXPECT_EQ(g_back.misses[0].item_id, (i64)4);
}

TEST(backend_hook_wire, frame_rejects_malformed) {
    memset(&g_out, 0, sizeof g_out);
    g_out.result = DE_BACKEND_HOOK_ALLOW;
    de_backend_hook_reason(&g_out.reasons, "ok");
    de__hook_frame_put(&g_out, &g_fr);
    de__hook_frame bad = g_fr;
    bad.magic ^= 1u;
    EXPECT_FALSE(de__hook_frame_take(&bad, &g_back));
    bad = g_fr;
    bad.result = 99u;
    EXPECT_FALSE(de__hook_frame_take(&bad, &g_back));
    bad = g_fr;
    bad.count = DE__HOOK_REASONS_MAX + 1u;
    EXPECT_FALSE(de__hook_frame_take(&bad, &g_back));
    bad = g_fr;
    memset(bad.text[0], 'x', sizeof bad.text[0]); /* no NUL */
    EXPECT_FALSE(de__hook_frame_take(&bad, &g_back));
    bad = g_fr;
    bad.miss_count = 1u; /* a key with item 0 */
    EXPECT_FALSE(de__hook_frame_take(&bad, &g_back));
}

TEST(backend_hook_wire, call_round_trip) {
    de_backend_content_ctx c = ctx_for_test();
    memset(&g_lk, 0, sizeof g_lk);
    g_lk.count = 1;
    g_lk.final = true;
    memcpy(g_lk.keys[0].type, "cards.level", sizeof "cards.level");
    g_lk.keys[0].item_id = 5;
    g_lk.info[0].found = DE_BACKEND_ITEM_FOUND;
    g_lk.info[0].owner = 9;
    c.lookups = &g_lk;
    const u8 *body = NULL;
    size_t n = 0;
    u8 *buf = encode(&c, &body, &n);
    ASSERT_TRUE(buf != NULL);
    ASSERT_TRUE(de__hook_call_decode(body, n, &g_view));
    EXPECT_EQ(g_view.head.fn_rva, (u64)0x1000);
    EXPECT_EQ(g_view.head.user_rva, (u64)0x2000);
    EXPECT_EQ(g_view.head.image_stamp, 0x5eedu);
    EXPECT_EQ(g_view.head.cpu_ms, 900u);
    EXPECT_MEMEQ(g_view.module, "mod\0", 4);
    EXPECT_STREQ(g_view.ctx.tenant, "cards");
    EXPECT_STREQ(g_view.ctx.type, "cards.level");
    EXPECT_EQ(g_view.ctx.data.len, (size_t)3);
    EXPECT_MEMEQ(g_view.ctx.data.ptr, "aaa", 3);
    EXPECT_MEMEQ(g_view.ctx.changelog.ptr, "first", 5);
    EXPECT_EQ(g_view.ctx.text.len, (size_t)0);
    EXPECT_EQ(g_view.ctx.item_id, (i64)7);
    EXPECT_EQ(g_view.ctx.account_id, (i64)9);
    EXPECT_EQ(g_view.ctx.version, (i64)3);
    EXPECT_EQ((int)g_view.ctx.target, (int)DE_BACKEND_LISTING_PUBLIC);
    EXPECT_EQ(g_view.ctx.timeout_ms, 1500u);
    EXPECT_EQ(g_view.ctx.memory_bytes, (u64)1u << 20);
    ASSERT_TRUE(g_view.ctx.lookups == &g_view.lk);
    EXPECT_EQ(g_view.lk.count, 1u);
    EXPECT_TRUE(g_view.lk.final);
    EXPECT_STREQ(g_view.lk.keys[0].type, "cards.level");
    EXPECT_EQ(g_view.lk.info[0].owner, (i64)9);
    release(buf, body, n);
}

TEST(backend_hook_wire, call_without_lookups_and_null_strings) {
    de_backend_content_ctx c = ctx_for_test();
    c.tenant = NULL; /* travels as "" */
    const u8 *body = NULL;
    size_t n = 0;
    u8 *buf = encode(&c, &body, &n);
    ASSERT_TRUE(buf != NULL);
    ASSERT_TRUE(de__hook_call_decode(body, n, &g_view));
    EXPECT_STREQ(g_view.ctx.tenant, "");
    EXPECT_TRUE(g_view.ctx.lookups == NULL);
    release(buf, body, n);
}

TEST(backend_hook_wire, call_rejects_malformed) {
    const de_backend_content_ctx c = ctx_for_test();
    const u8 *body = NULL;
    size_t n = 0;
    u8 *buf = encode(&c, &body, &n);
    ASSERT_TRUE(buf != NULL);
    static u8 copy[512];
    ASSERT_TRUE(n <= sizeof copy);
    de__hook_call_head h;
    memcpy(&h, body, sizeof h);

    EXPECT_FALSE(de__hook_call_decode(body, n - 1u, &g_view)); /* short */
    EXPECT_FALSE(de__hook_call_decode(NULL, n, &g_view));
#define BAD_HEAD(field, value)                                                                     \
    do {                                                                                           \
        memcpy(copy, body, n);                                                                     \
        de__hook_call_head b = h;                                                                  \
        b.field = (value);                                                                         \
        memcpy(copy, &b, sizeof b);                                                                \
        EXPECT_FALSE(de__hook_call_decode(copy, n, &g_view));                                      \
    } while (0)
    BAD_HEAD(magic, 0u);
    BAD_HEAD(version, 2u);
    BAD_HEAD(head_size, 8u);
    BAD_HEAD(flags, 4u);                     /* unknown flag */
    BAD_HEAD(flags, (u32)DE__HOOK_CALL_FINAL); /* FINAL without lookups */
    BAD_HEAD(fn_rva, 0u);
    BAD_HEAD(fn_rva, (u64)h.image_size);    /* outside the image */
    BAD_HEAD(user_rva, (u64)h.image_size);
    BAD_HEAD(target, 99u);
    BAD_HEAD(lookup_count, 1u);             /* lookups without the flag */
    BAD_HEAD(data_len, h.data_len + 1u);    /* lengths do not add up */
    BAD_HEAD(module_len, DE__HOOK_MODULE_MAX + 1u);
#undef BAD_HEAD
    /* The tenant without its NUL. */
    memcpy(copy, body, n);
    copy[sizeof h + h.module_len + h.tenant_len - 1u] = 'x';
    EXPECT_FALSE(de__hook_call_decode(copy, n, &g_view));
    /* A NUL inside the type. */
    memcpy(copy, body, n);
    copy[sizeof h + h.module_len + h.tenant_len] = '\0';
    EXPECT_FALSE(de__hook_call_decode(copy, n, &g_view));
    /* The unchanged copy still decodes. */
    memcpy(copy, body, n);
    EXPECT_TRUE(de__hook_call_decode(copy, n, &g_view));
    release(buf, body, n);
}

TEST(backend_hook_wire, call_rejects_bad_lookup) {
    de_backend_content_ctx c = ctx_for_test();
    memset(&g_lk, 0, sizeof g_lk);
    g_lk.count = 1;
    memcpy(g_lk.keys[0].type, "cards.level", sizeof "cards.level");
    g_lk.keys[0].item_id = 0; /* not a valid key */
    c.lookups = &g_lk;
    const u8 *body = NULL;
    size_t n = 0;
    u8 *buf = encode(&c, &body, &n);
    ASSERT_TRUE(buf != NULL);
    EXPECT_FALSE(de__hook_call_decode(body, n, &g_view));
    release(buf, body, n);
    g_lk.count = DE_BACKEND_CONTENT_LOOKUP_MAX + 1u; /* the encoder refuses it */
    u8 *big = NULL;
    size_t size = 0;
    const de__hook_call_head h = head_for_test();
    EXPECT_EQ(de__hook_call_encode(&h, (const u8 *)"mod\0", &c, de_heap_allocator(), &big, &size),
              DE_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(big == NULL);
    de_error_clear();
}
