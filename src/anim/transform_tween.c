/* transform_tween.c: DeTransformTween (DENG-1325). The pose is a function of the elapsed time:
 *
 *   base(tau) = lerp / slerp from -> to by de_ease(curve, tau / D)
 *   pose(tau) = base(tau) + correction * g(tau),   g = tau * (1 - tau / D)^2
 *
 * g is 0 at both ends and has slope 1 at tau = 0 and 0 at tau = D. A retarget sets the correction so
 * the velocity at tau = 0 equals the velocity the old tween had, so the motion has no snap, and the
 * target is still reached with zero correction velocity. Velocities are measured on the pose
 * function itself, so the match holds for every curve. */
#include <dengine/de_anim.h>

#include <math.h>
#include <string.h>

#define VEL_H 1e-3f /* seconds: width of the velocity probe */

static bool g_reduce_motion;

void de_tween_set_reduce_motion(bool reduce) {
    g_reduce_motion = reduce;
}
bool de_tween_reduce_motion(void) {
    return g_reduce_motion;
}

static f32 clampf(f32 v, f32 lo, f32 hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

/* ---- rotation vector helpers ---- */
static de_quat rotvec_to_quat(de_vec3 v) {
    const f32 angle = de_v3_length(v);
    if (angle < 1e-12f)
        return de_quat_identity();
    const f32 s = sinf(angle * .5f) / angle;
    de_quat q = {v.x * s, v.y * s, v.z * s, cosf(angle * .5f)};
    return q;
}
static de_vec3 quat_to_rotvec(de_quat q) {
    if (q.w < 0) {
        q.x = -q.x;
        q.y = -q.y;
        q.z = -q.z;
        q.w = -q.w;
    }
    const f32 s = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z);
    if (s < 1e-12f) {
        de_vec3 r = {0, 0, 0};
        return r;
    }
    const f32 k = 2 * atan2f(s, q.w) / s;
    de_vec3 r = {q.x * k, q.y * k, q.z * k};
    return r;
}

/* ---- pose function ---- */
static f32 g_of(const DeTransformTween *t, f32 tau) {
    if (!(t->duration > 0) || tau >= t->duration)
        return 0;
    const f32 r = 1 - tau / t->duration;
    return tau * r * r;
}

static de_transform pose_at(const DeTransformTween *t, f32 tau, bool corrected) {
    de_transform out;
    if (!(t->duration > 0) || tau >= t->duration) {
        out.position = t->to_position;
        out.rotation = t->to_rotation;
        out.scale = t->to_scale;
        return out;
    }
    const f32 e = de_ease((de_ease_curve)t->curve, tau / t->duration);
    const f64 e64 = (f64)e;
    out.position.x = t->from_position.x + (t->to_position.x - t->from_position.x) * e64;
    out.position.y = t->from_position.y + (t->to_position.y - t->from_position.y) * e64;
    out.position.z = t->from_position.z + (t->to_position.z - t->from_position.z) * e64;
    out.scale = de_v3_lerp(t->from_scale, t->to_scale, e);
    out.rotation = de_quat_normalize(de_quat_slerp(t->from_rotation, t->to_rotation, e));
    if (corrected) {
        const f32 g = g_of(t, tau);
        out.position = de_dv3_add(out.position, de_dv3_scale(t->position_correction, (f64)g));
        out.scale = de_v3_add(out.scale, de_v3_scale(t->scale_correction, g));
        out.rotation = de_quat_mul(rotvec_to_quat(de_v3_scale(t->rotation_correction, g)),
                                   out.rotation);
    }
    return out;
}

typedef struct vel {
    de_dvec3 p;
    de_vec3 s, w;
} vel;

