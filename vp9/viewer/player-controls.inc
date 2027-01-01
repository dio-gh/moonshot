// Windowed reserves the bottom strip. Fullscreen overlays it on hover.
// Every rectangle is half-open. Derive drawing and hit-testing from the
// same cumulative DPI boundaries, including on fractional scales.
struct control_layout {
  RECT panel, seek, toggle, back, ahead, previous, next, mute, volume, status;
};

struct control_timeline {
  int64_t first, end, position;
  bool audio_only;
  bool pending;
  bool failed;
};

enum { CONTROL_HEIGHT = 72, CONTROL_SEEK_HEIGHT = 20, CONTROL_BUTTON = 28 };

static int control_height(struct playback* play) {
  return MulDiv(CONTROL_HEIGHT, window_dpi(play->window), 96);
}

// Reserve the complete transport and a usable preview area. Audio-only
// playback needs space for a notice and the clock but has no picture.
static SIZE control_minimum(UINT dpi, bool audio) {
  return (SIZE){MulDiv(320, dpi, 96), MulDiv(audio ? 136 : 216, dpi, 96)};
}

// Padding very narrow or shallow pictures is an opening preference.
// Manual drags size the frame freely. The picture keeps its own aspect.
static SIZE control_video_client(SIZE picture, UINT dpi) {
  SIZE floor = control_minimum(dpi, false);
  int strip = MulDiv(CONTROL_HEIGHT, dpi, 96);
  int w = max(floor.cx, picture.cx), h = max(floor.cy, picture.cy + strip);
  return (SIZE){max(w, (h + 1) / 2), max(h, strip + (w + 2) / 3)};
}

struct control_bounds {
  RECT work;
  SIZE minimum;  // Total minimum track size, including non-client margins.
};

static struct control_bounds control_bounds(RECT work, SIZE frame, UINT dpi, bool audio) {
  SIZE floor = control_minimum(dpi, audio);
  SIZE minimum = {min(work.right - work.left, floor.cx + frame.cx),
                  min(work.bottom - work.top, floor.cy + frame.cy)};
  return (struct control_bounds){work, minimum};
}

static bool control_window_bounds(struct playback* play, HWND window, const RECT* suggested,
                                   UINT dpi, struct control_bounds* out) {
  if (play->fullscreen || play->changing_mode) return false;
  HMONITOR display = suggested ? MonitorFromRect(suggested, MONITOR_DEFAULTTONEAREST)
                               : MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
  MONITORINFO info = {.cbSize = sizeof info};
  if (!GetMonitorInfoW(display, &info) || IsRectEmpty(&info.rcWork)) return false;
  LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE) & ~(LONG_PTR)(WS_MINIMIZE | WS_MAXIMIZE);
  RECT nc = window_for_client((SIZE){0}, style, GetWindowLongPtrW(window, GWL_EXSTYLE), dpi);
  SIZE frame = {nc.right - nc.left, nc.bottom - nc.top};
  bool audio = false;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  audio = play->audio_only;
#endif
  *out = control_bounds(info.rcWork, frame, dpi, audio);
  return true;
}

// Clipping width when the height changes can move a corner against the
// pointer. Keep the two axes independent and the opposite corner fixed,
// even across a work-area boundary.
static RECT control_resize(struct control_bounds b, RECT box, UINT edge) {
  if (box.right - box.left < b.minimum.cx) {
    if (edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT)
      box.left = box.right - b.minimum.cx;
    else box.right = box.left + b.minimum.cx;
  }
  if (box.bottom - box.top < b.minimum.cy) {
    if (edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT)
      box.top = box.bottom - b.minimum.cy;
    else box.bottom = box.top + b.minimum.cy;
  }
  // With no drag in progress, fit a DPI change into its new work area.
  if (!edge) {
    int w = min(box.right - box.left, b.work.right - b.work.left);
    int h = min(box.bottom - box.top, b.work.bottom - b.work.top);
    box.left = max(b.work.left, min(box.left, b.work.right - w));
    box.top = max(b.work.top, min(box.top, b.work.bottom - h));
    box.right = box.left + w;
    box.bottom = box.top + h;
  }
  return box;
}

// A manual move may cross monitors. Keep a draggable part of the caption
// reachable without forcing the entire window onto one of those monitors.
static RECT control_move(RECT work, RECT box, UINT dpi) {
  // Leave room to the left of the three caption buttons.
  int grip = min(MulDiv(180, dpi, 96), min(work.right - work.left, box.right - box.left));
  int caption = min(MulDiv(32, dpi, 96), work.bottom - work.top);
  int dx = max(work.left + grip - box.right, min(0, work.right - grip - box.left));
  int dy = max(work.top - box.top, min(0, work.bottom - caption - box.top));
  OffsetRect(&box, dx, dy);
  return box;
}

static HFONT control_font(UINT dpi) {
  NONCLIENTMETRICSW metrics = {.cbSize = sizeof metrics};
  LOGFONTW face = {0};
  if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof metrics, &metrics, 0)) {
    face = metrics.lfStatusFont;
  } else {
    wmemcpy(face.lfFaceName, L"Segoe UI", 9);
    face.lfWeight = FW_NORMAL;
    face.lfCharSet = DEFAULT_CHARSET;
  }
  face.lfHeight = -MulDiv(12, (int)dpi, 96);
  face.lfWidth = 0;
  face.lfQuality = CLEARTYPE_QUALITY;
  return CreateFontIndirectW(&face);
}

