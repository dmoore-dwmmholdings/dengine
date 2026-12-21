/*
 * islands.c: the island hooks of de_physics_step (DENG-218; replaces the DENG-217 stub). See
 * islands.h for the model. This file builds the awake set (wake requests first), and after the
 * gather the islands of this step (union-find over the constraint records); sleep.c owns the
 * timers, putting islands to sleep and the wake API.
 *
 * Step order (step.c, solver.c):
 *   de__islands_update     wake requests (ended contacts, user changes), awake set
 *   de__solver_prepare     gather; when a constraint woke an island: collect + gather again;
 *                          de__islands_build; coloring; prepare
 *   ... substeps, finalize ...
 *   de__islands_finalize   de__sleep_finalize: timers, islands go to sleep
 *
 * Determinism (SPEC §5.7): bodies in ascending index, records in record order; the union-find
 * root is always the lowest slot, so the result does not depend on the union order.
 *
 * Large worlds (DENG-222): each island record gets its solve origin, the f64 position of its
 * lowest-index body; constraint setup forms world points relative to it (physics/large_world.h).
 *
 * The code is shared with the 2D world in islands_impl.inl (DENG-1397).
 */
#include "physics/islands.h"

#include "physics/contact/manifold.h"
#include "physics/solver/solver_internal.h"

#define IS_DIM            3
#define IS_WORLD          de_physics_world
#define IS_BODIES         de__body_pool
#define IS_ISLANDS        de__islands
#define IS_ISLAND         de__island
#define IS_SOLVER         de__solver
#define IS_SOLVER_BODY    de__solver_body
#define IS_CONSTRAINT     de__constraint
#define IS_CONTACT_END    de__contact_end
#define IS_POSITION       de_dvec3
#define IS_ROTATION       de_quat
#define IS_NONE           DE__ISLAND_NONE
#define IS_KEEP_AWAKE     DE__ISLAND_KEEP_AWAKE
#define IS_BODY_DYNAMIC   DE__SOLVER_BODY_DYNAMIC
#define IS_BODY_KINEMATIC DE__SOLVER_BODY_KINEMATIC
#define IS_WRITE_A        DE__CONSTRAINT_WRITE_A
#define IS_WRITE_B        DE__CONSTRAINT_WRITE_B
#define IS_END_REMOVED    DE__CONTACT_END_REMOVED
#define IS_READ_SETTINGS  de__sleep_read_settings
#define IS_BODY_ALIVE     de__body_alive
#define IS_CONTACTS_ENDED de__contacts_ended
#define IS_ADD_AWAKE      de__solver_add_awake
#define IS_BYTES          de__islands_bytes
#define IS_INIT           de__islands_init
#define IS_UPDATE         de__islands_update
#define IS_REQUEST_WAKE   de__islands_request_wake
#define IS_COLLECT_AWAKE  de__islands_collect_awake
#define IS_BUILD          de__islands_build
#include "physics/islands_impl.inl"

/* ================================ Hooks (step.c) ======================================= */

void de__islands_finalize(de_physics_world *p, de__solver *s) {
    de__sleep_finalize(p, s);
}
