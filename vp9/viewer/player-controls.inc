// The control strip is painted with the existing SDR overlay. Fullscreen
// leaves the video viewport unchanged and overlays controls on mouse entry.
struct control_layout {
  RECT panel, seek, toggle, back, ahead, previous, next, mute, volume, status;
};

struct control_timeline {
  int64_t first, end, position;
  bool audio_only;
};

enum { CONTROL_HEIGHT = 82, CONTROL_SEEK_HEIGHT = 24, CONTROL_BUTTON = 32 };

static int control_height(struct playback* play) {
  return MulDiv(CONTROL_HEIGHT, window_dpi(play->window), 96);
}

static struct control_layout control_layout(struct playback* play, RECT client) {
  int dpi = (int)window_dpi(play->window);
  int top = max(0, client.bottom - control_height(play));
  int pad = MulDiv(8, dpi, 96), seek_h = MulDiv(CONTROL_SEEK_HEIGHT, dpi, 96);
  int unit = MulDiv(CONTROL_BUTTON, dpi, 96), gap = max(1, MulDiv(4, dpi, 96));
  int row = top + seek_h + 1, step = unit + gap, status_top = row + unit + 1;
  int right = max(pad, client.right - pad);
  int mute = right - MulDiv(128, dpi, 96);
  struct control_layout l = {
    .panel = {0, top, client.right, client.bottom},
    .seek = {pad, top, right, top + seek_h},
    .status = {pad, status_top, right, client.bottom},
  };
  RECT* buttons[] = {&l.toggle, &l.back, &l.ahead, &l.previous, &l.next};
  int x = pad;
  for (size_t i = 0; i < sizeof buttons / sizeof *buttons && x + unit <= right; ++i) {
    *buttons[i] = (RECT){x, row, x + unit, row + unit};
    x += step;
  }
  if (mute >= x && mute + step < right) {
    l.mute = (RECT){mute, row, mute + unit, row + unit};
    l.volume = (RECT){mute + step, row, right, row + unit};
  }
  return l;
}

static struct control_timeline control_timeline(struct playback* play) {
  struct control_timeline t = {.position = play->visible.timestamp_ns};
  EnterCriticalSection(&play->mutex);
  if (play->video_timing.count) {
    t.first = play->video_timing.first_pts_ns;
    t.end = play->video_timing.end_pts_ns;
    if (play->pending_step) {
      int64_t start, end;
      if (video_index_frame_interval(play->index, play->step_index, &start, &end))
        t.position = start;
    }
  } else if (play->seek_table) {
    t.first = play->seek_first_pts;
    t.end = play->seek_end_pts;
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play->no_video && play->have_audio_extent) {
    t.audio_only = true;
    t.first = play->audio_first_ns;
    t.end = play->audio_last_ns;
    t.position = play->audio_osd_have_position ? play->audio_osd_pts : t.first;
  }
#endif
  LeaveCriticalSection(&play->mutex);
  t.position = max(t.first, t.position);
  if (t.end > t.first) t.position = min(t.position, t.end - 1);
  return t;
}

static void control_seek(struct playback* play, struct control_timeline t, int64_t target) {
  if (!play->path[0]) return;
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
  int64_t target = next ? min(t.position, INT64_MAX - step) + step
                        : max(t.position, INT64_MIN + step) - step;
  control_seek(play, t, target);
}

static void repaint_controls(struct playback* play) {
  // A paused or empty viewer may have no further scheduled video paints.
  if (play->paused || play->ended || !play->visible.pixels)
    InvalidateRect(play->window, NULL, FALSE);
  else
    play->paint_waiting = true;
}

