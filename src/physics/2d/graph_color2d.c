/*
 * graph_color2d.c: deterministic greedy graph coloring of the 2D solver's constraint records and
 * the colored, chunked execution of the solver stages and per-body kernels (DENG-254; the 2D port
 * of physics/solver/graph_color.c, DENG-218 and DENG-398).
 *
 * Coloring. One pass over the records in record order (classes ascending; contacts in sorted
 * manifold order, joints in stable id order). Color k has a bitset over the solver slots; a record
 * takes the first color whose bitset has none of its writable sides, and sets them. A side the
 * record may not write (the static slot, a kinematic or sleeping body, the world) is only read
 * during a stage and never conflicts. Records that fit none of the DE__GRAPH2D_MAX_COLORS colors
 * form the overflow set. A counting sort by color then gives `order`, each color's records in
 * record order. The coloring depends only on the record order and the slots, which depend only on
 * body indices and constraint ids.
 *
 * Execution. A stage runs color 0, 1, ... and then the overflow set (serially, on the calling
 * thread). The records of one color write disjoint solver bodies and their own data, so a color's
 * chunks (fixed `grain` records, independent of the worker count) may run on any worker in any
 * order and give the same bits. With tasks == NULL the same colored order runs inline. The
 * per-body kernels run in fixed ranges of `body_grain` slots.
 *
 * The code is shared with the 3D solver in physics/solver/graph_color_impl.inl (DENG-1397).
 */
#include "physics/2d/solver2d_internal.h"

#include <dengine/de_debug.h>
#include <dengine/de_task.h>

#define GC_SOLVER            de__solver2d
#define GC_COLORING          de__coloring2d
#define GC_CONSTRAINT        de__constraint2d
#define GC_CLASS             de__constraint2d_class
#define GC_CLASS_SLOT        de__solver2d_class_slot
#define GC_CTX               de__solver2d_ctx
#define GC_STAGE             de__solver2d_stage
#define GC_STAGE_PREPARE     DE__STAGE2D_PREPARE
#define GC_STAGE_WARM_START  DE__STAGE2D_WARM_START
#define GC_STAGE_SOLVE       DE__STAGE2D_SOLVE
#define GC_STAGE_RELAX       DE__STAGE2D_RELAX
#define GC_STAGE_RESTITUTION DE__STAGE2D_RESTITUTION
#define GC_STAGE_STORE       DE__STAGE2D_STORE
#define GC_CLASS_COUNT       DE__CONSTRAINT2D_CLASS_COUNT
#define GC_MAX_COLORS        DE__GRAPH2D_MAX_COLORS
#define GC_OVERFLOW          DE__GRAPH2D_OVERFLOW
#define GC_STATIC_SLOT       DE__SOLVER2D_STATIC_SLOT
#define GC_WRITE_A           DE__CONSTRAINT2D_WRITE_A
#define GC_WRITE_B           DE__CONSTRAINT2D_WRITE_B
#define GC_BODY_GRAIN        DE__SOLVER2D_BODY_GRAIN
#define GC_DEFAULT_GRAIN     DE__SOLVER2D_DEFAULT_GRAIN
#define GC_GRAIN_CVAR        DE__SOLVER2D_GRAIN_CVAR
#define GC_HELP              "2D physics: "
#define GC_BYTES             de__coloring2d_bytes
#define GC_INIT              de__coloring2d_init
#define GC_COLOR             de__graph2d_color
#define GC_VALIDATE          de__graph2d_color_validate
#define GC_RUN_STAGE         de__solver2d_run_stage
#define GC_RUN_STAGE_EXTRA   de__solver2d_run_stage_extra
#define GC_FOR_BODIES        de__solver2d_for_bodies
#include "physics/solver/graph_color_impl.inl"
