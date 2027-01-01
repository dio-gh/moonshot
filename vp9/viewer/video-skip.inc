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
// the window thread last published. skip_model.py and prove_skip_model.py
// study this baseline under cost assumptions. A historical minimum is
// an estimate and may exceed the next conversion's actual cost.
//
// The throughput gate permits skips only while the last eight decode
// times average less than the picture duration. A lagging decoder may
// otherwise keep omitting all movement. The large-AV1 exception below
// can retain an already-late picture during an extended recovery.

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

#ifdef VIEWER_HAS_AV1
// The eight-picture throughput gate looks backwards. After a burst
// consumes its headroom it can still discard every intervening picture.
// If no motion is queued, normally budget one conversion per two source
// periods (at most 30/s), at most 1/16 of the gap at recent peak cost.
// The deep-queue path has its own reserve and debt accounting below.
static bool retain_motion_locked(const struct playback* play, const struct decode_job* job,
                                 const struct vp9_play_frame* frame, int64_t entered,
                                 int64_t pts, int64_t end) {
  if (!play->retain_motion || play->ready || play->replay || play->ahead ||
      play->seek_serial != job->seek_serial || job->reverse || job->restart_pending ||
      job->convert_count < 16 || !job->last_publish || entered <= job->last_publish ||
      frame->depth != 8 || frame->layout || frame->codec != VP9_PLAY_CODEC_IMPLIED ||
      !video_index_is_av1(play->index) ||
      video_av1_bursts(frame, play->ahead, job->reverse) ||
      !(play->skip_clock_speed > 0) || end <= pts) return false;
  double elapsed = (double)(entered - job->last_publish) / play->counter_frequency;
  double media = elapsed * 1e9 * play->skip_clock_speed;
  double period = (double)end - pts;
  double factor = 16;
  if (elapsed < 1.0 / 30 || media < 2 * period) {
    // At high rates a burst can exhaust a whole display interval while
    // the average decoder still looks fast. Require a real omission just
    // before this picture and four late decisions in the last sixteen.
    // Budget one conversion per source period, up to 1/8 of the gap.
    if (elapsed < 1.0 / 120 || media < period || period > 25000000 ||
        play->uncapped || play->forward_target || job->cycle || frame->missing ||
        !play->have_decoder_position || play->decoder_position != play->last_skipped_index ||
        !frame->index || frame->index - 1 != play->last_skipped_index) return false;
    unsigned late = 0;
    for (unsigned bits = job->recovery.recent_skips; bits; bits &= bits - 1) ++late;
    if (late < 4) return false;
    factor = 8;
  }
  for (unsigned i = 0; i < 16; ++i) {
    double cost = job->convert_recent[i];
    if (!(cost > 0 && cost * factor <= elapsed)) return false;
  }
  MS_TRACE(CATCHUP_RETAIN, job->generation, frame->index, job->last_publish, entered);
  return true;
}

