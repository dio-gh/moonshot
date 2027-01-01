// Included by vp9window.c. Recovers video that decodes slower than the
// presentation clock, without touching audio.
//
// Presentation already drops late pictures: advance() shows the newest
// decoded picture whose time has come and replaces every expired one in the
// same tick (counted in catchup.dropped), as mpv's framedrop=vo, VLC's late
// picture drop and Chrome's VideoRendererAlgorithm do. That cannot help
// when the decoder itself falls behind: every picture it produces is already
// late. VP9 has no safely disposable pictures to skip instead (a picture with
// refresh_frame_flags 0 still feeds the next picture's motion vector
// prediction and can refresh the probability context), so the remedy is to
// restart decoding at a keyframe.
//
// Only intervene after sustained lag in media time. The newest useful
// indexed restart must already be due at the presentation deadline. Keep
// moving until then. Once committed, require a submitted picture
// before reconsidering, even if opening or decoding takes several seconds.

static void catchup_sample(struct video_catchup* c, double now, uint64_t decoded) {
  if (c->sample_count) {
    unsigned last = (c->sample_first + c->sample_count - 1) % CATCHUP_SAMPLES;
    if (now - c->samples[last].time < 1.0 / 60) return;
  }
  if (c->sample_count == CATCHUP_SAMPLES) {
    c->sample_first = (c->sample_first + 1) % CATCHUP_SAMPLES;
    --c->sample_count;
  }
  unsigned slot = (c->sample_first + c->sample_count++) % CATCHUP_SAMPLES;
  c->samples[slot].time = now;
  c->samples[slot].decoded = decoded;
}

// Pictures per second over the last second or so of samples, or -1 before
// there is half a second of them.
static double catchup_rate(const struct video_catchup* c, double now) {
  if (c->sample_count < 2) return -1;
  unsigned newest = (c->sample_first + c->sample_count - 1) % CATCHUP_SAMPLES;
  for (unsigned i = 0; i + 1 < c->sample_count; ++i) {
    unsigned slot = (c->sample_first + i) % CATCHUP_SAMPLES;
    double span = c->samples[newest].time - c->samples[slot].time;
    if (now - c->samples[slot].time <= 2.0 && span >= 0.5)
      return (double)(c->samples[newest].decoded - c->samples[slot].decoded) / span;
  }
  return -1;
}

static double ema(double value, double sample, unsigned* samples) {
  ++*samples;
  return *samples == 1 ? sample : 0.8 * value + 0.2 * sample;
}

static bool catchup_keyframe(const struct video_index* index, uint64_t frame) {
  uint64_t key;
  return video_index_adjacent_keyframe(index, frame + 1, false, &key) && key == frame;
}

#define CATCHUP_HEADER                                                                        \
  "event\tqpc_s\tfrom_frame\tto_frame\tpictures\tduration_s\tlag_s\tdecode_fps\tvideo_fps\t"   \
  "catchup_s\tuntil_key_s\tpredicted_ready_s\tactual_ready_s\tkey_decode_s\tinter_decode_s\t" \
  "convert_s\trestart_overhead_s"

// One row of TRACE.catchup.tsv (and a comment line in the A/V log).
static void catchup_log(struct playback* play, const char* event, double at, uint64_t from,
                        uint64_t to, uint64_t pictures, double duration, double lag, double rate,
                        double fps, double catch_up, double until_key, double predicted,
                        double actual) {
  struct video_catchup* c = &play->catchup;
  char line[512];
  snprintf(line, sizeof line,
           "%s\t%.6f\t%llu\t%llu\t%llu\t%.4f\t%.4f\t%.2f\t%.3f\t%.4f\t%.4f\t%.4f\t%.4f\t%.5f\t%.5f\t"
           "%.5f\t%.5f",
           event, at, (unsigned long long)from, (unsigned long long)to,
           (unsigned long long)pictures, duration, lag, rate, fps, catch_up > 1e9 ? -1 : catch_up,
           until_key, predicted, actual, c->key_cost, c->inter_cost, c->convert_cost,
           c->restart_overhead);
  vp9_trace_event(&play->trace, CATCHUP_HEADER, line);
  if (play->avsync.file) fprintf(play->avsync.file, "# %s\n", line);
}

// Opposite-sign timestamps can be farther apart than INT64_MAX.
// Do not plan a jump from an unrepresentable signed difference.
static bool catchup_delta(int64_t a, int64_t b, int64_t* delta) {
  if ((b > 0 && a < INT64_MIN + b) || (b < 0 && a > INT64_MAX + b)) return false;
  *delta = a - b;
  return true;
}

