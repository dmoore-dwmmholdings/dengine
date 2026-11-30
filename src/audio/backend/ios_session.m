/* ios_session.m: the AVAudioSession of iOS and iPadOS (DENG-892). Built with ARC.
 *
 * The device manager (session.c) calls activate before it starts the output and deactivate after
 * it stops it, under its mutex, on the control thread or the main thread. The notifications below
 * arrive on whatever thread the OS posts them; each one only maps to a de__audio_session_input
 * and calls the device manager's `input` (a lock-free push and a semaphore post).
 *
 *   AVAudioSessionInterruptionNotification      began / ended    -> INTERRUPTION_BEGAN / _ENDED
 *   AVAudioSessionRouteChangeNotification       old device gone  -> ROUTE_LOST
 *                                               new device       -> ROUTE_ADDED
 *   AVAudioSessionMediaServicesWereResetNotification             -> MEDIA_RESET
 *
 * Category and silent switch (see de_audio_session_category):
 *   DE_AUDIO_SESSION_AMBIENT       AVAudioSessionCategoryAmbient: mixes; silenced by the switch
 *   DE_AUDIO_SESSION_SOLO_AMBIENT  AVAudioSessionCategorySoloAmbient: solo; silenced by the switch
 *   DE_AUDIO_SESSION_PLAYBACK      AVAudioSessionCategoryPlayback: plays with the switch on; solo
 *                                  unless mix_with_others
 * (AVAudioSessionCategoryOptionMixWithOthers)
 */
#include "audio/backend.h"
#include "platform/de_atomic.h"
#include <dengine/de_platform.h>

#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>

#include <string.h>

@interface DEAudioSession : NSObject {
  @public
    de__audio_session_create_desc desc;
    de_log_category log;
    de_atomic_u32 closing;
    de_atomic_u32 in_flight;
}
@property(nonatomic, strong) NSMutableArray *observers;
@end

@implementation DEAudioSession
@end

static void session_input(DEAudioSession *s, u32 input) {
    de_atomic_fetch_add_u32(&s->in_flight, 1, DE_ATOMIC_ACQ_REL);
    if (de_atomic_load_u32(&s->closing, DE_ATOMIC_ACQUIRE) == 0)
        s->desc.input(s->desc.user, input);
    de_atomic_fetch_sub_u32(&s->in_flight, 1, DE_ATOMIC_ACQ_REL);
}

static void observe(DEAudioSession *s, NSNotificationName name, void (^block)(NSNotification *)) {
    id token = [[NSNotificationCenter defaultCenter] addObserverForName:name
                                                                 object:nil
                                                                  queue:nil
                                                             usingBlock:block];
    [s.observers addObject:token];
}

static de_result session_create(const de__audio_session_create_desc *desc, void **out) {
    @autoreleasepool {
        *out = NULL;
        DEAudioSession *s = [[DEAudioSession alloc] init];
        if (s == nil)
            return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "AVAudioSession wrapper");
        s->desc = *desc;
        s->log = de_log_register_category("audio", DE_LOG_INFO);
        de_atomic_init_u32(&s->closing, 0);
        de_atomic_init_u32(&s->in_flight, 0);
        s.observers = [NSMutableArray array];
        __weak DEAudioSession *weak = s;
        observe(s, AVAudioSessionInterruptionNotification, ^(NSNotification *n) {
          DEAudioSession *self_ = weak;
          if (self_ == nil)
              return;
          NSNumber *type = n.userInfo[AVAudioSessionInterruptionTypeKey];
          const bool began =
              type != nil && type.unsignedIntegerValue == AVAudioSessionInterruptionTypeBegan;
          session_input(self_, began ? DE__AS_INTERRUPTION_BEGAN : DE__AS_INTERRUPTION_ENDED);
        });
        observe(s, AVAudioSessionRouteChangeNotification, ^(NSNotification *n) {
          DEAudioSession *self_ = weak;
          if (self_ == nil)
              return;
          NSNumber *reason = n.userInfo[AVAudioSessionRouteChangeReasonKey];
          switch (reason != nil ? reason.unsignedIntegerValue : 0) {
          case AVAudioSessionRouteChangeReasonOldDeviceUnavailable:
              session_input(self_, DE__AS_ROUTE_LOST);
              break;
          case AVAudioSessionRouteChangeReasonNewDeviceAvailable:
              session_input(self_, DE__AS_ROUTE_ADDED);
              break;
          default: /* category changes, overrides, wake from sleep: RemoteIO follows */
              break;
          }
        });
        observe(s, AVAudioSessionMediaServicesWereResetNotification, ^(NSNotification *n) {
          (void)n;
          DEAudioSession *self_ = weak;
          if (self_ != nil)
              session_input(self_, DE__AS_MEDIA_RESET);
        });
        *out = (__bridge_retained void *)s;
        return DE_OK;
    }
}

