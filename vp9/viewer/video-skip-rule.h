// The shipped skip rule as a pure function: skip_model.py's "baseline"
// decision, shared by video-skip.inc and test_skip_rule.c (which checks it
// against the Python model). Times in seconds, clock values in nanoseconds.
#ifndef VIDEO_SKIP_RULE_H
#define VIDEO_SKIP_RULE_H

#include <stdbool.h>
#include <stdint.h>

enum {
  VIDEO_SKIP_GATE = 3,    // skip_model.GATE: decode samples before any skip.
  VIDEO_SKIP_WINDOW = 8,  // skip_model.WINDOW: decode samples averaged.
};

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
  // average over the ring (the order of its entries does not matter).
  unsigned window = decode_count < VIDEO_SKIP_WINDOW ? decode_count : VIDEO_SKIP_WINDOW;
  double sum = 0;
  for (unsigned i = 0; i < window; ++i) sum += decode_recent[i];
  if ((int64_t)(sum * 1e9 + 0.5) >= (int64_t)window * (end - pts)) return false;
  // skip_model.show_allowed: skip only if even the fastest conversion ends late.
  double fastest = 0;
  unsigned recent = convert_count < 16 ? convert_count : 16;
  for (unsigned i = 0; i < recent; ++i) {
    if (!i || convert_recent[i] < fastest) fastest = convert_recent[i];
  }
  double media_ready_ns = clock_media_ns + (now + fastest - clock_at) * 1e9 * clock_speed;
  return media_ready_ns > (double)end;
}

// skip_model.nonref_skip_allowed: a non-reference H.264 picture can skip its
// decode as well as its conversion, because no later picture reads it. Skip
// it only when it would end past its interval even with no decode time and
// the least conversion time of the last 16, so no picture that could be on
// time is skipped. No throughput gate: a skipped decode always brings the
// decoder closer to the clock, so it cannot freeze the picture for nothing.
static inline bool video_skip_nonref_rule(const double convert_recent[16], unsigned convert_count,
                                          double clock_media_ns, double clock_at, double clock_speed,
                                          double now, int64_t end) {
  double fastest = 0;
  unsigned recent = convert_count < 16 ? convert_count : 16;
  for (unsigned i = 0; i < recent; ++i) {
    if (!i || convert_recent[i] < fastest) fastest = convert_recent[i];
  }
  double media_ready_ns = clock_media_ns + (now + fastest - clock_at) * 1e9 * clock_speed;
  return media_ready_ns > (double)end;
}

#endif
