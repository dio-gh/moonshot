// Included by audio-output.c. The forward renderer for refresh matching: the
// endpoint runs at 48 kHz and the speed stage (audio-speed.h, the Wuffs
// resampler) converts the ring's native 48 kHz media frames, played
// 1001/1000 faster with an optional bounded trim. The ring, loop schedule
// and media clock keep their native frames, as in service().

enum { SPEED_STAGE_FRAMES = 4096, SPEED_MARKS = 512 };

// Maps endpoint frames to media frames: from mark.device on, each endpoint
// frame advances mark.rate media frames (zero for inserted silence).
struct speed_mark {
  uint64_t device;
  double media;
  double rate;
};

struct speed_map {
  struct speed_mark marks[SPEED_MARKS];
  unsigned first, count;
};

static void speed_mark(struct speed_map* map, uint64_t device, double media, double rate) {
  if (map->count) {
    struct speed_mark* last = &map->marks[(map->first + map->count - 1) % SPEED_MARKS];
    if (last->device == device) {
      *last = (struct speed_mark){device, media, rate};
      return;
    }
  }
  if (map->count == SPEED_MARKS) {
    map->first = (map->first + 1) % SPEED_MARKS;
    --map->count;
  }
  map->marks[(map->first + map->count++) % SPEED_MARKS] = (struct speed_mark){device, media, rate};
}

static double speed_media_at(const struct speed_map* map, uint64_t device) {
  if (!map->count) return 0;
  for (unsigned i = map->count; i > 0; --i) {
    const struct speed_mark* mark = &map->marks[(map->first + i - 1) % SPEED_MARKS];
    if (mark->device <= device) {
      double media = mark->media + (double)(device - mark->device) * mark->rate;
      if (i < map->count) {
        double next = map->marks[(map->first + i) % SPEED_MARKS].media;
        if (media > next) media = next;
      }
      return media;
    }
  }
  return map->marks[map->first].media;
}

