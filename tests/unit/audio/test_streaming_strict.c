#include "streaming_playback.h"
/* DENG-906: strict 8x streaming pace. Release/Shipping only, label bench, run on an idle host. */
TEST(audio_streaming_strict, opus_sixty_seconds_at_eight_times) {
    streaming_playback(true, false, STREAMING_STRICT_SPEED);
}
TEST(audio_streaming_strict, vorbis_sixty_seconds_at_eight_times) {
    streaming_playback(false, false, STREAMING_STRICT_SPEED);
}
