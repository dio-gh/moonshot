#ifndef _WIN32
#error The viewer audio renderer requires Windows Core Audio.
#endif

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <endpointvolume.h>
#include <process.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "audio-output.h"
#include "moon-trace.h"
#include "player-stage.h"
#include "audio-speed.h"
#ifdef WUFFS_VIEWER_MP4_AUDIO
#include <fcntl.h>
#include <io.h>
#include "aac-history.h"
#include "../../opus/native_opus.h"
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_MKV_AUDIO)
#include "mkv-audio.h"
#endif
#endif
#ifdef WUFFS_VIEWER_AV1
#include "chapter-play.h"
#endif
#include "../../opus/opus_speaker_layout.h"
#include "endpoint-pcm.h"
#ifdef WUFFS_VIEWER_WAVE
#include "wave-feed.h"
#endif

enum { SAMPLE_RATE = 48000, MAX_PACKET = 5760, RING_FRAMES = 8192 };
enum { SOURCE_FINISHED = 1, SOURCE_NO_TRACK = 2 };  // Both set source_done.

// These interface identifiers are declared but not defined by the C SDK headers.
static const GUID device_enumerator =
    {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
static const GUID device_enumerator_iid =
    {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
static const GUID client_iid =
    {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
static const GUID client3_iid =
    {0x7ed4ee07, 0x8e67, 0x4cd4, {0x8c, 0x1a, 0x2b, 0x7a, 0x59, 0x87, 0xad, 0x42}};
static const GUID render_iid =
    {0xf294acfc, 0x3146, 0x4483, {0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2}};
static const GUID clock_iid =
    {0xcd63314f, 0x3fba, 0x4a1b, {0x81, 0x2c, 0xef, 0x96, 0x35, 0x87, 0x28, 0xe7}};
static const GUID pcm_subformat =
    {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID endpoint_volume_iid =
    {0x5cdf2c82, 0x841e, 0x4546, {0x97, 0x22, 0x0c, 0xf7, 0x40, 0x78, 0x22, 0x9a}};

struct audio_route {
  HANDLE stop, worker;
  volatile LONG state;
  volatile LONG poll;
  SRWLOCK lock;
  wchar_t* identity;
};

struct route_controls {
  wchar_t* identity;
  IAudioEndpointVolume* endpoint;
};

static void release_route_controls(struct route_controls* route) {
  if (route->endpoint) IAudioEndpointVolume_Release(route->endpoint);
  CoTaskMemFree(route->identity);
  *route = (struct route_controls){0};
}

static enum audio_route_state read_route(IMMDeviceEnumerator* devices, struct route_controls* route) {
  IMMDevice* device = NULL;
  HRESULT result = IMMDeviceEnumerator_GetDefaultAudioEndpoint(devices, eRender, eMultimedia, &device);
  if (FAILED(result)) {
    release_route_controls(route);
    return result == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) ? AUDIO_ROUTE_ABSENT : AUDIO_ROUTE_OPEN;
  }
  wchar_t* identity = NULL;
  if (FAILED(IMMDevice_GetId(device, &identity))) {
    IMMDevice_Release(device);
    release_route_controls(route);
    return AUDIO_ROUTE_OPEN;
  }
  if (!route->identity || wcscmp(route->identity, identity)) {
    release_route_controls(route);
    route->identity = identity;
    identity = NULL;
  }
  // Volume control can fail or become invalid while the default ID
  // stays the same. Keep following that ID and retry on the next poll.
  if (!route->endpoint) {
    IAudioEndpointVolume* endpoint = NULL;
    if (SUCCEEDED(IMMDevice_Activate(device, &endpoint_volume_iid, CLSCTX_ALL, NULL,
                                     (void**)&endpoint))) route->endpoint = endpoint;
  }
  IMMDevice_Release(device);
  CoTaskMemFree(identity);
  if (route->endpoint) {
    BOOL muted = FALSE;
    if (SUCCEEDED(IAudioEndpointVolume_GetMute(route->endpoint, &muted)))
      return muted ? AUDIO_ROUTE_MUTED : AUDIO_ROUTE_OPEN;
    IAudioEndpointVolume_Release(route->endpoint);
    route->endpoint = NULL;
  }
  return AUDIO_ROUTE_OPEN;
}

static void publish_route(struct audio_route* route, enum audio_route_state state, const wchar_t* identity) {
  // Only the watcher writes this copy. Keep all COM calls and allocations
  // out of the lock used by the window thread.
  wchar_t* old = route->identity;
  bool changed = (!identity && old) || (identity && (!old || wcscmp(identity, old)));
  wchar_t* next = changed && identity ? _wcsdup(identity) : NULL;
  AcquireSRWLockExclusive(&route->lock);
  if (changed) route->identity = next;
  InterlockedExchange(&route->state, state);
  InterlockedIncrement(&route->poll);
  ReleaseSRWLockExclusive(&route->lock);
  MS_TRACE(AUDIO_ROUTE, state, changed, identity != NULL, 0);
  if (changed) free(old);
}

static unsigned __stdcall watch_route(void* context) {
  struct audio_route* route = context;
  HRESULT initialized = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  IMMDeviceEnumerator* devices = NULL;
  struct route_controls controls = {0};
  do {
    MS_TRACE(AUDIO_ROUTE_POLL, initialized, devices != NULL, 0, 0);
    if (SUCCEEDED(initialized) && !devices)
      CoCreateInstance(&device_enumerator, NULL, CLSCTX_ALL, &device_enumerator_iid, (void**)&devices);
    enum audio_route_state state = devices ? read_route(devices, &controls) : AUDIO_ROUTE_OPEN;
    publish_route(route, state, controls.identity);
  } while (WaitForSingleObject(route->stop, 250) == WAIT_TIMEOUT);
  if (devices) IMMDeviceEnumerator_Release(devices);
  release_route_controls(&controls);
  if (SUCCEEDED(initialized)) CoUninitialize();
  return 0;
}

struct audio_route* audio_route_watch(void) {
  struct audio_route* route = calloc(1, sizeof *route);
  if (!route) return NULL;
  route->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (route->stop) route->worker = (HANDLE)_beginthreadex(NULL, 0, watch_route, route, 0, NULL);
  if (route->worker) return route;
  if (route->stop) CloseHandle(route->stop);
  free(route);
  return NULL;
}

enum audio_route_state audio_route_state(struct audio_route* route) {
  return route ? (enum audio_route_state)InterlockedCompareExchange(&route->state, 0, 0) : AUDIO_ROUTE_OPEN;
}

void audio_route_destroy(struct audio_route* route) {
  if (!route) return;
  SetEvent(route->stop);
  MS_TRACE(AUDIO_ROUTE_JOIN, 0, 0, 0, 0);
  WaitForSingleObject(route->worker, INFINITE);
  MS_TRACE(AUDIO_ROUTE_CLOSED, 0, 0, 0, 0);
  CloseHandle(route->worker);
  CloseHandle(route->stop);
  free(route->identity);
  free(route);
}

#ifdef WUFFS_VIEWER_MP4_AUDIO
// A seek replaces the decoder worker. Keep history on the window thread
// across replacements, but pin the file itself, never a pathname or a
// timestamp. This also isolates in-flight workers after media replacement.
struct audio_history {
  volatile LONG references;
  HANDLE volatile anchor;
  uint64_t id;
  wchar_t* path;
  struct aac_history_pool* aac;
  struct native_opus_history* opus;
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_MKV_AUDIO)
  struct video_seek_table* directory;
#endif
};
static __declspec(thread) struct audio_history* current_history;
static __declspec(thread) bool use_history;
static void retire_renderer(void);

static void release_history(struct audio_history* h) {
  if (!h || InterlockedDecrement(&h->references)) return;
  if (h->anchor) CloseHandle(h->anchor);
  free(h->path);
  aac_history_free(h->aac);
  native_opus_history_free(h->opus);
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_MKV_AUDIO)
  video_seek_release(h->directory);
#endif
  free(h);
}

static struct audio_history* retain_history(const wchar_t* path, uint64_t id) {
  if (!use_history || !path) return NULL;
  struct audio_history* h = current_history;
  if (h && (id != h->id || wcscmp(path, h->path))) {
    audio_output_reset_history();
    h = NULL;
  }
  if (!h) {
    h = calloc(1, sizeof *h);
    if (!h) return NULL;
    h->path = _wcsdup(path);
    if (!h->path) { free(h); return NULL; }
    h->references = 1;
    h->id = id;
    current_history = h;
  }
  InterlockedIncrement(&h->references);
  return h;
}

#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_MKV_AUDIO)
void audio_output_share_directory(const wchar_t* path, uint64_t id, struct video_seek_table* table) {
  struct audio_history* h = table ? retain_history(path, id) : NULL;
  if (!h) return;
  video_seek_retain(table);
  if (InterlockedCompareExchangePointer((void* volatile*)&h->directory, table, NULL))
    video_seek_release(table);
  release_history(h);
}
#endif

// Only decoder threads touch the filesystem. If reopening is unsupported,
// use ordinary independent playback without reading or writing shared state.
static FILE* history_source(struct audio_history* h) {
  if (!h) return NULL;
  HANDLE anchor = InterlockedCompareExchangePointer(&h->anchor, NULL, NULL);
  if (!anchor) {
    HANDLE opened = CreateFileW(h->path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, NULL);
    if (opened == INVALID_HANDLE_VALUE) return NULL;
    if (GetFileType(opened) != FILE_TYPE_DISK) {
      CloseHandle(opened);
      return NULL;
    }
    anchor = InterlockedCompareExchangePointer(&h->anchor, opened, NULL);
    if (anchor) CloseHandle(opened);
    else anchor = opened;
  }
  HANDLE file = ReOpenFile(anchor, GENERIC_READ, FILE_SHARE_READ, 0);
  if (file == INVALID_HANDLE_VALUE) return NULL;
  int fd = _open_osfhandle((intptr_t)file, _O_BINARY | _O_RDONLY | _O_NOINHERIT);
  if (fd < 0) { CloseHandle(file); return NULL; }
  FILE* source = _fdopen(fd, "rb");
  if (!source) { _close(fd); return NULL; }
  struct aac_history_pool* aac = InterlockedCompareExchangePointer((void* volatile*)&h->aac, NULL, NULL);
  if (!aac) {
    struct aac_history_pool* fresh = aac_history_create();
    aac = InterlockedCompareExchangePointer((void* volatile*)&h->aac, fresh, NULL);
    if (aac) aac_history_free(fresh);
    else aac = fresh;
  }
  struct native_opus_history* opus =
      InterlockedCompareExchangePointer((void* volatile*)&h->opus, NULL, NULL);
  if (!opus) {
    struct native_opus_history* fresh = native_opus_history_create();
    opus = InterlockedCompareExchangePointer((void* volatile*)&h->opus, fresh, NULL);
    if (opus) native_opus_history_free(fresh);
    else opus = fresh;
  }
  aac_history_bind_shared(source, aac, opus);
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_MKV_AUDIO)
  struct video_seek_table* table =
      InterlockedCompareExchangePointer((void* volatile*)&h->directory, NULL, NULL);
  aac_history_bind_directory(source, video_seek_audio_clusters, table);
#endif
  return source;
}

