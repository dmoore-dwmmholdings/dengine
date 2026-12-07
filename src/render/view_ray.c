/* view_ray.c: de_view_screen_ray and de_view_world_to_screen (DENG-1326). Pure math on a camera
 * description: no renderer or view state is read, so it runs on the main thread, in any build with
 * de_render, and without a GPU.
 *
 * It follows the renderer's camera rules (views.c matrices): the view matrix is the inverse of the
 * camera's world transform (camera space looks down -Z, +Y up, +X right), the aspect ratio is the
 * viewport's width / height in output pixels, zero fov / ortho height / near plane select the
 * defaults (60 degrees, 10 m, 0.1 m), and the projections are reverse-Z (de_m4_perspective_rz,
 * de_m4_ortho_rz with the far plane DE__VIEW_ORTHO_FAR): depth 1 at the near plane, 0 at the far
 * plane (perspective: at infinity). Everything is computed in f64, so a point survives the round
 * trip to far below a hundredth of a pixel. */
#include <dengine/de_render.h>

#include <math.h>

#define ORTHO_FAR 100000.0 /* DE__VIEW_ORTHO_FAR, views_internal.h */

typedef struct cam {
    f64 aspect, f, hh, near_z; /* f = 1 / tan(fov_y / 2); hh = half ortho height */
    bool ortho;
    f64 w, h;     /* viewport size in output pixels */
    f64 to_phys;  /* screen units -> output pixels */
} cam;

static bool cam_init(const de_view_camera *c, cam *k) {
    if (c == NULL || !isfinite(c->viewport_width) || !isfinite(c->viewport_height) ||
        !(c->viewport_width >= 1) || !(c->viewport_height >= 1))
        return false;
    const f32 fov = c->fov_y > 0 ? c->fov_y : 1.0471976f;
    k->ortho = c->projection == DE_PROJ_ORTHOGRAPHIC;
    k->w = c->viewport_width;
    k->h = c->viewport_height;
    k->aspect = k->w / k->h;
    k->f = 1.0 / tan((f64)fov * 0.5);
    k->hh = (c->ortho_height > 0 ? c->ortho_height : 10.0f) * 0.5;
    k->near_z = c->near_z > 0 ? c->near_z : 0.1f;
    const f64 content = c->content_scale > 0 ? c->content_scale : 1.0;
    switch (c->space) {
    case DE_VIEW_SPACE_OUTPUT_PIXELS:
        k->to_phys = 1.0;
        break;
    case DE_VIEW_SPACE_RENDER_PIXELS: {
        /* The renderer's internal size: the viewport x render_scale, rounded, at least 1 x 1. */
        const f64 rs = c->render_scale > 0 ? c->render_scale : 1.0;
        const f64 iw = fmax(1.0, floor(k->w * rs + 0.5));
        k->to_phys = k->w / iw;
        break;
    }
    default:
        k->to_phys = content;
        break;
    }
    return isfinite(k->f) && isfinite(k->to_phys) && k->f > 0 && k->to_phys > 0;
}

/* The camera's rotation matrix columns (right, up, back) in world space, and its scale. */
static void basis(const de_transform *t, f64 r[3][3]) {
    const f64 x = t->rotation.x, y = t->rotation.y, z = t->rotation.z, w = t->rotation.w;
    const f64 n = x * x + y * y + z * z + w * w;
    const f64 s = n > 0 ? 2.0 / n : 0.0;
    const f64 xx = x * x * s, yy = y * y * s, zz = z * z * s;
    const f64 xy = x * y * s, xz = x * z * s, yz = y * z * s;
    const f64 wx = w * x * s, wy = w * y * s, wz = w * z * s;
    /* r[row][col] */
    r[0][0] = 1 - (yy + zz);
    r[0][1] = xy - wz;
    r[0][2] = xz + wy;
    r[1][0] = xy + wz;
    r[1][1] = 1 - (xx + zz);
    r[1][2] = yz - wx;
    r[2][0] = xz - wy;
    r[2][1] = yz + wx;
    r[2][2] = 1 - (xx + yy);
}

static f64 scale_of(f32 s) {
    return s != 0 && isfinite(s) ? (f64)s : 1.0;
}

