/*
 * graph_color.c: deterministic greedy graph coloring of the solver's constraint records
 * (DENG-218, SPEC §13.2, §5.7; see graph_color.h), and the colored, chunked execution of the
 * solver stages and fixed-range execution of the per-body kernels (SPEC §8).
 *
 * Coloring. One pass over the records in record order. Color k has a bitset over the solver
 * slots; a record takes the first color whose bitset has none of its writable sides, and sets
 * them. A side that the record may not write (the static slot, a kinematic or sleeping body, the
 * world) is only read during a stage and so never conflicts. Records that fit none of the
 * DE__GRAPH_MAX_COLORS colors form the overflow set. Then a counting sort by color gives `order`,
 * the records of each color in record order.
 *
 * Execution. A stage runs color 0, 1, ... in order and then the overflow set. The records of one
 * color write disjoint solver bodies (and their own data), so the chunks of a color can run on
 * any worker in any order and give the same bits; colors are separated by the join of
 * de_task_parallel_for. Chunk boundaries depend only on the record count and the grain, never on
 * the worker count. The overflow set runs serially, in record order, on the calling thread.
 *
 * The code is shared with the 2D solver in graph_color_impl.inl (DENG-1397).
 */
#include "physics/solver/graph_color.h"

#include "physics/solver/solver_internal.h"

#include <dengine/de_debug.h>
#include <dengine/de_task.h>

#define GC_SOLVER            de__solver
#define GC_COLORING          de__coloring
#define GC_CONSTRAINT        de__constraint
#define GC_CLASS             de__constraint_class
#define GC_CLASS_SLOT        de__solver_class_slot
#define GC_CTX               de__solver_ctx
#define GC_STAGE             de__solver_stage
#define GC_STAGE_PREPARE     DE__STAGE_PREPARE
#define GC_STAGE_WARM_START  DE__STAGE_WARM_START
#define GC_STAGE_SOLVE       DE__STAGE_SOLVE
#define GC_STAGE_RELAX       DE__STAGE_RELAX
#define GC_STAGE_RESTITUTION DE__STAGE_RESTITUTION
#define GC_STAGE_STORE       DE__STAGE_STORE
#define GC_CLASS_COUNT       DE__CONSTRAINT_CLASS_COUNT
#define GC_MAX_COLORS        DE__GRAPH_MAX_COLORS
#define GC_OVERFLOW          DE__GRAPH_OVERFLOW
#define GC_STATIC_SLOT       DE__SOLVER_STATIC_SLOT
#define GC_WRITE_A           DE__CONSTRAINT_WRITE_A
#define GC_WRITE_B           DE__CONSTRAINT_WRITE_B
#define GC_BODY_GRAIN        DE__SOLVER_BODY_GRAIN
#define GC_DEFAULT_GRAIN     DE__SOLVER_DEFAULT_GRAIN
#define GC_GRAIN_CVAR        DE__SOLVER_GRAIN_CVAR
#define GC_HELP              "Physics: "
#define GC_BYTES             de__coloring_bytes
#define GC_INIT              de__coloring_init
#define GC_COLOR             de__graph_color
#define GC_VALIDATE          de__graph_color_validate
#define GC_RUN_STAGE         de__solver_run_stage
#define GC_RUN_STAGE_EXTRA   de__solver_run_stage_extra
#define GC_FOR_BODIES        de__solver_for_bodies
#include "physics/solver/graph_color_impl.inl"
