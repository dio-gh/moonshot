// Native frame audition. Included by audio-output.c to reuse its WASAPI
// endpoint negotiation, cancellation and rational 48 kHz clock arithmetic.
enum { PREVIEW_PAGE = 32768, PREVIEW_SLOTS = 64, PREVIEW_WRAP_SLOTS = 8, PREVIEW_FADE = 48 };
enum preview_action { PREVIEW_STOP, PREVIEW_SLICE, PREVIEW_PRIME, PREVIEW_RUN };

struct preview_command {
  int64_t lo_ns, hi_ns, cursor_ns;
  int64_t lo, hi, cursor;  // 48 kHz frames on the file's presentation timeline.
  int direction;
  enum preview_action action;
  bool loop;
  uint64_t generation;
};

struct preview_page {
  int64_t index;
  int16_t* pcm;
};

struct audio_preview {
  struct audio_output output;  // First field for the common render service.
  SRWLOCK commands, cache;
  struct preview_command command;
  struct audio_preview_clock clock;
  HANDLE demand, ready;
  int64_t focus, eof;
  int64_t grid_origin;
  uint64_t latest_elapsed;
  bool eof_known;
  LONG no_track;
  struct preview_page pages[PREVIEW_SLOTS];
  struct preview_page wrap_pages[PREVIEW_WRAP_SLOTS];
};

struct preview_scan {
  struct audio_preview* preview;
  int64_t first_page, next_page, end_page, end_frame, copied;
  uint64_t generation;
  bool wrap;
  int16_t* pending;
};

// Use the same nearest-nanosecond sample instants as the native presenter.
// Adjacent half-open slices share one boundary, including fractional video
// rates and the 16,666,667 ns boundary corresponding to sample 800.
static int64_t preview_edge(int64_t origin, int64_t pts) {
  return pts < origin ? -(int64_t)frames_between(pts, origin, 24000) :
                         (int64_t)frames_between(origin, pts, UINT64_C(999976000));
}

static int64_t preview_cursor(const struct preview_command* c, uint64_t elapsed) {
  uint64_t first = (uint64_t)(c->direction > 0 ? c->hi - c->cursor : c->cursor - c->lo);
  if (elapsed < first) return c->cursor + c->direction * (int64_t)elapsed;
  if (!c->loop) return c->direction > 0 ? c->hi : c->lo;
  int64_t offset = (int64_t)((elapsed - first) % (uint64_t)(c->hi - c->lo));
  return c->direction > 0 ? c->lo + offset : c->hi - offset;
}

static int64_t preview_boundary(const struct audio_preview* p, int64_t pts) {
  if (!p->output.chapters) return preview_edge(p->grid_origin, pts);
  // An ordered program clips against exact rational sample instants. Use
  // ceil(pts * 48000 / 1e9) at both sides of every slice, just as the main
  // producer does. Rounded native timestamps are still used for packets.
  return pts < 0 ? -(int64_t)frames_between(pts, 0, 0)
                 : (int64_t)frames_between(0, pts, UINT64_C(999999999));
}

static void align_preview(struct audio_preview* p) {
  struct preview_command* c = &p->command;
  c->lo = preview_boundary(p, c->lo_ns);
  c->hi = preview_boundary(p, c->hi_ns);
  c->cursor = preview_boundary(p, c->cursor_ns);
  if (c->cursor < c->lo) c->cursor = c->lo;
  if (c->cursor > c->hi) c->cursor = c->hi;
  int64_t start = c->direction && c->hi > c->lo ? preview_cursor(c, 0) : c->cursor;
  int64_t frame = start - (c->direction < 0);
  p->focus = frame < 0 ? 0 : frame / PREVIEW_PAGE;
}

static struct preview_command get_preview_command(struct audio_preview* p, int64_t* focus) {
  AcquireSRWLockShared(&p->commands);
  struct preview_command c = p->command;
  if (focus) *focus = p->focus;
  ReleaseSRWLockShared(&p->commands);
  return c;
}

static void preview_focus(struct audio_preview* p, uint64_t generation, int64_t frame) {
  int64_t page = frame < 0 ? 0 : frame / PREVIEW_PAGE;
  AcquireSRWLockExclusive(&p->commands);
  bool changed = generation == p->command.generation && page != p->focus;
  if (changed) p->focus = page;
  ReleaseSRWLockExclusive(&p->commands);
  if (changed) SetEvent(p->demand);
}

static struct preview_page* find_preview_page(struct audio_preview* p, int64_t page) {
  struct preview_page* slot = &p->pages[(uint64_t)page % PREVIEW_SLOTS];
  if (slot->pcm && slot->index == page) return slot;
  slot = &p->wrap_pages[(uint64_t)page % PREVIEW_WRAP_SLOTS];
  return slot->pcm && slot->index == page ? slot : NULL;
}

