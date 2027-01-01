// Selected track, after codec/container trims and before device gain.
// All positions refer to the half-open, unscaled media timeline.
#ifndef MOONSHOT_VIEWER_WAVE_H
#define MOONSHOT_VIEWER_WAVE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct wave;
struct wave_bin {
  uint16_t rms[8], peak[8];  // Linear s16 magnitude, 0..32768.
  uint8_t coverage;          // 0 unknown, 1..254 partial, 255 complete.
  uint8_t reserved[3];
  // Energy proportions at 96 increasing log-spaced centers, 20..20000 Hz.
  // Sum is 255 per active channel, zero for silence or unknown spectrum.
  uint8_t band[8][96];
};

// One owner per file/track selection, kept on seek and pause. Retain before
// publishing to a worker, cancel on replacement, release after last access.
struct wave* wave_create(int64_t start_ns, int64_t end_ns);
bool wave_set_bounds(struct wave*, int64_t start_ns, int64_t end_ns);
void wave_retain(struct wave*);
void wave_release(struct wave*);
void wave_cancel(struct wave*);
bool wave_cancelled(struct wave*);

// Worker calls only. Stereo downmix is not a substitute for source channels.
bool wave_append_s16(void* token, int64_t start_ns, uint32_t rate,
                     unsigned channels, const int16_t* pcm, size_t frames);
// Called only by the analysis worker. A playback sample can provide
// provisional amplitude in unknown territory without entering the exact
// interval union or the sequential filter bank.
void wave_hint_s16(struct wave* w, int64_t start_ns, unsigned channels,
                   const int16_t* pcm, unsigned frames);
// The overview samples selected-track audio at successive interval centers.
// Levels and spectral proportions approximate that coarse interval only.
unsigned wave_overview_intervals(struct wave* w);
bool wave_overview_target(struct wave* w, unsigned slot, int64_t* pts);
bool wave_overview_sample(struct wave* w, unsigned slot, int64_t pts, unsigned channels,
                          const int16_t* pcm, size_t frames);
void wave_overview_clear(struct wave* w);
void wave_seal(struct wave*);

// Epoch zero means no data. False at a nonzero epoch means retry later.
// Never waits for a producer. Width 1..65536. Clear cache on owner change.
uint64_t wave_epoch(void* owner);
// Coverage-weighted 95th percentile of nonzero combined activity, using a
// fixed column count so resizing alone cannot change normalization.
bool wave_reference(void* owner, unsigned* reference);
bool wave_view(void* owner, int64_t lo_ns, int64_t hi_ns, size_t width,
               struct wave_bin* out, unsigned* channels);
#endif
