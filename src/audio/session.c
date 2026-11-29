/* session.c: the OS audio session and output pausing (DENG-892).
 *
 * On iOS and iPadOS the output plays only while the app's AVAudioSession is active, and the OS
 * takes the audio away for calls, Siri, alarms and solo apps, or when the headphones go away. The
 * device manager keeps a set of pause reasons (de_audio_pause_reason). The output plays when the
 * set is empty; otherwise the stream is stopped, so the device thread no longer reads the ring,
 * the mixer sleeps on its full ring and de_audio_clock() stands still. Nothing is flushed: the
 * blocks in the ring play first when the output starts again.
 *
 * Inputs come from any thread: the session's OS notifications (ios_session.m), de_audio_app_event
 * (main thread) and de_audio_resume_output. Each one is queued in `dev.inputs` (lock-free, in
 * arrival order) and the control thread applies them under `dev.lock` (de__audio_session_pump),
 * before it handles device events. A background event is pumped at once on the main thread too,
 * because iOS may suspend the app as soon as the callback returns.
 *
 * The state machine is the pure function de__audio_session_next, so tests drive it directly.
 * Platforms without a session (desktop, the null backend) never pause: de_audio_app_event and
 * de_audio_resume_output do nothing there. */
#include "audio/audio_internal.h"

#include <string.h>

#define DE__SESSION_INPUT_CAPACITY 64u

/* ---- State machine --------------------------------------------------------------------------- */

u32 de__audio_session_next(u32 reasons, const de_audio_session_desc *config, u32 input) {
    const bool background_audio = config != NULL && config->background_audio;
    const bool keep_on_route_loss = config != NULL && config->keep_playing_on_route_loss;
    switch (input) {
    case DE__AS_APP_BACKGROUND:
        if (!background_audio)
            reasons |= DE_AUDIO_PAUSED_BACKGROUND;
        break;
    case DE__AS_APP_FOREGROUND:
        /* Back in front: play. An interruption that ended while the app was suspended may never
         * have been reported, and a lost route is old news once the player is back. */
        reasons &= ~(u32)(DE_AUDIO_PAUSED_BACKGROUND | DE_AUDIO_PAUSED_INTERRUPTED |
                          DE_AUDIO_PAUSED_ROUTE);
        break;
    case DE__AS_INTERRUPTION_BEGAN:
    case DE__AS_ACTIVATION_FAILED:
        reasons |= DE_AUDIO_PAUSED_INTERRUPTED;
        break;
    case DE__AS_INTERRUPTION_ENDED:
        /* Games resume after every interruption, with or without the OS's "should resume" hint:
         * game audio is part of the game, not a piece of media the user chose to stop. */
        reasons &= ~(u32)DE_AUDIO_PAUSED_INTERRUPTED;
        break;
    case DE__AS_ROUTE_LOST:
        if (!keep_on_route_loss)
            reasons |= DE_AUDIO_PAUSED_ROUTE;
        break;
    case DE__AS_ROUTE_ADDED:
        reasons &= ~(u32)DE_AUDIO_PAUSED_ROUTE;
        break;
    case DE__AS_RESUME_REQUESTED:
        reasons &= ~(u32)(DE_AUDIO_PAUSED_INTERRUPTED | DE_AUDIO_PAUSED_ROUTE);
        break;
    case DE__AS_MEDIA_RESET: /* the session is set up again; what pauses stays */
    default:
        break;
    }
    return reasons;
}

const char *de__audio_session_input_name(u32 input) {
    switch (input) {
    case DE__AS_APP_BACKGROUND:
        return "app-background";
    case DE__AS_APP_FOREGROUND:
        return "app-foreground";
    case DE__AS_INTERRUPTION_BEGAN:
        return "interruption-began";
    case DE__AS_INTERRUPTION_ENDED:
        return "interruption-ended";
    case DE__AS_ROUTE_LOST:
        return "route-lost";
    case DE__AS_ROUTE_ADDED:
        return "route-added";
    case DE__AS_RESUME_REQUESTED:
        return "resume-requested";
    case DE__AS_ACTIVATION_FAILED:
        return "activation-failed";
    case DE__AS_MEDIA_RESET:
        return "media-reset";
    default:
        return "?";
    }
}

/* ---- Init and shutdown ----------------------------------------------------------------------- */

de_result de__audio_session_init(de_audio *a, const de__audio_session_ops *test) {
    de__audio_devmgr *d = &a->dev;
    de_atomic_init_u32(&d->paused_mirror, 0);
    de_atomic_init_u32(&d->session_activations, 0);
    const de__audio_session_ops *ops = test;
#if DE_AUDIO_HAS_IOS_SESSION
    if (ops == NULL && d->vt != &de__audio_backend_null)
        ops = &de__audio_session_ios;
#endif
    if (ops == NULL || a->manual)
        return DE_OK;
    de_mpmc_desc qd;
    memset(&qd, 0, sizeof qd);
    qd.capacity = DE__SESSION_INPUT_CAPACITY;
    qd.elem_size = sizeof(u32);
    qd.tag = DE_MEM_AUDIO;
    qd.allocator = &a->alloc;
    de_result r = de_mpmc_init(&d->inputs, &qd);
    if (r != DE_OK)
        return r;
    d->inputs_ready = true;
    de__audio_session_create_desc sd;
    memset(&sd, 0, sizeof sd);
    sd.allocator = &a->alloc;
    sd.config = d->session_config;
    sd.sample_rate = a->sample_rate;
    sd.block_frames = a->block_frames;
    sd.input = de__audio_session_post;
    sd.user = a;
    r = ops->create(&sd, &d->session);
    if (r != DE_OK) {
        /* Play without a session rather than not at all (the OS then uses its defaults). */
        DE_WARN(a->log, "audio: the '%s' audio session is not available (%s)", ops->name,
                de_result_str(r));
        d->session = NULL;
        return DE_OK;
    }
    d->session_ops = ops;
    return DE_OK;
}

