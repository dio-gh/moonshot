#ifndef MOONSHOT_OPUS_PCM_H
#define MOONSHOT_OPUS_PCM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum {
  OPUS_PLAY_SAMPLE_RATE = 48000,
  OPUS_PLAY_MAX_PACKET_FRAMES = OPUS_PLAY_SAMPLE_RATE * 120 / 1000,
};

enum opus_play_result {
  OPUS_PLAY_COMPLETE,
  OPUS_PLAY_NO_TRACK,
  OPUS_PLAY_STOPPED,
  OPUS_PLAY_ERROR,
};

// PCM is interleaved signed 16-bit at 48 kHz. The pointer is
// valid during the callback only. Frames are counted per channel. The
// timestamp locates the first retained sample after any trims.
typedef bool (*opus_play_pcm)(void* context,
                              const int16_t* interleaved,
                              size_t frames,
                              unsigned channels,
                              int64_t timestamp_ns);
typedef bool (*opus_play_continue)(void* context);

#endif
