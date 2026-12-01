/* motion_common.c: sensor fusion and the Reduce Motion cache shared by every backend (DENG-1004).
 *
 * The fusion is a Mahony-style complementary filter. The gyroscope integrates the attitude
 * quaternion sample by sample, using the samples' own timestamps; each accelerometer sample
 * turns the estimated "up" towards the measured one, which removes the gyro drift in pitch and
 * roll. Yaw has no reference (no magnetometer), so it drifts slowly with a gyro and stays 0
 * without one. Accelerometer samples far from 1 g (shakes) do not correct.
 */
#include "platform/motion_internal.h"

#include <math.h>
#include <string.h>

/* Correction gain (rad/s per unit of error). With a gyro the accelerometer only trims drift;
 * without one the attitude follows the accelerometer within about 0.1 s. */
#define DE__MOTION_KP_GYRO 2.0f
#define DE__MOTION_KP_ACCEL_ONLY 10.0f
/* Accelerometer samples outside these bounds (in g) are shakes, not gravity. */
#define DE__MOTION_ACCEL_MIN 0.7f
#define DE__MOTION_ACCEL_MAX 1.3f
/* Longest step integrated at once; a longer gap (a pause, a dropped sensor) is cut to this. */
#define DE__MOTION_DT_MAX 0.1f
/* Step used when a sample has no usable predecessor. */
#define DE__MOTION_DT_FIRST (1.0f / 60.0f)

/* ---------- quaternion helpers (x, y, z, w) ---------- */

static void de__q_normalize(f32 q[4]) {
    const f32 n = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (!(n > 1e-12f) || !isfinite(n)) {
        q[0] = q[1] = q[2] = 0.0f;
        q[3] = 1.0f;
        return;
    }
    for (int i = 0; i < 4; i++)
        q[i] /= n;
}

/* q = q ⊗ exp(w * dt / 2): rotates the attitude by body rate `w` (rad/s) for `dt` seconds. */
static void de__q_integrate(f32 q[4], const f32 w[3], f32 dt) {
    const f32 ang = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]) * dt;
    if (!(ang > 1e-9f))
        return;
    const f32 s = sinf(ang * 0.5f) / (ang / dt);
    const f32 d[4] = {w[0] * s, w[1] * s, w[2] * s, cosf(ang * 0.5f)};
    const f32 r[4] = {
        q[3] * d[0] + q[0] * d[3] + q[1] * d[2] - q[2] * d[1],
        q[3] * d[1] - q[0] * d[2] + q[1] * d[3] + q[2] * d[0],
        q[3] * d[2] + q[0] * d[1] - q[1] * d[0] + q[2] * d[3],
        q[3] * d[3] - q[0] * d[0] - q[1] * d[1] - q[2] * d[2],
    };
    memcpy(q, r, sizeof r);
    de__q_normalize(q);
}

/* Up (+z of the reference frame) in device axes: the third row of the rotation matrix. */
static void de__q_up(const f32 q[4], f32 u[3]) {
    const f32 x = q[0], y = q[1], z = q[2], w = q[3];
    u[0] = 2.0f * (x * z - w * y);
    u[1] = 2.0f * (y * z + w * x);
    u[2] = 1.0f - 2.0f * (x * x + y * y);
}

void de__motion_gravity_from_quat(const f32 q[4], f32 g[3]) {
    f32 u[3];
    de__q_up(q, u);
    g[0] = -u[0];
    g[1] = -u[1];
    g[2] = -u[2];
}

void de__motion_quat_from_matrix(const f32 m[9], f32 q[4]) {
    const f32 tr = m[0] + m[4] + m[8];
    f32 s;
    if (tr > 0.0f) {
        s = sqrtf(tr + 1.0f) * 2.0f;
        q[3] = 0.25f * s;
        q[0] = (m[7] - m[5]) / s;
        q[1] = (m[2] - m[6]) / s;
        q[2] = (m[3] - m[1]) / s;
    } else if (m[0] > m[4] && m[0] > m[8]) {
        s = sqrtf(1.0f + m[0] - m[4] - m[8]) * 2.0f;
        q[3] = (m[7] - m[5]) / s;
        q[0] = 0.25f * s;
        q[1] = (m[1] + m[3]) / s;
        q[2] = (m[2] + m[6]) / s;
    } else if (m[4] > m[8]) {
        s = sqrtf(1.0f + m[4] - m[0] - m[8]) * 2.0f;
        q[3] = (m[2] - m[6]) / s;
        q[0] = (m[1] + m[3]) / s;
        q[1] = 0.25f * s;
        q[2] = (m[5] + m[7]) / s;
    } else {
        s = sqrtf(1.0f + m[8] - m[0] - m[4]) * 2.0f;
        q[3] = (m[3] - m[1]) / s;
        q[0] = (m[2] + m[6]) / s;
        q[1] = (m[5] + m[7]) / s;
        q[2] = 0.25f * s;
    }
    de__q_normalize(q);
}

/* The shortest rotation that takes device-axes `up` (unit) to +z: the attitude whose yaw is 0. */
static void de__q_from_up(const f32 u[3], f32 q[4]) {
    /* q = normalize(u × ez, 1 + u · ez) */
    q[0] = u[1];
    q[1] = -u[0];
    q[2] = 0.0f;
    q[3] = 1.0f + u[2];
    if (q[3] < 1e-6f) { /* upside down: any horizontal axis, take x */
        q[0] = 1.0f;
        q[1] = q[2] = q[3] = 0.0f;
    }
    de__q_normalize(q);
}

