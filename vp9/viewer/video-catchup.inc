// Included by vp9window.c. Recovers video that decodes slower than the audio
// clock, without touching audio.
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
// The decision is predictive. With lag L (seconds the next needed picture
// is behind the presentation clock), recent decode rate r and frame rate f,
// natural catch-up takes L / (r/f - 1) when r > f and never otherwise. The
// next keyframe K that a restart can decode in time restores in-sync
// pictures at its own time. "In time" comes from an online cost model fed by
// the decoder's per-picture timings (decode, hidden pictures included, plus
// conversion): moving averages for keyframes and for other pictures, and the
// restart overhead measured on earlier restarts. Restart
// only when that is sooner than catching up, and only at the last moment K is
// still reachable, so that the late pictures keep playing meanwhile instead
// of a frozen one: the same recovery time as restarting at once, with the
// shortest freeze.

static void catchup_sample(struct video_catchup* c, double now, uint64_t decoded) {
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

// Called by advance() with the audio clock running, forward, after
// presentation. media_ns is the presentation clock at the next refresh.
static void catch_up_video(struct playback* play, double now, int64_t media_ns) {
  struct video_catchup* c = &play->catchup;
  EnterCriticalSection(&play->mutex);
  struct video_index* index = play->index;
  uint64_t decoded = play->decoded_frames;
  bool waiting = play->producer_waiting || play->finished;
  struct decode_costs costs = play->decode_costs;
  play->decode_costs.count = 0;
  // Publish the clock for the decoder's per-picture skip test.
  play->skip_clock_valid = true;
  play->skip_clock_at = now;
  play->skip_clock_media_ns = media_ns;
  play->skip_clock_speed = (double)play->stream_rate / SOURCE_AUDIO_RATE;
  uint64_t skipped = play->skipped_pictures;
  bool have_newest = false;
  uint64_t newest = 0;
  if (play->ready && play->slots) {
    const struct bitmap* tail = &play->queue[(play->first + play->ready - 1) % play->slots];
    if (!tail->cycle) {
      newest = tail->index;
      have_newest = true;
    }
  } else if (play->visible.pixels && !play->visible.cycle) {
    newest = play->visible.index;
    have_newest = true;
  }
  // Skipped pictures advance the decoder without reaching the queue.
  if (have_newest && play->have_decoder_position && play->decoder_position > newest)
    newest = play->decoder_position;
  struct vp9_video_timing timing = play->video_timing;
  int64_t span;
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
      c->jumping = false;
    } else if (cost->restart) {
      // A seek or the start: its cost includes opening, so it is no sample.
    } else if (catchup_keyframe(index, cost->index)) {
      c->key_cost = ema(c->key_cost, total, &c->key_samples);
    } else {
      c->inter_cost = ema(c->inter_cost, total, &c->inter_samples);
    }
  }
  if (c->jumping && now - c->jump_time > 5) c->jumping = false;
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
  if (c->jumping || waiting || !index || !have_newest || !fps ||
      !video_index_frame_interval(index, newest, &newest_pts, &next_pts) ||
      !catchup_delta(media_ns, next_pts, &late)) {
    c->lag_s = 0;
    LeaveCriticalSection(&play->mutex);
    return;
  }
  double lag = (double)late / 1e9;
  c->lag_s = lag;
  // The measured rate includes contention. Before a second of samples, use
  // the model.
  double rate = catchup_rate(c, now);
  if (rate < 0 && c->inter_samples) rate = 1 / c->inter_cost;
  c->rate_fps = rate;
  if (lag <= 0 || rate < 0) {
    LeaveCriticalSection(&play->mutex);
    return;
  }
  double catch_up = rate > fps * 1.001 ? lag / (rate / fps - 1) : 1e300;
  // Predicted restart-to-keyframe time: the keyframe's decode and conversion
  // plus measured restart overhead, then a refresh of presentation lead.
  double key = c->key_samples ? c->key_cost : c->inter_samples ? 3 * c->inter_cost : 0.2;
  double ready = key + c->restart_overhead + c->convert_cost + 0.03;
  uint64_t frame = newest, target = 0;
  int64_t key_pts = 0, to_key = 0;
  bool found = false;
  for (unsigned tries = 0; tries < 64; ++tries) {
    int64_t end;
    if (!video_index_adjacent_keyframe(index, frame, true, &frame) ||
        !video_index_frame_interval(index, frame, &key_pts, &end)) break;
    if (!catchup_delta(key_pts, media_ns, &to_key)) break;
    if ((double)to_key / 1e9 >= ready) {
      target = frame;
      found = true;
      break;
    }
  }
  double until_key = found ? (double)to_key / 1e9 : 0;
  // Restart at the last decision point that still reaches the keyframe: the
  // late pictures keep playing until then. Work in progress: off unless
  // MOONSHOT_CATCHUP_JUMPS=1 until the horizon planner replaces this rule.
  if (!c->jumps_checked) {
    c->jumps_checked = true;
    char* value = NULL;
    size_t length = 0;
    c->jumps_enabled = !_dupenv_s(&value, &length, "MOONSHOT_CATCHUP_JUMPS") && value &&
                       value[0] == '1';
    free(value);
  }
  if (c->jumps_enabled && found && catch_up > until_key && until_key < ready + 0.05) {
    c->jumped_frames += target > newest + 1 ? target - newest - 1 : 0;
    ++c->jumps;
    reset_decoder_locked(play, target, false);
    c->jumping = true;
    c->jump_target = target;
    c->jump_from = newest;
    c->jump_time = now;
    c->jump_lag = lag;
    c->jump_rate = rate;
    c->predicted_ready = ready;
    LeaveCriticalSection(&play->mutex);
    catchup_log(play, "jump", now, newest, target, target > newest + 1 ? target - newest - 1 : 0,
                0, lag, rate, fps, catch_up, until_key, ready, -1);
    return;
  }
  LeaveCriticalSection(&play->mutex);
}