#ifdef WUFFS_VIEWER_WAVE
struct audio_history* audio_output_wave_session(const wchar_t* path, uint64_t id) {
  struct audio_history* h = current_history;
  if (!h || !path || h->id != id || wcscmp(path, h->path) ||
      !InterlockedCompareExchangePointer(&h->anchor, NULL, NULL)) return NULL;
  InterlockedIncrement(&h->references);
  return h;
}

FILE* audio_output_wave_open(struct audio_history* history) {
  // Only ReOpenFile on the pinned anchor can access verified checkpoints.
  // In particular, do not attach a foreground seek's provisional Cue plan.
  return history_source(history);
}

void audio_output_wave_release(struct audio_history* history) {
  release_history(history);
}
#endif

void audio_output_prepare_scan(struct audio_history** slot, const wchar_t* path, uint64_t id) {
  release_history(*slot);
  *slot = retain_history(path, id);
}

bool audio_output_scan_track(struct audio_history* history, FILE* file, uint64_t id,
    audio_continue live, void* context, int64_t* first, int64_t* end) {
  // Only a new handle from this session's anchor may populate shared
  // decoder state. Never bind a separate pathname open to that history.
  MS_TRACE(AUDIO_SCAN, id, history != NULL, file != NULL, 0);
  FILE* pinned = history && history->id == id && file && (!live || live(context))
      ? history_source(history) : NULL;
  MOONSHOT_STAGE(10, id, history != NULL, pinned != NULL, 0, 0);
  MS_TRACE(AUDIO_SCAN_SOURCE, id, pinned != NULL, 0, 0);
  int priority = GetThreadPriority(GetCurrentThread());
  bool lowered = pinned && priority == THREAD_PRIORITY_NORMAL &&
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  bool have = (pinned || (file && !_fseeki64(file, 0, SEEK_SET))) &&
      (!live || live(context)) &&
      vp9_scan_native_track(pinned ? pinned : file, id, live, context, first, end);
  if (lowered) SetThreadPriority(GetCurrentThread(), priority);
  if (pinned) {
    aac_history_unbind();
    fclose(pinned);
  }
  MOONSHOT_STAGE(11, id, have, have ? *first : 0, have ? *end : 0, 0);
  MS_TRACE(AUDIO_SCAN_END, id, have, have ? *first : 0, have ? *end : 0);
  release_history(history);
  return have;
}
#endif

void audio_output_reset_history(void) {
#ifdef WUFFS_VIEWER_MP4_AUDIO
  retire_renderer();
  release_history(current_history);
  current_history = NULL;
  use_history = true;
#endif
}

struct audio_output {
#ifdef WUFFS_VIEWER_MP4_AUDIO
  struct audio_history* history;
  uint64_t local_serial;  // Optional video plan captured before worker creation.
#endif
  volatile LONG attenuation;
  void* pcm_gain;
  unsigned pcm_level;
  bool pcm_level_set;
  wchar_t* path;
  audio_decode_pcm decode;
  uint64_t track_id;  // Copied before worker creation, immutable across loops.
#ifdef WUFFS_VIEWER_WAVE
  void* volatile wave_feed;  // Bound once on hover, released after producer exit.
#endif
  struct video_index* chapters;  // Retained until both audio workers exit.
  audio_decode_pcm_from decode_from;  // Optional, for a first pass after a seek.
  HANDLE producer, renderer;
  HANDLE stop, control, room, video, timing, repeat;
  SRWLOCK endpoint_lock;
  const wchar_t* endpoint_id;  // Borrowed from the render thread while serving.
  volatile LONG switch_endpoint;
  LONG observed_poll;  // Window thread only.
  void* volatile failure;
  volatile LONG source_done, paused, video_known, start_grid, stopped;
  volatile LONG seek_layout_ready;
  volatile LONG64 resume_floor;  // Confirmed samples at the most recent unprimed Start.
  double sync_100ns, period_100ns;
  volatile LONG write_pos, read_pos;
  volatile LONG state, clock_seq;
  volatile LONG64 played, clock_qpc, submitted;
  volatile LONG buffer_frames, min_period_frames, underruns, device_starts, stream_rate;
  volatile LONG64 stream_latency_100ns;
  unsigned requested_rate;
  int64_t minimum_pts, video_pts, origin_pts;
  int64_t first_audio_pts, end_audio_pts, first_video_pts, end_video_pts;
  int64_t last_audio_pts;
  size_t last_audio_frames;
  bool have_video_extent;
  int64_t cycle_origin_pts;
  uint64_t pass_start;  // Absolute queued frame for the current full repeat.
  bool repeating;
  SRWLOCK schedule;
  uint64_t period, first_boundary, committed, stop_cycle;
  unsigned channels;
  uint32_t mask;  // The Windows speaker mask, or 0 for the default for channels.
  struct endpoint_pcm endpoint_pcm;  // Render thread only. Rebuilt on each bind.
  uint64_t queued;
  uint64_t render_played;  // Confirmed by the endpoint. Owned by the render thread.
  int16_t pcm[OPUS_SPEAKER_CHANNELS * RING_FRAMES];
  struct audio_clock last_clock;
  bool have_clock_floor;
  int64_t clock_floor;  // Window thread only. Survives AUDIO_WAITING on rebind.
  volatile LONG64 consumed, consumed_qpc;  // Diagnostics: stream frames the engine accepted.
  void* speed;  // The 1001/1000 speed stage, when the forward stream plays matched.
  volatile LONG trim_ppm, applied_trim_ppm;
  LONG trace_id;  // A generation, never a pointer. Immutable after worker creation.
};

static void trace_audio_start(struct audio_output* out) {
  static volatile LONG generation;
  if (ms_trace_enabled()) out->trace_id = InterlockedIncrement(&generation);
}

// Registered by the viewer. Without it, the fractional rate uses Windows SRC.
static const struct audio_speed_ops* speed_ops;

void audio_output_set_speed_ops(const struct audio_speed_ops* ops) {
  speed_ops = ops;
}

static LONG load(volatile LONG* value) {
  return InterlockedCompareExchange(value, 0, 0);
}

static uint64_t load64(volatile LONG64* value) {
  return (uint64_t)InterlockedCompareExchange64(value, 0, 0);
}

static bool active(void* context) {
  struct audio_output* audio = context;
  // Polled on every access unit, including long exact seek prefixes.
  // The event wakes blocked workers. A poll only needs the same flag.
  return !load(&audio->stopped);
}

#ifdef WUFFS_VIEWER_WAVE
bool audio_output_wave_ready(struct audio_output* audio) {
  if (!audio || !active(audio) || load(&audio->source_done)) return true;
  // The decoder may be reading its seek prefix or waiting for the
  // first picture. Prioritize a supply of real PCM over a new reader.
  uint32_t write = (uint32_t)load(&audio->write_pos);
  uint32_t available = write - (uint32_t)load(&audio->read_pos);
  return available <= RING_FRAMES && available >= RING_FRAMES / 4;
}

void audio_output_wave_bind(struct audio_output* audio, struct wave_feed* feed, uint64_t id) {
  if (!audio || !feed || audio->track_id != id || audio->chapters ||
      audio->decode != vp9_play_native_audio || !active(audio) ||
      InterlockedCompareExchangePointer(&audio->wave_feed, NULL, NULL)) return;
  InterlockedIncrement(&feed->references);
  if (InterlockedCompareExchangePointer(&audio->wave_feed, feed, NULL)) wave_feed_drop(feed);
}
#endif

static void fail(struct audio_output* audio, const char* message) {
  MS_TRACE(AUDIO_FAILURE, audio->trace_id, audio->track_id, 0, 0);
  InterlockedCompareExchangePointer(&audio->failure, (void*)message, NULL);
  audio_output_stop(audio);
}

// Convert a nonnegative difference without overflowing at signed PTS limits.
// Playback uses the nearest sample, while seeking keeps only samples at/after PTS.
static uint64_t frames_between(int64_t start, int64_t end, uint64_t bias) {
  uint64_t ns = (uint64_t)end - (uint64_t)start;
  return (ns / UINT64_C(1000000000)) * SAMPLE_RATE +
      ((ns % UINT64_C(1000000000)) * SAMPLE_RATE + bias) / UINT64_C(1000000000);
}

static int64_t frames_at(int64_t origin, uint64_t frames) {
  uint64_t whole = frames / SAMPLE_RATE;
  uint64_t fraction = ((frames % SAMPLE_RATE) * UINT64_C(1000000000)) / SAMPLE_RATE;
  uint64_t limit = (uint64_t)INT64_MAX - (uint64_t)origin;
  if (whole > limit / UINT64_C(1000000000) ||
      fraction > limit - whole * UINT64_C(1000000000)) return INT64_MAX;
  return (int64_t)((uint64_t)origin + whole * UINT64_C(1000000000) + fraction);
}

static int64_t sample_position(int64_t origin, int64_t pts) {
  return pts < origin ? -(int64_t)frames_between(pts, origin, UINT64_C(500000000)) :
                         (int64_t)frames_between(origin, pts, UINT64_C(500000000));
}

// Called with the schedule lock held. The first cycle can begin at a seek.
static uint64_t stop_frame(const struct audio_output* audio) {
  if (!audio->period || !audio->stop_cycle) return UINT64_MAX;
  uint64_t extra = audio->stop_cycle - 1;
  if (extra > (UINT64_MAX - audio->first_boundary) / audio->period) return UINT64_MAX;
  return audio->first_boundary + extra * audio->period;
}

static bool put_pcm(struct audio_output* audio, const int16_t* samples, uint64_t frames) {
  HANDLE waits[] = {audio->stop, audio->room};
  MS_TRACE(AUDIO_QUEUE, audio->trace_id, audio->queued, frames, samples != NULL);
  if (!audio->queued && frames)
    MOONSHOT_STAGE(12, audio->minimum_pts, frames, samples != NULL, audio->track_id, 0);
  while (frames && active(audio)) {
    uint32_t write = (uint32_t)load(&audio->write_pos);
    uint32_t read = (uint32_t)load(&audio->read_pos);
    uint32_t space = RING_FRAMES - (write - read);
    if (!space) {
      MS_TRACE(AUDIO_ROOM_WAIT, audio->trace_id, write, read, frames);
      DWORD wake = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
      MS_TRACE(AUDIO_ROOM_WAKE, audio->trace_id, wake, 0, 0);
      if (wake != WAIT_OBJECT_0 + 1) return false;
      continue;
    }
    uint32_t index = write % RING_FRAMES;
    uint32_t count = RING_FRAMES - index;
    if (count > space) count = space;
    if (count > frames) count = (uint32_t)frames;
    size_t values = (size_t)count * audio->channels;
    int16_t* dest = audio->pcm + (size_t)index * audio->channels;
    if (samples) {
      memcpy(dest, samples, values * sizeof *dest);
      samples += values;
    } else {
      memset(dest, 0, values * sizeof *dest);
    }
    InterlockedExchange(&audio->write_pos, (LONG)(write + count));
    audio->queued += count;
    frames -= count;
    SetEvent(audio->control);
  }
  return !frames && active(audio);
}

