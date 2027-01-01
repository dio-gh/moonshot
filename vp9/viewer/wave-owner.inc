// Window thread only. The worker holds its own reference until its
// current decode checkpoint or synchronous read returns.
static void wave_reset(struct playback* play) {
  if (play->strip) control_wave_reset(&play->strip->wave);
  wave_scan_close(play->wave_worker);
  play->wave_worker = NULL;
  if (play->wave) {
    wave_cancel(play->wave);
    wave_release(play->wave);
    play->wave = NULL;
  }
  play->wave_tried = play->wave_subtitles = false;
  play->wave_drawn = play->wave_due = 0;
}

// Once the selected track is known, scan whenever both playback queues
// have headroom. A hidden fullscreen panel does not suspend decoding.
static void wave_service(struct playback* play, bool show, bool visible) {
  if (!vp9_wave_requested || !play->path[0] || play->uncapped ||
      (play->wave_tried && !play->wave_worker)) return;
  if (!visible || play->display_power_off || play->sizing || play->changing_mode) {
    wave_scan_gate(play->wave_worker, false);
    return;
  }
  EnterCriticalSection(&play->mutex);
  bool ready = play->scan_done && play->audio_extent_done && play->have_audio_extent &&
               !play->chapter_pending && !play->chapter_error && !play->error;
#ifdef WUFFS_VIEWER_AV1
  ready = ready && !video_index_program(play->index);
#endif
  uint64_t track = play->track_id;
  unsigned selected = play->choices.selected;
  unsigned channels = selected < play->choices.count ? play->choices.tracks[selected].channels : 0;
  bool stationary = play->paused || play->ended || play->no_video;
  // This tick follows consumption. After startup one picture of the
  // original prime can already be on screen. Keep three quarters queued
  // even then, so a four-slot ring may run at three but never two.
  unsigned prime = play->prime_count;
  if (prime && play->visible.pixels && play->clock_started && !play->first_picture_pending) --prime;
  bool buffered = play->slots && play->ready >= prime &&
                  play->ready >= play->slots - play->slots / 4;
  // Capture only previews a position until release. Keep an existing
  // scan running with real headroom, but never start one during a drag.
  bool pictures = play->controls_seek ? play->wave_worker && (play->no_video || buffered)
                                       : stationary || play->finished || buffered;
  bool allow = ready && pictures && channels <= 8 && !play->pending_step && !play->forward_target &&
      !play->resume_wait && !play->seek_picture_pending && !play->step_repeating &&
      !play->initial_audio_pending && !play->route_handoff && !play->route_handoff_wanted &&
      play->deferred.kind == SEEK_IDLE && !video_seek_priority_pending(play->seek_table);
  LeaveCriticalSection(&play->mutex);
  if (allow && !audio_output_wave_ready(play->audio)) allow = false;
  if (!play->wave_tried && allow) {
    struct control_timeline t = control_timeline(play);
    if (t.pending || t.failed || t.first >= t.end) return;
    play->wave_tried = true;
    play->wave = wave_create(t.first, t.end);
    if (!play->wave) return;
    MOONSHOT_STAGE(165, track, t.first, t.end, channels, play->media_generation);
    play->wave_worker = wave_scan_start(play->wave, play->path, track, channels);
    if (!play->wave_worker) {
      wave_release(play->wave);
      play->wave = NULL;
      return;
    }
  }
  struct wave_scan* scan = play->wave_worker;
  if (!scan) return;
  wave_scan_gate(scan, allow);
  if (allow && scan->track == track &&
      !InterlockedCompareExchange(&scan->done, 0, 0))
    audio_output_wave_bind(play->audio, scan->feed, track);
  if (!show) return;
  uint64_t epoch = wave_epoch(play->wave);
  // A paused picture has no next video sample to carry a newer result.
  // Coalesce producer updates with normalization and failed view retries.
  if (stationary && (epoch != play->wave_drawn || control_wave_animating(play))) {
    double now = play->timing.previous_tick;
    double last = play->controls_composed_at > play->controls_painted_at
                  ? play->controls_composed_at : play->controls_painted_at;
    if (now > 0 && last > 0 && now - last < 0.016) return;
    if (play->window) repaint_controls(play);
  }
  play->wave_drawn = epoch;
}

static void wave_maintain(struct playback* play) {
  if (!vp9_wave_requested || !play->path[0] || play->uncapped ||
      (!play->controls_audio && !play->wave_worker) ||
      (play->wave_tried && !play->wave_worker)) return;
  // Ticks can arrive far faster than the rail can redraw. Stop polling
  // window state and the playback lock when the last update has landed.
  uint64_t now = GetTickCount64();
  if (now < play->wave_due) return;
  play->wave_due = now + 16;
  // Scanning is independent of hover. A hidden graph must not trigger
  // repaints of a paused picture when the audio worker publishes bins.
  bool show = play->controls_seek;
  if (!show && play->controls_hover && !play->controls_volume) {
    RECT client;
    show = GetClientRect(play->window, &client) &&
           control_wave_active(play, control_layout(play, client).seek);
  }
  if (play->wave_worker && InterlockedCompareExchange(&play->wave_worker->done, 0, 0) &&
      (!show || (wave_epoch(play->wave) == play->wave_drawn && !control_wave_animating(play))))
    return;
  bool visible = !play->display_power_off && IsWindowVisible(play->window) && !IsIconic(play->window);
  wave_service(play, show, visible);
}
