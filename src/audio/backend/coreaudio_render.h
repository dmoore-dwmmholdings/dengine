/* coreaudio_render.h: the Core Audio parts shared by the macOS HAL backend (coreaudio.c) and the
 * iOS RemoteIO backend (coreaudio_ios.c) (DENG-892). AudioToolbox only: no HAL (CoreAudio.h)
 * types, so the header builds for iOS too. */
#ifndef DE_AUDIO_COREAUDIO_RENDER_H
#define DE_AUDIO_COREAUDIO_RENDER_H
#include "audio/audio_internal.h"
#include <AudioToolbox/AudioToolbox.h>

/** The channel layout tag of an interleaved stream of `channels` channels. */
AudioChannelLayoutTag de__ca_layout(u32 channels);
/** The 32-bit float interleaved stream format both backends ask the output unit for. */
AudioStreamBasicDescription de__ca_format(u32 sample_rate, u32 channels);
/** The body of every Core Audio render callback (real-time): sets up the thread's FP environment
 * once, enters the real-time guard, renders through `desc->render` when `buffers` is one
 * interleaved buffer of the stream's layout and size (else writes silence), and counts the
 * callback and the rendered frames. */
void de__ca_render_into(const de__audio_stream_desc *desc, de_atomic_u64 *callbacks,
                        de_atomic_u64 *rendered, UInt32 frames, AudioBufferList *buffers);
#endif