// Search presented ordinals, then ask the index for a real navigation
// point. Unlike walking forward from the decoder, this also handles
// thousands of intervening intra pictures without a fixed horizon. With
// irregular PTS the search can miss an opportunity, so always recheck
// that the returned interval lies inside the requested time horizon.
static bool catchup_anchor(const struct video_index* index, uint64_t count,
                           int64_t limit, uint64_t* frame, int64_t* start) {
  if (count < 2) return false;
  uint64_t lo = 0, hi = count - 1;
  int64_t pts, end;
  while (lo < hi) {
    uint64_t mid = lo + (hi - lo) / 2;
    if (!video_index_frame_interval(index, mid, &pts, &end)) return false;
    if (pts <= limit) lo = mid + 1;
    else hi = mid;
  }
  // Keep a successor for the restart. Some indexes also require the
  // ordinal passed to adjacent_keyframe to be strictly below count.
  return lo && video_index_adjacent_keyframe(index, lo, false, frame) && *frame < lo &&
         video_index_frame_interval(index, *frame, start, &end) && *start <= limit && *start < end;
}

static bool catchup_enabled(struct video_catchup* c) {
  if (!c->jumps_checked) {
    c->jumps_checked = true;
    char* value = NULL;
    size_t length = 0;
    c->jumps_enabled = !_dupenv_s(&value, &length, "MOONSHOT_CATCHUP_JUMPS") &&
                       (!value || !strcmp(value, "1"));
    free(value);
  }
  return c->jumps_enabled;
}

// Exclusive distance in presented pictures, including complete passes.
// The caller has checked that the target is ahead and both ordinals are in range.
static uint64_t catchup_omitted(uint64_t count, uint64_t passes, uint64_t from, uint64_t to) {
  if (!passes) return to - from - 1;
  uint64_t partial = count - from - 1 + to;
  if (passes - 1 > (UINT64_MAX - partial) / count) return UINT64_MAX;
  return partial + (passes - 1) * count;
}