// Whether an audio_emit_pcm layout names 1 to 8 channels and, if any, a mask
// of as many speakers.
static bool layout_valid(unsigned channels, uint32_t mask) {
  unsigned speakers = 0;
  for (uint32_t m = mask; m; m &= m - 1) ++speakers;
  return channels >= 1 && channels <= OPUS_SPEAKER_CHANNELS &&
         !(mask & ~UINT32_C(0x3FFFF)) && (!mask || speakers == channels);
}

static bool queue_pcm(void* context, const int16_t* samples, size_t frames,
                      unsigned layout, int64_t timestamp) {
  struct audio_output* audio = context;
  unsigned channels = audio_pcm_channels(layout);
  MS_TRACE(AUDIO_PCM, audio->trace_id, timestamp, frames, layout);
  uint32_t mask = audio_pcm_mask(layout);
  if (!layout_valid(channels, mask) || frames > MAX_PACKET ||
      (audio->channels && (audio->channels != channels || audio->mask != mask))) {
    fail(audio, "Unsupported PCM layout or packet size.");
    return false;
  }
  if (!frames) return active(audio);
  if (!audio->channels) {
    MOONSHOT_STAGE(13, audio->minimum_pts, timestamp, frames, channels, audio->track_id);
    HANDLE waits[] = {audio->stop, audio->video};
    MS_TRACE(AUDIO_VIDEO_WAIT, audio->trace_id, audio->minimum_pts, timestamp, frames);
    DWORD wake = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    MS_TRACE(AUDIO_VIDEO_WAKE, audio->trace_id, wake, 0, 0);
    if (wake != WAIT_OBJECT_0 + 1) return false;
    MOONSHOT_STAGE(14, audio->minimum_pts, timestamp, frames, channels, audio->track_id);
    audio->first_audio_pts = audio->chapters ? 0 : timestamp;
    audio->end_audio_pts = timestamp;
    audio->origin_pts = timestamp;
    // Ordered PCM already starts at the first included output sample.
    // Re-anchoring to a fractional video edge could insert a silent sample.
    if (!audio->chapters && load(&audio->video_known) && audio->video_pts < timestamp)
      audio->origin_pts = audio->video_pts;
    if (audio->origin_pts < audio->minimum_pts) audio->origin_pts = audio->minimum_pts;
    audio->channels = channels;
    audio->mask = mask;
    MS_TRACE(AUDIO_ORIGIN, audio->trace_id, audio->origin_pts, audio->minimum_pts, timestamp);
    // The origin callback may precede a distant seek by many minutes.
    // Negotiate a paused stream as soon as its final layout is known.
    // The endpoint still waits for real PCM, prefill and release.
    if (timestamp < audio->minimum_pts && load(&audio->paused) && load(&audio->video_known)) {
      InterlockedExchange(&audio->seek_layout_ready, 1);
      SetEvent(audio->control);
    }
  }
  if (!audio->repeating) {
    int64_t end = frames_at(timestamp, frames);
    if (end >= audio->end_audio_pts) {
      audio->end_audio_pts = end;
      audio->last_audio_pts = timestamp;
      audio->last_audio_frames = frames;
    }
  }
  if (!audio->repeating && timestamp < audio->minimum_pts) {
    // Convert each endpoint on the track's grid before subtracting.
    // Callback PTS may be floored while the requested sample is rounded.
    // Subtracting these nanoseconds first can lose the boundary sample,
    // leaving a one-sample hole. Keep the existing ceil rule for genuinely
    // fractional targets, allowing half a nanosecond of PTS rounding.
    int64_t anchor = audio->first_audio_pts < timestamp ? audio->first_audio_pts : timestamp;
    uint64_t target = frames_between(anchor, audio->minimum_pts,
                                     UINT64_C(1000000000) - SAMPLE_RATE / 2);
    uint64_t chunk = (uint64_t)sample_position(anchor, timestamp);
    uint64_t skip = target > chunk ? target - chunk : 0;
    MS_TRACE(AUDIO_PREROLL_TRIM, audio->trace_id, chunk, skip, frames);
    if (skip >= frames) return active(audio);
    samples += (size_t)skip * channels;
    frames -= (size_t)skip;
    timestamp = frames_at(anchor, chunk + skip);
  }
  int64_t local = sample_position(audio->repeating ? audio->cycle_origin_pts : audio->origin_pts,
                                  timestamp);
  if (audio->pass_start > (uint64_t)INT64_MAX - (uint64_t)(local > 0 ? local : 0)) {
    fail(audio, "Audio loop timestamp overflow.");
    return false;
  }
  int64_t position = local + (int64_t)audio->pass_start;
  if (position > (int64_t)audio->queued &&
      !put_pcm(audio, NULL, (uint64_t)position - audio->queued)) return false;
  if (position < (int64_t)audio->queued) {
    uint64_t skip = audio->queued - (uint64_t)position;
    if (skip >= frames) return active(audio);
    samples += (size_t)skip * channels;
    frames -= (size_t)skip;
#ifdef WUFFS_VIEWER_WAVE
    timestamp = frames_at(timestamp, skip);
#endif
  }
#ifdef WUFFS_VIEWER_WAVE
  // Use only post-trim source packets. Do not copy a repeated cycle or
  // synthesized padding. Gain and playback-rate conversion run later.
  if (!audio->repeating) {
    struct wave_feed* feed = InterlockedCompareExchangePointer(&audio->wave_feed, NULL, NULL);
    if (feed) wave_feed_offer(feed, timestamp, layout, samples, frames);
  }
#endif
  return put_pcm(audio, samples, frames);
}

static uint64_t file_frames(const struct audio_output* audio, int64_t origin) {
  int64_t end = sample_position(origin, audio->last_audio_pts) + (int64_t)audio->last_audio_frames;
  if (audio->have_video_extent) {
    int64_t video = sample_position(origin, audio->end_video_pts);
    if (video > end) end = video;
  }
  return end > 0 ? (uint64_t)end : 0;
}

static bool finish_first_pass(struct audio_output* audio) {
  HANDLE waits[] = {audio->stop, audio->timing};
  MS_TRACE(AUDIO_EXTENT_WAIT, audio->trace_id, audio->queued, 0, 0);
  if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) return false;
  audio->cycle_origin_pts = audio->first_audio_pts;
  if (audio->have_video_extent && audio->first_video_pts < audio->cycle_origin_pts)
    audio->cycle_origin_pts = audio->first_video_pts;
  uint64_t period = file_frames(audio, audio->cycle_origin_pts);
  uint64_t boundary = file_frames(audio, audio->origin_pts);
  // Retain every frame already queued, including a rounded seek start.
  if (boundary < audio->queued) boundary = audio->queued;
  if (period < boundary) period = boundary;
  AcquireSRWLockExclusive(&audio->schedule);
  audio->period = period;
  audio->first_boundary = boundary;
  ReleaseSRWLockExclusive(&audio->schedule);
  MS_TRACE(AUDIO_CYCLE, audio->trace_id, period, boundary, audio->cycle_origin_pts);
  SetEvent(audio->control);
  return period != 0;
}

static bool may_repeat(struct audio_output* audio, uint64_t completed) {
  HANDLE waits[] = {audio->stop, audio->repeat};
  while (active(audio)) {
    uint64_t last = audio_output_stop_cycle(audio);
    if (!last || completed < last) return true;
    MS_TRACE(AUDIO_REPEAT_WAIT, audio->trace_id, completed, last, 0);
    if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) break;
  }
  return false;
}

static FILE* open_audio_source(struct audio_output* audio) {
  FILE* source = NULL;
#ifdef WUFFS_VIEWER_MP4_AUDIO
  source = history_source(audio->history);
  if (source) {
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_MKV_AUDIO)
    if (audio->local_serial)
      aac_history_bind_local_cue(source, audio->track_id, audio->minimum_pts,
                                 audio->local_serial, video_seek_local_cue);
#endif
    return source;
  }
#endif
#ifdef WUFFS_VIEWER_AV1
  struct matroska_roster* roster = video_index_roster(audio->chapters);
  if (roster) source = matroska_roster_open(roster, 0);
  else
#endif
    _wfopen_s(&source, audio->path, L"rb");
#ifdef WUFFS_VIEWER_MP4_AUDIO
  aac_history_bind(source);
#endif
  return source;
}