/* Velocity of the pose function at tau, measured over [tau - h, tau + h] clamped to [0, D]. */
static vel velocity_at(const DeTransformTween *t, f32 tau, bool corrected) {
    vel v;
    memset(&v, 0, sizeof v);
    if (!(t->duration > 0) || tau >= t->duration)
        return v;
    const f32 lo = fmaxf(tau - VEL_H, 0), hi = fminf(tau + VEL_H, t->duration);
    const f32 span = hi - lo;
    if (!(span > 0))
        return v;
    const de_transform a = pose_at(t, lo, corrected), b = pose_at(t, hi, corrected);
    v.p = de_dv3_scale(de_dv3_sub(b.position, a.position), 1.0 / (f64)span);
    v.s = de_v3_scale(de_v3_sub(b.scale, a.scale), 1 / span);
    v.w = de_v3_scale(quat_to_rotvec(de_quat_mul(b.rotation, de_quat_conj(a.rotation))), 1 / span);
    return v;
}

DeTransformTween de_transform_tween_make(const de_transform *from, const de_transform *to,
                                         f32 duration, de_ease_curve curve) {
    DeTransformTween t;
    memset(&t, 0, sizeof t);
    t.from_position = from->position;
    t.to_position = to->position;
    t.from_rotation = de_quat_normalize(from->rotation);
    t.to_rotation = de_quat_normalize(to->rotation);
    t.from_scale = from->scale;
    t.to_scale = to->scale;
    t.duration = (isfinite(duration) && duration > 0) ? duration : 0;
    t.curve = (u32)curve;
    t.fade = 1;
    t.active = t.duration > 0;
    return t;
}

de_transform de_transform_tween_sample(const DeTransformTween *t) {
    return pose_at(t, t->elapsed, true);
}

void de_transform_tween_velocity(const DeTransformTween *t, de_dvec3 *position, de_vec3 *scale,
                                 de_vec3 *angular) {
    const vel v = velocity_at(t, t->elapsed, true);
    if (position)
        *position = v.p;
    if (scale)
        *scale = v.s;
    if (angular)
        *angular = v.w;
}

void de_transform_tween_step(DeTransformTween *t, f32 dt, de_transform *out) {
    if (t->active) {
        if (isfinite(dt) && dt > 0)
            t->elapsed += dt;
        if (!(t->elapsed < t->duration)) {
            t->elapsed = t->duration;
            t->active = false;
        }
    }
    const f32 progress = t->duration > 0 ? clampf(t->elapsed / t->duration, 0, 1) : 1;
    t->fade = g_reduce_motion ? progress : 1;
    if (out) {
        if (g_reduce_motion) {
            out->position = t->to_position;
            out->rotation = t->to_rotation;
            out->scale = t->to_scale;
        } else {
            *out = pose_at(t, t->elapsed, true);
        }
    }
}

void de_transform_tween_retarget(DeTransformTween *t, const de_transform *to, f32 duration) {
    const de_transform now = pose_at(t, t->elapsed, true);
    const vel v0 = velocity_at(t, t->elapsed, true);
    DeTransformTween n = de_transform_tween_make(&now, to, duration, (de_ease_curve)t->curve);
    if (n.duration > 0) {
        /* The probe of the new tween at tau = 0 spans [0, h]; the correction's share of it is
         * g(h) / h = (1 - h / D)^2, so divide by that to land exactly on v0. */
        const f32 h = fminf(VEL_H, n.duration);
        const f32 r = 1 - h / n.duration;
        const f32 k = r * r;
        const vel b = velocity_at(&n, 0, false);
        n.position_correction = de_dv3_scale(de_dv3_sub(v0.p, b.p), 1.0 / (f64)k);
        n.scale_correction = de_v3_scale(de_v3_sub(v0.s, b.s), 1 / k);
        n.rotation_correction = de_v3_scale(de_v3_sub(v0.w, b.w), 1 / k);
    }
    *t = n;
}

/* ---- ECS ---- */
#define TWEEN_SYSTEM "de.anim.transform_tween"

static void tween_chunk(const de_query_chunk *chunk, void *user) {
    const f32 dt = *(const f32 *)user;
    DeTransformTween *tw = chunk->columns[0];
    DeTransform *tr = chunk->columns[1];
    for (u32 i = 0; i < chunk->count; ++i) {
        if (!tw[i].active && tw[i].fade >= 1)
            continue; /* finished and settled: leave the transform to its owner */
        de_transform_tween_step(&tw[i], dt, &tr[i]);
    }
}