static bool page_known(struct audio_preview* p, int64_t page) {
  if (page < 0) return true;
  AcquireSRWLockShared(&p->cache);
  bool known = find_preview_page(p, page) || (p->eof_known && page * PREVIEW_PAGE >= p->eof);
  ReleaseSRWLockShared(&p->cache);
  return known;
}

static bool scan_needed(void* context) {
  struct preview_scan* s = context;
  if (!active(&s->preview->output) || s->next_page >= s->end_page) return false;
  int64_t focus;
  struct preview_command c = get_preview_command(s->preview, &focus);
  if (s->wrap) return c.generation == s->generation;
  return c.direction && focus >= s->first_page && focus < s->end_page;
}

static bool publish_page(struct preview_scan* s) {
  struct audio_preview* p = s->preview;
  size_t bytes = PREVIEW_PAGE * p->output.channels * sizeof(int16_t);
  AcquireSRWLockExclusive(&p->cache);
  struct preview_page* slot = s->wrap ? &p->wrap_pages[(uint64_t)s->next_page % PREVIEW_WRAP_SLOTS] :
                                       &p->pages[(uint64_t)s->next_page % PREVIEW_SLOTS];
  int16_t* reusable = slot->pcm;
  slot->pcm = s->pending;
  slot->index = s->next_page++;
  ReleaseSRWLockExclusive(&p->cache);
  SetEvent(p->output.control);
  s->pending = reusable;
  if (s->next_page >= s->end_page) return true;
  if (!s->pending) s->pending = malloc(bytes);
  if (!s->pending) {
    fail(&p->output, "Cannot allocate the native audio preview cache.");
    return false;
  }
  memset(s->pending, 0, bytes);
  return true;
}

static bool preview_collect(void* context, const int16_t* pcm, size_t frames,
                            unsigned layout, int64_t pts) {
  struct preview_scan* s = context;
  struct audio_output* out = &s->preview->output;
  if (!scan_needed(s)) return false;
  unsigned channels = audio_pcm_channels(layout);
  uint32_t mask = audio_pcm_mask(layout);
  if (!layout_valid(channels, mask) || frames > MAX_PACKET ||
      (out->channels && (out->channels != channels || out->mask != mask))) {
    fail(out, "Unsupported native audio preview layout.");
    return false;
  }
  if (!out->channels) {
    out->channels = channels;
    out->mask = mask;
    AcquireSRWLockExclusive(&s->preview->commands);
    s->preview->grid_origin = out->chapters ? 0 : pts;
    align_preview(s->preview);
    ReleaseSRWLockExclusive(&s->preview->commands);
    SetEvent(s->preview->demand);
    SetEvent(s->preview->ready);
  }
  if (!s->pending) {
    s->pending = calloc(PREVIEW_PAGE * channels, sizeof(int16_t));
    if (!s->pending) {
      fail(out, "Cannot allocate the native audio preview cache.");
      return false;
    }
  }
  int64_t start = sample_position(s->preview->grid_origin, pts);
  int64_t end = start + (int64_t)frames;
  if (end > s->end_frame) s->end_frame = end;
  // The rendered timeline retains the first sample in an overlap and zeros
  // in an authored gap. Walk only the requested pages, even across a long gap.
  while (s->next_page < s->end_page && scan_needed(s)) {
    int64_t page_start = s->next_page * PREVIEW_PAGE;
    int64_t page_end = page_start + PREVIEW_PAGE;
    if (end <= page_start) break;
    int64_t lo = start > page_start ? start : page_start;
    if (lo < s->copied) lo = s->copied;
    int64_t hi = end < page_end ? end : page_end;
    if (hi > lo) {
      memcpy(s->pending + (size_t)(lo - page_start) * channels,
             pcm + (size_t)(lo - start) * channels,
             (size_t)(hi - lo) * channels * sizeof(int16_t));
    }
    if (end < page_end) break;
    if (!publish_page(s)) return false;
  }
  if (s->copied < end) s->copied = end;
  return scan_needed(s);
}

