/*
 * runtime_texture.c: runtime textures made from CPU pixels (DENG-1004; the API is in de_render.h).
 *
 * The uploader owns a fixed table of entries (DE_TEXTURE_PIXELS_MAX_COUNT, made at the first
 * create). A handle is (generation << 12) | index, below 2^20, so it never equals an asset
 * texture handle (de_render_texture_get sends these here). Each entry keeps:
 *   - a CPU SHADOW of the pixels in the copy layout (rows padded to 256 bytes), so an update of a
 *     sub-rectangle edits the shadow and the whole of mip 0 is copied from it. With the `mips`
 *     flag (DENG-1116) the shadow also holds the lower levels, each after the one above it with
 *     its own 256-byte row pitch, rebuilt from mip 0 (box filter) on every create and update;
 *   - a PUBLISHED record (de_render_texture, what lookups return) and a PENDING record (a new GPU
 *     texture whose copy is queued or in flight).
 * Each create or update makes a new pending record: a new GPU texture and one upload through the
 * uploader's ring (copy queue, release and acquire barriers, as texture assets). The flush polls
 * it; once the GPU has the data the pending record is published and the earlier published record
 * goes on the retire list (the frame fence, DENG-422), so the GPU never reads a texture that is
 * being written, and frames in flight keep the texture they named. A pending record that a newer
 * update replaces is retired the same way. `lock` guards the published pointers (lookups can come
 * from the render thread); everything else is main thread.
 */

#include "render/loaders/loaders_internal.h"
#include "render/loaders/runtime_texture_mips.h"

#include "render/formats/de_cooked_texture.h"
#include "render/renderer_internal.h"

#include <dengine/de_base.h>
#include <dengine/de_gpu.h>
#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <dengine/de_render.h>

#include <stdio.h>
#include <string.h>

#define RT_INDEX_BITS 12u
#define RT_INDEX_MASK ((1u << RT_INDEX_BITS) - 1u)
#define RT_GEN_MAX 255u /* 8 bits: handles stay below 2^20 */
#define RT_PITCH_ALIGN 256u
#define RT_NAME_MAX 48u

DE_STATIC_ASSERT(DE_TEXTURE_PIXELS_MAX_COUNT == (1u << RT_INDEX_BITS),
                 "runtime texture index bits");

typedef struct rt_entry {
    u32 gen;  /**< 1..RT_GEN_MAX; the handle's generation */
    bool live;
    bool pixel_art;
    u32 mip_count; /**< 1, or the full chain of the opt-in `mips` flag */
    u32 format; /**< de_gpu_format */
    u32 width, height;
    u32 texel;  /**< bytes per texel */
    u32 pitch;  /**< shadow row pitch of mip 0: width * texel rounded up to 256 */
    u8 *shadow; /**< mip 0 (pitch * height bytes), then the lower levels */
    size_t shadow_size;
    de_render_texture *published; /**< under the table lock */
    de_render_texture *pending;
    u32 next_free;
    char name[RT_NAME_MAX];
} rt_entry;

typedef struct de__runtime_textures {
    de_mutex lock;
    rt_entry *entries; /**< DE_TEXTURE_PIXELS_MAX_COUNT */
    u32 free_head;     /**< index + 1 of the first free entry; 0 = none */
    u32 live;
    u32 pending; /**< entries with a pending record */
} de__runtime_textures;

static u32 texel_bytes(de_gpu_format f) {
    switch (f) {
    case DE_FMT_R8_UNORM:
        return 1u;
    case DE_FMT_RG8_UNORM:
        return 2u;
    case DE_FMT_RGBA8_UNORM:
    case DE_FMT_RGBA8_SRGB:
        return 4u;
    default:
        return 0u;
    }
}

