/* hook_lane.c: per-tenant hook lanes (DENG-1030, Disegno DBE-R12.AC1).
 *
 * A hook call runs in its own sandboxed worker process (hook_worker.c, DENG-1043), but waiting
 * for it used to hold the server's one poll thread: a hook that hung in tenant A stopped every
 * tenant for up to its timeout. Here each tenant (the job key) has a lane: a thread that
 * supervises that tenant's calls one at a time, so the poll thread only queues a call, parks the
 * request (de__backend_request_defer) and keeps serving. A tenant whose hook hangs, spins,
 * crashes or grows holds only its own lane, and its own queue fills: past
 * DE__HOOK_LANE_QUEUE_MAX waiting calls, or DE__HOOK_QUEUE_WAIT_MS of waiting, its calls answer
 * DE__HOOK_FAULT_BUSY. Other tenants' calls run on their own lanes at once.
 *
 * Why one call at a time per tenant: a tenant cannot take more than one worker process (one CPU
 * and one memory_bytes) whatever it sends, so the limits stay per tenant, not per request.
 *
 * Threads: lanes start on first use and end after DE__HOOK_LANE_IDLE_MS idle; the poll thread
 * joins ended lanes on the next submit. At most DE__HOOK_LANES_MAX lanes are live; a call for a
 * new tenant past that answers BUSY. The lock guards every task's state, the lane queues and
 * the lane slots. All allocation and every free happens on the poll thread (submit, poll,
 * release, destroy): lane threads only move a task from queued to running to done. A task
 * released while it runs is cancelled (its worker is killed through de__hook_job.cancelled) and
 * kept on the orphan list until it is done, then freed by the next submit or by destroy.
 */
#include "backend_internal.h"

#include <dengine/de_platform.h>

#include <string.h>

enum { TASK_QUEUED, TASK_RUNNING, TASK_DONE };

typedef struct hook_lane hook_lane;

struct de__hook_task {
    de__hook_lanes *l;
    hook_lane *lane; /* NULL for a call that was never queued (BUSY at submit) */
    de__hook_job job;
    de__hook_free_fn free_fn;
    void *free_user;
    u64 queued_ns;
    /* Under l->lock: */
    u32 state;
    bool cancel;
    de__hook_outcome out;
    de__hook_task *next; /* the lane queue, or the orphan list */
};

struct hook_lane {
    char key[DE__HOOK_KEY_MAX + 1];
    de_thread *thread; /* non-NULL while the slot is in use (live, or ended and not joined) */
    bool ended;        /* the thread returned: join it, then the slot is free */
    de__hook_task *head, *tail;
    u32 queued;
    de_cond wake;
    de__hook_lanes *l;
};

struct de__hook_lanes {
    const de_allocator *alloc;
    u32 tag;
    de_mutex lock;
    bool stopping;
    u32 queue_wait_ms; /* DE__HOOK_QUEUE_WAIT_MS; tests lower it (DENG-1158) */
    de__hook_task *orphans; /* released while running: freed once done */
    hook_lane lanes[DE__HOOK_LANES_MAX];
};

static void task_free(de__hook_task *t) {
    if (t->free_fn != NULL)
        t->free_fn(t->job.user, t->free_user);
    DE_FREE(t->l->alloc, t, sizeof *t);
}

static void busy(de__hook_outcome *out) {
    memset(out, 0, sizeof *out);
    out->result = DE_BACKEND_HOOK_ERROR;
    out->fault = DE__HOOK_FAULT_BUSY;
}

/* Under the lock: takes `t` off its lane's queue. */
static void unqueue(de__hook_task *t) {
    hook_lane *n = t->lane;
    de__hook_task **pp = &n->head;
    de__hook_task *prev = NULL;
    while (*pp != NULL && *pp != t) {
        prev = *pp;
        pp = &(*pp)->next;
    }
    if (*pp == NULL)
        return;
    *pp = t->next;
    if (n->tail == t)
        n->tail = prev;
    t->next = NULL;
    n->queued--;
}

static bool task_cancelled(void *user) {
    de__hook_task *t = (de__hook_task *)user;
    de_mutex_lock(&t->l->lock);
    const bool c = t->cancel || t->l->stopping;
    de_mutex_unlock(&t->l->lock);
    return c;
}

