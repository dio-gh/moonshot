// One low-priority native decoder for the active waveform. The UI owns
// one reference. A running or pending scan owns the other. The worker
// never borrows a playback pointer, source cursor, or device session.
#include "wave.h"
#include "wave-feed.h"

#ifdef WUFFS_VIEWER_MP4_AUDIO
#include "aac-history.h"
#include "mp4-audio.h"
void aac_pcm_pin_analysis_speakers(void);
#endif

struct wave_scan {
  volatile LONG references, stopped, allowed, done;
  HANDLE changed;
  struct wave* owner;
  wchar_t* path;
  uint64_t track;
  unsigned expected;
  unsigned layout;  // Private to the worker after the first packet.
  struct wave_feed* feed;
  uint64_t frames;
  unsigned hints;
  unsigned preview_layout;
#ifdef WUFFS_VIEWER_MP4_AUDIO
  struct audio_history* history;
#endif
};

static SRWLOCK wave_scan_lock = SRWLOCK_INIT;
static struct wave_scan* wave_scan_pending;
static bool wave_scan_working;

static void wave_scan_drop(struct wave_scan* scan) {
  if (!InterlockedDecrement(&scan->references)) {
#ifdef WUFFS_VIEWER_MP4_AUDIO
    audio_output_wave_release(scan->history);
#endif
    wave_feed_drop(scan->feed);
    wave_release(scan->owner);
    CloseHandle(scan->changed);
    free(scan->path);
    free(scan);
  }
}

// No wait on an active packet path. If seek or decoder pressure closes
// the gate, park at a native input or output checkpoint. Never wait under
// a playback, wave, or queue lock. Recheck cancellation on spurious wakes.
static bool wave_scan_live(void* token) {
  struct wave_scan* scan = token;
  for (;;) {
    if (InterlockedCompareExchange(&scan->stopped, 0, 0) || wave_cancelled(scan->owner))
      return false;
    if (InterlockedCompareExchange(&scan->allowed, 0, 0)) return true;
    DWORD result = WaitForSingleObject(scan->changed, 1000);
    if (result != WAIT_OBJECT_0 && result != WAIT_TIMEOUT) return false;
  }
}

static bool wave_scan_pcm(void* token, const int16_t* pcm, size_t frames, unsigned layout,
                          int64_t pts) {
  struct wave_scan* scan = token;
  if (!wave_scan_live(scan)) return false;
  if (!frames) return true;
  unsigned channels = audio_pcm_channels(layout);
  // Parametric stereo can present two channels from a mono core. For a
  // known wider layout, never relabel a stereo downmix as source channels.
  if (!pcm || !channels || channels > 8 || pts == INT64_MIN ||
      (scan->expected > 2 && channels != scan->expected) ||
      (scan->layout && scan->layout != layout)) return false;
  if (!scan->layout && scan->preview_layout && scan->preview_layout != layout)
    wave_overview_clear(scan->owner);
  if (!wave_append_s16(scan->owner, pts, 48000, channels, pcm, frames)) return false;
  if (!scan->layout) {
    scan->layout = layout;
    if (scan->feed) InterlockedExchange(&scan->feed->layout, (LONG)layout);
    MOONSHOT_STAGE(166, scan->track, pts, frames, channels, scan->expected);
  }
  scan->frames += frames;
  struct wave_feed* feed = scan->feed;
  if (feed && InterlockedCompareExchange(&feed->state, 3, 2) == 2) {
    if (feed->pts > pts) {
      wave_hint_s16(scan->owner, feed->pts, channels, feed->pcm, feed->frames);
      scan->hints++;
    }
    InterlockedExchange(&feed->state, 0);
  }
  return true;
}

struct wave_probe {
  struct wave_scan* scan;
  uint64_t until;
  unsigned slot, calls, frames;
  int64_t target;
  bool found, exhausted, paused;
};

// Opus checkpoints can be a second apart. Allow a block either side of
// that boundary, but never decode an arbitrary prefix for an overview.
enum { WAVE_PROBE_LIMIT = 60000 };