static unsigned __stdcall decode_audio(void* context) {
  struct audio_output* audio = context;
  MS_TRACE(AUDIO_PRODUCER, audio->trace_id, audio->track_id, audio->minimum_pts, 0);
  // A newer seek can cancel this producer before it runs or while the
  // scheduler is registering it. Skip even the file open in either case.
  if (!active(audio)) return 0;
#ifdef WUFFS_VIEWER_MP4_AUDIO
  aac_pcm_pin_worker_speakers();
#endif
  // Video decoding can saturate every core. Audio decoding is cheap and its
  // ring holds only 170 ms, so it must win the CPU: video never starves it.
  // MMCSS "Audio" (the task WASAPI itself uses for periods of 10 ms or more)
  // schedules it above normal threads, within the SystemResponsiveness share
  // that MMCSS keeps for everything else, so the window stays responsive.
  DWORD task_index = 0;
  HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &task_index);
  if (!mmcss) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  MOONSHOT_STAGE(15, audio->minimum_pts, audio->track_id, 0, 0, 0);
  MS_TRACE(AUDIO_SOURCE, audio->trace_id, mmcss != NULL, audio->chapters != NULL, 0);
  FILE* source = active(audio) ? open_audio_source(audio) : NULL;
  MS_TRACE(AUDIO_SOURCE_OPEN, audio->trace_id, source != NULL, 0, 0);
  MOONSHOT_STAGE(16, audio->minimum_pts, audio->track_id, source != NULL, 0, 0);
  const char* detail = "Opening audio input failed.";
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  int16_t* short_cycle = NULL;
  uint64_t boundary = 0, cycle = 0;
  while (source && active(audio)) {
    if (short_cycle) {
      if (!put_pcm(audio, short_cycle, audio->period)) break;
    } else {
      MS_TRACE(AUDIO_DECODE, audio->trace_id, cycle, audio->minimum_pts, audio->track_id);
#ifdef WUFFS_VIEWER_AV1
      if (audio->chapters) {
        const struct matroska_program* program = video_index_program(audio->chapters);
        result = chapter_play_audio(source, audio->chapters, audio->track_id,
            cycle ? INT64_MIN : audio->minimum_pts, vp9_play_native_track_from,
            queue_pcm, active, audio, &detail);
        if (!cycle && !audio->channels && result == AUDIO_DECODE_COMPLETE) {
          // A seek into the final fraction of one sample can leave no PCM
          // before the cut. The window sets loop policy before video start.
          // Let the first actual sample come from the next cycle, preserving
          // an exact zero-length first pass without manufacturing silence.
          HANDLE waits[] = {audio->stop, audio->video};
          if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 1 ||
              audio_output_stop_cycle(audio)) break;
          boundary = frames_between(0, program->duration_ns, UINT64_C(999999999));
          AcquireSRWLockExclusive(&audio->schedule);
          audio->period = boundary;
          audio->first_boundary = 0;
          ReleaseSRWLockExclusive(&audio->schedule);
          audio->minimum_pts = program->duration_ns;
          audio->repeating = true;
          cycle = 1;
          continue;
        }
      } else
#endif
#if defined(WUFFS_VIEWER_MKV_AUDIO) || defined(WUFFS_VIEWER_MP4_AUDIO)
      if (audio->track_id) {
        result = vp9_play_native_track_from(source, audio->track_id,
            cycle ? INT64_MIN : audio->minimum_pts, queue_pcm, active, audio, &detail);
      } else
#endif
      {
        result = audio->decode_from && !cycle
            ? audio->decode_from(source, audio->minimum_pts, queue_pcm, active, audio, &detail)
            : audio->decode(source, queue_pcm, active, audio, &detail);
      }
      MS_TRACE(AUDIO_DECODE_END, audio->trace_id, cycle, result, audio->queued);
      if (result != AUDIO_DECODE_COMPLETE || !audio->channels) break;
      if (!cycle) {
        if (!finish_first_pass(audio)) break;
        boundary = audio->first_boundary;
      }
      if (audio->queued < boundary && !put_pcm(audio, NULL, boundary - audio->queued)) break;
    }
    ++cycle;
    if (!may_repeat(audio, cycle)) break;
    if (UINT64_MAX - boundary < audio->period) {
      result = AUDIO_DECODE_ERROR;
      detail = "Audio loop duration overflow.";
      break;
    }
    if (!short_cycle && (audio->repeating || audio->origin_pts == audio->cycle_origin_pts) &&
        audio->period <= RING_FRAMES &&
        boundary - audio->pass_start == audio->period) {
      // The completed short cycle fits entirely in the ring. Preserve one
      // immutable copy so even a one-sample clip can repeat at device speed.
      size_t align = audio->channels * sizeof *short_cycle;
      short_cycle = malloc((size_t)audio->period * align);
      if (short_cycle) {
        size_t index = (size_t)(audio->pass_start % RING_FRAMES);
        size_t first = RING_FRAMES - index;
        if (first > audio->period) first = (size_t)audio->period;
        memcpy(short_cycle, audio->pcm + index * audio->channels, first * align);
        memcpy(short_cycle + first * audio->channels, audio->pcm, ((size_t)audio->period - first) * align);
      }
    }
    if (!short_cycle && _fseeki64(source, 0, SEEK_SET)) {
      result = AUDIO_DECODE_ERROR;
      detail = "Rewinding the audio input failed.";
      break;
    }
    audio->repeating = true;
    audio->pass_start = boundary;
    boundary += audio->period;
  }
  free(short_cycle);
#ifdef WUFFS_VIEWER_MP4_AUDIO
  aac_history_unbind();
#endif
  if (source) fclose(source);
  if (result == AUDIO_DECODE_ERROR && active(audio))
    fail(audio, detail ? detail : "Decoding audio failed.");
  InterlockedExchange(&audio->source_done,
      result == AUDIO_DECODE_NO_TRACK && !audio->channels ? SOURCE_NO_TRACK : SOURCE_FINISHED);
  SetEvent(audio->control);
  if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
  MS_TRACE(AUDIO_PRODUCER_END, audio->trace_id, cycle, result, audio->queued);
  return 0;
}

// The stream format for channels S16 samples at stream_rate: extensible,
// with the speaker mask, or the RFC 7845 family 1 speakers when mask is 0,
// for more than two channels or an explicit mask.
static void speaker_format(WAVEFORMATEXTENSIBLE* spec, unsigned channels, uint32_t mask,
                           unsigned stream_rate) {
  WAVEFORMATEX* format = &spec->Format;
  *spec = (WAVEFORMATEXTENSIBLE){0};
  *format = (WAVEFORMATEX){WAVE_FORMAT_PCM, (WORD)channels, stream_rate,
                          stream_rate * channels * 2, (WORD)(channels * 2), 16, 0};
  if (channels > 2 || mask) {
    format->wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    format->cbSize = sizeof *spec - sizeof *format;
    spec->Samples.wValidBitsPerSample = format->wBitsPerSample;
    spec->dwChannelMask = mask ? mask : opus_speaker_layouts[channels].mask;
    spec->SubFormat = pcm_subformat;
  }
}

static bool endpoint_format(struct audio_output* audio, IAudioClient* client,
                            WAVEFORMATEXTENSIBLE* spec, unsigned rate) {
  struct endpoint_pcm* out = &audio->endpoint_pcm;
  if (!out->channels) {
#ifdef WUFFS_VIEWER_MP4_AUDIO
    // The device actually activated can differ from the producer's probe.
    // Ask the already activated client once, including after device loss.
    WAVEFORMATEX* mix = NULL;
    uint32_t speakers = 0;
    if (audio->channels > 1 && SUCCEEDED(IAudioClient_GetMixFormat(client, &mix)))
      speakers = mix_speaker_mask(mix);
    if (mix) CoTaskMemFree(mix);
    if (!prepare_endpoint_pcm(out, audio->channels, audio->mask, speakers)) return false;
#else
    (void)client;
    out->channels = audio->channels;
    out->mask = audio->mask;
#endif
  }
  speaker_format(spec, out->channels, out->mask, rate);
  return true;
}

static HRESULT init_client(struct audio_output* audio, IMMDevice* device, IAudioClient** client,
                           unsigned stream_rate, unsigned* period) {
  WAVEFORMATEXTENSIBLE spec;
  WAVEFORMATEX* format = &spec.Format;
  DWORD event_flag = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
  *period = 0;
  if (!active(audio)) return E_ABORT;
  HRESULT result;
  // The fractional rate uses the shared engine's automatic format conversion.
  if (stream_rate == SAMPLE_RATE) {
    IAudioClient3* low_latency = NULL;
    result = IMMDevice_Activate(device, &client3_iid, CLSCTX_ALL, NULL, (void**)&low_latency);
    if (SUCCEEDED(result)) {
      if (!active(audio) || !endpoint_format(audio, (IAudioClient*)low_latency, &spec, stream_rate)) {
        IAudioClient3_Release(low_latency);
        return E_FAIL;
      }
      UINT32 standard, fundamental, minimum, maximum;
      result = IAudioClient3_GetSharedModeEnginePeriod(low_latency, format, &standard,
                                                       &fundamental, &minimum, &maximum);
      if (SUCCEEDED(result) && active(audio)) {
        result = IAudioClient3_InitializeSharedAudioStream(low_latency, event_flag,
                                                           minimum, format, NULL);
        if (SUCCEEDED(result)) {
          *client = (IAudioClient*)low_latency;
          *period = minimum;
          return result;
        }
      }
      IAudioClient3_Release(low_latency);
    }
  }
  // A low-latency activation or format probe can block across several
  // seeks. The same worker must serve the newest request next.
  if (!active(audio)) return E_ABORT;
  result = IMMDevice_Activate(device, &client_iid, CLSCTX_ALL, NULL, (void**)client);
  if (FAILED(result)) return result;
  if (!active(audio)) return E_ABORT;
  if (!endpoint_format(audio, *client, &spec, stream_rate)) return E_FAIL;
  REFERENCE_TIME engine_period = 0;
  if (SUCCEEDED(IAudioClient_GetDevicePeriod(*client, &engine_period, NULL)) && engine_period > 0) {
    *period = (unsigned)(((uint64_t)engine_period * stream_rate + 5000000) / 10000000);
  }
  if (!active(audio)) return E_ABORT;
  return IAudioClient_Initialize(*client, AUDCLNT_SHAREMODE_SHARED,
      event_flag | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
      0, 0, format, NULL);
}

// Only a format refusal merits a different layout. An unavailable device
// must go directly to recovery. Retry fractional speed at the source rate.
static HRESULT init_routed_client(struct audio_output* audio, IMMDevice* device,
                                  IAudioClient** client, unsigned* stream_rate,
                                  unsigned device_rate, unsigned* period) {
  for (;;) {
    HRESULT result = init_client(audio, device, client, device_rate, period);
    if (SUCCEEDED(result) || !*client ||
        (result != AUDCLNT_E_UNSUPPORTED_FORMAT && result != E_INVALIDARG)) return result;
    IAudioClient_Release(*client);
    *client = NULL;
    if (device_rate != SAMPLE_RATE) {
      *stream_rate = device_rate = SAMPLE_RATE;
      continue;
    }
#ifdef WUFFS_VIEWER_MP4_AUDIO
    if (audio->endpoint_pcm.channels > 2) {
      if (!prepare_endpoint_pcm(&audio->endpoint_pcm, audio->channels, audio->mask, 3)) return E_FAIL;
      continue;
    }
#endif
    return result;
  }
}

// Contiguous PCM from the speed stage or preview, or two runs straddling
// the ring boundary. GetBuffer and ReleaseBuffer always count device frames.
static HRESULT submit_pcm(IAudioRenderClient* render, struct audio_output* audio,
                          const int16_t* samples, UINT32 first, const int16_t* tail, UINT32 count) {
  BYTE* dest;
  MS_TRACE(AUDIO_BUFFER, audio->trace_id, count, audio->channels, audio->endpoint_pcm.channels);
  HRESULT result = IAudioRenderClient_GetBuffer(render, count, &dest);
  MS_TRACE(AUDIO_BUFFER_READY, audio->trace_id, count, result, 0);
  if (FAILED(result)) return result;
  // The endpoint may have stalled with an outstanding buffer while the
  // window replaced us. Pair the calls without submitting stale media.
  if (!active(audio)) {
    MS_TRACE(AUDIO_BUFFER_SILENT, audio->trace_id, count, 1, 0);
    return IAudioRenderClient_ReleaseBuffer(render, count, AUDCLNT_BUFFERFLAGS_SILENT);
  }
  unsigned target = 100 - (unsigned)load(&audio->attenuation);
  if (audio->pcm_gain && !target && (!audio->pcm_level_set || !audio->pcm_level)) {
    audio->pcm_level = 0;
    audio->pcm_level_set = true;
    MS_TRACE(AUDIO_BUFFER_SILENT, audio->trace_id, count, 0, 0);
    return IAudioRenderClient_ReleaseBuffer(render, count, AUDCLNT_BUFFERFLAGS_SILENT);
  }
  const struct endpoint_pcm* out = &audio->endpoint_pcm;
  bool ok = copy_endpoint_pcm(out, audio->channels, dest, samples, first);
  if (ok && first < count) {
    BYTE* second = dest + (size_t)first * out->channels * sizeof *samples;
    ok = copy_endpoint_pcm(out, audio->channels, second, tail, count - first);
  }
  if (ok && audio->pcm_gain) {
    if (!audio->pcm_level_set) {
      audio->pcm_level = target;
      audio->pcm_level_set = true;
    }
    if (target != 100 || audio->pcm_level != 100) {
      audio->pcm_level = speed_ops->gain(audio->pcm_gain, dest,
          (size_t)count * out->channels * sizeof *samples, out->channels, audio->pcm_level, target);
    }
  }
  result = IAudioRenderClient_ReleaseBuffer(render, count, ok ? 0 : AUDCLNT_BUFFERFLAGS_SILENT);
  MS_TRACE(AUDIO_SUBMIT, audio->trace_id, count, result, ok);
  return ok ? result : E_FAIL;
}