static struct control_layout control_geometry(int width, int height, int dpi) {
  int top = max(0, height - MulDiv(CONTROL_HEIGHT, dpi, 96));
  int pad = min(width / 2, MulDiv(8, dpi, 96));
  int unit = MulDiv(CONTROL_BUTTON, dpi, 96);
  int split = max(2, MulDiv(6, dpi, 96));
  int row = top + MulDiv(CONTROL_SEEK_HEIGHT + 1, dpi, 96);
  int right = width - pad;
  struct control_layout l = {
    .panel = {0, top, width, height},
    .seek = {pad, top, right, min(height, top + MulDiv(CONTROL_SEEK_HEIGHT, dpi, 96))},
    .status = {pad, top + MulDiv(50, dpi, 96), right, height},
  };
  if (row + unit > height || pad + unit > right) return l;
  int x = pad;
  l.toggle = (RECT){x, row, x + unit, row + unit};
  x += unit + split;
  // The normal minimum fits every group. If an unusually small display
  // cannot accommodate it, keep mute reachable and never squash the gain
  // slider into a few pixels. Omit chapter and skip pairs as whole groups.
  int meter = split + MulDiv(48, dpi, 96);
  int reserve = unit;
  if (x + 3 * unit + split + meter <= right) reserve += meter;
  if (x + 2 * unit + split + reserve <= right) {
    l.back = (RECT){x, row, x + unit, row + unit};
    x += unit;
    l.ahead = (RECT){x, row, x + unit, row + unit};
    x += unit + split;
  }
  if (x + 2 * unit + split + reserve <= right) {
    l.previous = (RECT){x, row, x + unit, row + unit};
    x += unit;
    l.next = (RECT){x, row, x + unit, row + unit};
    x += unit + split;
  }
  if (x + unit <= right) {
    int length = min(right - x - unit, MulDiv(88, dpi, 96));
    if (length < meter) length = 0;
    int start = right - length;
    l.mute = (RECT){start - unit, row, start, row + unit};
    if (length) l.volume = (RECT){start + split, row, right, row + unit};
  }
  return l;
}

static struct control_layout control_layout(struct playback* play, RECT client) {
  return control_geometry(client.right, client.bottom, (int)window_dpi(play->window));
}

// Physical pixels, using the same DPI margins as drawing and hit testing.
// Fullscreen still has a seek rectangle while its controls are hidden.
static unsigned thumbnail_rail_width(struct playback* play) {
  RECT client;
  if (!GetClientRect(play->window, &client) || IsRectEmpty(&client)) return 0;
  RECT seek = control_layout(play, client).seek;
  return IsRectEmpty(&seek) ? 0 : (unsigned)(seek.right - seek.left);
}

static struct control_timeline control_timeline(struct playback* play) {
  struct control_timeline t = {.position = play->visible.timestamp_ns};
  EnterCriticalSection(&play->mutex);
  t.pending = !play->scan_done;
  t.failed = play->error != NULL;
  if (play->video_timing.count) {
    t.first = play->video_timing.first_pts_ns;
    t.end = play->video_timing.end_pts_ns;
    if (play->pending_step && play->step_index < PROVISIONAL_BASE) {
      int64_t start, end;
      if (video_index_frame_interval(play->index, play->step_index, &start, &end))
        t.position = start;
    }
  } else if (play->seek_table) {
    t.first = play->seek_first_pts;
    t.end = play->seek_end_pts;
  }
  if (play->pending_step && play->step_index >= PROVISIONAL_BASE) t.position = play->anchor_ns;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  // The audio scan and the decoder's no-video decision can finish in either order.
  t.pending |= !play->audio_extent_done ||
      (play->have_audio_extent && !play->no_video && !play->finished && !play->visible.pixels);
  if (play->no_video && play->have_audio_extent) {
    t.audio_only = true;
    t.first = play->audio_first_ns;
    t.end = play->audio_last_ns;
    uint64_t span = pts_interval(t.first, t.end);
    uint64_t elapsed = pts_interval(t.first, play->audio_osd_pts);
    t.position = play->audio_osd_have_position && span && span <= INT64_MAX
        ? t.first + (int64_t)(elapsed % span) : t.first;
  }
#endif
  LeaveCriticalSection(&play->mutex);
  t.position = max(t.first, t.position);
  if (t.end > t.first) t.position = play->ended ? t.end : min(t.position, t.end - 1);
  return t;
}

static void control_seek(struct playback* play, struct control_timeline t, int64_t target) {
  if (!play->path[0]) return;
  thumbnail_cancel(play);
  target = max(t.first, target);
  if (t.end > t.first) target = min(t.end - 1, target);
  release_step_key(play, false);
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (t.audio_only) {
    seek_audio_pts(play, target, t.first, t.end);
    return;
  }
#endif
  struct vp9_seek_position position = {
    .time_ns = (int64_t)min(pts_interval(t.first, target), (uint64_t)INT64_MAX)
  };
  seek_position(play, &position, wants_forward_playback(play));
}

static void seek_seconds(struct playback* play, bool next) {
  const int64_t step = INT64_C(5000000000);
  struct control_timeline t = control_timeline(play);
  if (t.end <= t.first && defer_relative_seek(play, next)) return;
  int64_t target = next ? min(t.position, INT64_MAX - step) + step
                        : max(t.position, INT64_MIN + step) - step;
  control_seek(play, t, target);
}

static void repaint_controls(struct playback* play) {
  // A composed strip can update even while a paused picture remains in
  // the swap chain. An empty or direct window still needs WM_PAINT.
  if (!play->visible.pixels ||
      ((play->paused || play->ended) && !vp9_renderer_is_composed(play->renderer)))
    request_status_paint(play);
  else
    play->controls_dirty = true;
}

static void control_toggle_play(struct playback* play) {
  if (!play->path[0]) return;
  MOONSHOT_STAGE(113, play->seek_serial, play->paused, play->pending_step,
                 play->resume_after_step, play->ended);
  bool held = play->held_playback;
  release_step_key(play, false);
  if (held) return;
  if (play->ended) {
    replay_media(play);
    pause_playback(play, false);
  } else if (play->pending_step) {
    play->resume_after_step = !play->resume_after_step;
  } else {
    pause_playback(play, !play->paused);
  }
  title_update(play);
  repaint_controls(play);
}

// A drag changes live gain continuously. Persist only its final change,
// saving the level before an implicit unmute. Never save a stale snapshot.
static void control_save_gain(struct playback* play, unsigned previous, bool was_muted) {
  bool saved = previous == play->volume ||
               player_setting_save(play->remember_settings, player_volume_key, play->volume);
  if (was_muted != play->muted && (saved || play->muted) &&
      !player_setting_save(play->remember_settings, player_mute_key, play->muted))
    saved = false;
  if (!saved) notice(play, L"Could not save audio setting");
}

static void control_end_drag(struct playback* play) {
  play->controls_seek = false;
  if (!play->controls_volume) return;
  play->controls_volume = false;
  control_save_gain(play, play->drag_volume, play->drag_muted);
}

static void control_gain(struct playback* play, unsigned volume, bool muted) {
  if (!play->controls_audio || (volume == play->volume && muted == play->muted)) return;
  unsigned previous = play->volume;
  bool was_muted = play->muted;
  play->volume = volume;
  play->muted = muted;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  audio_output_set_volume(play->audio, play->preview, muted ? 0 : volume);
#endif
  if (!play->controls_volume) control_save_gain(play, previous, was_muted);
  repaint_controls(play);
}