// Called by advance() during forward playback after picture selection.
// media_ns is the presentation clock at the next refresh.
static void catch_up_clock(struct playback* play, double now, int64_t media_ns, bool wall,
                           uint64_t loop_frames, uint64_t loop_ns) {
  struct video_catchup* c = &play->catchup;
  EnterCriticalSection(&play->mutex);
  struct video_index* index = play->index;
  uint64_t decoded = play->decoded_frames;
  bool waiting = play->producer_waiting || play->finished;
  struct decode_costs costs = play->decode_costs;
  play->decode_costs.count = 0;
  // Successive ticks can predict the same refresh a few microseconds
  // apart, in either direction. A seek explicitly invalidates the clock.
  int64_t change;
  bool continuous = wall ? c->wall_active : play->skip_clock_valid;
  if (continuous && media_ns < play->skip_clock_media_ns)
    MS_TRACE(CATCHUP_ROLLBACK, play->decoder_generation, play->skip_clock_media_ns,
             media_ns, c->lagging);
  if (!continuous || now < play->skip_clock_at || now - play->skip_clock_at > 0.1 ||
      !catchup_delta(media_ns, play->skip_clock_media_ns, &change) || change < -50000000) {
    c->lagging = false;
    c->sample_count = 0;
  }
  // Wall time is sufficient to bound sustained drift. Only a running
  // audio clock authorizes the decoder's separate per-picture skip rule.
  c->wall_active = wall;
  play->skip_clock_valid = !wall;
  play->skip_clock_at = now;
  play->skip_clock_media_ns = media_ns;
  play->skip_clock_speed = (double)play->stream_rate / SOURCE_AUDIO_RATE;
  uint64_t skipped = play->skipped_pictures;
  const struct bitmap* tail = play->ready && play->slots ?
      &play->queue[(play->first + play->ready - 1) % play->slots] : &play->visible;
  uint64_t cycle = tail->cycle, newest = tail->index;
  // Skipped pictures advance the decoder without reaching the queue.
  if (!cycle && play->have_decoder_position && play->decoder_position > newest)
    newest = play->decoder_position;
  struct vp9_video_timing timing = play->video_timing;
  int64_t span = 0;
  double fps = timing.count > 1 && timing.end_pts_ns > timing.first_pts_ns &&
      catchup_delta(timing.end_pts_ns, timing.first_pts_ns, &span) ?
      (double)(timing.count - 1) * 1e9 / (double)span : 0;
  // Update the cost model from the decoder's per-picture timings.
  for (unsigned i = 0; i < costs.count && index; ++i) {
    const struct decode_cost* cost = &costs.entries[(costs.first + i) % DECODE_COSTS];
    double total = cost->decode_s;
    if (cost->convert_s >= 0) c->convert_cost = ema(c->convert_cost, cost->convert_s, &c->convert_samples);
    if (cost->restart && c->jumping && cost->index == c->jump_target) {
      if (c->key_samples) {
        unsigned samples = 2;  // Weight restarts like a settled average.
        double overhead = total - c->key_cost;
        c->restart_overhead = ema(c->restart_overhead, overhead > 0 ? overhead : 0, &samples);
      }
      catchup_log(play, "ready", now, c->jump_from, c->jump_target, 0, now - c->jump_time,
                  c->jump_lag, c->jump_rate, fps, 0, 0, c->predicted_ready, now - c->jump_time);
    } else if (cost->restart) {
      // A seek or the start: its cost includes opening, so it is no sample.
    } else if (cost->index < timing.count && catchup_keyframe(index, cost->index)) {
      c->key_cost = ema(c->key_cost, total, &c->key_samples);
    } else {
      c->inter_cost = ema(c->inter_cost, total, &c->inter_samples);
    }
  }
  // Log each run of skipped pictures once it ends.
  if (skipped > c->skipped_seen) {
    if (!c->skip_run) c->skip_run_start = now;
    c->skip_run += skipped - c->skipped_seen;
    c->skipped_seen = skipped;
  } else if (c->skip_run) {
    catchup_log(play, "skip", c->skip_run_start, 0, 0, c->skip_run, now - c->skip_run_start,
                c->lag_s, c->rate_fps, fps, 0, 0, 0, 0);
    c->skip_run = 0;
  }
  catchup_sample(c, now, decoded);
  int64_t newest_pts, next_pts, late;
  // A verified, time-based seek can keep decoding under its relative
  // ordinals after the full index arrives. Resolve its anchor once per
  // generation, using exactly the same mapping as frame stepping.
  if (newest >= PROVISIONAL_BASE && play->decode_from >= PROVISIONAL_BASE &&
      !play->new_anchor && !play->reseek_index && index && timing.count < PROVISIONAL_BASE) {
    if (!c->have_anchor) {
      c->anchor = PROVISIONAL_BASE;
      c->have_anchor = absolute_frame(play, &c->anchor);
    }
    if (c->have_anchor && c->anchor < timing.count && newest - PROVISIONAL_BASE < timing.count - c->anchor)
      newest = c->anchor + (newest - PROVISIONAL_BASE);
  }
  if (waiting || !index || !tail->pixels || !fps || newest >= timing.count ||
      timing.count >= PROVISIONAL_BASE || (cycle && !loop_frames && !loop_ns) ||
      !video_index_frame_interval(index, newest, &newest_pts, &next_pts) ||
      next_pts <= newest_pts ||
      !vp9_loop_presentation(next_pts, cycle, loop_frames, loop_ns, &next_pts) ||
      !catchup_delta(media_ns, next_pts, &late)) {
    c->lag_s = 0;
    c->lagging = false;
    LeaveCriticalSection(&play->mutex);
    return;
  }
  double lag = (double)late / 1e9;
  c->lag_s = lag;
  // The measured rate includes contention. Before a second of samples, use
  // the model.
  double rate = catchup_rate(c, now);
  if (rate < 0 && c->inter_cost > 0) rate = 1 / c->inter_cost;
  c->rate_fps = rate;
  // Use PTS progress instead of picture counts for the decision. A
  // variable-rate section can be faster than the file average while
  // still falling further behind. Never race a manual transport change.
  if (lag < 0.150 || c->jumping || play->paused || play->pending_step || play->resume_wait ||
      play->decode_reverse || play->held_playback || play->controls_seek || play->reposition ||
      play->seek_picture_pending || play->first_picture_pending || play->reseek_index ||
      play->forward_target || play->replay || play->new_anchor || play->chapter_pending ||
      play->error || play->finished || play->ended || play->uncapped || !catchup_enabled(c)) {
    c->lagging = false;
    LeaveCriticalSection(&play->mutex);
    return;
  }
  // Don't restart a decoder making up at least 50 ms every quarter
  // second, or one still feeding the presentation queue.
  if (!c->lagging || c->peak_lag - lag >= 0.050) {
    c->lagging = true;
    c->lag_since = now;
    c->lag_start_ns = media_ns;
    c->peak_lag = lag;
  }
  if (lag > c->peak_lag) c->peak_lag = lag;
  int64_t elapsed;
  if (now - c->lag_since < 0.250 || now < c->retry_after || play->ready || play->completed_cycles > cycle ||
      !catchup_delta(media_ns, c->lag_start_ns, &elapsed) || elapsed < 150000000) {
    LeaveCriticalSection(&play->mutex);
    return;
  }
  double catch_up = rate > fps * 1.001 ? lag / (rate / fps - 1) : 1e300;
  // Predicted restart-to-keyframe time: the keyframe's decode and conversion
  // plus measured restart overhead, then a refresh of presentation lead.
  double key = c->key_samples ? c->key_cost : c->inter_samples ? 3 * c->inter_cost : 0.2;
  double ready = key + c->restart_overhead + c->convert_cost + 0.03;
  // The estimate sets a minimum useful gain only. Never skip toward a
  // future key. With ordered intervals, every intervening picture has
  // already expired at this presentation deadline.
  int64_t minimum_gain = (int64_t)(fmin(0.125, fmax(0.030, ready)) * 2e9);
  int64_t offset = 0, local, key_pts, to_key, gain;
  uint64_t target, target_cycle = 0;
  if (((loop_frames || loop_ns) ? vp9_loop_locate(timing.first_pts_ns, media_ns, loop_frames, loop_ns,
                                     &target_cycle, &offset) : media_ns < timing.end_pts_ns) &&
      target_cycle >= cycle && (!play->stop_cycle || target_cycle < play->stop_cycle) &&
      (target_cycle == cycle || play->looping) &&
      catchup_delta(media_ns, offset, &local) &&
      catchup_anchor(index, timing.count, local, &target, &key_pts) &&
      (target_cycle > cycle || target > newest + 1) &&
      vp9_loop_presentation(key_pts, target_cycle, loop_frames, loop_ns, &key_pts) &&
      catchup_delta(key_pts, next_pts, &gain) && gain >= minimum_gain &&
      catchup_delta(key_pts, media_ns, &to_key) && to_key <= 0) {
    uint64_t omitted = catchup_omitted(timing.count, target_cycle - cycle, newest, target);
    wuffs_delivery__counter__omit(&play->losses, omitted);
    c->jumped_frames += min(omitted, UINT64_MAX - c->jumped_frames);
    ++c->jumps;
    uint64_t stop_cycle = play->stop_cycle;
    reset_decoder_locked(play, target, false);
    // Keep the audio timeline, including the exclusive end selected when
    // the user turned looping off. Manual stepping must bridge this gap.
    play->completed_cycles = target_cycle;
    play->stop_cycle = stop_cycle;
    play->last_skipped_index = target_cycle == cycle ? target - 1 : timing.count;
    c->jumping = true;
    c->measuring = true;
    c->jump_target = target;
    c->jump_cycle = target_cycle;
    c->jump_from = newest;
    c->jump_time = now;
    c->jump_lag = lag;
    c->jump_rate = rate;
    c->predicted_ready = ready;
    MS_TRACE(CATCHUP_JUMP, newest, target, key_pts, media_ns);
    LeaveCriticalSection(&play->mutex);
    catchup_log(play, "jump", now, newest, target, omitted,
                0, lag, rate, fps, catch_up, (double)to_key / 1e9, ready, -1);
    return;
  }
  LeaveCriticalSection(&play->mutex);
}

static void catch_up_video(struct playback* play, double now, int64_t media_ns) {
  uint64_t loop_frames = 0;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  loop_frames = play->audio_loop_frames;
#endif
  catch_up_clock(play, now, media_ns, false, loop_frames, 0);
}

// Use the very same wall anchor, target refresh, rate and pass period as
// ordinary picture selection. Do not extrapolate a waiting audio endpoint.
static bool wall_catchup_due(const struct playback* play, double at, int64_t* media_ns) {
  if (!play->path[0] || !play->clock_started || !play->visible.pixels) return false;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if ((play->audio && !play->silent_clock) || play->route_handoff || play->route_handoff_wanted ||
      play->initial_audio_pending) return false;
#endif
  double elapsed = (at - play->start_time) * 1e9 * play->stream_rate / SOURCE_AUDIO_RATE;
  int64_t behind;
  return elapsed >= 0 && elapsed < 9223372036854775808.0 &&
      catchup_delta(play->start_pts, -(int64_t)elapsed, media_ns) &&
      catchup_delta(*media_ns, play->visible.presentation_ns, &behind) && behind >= 150000000;
}