bool de_view_screen_ray(const de_view_camera *camera, de_vec2 point, de_view_ray *out) {
    cam k;
    if (out == NULL || !cam_init(camera, &k) || !isfinite(point.x) || !isfinite(point.y))
        return false;
    const f64 ndc_x = 2.0 * ((f64)point.x * k.to_phys) / k.w - 1.0;
    const f64 ndc_y = 1.0 - 2.0 * ((f64)point.y * k.to_phys) / k.h;
    /* Camera space: the eye ray (perspective) or a ray from the near plane (orthographic). */
    f64 o[3], d[3];
    if (k.ortho) {
        o[0] = ndc_x * k.hh * k.aspect;
        o[1] = ndc_y * k.hh;
        o[2] = -k.near_z;
        d[0] = 0;
        d[1] = 0;
        d[2] = -1;
    } else {
        o[0] = o[1] = o[2] = 0;
        d[0] = ndc_x * k.aspect / k.f;
        d[1] = ndc_y / k.f;
        d[2] = -1;
    }
    /* To world: p = t + R (S v). */
    const f64 sx = scale_of(camera->transform.scale.x), sy = scale_of(camera->transform.scale.y),
              sz = scale_of(camera->transform.scale.z);
    f64 r[3][3];
    basis(&camera->transform, r);
    f64 ow[3], dw[3];
    const f64 os[3] = {o[0] * sx, o[1] * sy, o[2] * sz}, ds[3] = {d[0] * sx, d[1] * sy, d[2] * sz};
    for (int i = 0; i < 3; ++i) {
        ow[i] = r[i][0] * os[0] + r[i][1] * os[1] + r[i][2] * os[2];
        dw[i] = r[i][0] * ds[0] + r[i][1] * ds[1] + r[i][2] * ds[2];
    }
    const f64 len = sqrt(dw[0] * dw[0] + dw[1] * dw[1] + dw[2] * dw[2]);
    if (!(len > 0))
        return false;
    out->origin.x = camera->transform.position.x + ow[0];
    out->origin.y = camera->transform.position.y + ow[1];
    out->origin.z = camera->transform.position.z + ow[2];
    out->direction.x = dw[0] / len;
    out->direction.y = dw[1] / len;
    out->direction.z = dw[2] / len;
    /* How fast the view depth grows along the unit ray: -z of the direction in camera space. */
    const f64 ux = dw[0] / len, uy = dw[1] / len, uz = dw[2] / len;
    const f64 rate = -(r[0][2] * ux + r[1][2] * uy + r[2][2] * uz) / sz;
    if (!(rate > 0))
        return false;
    if (k.ortho) { /* origin on the near plane (depth 1); the far plane (depth 0) is ORTHO_FAR */
        out->t_near = 0;
        out->t_far = (ORTHO_FAR - k.near_z) / rate;
    } else { /* origin at the eye; depth 1 at the near plane, depth 0 at infinity */
        out->t_near = k.near_z / rate;
        out->t_far = INFINITY;
    }
    return true;
}

bool de_view_world_to_screen(const de_view_camera *camera, de_dvec3 world, de_vec2 *point,
                             f32 *depth) {
    cam k;
    if (!cam_init(camera, &k) || !isfinite(world.x) || !isfinite(world.y) || !isfinite(world.z))
        return false;
    f64 r[3][3];
    basis(&camera->transform, r);
    const f64 dx = world.x - camera->transform.position.x, dy = world.y - camera->transform.position.y,
              dz = world.z - camera->transform.position.z;
    /* Camera space: R^T (p - t), then 1 / S. */
    const f64 vx = (r[0][0] * dx + r[1][0] * dy + r[2][0] * dz) / scale_of(camera->transform.scale.x);
    const f64 vy = (r[0][1] * dx + r[1][1] * dy + r[2][1] * dz) / scale_of(camera->transform.scale.y);
    const f64 vz = (r[0][2] * dx + r[1][2] * dy + r[2][2] * dz) / scale_of(camera->transform.scale.z);
    const f64 dist = -vz; /* distance in front of the camera */
    f64 ndc_x, ndc_y, ndc_z;
    if (k.ortho) {
        ndc_x = vx / (k.hh * k.aspect);
        ndc_y = vy / k.hh;
        ndc_z = (ORTHO_FAR - dist) / (ORTHO_FAR - k.near_z);
    } else {
        if (!(dist > 0))
            return false; /* behind (or in the plane of) the eye */
        ndc_x = vx * k.f / (k.aspect * dist);
        ndc_y = vy * k.f / dist;
        ndc_z = k.near_z / dist;
    }
    if (point != NULL) {
        point->x = (f32)((ndc_x + 1.0) * 0.5 * k.w / k.to_phys);
        point->y = (f32)((1.0 - ndc_y) * 0.5 * k.h / k.to_phys);
    }
    if (depth != NULL)
        *depth = (f32)ndc_z;
    return true;
}