static void control_toggle_mute(struct playback* play) {
  control_gain(play, play->volume, !play->muted);
}

static void control_adjust_volume(struct playback* play, int steps) {
  int level = (int)play->volume + 5 * steps;
  control_gain(play, (unsigned)max(0, min(100, level)), false);
}

static void control_change_volume(struct playback* play, bool up) {
  control_adjust_volume(play, up ? 1 : -1);
}

static void control_set_volume(struct playback* play, RECT bar, int x) {
  if (IsRectEmpty(&bar)) return;
  unsigned width = (unsigned)(bar.right - bar.left - 1);
  if (!width) return;
  unsigned offset = (unsigned)(max(bar.left, min(x, bar.right - 1)) - bar.left);
  control_gain(play, (unsigned)((100ULL * offset + width / 2) / width), false);
}

static bool control_fill(HDC canvas, RECT rect, COLORREF color) {
  if (IsRectEmpty(&rect)) return false;
  SetDCBrushColor(canvas, color);
  return FillRect(canvas, &rect, (HBRUSH)GetStockObject(DC_BRUSH)) != 0;
}

static void control_text(HDC canvas, RECT box, const wchar_t* text, UINT alignment) {
  DrawTextW(canvas, text, -1, &box, alignment | DT_VCENTER | DT_SINGLELINE |
            DT_END_ELLIPSIS | DT_NOPREFIX);
}

enum control_icon_kind {
  ICON_PLAY, ICON_PAUSE, ICON_PREVIOUS, ICON_NEXT, ICON_BACK, ICON_AHEAD,
  ICON_MUTED, ICON_SILENT, ICON_LOW, ICON_MEDIUM, ICON_HIGH,
};

static enum control_icon_kind control_speaker(bool audio, bool muted, unsigned volume) {
  if (!audio || muted) return ICON_MUTED;
  return !volume ? ICON_SILENT : volume <= 33 ? ICON_LOW : volume <= 66 ? ICON_MEDIUM : ICON_HIGH;
}

// Signed distance to the edges in a 20-unit square. Positive inside.
// Work in one half-plane so forwards/backwards and both ends of a wave
// are exact mirrors, including when a pixel straddles the center.
static float control_triangle(float x, float y, float width, float height) {
  float slope = ((width - x) * height - y * width) / sqrtf(width * width + height * height);
  return min(x, slope);
}

static float control_icon_edge(enum control_icon_kind icon, float x, float y) {
  const float diagonal = 0.70710678f;
  y = fabsf(y);
  if (icon == ICON_PLAY) return control_triangle(x + 5, y, 13, 7);
  if (icon == ICON_PAUSE) return min(2 - fabsf(fabsf(x) - 4), 7 - y);
  if (icon == ICON_PREVIOUS || icon == ICON_NEXT || icon == ICON_BACK || icon == ICON_AHEAD) {
    if (icon == ICON_PREVIOUS || icon == ICON_BACK) x = -x;
    bool chapter = icon == ICON_PREVIOUS || icon == ICON_NEXT;
    float base = x + (chapter ? 9 : 7);
    float a = control_triangle(base, y, 7, 5.5f);
    float b = control_triangle(base - 7, y, 7, 5.5f);
    float bar = min(1 - fabsf(x - 7.5f), 5.5f - y);
    return chapter ? max(max(a, b), bar) : max(a, b);
  }
  float cone = min(min(x + 9, -2 - x), max(3 - y, (x + 9 - y) * diagonal));
  if (icon == ICON_MUTED) {
    // Two diagonals with round caps, centered on the right of the cone.
    float u = fabsf(x - 4);
    float tip = min(2.75f, (u + y) * 0.5f);
    float cross = 0.85f - sqrtf((u - tip) * (u - tip) + (y - tip) * (y - tip));
    return max(cone, cross);
  }
  x += 1.5f;
  float radius = sqrtf(x * x + y * y);
  for (int wave = 1; wave <= (int)icon - ICON_SILENT; ++wave) {
    float r = 3.0f * wave;
    float cap = r * diagonal;
    float distance = x >= y ? fabsf(radius - r) :
        sqrtf((x - cap) * (x - cap) + (y - cap) * (y - cap));
    cone = max(cone, 0.75f - distance);
  }
  return cone;
}

// Draw only on a strip cache miss. Blend the edge over the known gray
// background, using a one-device-pixel coverage ramp at every scale.
static void control_icon(HDC canvas, RECT box, bool hot, int dpi,
                         enum control_icon_kind icon, bool enabled) {
  if (IsRectEmpty(&box)) return;
  unsigned bg = 32, fg = enabled ? 247 : 110;
  if (enabled && hot) {
    control_fill(canvas, box, RGB(68, 68, 68));
    InflateRect(&box, -1, -1);
    control_fill(canvas, box, RGB(51, 51, 51));
    bg = 51;
  }
  enum { LIMIT = 128 };
  uint32_t pixels[LIMIT * LIMIT];
  int side = MulDiv(20, dpi, 96);
  side += (box.right - box.left - side) & 1;
  side = min(side, LIMIT);
  if (side <= 0) return;
  float scale = side / 20.0f;
  for (int j = 0; j < side; ++j) {
    float y = (2 * j + 1 - side) * (0.5f / scale);
    for (int i = 0; i < side; ++i) {
      float x = (2 * i + 1 - side) * (0.5f / scale);
      float coverage = 0.5f + scale * control_icon_edge(icon, x, y);
      unsigned value = bg + (unsigned)(0.5f + (fg - bg) * max(0.0f, min(1.0f, coverage)));
      pixels[j * side + i] = value * 0x010101u;
    }
  }
  BITMAPINFO dib = {0};
  dib.bmiHeader.biSize = sizeof dib.bmiHeader;
  dib.bmiHeader.biWidth = side;
  dib.bmiHeader.biHeight = -side;
  dib.bmiHeader.biPlanes = 1;
  dib.bmiHeader.biBitCount = 32;
  int left = (box.left + box.right - side) / 2;
  int top = (box.top + box.bottom - side) / 2;
  SetDIBitsToDevice(canvas, left, top, side, side, 0, 0, 0, side, pixels, &dib, DIB_RGB_COLORS);
}

