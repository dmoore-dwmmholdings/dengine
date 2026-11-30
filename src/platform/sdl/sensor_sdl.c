/* sensor_sdl.c: device motion sensors (tablets, some laptops and handhelds) through SDL_Sensor
 * (SPEC §6; DENG-246). Gamepad sensors are in gamepad_sdl.c.
 *
 * Sensors are listed by SDL instance id. An open sensor is updated by every SDL_PumpEvents()
 * (inside de_platform_pump()); de_platform_sensor_read() returns its latest sample. Its
 * SDL_EVENT_SENSOR_UPDATE events are not forwarded to the raw ring (input_sdl.c): the input hook
 * hands them to de__platform_sdl_sensor_update(), which keeps each sample with its times
 * (de_platform_sensor_read_ex()) and feeds the motion fusion (DENG-1004).
 *
 * Device motion (de_platform_motion_*) on every SDL platform but iOS: the first accelerometer and
 * gyroscope go through the complementary filter in motion_common.c, one SDL event at a time, so
 * the filter integrates every sample with its own timestamp rather than once per frame. iOS uses
 * CoreMotion's fusion instead (motion_uikit.m).
 */
#include "platform/sdl/sdl_internal.h"

#include <string.h>

static de__platform_sdl_devices *de__devices(void) {
    de__platform_sdl_state *st = de__platform_sdl_get();
    if (!st || !st->devices)
        return NULL;
    DE__PLATFORM_SDL_ASSERT_MAIN(st);
    return st->devices;
}

static de__platform_sdl_sensor *de__open_slot(de__platform_sdl_devices *dv, SDL_SensorID id) {
    for (u32 i = 0; i < DE__PLATFORM_SDL_SENSOR_MAX; i++)
        if (dv->sensors[i].id == id && dv->sensors[i].sensor)
            return &dv->sensors[i];
    return NULL;
}

void de__platform_sdl_sensors_close_all(de__platform_sdl_devices *dv) {
    for (u32 i = 0; i < DE__PLATFORM_SDL_SENSOR_MAX; i++)
        if (dv->sensors[i].sensor)
            SDL_CloseSensor(dv->sensors[i].sensor);
    memset(dv->sensors, 0, sizeof dv->sensors);
    dv->motion_on = false;
    dv->motion_accel = dv->motion_gyro = 0;
    dv->motion_owns_accel = dv->motion_owns_gyro = false;
#if DE__MOTION_COREMOTION
    de__motion_os_stop();
#endif
}

void de__platform_sdl_sensor_update(de__platform_sdl_devices *dv, const SDL_SensorEvent *ev,
                                    u64 time_ns) {
    de__platform_sdl_sensor *s = de__open_slot(dv, ev->which);
    if (!s)
        return;
    s->data[0] = ev->data[0];
    s->data[1] = ev->data[1];
    s->data[2] = ev->data[2];
    s->time_ns = time_ns;
    s->sensor_time_ns = ev->sensor_timestamp;
    if (!dv->motion_on)
        return;
    /* dt comes from the device clock when the sensor has one, else from the host time. */
    const u64 t = ev->sensor_timestamp ? ev->sensor_timestamp : time_ns;
    if (ev->which == dv->motion_accel)
        de__motion_fusion_accel(&dv->fusion, s->data, t, time_ns);
    else if (ev->which == dv->motion_gyro)
        de__motion_fusion_gyro(&dv->fusion, s->data, t, time_ns);
}

u32 de_platform_sensors(de_platform_sensor_info *out, u32 max) {
    de__platform_sdl_devices *dv = de__devices();
    if (!dv || !dv->sensors_ok)
        return 0;
    int count = 0;
    SDL_SensorID *ids = SDL_GetSensors(&count);
    if (!ids)
        return 0;
    for (int i = 0; out && i < count && (u32)i < max; i++) {
        de_platform_sensor_info *o = &out[i];
        memset(o, 0, sizeof *o);
        o->id = ids[i];
        o->type = de__platform_sdl_sensor_type_from_sdl(SDL_GetSensorTypeForID(ids[i]));
        const char *name = SDL_GetSensorNameForID(ids[i]);
        if (name) {
            size_t n = strlen(name);
            if (n >= sizeof o->name)
                n = sizeof o->name - 1u;
            while (n > 0 && ((unsigned char)name[n] & 0xC0u) == 0x80u)
                n--;
            memcpy(o->name, name, n);
        }
    }
    SDL_free(ids);
    return count > 0 ? (u32)count : 0u;
}

de_result de_platform_sensor_enable(u32 sensor, bool on) {
    de__platform_sdl_devices *dv = de__devices();
    if (!dv || !dv->sensors_ok)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "sensors: not available");
    de__platform_sdl_sensor *s = de__open_slot(dv, (SDL_SensorID)sensor);
    if (!on) {
        if (s) {
            SDL_CloseSensor(s->sensor);
            memset(s, 0, sizeof *s);
        }
        return DE_OK;
    }
    if (s)
        return DE_OK;
    for (u32 i = 0; i < DE__PLATFORM_SDL_SENSOR_MAX; i++) {
        if (dv->sensors[i].sensor)
            continue;
        SDL_Sensor *h = SDL_OpenSensor((SDL_SensorID)sensor);
        if (!h)
            return DE_FAIL(DE_ERR_NOT_FOUND, "sensor %u: %s", (unsigned)sensor, SDL_GetError());
        memset(&dv->sensors[i], 0, sizeof dv->sensors[i]);
        dv->sensors[i].id = (SDL_SensorID)sensor;
        dv->sensors[i].sensor = h;
        return DE_OK;
    }
    return DE_FAIL(DE_ERR_BUSY, "sensors: %d already open", DE__PLATFORM_SDL_SENSOR_MAX);
}