/* Row pitch and byte offset in the shadow of level `level` (0 = mip 0, offset 0). */
static void level_layout(const rt_entry *e, u32 level, u32 *pitch, u64 *offset, u32 *lw, u32 *lh) {
    u64 off = 0;
    u32 w = e->width, h = e->height;
    u32 p = e->pitch;
    for (u32 l = 0; l < level; ++l) {
        off += (u64)p * h;
        de__mip_level_size(e->width, e->height, l + 1u, &w, &h);
        p = (u32)((((u64)w * e->texel) + RT_PITCH_ALIGN - 1u) & ~(u64)(RT_PITCH_ALIGN - 1u));
    }
    if (level != 0u)
        de__mip_level_size(e->width, e->height, level, &w, &h);
    if (pitch != NULL)
        *pitch = p;
    if (offset != NULL)
        *offset = off;
    if (lw != NULL)
        *lw = w;
    if (lh != NULL)
        *lh = h;
}

/* Total shadow bytes for a texture of `w` x `h` with `mips` levels. */
static u64 shadow_bytes(u32 w, u32 h, u32 texel, u32 mips) {
    rt_entry probe = {.width = w, .height = h, .texel = texel};
    probe.pitch = (u32)((((u64)w * texel) + RT_PITCH_ALIGN - 1u) & ~(u64)(RT_PITCH_ALIGN - 1u));
    u64 off, last;
    u32 p, lh;
    level_layout(&probe, mips - 1u, &p, &off, NULL, &lh);
    last = (u64)p * lh;
    return off + last;
}

/* Rebuilds levels 1.. of the shadow from level above it (box filter). */
static void shadow_build_mips(rt_entry *e) {
    for (u32 l = 1u; l < e->mip_count; ++l) {
        u32 sp, dp, sw, sh, dw, dh;
        u64 so, dof;
        level_layout(e, l - 1u, &sp, &so, &sw, &sh);
        level_layout(e, l, &dp, &dof, &dw, &dh);
        de__mip_downsample(e->texel, e->format == (u32)DE_FMT_RGBA8_SRGB, e->shadow + so, sw, sh,
                           sp, e->shadow + dof, dw, dh, dp);
    }
}

static de_render_uploader *uploader_of(de_renderer *r) {
    return de__renderer_uploader(r);
}

static de__runtime_textures *table_get(de_render_uploader *u, bool create) {
    if (u == NULL)
        return NULL;
    if (u->runtime_textures != NULL || !create)
        return u->runtime_textures;
    de__runtime_textures *t = (de__runtime_textures *)DE_ALLOC(
        u->alloc, sizeof *t, DE_ALIGNOF(de__runtime_textures), DE_MEM_RENDER);
    if (t == NULL)
        return NULL;
    memset(t, 0, sizeof *t);
    const size_t bytes = sizeof(rt_entry) * DE_TEXTURE_PIXELS_MAX_COUNT;
    t->entries = (rt_entry *)DE_ALLOC(u->alloc, bytes, DE_ALIGNOF(rt_entry), DE_MEM_RENDER);
    if (t->entries == NULL) {
        DE_FREE(u->alloc, t, sizeof *t);
        return NULL;
    }
    memset(t->entries, 0, bytes);
    for (u32 i = 0; i < DE_TEXTURE_PIXELS_MAX_COUNT; ++i) {
        t->entries[i].gen = 1u;
        t->entries[i].next_free = i + 2u < DE_TEXTURE_PIXELS_MAX_COUNT + 1u ? i + 2u : 0u;
    }
    t->free_head = 1u;
    de_mutex_init(&t->lock);
    u->runtime_textures = t;
    return t;
}

/* The live entry of handle `id`, or NULL. */
static rt_entry *entry_of(de__runtime_textures *t, u32 id) {
    if (t == NULL || !de__runtime_texture_is(id))
        return NULL;
    rt_entry *e = &t->entries[id & RT_INDEX_MASK];
    return e->live && e->gen == (id >> RT_INDEX_BITS) ? e : NULL;
}

/* ---- Records ------------------------------------------------------------------------------- */

static void record_free(de_render_uploader *u, de_render_texture *rec) {
    if (rec == NULL)
        return;
    de__upload_release(u, rec->upload_); /* first: no copy into a dead texture */
    rec->upload_ = NULL;
    if (DE_HANDLE_VALID(rec->texture))
        de_gpu_texture_destroy(u->dev, rec->texture);
    DE_FREE(u->alloc, rec, rec->block_size_);
}

