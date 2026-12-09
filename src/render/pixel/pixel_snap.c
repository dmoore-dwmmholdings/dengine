#include "pixel_internal.h"
#include "render/renderer_internal.h"
#include "render/scene/gpu_scene.h"
#include "render/world/render_world.h"
#include <string.h>
/* Every view gets an immutable per-frame copy. All its passes, including TLAS, share it. */
struct de__pixel_snapshots {
    de_renderer *r;
    struct {
        de_gpu_buffer buffer;
        u32 capacity;
    } views[DE__VIEW_MAX][DE__RENDER_MAX_FRAMES_IN_FLIGHT];
};
static de_vec3 snap_delta(const de_affine *m, const DeSprite *sprite, de_dvec3 origin,
                          const de__pixel_snap_grid *grid) {
    if (!grid->enabled)
        return (de_vec3){0};
    de_dvec3 relative = {origin.x + m->m[9] + m->m[0] * sprite->pivot.x +
                             m->m[3] * sprite->pivot.y - grid->camera.x,
                         origin.y + m->m[10] + m->m[1] * sprite->pivot.x +
                             m->m[4] * sprite->pivot.y - grid->camera.y,
                         origin.z + m->m[11] + m->m[2] * sprite->pivot.x +
                             m->m[5] * sprite->pivot.y - grid->camera.z};
    de_vec2 ignored;
    de_dvec3 snapped = de__pixel_snap(relative, grid->plane, grid->texel, &ignored);
    return (de_vec3){(f32)(snapped.x - relative.x), (f32)(snapped.y - relative.y),
                     (f32)(snapped.z - relative.z)};
}
static void snap_stage(de__view_frame *vf, void *user) {
    de__pixel_snapshots *owner = user;
    de_renderer *r = owner->r;
    de__gpu_scene_view_instances(r->gpu_scene, (de_gpu_buffer){0});
    bool current_snap = vf->pixel_grid.enabled;
    /* Record actual application, including allocation failure, for the next frame. */
    vf->pixel_grid.enabled = false;
    if ((!current_snap && !vf->prev_pixel_grid.enabled) || !vf->world)
        return;
    u32 slot = (vf->view.id & 255u) - 1u, ring = (u32)(vf->frame_index % r->frames_in_flight);
    if (slot >= DE__VIEW_MAX)
        return;
    u32 count = vf->world->instances.count;
    if (!count)
        return;
    if (count > owner->views[slot][ring].capacity) {
        u32 capacity = 64;
        while (capacity < count)
            capacity *= 2;
        de_gpu_buffer next = de_gpu_buffer_create(
            r->dev, &(de_gpu_buffer_desc){.size = (u64)capacity * sizeof(de__gs_instance),
                                          .stride = sizeof(de__gs_instance), /* DENG-1369 */
                                          .usage = DE_USAGE_STORAGE,
                                          .memory = DE_MEM_UPLOAD,
                                          .name = "pixel view snapped instances"});
        if (!next.id)
            return;
        de_gpu_buffer_destroy(r->dev, owner->views[slot][ring].buffer);
        owner->views[slot][ring].buffer = next;
        owner->views[slot][ring].capacity = capacity;
    }
    de_gpu_buffer buffer = owner->views[slot][ring].buffer;
    de__gs_instance *instances = de_gpu_buffer_map(r->dev, buffer);
    if (!instances)
        return;
    de__pixel_snap_grid current = vf->pixel_grid;
    current.enabled = current_snap;
    const de__rw_instances *src = &vf->world->instances;
    for (u32 i = 0; i < count; ++i) {
        de__gpu_scene_pack_frame_instance(r->gpu_scene, vf->world, i, &instances[i]);
        if (!src->entity[i] || !(src->flags[i] & DE__RW_INST_SPRITE))
            continue;
        const DeSprite *sprite = &src->sprite[i];
        de_vec3 a = snap_delta(&src->transform[i], sprite, vf->world->origin, &current);
        de_vec3 b =
            snap_delta(&src->prev_transform[i], sprite, vf->world->origin, &vf->prev_pixel_grid);
        f32 delta[3] = {a.x, a.y, a.z}, previous_delta[3] = {b.x, b.y, b.z};
        for (u32 axis = 0; axis < 3; ++axis) {
            instances[i].transform[axis].v[3] += delta[axis];
            instances[i].prev_transform[axis].v[3] += previous_delta[axis];
            instances[i].aabb_min.v[axis] += delta[axis];
            instances[i].aabb_max.v[axis] += delta[axis];
            instances[i].sphere.v[axis] += delta[axis];
        }
    }
    vf->pixel_grid.enabled = current_snap;
    de__gpu_scene_view_instances(r->gpu_scene, buffer);
}
de_result de__pixel_snapshots_create(de_renderer *r, de__pixel_snapshots **out) {
    *out = DE_NEW(r->alloc, de__pixel_snapshots, DE_MEM_RENDER);
    if (!*out)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "pixel snapshots");
    memset(*out, 0, sizeof **out);
    (*out)->r = r;
    return de__view_register_stage(r, DE__VIEW_SLOT_VISIBILITY, INT32_MIN, "pixel.snap", snap_stage,
                                   *out);
}
void de__pixel_snapshots_destroy(de_renderer *r, de__pixel_snapshots *owner) {
    if (!owner)
        return;
    de__view_unregister_stage(r, snap_stage, owner);
    for (u32 v = 0; v < DE__VIEW_MAX; ++v)
        for (u32 ring = 0; ring < DE__RENDER_MAX_FRAMES_IN_FLIGHT; ++ring)
            de_gpu_buffer_destroy(r->dev, owner->views[v][ring].buffer);
    DE_FREE(r->alloc, owner, sizeof *owner);
}