static unsigned __stdcall cache_preview(void* context) {
#ifdef WUFFS_VIEWER_MP4_AUDIO
  aac_pcm_pin_worker_speakers();
#endif
  struct audio_preview* p = context;
  struct audio_output* out = &p->output;
  HANDLE waits[] = {out->stop, p->demand};
  FILE* source = NULL;
  while (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
    int64_t focus;
    struct preview_command c = get_preview_command(p, &focus);
    MS_TRACE(AUDIO_PREVIEW_FOCUS, out->trace_id, c.generation, focus, c.direction);
    if (!c.direction) continue;
    bool slice = c.action == PREVIEW_SLICE;
    int64_t next = focus + (slice ? 1 : 12) * c.direction;
    if (next < 0) next = 0;
    // Keep headroom on either side for changes of direction. Restoring from
    // the file start preserves even long-lived Opus prediction and PLC state.
    int64_t first = focus - (slice ? 2 : (c.direction < 0 ? 46 : 8));
    if (first < 0) first = 0;
    struct preview_scan scan = {.preview = p, .first_page = first, .next_page = first,
                                .end_page = focus + (slice ? 3 : (c.direction < 0 ? 9 : 47))};
    if (page_known(p, focus) && page_known(p, next)) {
      if (!c.loop || c.hi <= c.lo) continue;
      int64_t low = c.lo > 0 ? c.lo / PREVIEW_PAGE : 0;
      int64_t high = c.hi > 0 ? (c.hi - 1) / PREVIEW_PAGE : 0;
      int64_t distance = c.direction > 0 ? high - focus : focus - low;
      if (distance > 24) continue;
      // Prepare the opposite end while there is still queued time on this
      // side. Its private slots cannot evict the samples currently playing.
      int64_t begin = c.direction > 0 ? low : high - PREVIEW_WRAP_SLOTS + 1;
      if (begin < low) begin = low;
      int64_t end = begin + PREVIEW_WRAP_SLOTS;
      if (end > high + 1) end = high + 1;
      bool missing = false;
      for (int64_t i = begin; i < end; ++i) missing |= !page_known(p, i);
      if (!missing) continue;
      scan.first_page = scan.next_page = begin;
      scan.end_page = end;
      scan.wrap = true;
      scan.generation = c.generation;
    }
    MS_TRACE(AUDIO_PREVIEW_FILL, out->trace_id, c.generation, scan.first_page, scan.end_page);
    if (!source) source = open_audio_source(out);
    if (!source || _fseeki64(source, 0, SEEK_SET)) {
      fail(out, "Cannot open or rewind the native audio preview.");
      break;
    }
    const char* detail = NULL;
    enum audio_decode_result result;
    if (out->decode_from) {
      // Before the first chunk the grid origin is zero. MP4 presentation
      // times are nonnegative, so that estimate never skips needed pages.
      int64_t origin;
      AcquireSRWLockShared(&p->commands);
      origin = p->grid_origin;
      ReleaseSRWLockShared(&p->commands);
      int64_t start = scan.first_page > 0 ? frames_at(origin, (uint64_t)scan.first_page * PREVIEW_PAGE)
                                          : INT64_MIN;
#ifdef WUFFS_VIEWER_AV1
      if (out->chapters) {
        result = chapter_play_audio(source, out->chapters, out->track_id,
            start, vp9_play_native_track_from, preview_collect, scan_needed, &scan, &detail);
      } else
#endif
#if defined(WUFFS_VIEWER_MKV_AUDIO) || defined(WUFFS_VIEWER_MP4_AUDIO)
      if (out->track_id) {
        result = vp9_play_native_track_from(source, out->track_id, start, preview_collect,
                                            scan_needed, &scan, &detail);
      } else
#endif
      {
        result = out->decode_from(source, start, preview_collect, scan_needed, &scan, &detail);
      }
    } else {
      result = out->decode(source, preview_collect, scan_needed, &scan, &detail);
    }
    MS_TRACE(AUDIO_PREVIEW_FILLED, out->trace_id, c.generation, result, scan.next_page);
    if (result == AUDIO_DECODE_COMPLETE && out->channels) {
      if (scan.pending && scan.next_page < scan.end_page &&
          scan.next_page * PREVIEW_PAGE < scan.end_frame) publish_page(&scan);
      AcquireSRWLockExclusive(&p->cache);
      p->eof = scan.end_frame;
      p->eof_known = true;
      ReleaseSRWLockExclusive(&p->cache);
      SetEvent(out->control);
    } else if (result == AUDIO_DECODE_NO_TRACK || (result == AUDIO_DECODE_COMPLETE && !out->channels)) {
      InterlockedExchange(&p->no_track, 1);
      SetEvent(p->ready);
      free(scan.pending);
      break;
    } else if (result == AUDIO_DECODE_ERROR && active(out)) {
      fail(out, detail ? detail : "Native audio preview decode failed.");
    }
    free(scan.pending);
    if (scan.next_page == scan.end_page || result == AUDIO_DECODE_COMPLETE) SetEvent(p->demand);
  }
#ifdef WUFFS_VIEWER_MP4_AUDIO
  aac_history_unbind();
#endif
  if (source) fclose(source);
  return 0;
}

