/* editor_audio_mixer.c: audio.mixer (DENG-1223; DIDE protocol 1.39, DIDE-136).
 *
 * Methods audio.loadMixer, audio.setEffectParam, audio.setBusState, audio.previewSnapshot and
 * audio.meters.subscribe (topic audio.meters). Offered only when the build has audio and the game
 * created a mixer (de_engine.audio).
 *
 * audio.loadMixer parses a `*.mixer.toml` (src/audio/mixer_asset.c, DIDE's format) and makes the
 * game's bus graph hold its buses: a bus of the same name is kept with its voices and moved under
 * the file's parent, a missing one is created, and each gets the file's volume. Solo, mute and the
 * previewed snapshot are cleared. Text the engine refuses leaves the running mix as it was and is
 * invalid_params "<path>: <problem>". Buses are never removed: a bus dropped from the file stays
 * in the engine and leaves the meters.
 *
 * Solo, mute, snapshots and effect parameters change the running mix only and never write a file.
 * Each bus of the file gets the engine mute when it is not audible (the IDL's solo rule, a mute
 * or a snapshot mute on it or a bus above it). A snapshot sets the volume of every bus of the
 * file (its own value, else the base) with the fade; no name goes back to the base mix.
 *
 * The engine has no effect or ducking DSP yet (DENG-107, DENG-109): effect parameters are checked
 * against the file format's ranges and kept, and gainReductionDb is always 0.
 *
 * Meters are post-fader (the signal a bus sends to its parent), as peak and RMS dBFS since the
 * subscription's last sample; -120 is silence. Samples go out in every world mode. Without a
 * loaded mixer a sample has no buses. Errors follow DIDE's mock engine: invalid_params, except a
 * path that has no file (not_found) and a file whose new buses do not fit (busy).
 */
#if defined(_WIN32)
#define _CRT_SECURE_NO_WARNINGS /* snprintf */
#endif
#include "host/editor/editor_internal.h"

#if DE_HAS_AUDIO

#include "audio/audio_mixer.h"
#include <dengine/de_audio.h>
#include <dengine/de_platform.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define AM_CAP          "audio.mixer"
#define AM_MAX_TEXT     (1u << 20)
#define AM_SUBS         4u
#define AM_SUB_BASE     0x40000u /* ids: world < 0x10000, logs 0x10000+, stats 0x20000+, input 0x30000+ */
#define AM_DEFAULT_FADE 0.25f
#define AM_SILENCE_DB   -120.0f
#define AM_MAX_BUSES    DE__MIXER_MAX_BUSES

typedef struct am_acc {
    f32 peak;
    f64 sum_squares;
    u64 samples;
} am_acc;

typedef struct am_sub {
    u32 id; /* 0: free */
    u64 period_ns;
    u64 next_ns; /* 0: the first tick sends */
    am_acc acc[AM_MAX_BUSES];
} am_sub;

static struct {
    de__mixer_desc desc[2];
    u32 cur; /* desc[cur] is the running mix when `loaded` */
    bool loaded;
    de_bus handles[AM_MAX_BUSES];
    bool solo[AM_MAX_BUSES], mute[AM_MAX_BUSES];
    int snapshot; /* index into the running desc's snapshots, -1 for the base mix */
    am_sub subs[AM_SUBS];
    u32 next_id;
    de_ep_str names[AM_MAX_BUSES];
    de_ep_audio_bus_meter meters[AM_MAX_BUSES];
    char err[256];
} g_am;

static de__mixer_desc *running(void) {
    return g_am.loaded ? &g_am.desc[g_am.cur] : NULL;
}

static int find_bus(const de__mixer_desc *d, const char *name) {
    for (u32 i = 0; d != NULL && i < d->bus_count; ++i)
        if (strcmp(d->buses[i].name, name) == 0)
            return (int)i;
    return -1;
}

static const de__mixer_override *snap_override(const de__mixer_desc *d, u32 bus) {
    if (g_am.snapshot < 0)
        return NULL;
    const de__mixer_snapshot *s = &d->snapshots[g_am.snapshot];
    for (u32 i = 0; i < s->count; ++i)
        if (d->overrides[s->first + i].bus == bus)
            return &d->overrides[s->first + i];
    return NULL;
}

