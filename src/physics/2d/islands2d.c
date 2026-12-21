/*
 * islands2d.c: the awake set, wake requests and the islands of each step of the 2D solver
 * (DENG-254; the 2D port of physics/islands.c, DENG-218 and DENG-222). sleep2d.c owns the sleep
 * timers, putting islands to sleep and the wake API.
 *
 * Islands. Rebuilt every step after the gather (de__islands2d_build): a union-find over the
 * solver slots of the awake bodies, visiting the constraint records in record order (contacts in
 * sorted manifold order, joints in stable id order). Only records whose two sides are writable
 * (awake dynamic bodies) link: static, kinematic and sleeping bodies and the world never join an
 * island. The lower root always wins, so the root is the lowest slot and the island id is the
 * lowest body index of the island, whatever the union order. Islands are numbered in ascending
 * id and list their bodies in ascending index. Each island's solve origin is the f64 position of
 * its lowest body (contact and joint anchors are formed relative to it).
 *
 * Waking. A sleeping body wakes with its whole island (same sleep island id) at the start of the
 * next step when:
 *   - a gathered constraint links it to an awake dynamic body or a moving kinematic body (a
 *     contact that begins, a joint): de__solver2d_add_constraint requests it and the solver
 *     gathers again;
 *   - the user changed it: a non-zero velocity (de_body2d_set_velocity) or a pose that differs bit
 *     for bit from the one it fell asleep with (de_body2d_set_transform);
 *   - de_body2d_wake, or de__islands2d_wake_body (joint create and destroy, DENG-256);
 *   - a body it touched is destroyed (contact end with DE__CONTACT2D_END_REMOVED), or a body of
 *     its island is destroyed (the solver slot's body_removed).
 *
 * Determinism (SPEC §5.7): bodies in ascending index, records in record order.
 *
 * The code is shared with the 3D world in physics/islands_impl.inl (DENG-1397).
 */
#include "physics/2d/manifold2d.h"
#include "physics/2d/solver2d_internal.h"

#define IS_DIM            2
#define IS_WORLD          de_physics2d_world
#define IS_BODIES         de__body2d_pool
#define IS_ISLANDS        de__islands2d
#define IS_ISLAND         de__island2d
#define IS_SOLVER         de__solver2d
#define IS_SOLVER_BODY    de__solver_body2d
#define IS_CONSTRAINT     de__constraint2d
#define IS_CONTACT_END    de__contact_end2d
#define IS_POSITION       de__d2
#define IS_ROTATION       de_rot2d
#define IS_NONE           DE__ISLAND2D_NONE
#define IS_KEEP_AWAKE     DE__ISLAND2D_KEEP_AWAKE
#define IS_BODY_DYNAMIC   DE__SOLVER2D_BODY_DYNAMIC
#define IS_BODY_KINEMATIC DE__SOLVER2D_BODY_KINEMATIC
#define IS_WRITE_A        DE__CONSTRAINT2D_WRITE_A
#define IS_WRITE_B        DE__CONSTRAINT2D_WRITE_B
#define IS_END_REMOVED    DE__CONTACT2D_END_REMOVED
#define IS_READ_SETTINGS  de__sleep2d_read_settings
#define IS_BODY_ALIVE     de__body2d_alive
#define IS_CONTACTS_ENDED de__contacts2d_ended
#define IS_ADD_AWAKE      de__solver2d_add_awake
#define IS_BYTES          de__islands2d_bytes
#define IS_INIT           de__islands2d_init
#define IS_UPDATE         de__islands2d_update
#define IS_REQUEST_WAKE   de__islands2d_request_wake
#define IS_COLLECT_AWAKE  de__islands2d_collect_awake
#define IS_BUILD          de__islands2d_build
#include "physics/islands_impl.inl"
