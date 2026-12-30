// Included by vp9window.c. Once-a-second A/V timing log for diagnosis,
// enabled by the MOONSHOT_AVSYNC_LOG environment variable.

static bool avsync_logging(struct playback* play, double now) {
  struct avsync_log* log = &play->avsync;
  if (!log->checked) {
    log->checked = true;
    wchar_t* path = NULL;
    size_t length = 0;
    if (!_wdupenv_s(&path, &length, L"MOONSHOT_AVSYNC_LOG") && path && path[0] &&
        _wfopen_s(&log->file, path, L"w")) {
      log->file = NULL;
    }
    free(path);
    {
      if (log->file) {
        // A forced write here or on a timing row can cost the refresh
        // being measured. Batch diagnostics until the buffer fills or
        // the viewer closes, just like the per-picture trace.
        setvbuf(log->file, NULL, _IOFBF, 64 * 1024);
        log->start = log->last = now;
        log->err_min = 1e300;
        log->err_max = -1e300;
        fprintf(log->file,
            "t_s,match,stream_rate,actual_rate,display_num,display_den,display_rational,refresh_hz,"
            "cadence,audio_state,audio_ms,media_rate,consumed_rate,video_ms,offset_ms,presents,"
            "skipped,late,err_mean_ms,err_min_ms,err_max_ms,ready,underruns,device_starts,trim_ppm,"
            "decode_lag_ms,decode_fps,jumps,jumped_frames,dropped_total,key_cost_ms,inter_cost_ms,wuffs_speed,"
            "refresh_phase,skipped_total,convert_ms,refresh_offset_ms,refresh_aligned\n");
      }
    }
  }
  return log->file != NULL;
}

// target_ns is the media time the deadline refresh shows.
static void avsync_note_present(struct playback* play, double now, int64_t presentation,
                                double target_ns, bool replaced, uint64_t index, bool audio_clock,
                                double lead_ns) {
  if (!avsync_logging(play, now)) return;
  struct avsync_log* log = &play->avsync;
  double err = ((double)presentation - target_ns) / 1e6;
  if (err < -40)
    fprintf(log->file, "# late\t%.6f\t%llu\t%lld\t%.0f\t%.0f\t%d\t%d\n", now,
            (unsigned long long)index, (long long)presentation, target_ns, lead_ns, (int)replaced,
            (int)audio_clock);
  ++log->presents;
  if (replaced) ++log->skipped;
  if (err < -40) ++log->late;
  log->err_sum += err;
  if (err < log->err_min) log->err_min = err;
  if (err > log->err_max) log->err_max = err;
}

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
static void avsync_rates(struct avsync_log* log, unsigned starts, uint64_t qpc, int64_t media,
                         double at, uint64_t consumed, double* media_rate, double* consumed_rate) {
  // Zero means no comparable pair. Re-prime both counters at device
  // restart, on a missing sample or when engine position starts over.
  if (starts != log->prev_starts || (log->prev_consumed_at && consumed < log->prev_consumed) ||
      !qpc || !at || qpc < log->prev_sample_qpc || at < log->prev_consumed_at)
    avsync_reset_rates(log);
  *media_rate = log->prev_sample_qpc && qpc > log->prev_sample_qpc ?
      ((double)media - (double)log->prev_sample_media) / ((qpc - log->prev_sample_qpc) * 100.0) : 0;
  *consumed_rate = log->prev_consumed_at && at > log->prev_consumed_at ?
      (double)(consumed - log->prev_consumed) / (at - log->prev_consumed_at) : 0;
  log->prev_starts = starts;
  log->prev_sample_qpc = qpc;
  log->prev_sample_media = media;
  log->prev_consumed = consumed;
  log->prev_consumed_at = at;
}
#endif

static double avsync_refresh(struct avsync_log* log, uint32_t refresh, int64_t qpc, double frequency) {
  // A short unsigned step across UINT32_MAX is a real rollover. A
  // backward reset after switching displays cannot count as 4G flips.
  uint32_t elapsed = refresh - log->prev_refresh;
  double rate = log->prev_refresh_qpc > 0 && qpc > log->prev_refresh_qpc && elapsed < 0x80000000u ?
      elapsed * frequency / (double)(qpc - log->prev_refresh_qpc) : 0;
  log->prev_refresh = refresh;
  log->prev_refresh_qpc = qpc;
  return rate;
}