static void record_retired(de_render_uploader *u, void *object) {
    record_free(u, (de_render_texture *)object);
}

/* Off the lookups now; the GPU texture after the frames that may use it (DENG-422). */
static void record_retire(de_render_uploader *u, de_render_texture *rec) {
    if (rec == NULL)
        return;
    de__upload_release(u, rec->upload_);
    rec->upload_ = NULL;
    de__uploader_retire(u, &rec->retire_, rec, record_retired);
}

/* A new GPU texture holding the entry's shadow, its copy queued. */
static de_result record_make(de_render_uploader *u, const rt_entry *e, de_render_texture **out) {
    *out = NULL;
    de_render_texture *rec = (de_render_texture *)DE_ALLOC(
        u->alloc, sizeof *rec, DE_ALIGNOF(de_render_texture), DE_MEM_RENDER);
    if (rec == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "runtime texture: no memory for the record");
    memset(rec, 0, sizeof *rec);
    rec->block_size_ = sizeof *rec;
    rec->dim = (u32)DE_TEX_2D;
    rec->format = e->format;
    rec->width = e->width;
    rec->height = e->height;
    rec->layers = 1u;
    rec->mip_count = e->mip_count;
    rec->flags = (e->format == (u32)DE_FMT_RGBA8_SRGB ? (u32)DE_COOKED_TEXTURE_SRGB : 0u) |
                 (e->pixel_art ? (u32)DE_COOKED_TEXTURE_PIXEL_ART : 0u) |
                 (e->format == (u32)DE_FMT_RGBA8_SRGB || e->format == (u32)DE_FMT_RGBA8_UNORM
                      ? (u32)DE_COOKED_TEXTURE_HAS_ALPHA
                      : 0u);
    rec->usage = e->format == (u32)DE_FMT_RGBA8_SRGB ? (u32)DE_COOKED_TEXTURE_USAGE_COLOR
                                                      : (u32)DE_COOKED_TEXTURE_USAGE_MASK;
    for (u32 l = 0; l < e->mip_count; ++l) {
        u32 lw, lh;
        de__mip_level_size(e->width, e->height, l, &lw, &lh);
        rec->gpu_bytes += (u64)lw * e->texel * lh;
    }

    const de_gpu_texture_desc td = {.dim = DE_TEX_2D,
                                    .format = (de_gpu_format)e->format,
                                    .width = e->width,
                                    .height = e->height,
                                    .depth_or_layers = 1u,
                                    .mip_count = e->mip_count,
                                    .usage =
                                        DE_USAGE_SAMPLED | DE_USAGE_COPY_DST | DE_USAGE_COPY_SRC,
                                    .name = e->name};
    rec->texture = de_gpu_texture_create(u->dev, &td);
    if (!DE_HANDLE_VALID(rec->texture)) {
        const de_result r = de__loader_rhi_error();
        char msg[DE_ERROR_MESSAGE_MAX];
        snprintf(msg, sizeof msg, "%s", de__loader_rhi_message());
        record_free(u, rec);
        return DE_FAIL(r, "runtime texture: cannot create the GPU texture: %s", msg);
    }
    rec->bindless = de_gpu_texture_bindless(u->dev, rec->texture, 0, false);

    de__upload *up = de__upload_new(u, e->mip_count);
    if (up == NULL) {
        record_free(u, rec);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "runtime texture: no memory for the upload");
    }
    rec->upload_ = up;
    up->targets[0].texture = rec->texture;
    up->target_count = 1u;
    for (u32 l = 0; l < e->mip_count; ++l) {
        u32 lp, lh;
        u64 lo;
        level_layout(e, l, &lp, &lo, NULL, &lh);
        up->pieces[l].blob_off = lo;
        up->pieces[l].size = (u64)lp * lh;
        up->pieces[l].row_pitch = lp;
        up->pieces[l].mip = l;
        up->pieces[l].layer = 0u;
        up->pieces[l].target = 0u;
    }
    de_result r = de__upload_layout(u, up);
    if (r == DE_OK)
        r = de__upload_submit(u, up, e->shadow);
    if (r != DE_OK) {
        char msg[DE_ERROR_MESSAGE_MAX];
        snprintf(msg, sizeof msg, "%s", de__loader_rhi_message());
        record_free(u, rec);
        return DE_FAIL(r, "runtime texture: cannot queue the upload: %s", msg);
    }
    *out = rec;
    return DE_OK;
}

