#define WIN32_LEAN_AND_MEAN
#include "vp9display.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <wchar.h>

static struct vp9_display_rate query_monitor(const wchar_t* name) {
  for (int attempt = 0; attempt < 2; ++attempt) {
    UINT32 path_count = 0, mode_count = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) ||
        !path_count || !mode_count) break;
    DISPLAYCONFIG_PATH_INFO* paths = calloc(path_count, sizeof *paths);
    DISPLAYCONFIG_MODE_INFO* modes = calloc(mode_count, sizeof *modes);
    LONG status = paths && modes ?
        QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths, &mode_count, modes, NULL) :
        ERROR_NOT_ENOUGH_MEMORY;
    struct vp9_display_rate result = {0};
    for (UINT32 i = 0; status == ERROR_SUCCESS && i < path_count; ++i) {
      DISPLAYCONFIG_SOURCE_DEVICE_NAME source = {0};
      source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
      source.header.size = sizeof source;
      source.header.adapterId = paths[i].sourceInfo.adapterId;
      source.header.id = paths[i].sourceInfo.id;
      if (DisplayConfigGetDeviceInfo(&source.header) || wcscmp(name, source.viewGdiDeviceName))
        continue;
      DISPLAYCONFIG_RATIONAL rate = paths[i].targetInfo.refreshRate;
      if (!rate.Numerator || !rate.Denominator) continue;
      if (result.numerator && (uint64_t)result.numerator * rate.Denominator !=
                                  (uint64_t)rate.Numerator * result.denominator) {
        // A cloned desktop can drive displays at different rates.
        result = (struct vp9_display_rate){0};
        status = ERROR_NOT_SUPPORTED;
        break;
      }
      result = (struct vp9_display_rate){rate.Numerator, rate.Denominator, true};
    }
    free(paths);
    free(modes);
    if (status != ERROR_INSUFFICIENT_BUFFER) return result;
  }
  return (struct vp9_display_rate){0};
}

struct vp9_display_rate vp9_monitor_rate(HMONITOR monitor) {
  MONITORINFOEXW info = {.cbSize = sizeof info};
  if (!monitor || !GetMonitorInfoW(monitor, (MONITORINFO*)&info))
    return (struct vp9_display_rate){0};
  struct vp9_display_rate rate = query_monitor(info.szDevice);
  if (rate.numerator) return rate;
  DEVMODEW mode = {.dmSize = sizeof mode};
  if (EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) &&
      mode.dmDisplayFrequency > 1)
    return (struct vp9_display_rate){mode.dmDisplayFrequency, 1, false};
  return rate;
}

double vp9_next_refresh_within(struct vp9_display_rate rate, double now, double last_sync,
                               double max_age) {
  if (!rate.rational || !rate.numerator || !rate.denominator || last_sync <= 0 || last_sync > now) {
    return now;
  }
  double period = (double)rate.denominator / rate.numerator;
  double elapsed = now - last_sync;
  // Converting both QPC readings to seconds can put an exact boundary
  // just below an integral period. The current refresh is already spent.
  // Resolve only rounding at the scale of these timestamps.
  double roundoff = (2 * DBL_EPSILON) * now;
  if (max_age - elapsed <= roundoff) return now;
  double next = last_sync + (floor(elapsed / period) + 1) * period;
  return next - now <= roundoff ? next + period : next;
}

double vp9_next_refresh(struct vp9_display_rate rate, double now, double last_sync) {
  // Use recent DXGI phase. A stopped or occluded output can report an old anchor.
  double period = rate.numerator ? (double)rate.denominator / rate.numerator : 0;
  return vp9_next_refresh_within(rate, now, last_sync, 3 * period);
}

bool vp9_refresh_slot_available(struct vp9_display_rate rate, struct vp9_refresh_slot used,
                                double time, uint32_t refresh, uint32_t submitted, uint32_t shown,
                                bool composed) {
  if (refresh != used.refresh) return true;
  // Some DXGI reports advance SyncRefreshCount by one over two vblanks.
  // A prediction made before the report can then have the same count
  // as the next vblank. Waiting for the count to advance misses another
  // refresh, which can repeat the undercount. Require evidence that the
  // pipeline advanced and a later physical slot is available. On a
  // confirmed one-deep chain the last flip is still queued when its
  // predecessor appears. Only that exact pair can stand in for it.
  bool advanced = submitted == shown ||
      (composed && shown && shown == used.prior_present && submitted - shown == 1);
  return submitted && submitted != used.prior_present && advanced &&
         rate.rational && rate.numerator && rate.denominator &&
         (time - used.time) * rate.numerator > 0.5 * rate.denominator;
}

bool vp9_slot_confirmed_early(struct vp9_display_rate rate, struct vp9_refresh_slot used,
                              uint32_t submitted, uint32_t shown, double time, uint32_t refresh) {
  // A transition from composed to independent flip can shorten the
  // pipeline. Retire a reservation only when its own Present is on
  // screen, nothing newer is queued and both time and count show the
  // same advance. DXGI refresh labels alone can repeat or skip.
  if (!submitted || shown != submitted || shown - used.prior_present != 1 ||
      !rate.rational || !rate.numerator || !rate.denominator) return false;
  uint32_t slots = used.refresh - refresh;
  double periods = (used.time - time) * rate.numerator / rate.denominator;
  return slots && slots <= INT32_MAX && fabs(periods - slots) < 0.5;
}

