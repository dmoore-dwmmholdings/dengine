/* The worker process LOG frame (DENG-1103, session_worker.c): the strict parser the supervisor runs
 * on every frame a child sends. A well-formed frame parses; a malformed one is rejected. The
 * records of a real child reach the parent's sinks in test_session_pool.c. */
#include <string.h>

#include "backend/backend_internal.h"
#include "de_test.h"

/* The frame: u8 level, u8 cat_len, u16 msg_len, u32 dropped, category, message. */
static u32 frame(u8 *buf, u8 level, u8 cat_len, u16 msg_len, u32 dropped, const char *cat,
                 const char *msg) {
    buf[0] = level;
    buf[1] = cat_len;
    memcpy(buf + 2, &msg_len, 2);
    memcpy(buf + 4, &dropped, 4);
    memcpy(buf + 8, cat, cat_len);
    memcpy(buf + 8 + cat_len, msg, msg_len);
    return 8u + cat_len + msg_len;
}

TEST(session_worker, log_frame_parses) {
    u8 b[1024];
    de__sw_log l;
    u32 n = frame(b, DE_LOG_WARN, 4, 5, 7, "game", "hello");
    ASSERT_TRUE(de__sw_log_parse(b, n, &l));
    EXPECT_EQ((int)l.level, (int)DE_LOG_WARN);
    EXPECT_EQ(l.message_len, 5u);
    EXPECT_EQ(l.dropped, 7u);
    EXPECT_STREQ(l.category, "game");
    EXPECT_STREQ(l.message, "hello");
    /* A drop report has no message. */
    n = frame(b, DE_LOG_WARN, 0, 0, 3, "", "");
    ASSERT_TRUE(de__sw_log_parse(b, n, &l));
    EXPECT_EQ(l.message_len, 0u);
    EXPECT_EQ(l.dropped, 3u);
    /* The longest message and category. */
    char big[512];
    memset(big, 'a', sizeof big);
    n = frame(b, DE_LOG_ERROR, 31, 512, 0, "0123456789012345678901234567890", big);
    ASSERT_TRUE(de__sw_log_parse(b, n, &l));
    EXPECT_EQ(l.message_len, 512u);
    EXPECT_EQ(strlen(l.message), 512u);
}

TEST(session_worker, log_frame_control_bytes_cannot_forge_lines) {
    u8 b[64];
    de__sw_log l;
    const u32 n = frame(b, DE_LOG_INFO, 3, 9, 0, "a\nb", "x\r\nFATAL\x01");
    ASSERT_TRUE(de__sw_log_parse(b, n, &l));
    EXPECT_STREQ(l.category, "a?b");
    EXPECT_STREQ(l.message, "x??FATAL?");
}

TEST(session_worker, malformed_log_frames_are_rejected) {
    u8 b[1024];
    de__sw_log l;
    u32 n = frame(b, DE_LOG_INFO, 4, 5, 0, "game", "hello");
    EXPECT_FALSE(de__sw_log_parse(NULL, n, &l));
    EXPECT_FALSE(de__sw_log_parse(b, n, NULL));
    EXPECT_FALSE(de__sw_log_parse(b, 0, &l));
    EXPECT_FALSE(de__sw_log_parse(b, 7, &l));      /* short head */
    EXPECT_FALSE(de__sw_log_parse(b, n - 1, &l));  /* text cut short */
    memset(b + n, 0, 8);
    EXPECT_FALSE(de__sw_log_parse(b, n + 1, &l));  /* trailing byte */
    b[0] = 6;                                       /* level above fatal */
    EXPECT_FALSE(de__sw_log_parse(b, n, &l));
    b[0] = 0xff;
    EXPECT_FALSE(de__sw_log_parse(b, n, &l));
    n = frame(b, DE_LOG_INFO, 4, 5, 0, "game", "hello");
    b[1] = 32; /* category over 31 */
    EXPECT_FALSE(de__sw_log_parse(b, n, &l));
    n = frame(b, DE_LOG_INFO, 4, 5, 0, "game", "hello");
    const u16 big = 513; /* message over 512 */
    memcpy(b + 2, &big, 2);
    EXPECT_FALSE(de__sw_log_parse(b, n, &l));
    n = frame(b, DE_LOG_INFO, 0, 0, 0, "", ""); /* neither message nor drop count */
    EXPECT_FALSE(de__sw_log_parse(b, n, &l));
}
