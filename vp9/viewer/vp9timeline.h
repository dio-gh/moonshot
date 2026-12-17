#ifndef MOONSHOT_VP9TIMELINE_H
#define MOONSHOT_VP9TIMELINE_H

#include <stdbool.h>
#include <stdint.h>

// Compute the offset from a single cumulative sample count. Converting and
// rounding each individual pass would drift for nonintegral nanosecond spans.
static inline bool vp9_loop_presentation(int64_t pts, uint64_t cycle,
    uint64_t frames_per_cycle, uint64_t ns_per_cycle, int64_t* result) {
  uint64_t offset = 0;
  if (cycle && frames_per_cycle) {
    if (cycle > UINT64_MAX / frames_per_cycle) return false;
    uint64_t samples = cycle * frames_per_cycle;
    uint64_t seconds = samples / 48000;
    if (seconds > INT64_MAX / UINT64_C(1000000000)) return false;
    offset = seconds * UINT64_C(1000000000) +
        (samples % 48000) * UINT64_C(1000000000) / 48000;
  } else if (cycle) {
    if (!ns_per_cycle || cycle > UINT64_MAX / ns_per_cycle) return false;
    offset = cycle * ns_per_cycle;
  }
  if (offset > INT64_MAX || pts > INT64_MAX - (int64_t)offset) return false;
  *result = pts + (int64_t)offset;
  return true;
}

// Find the pass containing a future audio handoff, even if the device needs
// several whole loops to get ready. Invert the cumulative rounding above:
// floor(sample * 1e9 / 48000) <= elapsed exactly when
// sample * 1e9 < (elapsed + 1) * 48000. Split seconds before multiplying.
static inline bool vp9_loop_locate(int64_t first, int64_t target, uint64_t frames_per_cycle,
    uint64_t ns_per_cycle, uint64_t* cycle, int64_t* offset) {
  if (target < first) return false;
  uint64_t elapsed = (uint64_t)target - (uint64_t)first;
  if (frames_per_cycle) {
    uint64_t samples = (elapsed / 1000000000) * 48000 +
        (((elapsed % 1000000000) + 1) * 48000 - 1) / 1000000000;
    *cycle = samples / frames_per_cycle;
  } else {
    if (!ns_per_cycle) return false;
    *cycle = elapsed / ns_per_cycle;
  }
  return vp9_loop_presentation(0, *cycle, frames_per_cycle, ns_per_cycle, offset);
}

// Map a file-local picture boundary onto the positive transport clock used by
// a directional run. Cycle zero can start anywhere in the file.
static inline bool vp9_directional_due(int64_t first, int64_t end, int64_t cursor,
    int64_t landmark, bool reverse, uint64_t cycle, uint64_t* result) {
  if (end <= first || cursor < first || cursor > end || landmark < first || landmark > end)
    return false;
  if (!cycle) {
    if (reverse ? landmark > cursor : landmark < cursor) return false;
    *result = reverse ? (uint64_t)cursor - (uint64_t)landmark :
                        (uint64_t)landmark - (uint64_t)cursor;
    return true;
  }
  uint64_t span = (uint64_t)end - (uint64_t)first;
  uint64_t tail = reverse ? (uint64_t)cursor - (uint64_t)first :
                           (uint64_t)end - (uint64_t)cursor;
  uint64_t frame = reverse ? (uint64_t)end - (uint64_t)landmark :
                            (uint64_t)landmark - (uint64_t)first;
  if (frame > UINT64_MAX - tail || cycle - 1 > (UINT64_MAX - tail - frame) / span)
    return false;
  *result = tail + (cycle - 1) * span + frame;
  return true;
}

#endif