static bool muted_here(const de__mixer_desc *d, u32 bus) {
    const de__mixer_override *o = snap_override(d, bus);
    return g_am.mute[bus] || (o != NULL && o->has_mute && o->mute);
}

/* `a` is `b` or a bus above it. */
static bool above_or_same(const de__mixer_desc *d, u32 a, u32 b) {
    for (u32 n = 0; n < AM_MAX_BUSES; ++n) {
        if (b == a)
            return true;
        if (b == 0)
            return false;
        b = d->buses[b].parent;
    }
    return false;
}

/* DIDE-R185.AC2: a muted bus and everything below it are silent; while any bus is soloed, a
 * bus is heard only when it is soloed, below a soloed bus, or a parent a soloed bus feeds. */
static bool audible(const de__mixer_desc *d, u32 bus) {
    for (u32 i = 0; i < d->bus_count; ++i)
        if (muted_here(d, i) && above_or_same(d, i, bus))
            return false;
    bool any = false;
    for (u32 i = 0; i < d->bus_count; ++i) {
        if (!g_am.solo[i])
            continue;
        any = true;
        if (above_or_same(d, i, bus) || above_or_same(d, bus, i))
            return true;
    }
    return !any;
}

/* Pushes volumes (with `fade`) and mutes of every bus of the running file to the mixer. */
static void push_mix(de__editor *ed, f32 fade) {
    const de__mixer_desc *d = running();
    if (d == NULL)
        return;
    for (u32 i = 0; i < d->bus_count; ++i) {
        const de__mixer_override *o = snap_override(d, i);
        f32 db = o != NULL && o->has_volume ? o->volume_db : d->buses[i].volume_db;
        de_audio_bus_volume(ed->e->audio, g_am.handles[i], de__mixer_db_to_gain(db), fade);
        de_audio_bus_mute(ed->e->audio, g_am.handles[i], !audible(d, i));
    }
}

static void clear_live(void) {
    memset(g_am.solo, 0, sizeof g_am.solo);
    memset(g_am.mute, 0, sizeof g_am.mute);
    g_am.snapshot = -1;
}

/* A project-relative path: no absolute paths, "..", backslashes or drive letters. */
static bool safe_path(const char *path) {
    return path[0] != '\0' && path[0] != '/' && strchr(path, '\\') == NULL &&
           strchr(path, ':') == NULL && strstr(path, "..") == NULL;
}

static const char *no_mixer = "no mixer is loaded";

/* ---------- audio.loadMixer ---------- */

static void h_load(de__editor *ed, const de_ep_request *req, de_ep_arena *a, mpack_writer_t *w) {
    DE__ED_PARAMS(audio_load_mixer, de_ep_audio_load_mixer_params, q);
    const char *path = de__ed_cstr(a, q.path);
    if (path == NULL) {
        de__ed_error(w, req->id, DE_EP_ERR_BUSY, "audio.loadMixer: out of memory");
        return;
    }
    if (!safe_path(path)) {
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "%s: not a project-relative path",
                     path);
        return;
    }
    const char *text = NULL;
    u64 len = 0;
    void *file = NULL;
    if (q.has_text) {
        if (q.text.len > AM_MAX_TEXT) {
            de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "%s: text is over 1 MiB", path);
            return;
        }
        text = q.text.ptr;
        len = q.text.len;
    } else {
        char vpath[1024];
        if (!de__ed_project_vpath(ed, path, vpath, sizeof vpath) ||
            de_file_read_all(vpath, de_heap_allocator(), &file, &len) != DE_OK) {
            de_error_clear();
            de__ed_error(w, req->id, DE_EP_ERR_NOT_FOUND, "no file %s", path);
            return;
        }
        if (len > AM_MAX_TEXT) {
            de_heap_allocator()->free(de_heap_allocator()->user, file, (size_t)len);
            de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "%s: file is over 1 MiB", path);
            return;
        }
        text = (const char *)file;
    }
    const u32 next = g_am.loaded ? 1u - g_am.cur : g_am.cur;
    de__mixer_desc *d = &g_am.desc[next];
    de_result r = de__mixer_parse(text, (size_t)len, d, g_am.err, sizeof g_am.err);
    if (file != NULL)
        de_heap_allocator()->free(de_heap_allocator()->user, file, (size_t)len);
    if (r != DE_OK) {
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "%s: %s", path, g_am.err);
        return;
    }
    de_bus handles[AM_MAX_BUSES];
    if (de__mixer_apply_buses(ed->e->audio, d, handles) != DE_OK) {
        de__ed_error(w, req->id, DE_EP_ERR_BUSY, "%s: the game's mixer has no room for its buses",
                     path);
        return;
    }
    memcpy(g_am.handles, handles, sizeof handles);
    g_am.cur = next;
    g_am.loaded = true;
    clear_live();
    for (u32 i = 0; i < AM_SUBS; ++i)
        memset(g_am.subs[i].acc, 0, sizeof g_am.subs[i].acc);
    push_mix(ed, 0);
    for (u32 i = 0; i < d->bus_count; ++i)
        g_am.names[i] = (de_ep_str){d->buses[i].name, (u32)strlen(d->buses[i].name)};
    const de_ep_audio_load_mixer out = {
        .buses = {g_am.names, d->bus_count},
        .effects = d->effect_total,
    };
    de_ep_write_response_audio_load_mixer(w, req->id, &out);
}