static size_t preview_copy(struct audio_preview* p, int64_t frame, int direction,
                           int16_t* dst, size_t count) {
  unsigned channels = p->output.channels;
  AcquireSRWLockShared(&p->cache);
  if (frame < 0 || (p->eof_known && frame >= p->eof)) {
    uint64_t silence = UINT64_MAX;
    if (frame < 0 && direction > 0) silence = (uint64_t)-frame;
    if (frame >= 0 && direction < 0) silence = (uint64_t)(frame - p->eof) + 1;
    if (count > silence) count = (size_t)silence;
    memset(dst, 0, count * channels * sizeof *dst);
  } else {
    int64_t page = frame / PREVIEW_PAGE;
    size_t index = (size_t)(frame % PREVIEW_PAGE);
    struct preview_page* slot = find_preview_page(p, page);
    if (!slot) count = 0;
    if (direction > 0) {
      if (count > PREVIEW_PAGE - index) count = PREVIEW_PAGE - index;
      if (count) memcpy(dst, slot->pcm + index * channels, count * channels * sizeof *dst);
    } else {
      if (count > index + 1) count = index + 1;
      for (size_t i = 0; i < count; ++i) {
        for (unsigned ch = 0; ch < channels; ++ch) dst[i * channels + ch] = slot->pcm[(index - i) * channels + ch];
      }
    }
  }
  ReleaseSRWLockShared(&p->cache);
  return count;
}

static size_t preview_pcm(struct audio_preview* p, const struct preview_command* c,
                          uint64_t sent, int16_t* dst, size_t count, bool* ended) {
  if (c->lo >= c->hi) {
    *ended = true;
    return 0;
  }
  size_t filled = 0;
  unsigned channels = p->output.channels;
  uint64_t span = (uint64_t)(c->hi - c->lo);
  uint64_t fade = (span - 1) / 2;
  if (fade > PREVIEW_FADE) fade = PREVIEW_FADE;
  while (filled < count) {
    int64_t cursor = preview_cursor(c, sent + filled);
    uint64_t left = (uint64_t)(c->direction > 0 ? c->hi - cursor : cursor - c->lo);
    if (!left) {
      *ended = true;
      break;
    }
    int64_t frame = c->direction > 0 ? cursor : cursor - 1;
    preview_focus(p, c->generation, frame);
    size_t n = count - filled;
    if (left < n) n = (size_t)left;
    n = preview_copy(p, frame, c->direction, dst + filled * channels, n);
    if (!n) break;
    if (c->action == PREVIEW_SLICE && fade) {
      for (size_t i = 0; i < n; ++i) {
        uint64_t position = sent + filled + i;
        uint64_t edge = span - 1 - position;
        if (edge > position) edge = position;
        if (edge < fade) {
          for (unsigned ch = 0; ch < channels; ++ch) {
            int16_t* sample = dst + (filled + i) * channels + ch;
            *sample = (int16_t)((int32_t)*sample * (int32_t)edge / (int32_t)fade);
          }
        }
      }
    }
    filled += n;
    if (!c->loop && left == n) {
      *ended = true;
      break;
    }
  }
  return filled;
}

static void preview_progress(struct audio_preview* p, uint64_t generation, enum audio_state state,
                             uint64_t played, uint64_t qpc, uint64_t sent) {
  MS_TRACE(AUDIO_PREVIEW_STATE, p->output.trace_id, generation, state, played);
  AcquireSRWLockExclusive(&p->commands);
  if (p->command.generation == generation) {
    p->clock.state = state;
    p->clock.start_qpc_100ns = state == AUDIO_WAITING ? qpc : 0;
    p->output.played = (LONG64)played;
    p->output.clock_qpc = state == AUDIO_CLOCK ? (LONG64)qpc : 0;
    p->output.submitted = (LONG64)sent;
  }
  ReleaseSRWLockExclusive(&p->commands);
}


// At the fractional rate the preview plays through the Wuffs speed stage onto
// a 48 kHz endpoint, as the forward stream does (audio-speed-service.inc),
// instead of Windows SRC. Everything below counts source frames, and the
// endpoint clock converts at the 48,048 Hz stream rate. The stage takes the
// source stream, silence included, as one run from each device start, and
// stages its output until the endpoint has room.
enum { PREVIEW_STAGED = MAX_PACKET + 1024 };

static HRESULT preview_stage(const struct audio_speed_ops* ops, void* stage, const int16_t* samples,
                             unsigned channels, size_t count, int16_t* staged, uint32_t* staged_frames) {
  for (size_t done = 0; done < count;) {
    uint32_t n = count - done < AUDIO_SPEED_MAX_PUSH ? (uint32_t)(count - done) : AUDIO_SPEED_MAX_PUSH;
    if (!ops->push(stage, samples + done * channels, n)) return E_FAIL;
    done += n;
    for (;;) {
      uint32_t got = ops->pull(stage, staged + (size_t)*staged_frames * channels, PREVIEW_STAGED - *staged_frames);
      *staged_frames += got;
      if (!got || *staged_frames == PREVIEW_STAGED) break;
    }
  }
  return S_OK;
}

