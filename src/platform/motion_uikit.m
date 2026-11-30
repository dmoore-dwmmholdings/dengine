/* motion_uikit.m: device motion and Reduce Motion on iOS and iPadOS (DENG-1004).
 *
 * Device motion is CoreMotion's own fusion (CMDeviceMotion), pulled from one CMMotionManager on
 * the main thread: no handler, no queue. The reference frame is
 * CMAttitudeReferenceFrameXArbitraryZVertical (+z up, yaw fixed when updates start), which is the
 * frame de_platform_motion documents. CMAttitude's rotation matrix R maps reference axes to device
 * axes (CMDeviceMotion.gravity is -(m13, m23, m33)), so the attitude is the quaternion of R's
 * transpose. Device motion needs no Info.plist usage string (only CMMotionActivity does).
 *
 * Reduce Motion is UIAccessibilityIsReduceMotionEnabled(); its change notification marks a
 * possible change for the next pump. The observer is added on first use and kept for the life of
 * the process (it only sets a flag).
 */
#include "platform/sdl/sdl_internal.h"

#include "platform/de_atomic.h"
#include "platform/motion_internal.h"

#import <CoreMotion/CoreMotion.h>
#import <UIKit/UIKit.h>

#include <math.h>
#include <string.h>

/* 60 Hz: a frame's worth; CoreMotion interpolates nothing, the game reads the latest sample. */
#define DE__MOTION_INTERVAL (1.0 / 60.0)

static CMMotionManager *g_mm;
static bool g_on;
static bool g_checked; /* the one-time gravity/attitude consistency check ran */

static bool de__platform_up(void) {
    de__platform_sdl_state *st = de__platform_sdl_get();
    return st && !st->headless;
}

static CMMotionManager *de__mm(void) {
    if (!g_mm)
        g_mm = [[CMMotionManager alloc] init];
    return g_mm;
}

bool de_platform_motion_supported(void) {
    if (!de__platform_up())
        return false;
    return de__mm().deviceMotionAvailable ? true : false;
}

de_result de_platform_motion_enable(bool on) {
    if (!on) {
        if (g_on && g_mm)
            [g_mm stopDeviceMotionUpdates];
        g_on = false;
        return DE_OK;
    }
    if (!de_platform_motion_supported())
        return DE_FAIL(DE_ERR_UNSUPPORTED, "motion: CoreMotion device motion is not available");
    CMMotionManager *mm = de__mm();
    if (g_on)
        [mm stopDeviceMotionUpdates]; /* restart: starting resets the reference frame */
    mm.deviceMotionUpdateInterval = DE__MOTION_INTERVAL;
    [mm startDeviceMotionUpdatesUsingReferenceFrame:CMAttitudeReferenceFrameXArbitraryZVertical];
    g_on = true;
    g_checked = false;
    return DE_OK;
}

de_result de_platform_motion_read(de_platform_motion *out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "motion read: NULL out");
    if (!de_platform_motion_supported())
        return DE_FAIL(DE_ERR_UNSUPPORTED, "motion: CoreMotion device motion is not available");
    if (!g_on)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "motion read: motion is not enabled");
    CMDeviceMotion *dm = g_mm.deviceMotion;
    if (!dm)
        return DE_FAIL(DE_ERR_BUSY, "motion read: no sample yet");
    memset(out, 0, sizeof *out);
    const CMRotationMatrix R = dm.attitude.rotationMatrix;
    const f32 m[9] = {(f32)R.m11, (f32)R.m21, (f32)R.m31, (f32)R.m12, (f32)R.m22,
                      (f32)R.m32, (f32)R.m13, (f32)R.m23, (f32)R.m33};
    de__motion_quat_from_matrix(m, out->attitude);
    out->gravity[0] = (f32)dm.gravity.x;
    out->gravity[1] = (f32)dm.gravity.y;
    out->gravity[2] = (f32)dm.gravity.z;
    out->rotation_rate[0] = (f32)dm.rotationRate.x;
    out->rotation_rate[1] = (f32)dm.rotationRate.y;
    out->rotation_rate[2] = (f32)dm.rotationRate.z;
    out->flags = DE_PLATFORM_MOTION_OS | (g_mm.gyroAvailable ? DE_PLATFORM_MOTION_GYRO : 0u);
    /* CMLogItem.timestamp is seconds of system uptime; move it into de_time_now_ns(). */
    const double age = [NSProcessInfo processInfo].systemUptime - dm.timestamp;
    const u64 now = de_time_now_ns();
    const u64 age_ns = age > 0.0 ? (u64)(age * 1e9) : 0u;
    out->time_ns = age_ns < now ? now - age_ns : now;
    if (!g_checked) {
        /* One check per enable that the attitude and CoreMotion's gravity agree, so a device run
         * shows a wrong axis convention in the log at once. */
        g_checked = true;
        f32 g[3];
        de__motion_gravity_from_quat(out->attitude, g);
        const f32 d = fabsf(g[0] - out->gravity[0]) + fabsf(g[1] - out->gravity[1]) +
                      fabsf(g[2] - out->gravity[2]);
        if (d > 0.1f)
            DE_WARN(DE_LOG_CAT_PLATFORM,
                    "motion: attitude gravity (%.2f %.2f %.2f) differs from CoreMotion "
                    "(%.2f %.2f %.2f)",
                    (double)g[0], (double)g[1], (double)g[2], (double)out->gravity[0],
                    (double)out->gravity[1], (double)out->gravity[2]);
    }
    return DE_OK;
}

void de__motion_os_stop(void) {
    if (g_on && g_mm)
        [g_mm stopDeviceMotionUpdates];
    g_on = false;
}

/* ---------- Reduce Motion ---------- */

static de_atomic_u32 g_changed;
static id g_observer;

bool de__reduce_motion_os_query(void) {
    return UIAccessibilityIsReduceMotionEnabled() ? true : false;
}

bool de__reduce_motion_os_changed(void) {
    if (!g_observer) {
        g_observer = [[NSNotificationCenter defaultCenter]
            addObserverForName:UIAccessibilityReduceMotionStatusDidChangeNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification *n) {
                      (void)n;
                      de_atomic_store_u32(&g_changed, 1, DE_ATOMIC_RELEASE);
                    }];
    }
    return de_atomic_exchange_u32(&g_changed, 0, DE_ATOMIC_ACQ_REL) != 0;
}