/* ---------- audio.setEffectParam ---------- */

static void h_effect_param(de__editor *ed, const de_ep_request *req, de_ep_arena *a,
                           mpack_writer_t *w) {
    (void)ed;
    DE__ED_PARAMS(audio_set_effect_param, de_ep_audio_effect_param_params, q);
    const char *bus = de__ed_cstr(a, q.bus);
    const char *param = de__ed_cstr(a, q.param);
    if (bus == NULL || param == NULL) {
        de__ed_error(w, req->id, DE_EP_ERR_BUSY, "audio.setEffectParam: out of memory");
        return;
    }
    de__mixer_desc *d = running();
    if (d == NULL) {
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "%s", no_mixer);
        return;
    }
    const int b = find_bus(d, bus);
    if (b < 0) {
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "no bus \"%s\"", bus);
        return;
    }
    if (q.effect >= d->buses[b].effect_count) {
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "bus %s has no effect %u", bus,
                     q.effect);
        return;
    }
    de__mixer_effect *e = &d->buses[b].effects[q.effect];
    u32 count = 0;
    const de__mixer_param_info *info = de__mixer_effect_params(e->kind, &count);
    u32 p = 0;
    while (p < count && strcmp(info[p].name, param) != 0)
        ++p;
    if (p == count) {
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "bus %s effect %u has no parameter \"%s\"",
                     bus, q.effect, param);
        return;
    }
    if (!isfinite(q.value)) {
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "%s: not a finite number", param);
        return;
    }
    if (q.value < info[p].min || q.value > info[p].max) {
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "%s %g is outside %g to %g", param,
                     (double)q.value, (double)info[p].min, (double)info[p].max);
        return;
    }
    e->params[p] = q.value; /* kept for the effect DSP (DENG-107); no file is written */
    const de_ep_empty out = {0};
    de_ep_write_response_audio_set_effect_param(w, req->id, &out);
}

/* ---------- audio.setBusState ---------- */

static void h_bus_state(de__editor *ed, const de_ep_request *req, de_ep_arena *a,
                        mpack_writer_t *w) {
    DE__ED_PARAMS(audio_set_bus_state, de_ep_audio_bus_state_params, q);
    const char *bus = de__ed_cstr(a, q.bus);
    if (bus == NULL) {
        de__ed_error(w, req->id, DE_EP_ERR_BUSY, "audio.setBusState: out of memory");
        return;
    }
    const de__mixer_desc *d = running();
    if (d == NULL) {
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "%s", no_mixer);
        return;
    }
    const int b = find_bus(d, bus);
    if (b < 0) {
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "no bus \"%s\"", bus);
        return;
    }
    if (q.has_solo)
        g_am.solo[b] = q.solo;
    if (q.has_mute)
        g_am.mute[b] = q.mute;
    for (u32 i = 0; i < d->bus_count; ++i)
        de_audio_bus_mute(ed->e->audio, g_am.handles[i], !audible(d, i));
    const de_ep_empty out = {0};
    de_ep_write_response_audio_set_bus_state(w, req->id, &out);
}

