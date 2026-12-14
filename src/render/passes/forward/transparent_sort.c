/*
 * transparent_sort.c: the per-view transparent list of the forward pass (SPEC §12.5 step 6;
 * DENG-305). forward.h describes it: which materials are forward, the gather from the render
 * world and the GPU scene's CPU tables, and the back-to-front sort. No GPU work, no state.
 */
#include "render/passes/forward/forward.h"

#include "render/world/render_world.h"
#include "render/sprite/sprite_sort.h"
#include "core/de_sort.h"

#include <math.h>
#include <string.h>

/* =================================================================================================
 * The sort
 * ============================================================================================== */

bool de__transparent_before(const de__transparent_item *a, const de__transparent_item *b) {
    if (a->always_on_top != b->always_on_top)
        return !a->always_on_top;
    if (a->layer != b->layer)
        return a->layer < b->layer;
    if (a->order != b->order)
        return a->order < b->order;
    /* NaN: the farthest (drawn first), so it never breaks the order of the others. */
    const f32 da = isnan(a->depth) ? INFINITY : a->depth;
    const f32 db = isnan(b->depth) ? INFINITY : b->depth;
    if (da != db)
        return da > db;
    if ((u32)a->entity != (u32)b->entity)
        return (u32)a->entity < (u32)b->entity;
    if (a->entity != b->entity)
        return a->entity < b->entity;
    return a->index < b->index;
}

typedef struct radix_scratch {
    void *memory;
    size_t bytes;
} radix_scratch;
static void *sort_alloc(void *user, size_t size, size_t align, u32 tag) {
    (void)align;
    (void)tag;
    radix_scratch *s = user;
    return size <= s->bytes ? s->memory : NULL;
}
static void sort_free(void *user, void *ptr, size_t size) {
    (void)user;
    (void)ptr;
    (void)size;
}

/* Primary sorting leaves entity and gather-index ordering relevant only inside equal-key
 * runs. Small runs use stable insertion; large runs reuse the same radix scratch. */
static de_result sort_ties(de_sort_key64 *keys, u32 count, const de__transparent_item *payloads,
                           const de_allocator *allocator) {
    if (count <= DE_SORT_SMALL) {
        for (u32 i = 1; i < count; ++i) {
            de_sort_key64 value = keys[i];
            u32 j = i;
            while (j &&
                   de__transparent_before(&payloads[value.index], &payloads[keys[j - 1].index])) {
                keys[j] = keys[j - 1];
                --j;
            }
            keys[j] = value;
        }
        return DE_OK;
    }
    bool index_ordered = true, same_generation = true;
    u64 generation = payloads[keys[0].index].entity >> 32;
    for (u32 i = 1; i < count; ++i) {
        index_ordered &= payloads[keys[i - 1].index].index <= payloads[keys[i].index].index;
        same_generation &= (payloads[keys[i].index].entity >> 32) == generation;
    }
    if (same_generation) {
        /* Compact forward, then expand backward: unread source indices are preserved.
         * Common equal-depth batches need only the 32-bit entity-index radix passes. */
        de_sort_key32 *compact = (de_sort_key32 *)(void *)keys;
        for (u32 i = 0; i < count; ++i) {
            u32 index = (u32)keys[i].index;
            compact[i] = (de_sort_key32){
                index_ordered ? (u32)payloads[index].entity : payloads[index].index, index};
        }
        if (!index_ordered) {
            DE_TRY(de_radix_sort_u32(compact, count, allocator));
            for (u32 i = 0; i < count; ++i)
                compact[i].key = (u32)payloads[compact[i].index].entity;
        }
        DE_TRY(de_radix_sort_u32(compact, count, allocator));
        for (u32 i = count; i-- > 0;)
            keys[i] = (de_sort_key64){0, compact[i].index};
        return DE_OK;
    }
    if (!index_ordered) {
        for (u32 i = 0; i < count; ++i)
            keys[i].key = payloads[keys[i].index].index;
        DE_TRY(de_radix_sort_u64(keys, count, allocator));
    }
    for (u32 i = 0; i < count; ++i) {
        u64 entity = payloads[keys[i].index].entity;
        /* Entity index first, generation second, then the stably sorted gather index. */
        keys[i].key = (entity << 32) | (entity >> 32);
    }
    return de_radix_sort_u64(keys, count, allocator);
}