static void tween_system(de_system_ctx *ctx) {
    f32 dt = ctx->dt;
    de_query_each(ctx->world, ctx->queries[0], tween_chunk, &dt);
}

static const de_field_info k_tween_fields[] = {
    DE_FIELD(DeTransformTween, from_position, DE_FK_DVEC3, DE_FIELD_DEFAULT),
    DE_FIELD(DeTransformTween, to_position, DE_FK_DVEC3, DE_FIELD_DEFAULT),
    DE_FIELD(DeTransformTween, position_correction, DE_FK_DVEC3, DE_FIELD_DEFAULT),
    DE_FIELD(DeTransformTween, from_rotation, DE_FK_QUAT, DE_FIELD_DEFAULT),
    DE_FIELD(DeTransformTween, to_rotation, DE_FK_QUAT, DE_FIELD_DEFAULT),
    DE_FIELD(DeTransformTween, rotation_correction, DE_FK_VEC3, DE_FIELD_DEFAULT),
    DE_FIELD(DeTransformTween, from_scale, DE_FK_VEC3, DE_FIELD_DEFAULT),
    DE_FIELD(DeTransformTween, to_scale, DE_FK_VEC3, DE_FIELD_DEFAULT),
    DE_FIELD(DeTransformTween, scale_correction, DE_FK_VEC3, DE_FIELD_DEFAULT),
    DE_FIELD(DeTransformTween, duration, DE_FK_F32, DE_FIELD_DEFAULT),
    DE_FIELD(DeTransformTween, elapsed, DE_FK_F32, DE_FIELD_DEFAULT),
    DE_FIELD(DeTransformTween, fade, DE_FK_F32, DE_FIELD_DEFAULT),
    DE_FIELD(DeTransformTween, curve, DE_FK_U32, DE_FIELD_DEFAULT),
    DE_FIELD(DeTransformTween, active, DE_FK_BOOL, DE_FIELD_DEFAULT),
};

static void construct_tween(void *obj) {
    const de_transform id = de_transform_identity();
    *(DeTransformTween *)obj = de_transform_tween_make(&id, &id, 0, DE_EASE_LINEAR);
}

de_component de_tween_attach(de_world *w) {
    de_component none = {0};
    if (!w) {
        DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_tween_attach: world is NULL");
        return none;
    }
    de_type_registry *r = de_world_types(w);
    de_component comp = de_component_find(w, "DeTransformTween");
    if (comp.id) /* idempotent: component and system were added by an earlier call */
        return comp;
    de_type_id type;
    de_type_desc d = DE_TYPE_DESC(DeTransformTween, 1, k_tween_fields);
    d.hooks.construct = construct_tween;
    type = de_type_register(r, &d);
    if (!type.id)
        return none;
    comp = de_component_register(w, type, DE_COMP_SERIALIZE | DE_COMP_SNAPSHOT);
    if (!comp.id)
        return none;
    const de_builtin_component_ids ids = de_builtin_components(w);
    if (!ids.transform.id)
        return none;
    const de_query_term terms[] = {{comp, DE_WRITE}, {ids.transform, DE_WRITE}};
    const de_query_desc q = {terms, 2u, NULL, 0u};
    const char *const before[] = {DE_TRANSFORM_PROPAGATE_SYSTEM};
    de_system_desc sd;
    memset(&sd, 0, sizeof sd);
    sd.name = TWEEN_SYSTEM;
    sd.schedule = DE_SCHEDULE_POST_UPDATE;
    sd.fn = tween_system;
    sd.queries = &q;
    sd.query_count = 1u;
    sd.before = before;
    sd.before_count = 1u;
    if (!DE_HANDLE_VALID(de_system_add(w, &sd)))
        return none;
    return comp;
}
