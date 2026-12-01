/* editor_audio_spatial.c: audio.spatial (DENG-1224; DIDE protocol 1.39, DIDE-136).
 *
 * Offered only when the build has audio and the game created a mixer (de_engine.audio), like
 * audio.preview and audio.mixer. The audioSource and reverbZone gizmo tools live in
 * editor_gizmo.c; this file adds audio.voices.subscribe and its topic audio.voices.
 *
 * A sample lists the audio.preview voices (priority 255, 0 dB, no entity) and, in Play and
 * Simulate, one row per DeAudioSource with a sound: voice 0x80000000 | entity index, priority 128,
 * the distance to the first active DeAudioListener (the world origin when there is none) and
 * the gain of its attenuation model times its volume in dB (-120 is silence). A source past its
 * max distance is virtual. Rows are sorted loudest first (then by voice), and rows past the
 * engine's real-voice budget are virtual too. This is DIDE's mock-engine model: the runtime
 * does not play DeAudioSource voices yet (DENG-110), so the rows are what it would play.
 */
#if defined(_WIN32)
#define _CRT_SECURE_NO_WARNINGS /* snprintf */
#endif
#include "host/editor/editor_internal.h"

#if DE_HAS_AUDIO

#include "audio/audio_preview.h"
#include "audio/spatial/spatial_internal.h"
#include <dengine/de_audio.h>
#include <dengine/de_ecs.h>
#include <dengine/de_platform.h>
#include <math.h>
#include <string.h>

#define VS_CAP          "audio.spatial"
#define VS_SUBS         4u
#define VS_SUB_BASE     0x50000u /* ids: ... input 0x30000+, meters 0x40000+ */
#define VS_MAX_ROWS     1024u
#define VS_MAX_PREVIEWS 64u
#define VS_MAX_REAL     32u /* the mock's real-voice budget */
#define VS_SILENCE_DB   -120.0f
#define VS_WORLD_VOICE  0x80000000u

typedef struct vs_sub {
    u32 id; /* 0: free */
    u64 period_ns;
    u64 next_ns; /* 0: the first tick sends */
} vs_sub;

static struct {
    vs_sub subs[VS_SUBS];
    u32 next_id;
    de_ep_audio_voice_row rows[VS_MAX_ROWS];
    u32 row_count;
    bool truncated;
} g_vs;

static de_world *world_of(de__editor *ed) {
    return ed->e != NULL ? ed->e->world : NULL;
}

/* An audio component of the world, registered on first use (the world may be replaced). */
static de_component comp_id(de_world *w, const char *name) {
    if (w == NULL)
        return (de_component){0};
    de_component c = de_component_find(w, name);
    if (!DE_HANDLE_VALID(c) && de_audio_register_components(w) == DE_OK)
        c = de_component_find(w, name);
    return c;
}

static de_ep_str str_of(const char *s) {
    return (de_ep_str){s, (u32)strlen(s)};
}

static f32 to_db(f32 gain) {
    if (!(gain > 0.0f))
        return VS_SILENCE_DB;
    const f32 db = 20.0f * log10f(gain);
    return db < VS_SILENCE_DB ? VS_SILENCE_DB : db;
}

/* The world position of `e`: its global transform, else its local one. */
static bool position_of(de_world *w, de_entity e, de_dvec3 *out) {
    const de_builtin_component_ids b = de_builtin_components(w);
    const de_transform *t = de_entity_get_const(w, e, b.global_transform);
    if (t == NULL)
        t = de_entity_get_const(w, e, b.transform);
    if (t == NULL)
        return false;
    *out = t->position;
    return true;
}

typedef struct vs_listener {
    de_component comp;
    bool found;
    de_entity e;
} vs_listener;

static void find_listener(const de_query_chunk *c, void *user) {
    vs_listener *l = user;
    const DeAudioListener *rows = c->columns[0];
    for (u32 i = 0; i < c->count && !l->found; ++i)
        if (rows[i].active) {
            l->found = true;
            l->e = c->entities[i];
        }
}

typedef struct vs_walk {
    de__editor *ed;
    de_world *w;
    bool has_listener;
    de_dvec3 listener;
} vs_walk;