static void avsync_tick(struct playback* play, double now, int audio_state,
                        int64_t audio_pts, bool audio_clock, uint64_t sample_qpc, int64_t sample_ns) {
  if (!avsync_logging(play, now)) return;
  struct avsync_log* log = &play->avsync;
  if (now - log->last < 1.0) return;
  log->last = now;
  unsigned actual = 0, underruns = 0, starts = 0;
  int wuffs_speed = 0;
  double media_rate = 0, consumed_rate = 0, trim_ppm = 0;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play->audio) {
    actual = audio_output_stream_rate(play->audio);
    wuffs_speed = audio_output_speed_stage(play->audio);
    struct audio_metrics metrics;
    if (audio_output_metrics(play->audio, &metrics)) {
      underruns = metrics.underruns;
      starts = metrics.device_starts;
    }
    // Reuse the controller's clock sample. Calling audio_output_clock
    // again for diagnostics can advance its monotonic playback floor.
    trim_ppm = audio_output_trim(play->audio);
    uint64_t consumed_qpc = 0;
    uint64_t consumed = audio_output_consumed(play->audio, &consumed_qpc);
    double consumed_at = (double)consumed_qpc / play->counter_frequency;
    avsync_rates(log, starts, sample_qpc, sample_ns, consumed_at, consumed,
                 &media_rate, &consumed_rate);
  } else avsync_reset_rates(log);
#else
  (void)sample_qpc;
  (void)sample_ns;
#endif
  double refresh_hz = avsync_refresh(log, play->display_sync_refresh, play->display_sync_qpc,
                                     play->counter_frequency);
  double media_ms;
  if (audio_clock) {
    media_ms = (double)audio_pts / 1e6;
  } else {
    media_ms = play->clock_started ? ((double)play->start_pts +
        (now - play->start_time) * 1e9 * play->stream_rate / SOURCE_AUDIO_RATE) / 1e6 : 0;
  }
  double video_ms = play->visible.pixels ? (double)play->visible.presentation_ns / 1e6 : 0;
  EnterCriticalSection(&play->mutex);
  unsigned ready = play->ready, cadence = play->fractional_cadence;
  LeaveCriticalSection(&play->mutex);
  fprintf(log->file,
      "%.3f,%d,%u,%u,%u,%u,%d,%.5f,%u,%d,%.3f,%.7f,%.2f,%.3f,%.3f,%llu,%llu,%llu,%.3f,%.3f,%.3f,%u,%u,%u,%.1f,"
      "%.1f,%.2f,%llu,%llu,%llu,%.2f,%.2f,%d,%.4f,%llu,%.2f,%.3f,%d\n",
      now - log->start, play->match_refresh, play->stream_rate, actual,
      play->display_rate.numerator, play->display_rate.denominator, play->display_rate.rational,
      refresh_hz, cadence, audio_state, media_ms, media_rate, consumed_rate, video_ms,
      media_ms - video_ms, (unsigned long long)log->presents, (unsigned long long)log->skipped,
      (unsigned long long)log->late, log->presents ? log->err_sum / log->presents : 0,
      log->presents ? log->err_min : 0, log->presents ? log->err_max : 0,
      ready, underruns, starts, trim_ppm,
      play->catchup.lag_s * 1e3, play->catchup.rate_fps, (unsigned long long)play->catchup.jumps,
      (unsigned long long)play->catchup.jumped_frames, (unsigned long long)play->catchup.dropped,
      play->catchup.key_cost * 1e3, play->catchup.inter_cost * 1e3, wuffs_speed,
      play->refresh_lock.samples ? play->refresh_lock.phase : 0.0,
      (unsigned long long)play->catchup.skipped_seen, play->catchup.convert_cost * 1e3,
      play->refresh_lock.offset_ns / 1e6, play->refresh_lock.aligned);
  log->presents = log->skipped = log->late = 0;
  log->err_sum = 0;
  log->err_min = 1e300;
  log->err_max = -1e300;
}

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
enum { REFRESH_LOCK_SAMPLES = 30 };       // Phase samples before the first decision.
enum { REFRESH_LOCK_MEAN = 20 };          // The last of those, averaged to align.
static const double REFRESH_LOCK_KP = 6000;  // ppm per refresh of phase.
static const double REFRESH_LOCK_KI = 900;   // ppm per second per refresh of phase.

