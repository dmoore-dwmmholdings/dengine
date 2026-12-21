/*
 * sleep2d.c: sleep timers, putting islands to sleep, the body callbacks and the wake API of the
 * 2D world (DENG-254; the 2D port of physics/sleep.c, DENG-218; see islands2d.c). The code is
 * shared with the 3D world in physics/sleep_impl.inl (DENG-1397).
 */
#include "physics/2d/solver2d_internal.h"

#include <dengine/de_debug.h>
#include <dengine/de_task.h>

#define SL_DIM              2
#define SL_WORLD            de_physics2d_world
#define SL_BODIES           de__body2d_pool
#define SL_ISLANDS          de__islands2d
#define SL_ISLAND           de__island2d
#define SL_STATS_T          de__islands2d_stats
#define SL_SOLVER           de__solver2d
#define SL_SOLVER_BODY      de__solver_body2d
#define SL_BODY_DYNAMIC     DE__SOLVER2D_BODY_DYNAMIC
#define SL_NO_SLEEP         DE__ISLAND2D_NO_SLEEP
#define SL_KEEP_AWAKE       DE__ISLAND2D_KEEP_AWAKE
#define SL_SLEPT            DE__ISLAND2D_SLEPT
#define SL_NONE             DE__ISLAND2D_NONE
#define SL_HELP             "2D physics: "
#define SL_LINEAR_CVAR      DE__SLEEP2D_LINEAR_CVAR
#define SL_ANGULAR_CVAR     DE__SLEEP2D_ANGULAR_CVAR
#define SL_TIME_CVAR        DE__SLEEP2D_TIME_CVAR
#define SL_DEFAULT_LINEAR   DE__SLEEP2D_DEFAULT_LINEAR
#define SL_DEFAULT_ANGULAR  DE__SLEEP2D_DEFAULT_ANGULAR
#define SL_DEFAULT_TIME     DE__SLEEP2D_DEFAULT_TIME
#define SL_FOR_BODIES       de__solver2d_for_bodies
#define SL_SOLVER_GET       de__solver2d_get
#define SL_BODY_ALIVE       de__body2d_alive
#define SL_BODY_RESOLVE     de__body2d_resolve
#define SL_REQUEST_WAKE     de__islands2d_request_wake
#define SL_READ_SETTINGS    de__sleep2d_read_settings
#define SL_FINALIZE         de__islands2d_finalize
#define SL_BODY_ADDED       de__islands2d_body_added
#define SL_BODY_REMOVED     de__islands2d_body_removed
#define SL_ISLANDS_GET      de__islands2d_get
#define SL_WAKE_BODY        de__islands2d_wake_body
#define SL_BODY_SLEEPING    de__islands2d_body_sleeping
#define SL_STATS_GET        de__islands2d_stats_get
#define SL_BODY_WAKE        de_body2d_wake
#define SL_BODY_IS_SLEEPING de_body2d_is_sleeping
#include "physics/sleep_impl.inl"
