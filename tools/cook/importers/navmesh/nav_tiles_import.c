/*
 * nav_tiles_import.c: a scene's baked nav tiles to `navmesh` sub-assets (DENG-876). See
 * nav_tiles_import.h; the file format is docs/formats/nav_tiles.md.
 */
#include "cook/importers/navmesh/nav_tiles_import.h"

#include "cook/lib/de_cooker.h"
#include "gameplay/nav/nav_build.h"

#include <dengine/de_asset.h>
#include <dengine/de_base.h>
#include <dengine/de_gameplay.h>
#include <dengine/de_platform.h>

#include <stdio.h>
#include <string.h>

/* The legacy project-level file (DENG-864): `nav.tiles` beside the project's `nav.toml`, which
 * sits beside the root manifest, the asset root of the default layout. */
#define LEGACY_TILES_NAME "nav.tiles"

/* `../` once per directory of `source_rel`, then the legacy file name: the asset root's
 * nav.tiles, relative to the scene's directory. */
static bool legacy_rel_path(const char *source_rel, char *out, size_t cap) {
    size_t n = 0;
    out[0] = '\0';
    for (const char *p = source_rel; *p != '\0'; ++p) {
        if (*p != '/')
            continue;
        if (n + 3u >= cap)
            return false;
        memcpy(out + n, "../", 3u);
        n += 3u;
    }
    const int w = snprintf(out + n, cap - n, "%s", LEGACY_TILES_NAME);
    return w > 0 && (size_t)w < cap - n;
}

/* Reads `rel` (relative to the scene's directory). DE_OK with the bytes, DE_ERR_NOT_FOUND
 * (quiet) when the file does not exist, or the import's failure. */
static de_result read_tiles(de_asset_import_ctx *ctx, const char *rel, const void **data,
                            u64 *size) {
    const de_result r = de_asset_import_read_file(ctx, rel, data, size);
    if (r == DE_ERR_NOT_FOUND) {
        de_error_clear(); /* a missing tiles file is the normal case */
        return r;
    }
    if (r != DE_OK)
        return de_asset_import_fail(ctx, r, "nav tiles \"%s\": cannot read the file", rel);
    return DE_OK;
}

de_result de__nav_tiles_import_scene(de_asset_import_ctx *ctx) {
    if (!de_asset_import_setting_bool(ctx, "nav_tiles", true))
        return DE_OK;
    const char *source = de_asset_import_source_path(ctx);

    /* The scene's own file, beside it: only the last path segment is passed, relative to the
     * scene's directory. */
    char own[DE_FS_PATH_MAX];
    if (!de_nav_scene_tiles_path(source, own, sizeof own))
        return de_asset_import_fail(ctx, DE_ERR_INVALID_ARGUMENT,
                                    "nav tiles: the tiles path of \"%s\" is too long", source);
    const char *slash = strrchr(own, '/');
    const char *own_rel = slash != NULL ? slash + 1 : own;

    const void *data = NULL;
    u64 size = 0;
    const char *used = own_rel;
    de_result r = read_tiles(ctx, own_rel, &data, &size);
    if (r == DE_ERR_NOT_FOUND) {
        char legacy[DE_FS_PATH_MAX];
        if (!legacy_rel_path(source, legacy, sizeof legacy))
            return de_asset_import_fail(ctx, DE_ERR_INVALID_ARGUMENT,
                                        "nav tiles: the legacy path of \"%s\" is too long",
                                        source);
        used = LEGACY_TILES_NAME;
        r = read_tiles(ctx, legacy, &data, &size);
        if (r == DE_ERR_NOT_FOUND)
            return DE_OK; /* no baked tiles: nothing to ship */
    }
    if (r != DE_OK)
        return r;

    u32 count = 0;
    const char *why = NULL;
    if (!de__nav_tiles_read((const u8 *)data, size, &count, &why))
        return de_asset_import_fail(ctx, DE_ERR_PARSE, "%s (%s, the nav tiles of \"%s\")",
                                    why != NULL ? why : "nav.tiles: malformed", used, source);

    const char *scene_id = de_cooker_import_id_str(ctx);
    for (u32 i = 0; i < count; ++i) {
        de__nav_tiles_agent ag;
        if (!de__nav_tiles_agent_at((const u8 *)data, size, i, &ag))
            return de_asset_import_fail(ctx, DE_ERR_PARSE, "%s: agent block %u is unreadable",
                                        used, (unsigned)i);
        if (ag.dnav_size == 0 || ag.dnav == NULL)
            continue; /* no tile of this agent has Detour data */
        char name[DE__NAV_TILES_NAME + sizeof DE_NAV_TILES_SUBASSET_PREFIX];
        (void)snprintf(name, sizeof name, "%s%s", DE_NAV_TILES_SUBASSET_PREFIX, ag.name);
        char full[DE_FS_PATH_MAX];
        const int w = snprintf(full, sizeof full, "%s#%s", scene_id, name);
        if (w < 0 || (size_t)w >= sizeof full || de_asset_id_from(full).hash == 0) {
            de_error_clear();
            return de_asset_import_fail(ctx, DE_ERR_INVALID_ARGUMENT,
                                        "%s: agent type \"%s\" does not make a valid asset ID "
                                        "\"%s#%s\"",
                                        used, ag.name, scene_id, name);
        }
        r = de_asset_import_add_subasset(ctx, name, "navmesh", ag.dnav, ag.dnav_size);
        if (r != DE_OK)
            return de_asset_import_fail(ctx, r, "%s: adding the navmesh of agent type \"%s\"",
                                        used, ag.name);
    }
    return DE_OK;
}
