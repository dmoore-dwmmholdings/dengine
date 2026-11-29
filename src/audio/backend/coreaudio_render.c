/* coreaudio_render.c: the render path shared by the macOS and iOS Core Audio backends (DENG-892;
 * moved from coreaudio.c, DENG-311). Core Audio owns the callback threads: only the ring copy
 * and atomic counters run there. */
#include "audio/backend/coreaudio_render.h"
#include "core/de_compiler.h"
#include <string.h>

AudioChannelLayoutTag de__ca_layout(u32 channels) {
    switch (channels) {
    case 1:
        return kAudioChannelLayoutTag_Mono;
    case 2:
        return kAudioChannelLayoutTag_Stereo;
    case 6:
        return kAudioChannelLayoutTag_MPEG_5_1_A;
    case 8:
        return kAudioChannelLayoutTag_MPEG_7_1_C;
    default:
        return kAudioChannelLayoutTag_Unknown | channels;
    }
}

AudioStreamBasicDescription de__ca_format(u32 sample_rate, u32 channels) {
    AudioStreamBasicDescription format;
    memset(&format, 0, sizeof format);
    format.mSampleRate = sample_rate;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
    format.mBytesPerPacket = format.mBytesPerFrame = channels * (UInt32)sizeof(f32);
    format.mFramesPerPacket = 1;
    format.mChannelsPerFrame = channels;
    format.mBitsPerChannel = 32;
    return format;
}

void de__ca_render_into(const de__audio_stream_desc *desc, de_atomic_u64 *callbacks,
                        de_atomic_u64 *rendered, UInt32 frames, AudioBufferList *buffers) {
    /* This is OS-owned, so establish the engine FP environment on each callback thread. */
    static DE_THREAD_LOCAL bool initialized;
    if (!initialized) {
        de_fp_env_init_thread();
        initialized = true;
    }
    de__rt_guard_enter();
    if (buffers && buffers->mNumberBuffers == 1 && buffers->mBuffers[0].mData &&
        buffers->mBuffers[0].mNumberChannels == desc->channels &&
        (u64)frames * desc->channels * sizeof(f32) <= buffers->mBuffers[0].mDataByteSize) {
        desc->render(desc->user, buffers->mBuffers[0].mData, frames);
        de_atomic_fetch_add_u64(rendered, frames, DE_ATOMIC_RELAXED);
    } else if (buffers) {
        for (UInt32 i = 0; i < buffers->mNumberBuffers; ++i)
            if (buffers->mBuffers[i].mData)
                memset(buffers->mBuffers[i].mData, 0, buffers->mBuffers[i].mDataByteSize);
    }
    de_atomic_fetch_add_u64(callbacks, 1, DE_ATOMIC_RELAXED);
    de__rt_guard_leave();
}