static void session_destroy(void *handle) {
    @autoreleasepool {
        DEAudioSession *s = (__bridge_transfer DEAudioSession *)handle;
        de_atomic_store_u32(&s->closing, 1, DE_ATOMIC_RELEASE);
        for (id token in s.observers)
            [[NSNotificationCenter defaultCenter] removeObserver:token];
        [s.observers removeAllObjects];
        /* A notification block that began before the removal may still run. */
        while (de_atomic_load_u32(&s->in_flight, DE_ATOMIC_ACQUIRE) != 0)
            de_sleep_ns(100000);
    }
}

static AVAudioSessionCategory category_of(de_audio_session_category c) {
    switch (c) {
    case DE_AUDIO_SESSION_SOLO_AMBIENT:
        return AVAudioSessionCategorySoloAmbient;
    case DE_AUDIO_SESSION_PLAYBACK:
        return AVAudioSessionCategoryPlayback;
    case DE_AUDIO_SESSION_AMBIENT:
    default:
        return AVAudioSessionCategoryAmbient;
    }
}

static AVAudioSessionMode mode_of(de_audio_session_mode m) {
    switch (m) {
    case DE_AUDIO_SESSION_MODE_MOVIE_PLAYBACK:
        return AVAudioSessionModeMoviePlayback;
    case DE_AUDIO_SESSION_MODE_SPOKEN_AUDIO:
        return AVAudioSessionModeSpokenAudio;
    case DE_AUDIO_SESSION_MODE_DEFAULT:
    default:
        return AVAudioSessionModeDefault;
    }
}

static de_result session_activate(void *handle) {
    @autoreleasepool {
        DEAudioSession *s = (__bridge DEAudioSession *)handle;
        AVAudioSession *av = [AVAudioSession sharedInstance];
        const de_audio_session_desc *c = &s->desc.config;
        AVAudioSessionCategoryOptions options = 0;
        if (c->category == DE_AUDIO_SESSION_PLAYBACK && c->mix_with_others)
            options |= AVAudioSessionCategoryOptionMixWithOthers;
        NSError *err = nil;
        if (![av setCategory:category_of(c->category)
                        mode:mode_of(c->mode)
                     options:options
                       error:&err])
            return DE_FAIL(DE_ERR_IO, "AVAudioSession: setCategory failed: %s",
                           err.localizedDescription.UTF8String);
        /* Preferences only: the OS may pick other values; RemoteIO converts. */
        if (s->desc.sample_rate != 0)
            [av setPreferredSampleRate:(double)s->desc.sample_rate error:nil];
        if (s->desc.sample_rate != 0 && s->desc.block_frames != 0)
            [av setPreferredIOBufferDuration:(double)s->desc.block_frames /
                                             (double)s->desc.sample_rate
                                       error:nil];
        err = nil;
        if (![av setActive:YES error:&err])
            return DE_FAIL(DE_ERR_BUSY, "AVAudioSession: setActive failed: %s",
                           err.localizedDescription.UTF8String);
        NSString *route = @"?";
        AVAudioSessionPortDescription *port = av.currentRoute.outputs.firstObject;
        if (port != nil)
            route = port.portType;
        DE_INFO(s->log,
                "audio: session active (%s, mode %s%s, %.0f Hz, IO buffer %.1f ms, route %s, "
                "other audio %s)",
                category_of(c->category).UTF8String, mode_of(c->mode).UTF8String,
                (options & AVAudioSessionCategoryOptionMixWithOthers) ? ", mixing" : "",
                av.sampleRate, av.IOBufferDuration * 1000.0, route.UTF8String,
                av.otherAudioPlaying ? "playing" : "silent");
        return DE_OK;
    }
}

static void session_deactivate(void *handle) {
    @autoreleasepool {
        DEAudioSession *s = (__bridge DEAudioSession *)handle;
        NSError *err = nil;
        /* Other apps' audio (music) may resume after us. */
        if (![[AVAudioSession sharedInstance]
                  setActive:NO
                withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                      error:&err])
            DE_WARN(s->log, "audio: AVAudioSession setActive:NO failed: %s",
                    err.localizedDescription.UTF8String);
        else
            DE_INFO(s->log, "audio: session inactive");
    }
}

const de__audio_session_ops de__audio_session_ios = {
    "avaudiosession", session_create, session_destroy, session_activate, session_deactivate};