// Check for pressure without parking inside a speculative seek. The outer
// loop can resume a paused probe only after the decoder has unwound.
static bool wave_probe_live(void* token) {
  struct wave_probe* p = token;
  if (p->found || p->exhausted) return false;
  struct wave_scan* s = p->scan;
  if (InterlockedCompareExchange(&s->stopped, 0, 0) || wave_cancelled(s->owner)) p->exhausted = true;
  else if (!InterlockedCompareExchange(&s->allowed, 0, 0)) p->exhausted = p->paused = true;
  else if (++p->calls > 16384 || GetTickCount64() >= p->until) p->exhausted = true;
  return !p->exhausted;
}

static bool wave_probe_pcm(void* token, const int16_t* pcm, size_t frames, unsigned layout,
                           int64_t pts) {
  struct wave_probe* p = token;
  struct wave_scan* s = p->scan;
  if (!wave_probe_live(p)) return false;
  if (!frames) return true;
  unsigned channels = audio_pcm_channels(layout);
  if (!pcm || !channels || channels > 8 || pts == INT64_MIN || frames > WAVE_PROBE_LIMIT - p->frames ||
      (s->expected > 2 && channels != s->expected) ||
      (s->preview_layout && layout != s->preview_layout)) {
    p->exhausted = true;
    return false;
  }
  p->frames += (unsigned)frames;
  s->preview_layout = layout;
  p->found = wave_overview_sample(s->owner, p->slot, pts, channels, pcm, frames);
  return !p->found && pts < p->target;
}

static void wave_scan_overview(struct wave_scan* scan, FILE* file, unsigned intervals) {
  // Finish each bisection level before halving the spacing. The number of
  // seeks, the amount of emitted preroll and the elapsed budget are bounded.
  uint64_t left = 16 + intervals / 2;
  unsigned tries = 0, hits = 0, misses = 0, pauses = 0;
  enum audio_decode_result (*decode)(FILE*, uint64_t, int64_t, audio_emit_pcm,
                                      audio_continue, void*, const char**) = vp9_play_native_track_from;
#ifdef WUFFS_VIEWER_MP4_AUDIO
  if (mp4_audio_detect(file)) decode = mp4_wave_probe;
#endif
  for (unsigned step = intervals / 2; step; step /= 2) {
    for (unsigned slot = step; slot < intervals; slot += 2 * step) {
    retry:
      if (!left || !wave_scan_live(scan)) goto done;
      uint64_t now = GetTickCount64();
      struct wave_probe p = {.scan = scan, .slot = slot, .until = now + (left < 47 ? left : 47)};
      if (!wave_overview_target(scan->owner, slot, &p.target) || _fseeki64(file, 0, SEEK_SET))
        goto done;
      const char* detail = NULL;
      ++tries;
      enum audio_decode_result status = decode(
          file, scan->track, p.target, wave_probe_pcm, wave_probe_live, &p, &detail);
      uint64_t took = GetTickCount64() - now;
      left = took < left ? left - took : 0;
      if (p.found) {
        ++hits;
      } else if (p.paused) {
        // Waiting for queue headroom is free. Repeated decoder restarts
        // are not. Retain the completed levels even under sustained seeking.
        if (++pauses > 8) goto done;
        goto retry;
      } else if (p.exhausted || status == AUDIO_DECODE_ERROR || status == AUDIO_DECODE_NO_TRACK ||
                 ++misses >= 8) {
        goto done;
      }
    }
  }
done:
  MOONSHOT_STAGE(169, scan->track, intervals, tries, hits, wave_epoch(scan->owner));
}

static void wave_scan_file(struct wave_scan* scan) {
  if (!wave_scan_live(scan)) return;
  unsigned intervals = wave_overview_intervals(scan->owner);
  FILE* file = NULL;
#ifdef WUFFS_VIEWER_MP4_AUDIO
  if (intervals) file = audio_output_wave_open(scan->history);
#endif
  if (!file) file = vp9_open_source(scan->path);
  if (!file) return;
  if (intervals) {
    wave_scan_overview(scan, file, intervals);
#ifdef WUFFS_VIEWER_MP4_AUDIO
    aac_history_unbind();
#endif
    clearerr(file);
    if (_fseeki64(file, 0, SEEK_SET)) {
      fclose(file);
      wave_overview_clear(scan->owner);
      return;
    }
  }
  const char* detail = NULL;
  // This handle has no playback history or provisional seek binding.
  // Decode from the origin to preserve overlap, trim and noise state.
  enum audio_decode_result status = AUDIO_DECODE_STOPPED;
  if (wave_scan_live(scan)) {
    status = vp9_play_native_track_from(file, scan->track, INT64_MIN, wave_scan_pcm,
                                        wave_scan_live, scan, &detail);
  }
  fclose(file);
  if (status == AUDIO_DECODE_COMPLETE && scan->layout && wave_scan_live(scan))
    wave_seal(scan->owner);
  else
    wave_overview_clear(scan->owner);
  MOONSHOT_STAGE(167, scan->track, status, scan->frames, scan->hints, wave_epoch(scan->owner));
}