static void control_time(wchar_t* out, unsigned long long seconds) {
  if (seconds >= 3600)
    swprintf(out, 32, L"%llu:%02llu:%02llu", seconds / 3600, seconds / 60 % 60, seconds % 60);
  else
    swprintf(out, 32, L"%02llu:%02llu", seconds / 60, seconds % 60);
}

static int64_t control_rail_time(struct control_timeline t, unsigned dx, unsigned length) {
  // A click at either extreme reaches the first or the last sample.
  if (!length || !dx || t.end <= t.first) return t.first;
  if (dx >= length) return t.end - 1;
  uint64_t span = pts_interval(t.first, t.end);
  uint64_t offset = (span / length) * dx + ((span % length) * dx) / length;
  return (int64_t)((uint64_t)t.first + offset);
}

static int64_t control_scrub_time(struct control_timeline t, RECT bar, int x) {
  return control_rail_time(t, x <= bar.left ? 0u : (unsigned)x - (unsigned)bar.left,
                           (unsigned)max(0, bar.right - bar.left - 1));
}

// Keep the fraction at button-up. The client can resize before the duration
// arrives. Resolve against exactly the same timeline as hover and direct clicks.
static void dispatch_rail_seek(struct playback* play) {
  struct deferred_seek q = play->deferred;
  struct control_timeline t = control_timeline(play);
  if (t.end <= t.first && t.pending && !t.failed) return;
  play->deferred.kind = SEEK_IDLE;
  MS_TRACE(SEEK_RAIL_SPAN, q.value, q.rail_last, t.first, t.end);
  if (t.end > t.first) control_seek(play, t, control_rail_time(t, q.value, q.rail_last));
  else if (!t.failed && !play->notice) notice(play, L"Seeking is unavailable for this file");
  if (play->control_state == queued_scrub_status) title_update(play);
}

static void control_scrub(struct playback* play, RECT bar, int x) {
  unsigned last = (unsigned)(bar.right - bar.left - 1);
  unsigned dx = x <= bar.left ? 0u : min(last, (unsigned)x - (unsigned)bar.left);
  play->deferred = (struct deferred_seek){.kind = SEEK_RAIL, .value = dx, .rail_last = last};
  dispatch_rail_seek(play);
  if (play->deferred.kind == SEEK_RAIL) {
    // A held frame-step would otherwise supersede the click on the next tick.
    release_step_key(play, false);
    MS_TRACE(SEEK_RAIL_DEFER, dx, last, play->seek_serial, play->paused);
    title_update(play);
    repaint_controls(play);
  }
}

struct control_marks {
  int positions[CONTROL_CHAPTER_LIMIT];
  int count;
  int64_t previous, next;
  bool have_previous, have_next;
  wchar_t hover_name[96], previous_name[96], next_name[96];
};

// One-based indices. Copy names before dropping the metadata lock.
static void control_chapter_label(struct playback* play, unsigned number, wchar_t* name) {
  if (!number) return;
  const struct control_chapter* m = &play->control_chapters[number - 1];
  if (m->name[0]) wmemcpy(name, m->name, 96);
  else swprintf(name, 96, L"Chapter %u", number);
}

static int control_timeline_x(struct control_timeline t, RECT seek, int64_t time) {
  if (t.end <= t.first || time <= t.first || seek.right <= seek.left) return seek.left;
  if (time >= t.end) return seek.right - 1;
  double fraction = (double)pts_interval(t.first, time) / pts_interval(t.first, t.end);
  return seek.left + (int)(0.5 + fraction * (seek.right - seek.left - 1));
}

// Metadata is sorted when published. Chapter labels apply to the entire
// half-open interval up to the next visible start. They do not snap the
// cursor, seek position, drag thumb or preview to the start of the chapter.
static struct control_marks control_markers(struct playback* play, struct control_timeline t,
                                            RECT seek, POINT pointer) {
  struct control_marks marks = {0};
  if (t.end <= t.first) return marks;
  bool draw = !IsRectEmpty(&seek);
  bool hover = PtInRect(&seek, pointer);
  int64_t at = hover ? control_scrub_time(t, seek, pointer.x) : t.first;
  // The frame containing the selected start may have an earlier PTS.
  // Use the requested time for chapter navigation and its tooltips only.
  int64_t position = play->chapter_selected && !t.audio_only && !play->ended
      ? play->chapter_position : t.position;
  int64_t here = t.first;
  unsigned current = 0, previous = 0, next = 0, label = 0;
  EnterCriticalSection(&play->mutex);
  for (unsigned i = 0; i < play->control_chapter_count; ++i) {
    const struct control_chapter* m = &play->control_chapters[i];
    if (!m->visible || m->time_ns > INT64_MAX) continue;
    int64_t timestamp = (int64_t)m->time_ns;
    if (timestamp >= t.end) break;
    if (timestamp <= position) {
      if (current && timestamp > here) {
        marks.previous = here;
        previous = current;
      }
      here = max(t.first, timestamp);
      current = i + 1;
    } else if (!next || timestamp == marks.next) {
      marks.next = timestamp;
      next = i + 1;
    }
    if (!draw) continue;
    if (hover && timestamp <= at) label = i + 1;
    int x = control_timeline_x(t, seek, timestamp);
    // First pixel belonging to this chapter. Rounding down by half a
    // pixel can put the label several seconds before a long chapter.
    if (x + 1 < seek.right && control_scrub_time(t, seek, x) < timestamp) ++x;
    if (!marks.count || marks.positions[marks.count - 1] != x)
      marks.positions[marks.count++] = x;
  }
  marks.have_previous = previous != 0;
  marks.have_next = next != 0;
  control_chapter_label(play, previous, marks.previous_name);
  control_chapter_label(play, next, marks.next_name);
  control_chapter_label(play, label, marks.hover_name);
  LeaveCriticalSection(&play->mutex);
  return marks;
}

static void control_chapter_key(struct playback* play, bool next) {
  struct control_timeline t = control_timeline(play);
  struct control_marks marks = control_markers(play, t, (RECT){0}, (POINT){-1, -1});
  if (!(next ? marks.have_next : marks.have_previous)) return;
  int64_t target = next ? marks.next : marks.previous;
  unsigned prior = play->seek_serial;
  control_seek(play, t, target);
  if (!t.audio_only && play->seek_serial != prior) {
    play->chapter_selected = true;
    play->chapter_position = target;
  }
}

