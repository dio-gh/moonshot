// FFmpeg 9.0.1's Matroska track time base, as matroska_parse_tracks and
// matroska_parse_block apply it, shared by the packet scanner
// (matroska_avc_aac.c), vp9extract.c and the WebM Opus reader
// (../opus/opuswebm.c).
#ifndef MATROSKA_TICKS_H
#define MATROSKA_TICKS_H

#include <stdbool.h>
#include <stdint.h>

// The track's tick in ns: (unsigned)(TimestampScale x TrackTimestampScale),
// the time base FFmpeg gives avpriv_set_pts_info. FFmpeg refuses a product
// above UINT_MAX (4294967295). With a TrackTimestampScale of 1.0 the readers
// time such a track as RFC 9559 does (section 11.2), in ticks of
// TimestampScale. False for a zero tick, and for any other product above
// UINT_MAX.
static inline bool matroska_track_tick(uint64_t timestamp_scale, double track_scale,
                                       uint64_t* tick) {
  double product = (double)timestamp_scale * track_scale;
  if (product <= (double)UINT32_MAX) {
    *tick = (unsigned)product;
  } else if (track_scale == 1.0 && timestamp_scale <= (uint64_t)INT64_MAX) {
    *tick = timestamp_scale;
  } else {
    *tick = 0;
    return false;
  }
  return *tick != 0;
}

// The Cluster Timestamp in the track's ticks, as matroska_parse_block takes
// it: divided by TrackTimestampScale as a double, then truncated to
// uint64_t. False when the quotient reaches limit (2^63 or 2^64), where the
// conversion has no defined value.
static inline bool matroska_cluster_ticks(uint64_t cluster, double track_scale, double limit,
                                          uint64_t* ticks) {
  double scaled = (double)cluster / track_scale;
  if (!(scaled < limit)) return false;
  *ticks = (uint64_t)scaled;
  return true;
}

// CodecDelay in the track's ticks, rounded to the nearest, halves up, as
// av_rescale_q rounds it. The tick is at most INT64_MAX, so twice the
// remainder fits.
static inline uint64_t matroska_delay_ticks(uint64_t delay_ns, uint64_t tick) {
  return delay_ns / tick + (2 * (delay_ns % tick) >= tick);
}

#endif  // MATROSKA_TICKS_H
