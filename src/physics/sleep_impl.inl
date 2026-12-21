/*
 * sleep_impl.inl: sleep timers, putting islands to sleep, the body callbacks and the wake API,
 * written once for the 3D world (sleep.c, DENG-218, SPEC §13.1) and the 2D world (2d/sleep2d.c,
 * DENG-254). Each of those files defines the names below, then includes this file once
 * (DENG-1397). Code that only one dimension has is under "#if SL_DIM == 3".
 *
 *   SL_DIM                  2 or 3
 *   SL_WORLD, SL_BODIES     the world and body pool types
 *   SL_ISLANDS, SL_ISLAND, SL_STATS_T, SL_SOLVER, SL_SOLVER_BODY   the island and solver types
 *   SL_BODY_DYNAMIC         the solver body flag of a dynamic body
 *   SL_NO_SLEEP, SL_KEEP_AWAKE, SL_SLEPT, SL_NONE   the island flags and the "no island" id
 *   SL_HELP                 the cvar help prefix ("Physics: " / "2D physics: ")
 *   SL_LINEAR_CVAR, SL_ANGULAR_CVAR, SL_TIME_CVAR   the cvar names
 *   SL_DEFAULT_LINEAR, SL_DEFAULT_ANGULAR, SL_DEFAULT_TIME   their defaults
 *   SL_FOR_BODIES, SL_SOLVER_GET, SL_BODY_ALIVE, SL_BODY_RESOLVE, SL_REQUEST_WAKE   helpers
 *   SL_READ_SETTINGS .. SL_BODY_IS_SLEEPING   the functions this file defines
 *
 * After each step (SL_FINALIZE):
 *   1. Timers, per awake dynamic body, in fixed ranges of solver slots on p->tasks: + dt while the
 *      body has DE_BODY_FLAG_ALLOW_SLEEP and |v| < <prefix>.sleep.linear_threshold and
 *      |w| < <prefix>.sleep.angular_threshold, else 0.
 *   2. Island evaluation, in fixed ranges of islands on p->tasks: smallest timer, whether every
 *      body allows sleep. Each range writes only its own islands.
 *   3. Serially, in ascending island id: an island whose bodies all allow sleep, whose smallest
 *      timer reached <prefix>.sleep.time and that no moving kinematic body touches goes to sleep:
 *      its bodies get zero velocities, keep their pose (remembered, so a user change wakes them)
 *      and leave the solver from the next step on. Their manifolds stay, with their impulses,
 *      for the warm start after waking.
 *
 * Determinism (SPEC §5.7): comparisons, + and * only; fixed ranges, no shared writes, serial
 * decisions in island order.
 */

/* ================================ Settings ============================================= */

static de_cvar sleep_cvar(const char *name, const char *help, f64 def) {
    de_cvar_desc d;
    memset(&d, 0, sizeof d);
    d.name = name;
    d.help = help;
    d.type = DE_CVAR_FLOAT;
    d.default_number = def;
    d.min = 0.0;
    d.max = 1.0e6;
    return de_cvar_register(&d);
}

static f32 sleep_value(de_cvar cv, f32 def) {
    if (!DE_HANDLE_VALID(cv))
        return def;
    const f32 v = (f32)de_cvar_float(cv);
    return de__f32_finite(v) && v >= 0.0f ? v : def;
}

/* Registration takes the cvar registry lock: only when the solver is created. */
void SL_READ_SETTINGS(SL_ISLANDS *is) {
    const de_cvar lin = sleep_cvar(SL_LINEAR_CVAR,
                                   SL_HELP "a body slower than this (m/s) may fall asleep (read "
                                           "when the solver is created)",
                                   (f64)SL_DEFAULT_LINEAR);
    const de_cvar ang = sleep_cvar(SL_ANGULAR_CVAR,
                                   SL_HELP "a body turning slower than this (rad/s) may fall "
                                           "asleep (read when the solver is created)",
                                   (f64)SL_DEFAULT_ANGULAR);
    const de_cvar time = sleep_cvar(SL_TIME_CVAR,
                                    SL_HELP "seconds an island must rest before it sleeps (read "
                                            "when the solver is created)",
                                    (f64)SL_DEFAULT_TIME);
    is->sleep_linear = sleep_value(lin, SL_DEFAULT_LINEAR);
    is->sleep_angular = sleep_value(ang, SL_DEFAULT_ANGULAR);
    is->sleep_time = sleep_value(time, SL_DEFAULT_TIME);
}

/* ================================ After the step ======================================= */

static void timers_range(SL_SOLVER *s, u32 begin, u32 end) {
    const SL_BODIES *b = &s->p->bodies;
    SL_ISLANDS *is = s->islands;
    const f32 lin2 = is->sleep_linear * is->sleep_linear;
    const f32 ang2 = is->sleep_angular * is->sleep_angular;
    const f32 dt = s->ctx.dt;
    for (u32 k = begin; k < end; ++k) {
        const SL_SOLVER_BODY *sb = &s->bodies[k];
        if ((sb->flags & SL_BODY_DYNAMIC) == 0u)
            continue;
        const u32 i = sb->body;
#if SL_DIM == 3
        const de_vec3 v = b->linear_velocity[i], w = b->angular_velocity[i];
        const bool slow = de__v3_dot(v, v) < lin2 && de__v3_dot(w, w) < ang2;
#else
        const de_vec2 v = b->linear_velocity[i];
        const f32 w = b->angular_velocity[i];
        const bool slow = de__v2_dot(v, v) < lin2 && w * w < ang2;
#endif
        if ((b->flags[i] & DE_BODY_FLAG_ALLOW_SLEEP) != 0u && slow)
            is->timer[i] += dt;
        else
            is->timer[i] = 0.0f;
    }
}

