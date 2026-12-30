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
  play->wave_tried = play->wave_interested = false;
  play->wave_drawn = 0;
}

// The first actual rail hover enrolls one background scan for this media
// and track. After intent, allow greedy work even away from the rail when
// both queues have headroom. There is no speculative open on startup.
static void wave_service(struct playback* play, bool hover, bool visible) {
  if (!vp9_wave_requested || !play->path[0] || play->uncapped ||
      (play->wave_tried && !play->wave_worker)) return;
  if (hover && visible) play->wave_interested = true;
  if (!play->wave_interested) return;
  if (!visible || play->display_power_off || play->sizing || play->changing_mode) {
    wave_scan_gate(play->wave_worker, false);
    return;
  }
  if (!hover && play->wave_worker &&
      InterlockedCompareExchange(&play->wave_worker->done, 0, 0)) return;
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
  // No dependence on preview generation, its own queue or slot coverage.
  // Leave the last quarter of the picture ring to the active decoder.
  bool pictures = stationary || play->finished ||
                  (play->slots && play->ready >= play->prime_count &&
                   play->ready >= play->slots - play->slots / 4);
  bool allow = ready && pictures && channels <= 8 && !play->pending_step && !play->controls_seek &&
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
  if (allow && hover && scan->track == track &&
      !InterlockedCompareExchange(&scan->done, 0, 0))
    audio_output_wave_bind(play->audio, scan->feed, track);
  if (!hover) return;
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
  if (!vp9_wave_requested || !play->path[0] || play->uncapped) return;
  bool hover = false;
  RECT area;
  if (play->controls_hover && play->controls_audio && !play->controls_volume &&
      GetClientRect(play->window, &area)) {
    struct control_layout layout = control_layout(play, area);
    POINT pointer = {play->controls_x, play->controls_y};
    hover = PtInRect(&layout.seek, pointer);
  }
  if (!hover && (!play->wave_interested ||
                 (play->wave_worker && InterlockedCompareExchange(&play->wave_worker->done, 0, 0))))
    return;
  bool visible = !play->display_power_off && IsWindowVisible(play->window) && !IsIconic(play->window);
  wave_service(play, hover, visible);
}