static unsigned __stdcall wave_scan_thread(void* token) {
  struct wave_scan* scan = token;
  bool background = SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
  if (!background) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#ifdef WUFFS_VIEWER_MP4_AUDIO
  // This thread stays independent of playback and render endpoint state.
  aac_pcm_pin_analysis_speakers();
#endif
  for (;;) {
    wave_scan_file(scan);
    if (scan->feed) InterlockedExchange(&scan->feed->layout, 0);
    InterlockedExchange(&scan->done, 1);
    wave_scan_drop(scan);
    AcquireSRWLockExclusive(&wave_scan_lock);
    scan = wave_scan_pending;
    wave_scan_pending = NULL;
    if (!scan) wave_scan_working = false;
    ReleaseSRWLockExclusive(&wave_scan_lock);
    if (!scan) break;
  }
  if (background) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
  return 0;
}

// Window thread. At most one active scan and the newest pending replacement,
// even when media are switched faster than a synchronous read can complete.
// Start only once the linear track and its presentation bounds are known.
static struct wave_scan* wave_scan_start(struct wave* owner, const wchar_t* path,
                                         uint64_t track, unsigned expected_source_channels) {
  if (!owner || !path || !*path || expected_source_channels > 8 || wave_cancelled(owner))
    return NULL;
  struct wave_scan* scan = calloc(1, sizeof *scan);
  if (!scan) return NULL;
  scan->path = _wcsdup(path);
  if (scan->path) scan->changed = CreateEventW(NULL, FALSE, FALSE, NULL);
  if (!scan->changed) {
    free(scan->path);
    free(scan);
    return NULL;
  }
  scan->track = track;
  scan->expected = expected_source_channels;
#ifdef WUFFS_VIEWER_MP4_AUDIO
  if (wave_overview_intervals(owner)) scan->history = audio_output_wave_session(path, track);
#endif
  scan->feed = calloc(1, sizeof *scan->feed);
  if (scan->feed) scan->feed->references = 1;
  scan->allowed = 1;
  scan->references = 2;
  scan->owner = owner;
  wave_retain(owner);
  AcquireSRWLockExclusive(&wave_scan_lock);
  if (wave_scan_working) {
    struct wave_scan* prior = wave_scan_pending;
    wave_scan_pending = scan;
    ReleaseSRWLockExclusive(&wave_scan_lock);
    if (prior) wave_scan_drop(prior);
    return scan;
  }
  wave_scan_working = true;
  ReleaseSRWLockExclusive(&wave_scan_lock);
  HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, wave_scan_thread, scan, 0, NULL);
  if (!thread) {
    // All starts are serialized by the window thread.
    AcquireSRWLockExclusive(&wave_scan_lock);
    wave_scan_working = false;
    ReleaseSRWLockExclusive(&wave_scan_lock);
    wave_scan_drop(scan);
    wave_scan_drop(scan);
    return NULL;
  }
  CloseHandle(thread);
  return scan;
}

static void wave_scan_gate(struct wave_scan* scan, bool allow) {
  if (!scan || InterlockedCompareExchange(&scan->done, 0, 0)) return;
  if ((bool)InterlockedExchange(&scan->allowed, allow ? 1 : 0) == allow) return;
  MOONSHOT_STAGE(168, scan->track, allow, wave_epoch(scan->owner), 0, 0);
  if (allow) SetEvent(scan->changed);
}

static void wave_scan_close(struct wave_scan* scan) {
  if (!scan) return;
  InterlockedExchange(&scan->stopped, 1);
  if (scan->feed) InterlockedExchange(&scan->feed->layout, 0);
  SetEvent(scan->changed);
  AcquireSRWLockExclusive(&wave_scan_lock);
  bool queued = wave_scan_pending == scan;
  if (queued) wave_scan_pending = NULL;
  ReleaseSRWLockExclusive(&wave_scan_lock);
  if (queued) wave_scan_drop(scan);
  wave_scan_drop(scan);
}