void de__transparent_sort(de__transparent_item *items, u32 n, de__transparent_item *scratch) {
    if (items == NULL || scratch == NULL || n < 2)
        return;
    DE_STATIC_ASSERT(sizeof(de__transparent_item) >= 2 * sizeof(de_sort_key64) + sizeof(u32),
                     "radix scratch fits");
    /* Preserve payloads once; sort compact metadata in the output array. */
    memcpy(scratch, items, (size_t)n * sizeof *items);
    de_sort_key64 *keys = (de_sort_key64 *)(void *)items;
    radix_scratch tmp = {keys + n, (size_t)n * sizeof *keys};
    de_allocator allocator = {.user = &tmp, .alloc = sort_alloc, .free = sort_free};
    bool has_overlay = false, has_scene = false;
    for (u32 i = 0; i < n; ++i) {
        const de__transparent_item *item = &scratch[i];
        keys[i] = (de_sort_key64){de__sprite_sort_key(item->layer, item->order, item->depth), i};
        has_overlay |= item->always_on_top;
        has_scene |= !item->always_on_top;
    }
    if (de_radix_sort_u64(keys, n, &allocator) != DE_OK)
        return;
    for (u32 begin = 0; begin < n;) {
        u32 end = begin + 1;
        while (end < n && keys[end].key == keys[begin].key)
            ++end;
        /* Find the whole run before replacing its primary keys with tie-break keys. */
        if (end - begin > 1 && sort_ties(keys + begin, end - begin, scratch, &allocator) != DE_OK)
            return;
        begin = end;
    }
    /* Put the permutation after both key arrays. Forward payload writes cannot
     * reach an unread index: the last n u32s end at the last output item. */
    u32 *indices = (u32 *)(void *)((u8 *)items + (size_t)n * sizeof *items) - n;
    u32 dst = 0;
    if (has_overlay && has_scene) {
        for (u32 i = 0; i < n; ++i)
            if (!scratch[keys[i].index].always_on_top)
                indices[dst++] = (u32)keys[i].index;
        for (u32 i = 0; i < n; ++i)
            if (scratch[keys[i].index].always_on_top)
                indices[dst++] = (u32)keys[i].index;
    } else {
        for (u32 i = 0; i < n; ++i)
            indices[i] = (u32)keys[i].index;
    }
    for (u32 i = 0; i < n; ++i) {
        u32 source = indices[i];
        items[i] = scratch[source];
    }
}

/* =================================================================================================
 * The gather
 * ============================================================================================== */

/* Per material slot: forward (bit 0), double-sided (bit 1), transmissive (bit 2), full model (bit
 * 3), layered model (bit 4: opaque clearcoat or sheen; full wins when an instance has both), and
 * for a layered-model slot the layers it needs (bits 7, 8; DENG-1348). */
enum {
    MAT_FORWARD = 1u,
    MAT_DOUBLE_SIDED = 2u,
    MAT_TRANSMISSIVE = 4u,
    MAT_FULL_MODEL = 8u,
    MAT_LAYERED = 16u,
    MAT_FINISH = 32u, /* DENG-1317: a layered (finish, holo) material, within the finish shader */
    MAT_CUSTOM = 64u, /* DENG-1317: a model with a forward hook (de_material_model_set_forward) */
    MAT_COAT = 128u,  /* DENG-1348: a layered-tier material with clearcoat */
    MAT_SHEEN = 256u  /* DENG-1348: a layered-tier material with sheen */
};

/* The material bits of slot `m` for the list kind: the transparent list takes forward materials,
 * the opaque list (DENG-1311) every other READY material. 0: not listed. */
static u16 material_bits(const de__gs_material *m, bool opaque, u32 hook_models) {
    if (opaque) {
        if ((m->flags & DE__GS_MATERIAL_READY) == 0u || de__forward_material(m))
            return 0u;
        if (m->model >= DE__MATERIAL_MODEL_FIRST_GAME && m->model < DE__MATERIAL_MODEL_MAX &&
            ((hook_models >> m->model) & 1u) != 0u)
            return (u16)(MAT_FORWARD | MAT_CUSTOM |
                        ((m->flags & DE__GS_MATERIAL_DOUBLE_SIDED) != 0u ? MAT_DOUBLE_SIDED : 0u));
        const u32 model = de__opaque_base_material(m)      ? 0u
                          : de__opaque_layered_material(m) ? MAT_LAYERED
                          : de__opaque_finish_material(m)  ? MAT_FINISH
                                                           : MAT_FULL_MODEL;
        /* DENG-1348: the layers a layered-tier material needs pick its pipeline. */
        const u32 mask = model == MAT_LAYERED ? de__opaque_layer_mask(m) : 0u;
        const u32 layers = ((mask & DE__FWD_LAYER_COAT) != 0u ? MAT_COAT : 0u) |
                           ((mask & DE__FWD_LAYER_SHEEN) != 0u ? MAT_SHEEN : 0u);
        return (u16)(MAT_FORWARD | model | layers |
                     ((m->flags & DE__GS_MATERIAL_DOUBLE_SIDED) != 0u ? MAT_DOUBLE_SIDED : 0u));
    }
    if (!de__forward_material(m))
        return 0u;
    return (u16)(MAT_FORWARD | (de__forward_base_material(m) ? 0u : MAT_FULL_MODEL) |
                ((m->flags & DE__GS_MATERIAL_DOUBLE_SIDED) != 0u ? MAT_DOUBLE_SIDED : 0u) |
                ((m->features & DE__MATERIAL_FEATURE_TRANSMISSION) != 0u ? MAT_TRANSMISSIVE : 0u));
}