// Only use a measured device clock and samples actually in the endpoint.
// A resumed command or gap needs a new origin. A staged rate conversion
// can still hold samples outside the endpoint and uses its live clock.
static uint64_t preview_scheduled_start(uint64_t qpc, uint64_t raw, uint64_t base,
                                        UINT32 capacity, unsigned rate) {
  if (!qpc || !rate || raw >= base || base - raw > capacity) return 0;
  uint64_t delay = ((base - raw) * UINT64_C(10000000) + rate / 2) / rate;
  return qpc <= UINT64_MAX - delay ? qpc + delay : 0;
}

static HRESULT preview_service(struct audio_output* out, IAudioClient* client, IAudioRenderClient* render,
                               IAudioClock* clock, HANDLE event, UINT32 capacity) {
  struct audio_preview* p = (struct audio_preview*)out;
  UINT64 frequency;
  HRESULT hr = IAudioClock_GetFrequency(clock, &frequency);
  if (FAILED(hr)) return hr;
  if (!frequency) return E_FAIL;
  unsigned stream_rate = audio_output_stream_rate(out);
  HANDLE waits[] = {out->stop, out->control, event};
  AcquireSRWLockShared(&p->commands);
  uint64_t resume_generation = p->command.generation;
  uint64_t resume_played = (uint64_t)out->played;
  ReleaseSRWLockShared(&p->commands);
  struct preview_command current = {0};
  int16_t samples[OPUS_SPEAKER_CHANNELS * MAX_PACKET], tail[OPUS_SPEAKER_CHANNELS] = {0};
  uint64_t written = 0, sent = 0, device_base = 0, source_base = 0, quiet = 0;
  bool running = false, ended = true, segment = false, gap = false;
  bool tail_present = false;
  unsigned release_left = 0;
  const struct audio_speed_ops* ops = out->speed ? speed_ops : NULL;
  int16_t* staged = ops ? malloc((size_t)PREVIEW_STAGED * out->channels * sizeof *staged) : NULL;
  uint32_t staged_frames = 0;
  bool stage_started = false;
  if (ops && !staged) return E_OUTOFMEMORY;
  while (active(out)) {
    if (load(&out->switch_endpoint)) {
      hr = AUDCLNT_E_DEVICE_INVALIDATED;
      break;
    }
    UINT32 padding;
    hr = IAudioClient_GetCurrentPadding(client, &padding);
    if (FAILED(hr)) break;
    UINT64 position = 0, qpc = 0;
    hr = IAudioClock_GetPosition(clock, &position, &qpc);
    if (FAILED(hr)) break;
    if (hr != S_OK) qpc = 0;
    uint64_t raw = (uint64_t)((double)position * stream_rate / (double)frequency);
    if (!padding && raw > written) written = raw;
    struct preview_command next = get_preview_command(p, NULL);
    if (next.generation != current.generation) {
      // The endpoint may still contain previously submitted PCM. Append its
      // release and the new command on the same stream, without resetting
      // buffered samples or starting a new device clock for each tap.
      release_left = running && tail_present ? PREVIEW_FADE : 0;
      current = next;
      sent = source_base = current.generation == resume_generation ? resume_played : 0;
      segment = gap = false;
      ended = !current.direction || current.action == PREVIEW_PRIME;
    }
    uint64_t played = !segment || raw <= device_base ? source_base : source_base + raw - device_base;
    if (played > sent) played = sent;
    enum audio_state state = ended && played == sent ? AUDIO_DRAINED :
                             (segment && raw >= device_base && !gap ? AUDIO_CLOCK : AUDIO_WAITING);
    // A held command can start after previously submitted audio. Use
    // the same device position and timestamp as the running clock, and
    // only schedule samples already written to the endpoint. A gap,
    // a resumed source or a staged rate conversion needs the live clock.
    uint64_t timestamp = state == AUDIO_CLOCK ? qpc : 0;
    if (state == AUDIO_WAITING && current.action == PREVIEW_RUN && running && !ops &&
        segment && !gap && !source_base && sent) {
      timestamp = preview_scheduled_start(qpc, raw, device_base, capacity, stream_rate);
    }
    preview_progress(p, current.generation, state, played, timestamp, sent);
    if (running && state == AUDIO_DRAINED && quiet >= stream_rate) {
      // A completed tap can be shorter than the mixer's pipeline. Keep
      // submitting silence after it before putting this idle client to sleep.
      if (FAILED(hr = IAudioClient_Stop(client)) || FAILED(hr = IAudioClient_Reset(client))) break;
      running = false;
      segment = false;
      written = quiet = 0;
      source_base = sent;
      tail_present = false;
      stage_started = false;
      staged_frames = 0;
    }
    UINT32 space = capacity - padding;
    if (space > MAX_PACKET) space = MAX_PACKET;
    if (ops) {
      // Source frames whose output fits in the staging buffer.
      uint32_t room = PREVIEW_STAGED - staged_frames;
      uint32_t fits = room > 2 ? (uint32_t)((uint64_t)(room - 2) * 1000 / 1001) : 0;
      if (space > fits) space = fits;
    }
    size_t n = 0, count = 0;
    // Start the endpoint with silence to obtain a measured sample clock
    // before submitting a continuous preview. A tap never takes this path.
    if (!running && !ops && current.action == PREVIEW_RUN && !ended && !segment && !sent) {
      memset(samples, 0, space * out->channels * sizeof *samples);
      count = space;
    }
    if (space && release_left) {
      count = space < release_left ? space : release_left;
      for (size_t i = 0; i < count; ++i) {
        for (unsigned ch = 0; ch < out->channels; ++ch)
          samples[i * out->channels + ch] = (int16_t)((int32_t)tail[ch] * (int32_t)(release_left - 1 - i) /
                                                      (int32_t)release_left);
      }
      release_left -= (unsigned)count;
    }
    if (count < space && !release_left && !ended) {
      n = preview_pcm(p, &current, sent, samples + count * out->channels, space - count, &ended);
      if (current.generation != get_preview_command(p, NULL).generation) continue;
      if (n) {
        if (!segment || gap) {
          device_base = written + count;
          source_base = sent;
          segment = true;
          gap = false;
        }
        count += n;
        sent += n;
        quiet = 0;
      } else if (running && !padding && !ended && segment && !gap) {
        gap = true;
        InterlockedIncrement(&out->underruns);
      }
    }
    if ((running || count) && (ended || gap || (!segment && !n)) && count < space) {
      memset(samples + count * out->channels, 0, (space - count) * out->channels * sizeof *samples);
      quiet += space - count;
      count = space;
    }
    if (count) {
      if (ops) {
        if (!stage_started && !ops->start(out->speed, out->channels, 0)) {
          hr = E_FAIL;
          break;
        }
        stage_started = true;
        hr = preview_stage(ops, out->speed, samples, out->channels, count, staged, &staged_frames);
      } else {
        hr = submit_pcm(render, out, samples, (UINT32)count, NULL, (UINT32)count);
      }
      if (FAILED(hr)) break;
      written += count;
      tail_present = false;
      for (unsigned ch = 0; ch < out->channels; ++ch) {
        tail[ch] = samples[(count - 1) * out->channels + ch];
        tail_present |= tail[ch] != 0;
      }
    }
    if (ops && staged_frames) {
      UINT32 room = capacity - padding;
      UINT32 n = staged_frames < room ? staged_frames : room;
      if (n) {
        hr = submit_pcm(render, out, staged, n, NULL, n);
        if (FAILED(hr)) break;
        staged_frames -= n;
        memmove(staged, staged + (size_t)n * out->channels, (size_t)staged_frames * out->channels * sizeof *staged);
      }
    }
    if (running && !ops && current.action == PREVIEW_RUN && segment && !gap &&
        !source_base && n && n == sent) {
      uint64_t start = preview_scheduled_start(qpc, raw, device_base, capacity, stream_rate);
      preview_progress(p, current.generation, AUDIO_WAITING, 0, start, sent);
    }
    if (count && !running) {
      MS_TRACE(AUDIO_PREVIEW_START, out->trace_id, current.generation, count, padding);
      if (FAILED(hr = IAudioClient_Start(client))) break;
      running = true;
      InterlockedIncrement(&out->device_starts);
    }
    if (ended && !sent) preview_progress(p, current.generation, AUDIO_DRAINED, 0, 0, 0);
#ifdef MOONSHOT_AUDIO_TEST_LOSS
    if (running && MOONSHOT_AUDIO_TEST_LOSS(out)) {
      hr = AUDCLNT_E_DEVICE_INVALIDATED;
      break;
    }
#endif
    DWORD wait = wait_for_audio(out, waits, running);
    if (wait == WAIT_FAILED || wait == WAIT_TIMEOUT) {
      hr = wait == WAIT_TIMEOUT ? IAudioClient_GetCurrentPadding(client, &padding) : E_FAIL;
      if (SUCCEEDED(hr)) hr = E_FAIL;
      break;
    }
  }
  hr = finish_stream(client, running, hr);
  free(staged);
  return hr;
}

