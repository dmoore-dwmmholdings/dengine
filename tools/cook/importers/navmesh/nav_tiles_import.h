/*
 * nav_tiles_import.h: the cooker step that turns a scene's baked navmesh tiles into `navmesh`
 * assets (DENG-876; docs/formats/nav_tiles.md, "Cooked navmesh assets").
 *
 * The scene importer (tools/cook/importers/scene/) calls it for every `scene` asset. It reads the
 * scene's tiles file `<scene>.nav.tiles` beside the source (de_nav_scene_tiles_path:
 * `levels/a.scene` -> `levels/a.nav.tiles`). When the scene has no file of its own it reads the
 * project's legacy `nav.tiles` at the asset root (DENG-864, the fallback). Each agent block that
 * has Detour data becomes a sub-asset `<scene id>#nav/<agent name>` of type `navmesh`: its DNAV
 * container, unchanged. Tile records and fingerprints are editor data and are not shipped.
 *
 * - No file: nothing is added. Both paths are read through de_asset_import_read_file, so a file
 *   that appears later invalidates the cooked scene.
 * - A malformed file, or an agent name that is not valid in an asset ID, fails the scene's cook.
 * - The asset setting `nav_tiles = false` turns the step off for one scene (or for every scene
 *   with `[defaults.scene]`).
 * - The scene does not depend on its navmesh sub-assets: a game loads the one it needs with
 *   de_asset_navmesh after the scene, so a game without nav loads its scenes as before.
 */
#ifndef DE_COOK_IMPORTERS_NAV_TILES_IMPORT_H
#define DE_COOK_IMPORTERS_NAV_TILES_IMPORT_H

#include <dengine/de_asset.h>
#include <dengine/de_base.h>

DE_EXTERN_C_BEGIN

/** The prefix of the sub-asset names: `<scene id>#nav/<agent name>`. */
#define DE_NAV_TILES_SUBASSET_PREFIX "nav/"

/** Adds the `navmesh` sub-assets of the scene `ctx` imports (see above). DE_OK when there is no
 *  tiles file; otherwise the import's failure (de_asset_import_fail). */
de_result de__nav_tiles_import_scene(de_asset_import_ctx *ctx);

DE_EXTERN_C_END

#endif /* DE_COOK_IMPORTERS_NAV_TILES_IMPORT_H */
