// The display cache belongs to the window thread. Spectral analysis
// and the track reference belong to the selected audio track.
struct control_curve {
  uint16_t activity;
  uint16_t shade[15];
};

struct control_wave {
  struct wave_bin* bins;
  struct control_curve* curves;
  uint32_t* pixels;
  uint32_t palette[8][257];
  unsigned columns, rows, channels;
  uint64_t epoch;
  uintptr_t source;
  LONG media, track;
  int width, height;
  int64_t first, end;
  double reference;
  unsigned target, delay;
  uint64_t tick, next_view, retry;
  bool valid, visible;
};

static void control_wave_reset(struct control_wave* w) {
  w->source = 0;
  w->epoch = w->tick = w->next_view = w->retry = 0;
  w->target = w->delay = 0;
  w->reference = 0;
  w->valid = w->visible = false;
}

static void control_wave_close(struct control_wave* w) {
  free(w->bins);
  free(w->curves);
  free(w->pixels);
  memset(w, 0, sizeof *w);
}

// Capture keeps a scrub alive even when the pointer leaves the client.
// Moving over a transport button or dragging volume doesn't scrub.
static bool control_wave_active(const struct playback* play, RECT seek) {
  POINT pointer = {play->controls_x, play->controls_y};
  return play->controls_seek ||
         (play->controls_hover && !play->controls_volume && PtInRect(&seek, pointer));
}

// The graph belongs to the panel, but uses its own transparent layer.
// Reserve its height even while the worker is preparing the first bins,
// so the preview card doesn't jump when data arrives. The seek hit area
// and picture aspect fit are independent of this reservation.
static int control_wave_extent(const struct playback* play, int top, int dpi) {
  if (!vp9_wave_requested || !play->controls_audio || (play->wave_tried && !play->wave) ||
      (play->fullscreen && !play->controls_hover && !play->controls_seek && !play->controls_volume))
    return 0;
  // Keep the entire label even in a short client. The card can drop its
  // image before giving up the time. Never change height per subtitle cue.
  int label = MulDiv(22, dpi, 96) + max(1, MulDiv(3, dpi, 96));
  int height = min(min(96, MulDiv(48, dpi, 96)), min(top / 3, top - label));
  if (play->wave_subtitles) height = min(height, max(8, min(MulDiv(18, dpi, 96), top / 40)));
  return height >= 8 ? height : 0;
}

static RECT control_wave_box(struct playback* play, const struct control_layout* l, int dpi) {
  if (!control_wave_active(play, l->seek)) return (RECT){0};
  int height = control_wave_extent(play, l->seek.top, dpi);
  if (!height || !play->wave || l->seek.right - l->seek.left <= 2) return (RECT){0};
  return (RECT){l->seek.left + 1, l->seek.top - height, l->seek.right - 1, l->seek.top};
}

static void control_wave_palette(struct control_wave* w) {
  static const uint32_t ink[8][3] = {
      {0x299ACA, 0x61D3FA, 0xB8F2FF}, {0xDA733C, 0xFFAD67, 0xFFE0AE},
      {0x78AB42, 0xABE36A, 0xDDFFAC}, {0x976BDA, 0xC69DFF, 0xEAD8FF},
      {0xD85077, 0xFF94A9, 0xFFD9E2}, {0x24AA86, 0x64E8BF, 0xC0FFF1},
      {0xC29B2B, 0xFFDC61, 0xFFF4AE}, {0x577FDE, 0x92B2FF, 0xD6E4FF}};
  for (unsigned c = 0; c < 8; ++c) {
    for (unsigned i = 0; i <= 256; ++i) {
      unsigned half = i > 128;
      unsigned u = i - half * 128;
      uint32_t a = ink[c][half], b = ink[c][half+1];
      uint32_t rb = (a & 0xFF00FFu) * (128-u) + (b & 0xFF00FFu) * u + 0x400040u;
      uint32_t g = (a & 0x00FF00u) * (128-u) + (b & 0x00FF00u) * u + 0x004000u;
      w->palette[c][i] = ((rb >> 7) & 0xFF00FFu) | ((g >> 7) & 0x00FF00u);
    }
  }
}

