/* coreaudio_ios.c: the Core Audio backend on iOS and iPadOS (DENG-892).
 *
 * macOS opens the HAL output unit (coreaudio.c). iOS has no HAL: the output is the RemoteIO
 * audio unit, which plays to whatever route the audio session has (speaker, headphones,
 * Bluetooth, AirPlay). Both use the same render body (coreaudio_render.c), the same 32-bit float
 * interleaved format and the same backend kind (DE_AUDIO_COREAUDIO). The OS picks the route, so
 * there is one device ("system"); route changes need no reopen, because RemoteIO follows them.
 * The AVAudioSession (ios_session.m) is set up and activated by the device manager before a
 * stream starts (session.c); a media services reset reopens the stream through STREAM_LOST.
 *
 * Core Audio owns the callback thread: only the ring copy and atomic counters run there. */
#include "audio/backend/coreaudio_render.h"

#include <stdio.h>
#include <string.h>

#define DE__IOS_MAX_FRAMES_PER_SLICE 4096u
#define DE__IOS_DEVICE_ID            "system"

typedef struct de__ios_audio {
    de_allocator alloc;
    de__audio_notify_fn notify;
    void *notify_user;
    de_log_category log;
} de__ios_audio;

typedef struct de__ios_stream {
    de__audio_stream base;
    de__ios_audio *backend;
    de__audio_stream_desc desc;
    AudioUnit unit;
    bool initialized, started;
    de_atomic_u64 callbacks, frames;
} de__ios_stream;

static OSStatus ios_render(void *user, AudioUnitRenderActionFlags *flags,
                           const AudioTimeStamp *time, UInt32 bus, UInt32 frames,
                           AudioBufferList *buffers) {
    (void)flags;
    (void)time;
    (void)bus;
    de__ios_stream *s = user;
    de__ca_render_into(&s->desc, &s->callbacks, &s->frames, frames, buffers);
    return noErr;
}

static de_result ios_create(const de__audio_backend_desc *d, void **out) {
    *out = NULL;
    de__ios_audio *b = DE_NEW(d->allocator, de__ios_audio, DE_MEM_AUDIO);
    if (!b)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "Core Audio (iOS) backend");
    memset(b, 0, sizeof *b);
    b->alloc = *d->allocator;
    b->notify = d->notify;
    b->notify_user = d->notify_user;
    b->log = de_log_register_category("audio", DE_LOG_INFO);
    AudioComponentDescription component = {kAudioUnitType_Output, kAudioUnitSubType_RemoteIO,
                                           kAudioUnitManufacturer_Apple, 0, 0};
    if (AudioComponentFindNext(NULL, &component) == NULL) {
        DE_FREE(&b->alloc, b, sizeof *b);
        return DE_FAIL(DE_ERR_UNSUPPORTED, "Core Audio: no RemoteIO unit");
    }
    *out = b;
    return DE_OK;
}

static void ios_destroy(void *backend) {
    de__ios_audio *b = backend;
    DE_FREE(&b->alloc, b, sizeof *b);
}

static u32 ios_enumerate(void *backend, de_audio_device_info *out, u32 max) {
    (void)backend;
    if (out != NULL && max > 0) {
        memset(&out[0], 0, sizeof out[0]);
        snprintf(out[0].name, sizeof out[0].name, "%s", "System audio route");
        snprintf(out[0].id, sizeof out[0].id, "%s", DE__IOS_DEVICE_ID);
        out[0].channels = 2;
        out[0].is_default = true;
    }
    return 1;
}

static void ios_stop(de__audio_stream *base) {
    de__ios_stream *s = (de__ios_stream *)base;
    if (s->started) {
        AudioOutputUnitStop(s->unit); /* synchronous: no render call runs afterwards */
        s->started = false;
        DE_INFO(s->backend->log, "audio: RemoteIO stopped (%llu callbacks, %llu frames so far)",
                (unsigned long long)de_atomic_load_u64(&s->callbacks, DE_ATOMIC_RELAXED),
                (unsigned long long)de_atomic_load_u64(&s->frames, DE_ATOMIC_RELAXED));
    }
}

static void ios_close(de__audio_stream *base) {
    de__ios_stream *s = (de__ios_stream *)base;
    ios_stop(base);
    if (s->initialized)
        AudioUnitUninitialize(s->unit);
    if (s->unit)
        AudioComponentInstanceDispose(s->unit);
    DE_INFO(s->backend->log, "audio: RemoteIO closed (%llu callbacks, %llu frames)",
            (unsigned long long)de_atomic_load_u64(&s->callbacks, DE_ATOMIC_RELAXED),
            (unsigned long long)de_atomic_load_u64(&s->frames, DE_ATOMIC_RELAXED));
    DE_FREE(&s->backend->alloc, s, sizeof *s);
}

