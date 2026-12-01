/* Tests for device motion and Reduce Motion (de_platform.h, DENG-1004): the sensor fusion, the
 * matrix to quaternion helper, the Reduce Motion pump events (through the test override, so the
 * OS setting does not matter) and the argument checks. Headless: no sensor, window or OS setting
 * is touched. CoreMotion and the OS notifications need a device check. */
#include "de_test.h"

#include <dengine/de_platform.h>

#include "platform/motion_internal.h"

#include <math.h>
#include <string.h>

#define MS 1000000ull

static void feed_accel(de__motion_fusion *f, f32 x, f32 y, f32 z, u64 t) {
    const f32 a[3] = {x * DE__MOTION_G, y * DE__MOTION_G, z * DE__MOTION_G};
    de__motion_fusion_accel(f, a, t, t);
}

static void quat_to_matrix(const f32 q[4], f32 m[9]) {
    const f32 x = q[0], y = q[1], z = q[2], w = q[3];
    m[0] = 1 - 2 * (y * y + z * z); m[1] = 2 * (x * y - w * z);     m[2] = 2 * (x * z + w * y);
    m[3] = 2 * (x * y + w * z);     m[4] = 1 - 2 * (x * x + z * z); m[5] = 2 * (y * z - w * x);
    m[6] = 2 * (x * z - w * y);     m[7] = 2 * (y * z + w * x);     m[8] = 1 - 2 * (x * x + y * y);
}

TEST(motion, fusion_empty_has_no_sample) {
    de__motion_fusion f;
    de__motion_fusion_reset(&f);
    de_platform_motion m;
    EXPECT_FALSE(de__motion_fusion_get(&f, &m));
}

TEST(motion, fusion_flat_device_points_gravity_down) {
    de__motion_fusion f;
    de__motion_fusion_reset(&f);
    feed_accel(&f, 0, 0, 1, 10 * MS);
    de_platform_motion m;
    ASSERT_TRUE(de__motion_fusion_get(&f, &m));
    EXPECT_FLOAT_EQ(m.gravity[0], 0.0f, 1e-5f);
    EXPECT_FLOAT_EQ(m.gravity[1], 0.0f, 1e-5f);
    EXPECT_FLOAT_EQ(m.gravity[2], -1.0f, 1e-5f);
    EXPECT_FLOAT_EQ(m.attitude[3], 1.0f, 1e-5f);
    EXPECT_EQ(m.flags, 0u);
    EXPECT_EQ(m.time_ns, 10 * MS);
}

TEST(motion, fusion_accel_only_converges_to_tilt) {
    de__motion_fusion f;
    de__motion_fusion_reset(&f);
    feed_accel(&f, 0, 0, 1, 1 * MS);
    /* Tilt 30 degrees about x: up in device axes is (0, sin30, cos30). */
    const f32 s = 0.5f, c = 0.8660254f;
    for (int i = 1; i <= 120; i++)
        feed_accel(&f, 0, s, c, (u64)(1 + i * 16) * MS);
    de_platform_motion m;
    ASSERT_TRUE(de__motion_fusion_get(&f, &m));
    EXPECT_FLOAT_EQ(m.gravity[0], 0.0f, 0.01f);
    EXPECT_FLOAT_EQ(m.gravity[1], -s, 0.01f);
    EXPECT_FLOAT_EQ(m.gravity[2], -c, 0.01f);
}

TEST(motion, fusion_first_sample_sets_tilt_at_once) {
    de__motion_fusion f;
    de__motion_fusion_reset(&f);
    feed_accel(&f, 1, 0, 0, 5 * MS); /* lying on its left edge: up is +x */
    de_platform_motion m;
    ASSERT_TRUE(de__motion_fusion_get(&f, &m));
    EXPECT_FLOAT_EQ(m.gravity[0], -1.0f, 1e-4f);
    EXPECT_FLOAT_EQ(m.gravity[2], 0.0f, 1e-4f);
    /* Upside down picks a valid attitude too. */
    de__motion_fusion_reset(&f);
    feed_accel(&f, 0, 0, -1, 5 * MS);
    ASSERT_TRUE(de__motion_fusion_get(&f, &m));
    EXPECT_FLOAT_EQ(m.gravity[2], 1.0f, 1e-4f);
}