/* Publishes the entry's pending record when its copy is complete; drops it when it failed. */
static void entry_poll(de_render_uploader *u, de__runtime_textures *t, rt_entry *e) {
    if (e->pending == NULL)
        return;
    const de_result r = de__upload_poll(u, e->pending->upload_);
    if (r == DE_ERR_BUSY)
        return;
    de_render_texture *old = NULL;
    if (r == DE_OK) {
        de_mutex_lock(&t->lock);
        old = e->published;
        e->published = e->pending;
        de_mutex_unlock(&t->lock);
    } else {
        DE_WARN(u->log, "runtime texture '%s': the upload failed (%s); keeping the earlier pixels",
                e->name, de_result_str(r));
        old = e->pending;
    }
    e->pending = NULL;
    t->pending--;
    record_retire(u, old);
    de__uploader_materials_changed(u); /* DENG-302: blocks naming it repack */
}

/* Queues a copy of the entry's shadow into a new texture; replaces an earlier pending one. */
static de_result entry_upload(de_render_uploader *u, de__runtime_textures *t, rt_entry *e) {
    de_render_texture *rec = NULL;
    const de_result r = record_make(u, e, &rec);
    if (r != DE_OK)
        return r;
    if (e->pending != NULL)
        record_retire(u, e->pending); /* superseded: its pixels are in the new one too */
    else
        t->pending++;
    e->pending = rec;
    return DE_OK;
}

static de_result pixels_check(const de_texture_pixels *p, u32 texel, const char *fn) {
    if (p == NULL || p->data == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: NULL pixels", fn);
    if (p->width == 0u || p->height == 0u)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: empty size %ux%u", fn, p->width, p->height);
    if (p->width > DE_TEXTURE_PIXELS_MAX_SIZE || p->height > DE_TEXTURE_PIXELS_MAX_SIZE)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: size %ux%u is larger than %u", fn, p->width,
                       p->height, DE_TEXTURE_PIXELS_MAX_SIZE);
    if (p->row_pitch != 0u && (u64)p->row_pitch < (u64)p->width * texel)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: row_pitch %u is shorter than a row (%llu)",
                       fn, p->row_pitch, (unsigned long long)((u64)p->width * texel));
    return DE_OK;
}

/* Copies `p` into the shadow at (x, y) (checked by the caller). */
static void shadow_write(rt_entry *e, u32 x, u32 y, const de_texture_pixels *p) {
    const size_t row = (size_t)p->width * e->texel;
    const size_t src_pitch = p->row_pitch != 0u ? p->row_pitch : row;
    const u8 *src = (const u8 *)p->data;
    for (u32 j = 0; j < p->height; ++j)
        memcpy(e->shadow + (size_t)(y + j) * e->pitch + (size_t)x * e->texel,
               src + (size_t)j * src_pitch, row);
}

static void entry_release(de_render_uploader *u, de__runtime_textures *t, rt_entry *e) {
    if (e->shadow != NULL)
        DE_FREE(u->alloc, e->shadow, e->shadow_size);
    e->shadow = NULL;
    e->shadow_size = 0;
    e->live = false;
    e->gen = e->gen >= RT_GEN_MAX ? 1u : e->gen + 1u;
    e->next_free = t->free_head;
    t->free_head = (u32)(e - t->entries) + 1u;
    t->live--;
}

/* ---- Public API (de_render.h) ------------------------------------------------------------- */