enum control_button {
  CONTROL_NONE, CONTROL_TOGGLE, CONTROL_BACK, CONTROL_AHEAD,
  CONTROL_PREVIOUS, CONTROL_NEXT, CONTROL_MUTE, CONTROL_VOLUME, CONTROL_STATUS,
};

static enum control_button control_hit(const struct control_layout* l, POINT p) {
  if (PtInRect(&l->toggle, p)) return CONTROL_TOGGLE;
  if (PtInRect(&l->back, p)) return CONTROL_BACK;
  if (PtInRect(&l->ahead, p)) return CONTROL_AHEAD;
  if (PtInRect(&l->previous, p)) return CONTROL_PREVIOUS;
  if (PtInRect(&l->next, p)) return CONTROL_NEXT;
  if (PtInRect(&l->mute, p)) return CONTROL_MUTE;
  if (PtInRect(&l->volume, p)) return CONTROL_VOLUME;
  return PtInRect(&l->status, p) ? CONTROL_STATUS : CONTROL_NONE;
}

// Keep the pre-index and sub-percent states distinct from a measured
// zero. Only the UI thread manages the feed's lifetime and the grid.
enum { PREVIEWS_INDEXING = -2, PREVIEWS_STARTED = -3, PREVIEWS_SCAN = -4 };

static int control_preview_progress(const struct playback* play, const struct thumbnail_grid* grid) {
  if (!grid) return -1;
  if (!grid->map.count) {
    if (!grid->first || !play->thumbnail_feed) return -1;
    return grid->scan ? PREVIEWS_SCAN - (int)(grid->scan - 1) : PREVIEWS_INDEXING;
  }
  int percent = thumbnail_percent(grid);
  return !percent && grid->covered ? PREVIEWS_STARTED : percent;
}

static void control_progress_text(wchar_t text[24], int state, bool compact) {
  const wchar_t* prefix = compact ? L"" : L"Previews ";
  if (state <= PREVIEWS_SCAN)
    swprintf(text, 24, compact ? L"I%d%%" : L"Indexing %d%%", PREVIEWS_SCAN - state);
  else if (state == PREVIEWS_INDEXING)
    swprintf(text, 24, L"%ls", compact ? L"..." : L"Indexing...");
  else if (state == PREVIEWS_STARTED)
    swprintf(text, 24, L"%ls<1%%", prefix);
  else
    swprintf(text, 24, L"%ls%d%%", prefix, state);
}

struct strip_key {
  int width, height, dpi;
  int previews;
  unsigned volume;
  bool audio, muted, loaded, playing, ended, previous, next, known;
  enum control_button hot;
  uint64_t elapsed, duration;
  wchar_t status[sizeof ((struct playback*)0)->control_status / sizeof(wchar_t)];
  wchar_t detail[sizeof ((struct playback*)0)->control_detail / sizeof(wchar_t)];
};

static void control_button_label(wchar_t* out, size_t count, const struct strip_key* k,
                                 const struct control_marks* marks) {
  const wchar_t* action = L"";
  const wchar_t* detail = k->loaded ? L"" : L"Open media first";
  wchar_t level[48];
  switch (k->hot) {
    case CONTROL_TOGGLE:
      action = k->ended ? L"Replay (Space)" : k->playing ? L"Pause (Space)" : L"Play (Space)";
      break;
    case CONTROL_BACK: action = L"Back 5 s (Left)"; break;
    case CONTROL_AHEAD: action = L"Forward 5 s (Right)"; break;
    case CONTROL_PREVIOUS:
      action = L"Previous chapter (PgUp)";
      if (k->loaded) detail = k->previous ? marks->previous_name :
          marks->count ? L"No earlier chapter" : L"No chapters";
      break;
    case CONTROL_NEXT:
      action = L"Next chapter (PgDn)";
      if (k->loaded) detail = k->next ? marks->next_name :
          marks->count ? L"No later chapter" : L"No chapters";
      break;
    case CONTROL_MUTE:
      action = k->audio && k->muted ? L"Unmute (M)" : L"Mute (M)";
      if (k->loaded && !k->audio) detail = L"No audio";
      break;
    case CONTROL_VOLUME:
      action = L"Volume (Up / Down)";
      if (k->audio) {
        swprintf(level, 48, L"%u%%%ls", k->volume, k->muted ? L" (muted)" : L"");
        detail = level;
      } else if (k->loaded) detail = L"No audio";
      break;
    default: out[0] = 0; return;
  }
  swprintf(out, count, L"%ls%ls%ls", action, *detail ? L"  ·  " : L"", detail);
}

// Use a few stable sizes so small resizes and changing chapter names
// don't invalidate a cached preview. Preserve room above and on both
// sides, even with a tall thumbnail. Very small clients keep the label.
static SIZE control_preview_size(RECT seek, int dpi) {
  static const int widths[] = {192, 160, 128, 96, 72};
  int gap = max(1, MulDiv(3, dpi, 96));
  int max_w = (seek.right - seek.left + 1) / 2;
  int max_h = min((seek.top + 1) / 2, seek.top - MulDiv(22, dpi, 96) - 3 * gap);
  for (size_t i = 0; i < sizeof widths / sizeof *widths; ++i) {
    int w = min(384, MulDiv(widths[i], dpi, 96));
    int h = min(216, MulDiv(widths[i] * 9, dpi, 96 * 16));
    if (w <= max_w && h <= max_h) return (SIZE){w, h};
  }
  return (SIZE){0};
}

#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
#include "player-wave.inc"
#endif