// A burst of hidden pictures can leave a fast decoder just behind the
// clock. Dropping every conversion then holds the old picture even as
// the decoder gains ground. Only veto an existing skip. The decoder
// still processes every dependency and the audio clock never waits.
static bool keep_late_av1_locked(struct playback* play, struct decode_job* job,
                                 const struct vp9_play_frame* frame, double now,
                                 int64_t pts, int64_t end, bool skip) {
  struct av1_recovery* r = &job->recovery;
  double speed = play->skip_clock_speed;
  if (r->serial != play->seek_serial || r->speed != speed) {
    *r = (struct av1_recovery){.serial = play->seek_serial, .speed = speed};
  }
  if (!skip) {
    r->omitted = 0;
    r->first_at = 0;
  }
  if (!skip && !r->best_at) return false;
  if (!video_av1_bursts(frame, play->ahead, job->reverse) ||
      !job->convert_count || speed <= 0 || end <= pts) {
    r->omitted = 0;
    r->first_at = 0;
    return false;
  }

  double ns = 1e9 * speed;
  double period = (double)end - (double)pts;
  unsigned count = min(job->convert_count, 16u);
  double fast = job->convert_recent[0], slow = fast;
  for (unsigned i = 1; i < count; ++i) {
    fast = min(fast, job->convert_recent[i]);
    slow = max(slow, job->convert_recent[i]);
  }
  if (!skip) {
    // Refill only when the producer is back ahead of the picture's start.
    // A gate closure on a heavy picture is not evidence of recovery.
    if (play->skip_clock_media_ns + (now + fast - play->skip_clock_at) * ns <= pts)
      *r = (struct av1_recovery){0};
    return false;
  }
  if (period > 25000000 || slow <= 0) {
    r->omitted = 0;
    r->first_at = 0;
    return false;
  }
  // A run of cheap, late AV1 pictures can leave a much older picture
  // on screen while the decoder catches up. With no successor queued,
  // keep one if the slowest of the last 16 conversions would fit within
  // 1/16 of both this decode interval and this picture's wall duration.
  // The next sample includes any cost overrun in the conversion history.
  if (!play->ready && !play->replay && play->slots >= 24 && frame->depth == 8 &&
      job->last_exit && job->startup_checked && !job->restart_pending && count == 16 &&
      slow * ns * 16 <= period &&
      (now - (double)job->last_exit / play->counter_frequency) >= slow * 16) {
    r->omitted = 0;
    r->first_at = 0;
    return true;
  }
  if (!r->first_at) {
    r->first_at = now;
    r->first_pts = pts;
  }
  if (r->omitted < 2) {
    ++r->omitted;
    return false;
  }
  if (play->ready || play->replay) return false;
  // Wait four picture periods and limit the estimated work to 1/32
  // of this gap. Spend at most half the progress during the skip run.
  double elapsed = (now - r->first_at) * ns;
  double cost = slow * ns;
  if (elapsed < 4 * period || elapsed < 32 * cost ||
      (double)pts - r->first_pts - elapsed < 2 * cost) return false;

  // Keep the best arrival relative to PTS, including prior conversions
  // and all intervening stalls. A new burst cannot erase accumulated lag.
  // Allow another half-picture of work for bursts that cannot improve
  // that mark. A second shock can make it unreachable for seconds. After
  // 64 periods of continuous omissions, earn at most 1/256 of that gap
  // towards a conversion. Charge actual cost at the next callback so an
  // unexpectedly expensive conversion leaves debt.
  if (!r->best_at || (double)pts - r->best_pts - (now - r->best_at) * ns >= cost) {
    r->best_at = now;
    r->best_pts = pts;
  } else {
    double reserve = 0.5 * period;
    if (r->spent_ns + cost > reserve) {
      double earned = elapsed / 256;
      if (elapsed < 64 * period || earned < cost ||
          r->spent_ns + cost > reserve + earned) return false;
      r->spent_ns = max(0.0, reserve - cost);
    }
    r->charge = true;
  }
  r->omitted = 0;
  // Preserve the last rescue's entry time so the next progress test
  // includes that conversion and the following picture's entire decode.
  r->first_at = now;
  r->first_pts = pts;
  return true;
}
#endif

static bool skip_late_picture_locked(struct playback* play, struct decode_job* job,
                                     const struct vp9_play_frame* frame, int64_t entered) {
  double now = (double)entered / play->counter_frequency;
  uint64_t index = frame->index;
#ifdef VIEWER_HAS_AV1
  if (job->recovery.charge) {
    job->recovery.spent_ns += job->convert_recent[(job->convert_count - 1) % 16] *
                              1e9 * job->recovery.speed;
    job->recovery.charge = false;
  }
#endif
  int64_t pts, end;
  if (!play->skip_clock_valid || !play->index || now - play->skip_clock_at > 0.1 ||
      !video_index_frame_interval(play->index, index, &pts, &end)) {
#ifdef VIEWER_HAS_AV1
    job->recovery.recent_skips = 0;
    job->recovery.omitted = 0;
    job->recovery.first_at = 0;
#endif
    return false;
  }
  bool skip = video_skip_rule(job->decode_recent, job->decode_count, job->convert_recent,
                              job->convert_count, (double)play->skip_clock_media_ns,
                              play->skip_clock_at, play->skip_clock_speed, now, pts, end);
#ifdef VIEWER_HAS_AV1
  if (keep_late_av1_locked(play, job, frame, now, pts, end, skip)) return false;
  if (job->restart_pending || play->seek_serial != job->seek_serial)
    job->recovery.recent_skips = 0;
  else
    job->recovery.recent_skips = (uint16_t)((job->recovery.recent_skips << 1) | skip);
  if (skip && retain_motion_locked(play, job, frame, entered, pts, end)) return false;
#endif
  if (!skip) return false;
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
  if (decode_current(job) && play->skip_clock_valid && play->index && now - play->skip_clock_at <= 0.1 &&
      video_index_frame_interval(play->index, index, &pts, &end) && end > pts) {
    skip = video_skip_nonref_rule(job->convert_recent, job->convert_count,
                                  (double)play->skip_clock_media_ns, play->skip_clock_at,
                                  play->skip_clock_speed, now, end);
    // The skipped callback arrives in display order, possibly after
    // another seek. Record the omission when it becomes irreversible.
    if (skip) play->last_skipped_index = max(play->last_skipped_index, index);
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