static HRESULT submit(IAudioRenderClient* render, struct audio_output* audio,
                      uint32_t read, uint32_t count) {
  uint32_t index = read % RING_FRAMES;
  uint32_t first = RING_FRAMES - index;
  if (first > count) first = count;
  return submit_pcm(render, audio, audio->pcm + (size_t)index * audio->channels, first,
                    audio->pcm, count);
}

static void publish(struct audio_output* audio, uint64_t played,
                    uint64_t qpc, uint64_t submitted, enum audio_state state) {
  InterlockedIncrement(&audio->clock_seq);
  InterlockedExchange64(&audio->played, (LONG64)played);
  InterlockedExchange64(&audio->clock_qpc, (LONG64)qpc);
  InterlockedExchange64(&audio->submitted, (LONG64)submitted);
  InterlockedExchange(&audio->state, state);
  InterlockedIncrement(&audio->clock_seq);
  MS_TRACE(AUDIO_CLOCK_SAMPLE, audio->trace_id, played, qpc, submitted);
}

static void note_consumed(struct audio_output* audio, uint64_t consumed) {
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  InterlockedExchange64(&audio->consumed, (LONG64)consumed);
  InterlockedExchange64(&audio->consumed_qpc, now.QuadPart);
}

void audio_output_set_trim(struct audio_output* audio, int ppm) {
  if (ppm > AUDIO_SPEED_MAX_TRIM_PPM) ppm = AUDIO_SPEED_MAX_TRIM_PPM;
  if (ppm < -AUDIO_SPEED_MAX_TRIM_PPM) ppm = -AUDIO_SPEED_MAX_TRIM_PPM;
  if (audio->speed && InterlockedExchange(&audio->trim_ppm, ppm) != ppm) SetEvent(audio->control);
}

int audio_output_trim(struct audio_output* audio) {
  return audio->speed ? (int)load(&audio->applied_trim_ppm) : 0;
}

bool audio_output_speed_stage(struct audio_output* audio) {
  return audio->speed != NULL;
}

uint64_t audio_output_consumed(struct audio_output* audio, uint64_t* qpc) {
  *qpc = load64(&audio->consumed_qpc);
  return load64(&audio->consumed);
}

// First video start only. Device frame zero is not a usable clock
// anchor: a shared endpoint can report zero through a whole engine
// period. Run it on silence until it reports progress. Align the first
// real sample to a display slot using that observation, with no change
// to the PCM ring, source timestamps, playback speed or loop boundaries.
struct device_preroll {
  uint64_t frames, target;
};

void audio_output_start_grid(struct audio_output* audio, double sync_100ns, double period_100ns) {
  if (sync_100ns > 0 && period_100ns > 0 && period_100ns <= 1e7 &&
      load(&audio->paused) && load(&audio->video_known) &&
      !load(&audio->device_starts) && !load(&audio->start_grid)) {
    audio->sync_100ns = sync_100ns;
    audio->period_100ns = period_100ns;
    InterlockedExchange(&audio->start_grid, 1);
  }
}

static uint64_t preroll_target(struct audio_output* audio, uint64_t submitted,
                               uint64_t position, uint64_t qpc, unsigned rate) {
  // At qpc the endpoint played position frames. The first unfilled
  // device frame follows all the silence already submitted. Round the
  // distance to the next vblank to the nearest device sample.
  // If audio leads, align the first video timestamp and preserve the
  // authored separation. The device rate can differ from media speed.
  double lead = ((double)audio->video_pts - (double)audio->origin_pts) *
                (SAMPLE_RATE / 100.0) / audio_output_stream_rate(audio);
  double elapsed = (double)qpc - audio->sync_100ns + lead +
                   ((double)submitted - (double)position) * 1e7 / rate;
  double remaining = ceil(elapsed / audio->period_100ns) * audio->period_100ns - elapsed;
  return submitted + (uint64_t)(remaining * rate / 1e7 + 0.5);
}

static HRESULT prime_video(struct audio_output* audio, IAudioClient* client,
                           IAudioRenderClient* render, struct device_preroll* prime,
                           bool* running, unsigned rate, UINT32 capacity, UINT32* padding,
                           uint64_t position, uint64_t qpc) {
  if (!load(&audio->start_grid) || (!prime->frames && load(&audio->device_starts)))
    return S_OK;
  if (!prime->target && prime->frames) {
    if (position && qpc)
      prime->target = preroll_target(audio, prime->frames, position, qpc, rate);
    else if (prime->frames >= 2ULL * capacity)
      prime->target = prime->frames;  // No usable position. Bound the wait.
  }
  UINT32 count = capacity - *padding;
  if (prime->target && count > prime->target - prime->frames)
    count = (UINT32)(prime->target - prime->frames);
  MS_TRACE(AUDIO_PRIME, audio->trace_id, prime->frames, prime->target, count);
  if (count) {
    BYTE* silence;
    HRESULT result = IAudioRenderClient_GetBuffer(render, count, &silence);
    if (SUCCEEDED(result))
      result = IAudioRenderClient_ReleaseBuffer(render, count, AUDCLNT_BUFFERFLAGS_SILENT);
    if (FAILED(result)) return result;
    prime->frames += count;
    *padding += count;
  }
  if (!*running && *padding && active(audio) && !load(&audio->paused)) {
    MOONSHOT_STAGE(17, audio->minimum_pts, *padding, 0, 0, 0);
    MS_TRACE(AUDIO_PRIME_START, audio->trace_id, *padding, position, qpc);
    HRESULT result = IAudioClient_Start(client);
    MS_TRACE(AUDIO_PRIME_RESULT, audio->trace_id, result, 0, 0);
    MOONSHOT_STAGE(18, audio->minimum_pts, *padding, result, 0, 0);
    if (FAILED(result)) return result;
    InterlockedIncrement(&audio->device_starts);
    *running = true;
  }
  return S_OK;
}

static uint64_t media_device_frame(struct device_preroll prime, uint64_t position,
                                   UINT64* qpc, unsigned rate) {
  if (position >= prime.frames) return position - prime.frames;
  // No media sample has played yet. Predict the instant the first
  // one reaches the device from the same clock reading as the position.
  if (*qpc) *qpc += ((prime.frames - position) * 10000000 + rate / 2) / rate;
  return 0;
}

static HRESULT finish_stream(IAudioClient* client, bool running, HRESULT result) {
  // Preserve the original recovery reason. A failure during an ordinary
  // stop must discard the session too, even if the request was canceled.
  if (running) {
    MS_TRACE(AUDIO_STOP_CLIENT, result, 0, 0, 0);
    HRESULT stopped = IAudioClient_Stop(client);
    MS_TRACE(AUDIO_STOP_RESULT, result, stopped, 0, 0);
    if (SUCCEEDED(result) && FAILED(stopped)) return stopped;
  }
  return result;
}

static DWORD wait_for_audio(struct audio_output* out, HANDLE* waits, bool running) {
  (void)out;
  MS_TRACE(AUDIO_EVENT_WAIT, out->trace_id, running, 0, 0);
  DWORD wait = WaitForMultipleObjects(3, waits, FALSE, running ? 2000 : INFINITE);
  MS_TRACE(AUDIO_EVENT_WAKE, out->trace_id, wait, 0, 0);
  return wait;
}

