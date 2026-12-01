/* Editor-facing names for implemented per-view renderer diagnostics (DENG-743).
 * Pure mapping: discovery and every view request use the same exact string spans. */
#ifndef DE_HOST_EDITOR_VIEW_MODES_H
#define DE_HOST_EDITOR_VIEW_MODES_H

#include <dengine/de_render.h>

#include <stddef.h>
#include <string.h>

/* Order follows the existing public enum, including DENG-697's appended geometry modes.
 * Scene meshletIds matches the established toolbar ID; asset previews use their own meshlets
 * option. A new renderer enum must get an explicit service name before this table can drift. */
static const char *const de__ed_view_render_names[] = {
    "lit",      "unlit",         "baseColor", "normals",   "roughness",  "metallic", "ao",
    "emissive", "motionVectors", "depth",     "wireframe", "meshletIds", "uv0",      "uv1",
    "lightComplexity", "shadowCascades", /* DENG-1211: DIDE-126 Lighting panel views */
};
_Static_assert(sizeof de__ed_view_render_names / sizeof de__ed_view_render_names[0] ==
                   DE_VIEW_RENDER_MODE_COUNT,
               "editor render-mode names must cover the implemented renderer enum");

static inline bool de__ed_view_render_mode_parse(const char *name, size_t len,
                                                 de_view_render_mode *out) {
    if (out == NULL)
        return false;
    if (len == 0) {
        *out = DE_VIEW_RENDER_LIT;
        return true;
    }
    if (name == NULL)
        return false;
    for (u32 i = 0; i < DE_VIEW_RENDER_MODE_COUNT; ++i) {
        const char *candidate = de__ed_view_render_names[i];
        if (strlen(candidate) == len && memcmp(name, candidate, len) == 0) {
            *out = (de_view_render_mode)i;
            return true;
        }
    }
    return false;
}

/* Game views share the runtime output: only Scene views may select diagnostics.
 * Validate before assigning so a rejected override never replaces the caller's mode. */
static inline bool de__ed_view_render_mode_request(const char *name, size_t len, bool game,
                                                   de_view_render_mode *out) {
    de_view_render_mode mode;
    if (out == NULL || !de__ed_view_render_mode_parse(name, len, &mode) ||
        (game && mode != DE_VIEW_RENDER_LIT))
        return false;
    *out = mode;
    return true;
}

/* DENG-1212 (views.pathTracedReference): `pathTraced` is not a renderer display mode. The view
 * renders lit with its own settings enabling the progressive path tracer, so it is not in the
 * table above (reflect.debugOutputs) and the capability, not the table, offers it. */
#define DE__ED_VIEW_PATH_TRACED "pathTraced"
/* The accumulation target the editor gives a path-traced view, in samples per pixel. */
#define DE__ED_VIEW_PATH_TARGET 256u

static inline bool de__ed_view_render_mode_is_path_traced(const char *name, size_t len) {
    return name != NULL && len == sizeof DE__ED_VIEW_PATH_TRACED - 1u &&
           memcmp(name, DE__ED_VIEW_PATH_TRACED, len) == 0;
}

/* de__ed_view_render_mode_request plus pathTraced: only for a Scene view, and only when the
 * engine offers it (`path_traced`); then *out is lit and *pt true. Outputs untouched on false. */
static inline bool de__ed_view_render_mode_request_pt(const char *name, size_t len, bool game,
                                                      bool path_traced, de_view_render_mode *out,
                                                      bool *pt) {
    if (out == NULL || pt == NULL)
        return false;
    if (de__ed_view_render_mode_is_path_traced(name, len)) {
        if (game || !path_traced)
            return false;
        *out = DE_VIEW_RENDER_LIT;
        *pt = true;
        return true;
    }
    if (!de__ed_view_render_mode_request(name, len, game, out))
        return false;
    *pt = false;
    return true;
}

#endif /* DE_HOST_EDITOR_VIEW_MODES_H */