de_result de_texture_create_from_pixels(de_renderer *r, const de_texture_pixels_desc *desc,
                                        const de_texture_pixels *pixels, de_texture *out) {
    static const char fn[] = "de_texture_create_from_pixels";
    if (out != NULL)
        *out = (de_texture){0};
    if (r == NULL || desc == NULL || out == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: NULL argument", fn);
    const de_gpu_format format = desc->format == DE_FMT_UNKNOWN ? DE_FMT_RGBA8_SRGB : desc->format;
    const u32 texel = texel_bytes(format);
    if (texel == 0u)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "%s: format %d is not RGBA8_SRGB, RGBA8_UNORM, RG8_UNORM or R8_UNORM", fn,
                       (int)desc->format);
    de_result res = pixels_check(pixels, texel, fn);
    if (res != DE_OK)
        return res;
    de_render_uploader *u = uploader_of(r);
    if (u == NULL || u->broken)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "%s: the renderer has no asset system", fn);
    /* Sizes: at most 16384 * 4 bytes a row rounds to 65536, times 16384 rows: fits in u64. */
    const u64 pitch64 =
        ((u64)pixels->width * texel + RT_PITCH_ALIGN - 1u) & ~(u64)(RT_PITCH_ALIGN - 1u);
    const u64 base_bytes = pitch64 * pixels->height; /* mip 0: the largest single copy */
    const u32 mips = desc->mips ? de__mip_count(pixels->width, pixels->height) : 1u;
    const u64 bytes = shadow_bytes(pixels->width, pixels->height, texel, mips);
    if (base_bytes > u->ring_size || bytes > (u64)SIZE_MAX)
        return DE_FAIL(DE_ERR_UNSUPPORTED,
                       "%s: %ux%u needs %llu staging bytes; the upload ring has %llu "
                       "(asset ring size)",
                       fn, pixels->width, pixels->height, (unsigned long long)bytes,
                       (unsigned long long)u->ring_size);
    de__runtime_textures *t = table_get(u, true);
    if (t == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "%s: no memory for the runtime texture table", fn);
    if (t->free_head == 0u)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "%s: %u runtime textures are live", fn,
                       DE_TEXTURE_PIXELS_MAX_COUNT);
    const u32 index = t->free_head - 1u;
    rt_entry *e = &t->entries[index];
    u8 *shadow = (u8 *)DE_ALLOC(u->alloc, (size_t)bytes, 16u, DE_MEM_RENDER);
    if (shadow == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "%s: no memory for %llu bytes of pixels", fn,
                       (unsigned long long)bytes);
    memset(shadow, 0, (size_t)bytes);
    t->free_head = e->next_free;
    t->live++;
    e->live = true;
    e->pixel_art = desc->pixel_art;
    e->format = (u32)format;
    e->mip_count = mips;
    e->width = pixels->width;
    e->height = pixels->height;
    e->texel = texel;
    e->pitch = (u32)pitch64;
    e->shadow = shadow;
    e->shadow_size = (size_t)bytes;
    e->published = NULL;
    e->pending = NULL;
    if (desc->name != NULL && desc->name[0] != '\0')
        snprintf(e->name, sizeof e->name, "%s", desc->name);
    else
        snprintf(e->name, sizeof e->name, "runtime texture %u", index);
    shadow_write(e, 0u, 0u, pixels);
    shadow_build_mips(e);
    res = entry_upload(u, t, e);
    if (res != DE_OK) {
        entry_release(u, t, e);
        return res;
    }
    *out = (de_texture){(e->gen << RT_INDEX_BITS) | index};
    return DE_OK;
}