// Invert the cumulative spectrum. Each knot averages the log frequency
// of 17/255 of the measured energy. A symmetric three-tap smoother with
// replicated endpoints preserves the total first moment and ordering.
// The renderer interpolates between the knot centers, bottom to top.
static void control_wave_curve(struct control_curve* out, const struct wave_bin* bin, unsigned c) {
  unsigned peak = min(32768u, bin->peak[c]);
  unsigned rms = min(peak, bin->rms[c]);
  out->activity = (uint16_t)(3 * sqrt(2.0 * rms) + sqrt(2.0 * peak) + 0.5);
  if (!out->activity) return;
  const uint8_t* spectrum = bin->band[c];
  unsigned moment[17] = {0};
  unsigned index = 1, remaining = 17;
  for (unsigned i = 0; i < 96; ++i) {
    unsigned mass = spectrum[i];
    while (mass && index <= 15) {
      unsigned take = min(remaining, mass);
      moment[index] += take * i;
      mass -= take;
      remaining -= take;
      if (!remaining) {
        ++index;
        remaining = 17;
      }
    }
    if (mass) { index = 0; break; }
  }
  if (index != 16) {
    // Unknown spectrum. Use the channel's plain hue.
    for (unsigned i = 0; i < 15; ++i) out->shade[i] = 128;
    return;
  }
  moment[0] = moment[1];
  moment[16] = moment[15];
  for (unsigned i = 0; i < 15; ++i) {
    unsigned sum = moment[i] + 2 * moment[i+1] + moment[i+2];
    out->shade[i] = (uint16_t)((sum * 256 + 3230) / 6460); // 4 * 17 * 95.
  }
}

// A single normalizer across time and channels. The track's measured
// 95th percentile reaches 78 percent height. A differentiable shoulder
// above 72 percent leaves room for isolated peaks without a hard clip.
static unsigned control_wave_height(unsigned total, double reference, unsigned height) {
  if (!total || !(reference > 0)) return 0;
  double v = 0.8 * total / reference;
  if (v > 0.72) v = 0.96 - 0.0576 / (v - 0.48);
  return (unsigned)(v * (height * 256) + 0.5);
}

// Follow reference changes in log space. An in-progress transition
// never restarts from its initial value when another group arrives.
static bool control_wave_advance(struct control_wave* w, unsigned target, uint64_t now) {
  double before = w->reference;
  uint64_t elapsed = now - w->tick;
  if (!target || !before || before == target) {
    w->reference = target;
  } else if (before != w->target && elapsed) {
    double ms = (double)min(elapsed, 64u);
    double d = log(target / before);
    if (fabs(d) < 0.001) w->reference = target;
    else {
      double change = d * (1.0 - exp(-ms / 85.0));
      double limit = 0.004 * ms;
      w->reference *= exp(max(-limit, min(limit, change)));
    }
  }
  w->target = target;
  w->tick = now;
  return before != w->reference;
}

// Q8 pixel boundaries. Integrate the linear shade over each fragment
// before premultiplying. Exact coverage at channel boundaries keeps
// adjacent layers from hiding one another in small views.
static void control_wave_raster(struct control_wave* w) {
  unsigned width = (unsigned)w->width, height = (unsigned)w->height;
  memset(w->pixels, 0, (size_t)width * height * sizeof *w->pixels);
  for (unsigned x = 0; x < width; ++x) {
    unsigned coverage = w->bins[x].coverage;
    if (!coverage) {
      if ((x & 7) < 3) w->pixels[(height-1)*width+x] = 0x583D4145u;
      continue;
    }
    const struct control_curve* curves = w->curves + x * 8;
    unsigned total = 0;
    for (unsigned c = 0; c < w->channels; ++c) total += curves[c].activity;
    unsigned extent = control_wave_height(total, w->reference, height);
    if (!extent) continue;
    unsigned opacity = 144 + (coverage * 88 + 127) / 255;
    unsigned r = 0, g = 0, b = 0, alpha = 0;
    unsigned sum = 0, from = 0;
    for (unsigned c = 0; c < w->channels; ++c) {
      if (!curves[c].activity) continue;
      sum += curves[c].activity;
      unsigned end = (sum * extent + total/2) / total;
      unsigned base = from, span = end - base;
      const uint16_t* shade = curves[c].shade;
      unsigned left = shade[0];
      for (unsigned k = 0; k <= 15; ++k) {
        unsigned right = shade[min(k, 14u)];
        unsigned hi = k == 15 ? end : base + ((2*k + 1) * span + 15) / 30;
        unsigned origin = from, length = hi - origin;
        while (from < hi) {
          unsigned y = from >> 8;
          unsigned stop = min(hi, (y+1) * 256);
          unsigned mid = (from - origin) + (stop - origin);
          unsigned key = left + ((right-left) * mid + length) / (2 * length);
          uint32_t color = w->palette[c][key];
          unsigned a = (stop * opacity >> 8) - (from * opacity >> 8);
          r += (color >> 16) * a;
          g += ((color >> 8) & 255) * a;
          b += (color & 255) * a;
          alpha += a;
          from = stop;
          if (!(stop & 255) || stop == extent) {
            w->pixels[(height-1-y)*width+x] =
                (alpha << 24) | (((r + 127) / 255) << 16) |
                (((g + 127) / 255) << 8) | ((b + 127) / 255);
            r = g = b = alpha = 0;
          }
        }
        left = right;
      }
    }
  }
}

