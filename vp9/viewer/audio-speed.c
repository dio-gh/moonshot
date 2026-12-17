#include "audio-speed.h"

#include <stdlib.h>

// Declarations only. mp4-audio.c holds the Wuffs AAC implementation and the
// video units the base.
#define WUFFS_NONMONOLITHIC
#include "wuffs-aac.c"

enum {
  SPEED_PHASES = 1000,  // P for 48,048 Hz input (gcd 48).
  SPEED_STEP = 1001,    // S, phases per output frame.
  TRIM_DENOMINATOR = 1000000,
};

struct speed_stage {
  wuffs_aac__resampler* resampler;
  unsigned channels;
  int trim_ppm;
};

static void* speed_create(void) {
  struct speed_stage* stage = calloc(1, sizeof *stage);
  if (!stage) return NULL;
  stage->resampler = wuffs_aac__resampler__alloc();
  if (!stage->resampler) {
    free(stage);
    return NULL;
  }
  return stage;
}

static void speed_destroy(void* context) {
  struct speed_stage* stage = context;
  if (!stage) return;
  free(stage->resampler);
  free(stage);
}

static bool apply_trim(struct speed_stage* stage) {
  int ppm = stage->trim_ppm;
  uint32_t magnitude = (uint32_t)(ppm < 0 ? -ppm : ppm);
  // Of every 10^6 output frames, |ppm| * S step one phase further (or less):
  // a speed change of |ppm| / 10^6.
  return !wuffs_aac__resampler__set_trim(stage->resampler, magnitude * SPEED_STEP,
                                         TRIM_DENOMINATOR, ppm < 0).repr;
}

static bool speed_start(void* context, unsigned channels, uint64_t position) {
  struct speed_stage* stage = context;
  stage->channels = channels;
  if (wuffs_aac__resampler__start(stage->resampler, AUDIO_SPEED_MEDIA_RATE, channels, position).repr)
    return false;
  return stage->trim_ppm ? apply_trim(stage) : true;
}

static bool speed_push(void* context, const int16_t* pcm, uint32_t frames) {
  struct speed_stage* stage = context;
  if (frames > AUDIO_SPEED_MAX_PUSH) return false;
  return !wuffs_aac__resampler__push(stage->resampler, wuffs_base__make_slice_u8(
      (uint8_t*)pcm, (size_t)frames * stage->channels * sizeof *pcm)).repr;
}

static bool speed_finish(void* context) {
  struct speed_stage* stage = context;
  return !wuffs_aac__resampler__finish(stage->resampler).repr;
}

static uint32_t speed_pull(void* context, int16_t* pcm, uint32_t frames) {
  struct speed_stage* stage = context;
  return (uint32_t)wuffs_aac__resampler__pull(stage->resampler, wuffs_base__make_slice_u8(
      (uint8_t*)pcm, (size_t)frames * stage->channels * sizeof *pcm));
}

static double speed_position(void* context) {
  struct speed_stage* stage = context;
  return (double)wuffs_aac__resampler__next_output_phase(stage->resampler) / SPEED_PHASES;
}

static double speed_rate(void* context) {
  struct speed_stage* stage = context;
  return (double)SPEED_STEP / SPEED_PHASES * (1 + stage->trim_ppm * 1e-6);
}

static int speed_trim(void* context, int ppm) {
  struct speed_stage* stage = context;
  if (ppm > AUDIO_SPEED_MAX_TRIM_PPM) ppm = AUDIO_SPEED_MAX_TRIM_PPM;
  if (ppm < -AUDIO_SPEED_MAX_TRIM_PPM) ppm = -AUDIO_SPEED_MAX_TRIM_PPM;
  if (ppm == stage->trim_ppm) return ppm;
  int previous = stage->trim_ppm;
  stage->trim_ppm = ppm;
  if (stage->channels && !apply_trim(stage)) stage->trim_ppm = previous;
  return stage->trim_ppm;
}

static void* create_gain(void) {
  return wuffs_aac__playback_gain__alloc();
}

static unsigned apply_gain(void* stage, uint8_t* bytes, size_t length, unsigned channels,
                           unsigned current, unsigned target) {
  return wuffs_aac__playback_gain__apply(stage, wuffs_base__make_slice_u8(bytes, length),
                                       channels, current, target);
}

const struct audio_speed_ops audio_speed_wuffs = {
    speed_create, speed_destroy, speed_start, speed_push, speed_finish,
    speed_pull, speed_position, speed_rate, speed_trim, create_gain, apply_gain,
};