static void add_source(const de_query_chunk *c, void *user) {
    vs_walk *k = user;
    const DeAudioSource *src = c->columns[0];
    for (u32 i = 0; i < c->count; ++i) {
        const DeAudioSource *s = &src[i];
        if (s->sound.id == 0)
            continue;
        if (g_vs.row_count >= VS_MAX_ROWS) {
            g_vs.truncated = true;
            return;
        }
        const de_entity e = c->entities[i];
        de_dvec3 p = {0, 0, 0};
        (void)position_of(k->w, e, &p); /* no transform: at the origin */
        const de_dvec3 l = k->has_listener ? k->listener : (de_dvec3){0, 0, 0};
        const f64 dx = p.x - l.x, dy = p.y - l.y, dz = p.z - l.z;
        const f32 dist = (f32)sqrt(dx * dx + dy * dy + dz * dz);
        const de__audio_atten at = de__audio_attenuate(s, dist);
        const char *sound = de__ed_asset_path(k->ed, s->sound.id);
        const char *bus = de__audio_bus_name(k->ed->e->audio, s->bus);
        g_vs.rows[g_vs.row_count++] = (de_ep_audio_voice_row){
            .voice = VS_WORLD_VOICE | (u32)(e.bits & 0x7fffffffu),
            .sound = str_of(sound != NULL ? sound : ""),
            .bus = str_of(bus != NULL ? bus : "master"),
            .priority = 128,
            .virtualized = dist > s->max_distance,
            .has_entity = true,
            .entity = e.bits,
            .has_distance = true,
            .distance = dist,
            .gain_db = to_db(at.gain * s->volume),
        };
    }
}

static void add_world_rows(de__editor *ed) {
    de_world *w = world_of(ed);
    const de_component sc = comp_id(w, "DeAudioSource");
    const de_component lc = comp_id(w, "DeAudioListener");
    if (!DE_HANDLE_VALID(sc))
        return;
    vs_walk k = {.ed = ed, .w = w};
    if (DE_HANDLE_VALID(lc)) {
        vs_listener l = {.comp = lc};
        const de_query_term lt[1] = {{lc, DE_READ}};
        const de_query_desc ld = {lt, 1, NULL, 0};
        const de_query lq = de_query_create(w, &ld);
        if (DE_HANDLE_VALID(lq)) {
            de_query_each(w, lq, find_listener, &l);
            de_query_destroy(w, lq);
        }
        k.has_listener = l.found && position_of(w, l.e, &k.listener);
    }
    const de_query_term st[1] = {{sc, DE_READ}};
    const de_query_desc sd = {st, 1, NULL, 0};
    const de_query sq = de_query_create(w, &sd);
    if (!DE_HANDLE_VALID(sq))
        return;
    de_query_each(w, sq, add_source, &k);
    de_query_destroy(w, sq);
}

/* Loudest first, then by voice id. */
static bool row_before(const de_ep_audio_voice_row *a, const de_ep_audio_voice_row *b) {
    if (a->gain_db != b->gain_db)
        return a->gain_db > b->gain_db;
    return a->voice < b->voice;
}

static void sort_rows(de_ep_audio_voice_row *r, u32 n) {
    for (u32 i = 1; i < n; ++i) {
        const de_ep_audio_voice_row v = r[i];
        u32 j = i;
        for (; j > 0 && row_before(&v, &r[j - 1]); --j)
            r[j] = r[j - 1];
        r[j] = v;
    }
}

bool de__ed_audio_voices_sample(de__editor *ed, u32 id, de_ep_audio_voice_sample *out) {
    vs_sub *s = NULL;
    for (u32 i = 0; i < VS_SUBS && s == NULL; ++i)
        if (id != 0 && g_vs.subs[i].id == id)
            s = &g_vs.subs[i];
    if (s == NULL || ed->e == NULL || ed->e->audio == NULL)
        return false;
    g_vs.row_count = 0;
    g_vs.truncated = false;

    de__ed_audio_voice_ref pv[VS_MAX_PREVIEWS];
    const u32 np = de__ed_audio_previews(ed, pv, VS_MAX_PREVIEWS);
    for (u32 i = 0; i < np; ++i)
        g_vs.rows[g_vs.row_count++] = (de_ep_audio_voice_row){
            .voice = pv[i].voice,
            .sound = str_of(pv[i].sound),
            .bus = str_of(pv[i].bus),
            .priority = 255,
            .gain_db = 0.0f,
        };
    if (ed->mode == DE_EP_WORLD_MODE_PLAY || ed->mode == DE_EP_WORLD_MODE_SIMULATE) {
        const u32 first = g_vs.row_count;
        add_world_rows(ed);
        sort_rows(g_vs.rows + first, g_vs.row_count - first);
    }
    sort_rows(g_vs.rows, g_vs.row_count);

    u32 real = 0, virt = 0;
    for (u32 i = 0; i < g_vs.row_count; ++i) {
        de_ep_audio_voice_row *r = &g_vs.rows[i];
        if (!r->virtualized && real >= VS_MAX_REAL)
            r->virtualized = true;
        if (r->virtualized)
            ++virt;
        else
            ++real;
    }
    memset(out, 0, sizeof *out);
    out->subscription = s->id;
    out->frame = de_audio_clock(ed->e->audio);
    out->active = real;
    out->virtualized = virt;
    out->voices = (de_ep_list_audio_voice_row){g_vs.rows, g_vs.row_count};
    return true;
}

