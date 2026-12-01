/*
 * runtime_texture_id.h: tells a runtime texture handle (DENG-1004) from an asset texture handle.
 * Internal to de_render, and small so that a module above it (de_ui, DENG-1139) can include it
 * as "render/loaders/runtime_texture_id.h" without the uploader internals.
 */
#ifndef DE_RENDER_RUNTIME_TEXTURE_ID_H
#define DE_RENDER_RUNTIME_TEXTURE_ID_H
#include <dengine/de_base.h>

/** True when `id` is a runtime texture handle (it may be stale). Runtime handles are below 2^20;
 * asset texture handles have a generation in the high 12 bits, so they never are. */
static inline bool de__runtime_texture_is(u32 id) {
    return id != 0u && (id >> 20) == 0u;
}

#endif