/* ---------- audio.previewSnapshot ---------- */

static void h_snapshot(de__editor *ed, const de_ep_request *req, de_ep_arena *a,
                       mpack_writer_t *w) {
    DE__ED_PARAMS(audio_preview_snapshot, de_ep_audio_snapshot_params, q);
    f32 fade = AM_DEFAULT_FADE;
    if (q.has_fade_seconds) {
        if (!(q.fade_seconds >= 0.0f && q.fade_seconds <= 60.0f)) { /* NaN fails too */
            de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "fadeSeconds is outside 0 to 60");
            return;
        }
        fade = q.fade_seconds;
    }
    const de__mixer_desc *d = running();
    if (d == NULL) {
        de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "%s", no_mixer);
        return;
    }
    int s = -1;
    if (q.has_name) {
        const char *name = de__ed_cstr(a, q.name);
        if (name == NULL) {
            de__ed_error(w, req->id, DE_EP_ERR_BUSY, "audio.previewSnapshot: out of memory");
            return;
        }
        for (u32 i = 0; i < d->snapshot_count && s < 0; ++i)
            if (strcmp(d->snapshots[i].name, name) == 0)
                s = (int)i;
        if (s < 0) {
            de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "no snapshot \"%s\"", name);
            return;
        }
    }
    g_am.snapshot = s;
    push_mix(ed, fade);
    const de_ep_empty out = {0};
    de_ep_write_response_audio_preview_snapshot(w, req->id, &out);
}

/* ---------- audio.meters.subscribe ---------- */

static void h_meters_subscribe(de__editor *ed, const de_ep_request *req, de_ep_arena *a,
                               mpack_writer_t *w) {
    (void)ed;
    DE__ED_PARAMS(audio_meters_subscribe, de_ep_audio_meters_subscribe_params, q);
    f32 rate = 20.0f;
    if (q.has_rate_hz) {
        if (!(q.rate_hz >= 1.0f && q.rate_hz <= 60.0f)) { /* NaN fails too */
            de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "rateHz %g is outside 1 to 60",
                         (double)q.rate_hz);
            return;
        }
        rate = q.rate_hz;
    }
    am_sub *s = NULL;
    for (u32 i = 0; i < AM_SUBS && s == NULL; ++i)
        if (g_am.subs[i].id == 0)
            s = &g_am.subs[i];
    if (s == NULL) {
        de__ed_error(w, req->id, DE_EP_ERR_BUSY, "too many audio meter subscriptions");
        return;
    }
    memset(s, 0, sizeof *s);
    s->id = AM_SUB_BASE + ++g_am.next_id;
    s->period_ns = (u64)(1e9 / (f64)rate);
    de_ep_subscribe_result r = {s->id};
    de_ep_write_response_audio_meters_subscribe(w, req->id, &r);
}

bool de__ed_audio_unsubscribe(u32 id) {
    for (u32 i = 0; i < AM_SUBS; ++i)
        if (id != 0 && g_am.subs[i].id == id) {
            memset(&g_am.subs[i], 0, sizeof g_am.subs[i]);
            return true;
        }
    return false;
}

/* Takes the mixer's meters into every subscription's accumulators. */
static void take_meters(de__editor *ed) {
    const de__mixer_desc *d = running();
    if (d == NULL || ed->e == NULL || ed->e->audio == NULL)
        return;
    for (u32 i = 0; i < d->bus_count; ++i) {
        de__audio_bus_meter m;
        if (!de__audio_bus_meter_take(ed->e->audio, g_am.handles[i], &m) || m.samples == 0)
            continue;
        for (u32 k = 0; k < AM_SUBS; ++k) {
            am_acc *acc = &g_am.subs[k].acc[i];
            if (g_am.subs[k].id == 0)
                continue;
            acc->peak = m.peak > acc->peak ? m.peak : acc->peak;
            acc->sum_squares += m.sum_squares;
            acc->samples += m.samples;
        }
    }
}

static f32 to_db(f64 v) {
    if (!(v > 1e-6))
        return AM_SILENCE_DB;
    const f32 db = (f32)(20.0 * log10(v));
    return db < AM_SILENCE_DB ? AM_SILENCE_DB : db;
}