static HRESULT service(struct audio_output* audio, IAudioClient* client,
                       IAudioRenderClient* render, IAudioClock* clock,
                       HANDLE event, UINT32 capacity) {
  const unsigned stream_rate = audio_output_stream_rate(audio);
  UINT64 frequency;
  HRESULT result = IAudioClock_GetFrequency(clock, &frequency);
  if (FAILED(result)) return result;
  if (!frequency) return E_FAIL;
  DWORD task_index = 0;
  HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);
  HANDLE waits[] = {audio->stop, audio->control, event};
  const uint64_t device_origin = audio->render_played;
  struct device_preroll prime = {0};
  uint64_t written = device_origin, played = device_origin, rebuffer_offset = 0;
  uint64_t trailing_silence = 0;
  UINT64 position = 0, qpc = 0;
  bool running = false;
  uint32_t prefill = capacity < RING_FRAMES ? capacity : RING_FRAMES;
  while (active(audio)) {
    if (load(&audio->switch_endpoint)) {
      result = AUDCLNT_E_DEVICE_INVALIDATED;
      break;
    }
    UINT32 padding;
    result = IAudioClient_GetCurrentPadding(client, &padding);
    if (FAILED(result)) break;
    note_consumed(audio, written > padding ? written - padding : 0);
    bool ended = load(&audio->source_done) != 0;
    bool paused = load(&audio->paused) != 0;
    uint32_t read = (uint32_t)written;
    uint32_t available = (uint32_t)load(&audio->write_pos) - read;
    AcquireSRWLockShared(&audio->schedule);
    uint64_t limit = stop_frame(audio);
    ReleaseSRWLockShared(&audio->schedule);
    uint64_t remaining = limit > written ? limit - written : 0;
    if (available >= remaining) {
      available = (uint32_t)remaining;
      ended = true;
    }
    if (ended && !available && !padding && played == written &&
        (!running || trailing_silence >= stream_rate)) {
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

    bool underrun = running && !ended && !paused && !available && !padding;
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
    uint64_t raw = (uint64_t)((double)position * stream_rate / (double)frequency);
    if (!paused && !written && active(audio) && (available >= prefill || (ended && available))) {
      result = prime_video(audio, client, render, &prime, &running, stream_rate, capacity, &padding,
                           raw, positioned ? qpc : 0);
      if (FAILED(result)) break;
    }
    if (positioned) {
      uint64_t frames = device_origin + media_device_frame(prime, raw, &qpc, stream_rate);
      if (underrun && frames > written) rebuffer_offset = frames - written;
      uint64_t adjusted = frames > rebuffer_offset ? frames - rebuffer_offset : 0;
      if (adjusted > written) adjusted = written;
      if (adjusted > played) {
        // Keep submitted samples available until the endpoint confirms them.
        // The next endpoint can resume from this exact PCM ring position.
        audio->render_played = played = adjusted;
        InterlockedExchange(&audio->read_pos, (LONG)(uint32_t)played);
        SetEvent(audio->room);
      }
    } else {
      qpc = 0;
    }
    // On an explicit restart after EOF, silence already handed to WASAPI
    // has no source timestamp. Let the previous media reach its end, then
    // subtract the silent interval from subsequent device-clock readings.
    bool can_resume = !trailing_silence || ended || played == written;
    if (!ended && trailing_silence && can_resume) {
      rebuffer_offset += trailing_silence;
      trailing_silence = 0;
    }
    if (!active(audio)) break;
    if (!paused && can_resume && (running || available >= prefill || (ended && available) || padding)) {
      uint32_t count = capacity - padding;
      if (count > available) count = available;
      if (count) {
        // Reserve this span for playback before calling WASAPI. Loop-off
        // sees a single committed boundary even if the device stalls.
        // On invalidation the ring retains the span for the next client.
        AcquireSRWLockExclusive(&audio->schedule);
        limit = stop_frame(audio);
        remaining = limit > written ? limit - written : 0;
        if (count > remaining) count = (uint32_t)remaining;
        uint64_t next = written + count;
        if (next > audio->committed) audio->committed = next;
        ReleaseSRWLockExclusive(&audio->schedule);
        if (count) result = submit(render, audio, read, count);
        if (FAILED(result)) break;
        written = next;
      }
      if (ended && count == available && trailing_silence < stream_rate) {
        // A short final buffer can leave the Windows mixer's tail queued
        // beyond the reported media drain. Feed silence on the same client
        // before idle shutdown. This adds no frames to the media clock.
        UINT32 silence = capacity - padding - count;
        if (silence > stream_rate - trailing_silence) silence = (UINT32)(stream_rate - trailing_silence);
        if (silence) {
          BYTE* empty;
          result = IAudioRenderClient_GetBuffer(render, silence, &empty);
          if (SUCCEEDED(result))
            result = IAudioRenderClient_ReleaseBuffer(render, silence, AUDCLNT_BUFFERFLAGS_SILENT);
          if (FAILED(result)) break;
          trailing_silence += silence;
        }
      }
      // A seek can retire this output during GetBuffer or ReleaseBuffer.
      // Do not start a retired stream when that call returns.
      if (!running && (count || padding) && active(audio) && !load(&audio->paused)) {
        MOONSHOT_STAGE(19, audio->minimum_pts, padding, count, 0, 0);
        MS_TRACE(AUDIO_START, audio->trace_id, padding, count, played);
        result = IAudioClient_Start(client);
        MS_TRACE(AUDIO_START_RESULT, audio->trace_id, result, 0, 0);
        MOONSHOT_STAGE(20, audio->minimum_pts, padding, count, result, 0);
        if (FAILED(result)) break;
        running = true;
        InterlockedExchange64(&audio->resume_floor, (LONG64)played);
        InterlockedIncrement(&audio->device_starts);
        qpc = 0;
      }
    }
    enum audio_state state = ended && !available && played == written ? AUDIO_DRAINED :
                             (written > device_origin ? AUDIO_CLOCK : AUDIO_WAITING);
    MS_TRACE(AUDIO_SERVICE, audio->trace_id, state, available, padding);
    publish(audio, played, running ? qpc : 0, written, state);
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
  return result;
}

#include "audio-speed-service.inc"

typedef HRESULT (*render_service)(struct audio_output*, IAudioClient*, IAudioRenderClient*,
                                  IAudioClock*, HANDLE, UINT32);
typedef void (*render_rebind)(struct audio_output*);

// Only the persistent forward worker uses this slot. All COM services,
// including their final releases, remain on the thread that acquired them.
struct endpoint_session {
  IAudioClient* client;
  IAudioRenderClient* render;
  IAudioClock* clock;
  HANDLE event;
  wchar_t* identity;
  UINT32 capacity;
  unsigned period, rate, channels;
  uint32_t mask;
  bool speed;
  struct endpoint_pcm pcm;
};

static __declspec(thread) struct endpoint_session* retained;

static void close_session(struct endpoint_session* s) {
  close_endpoint_pcm(&s->pcm);
  if (s->clock) IAudioClock_Release(s->clock);
  if (s->render) IAudioRenderClient_Release(s->render);
  if (s->client) IAudioClient_Release(s->client);
  if (s->event) CloseHandle(s->event);
  CoTaskMemFree(s->identity);
  *s = (struct endpoint_session){0};
}

static bool reset_session(struct endpoint_session* s, const struct audio_output* audio,
                          const wchar_t* id, unsigned rate) {
  UINT32 padding;
  // Reset flushes every pending sample and puts the stream clock at zero.
  // Never reuse an invalidated, still-running or incompatible stream.
  return s->client && id && s->identity && !wcscmp(id, s->identity) &&
         s->channels == audio->channels && s->mask == audio->mask && s->rate == rate &&
         s->speed == (audio->speed != NULL) && SUCCEEDED(IAudioClient_Reset(s->client)) &&
         SUCCEEDED(IAudioClient_GetCurrentPadding(s->client, &padding)) && !padding &&
         ResetEvent(s->event);
}

static HRESULT open_and_serve_endpoint(struct audio_output* audio, render_service serve,
                                       render_rebind rebind, bool* stable) {
  HRESULT result = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  if (FAILED(result)) return result;
  IMMDeviceEnumerator* devices = NULL;
  IMMDevice* device = NULL;
  struct endpoint_session local = {0};
  struct endpoint_session* s = retained ? retained : &local;
  wchar_t* identity = NULL;
  unsigned stream_rate = audio->requested_rate ? audio->requested_rate : SAMPLE_RATE;
  // The speed stage, forward or preview, resamples to the endpoint's 48 kHz.
  // Its media rate stays the clock rate.
  unsigned device_rate = audio->speed ? SAMPLE_RATE : stream_rate;
  result = CoCreateInstance(&device_enumerator, NULL, CLSCTX_ALL,
                            &device_enumerator_iid, (void**)&devices);
  if (SUCCEEDED(result))
    result = IMMDeviceEnumerator_GetDefaultAudioEndpoint(devices, eRender, eMultimedia, &device);
  if (SUCCEEDED(result) && FAILED(IMMDevice_GetId(device, &identity))) identity = NULL;
  MS_TRACE(AUDIO_DEFAULT, audio->trace_id, result, s->client != NULL, device_rate);
  if (SUCCEEDED(result) && reset_session(s, audio, identity, stream_rate)) {
    MS_TRACE(AUDIO_REUSE, audio->trace_id, stream_rate, s->capacity, s->period);
    audio->endpoint_pcm = s->pcm;
    s->pcm = (struct endpoint_pcm){0};
  } else if (SUCCEEDED(result)) {
    MS_TRACE(AUDIO_NEGOTIATE, audio->trace_id, stream_rate, audio->channels, audio->mask);
    close_session(s);
    s->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!s->event) result = E_FAIL;
    if (SUCCEEDED(result))
      result = init_routed_client(audio, device, &s->client, &stream_rate, device_rate, &s->period);
    if (SUCCEEDED(result)) result = IAudioClient_GetBufferSize(s->client, &s->capacity);
    if (SUCCEEDED(result) && !s->capacity) result = E_FAIL;
    if (SUCCEEDED(result)) result = IAudioClient_SetEventHandle(s->client, s->event);
    if (SUCCEEDED(result))
      result = IAudioClient_GetService(s->client, &render_iid, (void**)&s->render);
    if (SUCCEEDED(result))
      result = IAudioClient_GetService(s->client, &clock_iid, (void**)&s->clock);
    s->identity = identity;
    identity = NULL;
    s->rate = stream_rate;
    s->channels = audio->channels;
    s->mask = audio->mask;
    s->speed = audio->speed != NULL;
  }
  CoTaskMemFree(identity);
  if (SUCCEEDED(result)) {
    REFERENCE_TIME latency = 0;
    if (FAILED(IAudioClient_GetStreamLatency(s->client, &latency)) || latency < 0) latency = 0;
    MS_TRACE(AUDIO_ENDPOINT_READY, audio->trace_id, s->capacity, s->period, latency);
    InterlockedExchange64(&audio->stream_latency_100ns, latency);
    InterlockedExchange(&audio->min_period_frames, (LONG)s->period);
    InterlockedExchange(&audio->stream_rate, (LONG)stream_rate);
    InterlockedExchange(&audio->buffer_frames, (LONG)s->capacity);
    AcquireSRWLockExclusive(&audio->endpoint_lock);
    audio->endpoint_id = s->identity;
    ReleaseSRWLockExclusive(&audio->endpoint_lock);
    ULONGLONG started = GetTickCount64();
    result = serve(audio, s->client, s->render, s->clock, s->event, s->capacity);
    *stable = GetTickCount64() - started >= 1000;
    MS_TRACE(AUDIO_SERVICE_END, audio->trace_id, result, *stable, 0);
    // Stop extrapolating immediately. Releasing a failed client can block
    // while Windows tears down the old graph.
    if (FAILED(result) && active(audio)) rebind(audio);
    AcquireSRWLockExclusive(&audio->endpoint_lock);
    audio->endpoint_id = NULL;
    InterlockedExchange(&audio->switch_endpoint, 0);
    ReleaseSRWLockExclusive(&audio->endpoint_lock);
    s->pcm = audio->endpoint_pcm;
    audio->endpoint_pcm = (struct endpoint_pcm){0};
  }
  close_endpoint_pcm(&audio->endpoint_pcm);
  if (!retained || FAILED(result) || !s->identity) close_session(s);
  if (device) IMMDevice_Release(device);
  if (devices) IMMDeviceEnumerator_Release(devices);
  CoUninitialize();
  return result;
}

static bool endpoint_invalidated(HRESULT result) {
  return result == AUDCLNT_E_DEVICE_INVALIDATED || result == AUDCLNT_E_RESOURCES_INVALIDATED ||
         result == AUDCLNT_E_SERVICE_NOT_RUNNING || result == HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}

static DWORD endpoint_retry_ms(HRESULT result, bool stable, unsigned* attempts) {
  // A slow failed activation is not a successful period of playback.
  // Only a stable endpoint earns another full set of retries.
  if (stable) *attempts = 0;
  if ((!*attempts && !endpoint_invalidated(result)) || *attempts >= 3) return INFINITE;
  // The replacement may already be available. Try it once immediately.
  return 100 * (*attempts)++;
}

static unsigned run_endpoint(struct audio_output* audio, render_service serve, render_rebind rebind) {
  unsigned attempts = 0;
  while (active(audio)) {
    bool stable = false;
    MS_TRACE(AUDIO_CONNECT, audio->trace_id, attempts, audio->requested_rate, audio->speed != NULL);
    HRESULT result = open_and_serve_endpoint(audio, serve, rebind, &stable);
    MS_TRACE(AUDIO_DISCONNECT, audio->trace_id, attempts, result, stable);
    if (SUCCEEDED(result) || !active(audio)) break;
    DWORD delay = endpoint_retry_ms(result, stable, &attempts);
    MS_TRACE(AUDIO_RETRY, audio->trace_id, delay, attempts, 0);
    if (delay == INFINITE) {
      fail(audio, attempts ? "Windows could not reopen the audio endpoint." :
                           "Windows Core Audio could not render this stream.");
      break;
    }
    if (delay && WaitForSingleObject(audio->stop, delay) != WAIT_TIMEOUT) break;
  }
  return 0;
}