TEST(motion, fusion_gyro_integrates_with_timestamps) {
    de__motion_fusion f;
    de__motion_fusion_reset(&f);
    feed_accel(&f, 0, 0, 1, 1 * MS);
    const f32 w[3] = {0.0f, 0.0f, 1.0f}; /* 1 rad/s yaw */
    /* The first sample only sets the rate; the next 50, 10 ms apart, integrate 0.5 s. */
    for (int i = 0; i <= 50; i++)
        de__motion_fusion_gyro(&f, w, (u64)(100 + i * 10) * MS, (u64)(100 + i * 10) * MS);
    de_platform_motion m;
    ASSERT_TRUE(de__motion_fusion_get(&f, &m));
    EXPECT_FLOAT_EQ(m.attitude[0], 0.0f, 1e-4f);
    EXPECT_FLOAT_EQ(m.attitude[1], 0.0f, 1e-4f);
    EXPECT_FLOAT_EQ(fabsf(m.attitude[2]), sinf(0.25f), 1e-3f);
    EXPECT_FLOAT_EQ(fabsf(m.attitude[3]), cosf(0.25f), 1e-3f);
    EXPECT_FLOAT_EQ(m.gravity[2], -1.0f, 1e-4f);
    EXPECT_FLOAT_EQ(m.rotation_rate[2], 1.0f, 1e-6f);
    EXPECT_EQ(m.flags, (u32)DE_PLATFORM_MOTION_GYRO);
    EXPECT_EQ(m.time_ns, 600 * MS);
}

TEST(motion, fusion_long_gap_is_capped) {
    de__motion_fusion f;
    de__motion_fusion_reset(&f);
    feed_accel(&f, 0, 0, 1, 1 * MS);
    const f32 w[3] = {0.0f, 0.0f, 1.0f};
    de__motion_fusion_gyro(&f, w, 100 * MS, 100 * MS);
    de__motion_fusion_gyro(&f, w, 5100 * MS, 5100 * MS); /* 5 s gap: integrates 0.1 s */
    de_platform_motion m;
    ASSERT_TRUE(de__motion_fusion_get(&f, &m));
    EXPECT_FLOAT_EQ(fabsf(m.attitude[2]), sinf(0.05f), 1e-4f);
}

TEST(motion, fusion_rejects_shakes) {
    de__motion_fusion f;
    de__motion_fusion_reset(&f);
    feed_accel(&f, 0, 0, 1, 1 * MS);
    for (int i = 1; i <= 60; i++)
        feed_accel(&f, 3.0f, 0, 0, (u64)(1 + i * 16) * MS); /* 3 g sideways */
    de_platform_motion m;
    ASSERT_TRUE(de__motion_fusion_get(&f, &m));
    EXPECT_FLOAT_EQ(m.gravity[2], -1.0f, 1e-5f);
    /* NaN and zero samples are ignored. */
    const f32 bad[3] = {NAN, 0.0f, 0.0f}, zero[3] = {0.0f, 0.0f, 0.0f};
    de__motion_fusion_accel(&f, bad, 2000 * MS, 2000 * MS);
    de__motion_fusion_accel(&f, zero, 2001 * MS, 2001 * MS);
    de__motion_fusion_gyro(&f, bad, 2002 * MS, 2002 * MS);
    ASSERT_TRUE(de__motion_fusion_get(&f, &m));
    EXPECT_FLOAT_EQ(m.gravity[2], -1.0f, 1e-5f);
    EXPECT_EQ(m.flags, 0u);
}

TEST(motion, quat_from_matrix_round_trips) {
    const f32 axes[4][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0.48f, -0.6f, 0.64f}};
    const f32 angles[5] = {0.3f, 1.5f, 2.9f, 3.1f, -2.0f};
    for (int a = 0; a < 4; a++) {
        for (int k = 0; k < 5; k++) {
            const f32 h = angles[k] * 0.5f;
            const f32 q[4] = {axes[a][0] * sinf(h), axes[a][1] * sinf(h), axes[a][2] * sinf(h),
                              cosf(h)};
            f32 m[9], r[4];
            quat_to_matrix(q, m);
            de__motion_quat_from_matrix(m, r);
            const f32 dot = q[0] * r[0] + q[1] * r[1] + q[2] * r[2] + q[3] * r[3];
            EXPECT_FLOAT_EQ(fabsf(dot), 1.0f, 1e-4f);
            /* Gravity from the quaternion matches the matrix's third row. */
            f32 g[3];
            de__motion_gravity_from_quat(r, g);
            EXPECT_FLOAT_EQ(g[0], -m[6], 1e-4f);
            EXPECT_FLOAT_EQ(g[1], -m[7], 1e-4f);
            EXPECT_FLOAT_EQ(g[2], -m[8], 1e-4f);
        }
    }
}

