#ifndef MOONSHOT_VIEWER_AVSYNC_H
#define MOONSHOT_VIEWER_AVSYNC_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

// Once-a-second A/V timing log, enabled by MOONSHOT_AVSYNC_LOG=<path>.
struct avsync_log {
  FILE* file;
  bool checked;
  double start;
  double last;
  // Interval accumulators.
  uint64_t presents;
  uint64_t skipped;   // Pictures replaced within one tick before reaching the screen.
  uint64_t late;      // Presented more than one frame interval after its time.
  double err_sum, err_min, err_max;  // presentation - target media time, ms.
  // Previous samples for rate estimates.
  unsigned prev_starts;
  uint64_t prev_sample_qpc;
  int64_t prev_sample_media;
  uint32_t prev_refresh;
  int64_t prev_refresh_qpc;
  uint64_t prev_consumed;
  double prev_consumed_at;
};

// Rates compare consecutive observations of one audio session. An
// allocator may reuse the same address for a new session after a seek.
static inline void avsync_reset_rates(struct avsync_log* log) {
  log->prev_sample_qpc = 0;
  log->prev_consumed_at = 0;
}


// Per-picture decoder costs, published by the decoder thread under the
// playback mutex: decode includes hidden pictures since the previous shown one.
enum { DECODE_COSTS = 128 };
struct decode_cost {
  uint64_t index;
  double decode_s, convert_s;
  bool restart;  // The first picture after opening or seeking: includes that.
};
struct decode_costs {
  struct decode_cost entries[DECODE_COSTS];
  unsigned first, count;
};

// Late-video recovery (video-catchup.inc). Audio is never touched.
enum { CATCHUP_SAMPLES = 64 };
struct video_catchup {
  struct { double time; uint64_t decoded; } samples[CATCHUP_SAMPLES];
  unsigned sample_first, sample_count;
  bool wall_active;         // Separate from the producer's audio-only skip clock.
  bool jumping;             // A keyframe restart awaits its first picture.
  bool measuring;           // Decoder has yet to publish its first output.
  double retry_after;       // Give ordinary playback at least as much time.
  uint64_t jump_target, jump_cycle;
  bool lagging;             // Behind continuously under the same playback clock.
  double lag_since, peak_lag;
  int64_t lag_start_ns;
  bool have_anchor;
  uint64_t anchor;          // Absolute ordinal of the current provisional seek.
  double jump_time;
  uint64_t jumps;           // Keyframe restarts.
  uint64_t jumped_frames;   // Pictures skipped by them, never decoded.
  uint64_t dropped;         // Decoded pictures replaced before reaching the screen.
  double lag_s, rate_fps;   // Last evaluation, for the log.
  // Online cost model (seconds per picture): keyframes and other pictures,
  // decode plus conversion, and the restart overhead beyond a keyframe.
  double key_cost, inter_cost, convert_cost, restart_overhead;
  unsigned key_samples, inter_samples, convert_samples;
  uint64_t skipped_seen, skip_run;  // Pictures skipped by the decoder thread.
  double skip_run_start;
  bool jumps_checked, jumps_enabled;
  double predicted_ready;   // For the pending jump.
  uint64_t jump_from;
  double jump_lag, jump_rate;
};

// Refresh matching's closed loop (avsync.inc): the phase of each presented
// picture within its refresh. It starts at the middle by a one-time shift of
// picture timing (offset_ns, at most half a refresh), and a bounded trim of
// the 1001/1000 resampler keeps it there. Video follows the audio clock, so
// the trim moves both together onto the display's actual refresh, and it
// only has to cancel the rate difference between the audio device's clock
// and the display's.
struct refresh_lock {
  double phase;       // Smoothed phase error in refreshes, 0 at mid-refresh.
  double integral;    // ppm.
  unsigned samples;
  double last_update;
  int trim_ppm;
  bool aligned;       // offset_ns has been chosen for this clock.
  double sum;         // Unwrapped phase samples averaged for the alignment.
  double offset_ns;   // Added to the media clock that selects pictures.
};

#endif