static i32 lane_main(void *user) {
    hook_lane *n = (hook_lane *)user;
    de__hook_lanes *l = n->l;
    de_mutex_lock(&l->lock);
    for (;;) {
        if (l->stopping)
            break;
        if (n->head == NULL) {
            const u64 idle_ns = (u64)DE__HOOK_LANE_IDLE_MS * 1000000ull;
            const u64 until = de_time_now_ns() + idle_ns;
            while (!l->stopping && n->head == NULL) {
                const u64 now = de_time_now_ns();
                if (now >= until)
                    break;
                (void)de_cond_wait_timeout(&n->wake, &l->lock, until - now);
            }
            if (!l->stopping && n->head == NULL)
                break; /* idle: end the thread; the poll thread joins it */
            continue;
        }
        de__hook_task *t = n->head;
        n->head = t->next;
        if (n->head == NULL)
            n->tail = NULL;
        t->next = NULL;
        n->queued--;
        t->state = TASK_RUNNING;
        de_mutex_unlock(&l->lock);
        de__hook_outcome o;
        de__hook_worker_run(&t->job, &o);
        de_mutex_lock(&l->lock);
        t->out = o;
        t->state = TASK_DONE;
    }
    n->ended = true;
    de_mutex_unlock(&l->lock);
    return 0;
}

/* Under the lock: joins lanes whose thread ended. The thread no longer takes the lock. */
static void join_ended(de__hook_lanes *l) {
    for (u32 i = 0; i < DE__HOOK_LANES_MAX; ++i) {
        hook_lane *n = &l->lanes[i];
        if (n->thread != NULL && n->ended) {
            (void)de_thread_join(n->thread);
            n->thread = NULL;
            n->ended = false;
            n->key[0] = '\0';
        }
    }
}

/* Under the lock: moves done orphans to *out for freeing outside the lock. */
static void take_done_orphans(de__hook_lanes *l, de__hook_task **out) {
    de__hook_task **pp = &l->orphans;
    while (*pp != NULL) {
        de__hook_task *t = *pp;
        if (t->state == TASK_DONE) {
            *pp = t->next;
            t->next = *out;
            *out = t;
        } else {
            pp = &t->next;
        }
    }
}

static void free_list(de__hook_task *t) {
    while (t != NULL) {
        de__hook_task *next = t->next;
        task_free(t);
        t = next;
    }
}

de_result de__hook_lanes_create(const de_allocator *alloc, u32 tag, de__hook_lanes **out) {
    *out = NULL;
    de__hook_lanes *l = (de__hook_lanes *)DE_ALLOC(alloc, sizeof *l, DE_ALIGNOF(de__hook_lanes),
                                                   tag);
    if (l == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "hook lanes");
    memset(l, 0, sizeof *l);
    l->alloc = alloc;
    l->tag = tag;
    l->queue_wait_ms = DE__HOOK_QUEUE_WAIT_MS;
    de_mutex_init(&l->lock);
    for (u32 i = 0; i < DE__HOOK_LANES_MAX; ++i) {
        de_cond_init(&l->lanes[i].wake);
        l->lanes[i].l = l;
    }
    *out = l;
    return DE_OK;
}

void de__hook_lanes_destroy(de__hook_lanes *l) {
    if (l == NULL)
        return;
    de_mutex_lock(&l->lock);
    l->stopping = true; /* running workers see it through task_cancelled and are killed */
    for (u32 i = 0; i < DE__HOOK_LANES_MAX; ++i)
        de_cond_broadcast(&l->lanes[i].wake);
    de_mutex_unlock(&l->lock);
    de__hook_task *dead = NULL;
    for (u32 i = 0; i < DE__HOOK_LANES_MAX; ++i) {
        hook_lane *n = &l->lanes[i];
        if (n->thread != NULL)
            (void)de_thread_join(n->thread);
        n->thread = NULL;
        while (n->head != NULL) { /* calls nobody released: should not happen */
            de__hook_task *t = n->head;
            n->head = t->next;
            t->next = dead;
            dead = t;
        }
        de_cond_destroy(&n->wake);
    }
    while (l->orphans != NULL) {
        de__hook_task *t = l->orphans;
        l->orphans = t->next;
        t->next = dead;
        dead = t;
    }
    free_list(dead);
    de_mutex_destroy(&l->lock);
    DE_FREE(l->alloc, l, sizeof *l);
}

