/*
 * sleep.c: sleep timers, putting islands to sleep, the body callbacks and the wake API of the 3D
 * physics world (DENG-218, SPEC §13.1; see islands.h). de__islands_finalize calls
 * de__sleep_finalize after each step. The code is shared with the 2D world in sleep_impl.inl
 * (DENG-1397).
 */
#include "physics/islands.h"

#include "physics/solver/graph_color.h"
#include "physics/solver/solver_internal.h"

#include <dengine/de_debug.h>
#include <dengine/de_task.h>

#define SL_DIM              3
#define SL_WORLD            de_physics_world
#define SL_BODIES           de__body_pool
#define SL_ISLANDS          de__islands
#define SL_ISLAND           de__island
#define SL_STATS_T          de__islands_stats
#define SL_SOLVER           de__solver
#define SL_SOLVER_BODY      de__solver_body
#define SL_BODY_DYNAMIC     DE__SOLVER_BODY_DYNAMIC
#define SL_NO_SLEEP         DE__ISLAND_NO_SLEEP
#define SL_KEEP_AWAKE       DE__ISLAND_KEEP_AWAKE
#define SL_SLEPT            DE__ISLAND_SLEPT
#define SL_NONE             DE__ISLAND_NONE
#define SL_HELP             "Physics: "
#define SL_LINEAR_CVAR      DE__SLEEP_LINEAR_CVAR
#define SL_ANGULAR_CVAR     DE__SLEEP_ANGULAR_CVAR
#define SL_TIME_CVAR        DE__SLEEP_TIME_CVAR
#define SL_DEFAULT_LINEAR   DE__SLEEP_DEFAULT_LINEAR
#define SL_DEFAULT_ANGULAR  DE__SLEEP_DEFAULT_ANGULAR
#define SL_DEFAULT_TIME     DE__SLEEP_DEFAULT_TIME
#define SL_FOR_BODIES       de__solver_for_bodies
#define SL_SOLVER_GET       de__solver_get
#define SL_BODY_ALIVE       de__body_alive
#define SL_BODY_RESOLVE     de__body_resolve
#define SL_REQUEST_WAKE     de__islands_request_wake
#define SL_READ_SETTINGS    de__sleep_read_settings
#define SL_FINALIZE         de__sleep_finalize
#define SL_BODY_ADDED       de__islands_body_added
#define SL_BODY_REMOVED     de__islands_body_removed
#define SL_ISLANDS_GET      de__islands_get
#define SL_WAKE_BODY        de__islands_wake_body
#define SL_BODY_SLEEPING    de__islands_body_sleeping
#define SL_STATS_GET        de__islands_stats_get
#define SL_BODY_WAKE        de_body_wake
#define SL_BODY_IS_SLEEPING de_body_is_sleeping
#include "physics/sleep_impl.inl"