static u32 gather(const de__transparent_view *v, de_arena *arena, de__transparent_item **out,
                  de__transparent_counts *counts, bool opaque) {
    *out = NULL;
    de__transparent_counts c = {0};
    if (counts != NULL)
        *counts = c;
    if (v == NULL || v->gs == NULL || v->world == NULL || arena == NULL)
        return 0;
    const de__gpu_scene_table_info mt = de__gpu_scene_table(v->gs, DE__GS_MATERIALS);
    if (mt.count == 0)
        return 0;
    u16 *mat = (u16 *)de_arena_push_zero(arena, (size_t)mt.count * sizeof *mat, 16);
    if (mat == NULL) {
        if (counts != NULL) {
            c.allocation_failed = true;
            *counts = c;
        }
        (void)DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward: the frame arena is full");
        return 0;
    }
    u8 *model_of = (u8 *)de_arena_push_zero(arena, mt.count, 16);
    if (model_of == NULL) {
        if (counts != NULL) {
            c.allocation_failed = true;
            *counts = c;
        }
        (void)DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward: the frame arena is full");
        return 0;
    }
    for (u32 s = 0; s < mt.count; ++s) {
        const de__gs_material *m =
            (const de__gs_material *)de__gpu_scene_entry(v->gs, DE__GS_MATERIALS, s);
        mat[s] = m != NULL ? material_bits(m, opaque, v->hook_models) : 0u;
        model_of[s] = m != NULL && (mat[s] & MAT_CUSTOM) != 0u ? (u8)(m->model + 1u) : 0u;
        if (mat[s] != 0u)
            c.forward_materials++;
    }
    if (c.forward_materials == 0) {
        if (counts != NULL)
            *counts = c;
        return 0; /* the common case: nothing transparent anywhere */
    }

    const de__rw_instances *in = &v->world->instances;
    const de__vis_cull_view *cv = v->cull;
    const bool frustum = cv != NULL && (cv->flags & DE__VIS_CULL_FRUSTUM) != 0u;
    const u32 need_mesh = DE__GS_MESH_READY | DE__GS_MESH_MESHLETS;
    de__transparent_item *items = NULL;
    u32 n = 0, cap = 0;
    for (u32 s = 0; s < in->count; ++s) {
        if (de__view_hidden_contains(v->hidden, in->entity[s]))
            continue;
        if (in->entity[s] == 0 || (in->flags[s] & DE__RW_INST_HAS_BOUNDS) == 0)
            continue;
        u32 mesh_slot = DE__GS_NONE;
        const u32 *mats = NULL;
        if (!de__gpu_scene_instance_slots(v->gs, s, &mesh_slot, &mats) || mesh_slot == DE__GS_NONE)
            continue;
        const de__gs_mesh *mesh =
            (const de__gs_mesh *)de__gpu_scene_entry(v->gs, DE__GS_MESHES, mesh_slot);
        if (mesh == NULL || (mesh->flags & need_mesh) != need_mesh || mesh->lod_count == 0)
            continue;
        /* Reuse the visibility selector and its exact (possibly frozen) cull constants.
         * Pack the same frame/index as GPU upload, including bounds and transform scale. */
        u32 lod = 0;
        if (cv != NULL) {
            de__gs_instance instance;
            de__gpu_scene_pack_frame_instance(v->gs, v->world, s, &instance);
            lod = de__vis_select_lod(cv, &instance, mesh);
        }
        if (!mesh->lods[lod].meshlet_count)
            continue;
        u32 bits = 0;
        u8 custom = 0;
        const u32 subs = mesh->submesh_count < DE__GS_INSTANCE_MATERIALS
                             ? mesh->submesh_count
                             : DE__GS_INSTANCE_MATERIALS;
        for (u32 k = 0; k < subs; ++k)
            if (mats[k] != DE__GS_NONE && mats[k] < mt.count) {
                bits |= mat[mats[k]];
                if (custom == 0u)
                    custom = model_of[mats[k]];
            }
        if ((bits & MAT_FORWARD) == 0)
            continue;
        c.candidates++;
        if ((in->layer_mask[s] & v->layer_mask) == 0)
            continue;
        const de_aabb *b = &in->bounds[s];
        const f32 lo[3] = {b->min.x, b->min.y, b->min.z}, hi[3] = {b->max.x, b->max.y, b->max.z};
        if (frustum && !de__vis_cull_aabb(cv, lo, hi))
            continue;
        if (n == cap) {
            const u32 ncap = cap ? cap * 2u : 64u;
            de__transparent_item *grown =
                (de__transparent_item *)de_arena_push(arena, (size_t)ncap * sizeof *grown, 16);
            if (grown == NULL) {
                if (counts != NULL) {
                    c.allocation_failed = true;
                    *counts = c;
                }
                (void)DE_FAIL(DE_ERR_OUT_OF_MEMORY, "forward: the frame arena is full");
                return 0;
            }
            if (n > 0)
                memcpy(grown, items, (size_t)n * sizeof *items);
            items = grown;
            cap = ncap;
        }
        const de_vec3 centre = {0.5f * (b->min.x + b->max.x), 0.5f * (b->min.y + b->max.y),
                                0.5f * (b->min.z + b->max.z)};
        const de_vec3 vp = de_m4_mul_point(&v->view_matrix, centre);
        /* DENG-1320: a mesh's DeMeshRenderer.sort_key orders its draws (sprites keep their own
         * layer and order) and biases its depth. A fixture without the array: 0. */
        const bool sprite = (in->flags[s] & DE__RW_INST_SPRITE) != 0u;
        const i16 key = in->sort_key != NULL ? in->sort_key[s] : (i16)0;
        items[n] = (de__transparent_item){
            .depth = -vp.z,
            /* Depth testing orders opaque surfaces: the authored sprite order is moot. */
            .layer = (!opaque && (in->flags[s] & DE__RW_INST_SPRITE)) ? in->sprite[s].layer : 0,
            .order = sprite ? (opaque ? 0 : in->sprite[s].order) : key,
            .depth_key = sprite ? 0 : key,
            .instance = s,
            .entity = in->entity[s],
            .index = n,
            .flags = ((bits & (MAT_FULL_MODEL | MAT_LAYERED | MAT_FINISH | MAT_CUSTOM)) == 0u
                          ? (u32)DE__FWD_ITEM_BASE_STANDARD
                          : 0u) |
                     ((bits & (MAT_FULL_MODEL | MAT_LAYERED | MAT_FINISH | MAT_CUSTOM)) ==
                              MAT_LAYERED
                          ? (u32)DE__FWD_ITEM_LAYERED
                          : 0u) |
                     ((bits & (MAT_FULL_MODEL | MAT_FINISH | MAT_CUSTOM)) == MAT_FINISH
                          ? (u32)DE__FWD_ITEM_FINISH
                          : 0u) |
                     ((bits & MAT_COAT) != 0u ? (u32)DE__FWD_ITEM_COAT : 0u) |
                     ((bits & MAT_SHEEN) != 0u ? (u32)DE__FWD_ITEM_SHEEN : 0u) |
                     ((bits & MAT_DOUBLE_SIDED) != 0u ? (u32)DE__FWD_ITEM_DOUBLE_SIDED : 0u) |
                     ((bits & MAT_TRANSMISSIVE) != 0u ? (u32)DE__FWD_ITEM_TRANSMISSIVE : 0u),
            .custom_model = custom,
            .meshlet_first = mesh->lods[lod].meshlet_first,
            .meshlet_count = mesh->lods[lod].meshlet_count};
        n++;
    }
    c.listed = n;
    if (counts != NULL)
        *counts = c;
    *out = n > 0 ? items : NULL;
    return n;
}

u32 de__transparent_gather(const de__transparent_view *v, de_arena *arena,
                           de__transparent_item **out, de__transparent_counts *counts) {
    return gather(v, arena, out, counts, false);
}

u32 de__opaque_gather(const de__transparent_view *v, de_arena *arena, de__transparent_item **out,
                      de__transparent_counts *counts) {
    return gather(v, arena, out, counts, true);
}