static void control_hint(struct playback* play, HDC canvas, RECT seek, POINT pointer,
                         struct control_timeline t, const struct control_marks* marks,
                         const struct strip_key* k, bool status_clipped) {
  int dpi = k->dpi;
  int height = MulDiv(22, dpi, 96), gap = max(1, MulDiv(3, dpi, 96));
  RECT space = seek;
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
  if (control_wave_active(play, seek)) space.top -= control_wave_extent(play, seek.top, dpi);
#endif
  int bottom = space.top - gap, limit = seek.right - seek.left;
  if (bottom < height || limit <= 2 * gap) {
    thumbnail_cancel(play);
    return;
  }
  const struct thumbnail_image* image = NULL;
  wchar_t label[160];
  const wchar_t* text = label;
  if (PtInRect(&seek, pointer) && (t.end > t.first ||
      (play->thumbnail && play->thumbnail->grid.first))) {
    bool known = t.end > t.first;
    int64_t target = known ? control_scrub_time(t, seek, pointer.x) : INT64_MIN;
    SIZE preview = control_preview_size(space, dpi);
    image = thumbnail_request(play, target, preview.cx, preview.cy);
    wchar_t time[32], sample[32];
    time[0] = 0;
    if (known) control_time(time, pts_interval(t.first, target) / UINT64_C(1000000000));
    sample[0] = 0;
    if (image && image->sampled)
      control_time(sample, pts_interval(t.first, image->first) / UINT64_C(1000000000));
    swprintf(label, sizeof label / sizeof *label, L"%ls%ls%ls%ls%ls", time,
             image && image->draft ? L"  ·  Keyframe" :
             sample[0] ? (known ? L"  ·  Preview " : L"Preview ") : L"", sample,
             marks->hover_name[0] ? L"  ·  " : L"", marks->hover_name);
  } else {
    thumbnail_cancel(play);
    if (k->hot == CONTROL_NONE) return;
    if (k->hot == CONTROL_STATUS) {
      if (!status_clipped) return;
      text = k->detail[0] ? k->detail : k->status;
    } else {
      control_button_label(label, sizeof label / sizeof *label, k, marks);
    }
  }
  SIZE size = {0};
  GetTextExtentPoint32W(canvas, text, (int)wcslen(text), &size);
  int width = min(limit, size.cx + MulDiv(16, dpi, 96));
  if (image) width = max(min(width, limit * 4 / 5), image->width + 2*gap);
  int picture = image ? image->height + gap : 0;
  // Wrap long chapter names and the expanded status when vertical room
  // permits. The preview request size stays stable as a draft is replaced.
  bool wrap = false;
  if (size.cx > width - 2*gap) {
    RECT lines = {0, 0, width - 2*gap, 0};
    DrawTextW(canvas, text, -1, &lines, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    int room = bottom - picture - 2*gap - (image ? space.top / 8 : 0);
    if (size.cy > 0 && lines.bottom > size.cy && room >= 2*size.cy) {
      height = min(lines.bottom, (room / size.cy) * size.cy) + 2*gap;
      wrap = true;
    }
  }
  int left = max(seek.left, min(pointer.x - width / 2, seek.right - width));
  RECT box = {left, bottom - height, left + width, bottom};
  RECT card = box;
  card.top -= picture;
  HDC detached = vp9_renderer_hint_canvas(play->renderer, canvas, card);
  HGDIOBJ previous = NULL;
  if (detached) {
    canvas = detached;
    SetBkMode(canvas, TRANSPARENT);
    SetTextColor(canvas, RGB(248,248,248));
    if (play->status_font) previous = SelectObject(canvas, play->status_font);
  }
  control_fill(canvas, card, RGB(94, 94, 94));
  InflateRect(&card, -1, -1);
  control_fill(canvas, card, RGB(32, 32, 32));
  if (image) {
    int x = left + (width - image->width) / 2;
    thumbnail_draw(canvas, image, (RECT){x, box.top - image->height, x + image->width, box.top});
  }
  InflateRect(&box, -gap, wrap ? -gap : 0);
  if (wrap) DrawTextW(canvas, text, -1, &box, DT_CENTER | DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX);
  else control_text(canvas, box, text, DT_CENTER);
  if (previous) SelectObject(canvas, previous);
}

struct strip_cache {
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
  struct control_wave wave;
#endif
  HDC dc;
  HBITMAP buffer;
  HGDIOBJ original;
  int width, height;
  bool valid, status_clipped;
  int scan_drawn;
  struct strip_key key;
};

#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
static bool control_wave_animating(struct playback* play) {
  const struct control_wave* w = play->strip ? &play->strip->wave : NULL;
  return w && w->visible &&
         ((w->valid && w->reference != w->target) ||
          (w->retry && GetTickCount64() >= w->retry));
}
#endif

static void strip_close(struct strip_cache* strip) {
  if (!strip) return;
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
  control_wave_close(&strip->wave);
#endif
  if (strip->original) SelectObject(strip->dc, strip->original);
  if (strip->buffer) DeleteObject(strip->buffer);
  if (strip->dc) DeleteDC(strip->dc);
  free(strip);
}

// Only the rail and preview normally move every picture. Keep buttons and
// typography in a small software surface until their inputs actually change.
static struct strip_cache* strip_surface(struct playback* play, HDC canvas, int width, int height) {
  if (width <= 0 || height <= 0 || width > 32768 || height > 1024) return NULL;
  if (!play->strip) play->strip = calloc(1, sizeof *play->strip);
  struct strip_cache* c = play->strip;
  if (!c) return NULL;
  if (!c->dc) c->dc = CreateCompatibleDC(canvas);
  if (!c->dc) return NULL;
  if (c->width < width || c->height < height) {
    int cap = (width + 255) & ~255;
    BITMAPINFO dib = {0};
    dib.bmiHeader = (BITMAPINFOHEADER){.biSize = sizeof dib.bmiHeader,
        .biWidth = cap, .biHeight = -height, .biPlanes = 1, .biBitCount = 32};
    void* bits = NULL;
    HBITMAP b = CreateDIBSection(canvas, &dib, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!b) return NULL;
    HGDIOBJ old = SelectObject(c->dc, b);
    if (!old || old == HGDI_ERROR) {
      DeleteObject(b);
      return NULL;
    }
    if (c->buffer) DeleteObject(c->buffer);
    else c->original = old;
    c->buffer = b;
    c->width = cap;
    c->height = height;
    c->valid = false;
  }
  return c;
}

static void control_seconds(struct strip_key* key, struct control_timeline t) {
  // Derive both counters from the same boundary. Independently rounding
  // the remainder makes it change a fraction of a second before elapsed.
  uint64_t span = pts_interval(t.first, t.end);
  key->known = span != 0;
  key->duration = span / UINT64_C(1000000000);
  key->elapsed = pts_interval(t.first, t.position) / UINT64_C(1000000000);
  if (key->known) key->elapsed = min(key->elapsed, key->duration);
}

static void control_buttons(HDC canvas, const struct control_layout* l,
                            const struct strip_key* k) {
  int dpi = k->dpi;
  control_fill(canvas, (RECT){0, l->seek.bottom, l->panel.right, l->panel.bottom}, RGB(32,32,32));
  control_icon(canvas, l->toggle, k->hot == CONTROL_TOGGLE, dpi,
               k->playing ? ICON_PAUSE : ICON_PLAY, k->loaded);
  control_icon(canvas, l->back, k->hot == CONTROL_BACK, dpi, ICON_BACK, k->loaded);
  control_icon(canvas, l->ahead, k->hot == CONTROL_AHEAD, dpi, ICON_AHEAD, k->loaded);
  control_icon(canvas, l->previous, k->hot == CONTROL_PREVIOUS, dpi, ICON_PREVIOUS, k->previous);
  control_icon(canvas, l->next, k->hot == CONTROL_NEXT, dpi, ICON_NEXT, k->next);
  control_icon(canvas, l->mute, k->hot == CONTROL_MUTE, dpi,
               control_speaker(k->audio, k->muted, k->volume), k->audio);
  const RECT groups[] = {l->back, l->previous};
  for (int i = 0; i < 2; ++i) {
    RECT group = groups[i];
    if (IsRectEmpty(&group)) continue;
    int x = group.left - MulDiv(3, dpi, 96);
    int dy = MulDiv(4, dpi, 96);
    control_fill(canvas, (RECT){x, group.top + dy, x + 1, group.bottom - dy}, RGB(98,98,98));
  }
  if (!IsRectEmpty(&l->volume)) {
    RECT meter = l->volume;
    int mid = (meter.top + meter.bottom) / 2;
    meter.top = mid - MulDiv(5, dpi, 96);
    meter.bottom = mid + MulDiv(5, dpi, 96);
    control_fill(canvas, meter, RGB(5,5,5));
    InflateRect(&meter, -1, -1);
    control_fill(canvas, meter, k->audio ? RGB(55,55,55) : RGB(41,41,41));
    if (k->audio) {
      meter.right = meter.left + MulDiv(meter.right - meter.left, (int)k->volume, 100);
      control_fill(canvas, meter, k->muted ? RGB(79,79,79) :
          k->hot == CONTROL_VOLUME ? RGB(141,199,222) : RGB(173,184,190));
    }
  }
}

static bool control_status(HDC canvas, const struct control_layout* l,
                           const struct strip_key* k, HFONT font, int* scan) {
  *scan = -1;
  int dpi = k->dpi;
  control_fill(canvas, (RECT){0, l->status.top, l->panel.right, l->panel.bottom}, RGB(2,2,2));
  if (IsRectEmpty(&l->status)) return false;
  HGDIOBJ old = font ? SelectObject(canvas, font) : NULL;
  SetBkMode(canvas, TRANSPARENT);
  SetTextColor(canvas, RGB(245,245,245));
  wchar_t elapsed[32], remaining[32], time[72];
  control_time(elapsed, k->elapsed);
  if (k->known) {
    control_time(remaining, k->duration - k->elapsed);
    swprintf(time, 72, L"−%ls  /  %ls", remaining, elapsed);
  } else {
    swprintf(time, 72, L"--:--  /  %ls", elapsed);
  }
  SIZE length = {0};
  GetTextExtentPoint32W(canvas, time, (int)wcslen(time), &length);
  RECT text = l->status;
  int reserve = max(length.cx + MulDiv(10, dpi, 96), MulDiv(114, dpi, 96));
  text.right = max(text.left, text.right - reserve);
  // Protect the clock and a readable transport state first. Reserve
  // a stable width for the counter so each digit change leaves the
  // track labels in place. The status tooltip retains the full labels.
  if (k->previews != -1) {
    int gap = MulDiv(10, dpi, 96);
    int available = text.right - text.left - gap - MulDiv(72, dpi, 96);
    const wchar_t* full = L"Previews 100%";
    GetTextExtentPoint32W(canvas, full, (int)wcslen(full), &length);
    SIZE scan_width;
    if (GetTextExtentPoint32W(canvas, L"Indexing 99%", 12, &scan_width))
      length.cx = max(length.cx, scan_width.cx);
    bool compact = length.cx > available;
    if (compact) {
      GetTextExtentPoint32W(canvas, L"100%", 4, &length);
      if (GetTextExtentPoint32W(canvas, L"I99%", 4, &scan_width))
        length.cx = max(length.cx, scan_width.cx);
    }
    if (length.cx <= available) {
      wchar_t progress[24];
      control_progress_text(progress, k->previews, compact);
      RECT counter = text;
      counter.left = counter.right - length.cx;
      control_text(canvas, counter, progress, DT_RIGHT);
      if (k->previews <= PREVIEWS_SCAN) *scan = PREVIEWS_SCAN - k->previews;
      text.right = counter.left - gap;
    }
  }
  const wchar_t* caption = k->status;
  if (k->detail[0] &&
      GetTextExtentPoint32W(canvas, k->detail, (int)wcslen(k->detail), &length) &&
      length.cx <= text.right - text.left)
    caption = k->detail;
  GetTextExtentPoint32W(canvas, caption, (int)wcslen(caption), &length);
  if (text.right > text.left) control_text(canvas, text, caption, DT_LEFT);
  control_text(canvas, l->status, time, DT_RIGHT);
  if (old) SelectObject(canvas, old);
  return k->detail[0] || length.cx > text.right - text.left;
}

static void control_ticks(HDC canvas, RECT rail, const struct control_marks* marks) {
  // A chapter tick is a one-pixel vertical line. Batch dense chapter
  // tables in one call. A cosmetic line excludes the bottom endpoint.
  COLORREF color = RGB(186,186,186);
  if (marks->count >= 8) {
    POINT points[CONTROL_CHAPTER_LIMIT * 2];
    DWORD lengths[CONTROL_CHAPTER_LIMIT];
    for (int i = 0; i < marks->count; ++i) {
      points[2*i] = (POINT){marks->positions[i], rail.top};
      points[2*i+1] = (POINT){marks->positions[i], rail.bottom};
      lengths[i] = 2;
    }
    HGDIOBJ old = SelectObject(canvas, GetStockObject(DC_PEN));
    if (old && old != HGDI_ERROR) {
      COLORREF prior = SetDCPenColor(canvas, color);
      bool ok = prior != CLR_INVALID && PolyPolyline(canvas, points, lengths, marks->count);
      if (prior != CLR_INVALID) SetDCPenColor(canvas, prior);
      SelectObject(canvas, old);
      if (ok) return;
    }
  }
  for (int i = 0; i < marks->count; ++i) {
    int x = marks->positions[i];
    control_fill(canvas, (RECT){x, rail.top, x + 1, rail.bottom}, color);
  }
}

static int draw_strip(struct playback* play, HDC canvas, RECT area, int dpi,
                      struct control_layout l, int* scan) {
  struct control_timeline t = control_timeline(play);
  POINT p = {play->controls_x, play->controls_y};
  if (!play->controls_hover && !play->controls_seek && !play->controls_volume)
    p = (POINT){-1, -1};
  if (play->controls_seek && !IsRectEmpty(&l.seek)) {
    p.x = max(l.seek.left, min(p.x, l.seek.right - 1));
    p.y = l.seek.top;
  } else if (play->controls_volume) {
    p.x = max(l.volume.left, min(p.x, l.volume.right - 1));
    p.y = l.volume.top;
  }
  struct control_marks marks = control_markers(play, t, l.seek, p);
  struct strip_key k;
  memset(&k, 0, sizeof k);
  k.width = area.right;
  k.height = area.bottom - l.seek.bottom;
  k.dpi = dpi;
  k.previews = control_preview_progress(play, play->thumbnail ? &play->thumbnail->grid : NULL);
  k.audio = play->controls_audio;
  k.volume = play->volume;
  k.muted = play->muted;
  k.loaded = play->path[0] != 0;
  k.playing = k.loaded && wants_forward_playback(play);
  k.ended = play->ended;
  k.previous = marks.have_previous;
  k.next = marks.have_next;
  k.hot = control_hit(&l, p);
  control_seconds(&k, t);
  wmemcpy(k.status, play->control_status, wcslen(play->control_status) + 1);
  wmemcpy(k.detail, play->control_detail, wcslen(play->control_detail) + 1);
  struct strip_cache* cache = strip_surface(play, canvas, k.width, k.height);
  if (cache && (!cache->valid || memcmp(&cache->key, &k, sizeof k))) {
    SetViewportOrgEx(cache->dc, 0, -l.seek.bottom, NULL);
    // Clock and progress changes never alter the transport icons.
    const struct strip_key* b = &cache->key;
    if (!cache->valid || b->width != k.width || b->height != k.height || b->dpi != k.dpi ||
        b->volume != k.volume || b->audio != k.audio || b->muted != k.muted ||
        b->loaded != k.loaded || b->playing != k.playing || b->previous != k.previous ||
        b->next != k.next || b->hot != k.hot) control_buttons(cache->dc, &l, &k);
    cache->status_clipped = control_status(cache->dc, &l, &k, play->status_font, &cache->scan_drawn);
    SetViewportOrgEx(cache->dc, 0, 0, NULL);
    memcpy(&cache->key, &k, sizeof k);
    cache->valid = true;
  }
  bool status_clipped = cache && cache->status_clipped;
  if (cache) *scan = cache->scan_drawn;
  if (!cache || !BitBlt(canvas, 0, l.seek.bottom, k.width, k.height, cache->dc, 0, 0, SRCCOPY)) {
    control_buttons(canvas, &l, &k);
    status_clipped = control_status(canvas, &l, &k, play->status_font, scan);
  }

  control_fill(canvas, (RECT){0, l.panel.top, area.right, l.seek.bottom}, RGB(32,32,32));
  if (IsRectEmpty(&l.seek)) {
    thumbnail_cancel(play);
    return -1;
  }
  int x = -1;
  RECT rail = l.seek;
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
  // Keep the prepared graph cached when the pointer leaves the rail.
  RECT graph = control_wave_box(play, &l, dpi);
  if (cache) cache->wave.visible = !IsRectEmpty(&graph);
  if (cache && cache->wave.visible) control_wave_draw(play, canvas, graph, t, &cache->wave);
#endif
  InflateRect(&rail, 0, -MulDiv(4, dpi, 96));
  control_fill(canvas, rail, RGB(3,3,3));
  InflateRect(&rail, 0, -1);
  control_fill(canvas, rail, RGB(58,58,58));
  if (t.end > t.first) {
    x = play->controls_seek ? p.x : control_timeline_x(t, rail, t.position);
    RECT filled = rail;
    filled.right = x;
    control_fill(canvas, filled, RGB(46,102,128));
    control_ticks(canvas, rail, &marks);
    int w = max(1, MulDiv(1, dpi, 96));
    control_fill(canvas, (RECT){max(rail.left, x - w), rail.top - 1,
                 min(rail.right, x + w + 1), rail.bottom + 1}, RGB(135,217,255));
  }
  SetBkMode(canvas, TRANSPARENT);
  SetTextColor(canvas, RGB(248,248,248));
  HGDIOBJ old = play->status_font ? SelectObject(canvas, play->status_font) : NULL;
  control_hint(play, canvas, l.seek, p, t, &marks, &k, status_clipped);
  if (old) SelectObject(canvas, old);
  return x;
}

// Pointer and thumbnail events should not replay a video picture or wait
// for a free flip slot. Keep regular paints synchronized with Present, and
// permit a controls-only commit only over a known clean composed picture.
static bool update_strip(struct playback* play, HDC video, RECT area) {
  LARGE_INTEGER start = {0};
  if (present_log) QueryPerformanceCounter(&start);
  int dpi = (int)window_dpi(play->window);
  struct control_layout l = control_geometry(area.right, area.bottom, dpi);
  bool show = !play->fullscreen || play->controls_hover || play->controls_seek || play->controls_volume;
  RECT panel = show ? l.panel : (RECT){0};
  HDC canvas = vp9_renderer_control_canvas(play->renderer, video, area, panel, play->fullscreen);
  if (!canvas) canvas = video;
  int position = -1, status = 0;
  if (canvas) {
    int scan = -1;
    if (show) position = draw_strip(play, canvas, area, dpi, l, &scan);
    else thumbnail_cancel(play);
    if (present_log && scan >= 0)
      present_note('j', play->media_generation, scan, start.QuadPart, 0, 0, 0);
    status = video ? 2 : vp9_renderer_update_controls(play->renderer, play->window) ? 1 : -1;
  }
  if (present_log)
    present_note('L', play->seek_serial, play->media_generation,
                 play->controls_hover || play->controls_seek ? play->controls_x : -1,
                 position, start.QuadPart, status);
  return status > 0;
}

static void draw_controls(struct playback* play, HDC canvas, RECT area) {
  update_strip(play, canvas, area);
}

static bool redraw_composed_controls(struct playback* play) {
  RECT area;
  return GetClientRect(play->window, &area) && !IsRectEmpty(&area) &&
         update_strip(play, NULL, area);
}