void de__audio_session_shutdown(de_audio *a) {
    de__audio_devmgr *d = &a->dev;
    if (d->session_ops != NULL) {
        if (d->session_active)
            d->session_ops->deactivate(d->session);
        d->session_active = false;
        d->session_ops->destroy(d->session);
        d->session_ops = NULL;
        d->session = NULL;
    }
    if (d->inputs_ready) {
        de_mpmc_destroy(&d->inputs);
        d->inputs_ready = false;
    }
}

/* ---- Inputs and the pump --------------------------------------------------------------------- */

void de__audio_session_post(void *user, u32 input) {
    de_audio *a = (de_audio *)user;
    if (a == NULL || !a->dev.inputs_ready)
        return;
    if (!de_mpmc_try_push(&a->dev.inputs, &input))
        DE_WARN(a->log, "audio: session input queue full; '%s' dropped",
                de__audio_session_input_name(input));
    de_sem_post(&a->dev.wake, 1);
}

static void stream_stop(de_audio *a) {
    de__audio_devmgr *d = &a->dev;
    if (d->stream != NULL && d->stream_running) {
        d->stream->vt->stop(d->stream);
        d->stream_running = false;
    }
}

bool de__audio_session_ready(de_audio *a) {
    de__audio_devmgr *d = &a->dev;
    if (d->paused != 0)
        return false;
    if (d->session_ops == NULL || d->session_active)
        return true;
    de_result r = d->session_ops->activate(d->session);
    if (r == DE_OK) {
        d->session_active = true;
        de_atomic_fetch_add_u32(&d->session_activations, 1, DE_ATOMIC_RELAXED);
        return true;
    }
    DE_WARN(a->log, "audio: the audio session cannot be activated (%s); the output waits",
            de_result_str(r));
    d->paused = de__audio_session_next(d->paused, &d->session_config, DE__AS_ACTIVATION_FAILED);
    de_atomic_store_u32(&d->paused_mirror, d->paused, DE_ATOMIC_RELEASE);
    return false;
}

void de__audio_session_pump(de_audio *a) {
    de__audio_devmgr *d = &a->dev;
    if (!d->inputs_ready)
        return;
    u32 input = 0;
    bool any = false, reset = false;
    const u32 before = d->paused;
    while (de_mpmc_try_pop(&d->inputs, &input)) {
        any = true;
        if (input == DE__AS_MEDIA_RESET)
            reset = true;
        d->paused = de__audio_session_next(d->paused, &d->session_config, input);
        DE_INFO(a->log, "audio: session %s (paused 0x%x)", de__audio_session_input_name(input),
                d->paused);
    }
    if (!any)
        return;
    if (reset) {
        /* Every session and unit object is invalid after a media services reset: set the
         * session up again and reopen the stream (handle_events, through STREAM_LOST). */
        d->session_active = false;
        de_atomic_fetch_or_u32(&d->events, DE__AUDIO_EV_STREAM_LOST, DE_ATOMIC_RELEASE);
    }
    if (d->paused != 0) {
        stream_stop(a);
        if (d->session_active && d->session_ops != NULL) {
            d->session_ops->deactivate(d->session);
            d->session_active = false;
        }
        if (before == 0)
            DE_INFO(a->log, "audio: output paused (0x%x)", d->paused);
    } else if (de__audio_session_ready(a) && d->stream != NULL && !d->stream_running && !reset) {
        de_result r = d->stream->vt->start(d->stream);
        if (r == DE_OK) {
            d->stream_running = true;
            DE_INFO(a->log, "audio: output resumed");
        } else {
            DE_WARN(a->log, "audio: cannot restart the output (%s); reopening", de_result_str(r));
            de_atomic_fetch_or_u32(&d->events, DE__AUDIO_EV_STREAM_LOST, DE_ATOMIC_RELEASE);
        }
    }
    de_atomic_store_u32(&d->paused_mirror, d->paused, DE_ATOMIC_RELEASE);
}

/* ---- Public API ------------------------------------------------------------------------------ */

void de_audio_app_event(de_audio *a, const de_app_event *ev) {
    if (a == NULL || ev == NULL || !a->dev.inputs_ready)
        return;
    if (ev->kind != DE_EV_APP_BACKGROUND)
        return;
    de__audio_session_post(a, ev->a != 0 ? DE__AS_APP_BACKGROUND : DE__AS_APP_FOREGROUND);
    if (ev->a != 0) {
        /* iOS may suspend the app when the callback returns: stop and deactivate now. */
        de_mutex_lock(&a->dev.lock);
        de__audio_session_pump(a);
        de_mutex_unlock(&a->dev.lock);
    }
}

u32 de_audio_output_paused(const de_audio *a) {
    return a != NULL ? de_atomic_load_u32(&a->dev.paused_mirror, DE_ATOMIC_ACQUIRE) : 0;
}

void de_audio_resume_output(de_audio *a) {
    if (a != NULL)
        de__audio_session_post(a, DE__AS_RESUME_REQUESTED);
}
