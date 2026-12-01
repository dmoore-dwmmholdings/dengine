/* motion_internal.h: shared parts of device motion and Reduce Motion (de_platform.h, DENG-1004).
 *
 * motion_common.c holds the sensor fusion (a complementary filter on a quaternion, used where the
 * OS does not fuse: every SDL platform but iOS) and the Reduce Motion cache that
 * de_platform_pump() turns into DE_EV_REDUCE_MOTION. Device motion comes from CoreMotion in
 * motion_uikit.m on iOS and iPadOS, from sdl/sensor_sdl.c plus this fusion elsewhere, and is
 * unsupported in headless builds (sdl/devices_headless.c). The Reduce Motion OS query is in
 * motion_uikit.m (iOS), motion_appkit.m (macOS), motion_win32.c (Windows) or motion_stub.c
 * (Linux, Android, headless builds). Main thread only, like the public API.
 */
#ifndef DE_PLATFORM_MOTION_INTERNAL_H
#define DE_PLATFORM_MOTION_INTERNAL_H

#include <dengine/de_platform.h>

#include <stdint.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
/* 1 where CoreMotion provides device motion (motion_uikit.m), so sensor_sdl.c does not. */
#if defined(TARGET_OS_IOS) && TARGET_OS_IOS
#define DE__MOTION_COREMOTION 1
#else
#define DE__MOTION_COREMOTION 0
#endif

#if DE__MOTION_COREMOTION
/** motion_uikit.m: stops CoreMotion updates (platform shutdown). */
void de__motion_os_stop(void);
#endif

/* ---------- Sensor fusion ---------- */

/** Standard gravity, m/s². */
#define DE__MOTION_G 9.80665f

/** Complementary filter state. Zero-initialised (or de__motion_fusion_reset()) = no sample. */
typedef struct de__motion_fusion {
    f32 q[4];             /**< attitude, device axes → reference frame (x, y, z, w) */
    f32 rate[3];          /**< last gyro sample, rad/s */
    u64 accel_t, gyro_t;  /**< time of the last accel and gyro sample (for dt) */
    u64 time_ns;          /**< de_time_now_ns() time of the newest sample */
    bool has_attitude;    /**< an accelerometer sample set the attitude */
    bool has_gyro;        /**< a gyro sample arrived since the reset */
} de__motion_fusion;

void de__motion_fusion_reset(de__motion_fusion *f);

/**
 * Feeds one accelerometer sample in m/s², SDL convention (a device at rest reads +1 g pointing
 * away from the earth). `t_ns` orders samples for dt: the sensor's own clock when it has one,
 * else the host time; `time_ns` is the host time (de_time_now_ns() timebase) for the output.
 */
void de__motion_fusion_accel(de__motion_fusion *f, const f32 a[3], u64 t_ns, u64 time_ns);

/** Feeds one gyroscope sample in rad/s (same clocks as de__motion_fusion_accel()). */
void de__motion_fusion_gyro(de__motion_fusion *f, const f32 w[3], u64 t_ns, u64 time_ns);

/** Writes the fused sample. False before the first accelerometer sample. */
bool de__motion_fusion_get(const de__motion_fusion *f, de_platform_motion *out);

/** Gravity in device axes, in g, for attitude `q` (device → reference, +z up). */
void de__motion_gravity_from_quat(const f32 q[4], f32 g[3]);

/** Unit quaternion (x, y, z, w) of the row-major 3x3 rotation matrix `m`. */
void de__motion_quat_from_matrix(const f32 m[9], f32 q[4]);

/* ---------- Reduce Motion ---------- */

/** Backend: the OS setting now. */
bool de__reduce_motion_os_query(void);

/** Backend: true when the setting may have changed since the last call (an OS notification
 * arrived). The first call also starts listening. */
bool de__reduce_motion_os_changed(void);

/**
 * Called by de_platform_pump(): writes at most one DE_EV_REDUCE_MOTION event to `out` when the
 * setting differs from the last value a pump saw, and returns how many it wrote. The first call
 * only records the current value. With `drop` (or `max` 0) the change is recorded and no event
 * is written.
 */
u32 de__reduce_motion_take_event(de_app_event *out, u32 max, bool drop);

/**
 * Window-proc logic of the Windows backend (DENG-1120), kept portable so a headless test can feed
 * it a fake message. Returns true and marks the setting as possibly changed (the next
 * de__reduce_motion_take_event() re-reads it) for WM_SETTINGCHANGE (0x001A) with `wparam`
 * SPI_SETCLIENTAREAANIMATION (0x1043); false for any other message.
 */
bool de__reduce_motion_win32_message(u32 msg, uintptr_t wparam, intptr_t lparam);

/** Tests: like de__reduce_motion_test_override(), but reports no change by itself: the new
 * value shows only after a notification (de__reduce_motion_win32_message()). */
void de__reduce_motion_test_set_silent(int v);

/** Tests: makes the query return `v` (0 or 1) instead of the OS value; -1 restores the OS.
 * A change is reported by the next de__reduce_motion_take_event(). */
void de__reduce_motion_test_override(int v);

/** Tests: forgets the value the pump last saw, and the override. */
void de__reduce_motion_reset(void);

#endif /* DE_PLATFORM_MOTION_INTERNAL_H */
