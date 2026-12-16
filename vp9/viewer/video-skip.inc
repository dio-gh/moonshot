// Included by vp9window.c before enqueue_frame. The decoder thread's side of
// late-video recovery (video-catchup.inc has the window thread's side).
//
// Every VP9 picture is decoded: even one with refresh_frame_flags 0 feeds the
// next picture's motion vector prediction and, with refresh_frame_context,
// the saved probabilities, so skipping its decode would corrupt everything up
// to the next keyframe. What a late picture can skip is the rest: its BGRA
// conversion and its presentation. The test is O(1) per picture: skip only
// when the picture's display interval will have ended even if its conversion
// takes the least time any of the last 16 took, on the presentation clock
// the window thread last published. The test uses only the picture's own
// deadline and the clock, no cost prediction, so no picture that could still
// be shown on time is skipped.
//
// Skipping helps only when decoding alone outruns the frame rate: then the
// skipped conversions let the decoder reach the clock and show pictures on
// time again. When it cannot (the mean of the last 8 decode times is at least
// the picture's duration), skipping would only freeze the picture, so
// late pictures are shown as before. A heavy stretch thus never causes skips
// that cannot pay off, and skipping resumes as soon as decoding is fast again.
//
// This is the "baseline" policy of skip_model.py, whose properties
// prove_skip_model.py checks with z3: no picture that could be on time is
// skipped, never fewer pictures on time than showing everything, bounded
// lateness while skipping pays, and no rut after a heavy stretch.

#include "video-skip-rule.h"

static void record_cost_locked(struct playback* play, struct decode_job* job, uint64_t index,
                               int64_t entered, double convert_seconds) {
  if (!job->last_exit) return;
  struct decode_costs* costs = &play->decode_costs;
  if (costs->count == DECODE_COSTS) {
    costs->first = (costs->first + 1) % DECODE_COSTS;
    --costs->count;
  }
  costs->entries[(costs->first + costs->count++) % DECODE_COSTS] = (struct decode_cost){
      index, (double)(entered - job->last_exit) / play->counter_frequency, convert_seconds,
      job->restart_pending};
  job->restart_pending = false;
}

static bool skip_late_picture_locked(struct playback* play, struct decode_job* job, uint64_t index,
                                     int64_t entered) {
  if (!play->skip_clock_valid || !play->index) return false;
  double now = (double)entered / play->counter_frequency;
  // A clock older than a few refreshes may belong to a pause or a seek.
  if (now - play->skip_clock_at > 0.1) return false;
  int64_t pts, end;
  if (!video_index_frame_interval(play->index, index, &pts, &end)) return false;
  if (!video_skip_rule(job->decode_recent, job->decode_count, job->convert_recent, job->convert_count,
                       (double)play->skip_clock_media_ns, play->skip_clock_at, play->skip_clock_speed,
                       now, pts, end)) {
    return false;
  }
  ++play->skipped_pictures;
  ++play->decoded_frames;
  record_cost_locked(play, job, index, entered, -1);
  return true;
}

#ifdef WUFFS_VIEWER_AVC
static bool enqueue_frame(void* context, const struct vp9_play_frame* frame);

// avc_play_skip_nonref: asked on the decoder thread before a non-reference
// H.264 access unit is decoded. Forward playback only, with a fresh clock.
static bool skip_nonref_picture(void* context, uint64_t index) {
  struct decode_job* job = context;
  struct playback* play = job->play;
  if (job->reverse || job->cycle || !decode_current(job)) return false;
  LARGE_INTEGER entered;
  QueryPerformanceCounter(&entered);
  EnterCriticalSection(&play->mutex);
  bool skip = false;
  int64_t pts, end;
  double now = (double)entered.QuadPart / play->counter_frequency;
  if (play->skip_clock_valid && play->index && now - play->skip_clock_at <= 0.1 &&
      video_index_frame_interval(play->index, index, &pts, &end) && end > pts) {
    skip = video_skip_nonref_rule(job->convert_recent, job->convert_count,
                                  (double)play->skip_clock_media_ns, play->skip_clock_at,
                                  play->skip_clock_speed, now, end);
  }
  LeaveCriticalSection(&play->mutex);
  return skip;
}

static void enable_nonref_skipping(void) {
  char* value = NULL;
  size_t length = 0;
  // Off by default: like the keyframe-jump planner, it cannot be proved
  // never worse than the shipped rule over a whole clip (readahead-plan.md).
  bool on = !_dupenv_s(&value, &length, "MOONSHOT_NONREF_SKIP") && value && value[0] == '1';
  free(value);
  if (!on) return;
  avc_play_skip_display = enqueue_frame;
  avc_play_skip_nonref = skip_nonref_picture;
}
#endif