static void rebind_forward(struct audio_output* audio) {
  publish(audio, audio->render_played, 0, audio->render_played, AUDIO_WAITING);
}

static unsigned __stdcall render_audio(void* context) {
  struct audio_output* audio = context;
  MS_TRACE(AUDIO_RENDERER, audio->trace_id, audio->track_id, 0, 0);
  HANDLE wake[] = {audio->stop, audio->control};
  for (;;) {
    bool ended = load(&audio->source_done) != 0;
    if (load(&audio->write_pos) || load(&audio->seek_layout_ready))
      return run_endpoint(audio, audio->speed ? service_speed : service, rebind_forward);
    AcquireSRWLockShared(&audio->schedule);
    bool empty_seek = stop_frame(audio) == 0;
    ReleaseSRWLockShared(&audio->schedule);
    if (empty_seek) publish(audio, 0, 0, 0, AUDIO_DRAINED);
    MS_TRACE(AUDIO_PREFILL, audio->trace_id, empty_seek, ended, 0);
    if (ended ||
        WaitForMultipleObjects(2, wake, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) return 0;
  }
}
#ifdef WUFFS_VIEWER_MP4_AUDIO
// The window owns at most one forward presentation. A seek stops the old
// presentation before publishing a new one. The worker keeps no reference
// to an output after signaling its completion event. Superseded, unstarted
// requests can be retired without entering Windows audio at all.
struct render_queue {
  SRWLOCK lock;
  HANDLE wake;
  struct audio_output* pending;
  bool retire;
};
static __declspec(thread) struct render_queue* current_renderer;

static void retire_renderer(void) {
  struct render_queue* q = current_renderer;
  if (!q) return;
  current_renderer = NULL;
  AcquireSRWLockExclusive(&q->lock);
  q->retire = true;
  SetEvent(q->wake);
  ReleaseSRWLockExclusive(&q->lock);
}

static unsigned __stdcall forward_worker(void* context) {
  struct render_queue* q = context;
  struct endpoint_session session = {0};
  HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  if (SUCCEEDED(com)) retained = &session;
  for (;;) {
    // Drop an idle endpoint after a pause in requests, e.g. mute through
    // the Windows control panel. Keep no stream alive across media opens.
    DWORD wait = WaitForSingleObject(q->wake, session.client ? 1000 : INFINITE);
    if (wait == WAIT_TIMEOUT) close_session(&session);
    AcquireSRWLockExclusive(&q->lock);
    struct audio_output* audio = q->pending;
    q->pending = NULL;
    bool retire = q->retire;
    ReleaseSRWLockExclusive(&q->lock);
    if (audio) {
      if (active(audio)) render_audio(audio);
      MS_TRACE(AUDIO_RENDERED, audio->trace_id, retire, 0, 0);
      SetEvent(audio->renderer);
    }
    if (retire) break;
  }
  if (SUCCEEDED(com)) {
    close_session(&session);
    retained = NULL;
    CoUninitialize();
  }
  CloseHandle(q->wake);
  free(q);
  return 0;
}

static bool queue_forward(struct audio_output* audio) {
  if (!use_history || audio->decode != vp9_play_native_audio) return false;
  struct render_queue* q = current_renderer;
  if (!q) {
    q = calloc(1, sizeof *q);
    if (!q) return false;
    q->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE worker = q->wake ? (HANDLE)_beginthreadex(NULL, 0, forward_worker, q, 0, NULL) : NULL;
    if (!worker) {
      if (q->wake) CloseHandle(q->wake);
      free(q);
      return false;
    }
    CloseHandle(worker);
    current_renderer = q;
  }
  audio->renderer = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!audio->renderer) return false;
  AcquireSRWLockExclusive(&q->lock);
  MS_TRACE(AUDIO_ENQUEUE, audio->trace_id, q->pending ? q->pending->trace_id : 0, 0, 0);
  if (q->pending) SetEvent(q->pending->renderer);
  q->pending = audio;
  SetEvent(q->wake);
  ReleaseSRWLockExclusive(&q->lock);
  return true;
}
#endif

struct audio_output* audio_output_start_at_rate(const wchar_t* path, audio_decode_pcm decode,
                                                int64_t min_pts_ns, unsigned stream_rate) {
  return audio_output_start_track(path, decode, min_pts_ns, stream_rate, 0);
}

struct audio_output* audio_output_start_track(const wchar_t* path, audio_decode_pcm decode,
                                             int64_t min_pts_ns, unsigned stream_rate, uint64_t id) {
  return audio_output_start_program(path, decode, min_pts_ns, stream_rate, id, NULL);
}

#if defined(WUFFS_VIEWER_MP4_AUDIO) && defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_MKV_AUDIO)
// The retained history owns this table for the entire worker lifetime.
// The window thread only checks the published plan. The decoder also
// checks the reopened file when it requests the exact same serial.
static uint64_t audio_local_serial(struct audio_output* out) {
  if (!out->history || out->minimum_pts <= 0 || !mkv_audio_local_aac_seek_enabled()) return 0;
  struct video_seek_table* table =
      InterlockedCompareExchangePointer((void* volatile*)&out->history->directory, NULL, NULL);
  return video_seek_local_serial(table, out->minimum_pts);
}
#endif

bool audio_output_seek_current(struct audio_output* audio) {
  if (!audio) return false;
#if defined(WUFFS_VIEWER_MP4_AUDIO) && defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_MKV_AUDIO)
  if (audio->local_serial) return audio->local_serial == audio_local_serial(audio);
#endif
  return true;
}

static void bind_audio_program(struct audio_output* out, struct video_index* index) {
#ifdef WUFFS_VIEWER_AV1
  if (video_index_program(index)) {
    video_index_retain(index);
    out->chapters = index;
  }
#else
  (void)out, (void)index;
#endif
#ifdef WUFFS_VIEWER_MP4_AUDIO
  if (!out->chapters && out->decode == vp9_play_native_audio)
    out->history = retain_history(out->path, out->track_id);
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_MKV_AUDIO)
  // An ordinary index has no chapter program but still supersedes any
  // early local plan for the same presentation time.
  out->local_serial = index ? 0 : audio_local_serial(out);
  MS_TRACE(AUDIO_PLAN, out->trace_id, out->local_serial, out->history != NULL, out->chapters != NULL);
#endif
#endif
}

static void release_audio_program(struct audio_output* out) {
#ifdef WUFFS_VIEWER_MP4_AUDIO
  release_history(out->history);
#endif
#ifdef WUFFS_VIEWER_AV1
  video_index_release(out->chapters);
#else
  (void)out;
#endif
}

struct audio_output* audio_output_start_program(const wchar_t* path, audio_decode_pcm decode,
    int64_t min_pts_ns, unsigned stream_rate, uint64_t id, struct video_index* index) {
  if (stream_rate != SAMPLE_RATE && stream_rate != AUDIO_OUTPUT_FRACTIONAL_RATE) return NULL;
  struct audio_output* audio = calloc(1, sizeof *audio);
  if (!audio) return NULL;
  if (speed_ops && speed_ops->create_gain) {
    audio->pcm_gain = speed_ops->create_gain();
    if (!audio->pcm_gain) { free(audio); return NULL; }
  }
  audio->path = _wcsdup(path);
  audio->decode = decode;
  audio->track_id = id;
  audio->minimum_pts = min_pts_ns;
  trace_audio_start(audio);
  MS_TRACE(AUDIO_OPEN, audio->trace_id, min_pts_ns, id, stream_rate);
  bind_audio_program(audio, index);
  if (decode == vp9_play_native_audio) audio->decode_from = vp9_play_native_audio_from;
  MOONSHOT_STAGE(21, min_pts_ns, id, stream_rate, index != NULL, 0);
  audio->requested_rate = stream_rate;
  if (stream_rate == AUDIO_OUTPUT_FRACTIONAL_RATE && speed_ops) {
    audio->speed = speed_ops->create();
    if (!audio->speed) {
      audio_output_destroy(audio);
      return NULL;
    }
  }
  audio->stop_cycle = 1;
  audio->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
  audio->control = CreateEventW(NULL, FALSE, FALSE, NULL);
  audio->room = CreateEventW(NULL, FALSE, FALSE, NULL);
  audio->video = CreateEventW(NULL, TRUE, FALSE, NULL);
  audio->timing = CreateEventW(NULL, TRUE, FALSE, NULL);
  audio->repeat = CreateEventW(NULL, FALSE, FALSE, NULL);
  if (audio->path && audio->decode && audio->stop && audio->control &&
      audio->room && audio->video && audio->timing && audio->repeat) {
    audio->producer = (HANDLE)_beginthreadex(NULL, 0, decode_audio, audio, 0, NULL);
#ifdef WUFFS_VIEWER_MP4_AUDIO
    if (audio->producer && queue_forward(audio)) return audio;
#endif
    if (audio->producer)
      audio->renderer = (HANDLE)_beginthreadex(NULL, 0, render_audio, audio, 0, NULL);
    if (audio->renderer) return audio;
  }
  audio_output_destroy(audio);
  return NULL;
}

struct audio_output* audio_output_start_at(const wchar_t* path, audio_decode_pcm decode,
                                          int64_t min_pts_ns) {
  return audio_output_start_at_rate(path, decode, min_pts_ns, SAMPLE_RATE);
}

struct audio_output* audio_output_start(const wchar_t* path, audio_decode_pcm decode) {
  return audio_output_start_at(path, decode, INT64_MIN);
}

unsigned audio_output_stream_rate(struct audio_output* audio) {
  return (unsigned)load(&audio->stream_rate);
}

void audio_output_video_start(struct audio_output* audio, int64_t timestamp_ns) {
  MS_TRACE(AUDIO_VIDEO_START, audio->trace_id, timestamp_ns, 0, 0);
  audio->video_pts = timestamp_ns;
  InterlockedExchange(&audio->video_known, 1);
  SetEvent(audio->video);
}

void audio_output_video_done(struct audio_output* audio) {
  MS_TRACE(AUDIO_VIDEO_DONE, audio->trace_id, 0, 0, 0);
  SetEvent(audio->video);
  SetEvent(audio->timing);
}

void audio_output_video_timing(struct audio_output* audio, int64_t first_pts_ns, int64_t end_pts_ns) {
  if (WaitForSingleObject(audio->timing, 0) == WAIT_OBJECT_0) return;
  MS_TRACE(AUDIO_VIDEO_TIMING, audio->trace_id, first_pts_ns, end_pts_ns, 0);
  if (end_pts_ns > first_pts_ns) {
    audio->first_video_pts = first_pts_ns;
    audio->end_video_pts = end_pts_ns;
    audio->have_video_extent = true;
  }
  SetEvent(audio->timing);
}