static HRESULT service_speed(struct audio_output* audio, IAudioClient* client,
                             IAudioRenderClient* render, IAudioClock* clock,
                             HANDLE event, UINT32 capacity) {
  const struct audio_speed_ops* ops = speed_ops;
  void* stage = audio->speed;
  const unsigned channels = audio->channels;
  UINT64 frequency;
  HRESULT result = IAudioClock_GetFrequency(clock, &frequency);
  if (FAILED(result)) return result;
  if (!frequency || !ops || !stage) return E_FAIL;
  struct speed_map* map = calloc(1, sizeof *map);
  int16_t* staged = malloc((size_t)SPEED_STAGE_FRAMES * channels * sizeof *staged);
  if (!map || !staged) {
    free(map);
    free(staged);
    return E_OUTOFMEMORY;
  }
  DWORD task_index = 0;
  HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);
  HANDLE waits[] = {audio->stop, audio->control, event};
  const uint64_t device_origin = audio->render_played;
  struct device_preroll prime = {0};
  // written: media frames pushed into the stage. device_total: endpoint
  // frames submitted, silence included. device_skew: endpoint frames the
  // device advanced past our PCM during an underrun.
  uint64_t written = device_origin, played = device_origin;
  uint64_t device_total = 0, device_skew = 0, trailing_silence = 0;
  uint32_t staged_frames = 0;
  bool running = false, run_started = false, run_finished = false;
  int applied_trim = 0;
  UINT64 position = 0, qpc = 0;
  while (active(audio)) {
    if (load(&audio->switch_endpoint)) {
      result = AUDCLNT_E_DEVICE_INVALIDATED;
      break;
    }
    UINT32 padding;
    result = IAudioClient_GetCurrentPadding(client, &padding);
    if (FAILED(result)) break;
    note_consumed(audio, device_total > padding ? device_total - padding : 0);
    bool ended = load(&audio->source_done) != 0;
    bool paused = load(&audio->paused) != 0;
    uint32_t available = (uint32_t)load(&audio->write_pos) - (uint32_t)written;
    AcquireSRWLockShared(&audio->schedule);
    uint64_t limit = stop_frame(audio);
    ReleaseSRWLockShared(&audio->schedule);
    uint64_t remaining = limit > written ? limit - written : 0;
    if (available >= remaining) {
      available = (uint32_t)remaining;
      ended = true;
    }
    int wanted = (int)load(&audio->trim_ppm);
    if (wanted != applied_trim) {
      applied_trim = ops->trim(stage, wanted);
      InterlockedExchange(&audio->applied_trim_ppm, applied_trim);
    }
    bool flushed = !run_started || (run_finished && !staged_frames);
    if (ended && !available && flushed && !padding && played == written &&
        (!running || trailing_silence >= SAMPLE_RATE)) {
      if (running) {
        result = IAudioClient_Stop(client);
        if (FAILED(result)) break;
        running = false;
      }
      publish(audio, written, 0, written, AUDIO_DRAINED);
      if (load(&audio->source_done) ||
          WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) break;
      continue;
    }

    bool underrun = running && !ended && !paused && !available && !staged_frames && !padding;
    if (running && (paused || underrun)) {
      MS_TRACE(AUDIO_HOLD, audio->trace_id, paused, underrun, padding);
      result = IAudioClient_Stop(client);
      if (FAILED(result)) break;
      running = false;
      if (underrun) InterlockedIncrement(&audio->underruns);
    }
    result = IAudioClock_GetPosition(clock, &position, &qpc);
    if (FAILED(result)) break;
    bool positioned = result == S_OK;
    uint64_t raw = (uint64_t)((double)position * SAMPLE_RATE / (double)frequency);
    // Keep the normal prefill requirement even though the endpoint can
    // start on silence before the Wuffs stage has produced a full block.
    UINT32 prefill = capacity < SPEED_STAGE_FRAMES ? capacity : SPEED_STAGE_FRAMES;
    if (!paused && !device_origin && !device_total && active(audio) && (available || staged_frames) &&
        (available + staged_frames >= prefill || ended || prime.frames)) {
      result = prime_video(audio, client, render, &prime, &running, SAMPLE_RATE, capacity, &padding,
                           raw, positioned ? qpc : 0);
      if (FAILED(result)) break;
    }
    if (positioned) {
      uint64_t device = media_device_frame(prime, raw, &qpc, SAMPLE_RATE);
      if (underrun && device > device_total + device_skew) device_skew = device - device_total;
      device = device > device_skew ? device - device_skew : 0;
      if (device > device_total) device = device_total;
      uint64_t adjusted = device_origin + (uint64_t)speed_media_at(map, device);
      if (run_finished && !staged_frames && !padding && !available) adjusted = written;
      if (adjusted > written) adjusted = written;
      if (adjusted > played) {
        audio->render_played = played = adjusted;
        InterlockedExchange(&audio->read_pos, (LONG)(uint32_t)played);
        SetEvent(audio->room);
      }
    } else {
      qpc = 0;
    }
    // After an explicit restart past EOF, start a new run after the silence.
    bool can_resume = !trailing_silence || ended || played == written;
    if (!ended && trailing_silence && can_resume) {
      trailing_silence = 0;
      run_started = false;
    }
    if (!active(audio)) break;
    if (!paused && can_resume) {
      UINT32 space = capacity - padding;
      if (space > SPEED_STAGE_FRAMES) space = SPEED_STAGE_FRAMES;
      // A late Loop-on can extend a finished run. Begin a new one.
      if (run_finished && available && !ended && !staged_frames) run_started = false;
      while (staged_frames < space) {
        if (!run_started) {
          if (!available) break;
          if (!ops->start(stage, channels, written - device_origin)) {
            result = E_FAIL;
            break;
          }
          run_started = true;
          run_finished = false;
        }
        if (available && !run_finished) {
          uint32_t index = (uint32_t)written % RING_FRAMES;
          uint32_t n = RING_FRAMES - index;
          if (n > available) n = available;
          if (n > AUDIO_SPEED_MAX_PUSH) n = AUDIO_SPEED_MAX_PUSH;
          // Commit under the schedule lock, as service() does, so that a late
          // Loop-off sees the exact boundary.
          AcquireSRWLockExclusive(&audio->schedule);
          limit = stop_frame(audio);
          remaining = limit > written ? limit - written : 0;
          if (n > remaining) n = (uint32_t)remaining;
          bool pushed = !n || ops->push(stage, audio->pcm + (size_t)index * channels, n);
          if (pushed) {
            written += n;
            if (written > audio->committed) audio->committed = written;
          }
          ReleaseSRWLockExclusive(&audio->schedule);
          if (!pushed) {
            result = E_FAIL;
            break;
          }
          available -= n;
          if (!n) break;
        } else if (ended && !available && !run_finished) {
          if (!ops->finish(stage)) {
            result = E_FAIL;
            break;
          }
          run_finished = true;
        } else {
          break;
        }
        double media = ops->position(stage);
        uint32_t got = ops->pull(stage, staged + (size_t)staged_frames * channels,
                                 SPEED_STAGE_FRAMES - staged_frames);
        if (got) speed_mark(map, device_total + staged_frames, media, ops->rate(stage));
        staged_frames += got;
        if (!got && run_finished) break;
      }
      if (FAILED(result)) break;
      uint32_t count = staged_frames < space ? staged_frames : space;
      if (count && (running || count == space || ended || padding)) {
        result = submit_pcm(render, audio, staged, count, NULL, count);
        if (FAILED(result)) break;
        device_total += count;
        staged_frames -= count;
        memmove(staged, staged + (size_t)count * channels,
                (size_t)staged_frames * channels * sizeof *staged);
      } else {
        count = 0;
      }
      if (ended && !available && run_finished && !staged_frames && trailing_silence < SAMPLE_RATE) {
        // As in service(): feed silence before idle shutdown. It maps to no
        // media frames.
        UINT32 silence = capacity - padding - count;
        if (silence > SAMPLE_RATE - trailing_silence) silence = (UINT32)(SAMPLE_RATE - trailing_silence);
        if (silence) {
          BYTE* empty;
          result = IAudioRenderClient_GetBuffer(render, silence, &empty);
          if (SUCCEEDED(result))
            result = IAudioRenderClient_ReleaseBuffer(render, silence, AUDCLNT_BUFFERFLAGS_SILENT);
          if (FAILED(result)) break;
          speed_mark(map, device_total, (double)(written - device_origin), 0);
          device_total += silence;
          trailing_silence += silence;
        }
      }
      if (!running && (count || padding) && active(audio) && !load(&audio->paused)) {
        MS_TRACE(AUDIO_START, audio->trace_id, padding, count, played);
        result = IAudioClient_Start(client);
        MS_TRACE(AUDIO_START_RESULT, audio->trace_id, result, 0, 0);
        if (FAILED(result)) break;
        running = true;
        InterlockedExchange64(&audio->resume_floor, (LONG64)played);
        InterlockedIncrement(&audio->device_starts);
        qpc = 0;
      }
    }
    uint64_t submitted = device_origin + (uint64_t)speed_media_at(map, device_total);
    if (submitted > written || (run_finished && !staged_frames)) submitted = written;
    enum audio_state state = ended && !available && played == written ? AUDIO_DRAINED :
                             (device_total ? AUDIO_CLOCK : AUDIO_WAITING);
    MS_TRACE(AUDIO_SERVICE, audio->trace_id, state, available, padding);
    publish(audio, played, running ? qpc : 0, submitted, state);
#ifdef MOONSHOT_AUDIO_TEST_LOSS
    if (running && MOONSHOT_AUDIO_TEST_LOSS(audio)) {
      result = AUDCLNT_E_DEVICE_INVALIDATED;
      break;
    }
#endif
    DWORD wait = wait_for_audio(audio, waits, running);
    if (wait == WAIT_FAILED || wait == WAIT_TIMEOUT) {
      result = wait == WAIT_TIMEOUT ? IAudioClient_GetCurrentPadding(client, &padding) : E_FAIL;
      if (SUCCEEDED(result)) result = E_FAIL;
      break;
    }
  }
  result = finish_stream(client, running, result);
  if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
  free(map);
  free(staged);
  return result;
}