de_result de_platform_sensor_read(u32 sensor, f32 out[3]) {
    de__platform_sdl_devices *dv = de__devices();
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "sensor read: NULL out");
    de__platform_sdl_sensor *s = dv ? de__open_slot(dv, (SDL_SensorID)sensor) : NULL;
    if (!s)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "sensor %u is not open", (unsigned)sensor);
    float v[3] = {0.0f, 0.0f, 0.0f};
    if (!SDL_GetSensorData(s->sensor, v, 3))
        return DE_FAIL(DE_ERR_IO, "sensor %u read: %s", (unsigned)sensor, SDL_GetError());
    out[0] = v[0];
    out[1] = v[1];
    out[2] = v[2];
    return DE_OK;
}

de_result de_platform_sensor_read_ex(u32 sensor, de_platform_sensor_sample *out) {
    de__platform_sdl_devices *dv = de__devices();
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "sensor read: NULL out");
    de__platform_sdl_sensor *s = dv ? de__open_slot(dv, (SDL_SensorID)sensor) : NULL;
    if (!s)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "sensor %u is not open", (unsigned)sensor);
    memset(out, 0, sizeof *out);
    if (s->time_ns) {
        memcpy(out->data, s->data, sizeof out->data);
        out->time_ns = s->time_ns;
        out->sensor_time_ns = s->sensor_time_ns;
        return DE_OK;
    }
    /* No event yet (the pump has not run since the sensor opened): SDL's value, no times. */
    return de_platform_sensor_read(sensor, out->data);
}

/* ---------- device motion (not iOS) ---------- */

#if !DE__MOTION_COREMOTION

/* The first device sensor of `type`, or 0. */
static SDL_SensorID de__first_sensor(SDL_SensorType type) {
    int count = 0;
    SDL_SensorID *ids = SDL_GetSensors(&count);
    SDL_SensorID found = 0;
    for (int i = 0; ids && i < count && !found; i++)
        if (SDL_GetSensorTypeForID(ids[i]) == type)
            found = ids[i];
    SDL_free(ids);
    return found;
}

bool de_platform_motion_supported(void) {
    de__platform_sdl_devices *dv = de__devices();
    return dv && dv->sensors_ok && de__first_sensor(SDL_SENSOR_ACCEL) != 0;
}

/* Closes the sensors that de_platform_motion_enable() opened. */
static void de__motion_close(de__platform_sdl_devices *dv) {
    if (dv->motion_owns_accel)
        (void)de_platform_sensor_enable(dv->motion_accel, false);
    if (dv->motion_owns_gyro)
        (void)de_platform_sensor_enable(dv->motion_gyro, false);
    dv->motion_on = false;
    dv->motion_accel = dv->motion_gyro = 0;
    dv->motion_owns_accel = dv->motion_owns_gyro = false;
}

de_result de_platform_motion_enable(bool on) {
    de__platform_sdl_devices *dv = de__devices();
    if (!on) {
        if (dv && dv->motion_on)
            de__motion_close(dv);
        return DE_OK;
    }
    if (!dv || !dv->sensors_ok)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "motion: no sensor support");
    const SDL_SensorID accel = de__first_sensor(SDL_SENSOR_ACCEL);
    if (!accel)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "motion: this device has no accelerometer");
    if (dv->motion_on)
        de__motion_close(dv);
    const bool accel_open = de__open_slot(dv, accel) != NULL;
    DE_TRY(de_platform_sensor_enable(accel, true));
    dv->motion_accel = accel;
    dv->motion_owns_accel = !accel_open;
    /* A gyroscope is optional: without one the attitude follows the accelerometer. */
    const SDL_SensorID gyro = de__first_sensor(SDL_SENSOR_GYRO);
    if (gyro) {
        const bool gyro_open = de__open_slot(dv, gyro) != NULL;
        if (de_platform_sensor_enable(gyro, true) == DE_OK) {
            dv->motion_gyro = gyro;
            dv->motion_owns_gyro = !gyro_open;
        } else {
            DE_WARN(DE_LOG_CAT_PLATFORM, "motion: gyroscope %u did not open, accelerometer only",
                    (unsigned)gyro);
            de_error_clear();
        }
    }
    de__motion_fusion_reset(&dv->fusion);
    dv->motion_on = true;
    return DE_OK;
}

de_result de_platform_motion_read(de_platform_motion *out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "motion read: NULL out");
    de__platform_sdl_devices *dv = de__devices();
    if (!dv || !dv->sensors_ok)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "motion: no sensor support");
    if (!dv->motion_on) {
        if (!de__first_sensor(SDL_SENSOR_ACCEL))
            return DE_FAIL(DE_ERR_UNSUPPORTED, "motion: this device has no accelerometer");
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "motion read: motion is not enabled");
    }
    if (!de__motion_fusion_get(&dv->fusion, out))
        return DE_FAIL(DE_ERR_BUSY, "motion read: no sample yet");
    return DE_OK;
}

#endif /* !DE__MOTION_COREMOTION */