static void h_voices_subscribe(de__editor *ed, const de_ep_request *req, de_ep_arena *a,
                               mpack_writer_t *w) {
    (void)ed;
    DE__ED_PARAMS(audio_voices_subscribe, de_ep_audio_voices_subscribe_params, q);
    f32 rate = 10.0f;
    if (q.has_rate_hz) {
        if (!(q.rate_hz >= 1.0f && q.rate_hz <= 60.0f)) { /* NaN fails too */
            de__ed_error(w, req->id, DE_EP_ERR_INVALID_PARAMS, "rateHz %g is outside 1 to 60",
                         (double)q.rate_hz);
            return;
        }
        rate = q.rate_hz;
    }
    vs_sub *s = NULL;
    for (u32 i = 0; i < VS_SUBS && s == NULL; ++i)
        if (g_vs.subs[i].id == 0)
            s = &g_vs.subs[i];
    if (s == NULL) {
        de__ed_error(w, req->id, DE_EP_ERR_BUSY, "too many audio voice subscriptions");
        return;
    }
    memset(s, 0, sizeof *s);
    s->id = VS_SUB_BASE + ++g_vs.next_id;
    s->period_ns = (u64)(1e9 / (f64)rate);
    de_ep_subscribe_result r = {s->id};
    de_ep_write_response_audio_voices_subscribe(w, req->id, &r);
}

bool de__ed_audio_voices_unsubscribe(u32 id) {
    for (u32 i = 0; i < VS_SUBS; ++i)
        if (id != 0 && g_vs.subs[i].id == id) {
            memset(&g_vs.subs[i], 0, sizeof g_vs.subs[i]);
            return true;
        }
    return false;
}

static void vs_tick(de__editor *ed) {
    const u64 now = de_time_now_ns();
    for (u32 i = 0; i < VS_SUBS; ++i) {
        vs_sub *s = &g_vs.subs[i];
        if (s->id == 0 || (s->next_ns != 0 && now < s->next_ns))
            continue;
        /* Keep the cadence, but never send a burst after a stall. */
        s->next_ns = s->next_ns == 0 || now - s->next_ns > s->period_ns ? now + s->period_ns
                                                                        : s->next_ns + s->period_ns;
        de_ep_audio_voice_sample sample;
        if (!de__ed_audio_voices_sample(ed, s->id, &sample))
            continue;
        mpack_writer_t nw;
        const u64 seq = de__ed_note_begin(ed, &nw);
        de_ep_write_notify_audio_voices(&nw, seq, &sample);
        de__ed_send(ed, &nw, DE_EP_KIND_NOTIFICATION);
    }
}

static void vs_reset(de__editor *ed) {
    (void)ed;
    memset(g_vs.subs, 0, sizeof g_vs.subs);
}

void de__ed_audio_spatial_register(de__editor *ed) {
    memset(&g_vs, 0, sizeof g_vs);
    if (ed->e == NULL || ed->e->audio == NULL)
        return; /* no mixer: the capability is not offered */
    if (world_of(ed) != NULL)
        (void)de_audio_register_components(world_of(ed)); /* the gizmo tools find them by name */
    de__ed_add_capability(ed, VS_CAP);
    de__ed_on(ed, DE_EP_METHOD_AUDIO_VOICES_SUBSCRIBE, h_voices_subscribe);
    de__ed_on_tick(ed, vs_tick);
    de__ed_on_reset(ed, vs_reset);
}

#else
typedef int de__ed_audio_spatial_unused; /* ISO C: a translation unit is never empty */
#endif /* DE_HAS_AUDIO */