de__hook_task *de__hook_lanes_submit(de__hook_lanes *l, const de__hook_job *job,
                                     de__hook_free_fn free_fn, void *free_user) {
    const char *key = job->key != NULL ? job->key : "";
    const size_t klen = strlen(key);
    if (klen > DE__HOOK_KEY_MAX)
        return NULL;
    de__hook_task *t = (de__hook_task *)DE_ALLOC(l->alloc, sizeof *t, DE_ALIGNOF(de__hook_task),
                                                 l->tag);
    if (t == NULL)
        return NULL;
    memset(t, 0, sizeof *t);
    t->l = l;
    t->job = *job;
    t->job.cancelled = task_cancelled;
    t->job.cancel_user = t;
    t->free_fn = free_fn;
    t->free_user = free_user;
    t->queued_ns = de_time_now_ns();

    de__hook_task *dead = NULL;
    de_mutex_lock(&l->lock);
    join_ended(l);
    take_done_orphans(l, &dead);
    hook_lane *n = NULL, *spare = NULL;
    for (u32 i = 0; i < DE__HOOK_LANES_MAX && n == NULL; ++i) {
        hook_lane *c = &l->lanes[i];
        if (c->thread == NULL) {
            if (spare == NULL)
                spare = c;
        } else if (strcmp(c->key, key) == 0) {
            n = c;
        }
    }
    if (n == NULL && spare != NULL && !l->stopping) {
        memcpy(spare->key, key, klen + 1);
        spare->ended = false;
        if (de_thread_create(lane_main, spare, "de_backend hook lane", DE_THREAD_NORMAL, 0,
                             &spare->thread) != DE_OK) {
            de_error_clear();
            spare->thread = NULL;
            spare->key[0] = '\0';
        } else {
            n = spare;
        }
    }
    if (n == NULL || n->queued >= DE__HOOK_LANE_QUEUE_MAX) {
        /* No lane (all DE__HOOK_LANES_MAX taken, or no thread) or this tenant's queue is full. */
        busy(&t->out);
        t->state = TASK_DONE;
    } else {
        t->lane = n;
        t->job.key = n->key;
        t->state = TASK_QUEUED;
        if (n->tail != NULL)
            n->tail->next = t;
        else
            n->head = t;
        n->tail = t;
        n->queued++;
        de_cond_signal(&n->wake);
    }
    de_mutex_unlock(&l->lock);
    free_list(dead);
    return t;
}

bool de__hook_task_poll(de__hook_task *t, de__hook_outcome *out) {
    de__hook_lanes *l = t->l;
    bool done = false;
    de_mutex_lock(&l->lock);
    if (t->state == TASK_QUEUED &&
        de_time_now_ns() - t->queued_ns > (u64)l->queue_wait_ms * 1000000ull) {
        /* The tenant's own earlier calls held the lane too long: give up on this one. */
        unqueue(t);
        busy(&t->out);
        t->state = TASK_DONE;
    }
    if (t->state == TASK_DONE) {
        *out = t->out;
        done = true;
    }
    de_mutex_unlock(&l->lock);
    return done;
}

void de__hook_task_release(de__hook_task *t) {
    if (t == NULL)
        return;
    de__hook_lanes *l = t->l;
    bool free_now = true;
    de_mutex_lock(&l->lock);
    if (t->state == TASK_QUEUED) {
        unqueue(t);
    } else if (t->state == TASK_RUNNING) {
        t->cancel = true; /* the lane's supervisor kills the worker within a few ms */
        t->next = l->orphans;
        l->orphans = t;
        free_now = false;
    }
    de_mutex_unlock(&l->lock);
    if (free_now)
        task_free(t);
}

void de__hook_lanes_set_queue_wait_ms(de__hook_lanes *l, u32 ms) {
    de_mutex_lock(&l->lock);
    l->queue_wait_ms = ms;
    de_mutex_unlock(&l->lock);
}

u32 de__hook_lanes_live(de__hook_lanes *l) {
    u32 live = 0;
    de_mutex_lock(&l->lock);
    for (u32 i = 0; i < DE__HOOK_LANES_MAX; ++i)
        if (l->lanes[i].thread != NULL && !l->lanes[i].ended)
            ++live;
    de_mutex_unlock(&l->lock);
    return live;
}
