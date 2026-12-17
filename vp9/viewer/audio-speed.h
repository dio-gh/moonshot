#ifndef MOONSHOT_VIEWER_AUDIO_SPEED_H
#define MOONSHOT_VIEWER_AUDIO_SPEED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Plays the viewer's 48 kHz PCM 1001/1000 faster on a 48 kHz endpoint, with
// an optional fine trim, using the Wuffs resampler at its 48,048 Hz input
// rate (aac/resampler.wuffs). At zero trim each output frame equals FFmpeg's
// `asetrate=48048,aresample=48000:internal_sample_fmt=s16p`.
//
// Media frames are the ring's native 48 kHz frames; output frames are the
// endpoint's. audio-output.c reaches the stage through these operations so
// that programs without the Wuffs AAC package can still link it; the viewer
// registers audio_speed_wuffs at startup.
enum {
  AUDIO_SPEED_MEDIA_RATE = 48048,  // Media frames per endpoint second at zero trim.
  AUDIO_SPEED_MAX_PUSH = 512,      // Media frames per push. Pull after each.
  AUDIO_SPEED_MAX_TRIM_PPM = 500,  // Hard bound on the fine trim.
};

struct audio_speed_ops {
  void* (*create)(void);
  void (*destroy)(void* stage);
  // Begin a run of 1 to 8 channels whose first media frame is at position.
  bool (*start)(void* stage, unsigned channels, uint64_t position);
  bool (*push)(void* stage, const int16_t* pcm, uint32_t frames);
  // Reflect the run's tail so that pull can write its last frames.
  bool (*finish)(void* stage);
  uint32_t (*pull)(void* stage, int16_t* pcm, uint32_t frames);
  // The media position of the next output frame, in media frames.
  double (*position)(void* stage);
  // Media frames per output frame at the current trim.
  double (*rate)(void* stage);
  // Set the trim in ppm of speed, clamped to +/- AUDIO_SPEED_MAX_TRIM_PPM.
  // Returns the applied value.
  int (*trim)(void* stage, int ppm);
  void* (*create_gain)(void);
  unsigned (*gain)(void* stage, uint8_t* bytes, size_t length, unsigned channels,
                   unsigned current, unsigned target);
};

extern const struct audio_speed_ops audio_speed_wuffs;

#endif