static de_result ios_open(void *backend, const char *id, const de__audio_stream_desc *desc,
                          de__audio_stream **out) {
    *out = NULL;
    de__ios_audio *b = backend;
    if (id != NULL && id[0] != '\0' && strcmp(id, DE__IOS_DEVICE_ID) != 0)
        return DE_FAIL(DE_ERR_NOT_FOUND, "Core Audio (iOS): no device '%s'", id);
    if (!desc || !desc->render || !desc->sample_rate || !desc->channels || desc->channels > 8)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "Core Audio (iOS): unsupported stream");
    de__ios_stream *s = DE_NEW(&b->alloc, de__ios_stream, DE_MEM_AUDIO);
    if (!s)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "Core Audio (iOS) stream");
    memset(s, 0, sizeof *s);
    s->base.vt = &de__audio_backend_coreaudio;
    s->base.backend = b;
    s->backend = b;
    s->desc = *desc;
    de_atomic_init_u64(&s->callbacks, 0);
    de_atomic_init_u64(&s->frames, 0);

    AudioComponentDescription component = {kAudioUnitType_Output, kAudioUnitSubType_RemoteIO,
                                           kAudioUnitManufacturer_Apple, 0, 0};
    AudioComponent c = AudioComponentFindNext(NULL, &component);
    OSStatus status =
        c ? AudioComponentInstanceNew(c, &s->unit) : kAudioUnitErr_FailedInitialization;
    UInt32 enabled = 1, disabled = 0;
    if (status == noErr) /* bus 0 is the output (speaker side); bus 1, the microphone, stays off */
        status = AudioUnitSetProperty(s->unit, kAudioOutputUnitProperty_EnableIO,
                                      kAudioUnitScope_Output, 0, &enabled, sizeof enabled);
    if (status == noErr)
        status = AudioUnitSetProperty(s->unit, kAudioOutputUnitProperty_EnableIO,
                                      kAudioUnitScope_Input, 1, &disabled, sizeof disabled);
    AudioStreamBasicDescription format = de__ca_format(desc->sample_rate, desc->channels);
    if (status == noErr) /* the unit converts to the hardware rate and layout */
        status = AudioUnitSetProperty(s->unit, kAudioUnitProperty_StreamFormat,
                                      kAudioUnitScope_Input, 0, &format, sizeof format);
    /* The screen lock can raise the slice to 4096 frames; the render path takes any count. */
    UInt32 max_frames = DE__IOS_MAX_FRAMES_PER_SLICE;
    if (status == noErr)
        status = AudioUnitSetProperty(s->unit, kAudioUnitProperty_MaximumFramesPerSlice,
                                      kAudioUnitScope_Global, 0, &max_frames, sizeof max_frames);
    AURenderCallbackStruct callback = {ios_render, s};
    if (status == noErr)
        status = AudioUnitSetProperty(s->unit, kAudioUnitProperty_SetRenderCallback,
                                      kAudioUnitScope_Input, 0, &callback, sizeof callback);
    if (status == noErr) {
        status = AudioUnitInitialize(s->unit);
        s->initialized = status == noErr;
    }
    if (status != noErr) {
        ios_close(&s->base);
        return DE_FAIL(DE_ERR_UNSUPPORTED, "Core Audio (iOS): RemoteIO setup failed (%d)",
                       (int)status);
    }
    DE_INFO(b->log, "audio: RemoteIO opened (%u Hz, %u channels, float32 interleaved)",
            desc->sample_rate, desc->channels);
    *out = &s->base;
    return DE_OK;
}

static de_result ios_start(de__audio_stream *base) {
    de__ios_stream *s = (de__ios_stream *)base;
    if (s->started)
        return DE_OK;
    OSStatus status = AudioOutputUnitStart(s->unit);
    s->started = status == noErr;
    if (status != noErr)
        return DE_FAIL(DE_ERR_IO, "Core Audio (iOS): RemoteIO start failed (%d)", (int)status);
    DE_INFO(s->backend->log, "audio: RemoteIO started");
    return DE_OK;
}

const de__audio_backend_vtbl de__audio_backend_coreaudio = {
    "coreaudio", DE_AUDIO_COREAUDIO, ios_create, ios_destroy, ios_enumerate,
    ios_open,    ios_start,          ios_stop,   ios_close,   NULL};
