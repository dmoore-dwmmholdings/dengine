/*
 * sample_texture.h: the cooked ASTC texture of examples/ios_sample, iOS builds only (DENG-895;
 * sample_texture.c). Main thread.
 */
#ifndef IOS_SAMPLE_TEXTURE_H
#define IOS_SAMPLE_TEXTURE_H

#include <dengine/de_base.h>
#include <dengine/de_debug.h>
#include <dengine/de_game.h>

#define SAMPLE_TEXTURE "textures/ios_sample_badge"

/** Registers the game's runtime `texture` type (no importer: the texture comes from game.dpak). */
de_result sample_texture_register(de_engine *e, de_log_category log);
/** Starts loading SAMPLE_TEXTURE; call once the GPU device exists. */
void sample_texture_start(de_engine *e);
/** Once a frame: logs a failure when the load ends without the texture, or times out. */
void sample_texture_watch(de_engine *e, u64 timeout_ns);
/** Releases the load (the asset system unloads the texture). */
void sample_texture_stop(de_engine *e);

#endif