static void rebind_preview(struct audio_output* out) {
  struct audio_preview* p = (struct audio_preview*)out;
  AcquireSRWLockExclusive(&p->commands);
  if (p->command.direction && p->command.action != PREVIEW_PRIME) p->clock.state = AUDIO_WAITING;
  p->clock.start_qpc_100ns = 0;
  out->clock_qpc = 0;
  out->submitted = out->played;
  ReleaseSRWLockExclusive(&p->commands);
}

static unsigned __stdcall render_preview(void* context) {
  struct audio_preview* p = context;
  HANDLE waits[] = {p->output.stop, p->ready};
  if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 1 || load(&p->no_track)) return 0;
  return run_endpoint(&p->output, preview_service, rebind_preview);
}

static void destroy_preview(struct audio_preview* p) {
  struct audio_output* out = &p->output;
  audio_output_stop(out);
  if (out->producer) {
    WaitForSingleObject(out->producer, INFINITE);
    CloseHandle(out->producer);
  }
  if (out->renderer) {
    WaitForSingleObject(out->renderer, INFINITE);
    CloseHandle(out->renderer);
  }
  for (size_t i = 0; i < PREVIEW_SLOTS; ++i) free(p->pages[i].pcm);
  for (size_t i = 0; i < PREVIEW_WRAP_SLOTS; ++i) free(p->wrap_pages[i].pcm);
  if (p->ready) CloseHandle(p->ready);
  if (p->demand) CloseHandle(p->demand);
  if (out->control) CloseHandle(out->control);
  if (out->stop) CloseHandle(out->stop);
  if (out->speed) speed_ops->destroy(out->speed);
  free(out->pcm_gain);
  release_audio_program(out);
  free(out->path);
  free(p);
}