de_result de_texture_update_pixels(de_renderer *r, de_texture tex, u32 x, u32 y,
                                   const de_texture_pixels *pixels) {
    static const char fn[] = "de_texture_update_pixels";
    de_render_uploader *u = uploader_of(r);
    de__runtime_textures *t = table_get(u, false);
    rt_entry *e = entry_of(t, tex.id);
    if (e == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: %#x is not a live runtime texture", fn,
                       tex.id);
    de_result res = pixels_check(pixels, e->texel, fn);
    if (res != DE_OK)
        return res;
    if ((u64)x + pixels->width > e->width || (u64)y + pixels->height > e->height)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "%s: rectangle %ux%u at (%u, %u) is outside the %ux%u texture", fn,
                       pixels->width, pixels->height, x, y, e->width, e->height);
    /* The shadow keeps the earlier texels when the upload cannot be queued: restore them. */
    const size_t row = (size_t)pixels->width * e->texel;
    const size_t keep_size = row * pixels->height;
    u8 *keep = (u8 *)DE_ALLOC(u->alloc, keep_size, 16u, DE_MEM_SCRATCH);
    if (keep == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "%s: no memory", fn);
    for (u32 j = 0; j < pixels->height; ++j)
        memcpy(keep + (size_t)j * row,
               e->shadow + (size_t)(y + j) * e->pitch + (size_t)x * e->texel, row);
    shadow_write(e, x, y, pixels);
    shadow_build_mips(e);
    res = entry_upload(u, t, e);
    if (res != DE_OK) {
        shadow_write(e, x, y,
                     &(de_texture_pixels){
                         .data = keep, .width = pixels->width, .height = pixels->height});
        shadow_build_mips(e);
    }
    DE_FREE(u->alloc, keep, keep_size);
    return res;
}

void de_texture_destroy(de_renderer *r, de_texture tex) {
    de_render_uploader *u = uploader_of(r);
    de__runtime_textures *t = table_get(u, false);
    rt_entry *e = entry_of(t, tex.id);
    if (e == NULL)
        return;
    de_mutex_lock(&t->lock);
    de_render_texture *pub = e->published;
    e->published = NULL;
    de_mutex_unlock(&t->lock);
    if (e->pending != NULL) {
        record_retire(u, e->pending);
        e->pending = NULL;
        t->pending--;
    }
    record_retire(u, pub);
    de__uploader_materials_changed(u); /* blocks naming it lose its index */
    entry_release(u, t, e);
}

bool de_texture_pixels_pending(de_renderer *r, de_texture tex) {
    de_render_uploader *u = uploader_of(r);
    de__runtime_textures *t = table_get(u, false);
    rt_entry *e = entry_of(t, tex.id);
    if (e == NULL)
        return false;
    entry_poll(u, t, e);
    return e->pending != NULL;
}

/* ---- Uploader side (upload_ring.h) --------------------------------------------------------- */

const de_render_texture *de__runtime_texture_get(de_render_uploader *u, u32 id) {
    de__runtime_textures *t = table_get(u, false);
    if (t == NULL || !de__runtime_texture_is(id))
        return NULL;
    de_mutex_lock(&t->lock);
    const rt_entry *e = &t->entries[id & RT_INDEX_MASK];
    const de_render_texture *rec =
        e->live && e->gen == (id >> RT_INDEX_BITS) ? e->published : NULL;
    de_mutex_unlock(&t->lock);
    return rec;
}

const u8 *de__runtime_texture_shadow(de_render_uploader *u, u32 id, u32 *pitch) {
    const rt_entry *e = entry_of(table_get(u, false), id);
    if (pitch != NULL)
        *pitch = e != NULL ? e->pitch : 0u;
    return e != NULL ? e->shadow : NULL;
}

void de__runtime_textures_poll(de_render_uploader *u) {
    de__runtime_textures *t = table_get(u, false);
    if (t == NULL || t->pending == 0u)
        return;
    for (u32 i = 0; i < DE_TEXTURE_PIXELS_MAX_COUNT && t->pending != 0u; ++i)
        if (t->entries[i].live)
            entry_poll(u, t, &t->entries[i]);
}

void de__runtime_textures_free_all(de_render_uploader *u) {
    de__runtime_textures *t = table_get(u, false);
    if (t == NULL)
        return;
    for (u32 i = 0; i < DE_TEXTURE_PIXELS_MAX_COUNT; ++i) {
        rt_entry *e = &t->entries[i];
        if (!e->live)
            continue;
        record_free(u, e->pending);
        record_free(u, e->published);
        if (e->shadow != NULL)
            DE_FREE(u->alloc, e->shadow, e->shadow_size);
    }
    de_mutex_destroy(&t->lock);
    DE_FREE(u->alloc, t->entries, sizeof(rt_entry) * DE_TEXTURE_PIXELS_MAX_COUNT);
    DE_FREE(u->alloc, t, sizeof *t);
    u->runtime_textures = NULL;
}
