/* ios_fake.m: a fake audio interruption for the simulator smoke test (DENG-892). The simulator
 * cannot ring, so audio_tone --interrupt posts the notification iOS posts for a call. */
#import <AVFoundation/AVFoundation.h>

void tone_post_fake_interruption(int began);

void tone_post_fake_interruption(int began) {
    @autoreleasepool {
        NSDictionary *info = @{
            AVAudioSessionInterruptionTypeKey :
                @(began ? AVAudioSessionInterruptionTypeBegan : AVAudioSessionInterruptionTypeEnded)
        };
        [[NSNotificationCenter defaultCenter]
            postNotificationName:AVAudioSessionInterruptionNotification
                          object:[AVAudioSession sharedInstance]
                        userInfo:info];
    }
}