struct audio_preview* audio_preview_open_at_rate(const wchar_t* path, audio_decode_pcm decode,
                                                unsigned stream_rate) {
  return audio_preview_open_track(path, decode, stream_rate, 0);
}

struct audio_preview* audio_preview_open_track(const wchar_t* path, audio_decode_pcm decode,
                                              unsigned stream_rate, uint64_t id) {
  return audio_preview_open_program(path, decode, stream_rate, id, NULL);
}

struct audio_preview* audio_preview_open_program(const wchar_t* path, audio_decode_pcm decode,
    unsigned stream_rate, uint64_t id, struct video_index* index) {
  if (!path || !decode || (stream_rate != SAMPLE_RATE && stream_rate != AUDIO_OUTPUT_FRACTIONAL_RATE)) return NULL;
  struct audio_preview* p = calloc(1, sizeof *p);
  if (!p) return NULL;
  struct audio_output* out = &p->output;
  if (speed_ops && speed_ops->create_gain) {
    out->pcm_gain = speed_ops->create_gain();
    if (!out->pcm_gain) { free(p); return NULL; }
  }
  out->path = _wcsdup(path);
  out->decode = decode;
  out->track_id = id;
  trace_audio_start(out);
  MS_TRACE(AUDIO_PREVIEW_OPEN, out->trace_id, id, stream_rate, index != NULL);
  bind_audio_program(out, index);
  if (decode == vp9_play_native_audio) out->decode_from = vp9_play_native_audio_from;
  out->requested_rate = stream_rate;
  if (stream_rate == AUDIO_OUTPUT_FRACTIONAL_RATE && speed_ops) out->speed = speed_ops->create();
  out->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
  out->control = CreateEventW(NULL, FALSE, FALSE, NULL);
  p->demand = CreateEventW(NULL, FALSE, FALSE, NULL);
  p->ready = CreateEventW(NULL, TRUE, FALSE, NULL);
  p->clock.state = AUDIO_DRAINED;
  if (out->path && out->stop && out->control && p->demand && p->ready) {
    out->producer = (HANDLE)_beginthreadex(NULL, 0, cache_preview, p, 0, NULL);
    if (out->producer) out->renderer = (HANDLE)_beginthreadex(NULL, 0, render_preview, p, 0, NULL);
    if (out->renderer) return p;
  }
  destroy_preview(p);
  return NULL;
}

bool audio_preview_speed_stage(struct audio_preview* p) {
  return p && p->output.speed && audio_output_stream_rate(&p->output) == AUDIO_OUTPUT_FRACTIONAL_RATE;
}

struct audio_preview* audio_preview_open(const wchar_t* path, audio_decode_pcm decode) {
  return audio_preview_open_at_rate(path, decode, SAMPLE_RATE);
}

