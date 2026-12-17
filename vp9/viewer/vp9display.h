#ifndef MOONSHOT_VP9_DISPLAY_H
#define MOONSHOT_VP9_DISPLAY_H

#include "video-play.h"
#include <windows.h>

struct vp9_display_rate {
  unsigned numerator;
  unsigned denominator;
  bool rational;
};

struct vp9_refresh_slot {
  double time;
  uint32_t refresh;
  uint32_t prior_present;
};

bool vp9_refresh_slot_available(struct vp9_display_rate rate, struct vp9_refresh_slot used,
                                double time, uint32_t refresh, uint32_t submitted, uint32_t shown,
                                bool composed);
bool vp9_slot_confirmed_early(struct vp9_display_rate rate, struct vp9_refresh_slot used,
                              uint32_t submitted, uint32_t shown, double time, uint32_t refresh);
double vp9_half_refresh_ns(struct vp9_display_rate rate, unsigned stream_rate);
bool vp9_sparse_reports(uint32_t previous_present, uint32_t present,
                        uint32_t previous_refresh, uint32_t refresh, unsigned max_queued);
bool vp9_stable_pipeline(int32_t unreported, uint32_t queued, uint32_t depth, uint32_t learned);
bool vp9_preroll_complete(bool primed, bool can_present, double elapsed);
unsigned vp9_preroll_lead(struct vp9_display_rate rate, int32_t count,
                          double previous, double latest);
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