// Called for each picture presented alone in its refresh while refresh
// matching resamples in Wuffs. target_ns is the midpoint after the chosen
// refresh, so target - presentation lies in [0, one refresh of media).
static void refresh_lock_update(struct playback* play, double now, double target_ns,
                                int64_t presentation) {
  struct refresh_lock* lock = &play->refresh_lock;
  if (!play->display_rate.numerator || !play->display_rate.denominator) return;
  double refresh_ns = 1e9 * play->display_rate.denominator / play->display_rate.numerator *
                      play->stream_rate / SOURCE_AUDIO_RATE;
  double cycles = (target_ns - (double)presentation) / refresh_ns;
  // Only the fraction of a refresh matters. A picture held back by whole
  // refreshes has the same fraction: the display queue grew, or DXGI reports
  // frame statistics only now and then (about once a second on some
  // outputs), so the lead is off by whole refreshes for a while. Restarting
  // on those kept the lock from ever updating its trim. A picture after its
  // deadline, or one far behind it (a seek or a clock step), starts over.
  if (cycles < -0.5 || cycles > 64) {
    lock->samples = 0;
    lock->aligned = false;
    return;
  }
  // The phase is where the target falls within the refresh grid, so a picture
  // shown one refresh after it was due has the same phase as one shown at
  // the refresh. Unwrap each sample next to the smoothed phase: near the
  // boundary (+-0.5) the samples then agree instead of cancelling or
  // restarting the lock, and the controller moves the phase off the boundary.
  int whole = cycles < 0 ? -1 : (int)cycles;  // floor(cycles) in [-0.5, 64]
  double phase = cycles - whole - 0.5;
  if (lock->samples) {
    if (phase - lock->phase > 0.5) phase -= 1;
    if (phase - lock->phase < -0.5) phase += 1;
  }
  if (!lock->samples) lock->sum = 0;
  if (lock->samples >= REFRESH_LOCK_SAMPLES - REFRESH_LOCK_MEAN) lock->sum += phase;
  lock->phase = lock->samples++ ? 0.97 * lock->phase + 0.03 * phase : phase;
  // Past the boundary the nearer refresh is the other one.
  if (lock->phase > 0.5) lock->phase -= 1;
  if (lock->phase < -0.5) lock->phase += 1;
  if (lock->samples < REFRESH_LOCK_SAMPLES) return;
  if (!lock->aligned) {
    // Start at mid-refresh by shifting picture timing once, by at most half
    // a refresh, instead of steering there with the trim. At its 500 ppm
    // bound the trim moves the phase only 0.03 refresh per second, so a
    // start near the edge took 15 to 40 s and wound up the integral.
    // Pictures are then shown up to half a refresh earlier or later against
    // the audio, within the refresh quantization they already have.
    // Align on the mean of the last samples, not the smoothed phase: after
    // 30 samples that still holds 40% of the first one, which is off by up
    // to a quarter of a refresh while the audio clock starts.
    double offset = lock->offset_ns - lock->sum / REFRESH_LOCK_MEAN * refresh_ns;
    lock->offset_ns = offset - refresh_ns * floor(offset / refresh_ns + 0.5);
    lock->phase = 0;
    lock->aligned = true;
    lock->last_update = now;
    return;
  }
  if (now - lock->last_update < 0.25) return;
  double dt = now - lock->last_update;
  lock->last_update = now;
  // A positive phase means the media clock runs ahead of the refreshes: slow
  // the audio. With g = 60e-6 refresh per second per ppm (at 60 Hz), the
  // gains give a natural frequency of sqrt(KI g) = 0.23 rad/s and damping
  // KP g / (2 sqrt(KI g)) = 0.78. A rate difference of 400 ppm then moves
  // the phase at most about 0.06 refresh. The trim is bounded by the
  // resampler's hard limit: 500 ppm is under a cent of pitch. The integral
  // only grows while the trim is inside the bound, or when it moves the trim
  // back inside, so it cannot wind up while saturated.
  double trim = -(REFRESH_LOCK_KP * lock->phase + lock->integral);
  bool saturated = trim >= AUDIO_SPEED_MAX_TRIM_PPM || trim <= -AUDIO_SPEED_MAX_TRIM_PPM;
  if (!saturated || (trim > 0) == (lock->phase > 0)) lock->integral += REFRESH_LOCK_KI * lock->phase * dt;
  if (lock->integral > AUDIO_SPEED_MAX_TRIM_PPM) lock->integral = AUDIO_SPEED_MAX_TRIM_PPM;
  if (lock->integral < -AUDIO_SPEED_MAX_TRIM_PPM) lock->integral = -AUDIO_SPEED_MAX_TRIM_PPM;
  trim = -(REFRESH_LOCK_KP * lock->phase + lock->integral);
  if (trim > AUDIO_SPEED_MAX_TRIM_PPM) trim = AUDIO_SPEED_MAX_TRIM_PPM;
  if (trim < -AUDIO_SPEED_MAX_TRIM_PPM) trim = -AUDIO_SPEED_MAX_TRIM_PPM;
  lock->trim_ppm = (int)(trim < 0 ? trim - 0.5 : trim + 0.5);
  audio_output_set_trim(play->audio, lock->trim_ppm);
}
#endif
