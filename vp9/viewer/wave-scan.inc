// One low-priority native decoder for the active waveform. The UI owns
// one reference. A running or pending scan owns the other. The worker
// never borrows a playback pointer, source cursor, or device session.
#include "wave.h"
#include "wave-feed.h"

#ifdef WUFFS_VIEWER_MP4_AUDIO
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
};

static SRWLOCK wave_scan_lock = SRWLOCK_INIT;
static struct wave_scan* wave_scan_pending;
static bool wave_scan_working;

static void wave_scan_drop(struct wave_scan* scan) {
  if (!InterlockedDecrement(&scan->references)) {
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

static void wave_scan_file(struct wave_scan* scan) {
  if (!wave_scan_live(scan)) return;
  FILE* file = vp9_open_source(scan->path);
  if (!file) return;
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