static void request_preview(struct audio_preview* p, int64_t start, int64_t end,
                            int64_t cursor, int direction, enum preview_action action, bool loop) {
  if (!p) return;
  struct preview_command c = {.lo_ns = start, .hi_ns = end, .cursor_ns = cursor,
      .direction = direction, .action = action, .loop = loop};
  if (start >= end || (direction != 1 && direction != -1)) c.direction = 0;
  AcquireSRWLockExclusive(&p->commands);
  c.generation = p->command.generation + 1;
  p->command = c;
  align_preview(p);
  p->clock = (struct audio_preview_clock){.state = c.direction && action != PREVIEW_PRIME ?
                                                   AUDIO_WAITING : AUDIO_DRAINED};
  p->output.played = p->output.clock_qpc = p->output.submitted = 0;
  p->latest_elapsed = 0;
  ReleaseSRWLockExclusive(&p->commands);
  MS_TRACE(AUDIO_PREVIEW_REQUEST, p->output.trace_id, c.generation, c.action, c.direction);
  MS_TRACE(AUDIO_PREVIEW_RANGE, p->output.trace_id, start, end, cursor);
  SetEvent(p->demand);
  SetEvent(p->output.control);
}

void audio_preview_slice(struct audio_preview* p, int64_t lo, int64_t hi, int direction) {
  request_preview(p, lo, hi, direction < 0 ? hi : lo, direction, PREVIEW_SLICE, false);
}

void audio_preview_prime(struct audio_preview* p, int64_t cursor, int direction,
                         int64_t first, int64_t end, bool loop) {
  request_preview(p, first, end, cursor, direction, PREVIEW_PRIME, loop);
}

void audio_preview_run(struct audio_preview* p, int64_t cursor, int direction,
                       int64_t first, int64_t end, bool loop) {
  request_preview(p, first, end, cursor, direction, PREVIEW_RUN, loop);
}

void audio_preview_stop(struct audio_preview* p) {
  request_preview(p, 0, 0, 0, 0, PREVIEW_STOP, false);
}

struct audio_preview_clock audio_preview_clock(struct audio_preview* p) {
  if (!p) return (struct audio_preview_clock){.state = AUDIO_SILENT};
  AcquireSRWLockExclusive(&p->commands);
  struct preview_command c = p->command;
  struct audio_preview_clock clock = p->clock;
  clock.stream_rate = audio_output_stream_rate(&p->output);
  uint64_t played = (uint64_t)p->output.played;
  uint64_t qpc = (uint64_t)p->output.clock_qpc;
  uint64_t sent = (uint64_t)p->output.submitted;
  if (!active(&p->output) || load(&p->no_track)) {
    clock.state = AUDIO_SILENT;
    clock.message = InterlockedCompareExchangePointer(&p->output.failure, NULL, NULL);
  }
  if (qpc && clock.state == AUDIO_CLOCK) {
    LARGE_INTEGER ticks, rate;
    QueryPerformanceCounter(&ticks);
    QueryPerformanceFrequency(&rate);
    uint64_t now = (uint64_t)((double)ticks.QuadPart * 10000000 / (double)rate.QuadPart);
    if (now > qpc && now - qpc < 200000)
      played += (now - qpc) * clock.stream_rate / 10000000;
    if (played > sent) played = sent;
  }
  if (played < p->latest_elapsed) played = p->latest_elapsed;
  p->latest_elapsed = played;
  clock.elapsed_ns = (uint64_t)frames_at(0, played);
  int64_t frame = c.direction && c.lo < c.hi ? preview_cursor(&c, played) : c.cursor;
  if (frame >= 0) {
    clock.timestamp_ns = frames_at(p->grid_origin, (uint64_t)frame);
  } else {
    uint64_t magnitude = (uint64_t)-frame;
    uint64_t seconds = magnitude / SAMPLE_RATE;
    uint64_t fraction = (magnitude % SAMPLE_RATE) * UINT64_C(1000000000) / SAMPLE_RATE;
    uint64_t limit = (uint64_t)p->grid_origin - (uint64_t)INT64_MIN;
    clock.timestamp_ns = seconds > limit / UINT64_C(1000000000) ||
                         fraction > limit - seconds * UINT64_C(1000000000) ?
                         INT64_MIN : (int64_t)((uint64_t)p->grid_origin - seconds * UINT64_C(1000000000) - fraction);
  }
  ReleaseSRWLockExclusive(&p->commands);
  return clock;
}

static DWORD WINAPI finish_preview(void* context) {
  destroy_preview(context);
  return 0;
}

void audio_preview_release(struct audio_preview* p) {
  if (!p) return;
  audio_output_stop(&p->output);
  if (!QueueUserWorkItem(finish_preview, p, WT_EXECUTELONGFUNCTION)) destroy_preview(p);
}