static void control_toggle_play(struct playback* play) {
  if (!play->path[0]) return;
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

static void control_set_volume(struct playback* play, RECT bar, int x) {
  unsigned width = (unsigned)(bar.right - bar.left);
  if (!width) return;
  unsigned offset = (unsigned)(max(bar.left, min(x, bar.right)) - bar.left);
  play->volume = (unsigned)((100ULL * offset + width / 2) / width);
  play->muted = false;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  audio_output_set_volume(play->audio, play->preview, play->volume);
#endif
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
  ICON_PLAY, ICON_PAUSE, ICON_PREVIOUS, ICON_NEXT, ICON_SPEAKER, ICON_MUTED,
  ICON_BACK, ICON_AHEAD,
};

static void control_icon(HDC canvas, RECT box, POINT pointer, int dpi,
                         enum control_icon_kind icon, bool enabled) {
  if (IsRectEmpty(&box)) return;
  if (enabled && PtInRect(&box, pointer)) control_fill(canvas, box, RGB(54, 60, 67));
  int x = (box.left + box.right) / 2, y = (box.top + box.bottom) / 2;
  int s = max(3, MulDiv(6, dpi, 96));
  COLORREF color = enabled ? RGB(235, 239, 242) : RGB(94, 103, 111);
  if (icon == ICON_PAUSE) {
    control_fill(canvas, (RECT){x - s, y - s, x - 1, y + s}, color);
    control_fill(canvas, (RECT){x + 1, y - s, x + s, y + s}, color);
    return;
  }
  SetDCBrushColor(canvas, color);
  HGDIOBJ brush = SelectObject(canvas, GetStockObject(DC_BRUSH));
  HGDIOBJ pen = SelectObject(canvas, GetStockObject(NULL_PEN));
  if (icon <= ICON_NEXT) {
    int direction = icon == ICON_PREVIOUS ? -1 : 1;
    POINT triangle[] = {{x - direction*s, y - s}, {x + direction*s, y},
                        {x - direction*s, y + s}};
    Polygon(canvas, triangle, 3);
    if (icon >= ICON_PREVIOUS) {
      int bar = x + direction*(s + 1);
      control_fill(canvas, (RECT){bar, y - s, bar + 2, y + s}, color);
    }
  } else if (icon == ICON_BACK || icon == ICON_AHEAD) {
    // Circular skip arrows distinguish these from the chapter buttons.
    int direction = icon == ICON_BACK ? -1 : 1;
    POINT line[] = {{x - direction*s, y + 3}, {x - direction*s, y},
                    {x - direction*(s - 2), y - s + 2}, {x, y - s},
                    {x + direction*(s - 2), y - s + 2}, {x + direction*s, y},
                    {x + direction*s, y + 3}, {x + direction*(s - 2), y + s},
                    {x + direction*2, y + s + 1}};
    SetDCPenColor(canvas, color);
    SelectObject(canvas, GetStockObject(DC_PEN));
    Polyline(canvas, line, sizeof line / sizeof *line);
    SelectObject(canvas, GetStockObject(NULL_PEN));
    POINT arrow[] = {{x - direction*(s + 1), y + s + 1},
                     {x - direction*(s + 3), y + 1}, {x - direction*(s - 4), y + 2}};
    Polygon(canvas, arrow, 3);
  } else {
    POINT speaker[] = {{x - s - 3, y - 2}, {x - s, y - 2}, {x, y - s},
                       {x, y + s}, {x - s, y + 2}, {x - s - 3, y + 2}};
    Polygon(canvas, speaker, 6);
    SetDCPenColor(canvas, icon == ICON_SPEAKER ? color : RGB(232, 179, 100));
    SelectObject(canvas, GetStockObject(DC_PEN));
    if (icon == ICON_SPEAKER) {
      SelectObject(canvas, GetStockObject(NULL_BRUSH));
      Arc(canvas, x - 3, y - s - 1, x + s + 3, y + s + 1,
          x + s, y + s, x + s, y - s);
    } else {
      MoveToEx(canvas, x + 3, y - 3, NULL);
      LineTo(canvas, x + 9, y + 3);
      MoveToEx(canvas, x + 3, y + 3, NULL);
      LineTo(canvas, x + 9, y - 3);
    }
  }
  SelectObject(canvas, pen);
  SelectObject(canvas, brush);
}

static void control_time(wchar_t* out, int64_t ns) {
  unsigned long long seconds = (unsigned long long)max(ns, 0) / 1000000000;
  if (seconds >= 3600)
    swprintf(out, 32, L"%llu:%02llu:%02llu", seconds / 3600, seconds / 60 % 60, seconds % 60);
  else
    swprintf(out, 32, L"%02llu:%02llu", seconds / 60, seconds % 60);
}

static double control_fraction(RECT rect, int x) {
  return rect.right > rect.left ? (double)(max(rect.left, min(x, rect.right)) - rect.left) /
                                  (rect.right - rect.left) : 0.0;
}

static int64_t control_scrub_time(struct control_timeline t, RECT bar, int x) {
  uint64_t span = pts_interval(t.first, t.end);
  double offset = (double)span * control_fraction(bar, x);
  if (offset >= (double)span || offset >= (double)INT64_MAX) return t.end;
  return t.first + (int64_t)offset;
}

enum { MAX_CONTROL_MARKS = 96 };

struct control_marks {
  int positions[MAX_CONTROL_MARKS];
  int count, hover_x;
  int64_t hover_time, previous, next;
  bool have_previous, have_next;
  wchar_t hover_name[96];
};

static int control_timeline_x(struct control_timeline t, RECT seek, int64_t time) {
  double fraction = (double)pts_interval(t.first, time) / pts_interval(t.first, t.end);
  return seek.left + (int)(0.5 + fraction * (seek.right - seek.left - 1));
}

static struct control_marks control_markers(struct playback* play, struct control_timeline t,
                                            RECT seek, POINT pointer) {
  struct control_marks marks = {0};
  if (t.end <= t.first || IsRectEmpty(&seek)) return marks;
  int nearest = max(1, MulDiv(7, window_dpi(play->window), 96));
  bool hover = PtInRect(&seek, pointer);
  int64_t here = t.first;
  bool have_here = false;
  EnterCriticalSection(&play->mutex);
#ifdef WUFFS_VIEWER_AV1
  const struct matroska_program* program = video_index_program(play->index);
  size_t available = program ? program->count : play->control_chapter_count;
#else
  size_t available = play->control_chapter_count;
#endif
  for (size_t i = 0; i < available && i < MAX_CONTROL_MARKS; ++i) {
    int64_t timestamp;
    const struct control_chapter* mark = NULL;
#ifdef WUFFS_VIEWER_AV1
    if (program) {
      const struct matroska_span* part = &program->spans[i];
      timestamp = part->begin_ns;
      if (!part->source) {
        for (unsigned j = 0; j < play->control_chapter_count; ++j) {
          if (part->chapter_uid && play->control_chapters[j].uid == part->chapter_uid) {
            mark = &play->control_chapters[j];
            break;
          }
        }
      }
    } else
#endif
    {
      mark = &play->control_chapters[i];
      if (mark->time_ns > INT64_MAX) continue;
      timestamp = (int64_t)mark->time_ns;
    }
    if ((mark && !mark->visible) || timestamp < t.first || timestamp >= t.end) continue;
    if (timestamp <= t.position && (!have_here || timestamp > here)) {
      if (have_here) {
        marks.previous = here;
        marks.have_previous = true;
      }
      here = timestamp;
      have_here = true;
    } else if (have_here && timestamp < here &&
               (!marks.have_previous || timestamp > marks.previous)) {
      marks.previous = timestamp;
      marks.have_previous = true;
    } else if (timestamp > t.position && (!marks.have_next || timestamp < marks.next)) {
      marks.next = timestamp;
      marks.have_next = true;
    }
    int x = control_timeline_x(t, seek, timestamp);
    marks.positions[marks.count++] = x;
    int distance = abs(pointer.x - x);
    if (hover && distance < nearest) {
      nearest = distance;
      marks.hover_x = x;
      marks.hover_time = timestamp;
      if (mark && mark->name[0]) {
        wmemcpy(marks.hover_name, mark->name, sizeof marks.hover_name / sizeof *marks.hover_name);
      } else {
        swprintf(marks.hover_name, sizeof marks.hover_name / sizeof *marks.hover_name,
                 L"Chapter %u", (unsigned)i + 1);
      }
    }
  }
  LeaveCriticalSection(&play->mutex);
  return marks;
}

static void control_seek_chapter(struct playback* play, RECT seek, bool next) {
  struct control_timeline t = control_timeline(play);
  struct control_marks marks = control_markers(play, t, seek, (POINT){-1, -1});
  if (next ? marks.have_next : marks.have_previous)
    control_seek(play, t, next ? marks.next : marks.previous);
}

static void draw_chapter_marks(HDC canvas, RECT seek, POINT pointer, int dpi,
                               struct control_timeline t, const struct control_marks* marks) {
  int middle = (seek.top + seek.bottom) / 2;
  int half = MulDiv(7, dpi, 96);
  for (int i = 0; i < marks->count; ++i) {
    int x = marks->positions[i];
    control_fill(canvas, (RECT){x, middle - half, x + 1, middle + half}, RGB(232, 179, 100));
  }
  int label_height = MulDiv(24, dpi, 96), gap = max(1, MulDiv(3, dpi, 96));
  if (t.end > t.first && PtInRect(&seek, pointer) && seek.top >= label_height + gap) {
    wchar_t time[32], label[132];
    bool chapter = marks->hover_name[0] != 0;
    int64_t target = chapter ? marks->hover_time : control_scrub_time(t, seek, pointer.x);
    control_time(time, (int64_t)min(pts_interval(t.first, target), (uint64_t)INT64_MAX));
    swprintf(label, sizeof label / sizeof *label, L"%ls%ls%ls",
             time, chapter ? L"  ·  " : L"", marks->hover_name);
    SIZE size = {0};
    GetTextExtentPoint32W(canvas, label, (int)wcslen(label), &size);
    int width = min(seek.right - seek.left, size.cx + MulDiv(16, dpi, 96));
    int anchor = chapter ? marks->hover_x : pointer.x;
    int left = max(seek.left, min(anchor - width / 2, seek.right - width));
    RECT box = {left, seek.top - label_height - gap, left + width, seek.top - gap};
    control_fill(canvas, box, RGB(41, 47, 53));
    control_text(canvas, box, label, DT_CENTER);
  }
}

static void draw_controls(struct playback* play, HDC canvas, RECT area) {
  struct control_layout l = control_layout(play, area);
  struct control_timeline t = control_timeline(play);
  POINT pointer = {play->controls_x, play->controls_y};
  if (!play->controls_hover && !play->controls_seek && !play->controls_volume)
    pointer = (POINT){-1, -1};
  struct control_marks marks = control_markers(play, t, l.seek, pointer);
  control_fill(canvas, l.panel, RGB(23, 28, 33));
  SetBkMode(canvas, TRANSPARENT);
  SetTextColor(canvas, RGB(226, 234, 239));
  RECT rail = l.seek;
  int mid = (rail.top + rail.bottom) / 2;
  rail.top = mid - 2;
  rail.bottom = mid + 2;
  control_fill(canvas, rail, RGB(63, 76, 86));
  if (t.end > t.first && rail.right > rail.left) {
    int64_t shown = t.position;
    if (play->controls_seek)
      shown = marks.hover_name[0] ? marks.hover_time : control_scrub_time(t, l.seek, pointer.x);
    int x = control_timeline_x(t, rail, shown);
    control_fill(canvas, (RECT){rail.left, rail.top, x, rail.bottom}, RGB(85, 206, 192));
    control_fill(canvas, (RECT){max(rail.left, x - 1), mid - 4,
                                min(rail.right, x + 2), mid + 4}, RGB(226, 251, 247));
  }
  int dpi = (int)window_dpi(play->window);
  draw_chapter_marks(canvas, l.seek, pointer, dpi, t, &marks);
  control_icon(canvas, l.toggle, pointer, dpi, play->paused || play->ended ? ICON_PLAY : ICON_PAUSE,
               play->path[0] != 0);
  control_icon(canvas, l.back, pointer, dpi, ICON_BACK, play->path[0] != 0);
  control_icon(canvas, l.ahead, pointer, dpi, ICON_AHEAD, play->path[0] != 0);
  control_icon(canvas, l.previous, pointer, dpi, ICON_PREVIOUS, marks.have_previous);
  control_icon(canvas, l.next, pointer, dpi, ICON_NEXT, marks.have_next);
  control_icon(canvas, l.mute, pointer, dpi, play->muted || !play->volume ? ICON_MUTED : ICON_SPEAKER,
               true);
  if (!IsRectEmpty(&l.back)) {
    int x = l.toggle.right;
    control_fill(canvas, (RECT){x, l.toggle.top + 5, x + 1, l.toggle.bottom - 5}, RGB(66, 72, 76));
    x = l.ahead.right;
    control_fill(canvas, (RECT){x, l.toggle.top + 5, x + 1, l.toggle.bottom - 5}, RGB(66, 72, 76));
  }
  if (!IsRectEmpty(&l.volume)) {
    RECT meter = l.volume;
    mid = (meter.top + meter.bottom) / 2;
    meter.top = mid - 3;
    meter.bottom = mid + 3;
    control_fill(canvas, meter, RGB(63, 76, 86));
    meter.right = meter.left + MulDiv(meter.right - meter.left, (int)play->volume, 100);
    control_fill(canvas, meter, play->muted ? RGB(110, 125, 131) : RGB(85, 206, 192));
  }
  control_fill(canvas, (RECT){0, l.status.top, area.right, area.bottom}, RGB(15, 19, 23));
  HGDIOBJ old_font = play->status_font ? SelectObject(canvas, play->status_font) : NULL;
  wchar_t elapsed[32], remaining[32], time[72];
  control_time(elapsed, (int64_t)min(pts_interval(t.first, t.position), (uint64_t)INT64_MAX));
  if (t.end > t.first) {
    control_time(remaining, (int64_t)min(pts_interval(t.position, t.end), (uint64_t)INT64_MAX));
    swprintf(time, sizeof time / sizeof *time, L"−%ls  /  %ls", remaining, elapsed);
  } else {
    swprintf(time, sizeof time / sizeof *time, L"--:--  /  %ls", elapsed);
  }
  SIZE length = {0};
  GetTextExtentPoint32W(canvas, time, (int)wcslen(time), &length);
  RECT text = l.status;
  text.right = max(text.left, text.right - length.cx - 10);
  control_text(canvas, text, play->control_status, DT_LEFT);
  control_text(canvas, l.status, time, DT_RIGHT);
  if (old_font) SelectObject(canvas, old_font);
}
