// The shipped skip rule as a pure function: skip_model.py's "baseline"
// decision, shared by video-skip.inc and test_skip_rule.c (which checks it
// against the Python model). Times in seconds, clock values in nanoseconds.
#ifndef VIDEO_SKIP_RULE_H
#define VIDEO_SKIP_RULE_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

enum {
  VIDEO_SKIP_GATE = 3,    // skip_model.GATE: decode samples before any skip.
  VIDEO_SKIP_WINDOW = 8,  // skip_model.WINDOW: decode samples averaged.
};

static inline bool video_skip_missed(const double convert_recent[16], unsigned convert_count,
                                     double clock_media_ns, double clock_at, double clock_speed,
                                     double now, int64_t end) {
  if (!(clock_speed > 0) || !isfinite(clock_speed) || !isfinite(clock_at) || !isfinite(now) ||
      !(clock_media_ns >= -0x1p63 && clock_media_ns <= 0x1p63)) return false;
  double fastest = 0;
  unsigned recent = convert_count < 16 ? convert_count : 16;
  for (unsigned i = 0; i < recent; ++i) {
    if (!(convert_recent[i] >= 0 && convert_recent[i] < 0x1p63 / 1e9)) return false;
    if (!i || convert_recent[i] < fastest) fastest = convert_recent[i];
  }
  double media_ready_ns = clock_media_ns + (now + fastest - clock_at) * 1e9 * clock_speed;
  return media_ready_ns <= 0x1p63 && media_ready_ns > (double)end;
}

// decode_recent is a ring of the last decode times, decode_count of them
// recorded (the first after a restart never is); convert_recent the last
// conversion times. media_ready_ns
// is the presentation clock when the fastest conversion would finish.
static inline bool video_skip_rule(const double decode_recent[VIDEO_SKIP_WINDOW], unsigned decode_count,
                                   const double convert_recent[16], unsigned convert_count,
                                   double clock_media_ns, double clock_at, double clock_speed,
                                   double now, int64_t pts, int64_t end) {
  if (end <= pts || decode_count < VIDEO_SKIP_GATE) return false;
  // skip_model.skipping_pays: decoding alone must outrun the frame rate, on
  // average over the ring. Decode costs are in wall time. Compare them
  // with the indexed media interval at the same speed as the deadline.
  unsigned window = decode_count < VIDEO_SKIP_WINDOW ? decode_count : VIDEO_SKIP_WINDOW;
  double sum = 0;
  // The endpoints can straddle zero. Take their positive distance in
  // unsigned arithmetic, and decline to skip if the signed budget would
  // not fit. Preserve the actual window length during warm-up.
  uint64_t span = (uint64_t)end - (uint64_t)pts;
  if (span > (uint64_t)INT64_MAX / window) return false;
  for (unsigned i = 0; i < window; ++i) {
    if (!(decode_recent[i] >= 0 && decode_recent[i] < 0x1p63 / 1e9)) return false;
    sum += decode_recent[i];
  }
  // INT64_MAX rounds up to 2^63 in double. The upper bound is exclusive.
  double rounded = sum * 1e9 * clock_speed + 0.5;
  if (!(rounded >= 0 && rounded < 0x1p63) || (int64_t)rounded >= (int64_t)(window * span))
    return false;
  // skip_model.show_allowed: skip only if even the fastest conversion ends late.
  return video_skip_missed(convert_recent, convert_count, clock_media_ns, clock_at, clock_speed,
                           now, end);
}

// skip_model.nonref_skip_allowed: a non-reference H.264 picture can skip its
// decode as well as its conversion, because no later picture reads it. Skip
// it only when it would end past its interval even with no decode time and
// the least conversion time of the last 16. This estimate can exceed the
// next conversion cost. There is no throughput gate for a skipped decode.
static inline bool video_skip_nonref_rule(const double convert_recent[16], unsigned convert_count,
                                          double clock_media_ns, double clock_at, double clock_speed,
                                          double now, int64_t end) {
  return video_skip_missed(convert_recent, convert_count, clock_media_ns, clock_at, clock_speed,
                           now, end);
}

#endif
