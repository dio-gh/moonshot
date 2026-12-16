#ifndef MOONSHOT_VP9_DISPLAY_H
#define MOONSHOT_VP9_DISPLAY_H

#include "video-play.h"
#include <windows.h>

struct vp9_display_rate {
  unsigned numerator;
  unsigned denominator;
  bool rational;
};

struct vp9_display_rate vp9_monitor_rate(HMONITOR monitor);
double vp9_next_refresh(struct vp9_display_rate rate, double now, double last_sync);
// As vp9_next_refresh, extrapolating the anchor for up to max_age seconds.
double vp9_next_refresh_within(struct vp9_display_rate rate, double now, double last_sync,
                               double max_age);
// Zero means the source cadence is unknown or differs from a supported
// 1000/1001 cadence. Positive results name its nearest integer frame rate.
unsigned vp9_fractional_cadence(const struct video_index* index,
                                 const struct vp9_video_timing* timing);
bool vp9_display_matches_integer(struct vp9_display_rate rate, unsigned frames_per_second);
bool vp9_above_display_rate(const struct video_index* index, uint64_t count,
                            uint64_t frame, struct vp9_display_rate rate, unsigned audio_rate);

#endif