TEST(motion, reduce_motion_events) {
    de__reduce_motion_reset();
    de__reduce_motion_test_override(0);
    EXPECT_FALSE(de_platform_reduce_motion());
    de_app_event ev[2];
    memset(ev, 0, sizeof ev);
    EXPECT_EQ(de__reduce_motion_take_event(ev, 2, false), 0u); /* first pump: records only */
    EXPECT_EQ(de__reduce_motion_take_event(ev, 2, false), 0u);

    de__reduce_motion_test_override(1);
    EXPECT_TRUE(de_platform_reduce_motion());
    ASSERT_EQ(de__reduce_motion_take_event(ev, 2, false), 1u);
    EXPECT_EQ(ev[0].kind, DE_EV_REDUCE_MOTION);
    EXPECT_EQ(ev[0].a, 1u);
    EXPECT_EQ(ev[0].b, 0u);
    EXPECT_EQ(de__reduce_motion_take_event(ev, 2, false), 0u); /* no repeat */

    de__reduce_motion_test_override(1); /* same value: no event */
    EXPECT_EQ(de__reduce_motion_take_event(ev, 2, false), 0u);

    de__reduce_motion_test_override(0);
    EXPECT_EQ(de__reduce_motion_take_event(NULL, 0, true), 0u); /* dropped, but recorded */
    EXPECT_EQ(de__reduce_motion_take_event(ev, 2, false), 0u);

    de__reduce_motion_test_override(1);
    ASSERT_EQ(de__reduce_motion_take_event(ev, 2, false), 1u);
    de__reduce_motion_test_override(0);
    ASSERT_EQ(de__reduce_motion_take_event(ev, 2, false), 1u);
    EXPECT_EQ(ev[0].a, 0u);
    EXPECT_EQ(ev[0].b, 1u);

    de__reduce_motion_reset();
}

TEST(motion, argument_checks) {
    EXPECT_NE(de_platform_motion_read(NULL), DE_OK);
    de_platform_sensor_sample s;
    EXPECT_NE(de_platform_sensor_read_ex(0, &s), DE_OK); /* nothing open */
    EXPECT_NE(de_platform_sensor_read_ex(0, NULL), DE_OK);
    EXPECT_EQ(de_platform_motion_enable(false), DE_OK);
    de_platform_motion m;
    EXPECT_NE(de_platform_motion_read(&m), DE_OK); /* not enabled, or unsupported */
}

/* DENG-1120: the Windows window proc logic, fed fake messages (headless, any host). */
TEST(motion, reduce_motion_win32_message) {
    enum { WM_SETTINGCHANGE_ = 0x001A, SPI_SETCLIENTAREAANIMATION_ = 0x1043 };
    de__reduce_motion_reset();
    de__reduce_motion_test_set_silent(0);
    de_app_event ev[2];
    memset(ev, 0, sizeof ev);
    EXPECT_EQ(de__reduce_motion_take_event(ev, 2, false), 0u); /* records 0 */

    /* The value changes, but nothing was announced: no event (no polling). */
    de__reduce_motion_test_set_silent(1);
    EXPECT_EQ(de__reduce_motion_take_event(ev, 2, false), 0u);

    /* Other messages and other settings are ignored. */
    EXPECT_FALSE(de__reduce_motion_win32_message(0x0001u, SPI_SETCLIENTAREAANIMATION_, 0));
    EXPECT_FALSE(de__reduce_motion_win32_message(WM_SETTINGCHANGE_, 0x0001u, 0));
    EXPECT_EQ(de__reduce_motion_take_event(ev, 2, false), 0u);

    /* The fake WM_SETTINGCHANGE makes the event fire on the next pump. */
    EXPECT_TRUE(de__reduce_motion_win32_message(WM_SETTINGCHANGE_, SPI_SETCLIENTAREAANIMATION_, 0));
    ASSERT_EQ(de__reduce_motion_take_event(ev, 2, false), 1u);
    EXPECT_EQ(ev[0].kind, DE_EV_REDUCE_MOTION);
    EXPECT_EQ(ev[0].a, 1u);
    EXPECT_EQ(ev[0].b, 0u);
    EXPECT_EQ(de__reduce_motion_take_event(ev, 2, false), 0u); /* no repeat */

    /* A notification with an unchanged value: no event. */
    EXPECT_TRUE(de__reduce_motion_win32_message(WM_SETTINGCHANGE_, SPI_SETCLIENTAREAANIMATION_, 0));
    EXPECT_EQ(de__reduce_motion_take_event(ev, 2, false), 0u);

    de__reduce_motion_reset();
}