static bool control_wave_room(struct control_wave* w, unsigned width, unsigned height) {
  if (!width || !height || width > 32768 || height > 96) return false;
  if (width <= w->columns && height <= w->rows) return true;
  unsigned cols = max(w->columns, (width + 255) & ~255u);
  unsigned rows = max(w->rows, (height + 31) & ~31u);
  struct wave_bin* bins = malloc(cols * sizeof *bins);
  struct control_curve* curves = malloc(cols * 8 * sizeof *curves);
  uint32_t* pixels = malloc(cols * rows * sizeof *pixels);
  if (!bins || !curves || !pixels) {
    free(bins);
    free(curves);
    free(pixels);
    return false;
  }
  if (!w->columns) control_wave_palette(w);
  free(w->bins);
  free(w->curves);
  free(w->pixels);
  w->bins = bins;
  w->curves = curves;
  w->pixels = pixels;
  w->columns = cols;
  w->rows = rows;
  w->next_view = w->retry = 0;
  w->delay = 0;
  w->valid = false;
  return true;
}

static bool control_wave_draw(struct playback* play, HDC canvas, RECT box,
                             struct control_timeline t, struct control_wave* w) {
  uint64_t epoch = play->wave ? wave_epoch(play->wave) : 0;
  if (!play->controls_audio || !epoch || t.pending || t.failed ||
      t.first >= t.end || IsRectEmpty(&box)) {
    control_wave_reset(w);
    return false;
  }
  int width = box.right - box.left, height = box.bottom - box.top;
  if (!control_wave_room(w, (unsigned)width, (unsigned)height)) {
    w->visible = false;
    return false;
  }
  if (w->source != (uintptr_t)play->wave || w->media != play->media_generation ||
      w->track != play->track_generation || w->first != t.first || w->end != t.end) {
    control_wave_reset(w);
    w->source = (uintptr_t)play->wave;
    w->media = play->media_generation;
    w->track = play->track_generation;
    w->first = t.first;
    w->end = t.end;
    w->visible = true;
  }
  bool dirty = w->height != height;
  w->height = height;
  if (w->width != width) {
    w->width = width;
    w->valid = false;
    w->next_view = 0;
    w->delay = 0;
  }
  uint64_t now = GetTickCount64();
  unsigned target = w->target;
  if (!w->valid || w->epoch != epoch) {
    // Coalesce updates while indexing. Never wait for the PCM worker.
    // A final skipped or contended update must retry even when paused.
    unsigned channels = 0, ref = 0;
    if (now < w->next_view) {
      w->retry = w->next_view;
    } else if (wave_reference(play->wave, &ref) &&
               wave_view(play->wave, t.first, t.end, (size_t)width, w->bins, &channels) &&
               channels && channels <= 8 && channels <= (unsigned)height) {
      for (unsigned x = 0; x < (unsigned)width; ++x) {
        if (!w->bins[x].coverage) continue;
        for (unsigned c = 0; c < channels; ++c)
          control_wave_curve(w->curves + x*8 + c, w->bins + x, c);
      }
      w->channels = channels;
      w->epoch = epoch;
      w->valid = true;
      w->delay = 0;
      w->retry = 0;
      w->next_view = now + 33;
      target = ref;
      dirty = true;
    } else {
      w->delay = w->delay ? min(500u, 2 * w->delay) : 16;
      w->retry = w->next_view = now + w->delay;
    }
    if (!w->valid) return false;
  }
  if (control_wave_advance(w, target, now) || dirty) control_wave_raster(w);
  return vp9_renderer_wave(play->renderer, canvas, box, w->pixels, (unsigned)width);
}