uint64_t audio_output_loop_frames(struct audio_output* audio) {
  AcquireSRWLockShared(&audio->schedule);
  uint64_t frames = audio->period;
  ReleaseSRWLockShared(&audio->schedule);
  return frames;
}

uint64_t audio_output_stop_cycle(struct audio_output* audio) {
  AcquireSRWLockShared(&audio->schedule);
  uint64_t last = audio->stop_cycle;
  ReleaseSRWLockShared(&audio->schedule);
  return last;
}

void audio_output_set_loop(struct audio_output* audio, bool enabled) {
  AcquireSRWLockExclusive(&audio->schedule);
  if (enabled) {
    audio->stop_cycle = 0;
  } else if (!audio->stop_cycle) {
    audio->stop_cycle = 1;
    if (audio->period && audio->committed > audio->first_boundary) {
      audio->stop_cycle += 1 + (audio->committed - audio->first_boundary - 1) / audio->period;
    }
  }
  ReleaseSRWLockExclusive(&audio->schedule);
  SetEvent(audio->repeat);
  SetEvent(audio->control);
}

void audio_output_pause(struct audio_output* audio, bool paused) {
  MS_TRACE(AUDIO_PAUSE, audio->trace_id, paused, 0, 0);
  if (!paused && load(&audio->paused))
    InterlockedExchange64(&audio->resume_floor, (LONG64)load64(&audio->played));
  InterlockedExchange(&audio->paused, paused);
  SetEvent(audio->control);
}

bool audio_output_no_track(struct audio_output* audio) {
  return load(&audio->source_done) == SOURCE_NO_TRACK;
}

bool audio_output_primed(struct audio_output* audio) {
  if (!active(audio) || InterlockedCompareExchangePointer(&audio->failure, NULL, NULL)) return false;
  uint32_t capacity = (uint32_t)load(&audio->buffer_frames);
  if (!capacity) return false;
  uint32_t prefill = capacity < RING_FRAMES ? capacity : RING_FRAMES;
  uint32_t available = (uint32_t)load(&audio->write_pos) - (uint32_t)load(&audio->read_pos);
  return available >= prefill || (load(&audio->source_done) && available);
}

struct audio_clock audio_output_clock(struct audio_output* audio) {
  struct audio_clock current = {.state = AUDIO_WAITING};
  LONG sequence = load(&audio->clock_seq);
  uint64_t played = load64(&audio->played);
  uint64_t qpc = load64(&audio->clock_qpc);
  uint64_t submitted = load64(&audio->submitted);
  current.state = (enum audio_state)load(&audio->state);
  if ((sequence & 1) || sequence != load(&audio->clock_seq)) {
    current = audio->last_clock;
    // The last coherent read can belong to a paused or previous client.
    uint64_t floor = load64(&audio->resume_floor);
    if (current.state == AUDIO_CLOCK && !load(&audio->paused) &&
        (floor || !load(&audio->start_grid)) &&
        (!current.sample_qpc_100ns || current.sample_media_ns <= frames_at(audio->origin_pts, floor))) {
      current.sample_qpc_100ns = 0;
      if (!floor) current = (struct audio_clock){.state = AUDIO_WAITING};
    }
    goto check_status;
  }
  // A shared endpoint can report the same position for a whole period
  // after Start. A new stream waits for real movement unless its silent
  // prefix scheduled the first sample. Resume can use the paused media
  // position for display lookahead, but cannot extrapolate it yet.
  if (current.state == AUDIO_CLOCK && !load(&audio->paused) &&
      played <= load64(&audio->resume_floor)) {
    if (played) qpc = 0;
    else if (!load(&audio->start_grid)) current.state = AUDIO_WAITING;
  }
  if (current.state == AUDIO_CLOCK || current.state == AUDIO_DRAINED) {
    if (qpc && current.state == AUDIO_CLOCK && !load(&audio->paused)) {
      current.sample_qpc_100ns = qpc;
      current.sample_media_ns = frames_at(audio->origin_pts, played);
    }
    // A pause during the silent prefix can restart the endpoint
    // before its first source sample. The future origin still applies.
    bool aligned_start = !played && current.state == AUDIO_CLOCK && load(&audio->start_grid);
    if (aligned_start && !qpc && !load(&audio->paused)) {
      current = (struct audio_clock){.state = AUDIO_WAITING};
      goto check_status;
    }
    if (qpc && (played || aligned_start) && !load(&audio->paused)) {
      LARGE_INTEGER ticks, rate;
      QueryPerformanceCounter(&ticks);
      QueryPerformanceFrequency(&rate);
      uint64_t now = (uint64_t)((double)ticks.QuadPart * 10000000 / (double)rate.QuadPart);
      if (!played && now < qpc) {
        // The source hasn't started. Keep its scheduled first sample
        // available to displays which must enqueue ahead of that instant.
        // Hold the diagnostic playhead there, too. Falling back to wall
        // time here would include the device-only prefix in media time.
        current.held_timestamp = true;
        current.timestamp_ns = audio->have_clock_floor && audio->clock_floor > current.sample_media_ns ?
                               audio->clock_floor : current.sample_media_ns;
        current.state = AUDIO_WAITING;
        goto check_status;
      }
      if (now > qpc && now - qpc < 200000) {
        played += (now - qpc) * audio_output_stream_rate(audio) / 10000000;
      }
      if (played > submitted) played = submitted;
    }
    current.have_timestamp = true;
    current.timestamp_ns = frames_at(audio->origin_pts, played);
    // The old clock may have extrapolated past its last confirmed sample.
    // Resume PCM there, but do not wind the displayed timeline back when
    // AUDIO_WAITING ends. Leave raw sample timestamps intact for diagnostics.
    if (audio->have_clock_floor && current.timestamp_ns < audio->clock_floor)
      current.timestamp_ns = audio->clock_floor;
    audio->clock_floor = current.timestamp_ns;
    audio->have_clock_floor = true;
  } else if (current.state == AUDIO_WAITING && audio->have_clock_floor) {
    // The endpoint can disappear after a picture is selected but before it
    // is painted. Keep the display position at the last confirmed sample
    // (or a projection already used), without publishing a fresh QPC pair.
    int64_t confirmed = frames_at(audio->origin_pts, played);
    if (confirmed > audio->clock_floor) audio->clock_floor = confirmed;
    current.timestamp_ns = audio->clock_floor;
    current.held_timestamp = true;
  }
check_status:
  if (!active(audio) || (current.state == AUDIO_WAITING && load(&audio->source_done) &&
                         !load(&audio->write_pos))) {
    current.state = AUDIO_SILENT;
    current.held_timestamp = false;
    current.message = InterlockedCompareExchangePointer(&audio->failure, NULL, NULL);
  }
  audio->last_clock = current;
  return current;
}

void audio_output_stop(struct audio_output* audio) {
  MS_TRACE(AUDIO_CANCEL, audio->trace_id, 0, 0, 0);
  InterlockedExchange(&audio->stopped, 1);
  if (audio->stop) SetEvent(audio->stop);
}

bool audio_output_metrics(struct audio_output* audio, struct audio_metrics* metrics) {
  unsigned capacity = (unsigned)load(&audio->buffer_frames);
  if (!capacity) return false;
  uint64_t played = load64(&audio->played);
  AcquireSRWLockShared(&audio->schedule);
  uint64_t cycles = !audio->period || played < audio->first_boundary ? 0 :
                    1 + (played - audio->first_boundary) / audio->period;
  ReleaseSRWLockShared(&audio->schedule);
  *metrics = (struct audio_metrics){capacity, (unsigned)load(&audio->min_period_frames),
      load64(&audio->stream_latency_100ns),
      (unsigned)load(&audio->underruns), (unsigned)load(&audio->device_starts), cycles};
  return true;
}

void audio_output_destroy(struct audio_output* audio) {
  audio_output_stop(audio);
  if (audio->producer) {
    MS_TRACE(AUDIO_JOIN_PRODUCER, audio->trace_id, 0, 0, 0);
    WaitForSingleObject(audio->producer, INFINITE);
    CloseHandle(audio->producer);
  }
#ifdef WUFFS_VIEWER_WAVE
  wave_feed_drop(audio->wave_feed);
#endif
  if (audio->renderer) {
    MS_TRACE(AUDIO_JOIN_RENDERER, audio->trace_id, 0, 0, 0);
    WaitForSingleObject(audio->renderer, INFINITE);
    CloseHandle(audio->renderer);
  }
  if (audio->stop) CloseHandle(audio->stop);
  if (audio->control) CloseHandle(audio->control);
  if (audio->room) CloseHandle(audio->room);
  if (audio->video) CloseHandle(audio->video);
  if (audio->timing) CloseHandle(audio->timing);
  if (audio->repeat) CloseHandle(audio->repeat);
  if (audio->speed) speed_ops->destroy(audio->speed);
  free(audio->pcm_gain);
  release_audio_program(audio);
  free(audio->path);
  MS_TRACE(AUDIO_DESTROY, audio->trace_id, 0, 0, 0);
  free(audio);
}

static DWORD WINAPI finish_audio(void* context) {
  audio_output_destroy(context);
  return 0;
}

void audio_output_release(struct audio_output* audio) {
  audio_output_stop(audio);
  if (!QueueUserWorkItem(finish_audio, audio, WT_EXECUTELONGFUNCTION)) {
    MS_TRACE(AUDIO_SYNC_RELEASE, audio->trace_id, 0, 0, 0);
    audio_output_destroy(audio);
  }
}

#include "audio-preview.inc"

void audio_output_set_volume(struct audio_output* audio, struct audio_preview* preview,
                             unsigned percent) {
  LONG attenuation = percent > 100 ? 0 : (LONG)(100 - percent);
  if (audio) InterlockedExchange(&audio->attenuation, attenuation);
  if (preview) InterlockedExchange(&preview->output.attenuation, attenuation);
}

static void follow_default(struct audio_route* route, struct audio_output* out) {
  if (!out) return;
  LONG poll = load(&route->poll);
  if (out->observed_poll == poll) return;
  LONG previous = out->observed_poll;
  out->observed_poll = poll;
  // A new stream just queried the default. Do not compare it with a
  // snapshot that may predate its creation.
  if (!previous) return;
  AcquireSRWLockShared(&route->lock);
  AcquireSRWLockShared(&out->endpoint_lock);
  if (audio_route_state(route) == AUDIO_ROUTE_OPEN && route->identity && out->endpoint_id &&
      wcscmp(route->identity, out->endpoint_id) &&
      !InterlockedExchange(&out->switch_endpoint, 1)) SetEvent(out->control);
  ReleaseSRWLockShared(&out->endpoint_lock);
  ReleaseSRWLockShared(&route->lock);
}

void audio_route_follow(struct audio_route* route, struct audio_output* audio, struct audio_preview* preview) {
  if (!route) return;
  follow_default(route, audio);
  if (preview) follow_default(route, &preview->output);
}