/* ---------- fusion ---------- */

void de__motion_fusion_reset(de__motion_fusion *f) {
    memset(f, 0, sizeof *f);
    f->q[3] = 1.0f;
}

/* Seconds from `prev` to `t`; DE__MOTION_DT_FIRST without a usable predecessor. */
static f32 de__dt(u64 prev, u64 t) {
    if (prev == 0 || t <= prev)
        return DE__MOTION_DT_FIRST;
    const f32 dt = (f32)((double)(t - prev) * 1e-9);
    return dt > DE__MOTION_DT_MAX ? DE__MOTION_DT_MAX : dt;
}

void de__motion_fusion_accel(de__motion_fusion *f, const f32 a[3], u64 t_ns, u64 time_ns) {
    const f32 n = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    if (!isfinite(n) || !(n > 1e-6f))
        return;
    const f32 dt = de__dt(f->accel_t, t_ns);
    f->accel_t = t_ns;
    if (time_ns > f->time_ns)
        f->time_ns = time_ns;
    const f32 m[3] = {a[0] / n, a[1] / n, a[2] / n}; /* measured up */
    if (!f->has_attitude) {
        de__q_from_up(m, f->q);
        f->has_attitude = true;
        return;
    }
    const f32 g = n / DE__MOTION_G;
    if (g < DE__MOTION_ACCEL_MIN || g > DE__MOTION_ACCEL_MAX)
        return;
    f32 v[3];
    de__q_up(f->q, v);
    /* e = measured × estimated: a body rate along e turns the estimate towards the measurement. */
    const f32 kp = f->has_gyro ? DE__MOTION_KP_GYRO : DE__MOTION_KP_ACCEL_ONLY;
    const f32 e[3] = {kp * (m[1] * v[2] - m[2] * v[1]), kp * (m[2] * v[0] - m[0] * v[2]),
                      kp * (m[0] * v[1] - m[1] * v[0])};
    de__q_integrate(f->q, e, dt);
}

void de__motion_fusion_gyro(de__motion_fusion *f, const f32 w[3], u64 t_ns, u64 time_ns) {
    if (!isfinite(w[0]) || !isfinite(w[1]) || !isfinite(w[2]))
        return;
    const f32 dt = de__dt(f->gyro_t, t_ns);
    const bool first = f->gyro_t == 0;
    f->gyro_t = t_ns;
    f->has_gyro = true;
    memcpy(f->rate, w, sizeof f->rate);
    if (time_ns > f->time_ns)
        f->time_ns = time_ns;
    /* The first sample has no interval behind it: it only sets the rate. */
    if (f->has_attitude && !first)
        de__q_integrate(f->q, w, dt);
}

bool de__motion_fusion_get(const de__motion_fusion *f, de_platform_motion *out) {
    if (!f->has_attitude)
        return false;
    memset(out, 0, sizeof *out);
    memcpy(out->attitude, f->q, sizeof out->attitude);
    de__motion_gravity_from_quat(f->q, out->gravity);
    if (f->has_gyro) {
        memcpy(out->rotation_rate, f->rate, sizeof out->rotation_rate);
        out->flags |= DE_PLATFORM_MOTION_GYRO;
    }
    out->time_ns = f->time_ns;
    return true;
}

/* ---------- Reduce Motion ---------- */

static struct {
    bool seen;       /* a pump recorded `last` */
    bool last;       /* the value the last pump saw */
    int override_;   /* -1 = the OS, else 0 or 1 (tests) */
    bool dirty;      /* the override changed */
} g_reduce = {false, false, -1, false};

bool de_platform_reduce_motion(void) {
    if (g_reduce.override_ >= 0)
        return g_reduce.override_ != 0;
    return de__reduce_motion_os_query();
}

u32 de__reduce_motion_take_event(de_app_event *out, u32 max, bool drop) {
    /* Always ask the backend, so it starts listening on the first pump and clears its flag. */
    bool changed = de__reduce_motion_os_changed();
    if (g_reduce.dirty) {
        g_reduce.dirty = false;
        changed = true;
    }
    if (g_reduce.seen && !changed)
        return 0;
    const bool now = de_platform_reduce_motion();
    if (!g_reduce.seen) {
        g_reduce.seen = true;
        g_reduce.last = now;
        return 0;
    }
    if (now == g_reduce.last)
        return 0;
    const bool old = g_reduce.last;
    g_reduce.last = now;
    if (drop || max == 0 || !out)
        return 0;
    memset(out, 0, sizeof *out);
    out->kind = DE_EV_REDUCE_MOTION;
    out->a = now ? 1u : 0u;
    out->b = old ? 1u : 0u;
    return 1;
}

void de__reduce_motion_test_override(int v) {
    g_reduce.override_ = v < 0 ? -1 : (v ? 1 : 0);
    g_reduce.dirty = true;
}

bool de__reduce_motion_win32_message(u32 msg, uintptr_t wparam, intptr_t lparam) {
    (void)lparam;
    if (msg != 0x001Au /* WM_SETTINGCHANGE */ || wparam != 0x1043u /* SPI_SETCLIENTAREAANIMATION */)
        return false;
    g_reduce.dirty = true;
    return true;
}

void de__reduce_motion_test_set_silent(int v) {
    g_reduce.override_ = v < 0 ? -1 : (v ? 1 : 0);
}

void de__reduce_motion_reset(void) {
    g_reduce.seen = false;
    g_reduce.last = false;
    g_reduce.override_ = -1;
    g_reduce.dirty = false;
}
