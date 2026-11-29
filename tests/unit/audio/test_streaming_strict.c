#include "streaming_playback.h"
/* DENG-906/910: strict zero-underrun streaming. Release/Shipping only, label bench, run on an
 * idle host. The default audio_streaming tests allow a small underrun budget under host load. */
TEST(audio_streaming_strict, opus_sixty_seconds_at_eight_times) {
    streaming_playback(true, false, STREAMING_STRICT_SPEED, 0);
}
TEST(audio_streaming_strict, vorbis_sixty_seconds_at_eight_times) {
    streaming_playback(false, false, STREAMING_STRICT_SPEED, 0);
}
TEST(audio_streaming_strict, opus_sixty_seconds_realtime) {
    streaming_playback(true, false, 1u, 0);
}
TEST(audio_streaming_strict, vorbis_sixty_seconds_realtime) {
    streaming_playback(false, false, 1u, 0);
}
TEST(audio_streaming_strict, opus_loop_points_without_underrun) {
    streaming_playback(true, true, STREAMING_LOADED_SPEED, 0);
}
TEST(audio_streaming_strict, vorbis_loop_points_without_underrun) {
    streaming_playback(false, true, STREAMING_LOADED_SPEED, 0);
}