typedef struct sl_eval {
    const SL_WORLD *p;
    SL_ISLANDS *is;
} sl_eval;

static void eval_range(u32 begin, u32 end, void *user) {
    const sl_eval *e = (const sl_eval *)user;
    SL_ISLANDS *is = e->is;
    const SL_BODIES *b = &e->p->bodies;
    for (u32 n = begin; n < end; ++n) {
        SL_ISLAND *I = &is->islands[n];
        f32 lo = 3.0e38f;
        for (u32 j = 0; j < I->body_count; ++j) {
            const u32 i = is->island_bodies[I->first + j];
            lo = de__minf(lo, is->timer[i]);
            if ((b->flags[i] & DE_BODY_FLAG_ALLOW_SLEEP) == 0u)
                I->flags |= SL_NO_SLEEP;
        }
        I->min_sleep_time = lo;
    }
}

static void island_sleep(SL_WORLD *p, SL_ISLANDS *is, SL_ISLAND *I) {
    SL_BODIES *b = &p->bodies;
#if SL_DIM == 3
    const de_vec3 zero = {0.0f, 0.0f, 0.0f};
#endif
    for (u32 j = 0; j < I->body_count; ++j) {
        const u32 i = is->island_bodies[I->first + j];
        is->sleeping[i] = 1u;
        is->sleep_island[i] = I->id;
#if SL_DIM == 3
        b->linear_velocity[i] = zero;
        b->angular_velocity[i] = zero;
#else
        b->linear_velocity[i] = de__v2(0.0f, 0.0f);
        b->angular_velocity[i] = 0.0f;
#endif
        is->rest_position[i] = b->position[i];
        is->rest_rotation[i] = b->rotation[i];
    }
    I->flags |= SL_SLEPT;
    is->stats.sleeping_bodies += I->body_count;
    ++is->stats.slept_islands;
}

void SL_FINALIZE(SL_WORLD *p, SL_SOLVER *s) {
    SL_ISLANDS *is = s->islands;
    SL_FOR_BODIES(s, timers_range);
    sl_eval e = {p, is};
    const u32 n = is->island_count;
    const u32 grain = s->coloring->body_grain > 0u ? s->coloring->body_grain : 1u;
    if (p->tasks != NULL && n > grain)
        de_task_parallel_for(p->tasks, n, grain, eval_range, &e);
    else
        eval_range(0, n, &e);
    const u32 blocked = SL_NO_SLEEP | SL_KEEP_AWAKE;
    for (u32 k = 0; k < n; ++k) {
        SL_ISLAND *I = &is->islands[k];
        if ((I->flags & blocked) == 0u && I->min_sleep_time >= is->sleep_time)
            island_sleep(p, is, I);
    }
}

/* ================================ Body callbacks ======================================= */

void SL_BODY_ADDED(SL_ISLANDS *is, u32 index) {
    if (index >= is->capacity)
        return;
    DE_ASSERT(!is->sleeping[index]);
    is->sleeping[index] = 0u;
    is->sleep_island[index] = SL_NONE;
    is->timer[index] = 0.0f;
}

void SL_BODY_REMOVED(SL_ISLANDS *is, u32 index) {
    if (index >= is->capacity)
        return;
    if (is->sleeping[index]) {
        /* The rest of its island lost a support (or a passenger): wake it next step. */
        SL_REQUEST_WAKE(is, index);
        is->sleeping[index] = 0u;
        DE_ASSERT(is->stats.sleeping_bodies > 0u);
        --is->stats.sleeping_bodies;
    }
    is->sleep_island[index] = SL_NONE;
    is->timer[index] = 0.0f;
}

/* ================================ Wake API ============================================= */

SL_ISLANDS *SL_ISLANDS_GET(const SL_WORLD *p) {
    const SL_SOLVER *s = p != NULL ? SL_SOLVER_GET(p) : NULL;
    return s != NULL ? s->islands : NULL;
}

void SL_WAKE_BODY(SL_WORLD *p, u32 index) {
    SL_ISLANDS *is = SL_ISLANDS_GET(p);
    if (is == NULL || !SL_BODY_ALIVE(p, index))
        return;
    SL_REQUEST_WAKE(is, index);
}

bool SL_BODY_SLEEPING(const SL_WORLD *p, u32 index) {
    const SL_ISLANDS *is = SL_ISLANDS_GET(p);
    if (is == NULL || !SL_BODY_ALIVE(p, index) || index >= is->capacity || !is->sleeping[index])
        return false;
    return is->wake_mark[is->sleep_island[index]] == 0u;
}

void SL_STATS_GET(const SL_WORLD *p, SL_STATS_T *out) {
    const SL_ISLANDS *is = SL_ISLANDS_GET(p);
    if (is == NULL)
        memset(out, 0, sizeof *out);
    else
        *out = is->stats;
}

void SL_BODY_WAKE(SL_WORLD *p, de_body b) {
    u32 i;
    if (SL_BODY_RESOLVE(p, b, &i))
        SL_WAKE_BODY(p, i);
}

bool SL_BODY_IS_SLEEPING(const SL_WORLD *p, de_body b) {
    u32 i;
    return SL_BODY_RESOLVE(p, b, &i) && SL_BODY_SLEEPING(p, i);
}