// In media time, halfway from this scan-out to the next one. Use the
// actual display period and playback speed. An unknown refresh has no lead.
double vp9_half_refresh_ns(struct vp9_display_rate rate, unsigned stream_rate) {
  if (!rate.rational || !rate.numerator || !rate.denominator) return 0;
  return 5e8 * rate.denominator / rate.numerator * stream_rate / 48000;
}

bool vp9_sparse_reports(uint32_t previous_present, uint32_t present,
                        uint32_t previous_refresh, uint32_t refresh, unsigned max_queued) {
  // A full queue can account for a short gap. A low frame rate or pause
  // can account for missing refreshes without missing submissions.
  uint32_t pictures = present - previous_present, slots = refresh - previous_refresh;
  return previous_present && present && pictures > max_queued && pictures <= INT32_MAX &&
         slots > max_queued && slots <= INT32_MAX;
}

bool vp9_stable_pipeline(int32_t unreported, uint32_t queued, uint32_t depth, uint32_t learned) {
  // On the first refresh after a report the outstanding IDs still
  // include the flip due at that refresh. If a ready renderer and two
  // independent depth measurements agree, a single unreported flip
  // adds no new information. A larger backlog needs fresh feedback.
  return unreported == 1 && depth == learned && queued && queued - 1 <= depth;
}

unsigned vp9_preroll_lead(struct vp9_display_rate rate, int32_t count,
                          double previous, double latest) {
  // At a continuous flip cadence each submission after the reported
  // present occupies the following refresh. Compare the last two returns
  // to the next physical slot after each. Require agreement. An anchor
  // before the submissions (sparse) or after them (dense) works alike.
  if (!rate.numerator || !rate.denominator || previous >= latest) return 0;
  double hz = (double)rate.numerator / rate.denominator;
  double lead = count - floor(latest * hz) - 1;
  return (lead == 1 || lead == 2) && lead == count - floor(previous * hz) - 2 ?
      (unsigned)lead : 0;
}

bool vp9_preroll_complete(bool primed, bool can_present, double elapsed) {
  // The final pre-roll copy can still be queued. Start the media clock
  // with a slot for the next picture. Keep the existing timeout for a
  // stalled display so it cannot hold audio indefinitely.
  return (primed && can_present) || elapsed >= 0.5;
}

unsigned vp9_fractional_cadence(const struct video_index* index,
                                 const struct vp9_video_timing* timing) {
  if (!index || timing->count < 2) return 0;
  static const unsigned candidates[] = {24, 30, 48, 60, 120};
  int64_t last, end;
  if (!video_index_frame_interval(index, timing->count - 1, &last, &end) ||
      last <= timing->first_pts_ns) return 0;
  uint64_t span = (uint64_t)last - (uint64_t)timing->first_pts_ns;
  unsigned nominal = 0;
  for (unsigned i = 0; i < sizeof candidates / sizeof *candidates; ++i) {
    unsigned rate = candidates[i];
    double regular = (double)(timing->count - 1) * 1e9 / rate;
    // Allow millisecond timestamp rounding. Leave ambiguous short clips at
    // source speed, including any clip that also fits the integer rate.
    if (fabs((double)span - regular * 1.001) <= 1100000 &&
        fabs((double)span - regular) > 1100000) {
      nominal = rate;
      break;
    }
  }
  if (!nominal) return 0;
  for (uint64_t frame = 1; frame < timing->count - 1; ++frame) {
    int64_t pts, next;
    if (!video_index_frame_interval(index, frame, &pts, &next) ||
        pts <= timing->first_pts_ns || next <= pts ||
        fabs((double)((uint64_t)pts - (uint64_t)timing->first_pts_ns) -
             (double)frame * (1001000000.0 / nominal)) > 1100000) return 0;
  }
  return nominal;
}

bool vp9_display_matches_integer(struct vp9_display_rate rate, unsigned frames_per_second) {
  if (!rate.rational || !rate.numerator || !rate.denominator || !frames_per_second) return false;
  uint64_t unit = (uint64_t)rate.denominator * frames_per_second;
  const uint64_t display = rate.numerator;
  // Allow whole repeats and 3:2 presentation of 24 at 60. Fractional display
  // modes keep their native rate. Do not infer this option from integer DEVMODE.
  return display % unit == 0 || (frames_per_second == 24 && display * 2 == unit * 5);
}

bool vp9_above_display_rate(const struct video_index* index, uint64_t count,
                            uint64_t frame, struct vp9_display_rate rate, unsigned audio_rate) {
  if (!index || count < 2 || frame >= count || !rate.numerator || !rate.denominator)
    return false;
  uint64_t left = frame >= 4 ? frame - 4 : 0;
  uint64_t right = count - 1 - left > 8 ? left + 8 : count - 1;
  int64_t first, last, ignored;
  if (!video_index_frame_interval(index, left, &first, &ignored) ||
      !video_index_frame_interval(index, right, &last, &ignored) || last <= first)
    return false;
  double display = (double)rate.numerator / rate.denominator;
  double expected = (double)(right - left) * 1e9 * audio_rate / 48000 / display;
  // A millisecond of endpoint rounding can dominate a short PTS span on
  // high-refresh displays. Keep near-native cadence on its media clock.
  return expected - (double)((uint64_t)last - (uint64_t)first) > fmax(1100000, expected * 0.01);
}
