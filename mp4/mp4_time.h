#ifndef MOONSHOT_MP4_TIME_H
#define MOONSHOT_MP4_TIME_H

#include <stdbool.h>
#include <stdint.h>

// Map media ticks onto the movie clock after a single rate-one edit.
// edit_start is -1 when there is no edit. movie_delay is the optional
// leading empty edit measured in movie ticks. Round the sum down once,
// including negative timestamps, without needing wide multiplication.
static inline bool
mp4_time_ns(int64_t timestamp, uint32_t media_scale, int64_t edit_start,
            uint64_t movie_delay, uint32_t movie_scale, int64_t* result) {
  const uint64_t ns_per_second = UINT64_C(1000000000);
  if (!result || !media_scale || !movie_scale || edit_start < -1) return false;
  if (edit_start > 0) {
    if (timestamp < INT64_MIN + edit_start) return false;
    timestamp -= edit_start;
  }

  int64_t seconds = timestamp / media_scale;
  int64_t media_ticks = timestamp % media_scale;
  if (media_ticks < 0) {
    --seconds;
    media_ticks += media_scale;
  }
  uint64_t delay_seconds = movie_delay / movie_scale;
  if (delay_seconds > INT64_MAX || seconds > INT64_MAX - (int64_t)delay_seconds) return false;
  seconds += (int64_t)delay_seconds;

  uint64_t media_fraction = (uint64_t)media_ticks * ns_per_second;
  uint64_t delay_fraction = (movie_delay % movie_scale) * ns_per_second;
  uint64_t fraction = media_fraction / media_scale + delay_fraction / movie_scale;
  // Both products fit in 64 bits. Compare one remainder with the other's
  // complement, so the two cross products never have to be added.
  if ((media_fraction % media_scale) * movie_scale >=
      (movie_scale - delay_fraction % movie_scale) * media_scale) {
    ++fraction;
  }
  if (fraction >= ns_per_second) {
    if (seconds == INT64_MAX) return false;
    ++seconds;
    fraction -= ns_per_second;
  }

  if (seconds >= 0) {
    if ((uint64_t)seconds > ((uint64_t)INT64_MAX - fraction) / ns_per_second) return false;
    *result = (int64_t)((uint64_t)seconds * ns_per_second + fraction);
    return true;
  }
  // Shift toward zero before multiplying, so a partially representable
  // negative boundary second is handled without signed overflow.
  uint64_t tail = ns_per_second - fraction;
  uint64_t magnitude_seconds = (uint64_t)(-(seconds + 1));
  uint64_t limit = (uint64_t)INT64_MAX + 1;
  if (magnitude_seconds > (limit - tail) / ns_per_second) return false;
  uint64_t magnitude = magnitude_seconds * ns_per_second + tail;
  *result = (magnitude == limit) ? INT64_MIN : -(int64_t)magnitude;
  return true;
}

#endif