bool de__ed_audio_meter_sample(de__editor *ed, u32 id, de_ep_audio_meter_sample *out) {
    am_sub *s = NULL;
    for (u32 i = 0; i < AM_SUBS && s == NULL; ++i)
        if (id != 0 && g_am.subs[i].id == id)
            s = &g_am.subs[i];
    if (s == NULL || ed->e == NULL || ed->e->audio == NULL)
        return false;
    take_meters(ed);
    memset(out, 0, sizeof *out);
    out->subscription = s->id;
    out->frame = de_audio_clock(ed->e->audio);
    const de__mixer_desc *d = running();
    const u32 n = d != NULL ? d->bus_count : 0;
    for (u32 i = 0; i < n; ++i) {
        am_acc *acc = &s->acc[i];
        de_ep_audio_bus_meter *m = &g_am.meters[i];
        m->bus = (de_ep_str){d->buses[i].name, (u32)strlen(d->buses[i].name)};
        m->peak_db = to_db(acc->peak);
        m->rms_db = to_db(acc->samples ? sqrt(acc->sum_squares / (f64)acc->samples) : 0.0);
        m->gain_reduction_db = 0.0f; /* no compressor, limiter or ducking DSP yet (DENG-109) */
        m->solo = g_am.solo[i];
        m->mute = g_am.mute[i];
        m->audible = audible(d, i);
        memset(acc, 0, sizeof *acc);
    }
    out->buses = (de_ep_list_audio_bus_meter){g_am.meters, n};
    if (d != NULL && g_am.snapshot >= 0) {
        const char *name = d->snapshots[g_am.snapshot].name;
        out->has_snapshot = true;
        out->snapshot = (de_ep_str){name, (u32)strlen(name)};
    }
    return true;
}

static void am_tick(de__editor *ed) {
    take_meters(ed);
    const u64 now = de_time_now_ns();
    for (u32 i = 0; i < AM_SUBS; ++i) {
        am_sub *s = &g_am.subs[i];
        if (s->id == 0 || (s->next_ns != 0 && now < s->next_ns))
            continue;
        /* Keep the cadence, but never send a burst after a stall. */
        s->next_ns = s->next_ns == 0 || now - s->next_ns > s->period_ns ? now + s->period_ns
                                                                        : s->next_ns + s->period_ns;
        de_ep_audio_meter_sample sample;
        if (!de__ed_audio_meter_sample(ed, s->id, &sample))
            continue;
        mpack_writer_t nw;
        const u64 seq = de__ed_note_begin(ed, &nw);
        de_ep_write_notify_audio_meters(&nw, seq, &sample);
        de__ed_send(ed, &nw, DE_EP_KIND_NOTIFICATION);
    }
}

/* Disconnect: drop the subscriptions and give the game back its base mix (the loaded buses and
 * volumes stay; solo, mute and the snapshot go). */
static void am_reset(de__editor *ed) {
    memset(g_am.subs, 0, sizeof g_am.subs);
    clear_live();
    if (ed->e != NULL && ed->e->audio != NULL)
        push_mix(ed, 0);
}

void de__ed_audio_mixer_register(de__editor *ed) {
    memset(&g_am, 0, sizeof g_am);
    g_am.snapshot = -1;
    if (ed->e == NULL || ed->e->audio == NULL)
        return; /* no mixer: the capability is not offered */
    de__ed_add_capability(ed, AM_CAP);
    de__ed_on(ed, DE_EP_METHOD_AUDIO_LOAD_MIXER, h_load);
    de__ed_on(ed, DE_EP_METHOD_AUDIO_SET_EFFECT_PARAM, h_effect_param);
    de__ed_on(ed, DE_EP_METHOD_AUDIO_SET_BUS_STATE, h_bus_state);
    de__ed_on(ed, DE_EP_METHOD_AUDIO_PREVIEW_SNAPSHOT, h_snapshot);
    de__ed_on(ed, DE_EP_METHOD_AUDIO_METERS_SUBSCRIBE, h_meters_subscribe);
    de__ed_on_tick(ed, am_tick);
    de__ed_on_reset(ed, am_reset);
}

#else
typedef int de__ed_audio_mixer_unused; /* ISO C: a translation unit is never empty */
#endif /* DE_HAS_AUDIO */
