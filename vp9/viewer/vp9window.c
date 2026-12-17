#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <process.h>
#include <shellapi.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windowsx.h>

#include "vp9desktop.h"
#include "vp9diagnostics.h"
#include "file-picker.h"
#include "vp9display.h"
#include "vp9render.h"
#include "vp9seek.h"
#include "vp9timeline.h"
#include "vp9window.h"
#include "hdr-video.h"
#include "video-queue.h"
#include "avsync.h"
#include "video-skip-rule.h"
#ifdef WUFFS_VIEWER_AV1
#include "chapter-play.h"
#include "media-prefix.h"
#include "../../ebml/matroska_chapters.h"
#endif

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
#include "audio-output.h"
#include "audio-speed.h"
#endif
#ifdef WUFFS_VIEWER_MP4_AUDIO
#include "mp4-audio.h"
#endif
#ifdef WUFFS_VIEWER_MKV_AUDIO
#include "mkv-audio.h"
#endif
#ifdef WUFFS_VIEWER_FLAC_AUDIO
#include "flac-audio.h"
#endif
#ifdef WUFFS_VIEWER_MP3_AUDIO
#include "mp3-audio.h"
#endif
#ifdef WUFFS_VIEWER_OGG_AUDIO
#include "ogg-audio.h"
#endif
#ifdef WUFFS_VIEWER_AAC_AUDIO
#include "aac-audio.h"
#endif
#ifdef WUFFS_VIEWER_SUBTITLES
#include "subtitle-index.h"
#include "subtitle-render.h"
#include "../../subtitle/subtitle_track.h"
#endif

enum {
  DEFAULT_QUEUE_SIZE = 6,
  QUEUE_SIZE = VIDEO_MAX_QUEUE_SLOTS,
  HISTORY_SIZE = 8,
  HISTORY_BYTES = 64 * 1024 * 1024,
  MAX_MEDIA_PATH = 32768,
  TICK_INTERVAL_MS = 4,
  RECENT_PRESENTS = 8,
  MAX_QUEUED_PRESENTS = 3,
  FULLSCREEN_CURSOR_IDLE_MS = 2000,
  SOURCE_AUDIO_RATE = 48000,
  MATCHED_AUDIO_RATE = 48048,
  PLAYBACK_TICK = WM_APP + 1,
  QUERY_STALL_COUNTERS = WM_APP + 3,
  ACTIVATE_FROM_CAPTION = WM_APP + 4,
  OPEN_DIAGNOSTICS = 0x1E00,
  GO_TO_POSITION = 0x1E10,
  MATCH_REFRESH = 0x1E20,
  MOONSHOT_ICON_ID = 101,
  VIDEO_CLICK_TIMER = 1,
};

static const GUID session_display_status =
    {0x2b84c20e, 0xad23, 0x4ddf, {0x93, 0xdb, 0x05, 0xff, 0xbd, 0x7e, 0xfc, 0xa5}};

// MOONSHOT_PRESENT_LOG=path: QPC times of the presentation loop (tick wakes,
// advance, paint, Present call and return, frame statistics reports), kept
// in memory and written at exit. A diagnostic: it does no I/O while playing.
struct present_event {
  int64_t qpc;
  int64_t v[6];
  char kind;
};
enum { PRESENT_LOG_EVENTS = 1 << 17 };

// Before the index exists, a seek by time (video_seek_time) numbers the
// picture shown at play->anchor_ns PROVISIONAL_BASE and those after it on
// from there. Such numbers are relative to the anchor: absolute_frame maps
// them once the index exists. They never reach the index.
#define PROVISIONAL_BASE (UINT64_C(1) << 48)

unsigned vp9_test_index_delay_ms;
static struct present_event* present_log;
static volatile LONG present_log_count;

static void present_note(char kind, int64_t a, int64_t b, int64_t c, int64_t d, int64_t e,
                         int64_t f) {
  if (!present_log) return;
  LONG index = InterlockedIncrement(&present_log_count) - 1;
  if (index >= PRESENT_LOG_EVENTS) return;
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  struct present_event* event = &present_log[index];
  event->qpc = now.QuadPart;
  event->kind = kind;
  event->v[0] = a, event->v[1] = b, event->v[2] = c, event->v[3] = d, event->v[4] = e,
  event->v[5] = f;
}

struct control_chapter {
  uint64_t uid;
  uint64_t time_ns;
  wchar_t name[96];
  bool visible;
};

struct playback {
  wchar_t control_status[128];
  unsigned volume;
  bool muted;
  bool controls_hover;
  bool controls_seek;
  bool controls_volume;
  bool video_click_pressed;
  bool video_click_pending;
  POINT video_click_origin;
  int controls_x;
  int controls_y;
  unsigned control_chapter_count;
  struct control_chapter control_chapters[96];
  wchar_t path[MAX_MEDIA_PATH];  // Updated with mutex held.
  HWND window;
  HANDLE stop;
  HANDLE decoder;
  HANDLE counter;
  HANDLE ticker;
  struct vp9_renderer* renderer;
  HPOWERNOTIFY display_power_notification;
  HFONT font;
  HFONT status_font;
  unsigned font_dpi;
  CRITICAL_SECTION mutex;
  CONDITION_VARIABLE changed;
  volatile LONG decoder_generation;
  volatile LONG canceled_decoder_generation;
  volatile LONG media_generation;
  volatile LONG tick_queued;
  // The client size, width << 32 | height, for decode-thread conversions of
  // native pictures to the viewport (struct bitmap view_*).
  volatile LONG64 view_client;
  volatile LONG view_hdr10;  // Window thread hint for queued PQ/HLG views.
  unsigned threads;
  unsigned ahead;
  bool uncapped;

  // Decoder state shared with the window thread under the mutex.
  uint64_t decode_from;
  uint64_t total;
  uint64_t completed_cycles;
  bool count_known;
  bool decode_reverse;
  bool decode_reverse_loops;
  bool decode_prime_reverse;
  struct vp9_video_timing video_timing;
  struct video_index* index;
  struct video_seek_table* seek_table;  // Seeks by time before the index.
  int64_t seek_first_pts;
  int64_t seek_end_pts;  // INT64_MIN: unknown.
  int64_t anchor_ns;     // The time of picture PROVISIONAL_BASE.
  // Snapshot each provisional plan with its first queued picture. Keep
  // the newest 64 for diagnostics, including the active pass. Rechecking
  // is by decoder generation, even for two seeks to the same timestamp.
  struct {
    LONG generation;
    int64_t anchor_ns;
    struct viewer_seek_info info;
  } seek_log[64];
  unsigned seek_log_count, seek_log_next;
  bool reseek_index;  // Cleared by every decoder reset.
  unsigned fractional_cadence;
  bool scan_done;
  // Speculative playback is safe only after the chapter probe. An ordered
  // edition remains blocked until its complete presentation index exists.
  enum vp9_chapter_mode ordered_chapters;  // Set once, before starting the workers.
  const char* chapter_warning;
  bool chapter_pending;
  const char* chapter_error;
  bool audio_extent_done;
  bool have_audio_extent;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  struct audio_choices choices;  // Survey published once per file under the mutex.
  bool choices_known;
  uint64_t track_id;  // Window thread writes under the mutex. Zero means automatic.
  volatile LONG track_generation;
  wchar_t audio_notice[144];
#endif
#ifdef WUFFS_VIEWER_FLAC_AUDIO
  bool flac_container;
#endif
#ifdef WUFFS_VIEWER_MP3_AUDIO
  bool mp3_container;
#endif
#ifdef WUFFS_VIEWER_OGG_AUDIO
  bool ogg_container;
#endif
#ifdef WUFFS_VIEWER_AAC_AUDIO
  bool adts_container;
#endif
  int64_t audio_first_ns;
  int64_t audio_last_ns;
  bool finished;
  bool no_video;
  const char* error;
  const char* video_warning;
  bool missing_video;
  unsigned first;
  unsigned ready;
  unsigned slots;
  unsigned prime_count;
  bool producer_waiting;
  struct bitmap queue[QUEUE_SIZE];

  // Window thread only.
  struct bitmap visible;
  struct bitmap bgra;  // Window thread only. AV1 queued frames remain packed.
  struct bitmap history[HISTORY_SIZE];
  size_t cached_bytes;
  unsigned cached;
  bool paused;
  bool looping;
  uint64_t stop_cycle;  // Exclusive cycle number when looping is disabled.
  bool info;
  bool ended;
  bool sizing;
  bool painting_tick;
  bool display_power_off;
  bool fullscreen;
  bool fullscreen_cursor_hidden;
  ULONGLONG fullscreen_cursor_activity;
  POINT fullscreen_cursor_position;
  LONG_PTR windowed_style;
  WINDOWPLACEMENT windowed_placement;
  bool caption_pressed;
  POINT caption_origin;
  LPARAM caption_down;
  bool fit_next;
  bool pending_step;
  bool new_anchor;  // The old provisional number belongs to another seek.
  bool audition_step;
  bool resume_after_step;
  bool stepped;
  bool reposition;
  bool resume_wait;
  WPARAM step_key;
  int step_direction;
  bool step_repeating;
  bool held_playback;
  bool held_started;
  bool held_clock_set;
  unsigned held_rate;
  int64_t held_first_ns;
  int64_t held_last_ns;
  int64_t held_cursor_ns;
  HMONITOR display;
  struct vp9_display_rate display_rate;
  uint64_t last_display_slot;
  bool display_slot_used;
  struct vp9_refresh_slot last_dxgi_slot;
  bool dxgi_refresh_used;
  bool paint_waiting;
  bool show_on_first_media;
  bool first_picture_pending;
  double first_picture_submitted_at;
  int64_t display_sync_qpc;
  uint32_t display_sync_refresh;
  uint32_t feedback_chain;
  bool replacement_pending;
  struct {
    uint32_t present_id;
    uint32_t swap_chain;
    uint32_t next_refresh;
  } display_submissions[RECENT_PRESENTS];
  uint32_t display_queue_delay;  // Observed total lead over the next vblank.
  uint32_t observed_queue_delay;
  uint32_t submitted_present;
  uint32_t submitted_chain;
  uint32_t displayed_present;
  uint32_t displayed_refresh;
  uint32_t fresh_queue;  // Queue depth at the latest reported refresh.
  bool sparse_reports;   // Latest pair of reports skipped more than a full queue.
  uint32_t raw_sync_refresh;  // Diagnostics: the last frame statistics seen.
  uint32_t submit_id[RECENT_PRESENTS];  // Present IDs and the QPC when Present
  int64_t submit_qpc[RECENT_PRESENTS];  // returned, to count the queue at a report.
  unsigned matching_delay_samples;
  uint32_t last_observed_present;
  uint32_t last_observed_refresh;
  uint32_t last_predicted_refresh;
  bool resync_after_clock_change;
  uint64_t dxgi_presents;
  uint64_t display_feedback;
  bool display_recheck;
  bool match_refresh;
  bool wait_for_rate;
  bool initial_audio_pending;  // Window thread only.
  unsigned stream_rate;
  unsigned target_stream_rate;
  bool clock_started;
  bool painted_count;
  const char* painted_error;
  const char* visible_warning;
  uint64_t step_index;
  int64_t start_pts;
  double start_time;
  double pause_time;
  double counter_frequency;
  double end_wait;
  double last_update;
  double fps;
  double frame_ms;
  bool diagnose;
  HWND diagnostics;
  struct vp9_trace trace;
  struct {
    uint64_t ticks;
    uint64_t paints;
    uint64_t distinct_paints;
    uint64_t last_painted_index;
    uint64_t last_painted_cycle;
    uint64_t sizing_ticks;
    uint64_t resize_messages;
    double previous_tick;
    double longest_tick_gap;
    double longest_paint;
    double previous_sizing_tick;
    double longest_sizing_gap;
  } timing;
  const wchar_t* filename;  // Points into path while media is open.
  wchar_t title[384];
  const wchar_t* notice;
  double notice_until;
#ifdef WUFFS_VIEWER_SUBTITLES
  // The index's tracks are read on this (the window) thread under its lock.
  struct sub_sources sub_sources;
  struct sub_index* subs;  // borrowed active source
  const struct sub_track* sub_explicit;
  bool sub_prefetched;
  struct sub_renderer* sub_renderer;
  int sub_choice;  // SUB_CHOICE_AUTO, SUB_CHOICE_OFF or a track index
  uint32_t sub_fonts_loaded;
  wchar_t sub_notice[224];
#endif

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  struct audio_route* route;
  enum audio_route_state routed_audio;
  struct audio_output* audio;
  struct audio_preview* preview;
  unsigned preview_rate;
  const char* audio_note;
  bool heard_audio;
  bool audio_only;
  bool audio_origin;
  bool audio_done;
  bool audio_handoff;
  bool audio_seek;
  uint64_t audio_loop_frames;
  // A route that opens while video plays does not restart the decoder. Audio
  // is prepared paused at a presentation time ahead of the wall clock and
  // starts when the clock gets there (route_handoff_step), so video never
  // waits for it. audio_offset_ns maps the new audio clock, which starts
  // in its own cycle zero, onto the loop cycle playing at the time.
  bool route_handoff_wanted;
  bool route_handoff;
  bool route_handoff_started;
  int64_t route_handoff_ns;
  double route_handoff_lead;
  int64_t audio_offset_ns;
  uint64_t audio_offset_cycles;
  int64_t audio_resume_pts;
  bool audio_osd_have_position;
  int64_t audio_osd_pts;
  uint64_t audio_osd_elapsed;
  uint64_t audio_osd_duration;
  const wchar_t* audio_osd_state;
#endif
  struct avsync_log avsync;
  struct video_catchup catchup;  // Window thread.
  struct refresh_lock refresh_lock;  // Window thread.
  // Test hook MOONSHOT_TEST_SPARSE_FEEDBACK: use DXGI frame statistics only
  // once per this many refreshes, as some outputs report them.
  unsigned test_sparse_feedback;
  uint32_t test_sparse_block;
  bool test_sparse_seen;
  struct decode_costs decode_costs;  // Under the mutex.
  // The presentation clock as the window thread last saw it, for skipping
  // pictures that would be late (video-catchup.inc). Under the mutex.
  bool skip_clock_valid;
  double skip_clock_at, skip_clock_speed;
  int64_t skip_clock_media_ns;
  uint64_t skipped_pictures;  // Decoded but neither converted nor shown.
  uint64_t decoder_position;  // Last forward picture handled in cycle 0.
  bool have_decoder_position;
  uint64_t decoded_frames;  // Pictures published by the decoder, under the mutex.
};

struct decode_job {
  struct playback* play;
  LONG generation;
  uint64_t first_index;
  uint64_t count;
  uint64_t cycle;
  bool reverse;
  bool have_reverse_index;
  uint64_t last_reverse_index;
  int64_t last_exit;  // QPC when the previous published picture returned to the decoder.
  bool restart_pending;
  bool publish_plan;
  int64_t anchor_ns;
  struct viewer_seek_info plan;  // Private to this decoder until the first picture.
  double convert_recent[16];  // The latest conversion costs, for their minimum.
  unsigned convert_count;
  double decode_recent[VIDEO_SKIP_WINDOW];  // The latest decode costs, for their mean.
  unsigned decode_count;
};

struct count_job {
  struct playback* play;
  LONG generation;
};

static bool running(struct playback* play) {
  return WaitForSingleObject(play->stop, 0) == WAIT_TIMEOUT;
}

static bool decode_current(void* context) {
  struct decode_job* job = context;
  return running(job->play) && InterlockedCompareExchange(
      &job->play->decoder_generation, 0, 0) == job->generation &&
      InterlockedCompareExchange(&job->play->canceled_decoder_generation, 0, 0) != job->generation;
}

static bool count_current(void* context) {
  struct count_job* job = context;
  return running(job->play) && InterlockedCompareExchange(
      &job->play->media_generation, 0, 0) == job->generation;
}

#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_MKV_AUDIO)
static void publish_control_chapters(struct count_job* job, const struct matroska_chapter_data* data,
                                     const struct matroska_program* program) {
  struct playback* play = job->play;
  struct matroska_chapter_mark marks[96];
  struct control_chapter chapters[96] = {0};
  size_t count = matroska_chapter_marks(data, program ? program->edition_uid : 0,
                                       marks, sizeof marks / sizeof *marks);
  for (size_t i = 0; i < count; ++i) {
    chapters[i].uid = marks[i].uid;
    chapters[i].time_ns = marks[i].time_ns;
    chapters[i].visible = marks[i].visible;
    if (marks[i].name_length && marks[i].name_length <= 384) {
      int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)marks[i].name,
                                  (int)marks[i].name_length, chapters[i].name, 95);
      if (!n) chapters[i].name[0] = 0;
      for (int j = 0; j < n; ++j) {
        if (chapters[i].name[j] < 32) chapters[i].name[j] = L' ';
      }
    }
  }
  EnterCriticalSection(&play->mutex);
  if (count_current(job)) {
    memcpy(play->control_chapters, chapters, count * sizeof *chapters);
    play->control_chapter_count = (unsigned)count;
  }
  LeaveCriticalSection(&play->mutex);
}
#endif


#include "video-skip.inc"

static RECT aspect_fit(int width, int height, uint32_t rw, uint32_t rh);

// The box paint() fits this picture into, from the last published client size.
static void view_box(struct playback* play, const struct vp9_play_frame* frame, int* tw, int* th) {
  LONG64 client = InterlockedCompareExchange64(&play->view_client, 0, 0);
  int cw = (int)(client >> 32), ch = (int)(client & 0xFFFFFFFF);
  *tw = *th = 0;
  if (cw <= 0 || ch <= 0) return;
  RECT box = aspect_fit(cw, ch, frame->render_width ? frame->render_width : frame->width,
                        frame->render_height ? frame->render_height : frame->height);
  *tw = box.right - box.left;
  *th = box.bottom - box.top;
}

static void publish_client_size(struct playback* play, int width, int height) {
  LONG64 client = width > 0 && height > 0 ? ((LONG64)width << 32) | (LONG64)height : 0;
  InterlockedExchange64(&play->view_client, client);
}

static bool enqueue_frame(void* context, const struct vp9_play_frame* frame) {
  struct decode_job* job = context;
  struct playback* play = job->play;
  if (!decode_current(job)) {
    return false;
  }
  LARGE_INTEGER entered;
  QueryPerformanceCounter(&entered);
  uint64_t index = frame->index;
  if (job->reverse) {
    if (job->have_reverse_index && index >= job->last_reverse_index) {
      if (job->cycle == UINT64_MAX - 1) return false;
      ++job->cycle;
    }
    job->last_reverse_index = index;
    job->have_reverse_index = true;
  }
  if (index >= job->count && index < UINT64_MAX) job->count = index + 1;
  if (!job->reverse && index < job->first_index) {
    return true;
  }
  if (frame->skipped) {
    // An H.264 non-reference picture whose decode was skipped.
    EnterCriticalSection(&play->mutex);
    ++play->skipped_pictures;
    ++play->decoded_frames;
    if (!job->reverse && !job->cycle) {
      play->decoder_position = index;
      play->have_decoder_position = true;
    }
    LeaveCriticalSection(&play->mutex);
    return true;
  }
  EnterCriticalSection(&play->mutex);
  unsigned limit = play->ahead ? play->ahead : DEFAULT_QUEUE_SIZE;
  size_t cells = frame->depth ? (frame->bytes + 3) / 4 : (size_t)frame->width * frame->height;
  int view_w = 0, view_h = 0;
#ifdef VIEWER_HAS_AV1
  if (frame->depth) {
    // The viewport conversion shares the slot's allocation and its budget.
    view_box(play, frame, &view_w, &view_h);
    uint32_t vw = 0, vh = 0;
    if (view_w > 0 && view_h > 0) av1_view_size(frame, view_w, view_h, &vw, &vh);
    cells += (size_t)vw * vh;
  }
#endif
  if (!frame->depth) limit = vp9_play_bgra_queue_limit(cells, limit);
#ifdef VIEWER_HAS_AV1
  else limit = av1_queue_limit(cells * 4, play->ahead);
#endif
  if (!play->slots && decode_current(job)) {
    // Configure the ring once per decoder generation. Only this producer
    // releases old unpublished slots, after the previous writer has stopped.
    play->slots = limit;
    play->prime_count = play->ahead ? limit : (frame->depth ? min(limit, 4u) : 1);
    for (unsigned i = 0; i < QUEUE_SIZE; ++i) {
      if (i >= limit || play->queue[i].capacity > cells) {
        free(play->queue[i].pixels);
        play->queue[i] = (struct bitmap){0};
      }
    }
  }
  if (limit > play->slots) limit = play->slots;
  while (play->ready >= limit && decode_current(job)) {
    play->producer_waiting = true;
    SleepConditionVariableCS(&play->changed, &play->mutex, INFINITE);
  }
  play->producer_waiting = false;
  // A media change can reset slots to zero during the wait.
  if (!decode_current(job)) {
    LeaveCriticalSection(&play->mutex);
    return false;
  }
  // This picture's decode time joins the gate's samples after its own
  // decision, as in skip_model.py. The first after a restart includes opening.
  bool sample = job->last_exit && !job->restart_pending;
  double sample_seconds = (double)(entered.QuadPart - job->last_exit) / play->counter_frequency;
  bool skipped = !job->reverse && !job->cycle &&
                 skip_late_picture_locked(play, job, index, entered.QuadPart);
  if (sample) job->decode_recent[job->decode_count++ % VIDEO_SKIP_WINDOW] = sample_seconds;
  if (!job->reverse && !job->cycle) {
    play->decoder_position = index;
    play->have_decoder_position = true;
    if (skipped) {
      LeaveCriticalSection(&play->mutex);
      LARGE_INTEGER left;
      QueryPerformanceCounter(&left);
      job->last_exit = left.QuadPart;
      return true;
    }
  }
  if (limit < play->slots) {
    // The wait above drained older pictures until they fit the smaller ring.
    video_shrink_queue(play->queue, play->slots, play->first, play->ready);
    play->first = 0;
    play->slots = limit;
    play->prime_count = min(play->prime_count, limit);
  }
  unsigned slots = play->slots;
  struct bitmap* bitmap = &play->queue[(play->first + play->ready) % slots];
  LeaveCriticalSection(&play->mutex);
  if (!decode_current(job)) {
    return false;
  }
  // Only this producer writes an unpublished slot. A restart can clear the
  // queue while conversion runs, but cannot publish that slot.
  if (frame->depth || cells > VP9_PLAY_LEGACY_PIXEL_LIMIT) video_trim_slot(bitmap, cells, slots);
  bool converted;
  LARGE_INTEGER convert_begin, convert_end;
  QueryPerformanceCounter(&convert_begin);
#ifdef VIEWER_HAS_AV1
  if (frame->depth) converted = av1_store_output(bitmap, frame, view_w, view_h,
      InterlockedCompareExchange(&play->view_hdr10, 0, 0) != 0);
  else
#endif
    converted = vp9_bitmap_convert(bitmap, frame);
  QueryPerformanceCounter(&convert_end);
  double convert_seconds = (double)(convert_end.QuadPart - convert_begin.QuadPart) / play->counter_frequency;
  job->convert_recent[job->convert_count++ % 16] = convert_seconds;
  EnterCriticalSection(&play->mutex);
  bool publish = decode_current(job) && converted;
  if (publish && job->last_exit && !job->reverse) {
    struct decode_costs* costs = &play->decode_costs;
    if (costs->count == DECODE_COSTS) {
      costs->first = (costs->first + 1) % DECODE_COSTS;
      --costs->count;
    }
    costs->entries[(costs->first + costs->count++) % DECODE_COSTS] = (struct decode_cost){
        index, (double)(entered.QuadPart - job->last_exit) / play->counter_frequency,
        convert_seconds, job->restart_pending};
    job->restart_pending = false;
  }
  if (publish) {
    if (frame->missing) play->missing_video = true;
    if (job->publish_plan) {
      // The scan either sees this complete plan or sees that the active
      // request hasn't published yet. Never expose a mutable decoder slot.
      job->publish_plan = false;
      if (!play->index) {
        unsigned i = play->seek_log_next;
        play->seek_log[i].generation = job->generation;
        play->seek_log[i].anchor_ns = job->anchor_ns;
        play->seek_log[i].info = job->plan;
        play->seek_log_next = (i + 1) % (sizeof play->seek_log / sizeof play->seek_log[0]);
        if (play->seek_log_count == i) ++play->seek_log_count;
      }
    }
    bitmap->index = index;
    bitmap->cycle = job->cycle;
    bitmap->presentation_ns = frame->timestamp_ns;
    ++play->ready;
    ++play->decoded_frames;
  } else if (decode_current(job)) {
    play->error = "Cannot allocate or convert a decoded picture.";
  }
  LeaveCriticalSection(&play->mutex);
  LARGE_INTEGER left;
  QueryPerformanceCounter(&left);
  job->last_exit = left.QuadPart;
  return publish;
}

static unsigned __stdcall decode_thread(void* context) {
  struct playback* play = context;
  video_reverse_cache reverse_cache = {0};
  LONG cache_generation = 0;
  LONG previous = 0;
  wchar_t path[MAX_MEDIA_PATH];
  for (;;) {
    EnterCriticalSection(&play->mutex);
    while ((play->decoder_generation == previous || play->chapter_pending || play->chapter_error) &&
           running(play)) {
      SleepConditionVariableCS(&play->changed, &play->mutex, INFINITE);
    }
    if (!running(play)) {
      LeaveCriticalSection(&play->mutex);
      video_reverse_cache_clear(&reverse_cache);
      return 0;
    }
    previous = play->decoder_generation;
    LONG media = play->media_generation;
    LARGE_INTEGER started;
    QueryPerformanceCounter(&started);
    // The first picture's cost then includes opening and seeking: a restart.
    struct decode_job job = {.play = play, .generation = previous,
        .first_index = play->decode_from, .reverse = play->decode_reverse,
        .last_exit = started.QuadPart, .restart_pending = true};
    bool reverse_loops = play->decode_reverse_loops;
    bool prime_reverse = play->decode_prime_reverse;
    struct video_index* index = play->index;
    struct vp9_video_timing indexed_timing = {0};
    if (index) {
      video_index_retain(index);
      video_index_timing(index, &indexed_timing);
    }
    bool ordered = false;
#ifdef WUFFS_VIEWER_AV1
    ordered = video_index_program(index) != NULL;
#endif
    bool provisional = job.first_index >= PROVISIONAL_BASE && !job.reverse;
    struct video_seek_table* seek_table = provisional ? play->seek_table : NULL;
    int64_t anchor_ns = play->anchor_ns;
    video_seek_retain(seek_table);
    wmemcpy(path, play->path, wcslen(play->path) + 1);
    LeaveCriticalSection(&play->mutex);

    if (cache_generation != media) {
      video_reverse_cache_clear(&reverse_cache);
      cache_generation = media;
    }
    while (decode_current(&job)) {
      FILE* file;
#ifdef WUFFS_VIEWER_AV1
      struct matroska_roster* roster = video_index_roster(index);
      if (roster) file = matroska_roster_open(roster, 0);
      else
#endif
        file = vp9_open_source(path);
      const char* detail = "Opening the input failed.";
      enum vp9_video_result result = VP9_VIDEO_ERROR;
      if (file) {
#ifdef WUFFS_VIEWER_FLAC_AUDIO
        // A native FLAC file plays audio only.
        if (flac_audio_detect(file)) {
          result = VP9_VIDEO_NO_TRACK;
          detail = "No video track in this FLAC file.";
        } else
#endif
#ifdef WUFFS_VIEWER_MP3_AUDIO
        // A standalone MP3 file plays audio only.
        if (mp3_audio_detect(file)) {
          result = VP9_VIDEO_NO_TRACK;
          detail = "No video track in this MP3 file.";
        } else
#endif
#ifdef WUFFS_VIEWER_OGG_AUDIO
        // An Ogg Vorbis file plays audio only.
        if (ogg_audio_detect(file)) {
          result = VP9_VIDEO_NO_TRACK;
          detail = "No video track in this Ogg file.";
        } else
#endif
#ifdef WUFFS_VIEWER_AAC_AUDIO
        // A raw ADTS AAC file plays audio only.
        if (aac_audio_detect(file)) {
          result = VP9_VIDEO_NO_TRACK;
          detail = "No video track in this AAC file.";
        } else
#endif
        if (provisional) {
          job.publish_plan = true;
          job.anchor_ns = anchor_ns;
          result = video_seek_time(file, play->threads, seek_table, anchor_ns, PROVISIONAL_BASE,
              &job.plan, enqueue_frame, decode_current, &job, &detail);
        } else if (job.reverse) {
          result = video_webm_reverse_cached(file, play->threads, index, job.first_index,
              reverse_loops, &reverse_cache, enqueue_frame, decode_current, &job, &detail);
        } else if (prime_reverse && index && job.first_index < indexed_timing.count) {
          result = video_webm_seek_for_reverse(file, play->threads, index, job.first_index,
              &reverse_cache, enqueue_frame, decode_current, &job, &detail);
        } else if (index && (job.first_index || ordered)) {
          result = job.first_index < indexed_timing.count ?
              video_webm_remember(file, play->threads, index, job.first_index, &reverse_cache,
                  enqueue_frame, decode_current, &job, &detail) : VP9_VIDEO_COMPLETE;
        } else {
          result = video_webm_remember(file, play->threads, NULL, 0, &reverse_cache, enqueue_frame,
              decode_current, &job, &detail);
        }
      }
      if (file) fclose(file);

      EnterCriticalSection(&play->mutex);
      bool repeat = false;
      if (provisional && job.publish_plan) {
        // No picture was published. Let the full index answer the same
        // pending request, including a step or reverse start. Completing
        // this pass would clear pending_step and lose the requested time.
        while (decode_current(&job) && !play->scan_done && !play->index) {
          SleepConditionVariableCS(&play->changed, &play->mutex, 100);
        }
        if (decode_current(&job) && play->index) {
          play->reseek_index = true;
          PostMessageW(play->window, PLAYBACK_TICK, 0, 0);
          LeaveCriticalSection(&play->mutex);
          break;
        }
      }
      if (decode_current(&job)) {
        play->no_video = result == VP9_VIDEO_NO_TRACK || result == VP9_VIDEO_UNSUPPORTED;
        play->video_warning = result == VP9_VIDEO_UNSUPPORTED ? detail : NULL;
        if (result == VP9_VIDEO_COMPLETE && provisional) {
          // The pass ended at the end of the file; its numbers are relative.
          repeat = job.count > PROVISIONAL_BASE && job.cycle < UINT64_MAX - 1;
          play->completed_cycles = job.cycle + 1;
        } else if (result == VP9_VIDEO_COMPLETE) {
          play->total = index ? indexed_timing.count : job.count;
          play->count_known = true;
          repeat = !job.reverse && play->total && job.cycle < UINT64_MAX - 1;
          play->completed_cycles = job.cycle + 1;
        } else if (!play->error
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
                   && !play->no_video
#endif
                   ) {
          play->error = detail;
        }
        play->finished = !repeat;
      }
      LeaveCriticalSection(&play->mutex);
      if (!repeat) break;

      // The FIFO keeps the tail of this pass while the same decoder opens
      // the head of the next. A full queue bounds decode-ahead and memory.
      ++job.cycle;
      job.first_index = 0;
      job.count = 0;
      prime_reverse = false;
      provisional = false;
    }
    video_index_release(index);
    video_seek_release(seek_table);
  }
}

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
struct extent_job {
  struct count_job file;
  LONG generation;
};

static bool extent_current(void* context) {
  struct extent_job* job = context;
  return count_current(&job->file) && InterlockedCompareExchange(
      &job->file.play->track_generation, 0, 0) == job->generation;
}

// A track change cancels only the audio scan. Keep the video index, cached
// seek plans and any in-flight validation tied to the media generation.
static void count_audio(FILE* file, struct count_job job) {
  struct playback* play = job.play;
  EnterCriticalSection(&play->mutex);
  struct extent_job extent = {job, play->track_generation};
  uint64_t id = play->track_id;
  int64_t ordered_end = 0;
  bool ordered_audio = false;
#ifdef WUFFS_VIEWER_AV1
  const struct matroska_program* program = video_index_program(play->index);
  if (program) {
    ordered_end = program->duration_ns;
    ordered_audio = play->choices.count != 0;
  }
#endif
  LeaveCriticalSection(&play->mutex);
  int64_t first = 0, end = 0;
  // Ordered playback has one already validated extent for every mapped
  // track. Rescanning the root could miss an opening or ending in a link.
  bool have = !play->uncapped && extent_current(&extent) &&
      (ordered_end ? ordered_audio : file && !_fseeki64(file, 0, SEEK_SET) &&
       vp9_scan_native_track(file, id, extent_current, &extent, &first, &end));
  EnterCriticalSection(&play->mutex);
  if (extent_current(&extent)) {
    if (have && ordered_end) {
      first = 0;
      end = ordered_end;
    }
    play->audio_extent_done = true;
    play->have_audio_extent = have;
    play->audio_first_ns = first;
    play->audio_last_ns = end;
  }
  LeaveCriticalSection(&play->mutex);
}
#endif

#ifdef WUFFS_VIEWER_AV1
// A stale probe never releases the next file's decoder. On failure keep
// both output paths closed, including later route changes and seek retries.
static void finish_chapter_probe(struct count_job* job, const char* error) {
  struct playback* play = job->play;
  EnterCriticalSection(&play->mutex);
  if (count_current(job)) {
    play->chapter_pending = false;
    if (error && play->ordered_chapters == CHAPTERS_AUTO) {
      // The unedited file remains playable. Discard the whole edition
      // before releasing either worker, then explain the fallback once.
      play->chapter_warning = error;
      error = NULL;
    }
    play->chapter_error = error;
    if (error) {
      play->scan_done = true;
      play->audio_extent_done = true;
      play->finished = true;
      play->error = error;
    }
    WakeAllConditionVariable(&play->changed);
    PostMessageW(play->window, PLAYBACK_TICK, 0, 0);
  }
  LeaveCriticalSection(&play->mutex);
}
#endif

static unsigned __stdcall count_thread(void* context) {
  struct playback* play = context;
  LONG previous = 0;
  wchar_t path[MAX_MEDIA_PATH];
  for (;;) {
    EnterCriticalSection(&play->mutex);
    while (play->media_generation == previous && (!previous || play->audio_extent_done) && running(play)) {
      SleepConditionVariableCS(&play->changed, &play->mutex, INFINITE);
    }
    if (!running(play)) {
      LeaveCriticalSection(&play->mutex);
      return 0;
    }
    bool same_file = previous == play->media_generation;
    previous = play->media_generation;
    struct count_job job = {play, previous};
    bool need_file = true;
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO)
    // An ordered track switch reuses the already validated duration.
    // Avoid a new pathname lookup after publishing the immutable roster.
    need_file = !same_file || !video_index_program(play->index);
#endif
    if (need_file) wmemcpy(path, play->path, wcslen(play->path) + 1);
    LeaveCriticalSection(&play->mutex);

    FILE* file = need_file ? vp9_open_source(path) : NULL;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    if (same_file) {
      count_audio(file, job);
      if (file) fclose(file);
      continue;
    }
#endif
    bool ordered = false;
#if defined(WUFFS_VIEWER_AV1) || defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO)
    struct audio_choices choices = {0};
#endif
#ifdef WUFFS_VIEWER_MKV_AUDIO
    bool surveyed = false;
#endif
#ifdef WUFFS_VIEWER_AV1
    struct matroska_program* program = NULL;
    struct matroska_roster* roster = NULL;
    const char* chapter_error = NULL;
    if (play->ordered_chapters == CHAPTERS_STRICT) {
      chapter_error = video_probe_program(file, path, NULL, count_current, &job, &program, &roster);
    }
#ifdef WUFFS_VIEWER_MKV_AUDIO
    if (file && play->ordered_chapters == CHAPTERS_AUTO) {
      // Reuse the normal track survey. Never hold ordinary opens for an
      // exhaustive walk or a sibling search. A simple edition stays linear.
      bool matroska = viewer_read_ebml_prefix(file);
      if (ferror(file) || _fseeki64(file, 0, SEEK_SET)) {
        chapter_error = "Cannot read the chapter input.";
      } else if (matroska) {
        struct matroska_chapter_data data = {0};
        surveyed = mkv_audio_choices_with_chapters(file, &choices, &data, count_current, &job);
        if (!surveyed) {
          chapter_error = "Cannot survey Matroska chapter metadata.";
          choices = (struct audio_choices){0};
        } else if (data.bytes) {
          chapter_error = video_probe_program(file, path, &data, count_current, &job, &program, &roster);
          if (count_current(&job)) publish_control_chapters(&job, &data, program);
        }
        free(data.bytes);
      }
    }
#endif
    if ((chapter_error && play->ordered_chapters == CHAPTERS_STRICT) || !count_current(&job)) {
      finish_chapter_probe(&job, chapter_error);
      matroska_roster_release(roster);
      free(program);
      if (file) fclose(file);
      continue;
    }
    ordered = program != NULL;
    if (play->ordered_chapters != CHAPTERS_OFF && !ordered) finish_chapter_probe(&job, chapter_error);
#endif
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
#ifdef WUFFS_VIEWER_MP4_AUDIO
    bool aac_container = file && mp4_audio_detect(file);
    if (aac_container) mp4_audio_choices(file, &choices);
#endif
#ifdef WUFFS_VIEWER_MKV_AUDIO
    if (file && !choices.count && !surveyed) {
      // In strict mode a failed root survey is not evidence that the
      // episode has no audio. A linked program must prove every route.
      if (!mkv_audio_choices_with_chapters(file, &choices, NULL, count_current, &job) && ordered) {
        choices.incomplete = true;
      }
    }
#endif
    EnterCriticalSection(&play->mutex);
    if (count_current(&job)) {
      play->choices = choices;
      play->choices_known = true;
      InvalidateRect(play->window, NULL, FALSE);
    }
    LeaveCriticalSection(&play->mutex);
#else
    (void)same_file;
#endif
#ifdef WUFFS_VIEWER_FLAC_AUDIO
    // A native FLAC file has no video to scan for.
    bool flac_container = file && flac_audio_detect(file);
    if (flac_container) {
      EnterCriticalSection(&play->mutex);
      if (count_current(&job)) play->flac_container = true;
      LeaveCriticalSection(&play->mutex);
    }
#endif
#ifdef WUFFS_VIEWER_MP3_AUDIO
    // Nor has a standalone MP3 file.
    bool mp3_container = file && mp3_audio_detect(file);
    if (mp3_container) {
      EnterCriticalSection(&play->mutex);
      if (count_current(&job)) play->mp3_container = true;
      LeaveCriticalSection(&play->mutex);
    }
#endif
#ifdef WUFFS_VIEWER_OGG_AUDIO
    // Nor has an Ogg Vorbis file.
    bool ogg_container = file && ogg_audio_detect(file);
    if (ogg_container) {
      EnterCriticalSection(&play->mutex);
      if (count_current(&job)) play->ogg_container = true;
      LeaveCriticalSection(&play->mutex);
    }
#endif
#ifdef WUFFS_VIEWER_AAC_AUDIO
    // Nor has a raw ADTS AAC file.
    bool adts_container = file && aac_audio_detect(file);
    if (adts_container) {
      EnterCriticalSection(&play->mutex);
      if (count_current(&job)) play->adts_container = true;
      LeaveCriticalSection(&play->mutex);
    }
#endif
    struct vp9_video_timing timing = {0};
    struct video_index* index = NULL;
    const char* detail = NULL;
    bool indexable = file != NULL;
    struct { int64_t anchor_ns; LONG generation; } strict[64];
    unsigned strict_count = 0;
    struct video_index* strict_index = NULL;
#ifdef WUFFS_VIEWER_FLAC_AUDIO
    indexable = indexable && !flac_container;
#endif
#ifdef WUFFS_VIEWER_MP3_AUDIO
    indexable = indexable && !mp3_container;
#endif
#ifdef WUFFS_VIEWER_OGG_AUDIO
    indexable = indexable && !ogg_container;
#endif
#ifdef WUFFS_VIEWER_AAC_AUDIO
    indexable = indexable && !adts_container;
#endif
    // Seeks by time work from here on, while the index builds.
    // Source Cues cannot provisionally address repeated chapter intervals.
    struct video_seek_table* seek_table = indexable && !ordered && count_current(&job) ?
        video_seek_prepare(file, count_current, &job) : NULL;
    if (file) _fseeki64(file, 0, SEEK_SET);
    if (seek_table) {
      int64_t first_pts, end_pts;
      video_seek_span(seek_table, &first_pts, &end_pts);
      EnterCriticalSection(&play->mutex);
      if (count_current(&job) && !play->seek_table) {
        play->seek_table = seek_table;
        play->seek_first_pts = first_pts;
        play->seek_end_pts = end_pts;
        seek_table = NULL;
      }
      LeaveCriticalSection(&play->mutex);
      video_seek_release(seek_table);
    }
    // --test-index-delay: the index arrives later.
    for (unsigned delay = vp9_test_index_delay_ms; delay && count_current(&job);
         delay -= min(delay, 50u)) {
      Sleep(50);
    }
    enum vp9_video_result result = indexable ? video_build_index(file, &index,
        count_current, &job, &detail) : VP9_VIDEO_ERROR;
#ifdef WUFFS_VIEWER_AV1
    if (ordered) {
      chapter_error = result == VP9_VIDEO_COMPLETE
          ? video_apply_program(&index, &program, roster, &choices, count_current, &job)
          : "Ordered playback requires a supported indexed video track.";
      matroska_roster_release(roster);
      free(program);
      if (chapter_error || !count_current(&job)) {
        finish_chapter_probe(&job, chapter_error);
        if (play->ordered_chapters == CHAPTERS_STRICT || !count_current(&job)) {
          video_index_release(index);
          if (file) fclose(file);
          continue;
        }
        // The adapter leaves the original index untouched on failure.
        ordered = false;
      }
    }
#endif
    if (result == VP9_VIDEO_COMPLETE) {
      video_index_timing(index, &timing);
    } else if (file &&
#ifdef WUFFS_VIEWER_MP4_AUDIO
               !aac_container &&
#endif
#ifdef WUFFS_VIEWER_FLAC_AUDIO
               !flac_container &&
#endif
#ifdef WUFFS_VIEWER_MP3_AUDIO
               !mp3_container &&
#endif
#ifdef WUFFS_VIEWER_OGG_AUDIO
               !ogg_container &&
#endif
#ifdef WUFFS_VIEWER_AAC_AUDIO
               !adts_container &&
#endif
               count_current(&job) && !_fseeki64(file, 0, SEEK_SET)) {
      result = video_scan_video(file, &timing, count_current, &job, &detail);
    }
    // A cut may split a frame, and a short source may occur thousands
    // of times. Retain the source clock instead of enumerating all virtual
    // frames in the ordinary fractional-cadence detector.
    unsigned cadence = ordered ? 0 : vp9_fractional_cadence(index, &timing);
    EnterCriticalSection(&play->mutex);
    if (count_current(&job)) {
      play->scan_done = true;
      WakeAllConditionVariable(&play->changed);
      if (result == VP9_VIDEO_COMPLETE) {
        if (index) {
          play->index = index;
          index = NULL;
          // Check the newest pass first so older diagnostics cannot delay
          // its correction. No published plan yet? This includes the gap
          // before the decoder even wakes up. Redirect that request now.
          unsigned proven = 0, unverified = 0, mismatches = 0;
          bool active = play->decode_from >= PROVISIONAL_BASE;
          bool waiting = active;
          for (unsigned n = 0; n < play->seek_log_count; ++n) {
            unsigned i = (play->seek_log_next + play->seek_log_count - 1 - n) % play->seek_log_count;
            const struct viewer_seek_info* info = &play->seek_log[i].info;
            LONG generation = play->seek_log[i].generation;
            int64_t anchor = play->seek_log[i].anchor_ns;
            bool current = active && generation == play->decoder_generation;
            if (current) waiting = false;
            info->proven ? ++proven : ++unverified;
            // An unverified H.264 strict verdict needs slice headers to
            // check long-term references. Read these outside the mutex.
            bool check = info->restart_kind == VIEWER_RESTART_STRICT && !info->proven;
            if (check && !info->steps_back) {
              strict[strict_count].anchor_ns = anchor;
              strict[strict_count++].generation = generation;
              continue;
            }
            uint64_t restart;
            if (!check && info->restart_offset &&
                video_index_restart_offset(play->index, anchor, &restart) &&
                restart == info->restart_offset) continue;
            ++mismatches;
            if (current) play->reseek_index = true;
          }
          if (waiting) play->reseek_index = true;
          if (play->seek_log_count || waiting) {
            fprintf(stderr, "vp9viewer: seeks by time: %u proven, %u unverified, %u restarted "
                    "elsewhere than the index%s%s.\n", proven, unverified, mismatches,
                    waiting ? "; active plan pending" : "",
                    play->reseek_index ? "; replacing the pass on screen" : "");
            fflush(stderr);
          }
          if (play->reseek_index) PostMessageW(play->window, PLAYBACK_TICK, 0, 0);
          if (strict_count) {
            strict_index = play->index;
            video_index_retain(strict_index);
          }
        }
        play->video_timing = timing;
        play->fractional_cadence = cadence;
        if (ordered) {
          play->chapter_pending = false;
          WakeAllConditionVariable(&play->changed);
          PostMessageW(play->window, PLAYBACK_TICK, 0, 0);
        }
        if (!play->count_known) {
          play->total = timing.count;
          play->count_known = true;
        }
      }
    }
    LeaveCriticalSection(&play->mutex);
    video_index_release(index);
    // Strict seeks by time: re-seek through the index only where its own
    // decision differs, a long-term frame held at the restart (the scan
    // reads slice headers here, off the window thread).
    // The report keeps its own record of a replacement: the window thread
    // clears reseek_index as soon as it re-seeks, maybe before the report.
    unsigned strict_differs = 0;
    bool strict_replacing = false;
    for (unsigned i = 0; i < strict_count && file && count_current(&job); ++i) {
      bool held = true;
      if (!video_index_restart_held(strict_index, file, strict[i].anchor_ns, &held)) held = true;
      if (!held) continue;
      ++strict_differs;
      EnterCriticalSection(&play->mutex);
      if (count_current(&job) && strict[i].generation == play->decoder_generation &&
          play->decode_from >= PROVISIONAL_BASE) {
        strict_replacing = true;
        if (!play->reseek_index) {
          play->reseek_index = true;
          PostMessageW(play->window, PLAYBACK_TICK, 0, 0);
        }
      }
      LeaveCriticalSection(&play->mutex);
    }
    if (strict_count && count_current(&job)) {
      fprintf(stderr, "vp9viewer: strict seeks by time: %u of %u restart elsewhere in the index%s.\n",
              strict_differs, strict_count, strict_replacing ? "; replacing the pass on screen" : "");
      fflush(stderr);
    }
    video_index_release(strict_index);
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    count_audio(file, job);
#else
    EnterCriticalSection(&play->mutex);
    if (count_current(&job)) play->audio_extent_done = true;
    LeaveCriticalSection(&play->mutex);
#endif
    if (file) fclose(file);
  }
}

static unsigned __stdcall tick_thread(void* context) {
  struct playback* play = context;
  // This flag is unavailable on older Windows builds. Use a short event
  // timeout there so the UI still receives ticks during the native move loop.
  const DWORD high_resolution = 2;
  HANDLE timer = CreateWaitableTimerExW(NULL, NULL, high_resolution, TIMER_ALL_ACCESS);
  LARGE_INTEGER first_tick;
  LONG period = play->uncapped ? 1 : TICK_INTERVAL_MS;
  first_tick.QuadPart = -10000 * period;
  if (timer && !SetWaitableTimer(timer, &first_tick, period, NULL, NULL, FALSE)) {
    CloseHandle(timer);
    timer = NULL;
  }
  const HANDLE events[] = {play->stop, timer};
  for (;;) {
    DWORD status = timer ? WaitForMultipleObjects(2, events, FALSE, INFINITE)
                         : WaitForSingleObject(play->stop, play->uncapped ? 1 : 10);
    if (status != WAIT_OBJECT_0 + 1 && status != WAIT_TIMEOUT) {
      break;
    }
    present_note('W', play->tick_queued, 0, 0, 0, 0, 0);
    if (!InterlockedExchange(&play->tick_queued, 1) &&
        !PostMessageW(play->window, PLAYBACK_TICK, 0, 0)) {
      InterlockedExchange(&play->tick_queued, 0);
    }
  }
  if (timer) {
    CloseHandle(timer);
  }
  return 0;
}

static double now_seconds(const struct playback* play) {
  LARGE_INTEGER ticks;
  QueryPerformanceCounter(&ticks);
  return (double)ticks.QuadPart / play->counter_frequency;
}

static uint64_t pts_interval(int64_t earlier, int64_t later) {
  return later > earlier ? (uint64_t)later - (uint64_t)earlier : 0;
}

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
static bool update_audio_osd(struct playback* play, bool audio_only,
    bool have_extent, int64_t first_pts, int64_t end_pts, bool clock_running, bool drained) {
  const wchar_t* state = NULL;
  uint64_t elapsed = UINT64_MAX, duration = UINT64_MAX;
  if (audio_only) {
    uint64_t span = have_extent ? pts_interval(first_pts, end_pts) : 0;
    if (span) {
      duration = span / UINT64_C(100000000);
      if (drained || play->ended) {
        elapsed = duration;
      } else if (play->audio_osd_have_position) {
        // The output clock keeps accumulating through loops. Display time
        // relative to the file, including when the last loop is playing out.
        elapsed = (pts_interval(first_pts, play->audio_osd_pts) % span) / UINT64_C(100000000);
      }
    }
    state = drained || play->ended ? L"Finished" :
            play->paused ? L"Paused" :
            play->routed_audio == AUDIO_ROUTE_MUTED ? L"Audio output muted" :
            play->routed_audio == AUDIO_ROUTE_ABSENT ? L"Audio output unavailable" :
            clock_running ? L"Playing" : L"Preparing audio";
  }
  bool changed = elapsed != play->audio_osd_elapsed || duration != play->audio_osd_duration ||
                 state != play->audio_osd_state;
  play->audio_osd_elapsed = elapsed;
  play->audio_osd_duration = duration;
  play->audio_osd_state = state;
  return changed;
}

static void audio_osd_time(wchar_t* dest, size_t capacity, uint64_t tenths) {
  if (tenths == UINT64_MAX) {
    swprintf(dest, capacity, L"—");
  } else {
    unsigned long long seconds = tenths / 10;
    unsigned tenth = (unsigned)(tenths % 10);
    if (seconds >= 3600) {
      swprintf(dest, capacity, L"%llu:%02llu:%02llu.%u",
               seconds / 3600, (seconds / 60) % 60, seconds % 60, tenth);
    } else {
      swprintf(dest, capacity, L"%llu:%02llu.%u", seconds / 60, seconds % 60, tenth);
    }
  }
}
#endif

static unsigned preferred_stream_rate(struct playback* play) {
  EnterCriticalSection(&play->mutex);
  unsigned cadence = play->fractional_cadence;
  LeaveCriticalSection(&play->mutex);
  return play->match_refresh && vp9_display_matches_integer(play->display_rate, cadence) ?
      MATCHED_AUDIO_RATE : SOURCE_AUDIO_RATE;
}

static void refresh_monitor(struct playback* play, bool force) {
  HMONITOR monitor = MonitorFromWindow(play->window, MONITOR_DEFAULTTONEAREST);
  if (!force && monitor == play->display) return;
  if (play->display || force) {
    vp9_renderer_display_changed(play->renderer);
    if (play->visible.pixels) InvalidateRect(play->window, NULL, FALSE);
  }
  play->display = monitor;
  play->display_rate = vp9_monitor_rate(monitor);
  play->display_slot_used = false;
  play->dxgi_refresh_used = false;
  play->display_sync_qpc = 0;
  play->display_queue_delay = 0;
  play->matching_delay_samples = 0;
  play->last_observed_present = 0;
  memset(play->display_submissions, 0, sizeof play->display_submissions);
  play->display_recheck = true;
}

static void poll_display_feedback(struct playback* play) {
  struct vp9_present_statistics stats;
  bool have = vp9_renderer_statistics(play->renderer, &stats);
  if (have && present_log && stats.sync_refresh != play->raw_sync_refresh) {
    play->raw_sync_refresh = stats.sync_refresh;
    present_note('S', stats.present_id, stats.present_refresh, stats.sync_refresh,
                 (int64_t)stats.sync_qpc, 0, play->submitted_present);
  }
  if (have && play->test_sparse_feedback) {
    uint32_t block = stats.sync_refresh / play->test_sparse_feedback;
    if (play->test_sparse_seen && block == play->test_sparse_block) {
      have = false;
    } else {
      play->test_sparse_block = block;
      play->test_sparse_seen = true;
    }
  }
  if (have) {
    play->sparse_reports = play->display_sync_qpc && play->feedback_chain == stats.swap_chain_generation &&
        vp9_sparse_reports(play->displayed_present, stats.present_id,
                           play->display_sync_refresh, stats.sync_refresh, MAX_QUEUED_PRESENTS);
    if (play->feedback_chain != stats.swap_chain_generation) {
      play->replacement_pending = play->feedback_chain != 0;
      play->feedback_chain = stats.swap_chain_generation;
      play->dxgi_refresh_used = false;
      play->display_queue_delay = 0;
      play->fresh_queue = 0;
      play->matching_delay_samples = 0;
      play->last_observed_present = 0;
    }
    if (play->replacement_pending && vp9_renderer_prerolled(play->renderer)) {
      play->replacement_pending = false;
      play->resync_after_clock_change = true;
    }
    play->displayed_present = stats.present_id;
    play->displayed_refresh = stats.present_refresh;
    // The queue at the reported refresh: submissions after the present it
    // showed whose Present returned before its vblank (SyncQPCTime). This
    // depends only on present IDs and times, not on when the report is read.
    uint32_t depth = 0;
    for (uint32_t id = stats.present_id + 1;
         id - stats.present_id <= RECENT_PRESENTS && (int32_t)(play->submitted_present - id) >= 0; ++id) {
      unsigned slot = id % RECENT_PRESENTS;
      if (play->submit_id[slot] == id && play->submit_qpc[slot] < (int64_t)stats.sync_qpc) ++depth;
    }
    // When feedback is sparse, extrapolate only the queue of ordinary
    // playback. Pre-roll submits repeated copies of the first picture and
    // can start one flip deeper until the renderer settles. Carrying that
    // transient lead across the first second drops a picture at startup.
    play->fresh_queue = !play->first_picture_pending && depth <= MAX_QUEUED_PRESENTS ? depth : 0;
    present_note('R', stats.present_id, stats.present_refresh, stats.sync_refresh,
                 (int64_t)stats.sync_qpc, depth, play->submitted_present);
    unsigned slot = stats.present_id % RECENT_PRESENTS;
    if (stats.present_id && play->display_submissions[slot].present_id == stats.present_id &&
        play->display_submissions[slot].swap_chain == stats.swap_chain_generation) {
      uint32_t predicted = play->display_submissions[slot].next_refresh;
      uint32_t delay = stats.present_refresh - predicted;
      play->display_submissions[slot].present_id = 0;
      if (stats.present_refresh == stats.sync_refresh) {
        // A previous estimate can reserve the next slot even after
        // this picture reached the screen one vblank earlier.
        if (play->dxgi_refresh_used && play->submitted_chain == stats.swap_chain_generation &&
            vp9_slot_confirmed_early(play->display_rate, play->last_dxgi_slot,
                play->submitted_present, stats.present_id,
                stats.sync_qpc / play->counter_frequency, stats.present_refresh)) {
          play->dxgi_refresh_used = false;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
          // The last pre-roll still reached the screen on the immediately
          // following refresh. The next picture can no longer be behind it.
          // A second observation would arrive after motion has started.
          if (play->audio_origin && !play->heard_audio && !play->visible.index &&
              !play->visible.cycle && !play->paused && !play->held_playback && !depth &&
              stats.present_refresh == predicted && play->display_queue_delay == 1) {
            play->display_queue_delay = 0;
            play->matching_delay_samples = 0;
          }
#endif
        }
        // A 30 fps source can normally display on every other refresh. Only
        // re-anchor if consecutive submissions targeted adjacent refreshes.
        if (play->last_observed_present && stats.present_id - play->last_observed_present == 1 &&
            predicted - play->last_predicted_refresh == 1 &&
            stats.present_refresh - play->last_observed_refresh == 2)
          play->resync_after_clock_change = true;
        play->last_observed_present = stats.present_id;
        play->last_observed_refresh = stats.present_refresh;
        play->last_predicted_refresh = predicted;
      }
      // Adopt a small, repeated difference between predicted and observed
      // refreshes. An isolated late frame must not change the queue lead.
      if (delay > 2) {
        play->matching_delay_samples = 0;
      } else if (delay != play->observed_queue_delay || !play->matching_delay_samples) {
        play->observed_queue_delay = delay;
        play->matching_delay_samples = 1;
      } else if (play->display_queue_delay != delay) {
        play->display_queue_delay = delay;
        play->resync_after_clock_change = true;
      }
    }
    play->display_sync_qpc = stats.sync_qpc;
    play->display_sync_refresh = stats.sync_refresh;
    ++play->display_feedback;
    if (play->trace.frames && stats.present_id) {
      vp9_trace_feedback(&play->trace, &stats);
    }
  }
}

// A window style or size change keeps the monitor and its refresh timing,
// so the vblank anchor, the refresh slot bookkeeping and the last observed
// present stay valid. The measured queue covers the pictures DWM composes
// for an extra refresh, and the observed hold re-anchors the media clock.
static void window_mode_changed(struct playback* play) {
  play->matching_delay_samples = 0;
  if (play->visible.pixels && !play->first_picture_pending && vp9_renderer_is_d3d12(play->renderer))
    play->resync_after_clock_change = true;
}

static void display_timing_changed(struct playback* play) {
  play->display_sync_qpc = 0;
  play->dxgi_refresh_used = false;
  play->matching_delay_samples = 0;
  play->last_observed_present = 0;
  if (play->visible.pixels && !play->first_picture_pending && vp9_renderer_is_d3d12(play->renderer))
    play->resync_after_clock_change = true;
}

struct refresh_deadline {
  double time;
  uint32_t refresh;
  bool valid;
};

// Some outputs report frame statistics only about once a second (seen with
// the display idle). The refresh grid stays valid between reports, so
// extrapolate a recent anchor for up to two seconds. Falling back to the
// unpaced path between reports moved the lead by whole refreshes at each
// report: pictures were skipped, then repeated.
static const double FEEDBACK_EXTRAPOLATE_SECONDS = 2;

static struct refresh_deadline next_native_refresh(const struct playback* play, double now) {
  struct refresh_deadline deadline = {.time = now};
  // A device loss does not by itself move the display's refresh grid.
  // During temporary GDI fallback, keep the same bounded extrapolation
  // as for sparse DXGI reports. A display change clears the anchor.
  double sync = (double)play->display_sync_qpc / play->counter_frequency;
  deadline.time = vp9_next_refresh_within(play->display_rate, now, sync, FEEDBACK_EXTRAPOLATE_SECONDS);
  if (deadline.time > now) {
    double slots = (deadline.time - sync) * play->display_rate.numerator /
                    play->display_rate.denominator;
    deadline.refresh = play->display_sync_refresh + (uint32_t)(slots + 0.5);
    deadline.valid = true;
  }
  return deadline;
}

// Frame statistics for the latest refresh normally arrive within a few
// milliseconds of its vblank.
static const double FEEDBACK_WAIT_REFRESHES = 0.35;

// Count submissions DXGI has not yet reported on screen. Each one holds a
// later present back by a refresh: a flip queued at a deeper frame latency,
// or the picture DWM composes for an extra refresh after a window change
// demotes the swap chain from independent flip. Unlike learned feedback,
// this count follows composition the moment it starts and ends.
//
// The swap chain can signal before DXGI reports the picture that reached the
// screen at the latest refresh. While that report may still be on its way,
// wait_until asks the caller to hold its next present for it. The native
// size/move loop keeps its own two-deep queue and learned lead.
//
// Some outputs report frame statistics only about once a second (seen with
// the display idle), and next_native_refresh extrapolates the refresh grid
// between them. The count of submissions since the last report grows by one
// per present, so the lead jumped by up to three refreshes after each
// report and pictures were skipped, then repeated. Once no report has
// covered the last two refreshes, use the depth at the last reported
// refresh (poll_display_feedback), and do not wait for a report that is not
// coming.
static uint32_t queued_presents(const struct playback* play, double now, double* wait_until) {
  *wait_until = 0;
  // A fresh chain can queue an extra flip while DWM switches from GDI.
  // Keep the previous display grid until the replacement has regular
  // feedback. Treating a transient depth as a lead drops pictures now
  // and repeats pictures a few refreshes later when the queue drains.
  if (vp9_renderer_swap_chain_generation(play->renderer) > 1 &&
      !vp9_renderer_prerolled(play->renderer)) return 0;
  if (play->sizing || play->uncapped || !play->displayed_present ||
      !vp9_renderer_is_d3d12(play->renderer) || play->submitted_chain != play->feedback_chain ||
      play->submitted_chain != vp9_renderer_swap_chain_generation(play->renderer))
    return 0;
  struct refresh_deadline next = next_native_refresh(play, now);
  int32_t unreported = next.valid ? (int32_t)(next.refresh - 1 - play->display_sync_refresh) : 0;
  // A report gap spanning several submissions predicts another sparse
  // interval. Avoid spending the first slot after each sample waiting for
  // a report that is unlikely to arrive. One normal report ends this.
  if (unreported >= 2 || (unreported == 1 && play->sparse_reports)) return play->fresh_queue;
  uint32_t queued = play->submitted_present - play->displayed_present;
  if (queued > MAX_QUEUED_PRESENTS) queued = 0;
  if (!queued) return 0;
  // A composed chain can report alternate flips for long stretches.
  // Waiting for each missing report spends the next flip's render budget.
  if (!play->first_picture_pending && !play->replacement_pending &&
      vp9_stable_pipeline(unreported, queued, play->fresh_queue, play->display_queue_delay))
    return play->fresh_queue;
  if (next.valid && (int32_t)(play->displayed_refresh - (next.refresh - 1)) < 0) {
    double period = (double)play->display_rate.denominator / play->display_rate.numerator;
    double until = next.time - period + FEEDBACK_WAIT_REFRESHES * period;
    if (now < until) *wait_until = until;
    // The report for the latest refresh is overdue: the count still holds
    // the picture that refresh showed.
    else if (unreported == 1) return play->fresh_queue;
  }
  return queued;
}

static struct refresh_deadline display_deadline(const struct playback* play, double now,
                                                uint32_t queued) {
  struct refresh_deadline deadline = next_native_refresh(play, now);
  if (!vp9_renderer_is_d3d12(play->renderer)) return deadline;
  if (deadline.valid) {
    // The learned delay includes any in-flight flips. The queue is a
    // lower bound on it, not another delay to add to it.
    uint32_t lead = max(queued, play->display_queue_delay);
    deadline.refresh += lead;
    deadline.time += (double)lead * play->display_rate.denominator / play->display_rate.numerator;
  } else if (play->sizing && play->display_rate.numerator && play->display_rate.denominator) {
    // ResizeBuffers can invalidate frame statistics on every sizing paint.
    // A ready flip still targets the upcoming refresh. Give the media clock
    // one refresh of lookahead without inventing a native refresh number.
    deadline.time = now + (double)play->display_rate.denominator / play->display_rate.numerator;
  }
  return deadline;
}

static uint64_t display_slot(const struct playback* play, double seconds) {
  return play->display_rate.denominator ?
      (uint64_t)(seconds * play->display_rate.numerator / play->display_rate.denominator) : 0;
}

static bool source_above_display_rate(const struct playback* play, uint64_t frame) {
  return vp9_above_display_rate(play->index, play->total, frame, play->display_rate,
      play->held_playback ? play->held_rate : play->stream_rate);
}

static bool display_slot_available(struct playback* play, double now, uint64_t frame,
                                   struct refresh_deadline deadline) {
  if (deadline.valid) {
    uint32_t shown = play->feedback_chain == play->submitted_chain ? play->displayed_present : 0;
    // A one-deep pipeline must be observed at this vblank. fresh_queue
    // counts only submissions returned before its QPC timestamp.
    bool composed = !play->sizing && !play->replacement_pending &&
        play->fresh_queue == 1 && play->display_queue_delay == 1 &&
        play->displayed_refresh == play->display_sync_refresh &&
        deadline.refresh - play->display_sync_refresh == 2;
    return !play->dxgi_refresh_used || vp9_refresh_slot_available(play->display_rate,
        play->last_dxgi_slot, deadline.time, deadline.refresh, play->submitted_present, shown, composed);
  }
  return vp9_renderer_is_d3d12(play->renderer) || !play->display_slot_used ||
      display_slot(play, now) != play->last_display_slot ||
      !source_above_display_rate(play, frame);
}

static void used_display_slot(struct playback* play, double now, struct refresh_deadline deadline) {
  play->dxgi_refresh_used = deadline.valid;
  if (deadline.valid) {
    play->last_dxgi_slot = (struct vp9_refresh_slot){
        deadline.time, deadline.refresh, play->submitted_present};
  }
  play->last_display_slot = display_slot(play, now);
  play->display_slot_used = true;
}

// Under the mutex: the index's number of a picture numbered relative to the
// anchor of a seek by time. False while the index is unknown.
static bool absolute_frame(const struct playback* play, uint64_t* frame) {
  if (*frame < PROVISIONAL_BASE) return true;
  uint64_t base;
  if (!play->index || !play->video_timing.count ||
      !video_index_frame_at_time(play->index, play->anchor_ns, &base)) return false;
  uint64_t offset = *frame - PROVISIONAL_BASE;
  *frame = offset < play->video_timing.count - base ? base + offset : play->video_timing.count - 1;
  return true;
}

static void reset_decoder_locked(struct playback* play, uint64_t index, bool reverse) {
  absolute_frame(play, &index);
  // A catch-up restart marks itself again after this call.
  play->catchup.jumping = false;
  play->catchup.sample_count = 0;
  // A seek must not meet the previous position's clock: republished each tick.
  play->skip_clock_valid = false;
  play->have_decoder_position = false;
  play->reseek_index = false;
  play->decode_from = index;
  play->decode_reverse = reverse;
  play->decode_reverse_loops = reverse && play->looping;
  play->decode_prime_reverse = false;
  play->completed_cycles = 0;
  play->stop_cycle = play->looping ? 0 : 1;
  play->first = 0;
  play->ready = play->slots = play->prime_count = 0;
  play->producer_waiting = false;
  play->error = play->chapter_error;
  play->video_warning = NULL;
  play->finished = play->chapter_error != NULL;
  play->no_video = false;
  InterlockedIncrement(&play->decoder_generation);
  WakeAllConditionVariable(&play->changed);
}

static struct bitmap take_cached(struct playback* play, unsigned slot) {
  struct bitmap result = play->history[slot];
  play->cached_bytes -= result.capacity * sizeof(*result.pixels);
  --play->cached;
  memmove(play->history + slot, play->history + slot + 1,
          (play->cached - slot) * sizeof(play->history[0]));
  return result;
}

static struct bitmap keep_previous(struct playback* play, struct bitmap bitmap) {
  size_t size = bitmap.capacity * sizeof(*bitmap.pixels);
  if (!bitmap.pixels || size > HISTORY_BYTES) {
    return bitmap;
  }
  struct bitmap spare = {0};
  for (unsigned i = 0; i < play->cached; ++i) {
    if (play->history[i].index == bitmap.index) {
      spare = take_cached(play, i);
      break;
    }
  }
  while (play->cached == HISTORY_SIZE || play->cached_bytes > HISTORY_BYTES - size) {
    free(spare.pixels);
    spare = take_cached(play, 0);
  }
  play->history[play->cached++] = bitmap;
  play->cached_bytes += size;
  return spare;
}

static void show_frame(struct playback* play, struct bitmap* next) {
  struct bitmap old = play->visible;
  play->visible = *next;
  play->bgra.width = 0;
  // A relative index is meaningful only within one anchor. After a
  // second time seek, keeping the visible picture would reinsert stale
  // pixels into the history we just cleared.
  *next = play->new_anchor && old.index >= PROVISIONAL_BASE ? old : keep_previous(play, old);
  play->new_anchor = false;
  bool consecutive = old.cycle == play->visible.cycle ? old.index + 1 == play->visible.index
      : old.cycle + 1 == play->visible.cycle && !play->visible.index;
  play->frame_ms = old.pixels && consecutive
      ? (double)pts_interval(old.presentation_ns, play->visible.presentation_ns) / 1e6 : 0;
}

static void show_queued(struct playback* play) {
  show_frame(play, &play->queue[play->first]);
  play->first = (play->first + 1) % play->slots;
  --play->ready;
  WakeAllConditionVariable(&play->changed);
}

static const wchar_t* codec_label(const struct bitmap* bitmap) {
#ifdef WUFFS_AV1_EXTRACT
  (void)bitmap;
  return L"AV1 (experimental)";
#else
  if (!bitmap->pixels) return L"WebM";
  if (bitmap->av1.i420 && bitmap->av1.codec == VP9_PLAY_CODEC_HEVC) return L"HEVC";
  if (bitmap->av1.i420 && bitmap->av1.codec == VP9_PLAY_CODEC_H264) return L"H.264";
  return bitmap->av1.i420 ? L"AV1" : L"VP9";
#endif
}

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
static const wchar_t* audio_codec_label(struct playback* play) {
  EnterCriticalSection(&play->mutex);
  const wchar_t* label = play->choices.count ? play->choices.tracks[play->choices.selected].codec : NULL;
  LeaveCriticalSection(&play->mutex);
  if (label) return label;
#ifdef WUFFS_VIEWER_FLAC_AUDIO
  EnterCriticalSection(&play->mutex);
  bool flac_container = play->flac_container;
  LeaveCriticalSection(&play->mutex);
  if (flac_container) return L"FLAC";
#endif
#ifdef WUFFS_VIEWER_MP3_AUDIO
  EnterCriticalSection(&play->mutex);
  bool mp3_container = play->mp3_container;
  LeaveCriticalSection(&play->mutex);
  if (mp3_container) return L"MP3";
#endif
#ifdef WUFFS_VIEWER_OGG_AUDIO
  EnterCriticalSection(&play->mutex);
  bool ogg_container = play->ogg_container;
  LeaveCriticalSection(&play->mutex);
  if (ogg_container) return L"Vorbis";
#endif
#ifdef WUFFS_VIEWER_AAC_AUDIO
  EnterCriticalSection(&play->mutex);
  bool adts_container = play->adts_container;
  LeaveCriticalSection(&play->mutex);
  if (adts_container) return L"AAC";
#endif
#if !defined(WUFFS_VIEWER_MP4_AUDIO) && !defined(WUFFS_VIEWER_MKV_AUDIO)
  (void)play;
#endif
  return L"Opus";
}
#endif

static void title_update(struct playback* play) {
  const wchar_t* state = L"Playing";
  if (!play->path[0]) {
    state = L"No media";
  } else if (play->visible_warning) {
    state = L"Unsupported video";
  } else if (play->held_playback) {
    if (!play->held_clock_set) {
      state = play->step_direction < 0 ? L"Preparing reverse" : L"Preparing playback";
    } else {
      state = play->step_direction < 0 ? L"Playing backward" : L"Playing forward";
    }
  } else if (play->pending_step || play->resume_wait) {
    state = L"Finding frame";
  } else if (play->ended) {
    state = L"Finished";
  } else if (play->paused) {
    state = L"Paused";
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  } else if (play->audio_only) {
    state = L"Audio only";
#endif
  } else if (!play->visible.pixels) {
    state = L"Loading";
  }
  wchar_t title[sizeof play->title / sizeof *play->title];
  const wchar_t* loop = play->looping ? L"on" : L"off";
  const wchar_t* codec = play->visible.pixels ? codec_label(&play->visible) : NULL;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (!codec && play->audio_only) codec = audio_codec_label(play);
#endif
  swprintf(play->control_status, sizeof play->control_status / sizeof *play->control_status,
           L"%ls%ls%ls  |  Loop %ls", state, codec ? L"  |  " : L"", codec ? codec : L"", loop);
  if (play->filename) {
    // A Windows filename component is normally at most 255 UTF-16 units.
    // Bound the text even for an invalid path supplied on the command line.
    int length = 0;
    while (length < 255 && play->filename[length]) ++length;
    if (length && play->filename[length - 1] >= 0xD800 &&
        play->filename[length - 1] <= 0xDBFF) --length;
    const wchar_t* separator = play->filename[length] ? L"…" : L"";
    swprintf(title, sizeof title / sizeof *title, L"%.*ls%ls — Moonshot (post-0.2.0-alpha preview)",
             length, play->filename, separator);
  } else {
    swprintf(title, sizeof title / sizeof *title, L"Moonshot (post-0.2.0-alpha preview)");
  }
  if (wcscmp(title, play->title)) {
    wmemcpy(play->title, title, wcslen(title) + 1);
    SetWindowTextW(play->window, title);
  }
}

static void notice(struct playback* play, const wchar_t* text) {
  play->notice = text;
  play->notice_until = now_seconds(play) + 1.8;
  // As with the OSD, let the next tick choose the picture for this slot.
  // An immediate redraw on resume would submit the paused picture again.
  play->paint_waiting = true;
}

static RECT aspect_fit(int width, int height, uint32_t rw, uint32_t rh) {
  RECT rect = {0, 0, width, height};
  if (width <= 0 || height <= 0 || !rw || !rh) {
    return rect;
  }
  int fit_width, fit_height;
  vp9_fit_viewport(width, height, rw, rh, &fit_width, &fit_height);
  rect.left = (width - fit_width) / 2;
  rect.top = (height - fit_height) / 2;
  rect.right = rect.left + fit_width;
  rect.bottom = rect.top + fit_height;
  return rect;
}

static unsigned window_dpi(HWND window) {
  typedef UINT (WINAPI* get_dpi)(HWND);
  get_dpi get = (get_dpi)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
  UINT dpi = get ? get(window) : 0;
  if (!dpi) {
    HDC dc = GetDC(window);
    dpi = dc ? (UINT)GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(window, dc);
  }
  return dpi ? dpi : 96;
}

// The client size for a newly opened video: the tightest fit of its display
// size inside a box of 2/3 of the monitor (the whole display, as the user
// specified) on each axis. A video wider than the box fills the box's width,
// a taller one its height; the other side is rounded to the nearest pixel.
// Only the monitor size and the display size count, never the window's
// current size; the work area only keeps the window on screen.
static SIZE open_fit_client(int work_w, int work_h, uint32_t display_w, uint32_t display_h) {
  SIZE size = {0, 0};
  if (work_w <= 0 || work_h <= 0 || !display_w || !display_h) return size;
  uint64_t box_w = (uint64_t)work_w * 2 / 3, box_h = (uint64_t)work_h * 2 / 3;
  if ((uint64_t)display_w * box_h >= (uint64_t)display_h * box_w) {
    size.cx = (LONG)box_w;
    size.cy = (LONG)((2 * box_w * display_h + display_w) / (2 * (uint64_t)display_w));
  } else {
    size.cy = (LONG)box_h;
    size.cx = (LONG)((2 * box_h * display_w + display_h) / (2 * (uint64_t)display_h));
  }
  if (size.cx < 1) size.cx = 1;
  if (size.cy < 1) size.cy = 1;
  return size;
}

// The window rectangle for a client of the given size at the given DPI,
// through AdjustWindowRectExForDpi (Windows 10 1607+), else
// AdjustWindowRectEx, which uses the system DPI.
static RECT window_for_client(SIZE client, LONG_PTR style, LONG_PTR ex_style, UINT dpi) {
  typedef BOOL (WINAPI* adjust_for_dpi)(LPRECT, DWORD, BOOL, DWORD, UINT);
  static adjust_for_dpi adjust;
  static bool looked_up;
  if (!looked_up) {
    adjust = (adjust_for_dpi)GetProcAddress(GetModuleHandleW(L"user32.dll"), "AdjustWindowRectExForDpi");
    looked_up = true;
  }
  RECT rect = {0, 0, client.cx, client.cy};
  if (!adjust || !adjust(&rect, (DWORD)style, FALSE, (DWORD)ex_style, dpi)) {
    AdjustWindowRectEx(&rect, (DWORD)style, FALSE, (DWORD)ex_style);
  }
  return rect;
}

// On each open, once the first picture gives the display size: size the
// viewport (the client area) by open_fit_client on the work area of the
// window's monitor. A normal window keeps its centre where the new size
// fits the work area, else moves just enough to fit. A maximized or
// minimized window keeps its state, and a fullscreen one stays fullscreen:
// the fit becomes their restored (normal) placement instead. During a
// user's move or resize the user's size wins and the fit is dropped.
static int control_height(struct playback* play);

static void fit_to_video(struct playback* play) {
  if (!play->fit_next || !play->visible.pixels) return;
  play->fit_next = false;
  if (play->sizing) return;
  HWND window = play->window;
  MONITORINFO monitor = {.cbSize = sizeof monitor};
  if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) return;
  RECT work = monitor.rcWork;
  int work_w = work.right - work.left, work_h = work.bottom - work.top;
  SIZE client = open_fit_client(monitor.rcMonitor.right - monitor.rcMonitor.left,
                                monitor.rcMonitor.bottom - monitor.rcMonitor.top,
                                play->visible.render_width, play->visible.render_height);
  if (!client.cx) return;
  client.cy += control_height(play);
  // A fullscreen window has dropped WS_OVERLAPPEDWINDOW: its restored
  // frame is the saved windowed style's.
  LONG_PTR style = play->fullscreen ? play->windowed_style : GetWindowLongPtrW(window, GWL_STYLE);
  LONG_PTR ex_style = GetWindowLongPtrW(window, GWL_EXSTYLE);
  RECT frame = window_for_client(client, style, ex_style, window_dpi(window));
  int width = min((int)(frame.right - frame.left), work_w);
  int height = min((int)(frame.bottom - frame.top), work_h);

  WINDOWPLACEMENT placement = {.length = sizeof placement};
  bool normal = !play->fullscreen && !IsZoomed(window) && !IsIconic(window);
  if (play->fullscreen) {
    placement = play->windowed_placement;
  } else if (!GetWindowPlacement(window, &placement)) {
    return;
  }
  RECT current;
  if (normal) {
    GetWindowRect(window, &current);
  } else {
    // rcNormalPosition is in workspace coordinates: relative to the work
    // area of the monitor, not to the monitor's origin.
    current = placement.rcNormalPosition;
    OffsetRect(&current, work.left - monitor.rcMonitor.left, work.top - monitor.rcMonitor.top);
  }
  int cx = current.left + (current.right - current.left) / 2;
  int cy = current.top + (current.bottom - current.top) / 2;
  int x = max((int)work.left, min(cx - width / 2, (int)work.right - width));
  int y = max((int)work.top, min(cy - height / 2, (int)work.bottom - height));
  if (normal) {
    SetWindowPos(window, NULL, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
    return;
  }
  RECT target = {x, y, x + width, y + height};
  OffsetRect(&target, monitor.rcMonitor.left - work.left, monitor.rcMonitor.top - work.top);
  placement.rcNormalPosition = target;
  if (play->fullscreen) {
    play->windowed_placement.rcNormalPosition = target;
  } else {
    // The returned flags keep WPF_RESTORETOMAXIMIZED for a window
    // minimized from maximized.
    placement.showCmd = IsIconic(window) ? SW_SHOWMINNOACTIVE : SW_SHOWMAXIMIZED;
    SetWindowPlacement(window, &placement);
  }
}

static void show_viewer(HWND window) {
  ShowWindow(window, SW_SHOWNORMAL);
}

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
static void report_audio(struct playback* play) {
  struct audio_metrics metrics;
  if (play->diagnose && play->audio && audio_output_metrics(play->audio, &metrics)) {
    fprintf(stderr, "vp9viewer: WASAPI buffer %u frames, period %u frames, ",
        metrics.buffer_frames, metrics.min_period_frames);
    if (metrics.stream_latency_100ns) {
      fprintf(stderr, "reported latency %.2f ms, ", (double)metrics.stream_latency_100ns / 10000);
    } else {
      fputs("reported latency unavailable, ", stderr);
    }
    fprintf(stderr, "%u underruns, %u device starts, %llu completed audio cycles.\n",
        metrics.underruns, metrics.device_starts, (unsigned long long)metrics.completed_cycles);
  }
}

// The window is the only owner that can remove a published index. Audio
// constructors retain it before starting their workers, so media changes
// can release this window's reference without affecting the previous job.
static bool audio_program(struct playback* play, struct video_index** index) {
  EnterCriticalSection(&play->mutex);
  bool ready = !play->chapter_pending && !play->chapter_error;
  *index = ready ? play->index : NULL;
  LeaveCriticalSection(&play->mutex);
  return ready;
}

static struct audio_preview* preview_audio(struct playback* play) {
  if (play->uncapped || audio_route_state(play->route) != AUDIO_ROUTE_OPEN) return NULL;
  unsigned rate = preferred_stream_rate(play);
  if (play->preview && play->preview_rate != rate) {
    audio_preview_release(play->preview);
    play->preview = NULL;
  }
  if (!play->preview) {
    struct video_index* index;
    if (!audio_program(play, &index)) return NULL;
    play->preview = audio_preview_open_program(play->path, vp9_play_native_audio,
                                               rate, play->track_id, index);
    audio_output_set_volume(NULL, play->preview, play->muted ? 0 : play->volume);
    play->preview_rate = rate;
  }
  return play->preview;
}

static void replace_audio_session(struct playback* play, int64_t pts, bool seek, bool scheduled) {
  struct video_index* index;
  if (!audio_program(play, &index)) {
    // A refresh toggle can cancel the startup rate wait before an ordered
    // index is ready. Retry on the window thread once the index publishes.
    play->initial_audio_pending = true;
    return;
  }
  play->initial_audio_pending = false;
  if (play->uncapped || audio_route_state(play->route) != AUDIO_ROUTE_OPEN) return;
  if (play->audio) {
    report_audio(play);
    audio_output_release(play->audio);
  }
  play->route_handoff = false;
  play->route_handoff_started = false;
  play->audio_offset_ns = 0;
  play->audio_offset_cycles = 0;
  play->stream_rate = preferred_stream_rate(play);
  play->target_stream_rate = play->stream_rate;
  play->audio = audio_output_start_program(play->path, vp9_play_native_audio, pts,
                                           play->stream_rate, play->track_id, index);
  audio_output_set_volume(play->audio, NULL, play->muted ? 0 : play->volume);
  play->audio_note = NULL;
  play->heard_audio = false;
  play->audio_only = false;
  play->audio_origin = false;
  play->audio_done = false;
  play->audio_handoff = false;
  play->audio_seek = false;
  play->audio_loop_frames = 0;
  // An ordinary seek restarts audio at the picture already on screen.
  // Its first successor is still current even if the old composition
  // depth would admit another. A scheduled handoff keeps a running clock.
  play->resync_after_clock_change = play->audio && (!seek || scheduled);
  // A new audio clock: choose the start phase again. The integral, the rate
  // difference between the audio device and the display, still holds.
  play->refresh_lock.samples = 0;
  play->refresh_lock.aligned = false;
  play->refresh_lock.offset_ns = 0;
  if (!play->audio) {
    play->audio_note = "Audio could not start. Continuing with video.";
  } else {
    audio_output_set_loop(play->audio, play->looping);
    // A late monitor or index can replace audio on the very tick
    // that releases the first picture. Establish its origin before
    // that barrier, while the initial sample can still be aligned.
    bool pending = play->first_picture_pending && play->visible.pixels;
    // Pause future handoffs before video_start releases the producer.
    if (scheduled || play->paused || pending) audio_output_pause(play->audio, true);
    if (seek || pending) {
      audio_output_video_start(play->audio, seek ? pts : play->visible.timestamp_ns);
      play->audio_origin = true;
    }
  }
}

static void replace_audio_at(struct playback* play, int64_t pts, bool seek) {
  replace_audio_session(play, pts, seek, false);
}

static void replace_audio(struct playback* play, bool seek) {
  replace_audio_at(play, seek ? play->visible.timestamp_ns : INT64_MIN, seek);
}
#endif

#ifdef WUFFS_VIEWER_SUBTITLES
enum { SUB_CHOICE_AUTO = -2, SUB_CHOICE_OFF = -1 };

static void subtitles_close(struct playback* play) {
  // The renderer borrows the index's font bytes: release them (this waits
  // for the renderer's worker) before the index frees them.
  if (play->sub_renderer) {
    sub_renderer_set_notify(play->sub_renderer, NULL);
    sub_renderer_reset(play->sub_renderer);
    sub_renderer_clear_fonts(play->sub_renderer);
  }
  sub_sources_close(&play->sub_sources);
  play->subs = NULL;
  play->sub_explicit = NULL;
  play->sub_prefetched = false;
  play->sub_fonts_loaded = 0;
  play->sub_choice = SUB_CHOICE_AUTO;
}

// ISO 639-2 codes of common subtitle languages; others show the code.
static const wchar_t* language_label(const char* code, wchar_t* buffer, size_t capacity) {
  static const struct { const char* code; const wchar_t* name; } names[] = {
      {"eng", L"English"}, {"en", L"English"}, {"jpn", L"Japanese"}, {"ja", L"Japanese"},
      {"ger", L"German"}, {"deu", L"German"}, {"de", L"German"}, {"fre", L"French"},
      {"fra", L"French"}, {"fr", L"French"}, {"spa", L"Spanish"}, {"es", L"Spanish"},
      {"ita", L"Italian"}, {"it", L"Italian"}, {"por", L"Portuguese"}, {"pt", L"Portuguese"},
      {"rus", L"Russian"}, {"ru", L"Russian"}, {"chi", L"Chinese"}, {"zho", L"Chinese"},
      {"zh", L"Chinese"}, {"kor", L"Korean"}, {"ko", L"Korean"}, {"hun", L"Hungarian"},
      {"hu", L"Hungarian"}, {"pol", L"Polish"}, {"pl", L"Polish"}, {"dut", L"Dutch"},
      {"nld", L"Dutch"}, {"nl", L"Dutch"}, {"swe", L"Swedish"}, {"ara", L"Arabic"},
      {"cze", L"Czech"}, {"ces", L"Czech"}, {"tur", L"Turkish"}, {"gre", L"Greek"},
      {"ell", L"Greek"}, {"fin", L"Finnish"}, {"dan", L"Danish"}, {"nor", L"Norwegian"},
  };
  buffer[0] = 0;
  if (!code || !code[0] || !strcmp(code, "und")) return buffer;
  for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i) {
    if (!strcmp(code, names[i].code)) return names[i].name;
  }
  MultiByteToWideChar(CP_UTF8, 0, code, -1, buffer, (int)capacity);
  buffer[capacity - 1] = 0;
  return buffer;
}

static const wchar_t* sub_codec_label(enum sub_codec codec) {
  switch (codec) {
    case SUB_CODEC_SRT: return L"SRT";
    case SUB_CODEC_ASS: return L"ASS";
    case SUB_CODEC_WEBVTT: return L"WebVTT";
    case SUB_CODEC_PGS: return L"PGS";
    default: return L"?";
  }
}

static void notice(struct playback* play, const wchar_t* text);

// Keep AUTO distinct from an explicit S selection, including subtitles off.
static int automatic_subtitle(struct playback* play) {
  bool japanese = false;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  EnterCriticalSection(&play->mutex);
  bool known = play->choices_known;
  if (play->choices.count) japanese = play->choices.tracks[play->choices.selected].japanese;
  LeaveCriticalSection(&play->mutex);
  if (!known) return SUB_CHOICE_OFF;
#endif
  return sub_index_default_track(play->subs, japanese);
}

// S: track 1, 2, ..., off, track 1.
static void cycle_subtitles(struct playback* play) {
  if (!play->subs) {
    notice(play, L"No subtitles");
    return;
  }
  sub_index_lock(play->subs);
  uint32_t count = sub_index_track_count(play->subs);
  bool known = sub_index_tracks_known(play->subs);
  int current = play->sub_choice;
  if (current == SUB_CHOICE_AUTO) current = known ? automatic_subtitle(play) : SUB_CHOICE_OFF;
  else if (current >= 0) current = sub_index_match_track(play->subs, play->sub_explicit);
  if (!count) {
    uint32_t unsupported = sub_index_unsupported_tracks(play->subs);
    sub_index_unlock(play->subs);
    if (known && unsupported) {
      swprintf(play->sub_notice, sizeof play->sub_notice / sizeof *play->sub_notice,
               L"Subtitles: %u unsupported track%ls (compressed)", unsupported,
               unsupported == 1 ? L"" : L"s");
      notice(play, play->sub_notice);
    } else {
      notice(play, known ? L"No subtitle tracks" : L"Subtitles: reading tracks…");
    }
    return;
  }
  int next = current < 0 ? 0 : current + 1;
  if (next >= (int)count) next = SUB_CHOICE_OFF;
  play->sub_choice = next;
  play->sub_explicit = next < 0 ? NULL : sub_index_track(play->subs, (uint32_t)next);
  if (next == SUB_CHOICE_OFF) {
    swprintf(play->sub_notice, sizeof play->sub_notice / sizeof *play->sub_notice, L"Subtitles off");
  } else {
    const struct sub_track* t = sub_index_track(play->subs, (uint32_t)next);
    wchar_t code[40], name[130];
    const wchar_t* language = language_label(t->language, code, sizeof code / sizeof *code);
    name[0] = 0;
    if (t->name[0]) MultiByteToWideChar(CP_UTF8, 0, t->name, -1, name, sizeof name / sizeof *name);
    name[sizeof name / sizeof *name - 1] = 0;
    swprintf(play->sub_notice, sizeof play->sub_notice / sizeof *play->sub_notice,
             L"Subtitles: %d/%u%ls%ls%ls%ls%ls (%ls)%ls", next + 1, count,
             language[0] ? L" " : L"", language,
             name[0] ? L" \u201C" : L"", name, name[0] ? L"\u201D" : L"",
             sub_codec_label(t->codec), t->flag_forced ? L" forced" : L"");
  }
  sub_index_unlock(play->subs);
  if (play->sub_renderer) sub_renderer_reset(play->sub_renderer);
  notice(play, play->sub_notice);
}

static bool wants_forward_playback(const struct playback* play);

#ifdef WUFFS_VIEWER_AV1
// Only the window thread switches sources. Index workers keep a roster
// reference after this returns. Never read or open a sibling on this thread.
static void select_subtitle_source(struct playback* play, int64_t* pts) {
  EnterCriticalSection(&play->mutex);
  struct video_index* index = play->index;
  video_index_retain(index);
  bool reverse = play->decode_reverse;
  LeaveCriticalSection(&play->mutex);
  struct sub_index* active = sub_sources_at(&play->sub_sources, video_index_program(index),
                                            video_index_roster(index), pts, reverse);
  video_index_release(index);
  if (active == play->subs) return;
  sub_renderer_switch_source(play->sub_renderer);
  play->sub_fonts_loaded = 0;
  play->subs = active;
}
#endif

// Paint thread: draw the selected track's events at the visible frame's PTS.
// Matroska block timestamps and the video frames' timestamps are both the
// container's raw presentation times (video tracks carry no CodecDelay).
// The renderer's worker rasterizes events ahead of time; this only queues
// new events and composites ready rasters. An event whose raster is not
// ready appears in a later paint: the next frame's while playing; while
// paused the worker invalidates the window when the raster is ready.
static bool draw_subtitles(struct playback* play, HDC canvas, RECT box, const struct bitmap* frame) {
  int64_t pts = frame->timestamp_ns;
#ifdef WUFFS_VIEWER_AV1
  if (play->ordered_chapters) select_subtitle_source(play, &pts);
#endif
  if (!play->subs) return false;
  sub_index_lock(play->subs);
  // The renderer (its worker starts GDI+) starts with the first file that
  // has subtitles, not at launch.
  if (!play->sub_renderer && sub_index_track_count(play->subs)) {
    play->sub_renderer = sub_renderer_create();
  }
  if (!play->sub_renderer) {
    sub_index_unlock(play->subs);
    return false;
  }
  // The index keeps the attachment bytes until it is closed, after
  // subtitles_close has cleared the renderer's fonts.
  uint32_t fonts = sub_index_font_count(play->subs);
  while (play->sub_fonts_loaded < fonts) {
    size_t size = 0;
    const void* data = sub_index_font(play->subs, play->sub_fonts_loaded++, &size);
    // Both font entry points validate bytes on the subtitle worker.
    if (data) sub_renderer_add_font_borrowed(play->sub_renderer, data, size);
  }
  sub_renderer_set_notify(play->sub_renderer,
                          wants_forward_playback(play) ? NULL : play->window);
  int choice = play->sub_choice;
  if (choice == SUB_CHOICE_AUTO && sub_index_tracks_known(play->subs)) choice = automatic_subtitle(play);
  else if (choice >= 0) choice = sub_index_match_track(play->subs, play->sub_explicit);
  const struct sub_track* track = choice >= 0 ? sub_index_track(play->subs, (uint32_t)choice) : NULL;
  // Use the decoded picture, never a scaled preview or HDR overlay. Do
  // not infer non-square pixels from a rounded window size during resize.
  const bool anamorphic = !(frame->av1.i420 && frame->av1.missing) &&
      frame->render_width && frame->render_height &&
      (uint64_t)frame->width * frame->render_height != (uint64_t)frame->height * frame->render_width;
  bool drawn = track && sub_renderer_draw_video(play->sub_renderer, canvas, box, track, pts,
      anamorphic ? frame->width : 0, anamorphic ? frame->height : 0) > 0;
  sub_index_unlock(play->subs);
  return drawn;
}
#endif

static void cancel_video_click(struct playback* play) {
  if (play->video_click_pending) {
    KillTimer(play->window, VIDEO_CLICK_TIMER);
    play->video_click_pending = false;
  }
  play->video_click_pressed = false;
}

static bool media_open(struct playback* play, const wchar_t* path) {
  size_t path_length = path ? wcslen(path) : 0;
  if (!path_length || path_length >= MAX_MEDIA_PATH) return false;
  cancel_video_click(play);
#ifdef WUFFS_VIEWER_SUBTITLES
  subtitles_close(play);
#endif
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (!play->uncapped && !play->route) play->route = audio_route_watch();
  play->routed_audio = audio_route_state(play->route);
  play->route_handoff_wanted = false;
  play->route_handoff = false;
  play->route_handoff_started = false;
  play->audio_offset_ns = 0;
  play->audio_only = false;
  play->heard_audio = false;
  play->audio_note = NULL;
  play->audio_resume_pts = INT64_MIN;
  play->audio_loop_frames = 0;
  play->audio_osd_have_position = false;
  play->audio_osd_state = NULL;
  if (play->preview) {
    audio_preview_release(play->preview);
    play->preview = NULL;
  }
  if (play->audio) {
    report_audio(play);
    audio_output_release(play->audio);
    play->audio = NULL;
  }
#endif
  EnterCriticalSection(&play->mutex);
  struct video_index* old_index = play->index;
  play->index = NULL;
  struct video_seek_table* old_seek_table = play->seek_table;
  play->seek_table = NULL;
  if (path != play->path) wmemcpy(play->path, path, path_length + 1);
  play->filename = play->path;
  for (const wchar_t* c = play->path; *c; ++c) {
    if (*c == L'\\' || *c == L'/') play->filename = c + 1;
  }
  play->total = 0;
  play->count_known = false;
  play->seek_log_count = play->seek_log_next = 0;
  play->scan_done = false;
#ifdef WUFFS_VIEWER_AV1
  play->chapter_pending = play->ordered_chapters != CHAPTERS_OFF;
  play->chapter_warning = NULL;
  play->chapter_error = NULL;
#endif
  play->audio_extent_done = false;
  play->control_chapter_count = 0;
  play->have_audio_extent = false;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  play->choices = (struct audio_choices){0};
  play->choices_known = false;
  play->track_id = 0;
#endif
#ifdef WUFFS_VIEWER_FLAC_AUDIO
  play->flac_container = false;
#endif
#ifdef WUFFS_VIEWER_MP3_AUDIO
  play->mp3_container = false;
#endif
#ifdef WUFFS_VIEWER_OGG_AUDIO
  play->ogg_container = false;
#endif
#ifdef WUFFS_VIEWER_AAC_AUDIO
  play->adts_container = false;
#endif
  play->fractional_cadence = 0;
  play->video_timing = (struct vp9_video_timing){0};
  play->missing_video = false;
#ifdef WUFFS_VIEWER_MP4_AUDIO
  mp4_audio_reset_missing();
#endif
  InterlockedIncrement(&play->media_generation);
  reset_decoder_locked(play, 0, false);
  LeaveCriticalSection(&play->mutex);
  video_index_release(old_index);
  video_seek_release(old_seek_table);
  while (play->cached) free(take_cached(play, 0).pixels);
  free(play->visible.pixels);
  free(play->bgra.pixels);
  play->bgra = (struct bitmap){0};
  play->visible_warning = NULL;
  memset(&play->visible, 0, sizeof play->visible);
  play->paused = false;
  play->stop_cycle = play->looping ? 0 : 1;
  play->ended = false;
  play->end_wait = 0;
  play->clock_started = false;
  play->pending_step = false;
  play->audition_step = false;
  play->resume_after_step = false;
  play->step_key = 0;
  play->step_repeating = false;
  play->held_playback = false;
  play->stream_rate = SOURCE_AUDIO_RATE;
  play->target_stream_rate = SOURCE_AUDIO_RATE;
  play->display_slot_used = false;
  play->dxgi_refresh_used = false;
  play->resync_after_clock_change = false;
  play->first_picture_pending = !play->uncapped;
  play->first_picture_submitted_at = 0;
  play->wait_for_rate = play->match_refresh;
  play->stepped = false;
  play->reposition = false;
  play->resume_wait = false;
  // Every open fits the window to the new video (fit_to_video).
  play->fit_next = true;
  play->fps = 0;
  play->last_update = 0;
  play->frame_ms = 0;
  play->notice = NULL;
#ifdef WUFFS_VIEWER_SUBTITLES
  sub_sources_open(&play->sub_sources, play->path, play->window);
  play->subs = play->sub_sources.indexes[0];
#endif
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  play->initial_audio_pending = !play->wait_for_rate;
  if (play->initial_audio_pending) replace_audio(play, false);
#endif
  title_update(play);
  InvalidateRect(play->window, NULL, FALSE);
  return true;
}

static void pause_playback(struct playback* play, bool paused);

static void finish_frame_selection(struct playback* play) {
  if (play->pending_step) return;
  if (play->resume_after_step) {
    play->resume_after_step = false;
    pause_playback(play, false);
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play->paused && play->audition_step && play->visible.pixels) {
    int64_t first, end;
    EnterCriticalSection(&play->mutex);
    uint64_t shown = play->visible.index;
    bool found = absolute_frame(play, &shown) && play->index && video_index_frame_interval(
        play->index, shown, &first, &end);
    bool scan_done = play->scan_done;
    LeaveCriticalSection(&play->mutex);
    if (found && end > first) {
      struct audio_preview* preview = preview_audio(play);
      if (preview) audio_preview_slice(preview, first, end, 1);
    }
    if (found || scan_done) play->audition_step = false;
  }
#endif
}

static void go_to_frame(struct playback* play, uint64_t target, bool resume, bool audition) {
  pause_playback(play, true);
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play->preview) audio_preview_stop(play->preview);
#endif
  play->pending_step = false;
  play->resume_after_step = resume;
  play->audition_step = audition;
  EnterCriticalSection(&play->mutex);
  absolute_frame(play, &target);
  if (!play->reposition && play->ready && play->queue[play->first].index == target) {
    play->queue[play->first].presentation_ns = play->queue[play->first].timestamp_ns;
    show_queued(play);
  } else {
    unsigned slot = 0;
    while (slot < play->cached && play->history[slot].index != target) ++slot;
    if (slot < play->cached) {
      struct bitmap next = take_cached(play, slot);
      next.presentation_ns = next.timestamp_ns;
      show_frame(play, &next);
      free(next.pixels);
      play->reposition = true;
    } else {
      play->step_index = target;
      play->pending_step = true;
      play->reposition = false;
      reset_decoder_locked(play, target, false);
      play->decode_prime_reverse = !resume && !audition && target != 0;
    }
  }
  LeaveCriticalSection(&play->mutex);

  play->ended = false;
  play->end_wait = 0;
  play->stepped = true;
  play->fps = 0;
  play->last_update = 0;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  play->audio_seek = true;
#endif
  title_update(play);
  InvalidateRect(play->window, NULL, FALSE);
  finish_frame_selection(play);
}

static void step_frame(struct playback* play, int direction) {
  if (!play->paused || !play->visible.pixels) return;
  uint64_t current = play->pending_step ? play->step_index : play->visible.index;
  uint64_t target = current;
  EnterCriticalSection(&play->mutex);
  absolute_frame(play, &current);
  target = current;
  if (current >= PROVISIONAL_BASE) {
    // Relative to a seek by time: forward only past its anchor picture.
    bool known = direction > 0 || current > PROVISIONAL_BASE;
    // Back from the seek's own picture: the picture shown just before its
    // time is a seek by time too, planned and checked the same way.
    bool before = !known && !play->pending_step && play->seek_table &&
                  play->visible.timestamp_ns > play->seek_first_pts;
    if (before) play->anchor_ns = play->visible.timestamp_ns - 1;
    LeaveCriticalSection(&play->mutex);
    if (known) {
      go_to_frame(play, direction > 0 ? current + 1 : current - 1, false, true);
    } else if (before) {
      while (play->cached) free(take_cached(play, 0).pixels);
      play->new_anchor = true;
      play->reposition = true;
      go_to_frame(play, PROVISIONAL_BASE, false, true);
    } else {
      notice(play, L"Indexing video…");
    }
    return;
  }
  if (direction < 0 && current) {
    target = current - 1;
  } else if (direction > 0 && (!play->count_known || current + 1 < play->total)) {
    target = current + 1;
  } else if (play->looping && play->count_known && play->total) {
    target = direction < 0 ? play->total - 1 : 0;
  }
  bool single_wrap = play->looping && play->count_known && play->total == 1;
  LeaveCriticalSection(&play->mutex);
  if (target != current || single_wrap) go_to_frame(play, target, false, true);
}

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
static void retarget_handoff(struct playback* play) {
  if (play->audio) {
    report_audio(play);
    audio_output_release(play->audio);
    play->audio = NULL;
  }
  play->route_handoff = false;
  play->route_handoff_started = false;
  play->route_handoff_wanted = true;
}
#endif

static void pause_playback(struct playback* play, bool paused) {
  if (play->paused == paused || !play->path[0]) return;
  double now = now_seconds(play);
  play->paused = paused;
  if (paused) {
    play->pause_time = now;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    // Prepare pending audio again at the picture the pause keeps.
    if (play->route_handoff) retarget_handoff(play);
#endif
    // A pause abandons a pending resume. play->stepped stays set, so the next
    // resume prepares the clock again. Otherwise a pause that lands while the
    // audio route's resume waits would keep the caption at "Finding frame".
    play->resume_wait = false;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    if (play->audio) audio_output_pause(play->audio, true);
#endif
  } else if (play->stepped) {
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    if (play->preview) audio_preview_stop(play->preview);
#endif
    play->audition_step = false;
    if (!play->pending_step && (play->reposition || play->visible.cycle)) {
      EnterCriticalSection(&play->mutex);
      reset_decoder_locked(play, play->visible.index + 1, false);
      LeaveCriticalSection(&play->mutex);
      play->visible.cycle = 0;
      play->visible.presentation_ns = play->visible.timestamp_ns;
      play->stop_cycle = play->looping ? 0 : 1;
      play->reposition = false;
    }
    play->resume_wait = true;
  } else {
    if (play->clock_started) play->start_time += now - play->pause_time;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    if (play->audio) {
      // Audio waits for the decoder until it can start. Only an actual first
      // picture needs to hold it for display after that point.
      bool waiting_for_picture = play->first_picture_pending && play->visible.pixels &&
                                 IsWindowVisible(play->window) && !IsIconic(play->window);
      audio_output_pause(play->audio, waiting_for_picture);
    }
#endif
  }
  play->last_update = 0;
  play->fps = 0;
  play->end_wait = 0;
  title_update(play);
}

static void release_step_key(struct playback* play, bool tap) {
  if (!play->step_key) return;
  play->step_key = 0;
  bool repeated = play->step_repeating;
  play->step_repeating = false;
  if (!play->held_playback) {
    if (tap && !repeated) step_frame(play, play->step_direction);
    return;
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play->preview) audio_preview_stop(play->preview);
  play->audio_seek = true;
#endif
  play->held_playback = false;
  EnterCriticalSection(&play->mutex);
  InterlockedExchange(&play->canceled_decoder_generation, play->decoder_generation);
  WakeAllConditionVariable(&play->changed);
  LeaveCriticalSection(&play->mutex);
  play->paused = true;
  play->pause_time = now_seconds(play);
  play->stepped = true;
  play->reposition = true;
  play->clock_started = false;
  play->fps = 0;
  play->last_update = 0;
  title_update(play);
  InvalidateRect(play->window, NULL, FALSE);
}

static void begin_held_playback(struct playback* play) {
  if (!play->paused || !play->visible.pixels || play->pending_step) return;
  EnterCriticalSection(&play->mutex);
  int64_t first, end;
  uint64_t held_from = play->visible.index;
  if (!absolute_frame(play, &held_from) || !play->index ||
      !video_index_frame_interval(play->index, held_from, &first, &end)) {
    bool scan_done = play->scan_done;
    LeaveCriticalSection(&play->mutex);
    // Keep an already repeated key armed while the index arrives.
    // Key-up or loss of focus still cancels it immediately.
    if (scan_done) {
      release_step_key(play, false);
      notice(play, L"Indexed playback is unavailable for this file");
    }
    return;
  }
  play->held_first_ns = play->video_timing.first_pts_ns;
  play->held_last_ns = play->video_timing.end_pts_ns;
  if (!play->audio_extent_done) {
    LeaveCriticalSection(&play->mutex);
    return;
  }
  if (play->have_audio_extent) {
    play->held_first_ns = min(play->held_first_ns, play->audio_first_ns);
    play->held_last_ns = max(play->held_last_ns, play->audio_last_ns);
  }
  bool reverse = play->step_direction < 0;
  play->held_cursor_ns = reverse ? end : first;
  reset_decoder_locked(play, held_from, reverse);
  LeaveCriticalSection(&play->mutex);
  play->held_playback = true;
  play->held_started = false;
  play->held_clock_set = false;
  play->held_rate = preferred_stream_rate(play);
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  struct audio_preview* preview = preview_audio(play);
  if (preview) audio_preview_prime(preview, play->held_cursor_ns, play->step_direction,
      play->held_first_ns, play->held_last_ns, play->looping);
#endif
  play->audition_step = false;
  play->paused = false;
  play->ended = false;
  play->clock_started = false;
  play->fps = 0;
  play->last_update = 0;
  title_update(play);
}

static void advance_held_playback(struct playback* play, double now, bool can_present,
                                  uint32_t queued) {
  bool clock_was_set = play->held_clock_set;
  if (!play->held_started) {
    EnterCriticalSection(&play->mutex);
    bool ready = play->ready >= 2 || play->finished;
    bool failed = play->error != NULL;
    LeaveCriticalSection(&play->mutex);
    if (failed) {
      release_step_key(play, false);
      return;
    }
    if (!ready) return;
    play->held_started = true;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    struct audio_preview* preview = preview_audio(play);
    if (preview) audio_preview_run(preview, play->held_cursor_ns, play->step_direction,
        play->held_first_ns, play->held_last_ns, play->looping);
#endif
  }

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play->preview) {
    struct audio_preview_clock clock = audio_preview_clock(play->preview);
    if (clock.state == AUDIO_WAITING) {
      if (!clock.start_qpc_100ns) {
        play->resync_after_clock_change |= play->held_clock_set;
        return;
      }
      // The endpoint is already running. A composed flip may need to
      // leave before its matching sample reaches the speaker queue.
      play->held_rate = clock.stream_rate;
      play->start_time = (double)clock.start_qpc_100ns / 1e7;
      play->held_clock_set = true;
    }
    if (clock.state == AUDIO_CLOCK || clock.state == AUDIO_DRAINED) {
      if (clock.state == AUDIO_CLOCK) play->held_rate = clock.stream_rate;
      play->start_time = now - (double)clock.elapsed_ns * SOURCE_AUDIO_RATE /
                         play->held_rate / 1e9;
      play->held_clock_set = true;
    }
    if (clock.message) play->audio_note = clock.message;
  }
#endif
  if (!play->held_clock_set) {
    play->start_time = now;
    play->held_clock_set = true;
  }
  if (!clock_was_set) {
    // The preview clock just started at the held picture. A change of
    // display depth while paused belongs to the previous clock.
    play->resync_after_clock_change = false;
    title_update(play);
  }
  if (!can_present) return;
  struct refresh_deadline deadline = display_deadline(play, now, queued);
  bool resync = play->resync_after_clock_change && deadline.valid;
  double elapsed = (deadline.time - play->start_time) * 1e9 * play->held_rate / SOURCE_AUDIO_RATE;
  if (deadline.valid) elapsed += vp9_half_refresh_ns(play->display_rate, play->held_rate);
  double elapsed_now = (now - play->start_time) * 1e9 * play->held_rate / SOURCE_AUDIO_RATE;
  bool reverse = play->step_direction < 0;
  bool presented = false;
  bool unordered = false;
  EnterCriticalSection(&play->mutex);
  while (play->ready) {
    struct bitmap* next = &play->queue[play->first];
    if (next->cycle && !play->looping) break;
    if (!presented && !display_slot_available(play, now, next->index, deadline)) break;
    int64_t first, end;
    uint64_t due;
    if (!video_index_frame_interval(play->index, next->index, &first, &end) ||
        !vp9_directional_due(play->held_first_ns, play->held_last_ns, play->held_cursor_ns,
            reverse ? end : first, reverse, next->cycle, &due) ||
        due > INT64_MAX) {
      unordered = true;
      break;
    }
    if ((double)due > elapsed + 0.5) break;
    if (presented && (double)due > elapsed_now && !resync &&
        !source_above_display_rate(play, next->index)) break;
    next->presentation_ns = (int64_t)due;
    show_queued(play);
    play->frame_ms = (double)pts_interval(first, end) / 1e6;
    presented = true;
  }
  if (presented && (!vp9_renderer_is_d3d12(play->renderer) ||
      (resync && (double)play->visible.presentation_ns >= elapsed_now))) {
    play->resync_after_clock_change = false;
  }
  bool failed = play->error != NULL;
  LeaveCriticalSection(&play->mutex);
  if (failed || unordered) release_step_key(play, false);
  if (unordered) notice(play, L"Continuous stepping could not resolve the frame timestamps");
  if (presented || failed) {
    if (presented) used_display_slot(play, now, deadline);
    fit_to_video(play);
    InvalidateRect(play->window, NULL, FALSE);
  }
}

static bool wants_forward_playback(const struct playback* play) {
  return play->resume_after_step || (!play->paused && !play->ended);
}

// Before the index exists: show the picture at time and play on from it, as
// an indexed seek to that time would (video_seek_time).
static void seek_time_provisional(struct playback* play, int64_t time, bool resume) {
  EnterCriticalSection(&play->mutex);
  play->anchor_ns = time;
  LeaveCriticalSection(&play->mutex);
  // Pictures numbered from an earlier anchor must not stand in for these.
  play->new_anchor = true;
  while (play->cached) free(take_cached(play, 0).pixels);
  play->reposition = true;
  go_to_frame(play, PROVISIONAL_BASE, resume, false);
}

static void seek_position(struct playback* play, const struct vp9_seek_position* position,
                          bool resume) {
  uint64_t index = 0;
  EnterCriticalSection(&play->mutex);
  bool ready = play->index && play->video_timing.count;
  bool by_time = !ready && play->seek_table && !position->by_frame;
  int64_t seek_first = play->seek_first_pts;
  if (ready && position->by_frame) {
    index = min(position->frame, play->video_timing.count - 1);
  } else if (ready) {
    int64_t first = play->video_timing.first_pts_ns;
    int64_t time = first > INT64_MAX - position->time_ns ?
                   INT64_MAX : first + position->time_ns;
    ready = video_index_frame_at_time(play->index, time, &index);
  }
  bool scan_done = play->scan_done;
  LeaveCriticalSection(&play->mutex);
  if (ready) {
    go_to_frame(play, index, resume, false);
  } else if (by_time) {
    seek_time_provisional(play, seek_first > INT64_MAX - position->time_ns ?
                          INT64_MAX : seek_first + position->time_ns, resume);
  } else {
    notice(play, scan_done ? L"Indexed seeking is unavailable for this file" : L"Indexing video…");
    if (resume) {
      if (play->pending_step) play->resume_after_step = true;
      else pause_playback(play, false);
    }
  }
}

static int64_t seek_tenth_pts(int64_t first, int64_t end, unsigned tenth) {
  uint64_t span = pts_interval(first, end);
  uint64_t offset = (span / 10) * tenth + ((span % 10) * tenth) / 10;
  if (offset > INT64_MAX) {
    // Such a span must start below zero. Add the offset in two signed steps.
    first += INT64_MAX;
    offset -= INT64_MAX;
  }
  return first + (int64_t)offset;
}

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
static void seek_audio_pts(struct playback* play, int64_t pts, int64_t audio_first, int64_t audio_end) {
  if (play->ended) pause_playback(play, true);
  play->ended = false;
  play->end_wait = 0;
  play->clock_started = false;
  play->wait_for_rate = false;
  play->audio_resume_pts = pts;
  if (audio_route_state(play->route) == AUDIO_ROUTE_OPEN) {
    replace_audio_at(play, pts, true);
    if (play->audio) {
      audio_output_video_done(play->audio);
      play->audio_done = true;
      play->audio_resume_pts = INT64_MIN;
    }
  }
  play->audio_only = true;
  play->audio_osd_have_position = true;
  play->audio_osd_pts = pts;
  update_audio_osd(play, true, true, audio_first, audio_end, false, false);
  title_update(play);
  InvalidateRect(play->window, NULL, FALSE);
}
#endif

static void seek_tenth(struct playback* play, unsigned tenth) {
  if (!play->path[0]) return;
  release_step_key(play, false);
  uint64_t frame = 0;
  EnterCriticalSection(&play->mutex);
  bool ready = play->index && play->video_timing.count;
  if (ready && tenth) {
    // With a seek table, Info's Duration places the tenths before and after
    // the index alike, so a digit lands on the same picture either way.
    int64_t end = play->seek_table && play->seek_end_pts > play->video_timing.first_pts_ns ?
        play->seek_end_pts : play->video_timing.end_pts_ns;
    int64_t pts = seek_tenth_pts(play->video_timing.first_pts_ns, end, tenth);
    ready = video_index_frame_at_time(play->index, pts, &frame);
  }
  // Before the index, the file's Duration places the tenths.
  bool by_time = !ready && play->seek_table && !play->no_video &&
                 (!tenth || play->seek_end_pts > play->seek_first_pts);
  int64_t by_time_pts = !by_time ? 0 : !tenth ? play->seek_first_pts :
      seek_tenth_pts(play->seek_first_pts, play->seek_end_pts, tenth);
  bool scan_done = play->scan_done;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  bool audio_only = play->no_video && play->have_audio_extent;
  int64_t audio_first = play->audio_first_ns, audio_end = play->audio_last_ns;
  if (play->no_video && !play->audio_extent_done) scan_done = false;
#endif
  LeaveCriticalSection(&play->mutex);
  if (ready) {
    go_to_frame(play, frame, wants_forward_playback(play), false);
    return;
  }
  if (by_time) {
    seek_time_provisional(play, by_time_pts, wants_forward_playback(play));
    return;
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (audio_only) {
    seek_audio_pts(play, seek_tenth_pts(audio_first, audio_end, tenth), audio_first, audio_end);
    return;
  }
#endif
  notice(play, scan_done ? L"Indexed seeking is unavailable for this file" : L"Indexing video…");
}

static void seek_keyframe(struct playback* play, bool next) {
  if (!play->path[0]) return;
  release_step_key(play, false);
  uint64_t current = play->pending_step ? play->step_index : play->visible.index;
  uint64_t frame;
  EnterCriticalSection(&play->mutex);
  bool ready = play->index && play->video_timing.count && absolute_frame(play, &current);
  bool found = ready && video_index_adjacent_keyframe(play->index, current, next, &frame);
  if (found && !next && wants_forward_playback(play) && current) {
    uint64_t key, previous;
    bool on_key = video_index_adjacent_keyframe(play->index, current - 1, true, &key) &&
                  key == current;
    if (!on_key && video_index_adjacent_keyframe(play->index, frame, false, &previous))
      frame = previous;
  }
  // Before the index, the Cues are the keyframe table: a seek by time to the
  // adjacent Cue point, planned and checked as any seek by time.
  int64_t cue = 0;
  bool by_cue = !ready && play->seek_table && !play->no_video && !play->pending_step &&
                play->visible.pixels &&
                video_seek_adjacent_cue(play->seek_table, play->visible.timestamp_ns, next, &cue);
  if (by_cue && !next && wants_forward_playback(play) && play->visible.timestamp_ns > INT64_MIN) {
    int64_t key, previous;
    bool on_key = video_seek_adjacent_cue(play->seek_table, play->visible.timestamp_ns - 1,
                                        true, &key) && key == play->visible.timestamp_ns;
    if (!on_key && video_seek_adjacent_cue(play->seek_table, cue, false, &previous))
      cue = previous;
  }
  bool scan_done = play->scan_done;
  LeaveCriticalSection(&play->mutex);
  if (found) {
    go_to_frame(play, frame, wants_forward_playback(play), false);
  } else if (by_cue) {
    seek_time_provisional(play, cue, wants_forward_playback(play));
  } else if (!ready) {
    notice(play, scan_done ? L"Indexed seeking is unavailable for this file" : L"Indexing video…");
  }
}

static void go_to_position(struct playback* play) {
  if (!play->path[0]) return;
  release_step_key(play, false);
  bool resume = wants_forward_playback(play);
  play->resume_after_step = false;
  if (resume) pause_playback(play, true);
  struct vp9_seek_position position;
  uint64_t shown = play->visible.index;
  EnterCriticalSection(&play->mutex);
  if (!absolute_frame(play, &shown)) shown = UINT64_MAX;  // Unknown until indexed.
  LeaveCriticalSection(&play->mutex);
  if (vp9_choose_seek_position(play->window, shown, &position)) {
    seek_position(play, &position, resume);
  } else if (resume) {
    if (play->pending_step) play->resume_after_step = true;
    else pause_playback(play, false);
  }
}

static void toggle_refresh_match(struct playback* play) {
  if (play->uncapped) return;
  release_step_key(play, false);
  play->match_refresh = !play->match_refresh;
  CheckMenuItem(GetSystemMenu(play->window, FALSE), MATCH_REFRESH,
                MF_BYCOMMAND | (play->match_refresh ? MF_CHECKED : MF_UNCHECKED));
  unsigned rate = preferred_stream_rate(play);
  if (!play->visible.pixels && play->path[0]) {
    bool waiting = play->wait_for_rate;
    play->wait_for_rate = play->match_refresh;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    if (play->wait_for_rate && play->audio) audio_output_pause(play->audio, true);
    if (waiting && !play->wait_for_rate) replace_audio(play, false);
#else
    (void)waiting;
#endif
  }
  if (play->visible.pixels && !play->pending_step && !play->resume_wait &&
      rate != play->target_stream_rate) {
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    if (play->preview) {
      audio_preview_release(play->preview);
      play->preview = NULL;
    }
#endif
#ifndef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    play->stream_rate = rate;
    play->target_stream_rate = rate;
#endif
    go_to_frame(play, play->visible.index, wants_forward_playback(play), false);
  }
  notice(play, !play->match_refresh ? L"Source speed" :
      rate == MATCHED_AUDIO_RATE ? L"Refresh matching enabled · 1001/1000 speed" :
                                  L"Refresh matching enabled · source speed on this display");
}

static void replay_media(struct playback* play) {
  EnterCriticalSection(&play->mutex);
  reset_decoder_locked(play, 0, false);
  LeaveCriticalSection(&play->mutex);
  free(play->visible.pixels);
  play->bgra.width = 0;
  play->visible = (struct bitmap){0};
  play->first_picture_pending = !play->uncapped;
  play->first_picture_submitted_at = 0;
  play->clock_started = false;
  play->stop_cycle = play->looping ? 0 : 1;
  play->ended = false;
  play->stepped = false;
  play->pending_step = false;
  play->reposition = false;
  play->resume_wait = false;
  play->end_wait = 0;
  play->fps = 0;
  play->last_update = 0;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  play->audio_osd_have_position = false;
  play->audio_osd_state = NULL;
  replace_audio(play, false);
#endif
}

static void toggle_loop(struct playback* play) {
  release_step_key(play, false);
  play->looping = !play->looping;
  play->stop_cycle = play->looping ? 0 : play->visible.cycle + 1;
  bool has_media = play->visible.pixels != NULL;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  // Future audio has not committed any samples. Do not let its planned
  // cycle postpone Loop-off past the pass the user is watching.
  if (!play->looping && play->route_handoff && !play->route_handoff_started &&
      play->audio && play->audio_offset_cycles > play->visible.cycle)
    retarget_handoff(play);
  if (play->audio) audio_output_set_loop(play->audio, play->looping);
  has_media = has_media || play->audio_only;
#endif
  if (play->looping && play->ended && has_media) replay_media(play);
  title_update(play);
  notice(play, play->looping ? L"Loop on" : L"Loop off");
}

static void finish_first_picture(struct playback* play, double now) {
  if (!play->first_picture_pending || !play->visible.pixels) return;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  // Hold the first picture, for up to a second after it reached the screen,
  // until the default audio route is known. Otherwise a silent clock starts,
  // and a route that opens moments later re-primes playback from the next
  // picture: the decoder restarts, and nothing new is painted until audio is
  // ready again (up to 0.75 s on H.264). The tick finishes it once it is known.
  if (!play->uncapped && play->route && play->routed_audio == AUDIO_ROUTE_PENDING &&
      play->first_picture_submitted_at > 0 && now - play->first_picture_submitted_at < 1.0)
    return;
#endif
  play->first_picture_pending = false;
  if (!play->clock_started) {
    play->clock_started = true;
    play->start_pts = play->visible.timestamp_ns;
    play->start_time = now;
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play->audio && !play->paused && play->audio_origin) {
    // At a cold start the endpoint clock may stay at zero for an entire
    // engine period. Give it the measured refresh grid before releasing it.
    if (play->first_picture_submitted_at > 0 && next_native_refresh(play, now).valid) {
      // The flip queue can drain as the endpoint starts, but a composed
      // swap chain still takes another refresh. Infer its depth using
      // two submissions and one accepted display report, even if sparse.
      uint32_t last = play->submitted_present, prev = last - 1;
      unsigned a = prev % RECENT_PRESENTS, b = last % RECENT_PRESENTS;
      if (play->feedback_chain == play->submitted_chain && play->displayed_present &&
          play->submit_id[a] == prev && play->submit_id[b] == last &&
          play->submit_qpc[a] / play->counter_frequency >= play->first_picture_submitted_at) {
        double sync = (double)play->display_sync_qpc / play->counter_frequency;
        int32_t count = (int32_t)(last - play->displayed_present -
                                    (play->display_sync_refresh - play->displayed_refresh));
        play->display_queue_delay = vp9_preroll_lead(play->display_rate, count,
            play->submit_qpc[a] / play->counter_frequency - sync,
            play->submit_qpc[b] / play->counter_frequency - sync);
        play->matching_delay_samples = 0;
      }
      audio_output_start_grid(play->audio, (double)play->display_sync_qpc * 1e7 / play->counter_frequency,
                              1e7 * play->display_rate.denominator / play->display_rate.numerator);
    }
    audio_output_pause(play->audio, false);
  }
#endif
}

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
static bool update_routed_audio(struct playback* play, double now) {
  if (play->uncapped) return false;
  enum audio_route_state route = audio_route_state(play->route);
  if (route == AUDIO_ROUTE_OPEN) audio_route_follow(play->route, play->audio, play->preview);
  if (route == play->routed_audio) return false;
  play->routed_audio = route;
  if (play->diagnose)
    fprintf(stderr, "vp9viewer: audio route %s.\n", route == AUDIO_ROUTE_OPEN ? "available" :
            route == AUDIO_ROUTE_MUTED ? "muted" : "unavailable");

  if (route != AUDIO_ROUTE_OPEN) {
    if (play->audio) {
      struct audio_clock clock = audio_output_clock(play->audio);
      if (!play->held_playback && clock.have_timestamp) {
        if (play->visible.pixels && !play->paused) {
          play->start_pts = clock.timestamp_ns + play->audio_offset_ns;
          play->start_time = now;
          play->clock_started = true;
        } else if (!play->visible.pixels) {
          EnterCriticalSection(&play->mutex);
          int64_t first = play->audio_first_ns, last = play->audio_last_ns;
          bool known = play->have_audio_extent;
          LeaveCriticalSection(&play->mutex);
          uint64_t span = pts_interval(first, last);
          if (known && span && span <= INT64_MAX)
            play->audio_resume_pts = first + (int64_t)(pts_interval(first, clock.timestamp_ns) % span);
        }
      } else if (!play->held_playback && !play->paused && play->heard_audio && play->visible.pixels) {
        // The device can disappear before the probe sees the route change.
        play->start_pts = play->visible.presentation_ns;
        play->start_time = now;
        play->clock_started = true;
      }
      report_audio(play);
      audio_output_release(play->audio);
      play->audio = NULL;
    }
    play->route_handoff = false;
    play->route_handoff_wanted = false;
    if (play->preview) {
      audio_preview_release(play->preview);
      play->preview = NULL;
    }
    play->audio_note = NULL;
    return true;
  }

  if (play->wait_for_rate || play->ended || play->audio) return true;
  if (play->held_playback) {
    // Re-prime from the picture currently held on screen, preserving direction.
    play->paused = true;
    begin_held_playback(play);
  } else if (!play->visible.pixels || play->first_picture_pending) {
    replace_audio_at(play, play->audio_resume_pts, play->audio_resume_pts != INT64_MIN);
    play->audio_resume_pts = INT64_MIN;
  } else {
    play->route_handoff_wanted = true;
  }
  return true;
}

// The old way to bring audio in, kept for what route_handoff_step cannot
// map: seek and resume. This prepares exact PCM from the visible picture,
// but restarts the decoder and keeps video there until the audio clock is ready.
static void reprime_from_visible(struct playback* play) {
  play->stepped = true;
  play->reposition = true;
  play->audio_seek = true;
  if (!play->paused && !play->resume_wait) {
    pause_playback(play, true);
    pause_playback(play, false);
  }
}

// The choice belongs to the open file. Workers keep their own track ID
// until torn down. In particular a preview queued on the old track cannot
// complete into the next track's PCM buffer.
static void cycle_audio(struct playback* play) {
  if (!play->path[0]) return;
  EnterCriticalSection(&play->mutex);
  bool known = play->choices_known;
  unsigned count = play->choices.count;
  if (!count) {
    LeaveCriticalSection(&play->mutex);
    notice(play, known ? L"No alternate audio tracks" : L"Audio: reading tracks…");
    return;
  }
  unsigned next = (play->choices.selected + 1) % count;
  struct audio_choice choice = play->choices.tracks[next];
  bool audio_only = play->audio_only || play->no_video;
  int64_t pts = play->audio_resume_pts;
  if (count > 1) {
    if (audio_only && play->audio_osd_have_position) {
      pts = play->audio_osd_pts;
      uint64_t span = pts_interval(play->audio_first_ns, play->audio_last_ns);
      if (play->have_audio_extent && span && span <= INT64_MAX) {
        pts = play->audio_first_ns + (int64_t)(pts_interval(play->audio_first_ns, pts) % span);
      }
    }
    play->choices.selected = next;
    play->track_id = choice.id;
    play->audio_extent_done = play->have_audio_extent = false;
    InterlockedIncrement(&play->track_generation);
    WakeAllConditionVariable(&play->changed);
  }
  LeaveCriticalSection(&play->mutex);

  if (count > 1) {
    release_step_key(play, false);
    if (play->preview) {
      audio_preview_release(play->preview);
      play->preview = NULL;
    }
    if (play->audio) {
      report_audio(play);
      audio_output_release(play->audio);
      play->audio = NULL;
    }
    play->route_handoff = play->route_handoff_wanted = play->route_handoff_started = false;
    play->heard_audio = false;
    play->audio_note = NULL;
    play->audio_loop_frames = 0;
    if (!play->ended && !play->wait_for_rate) {
      if (play->pending_step) {
        play->audio_seek = true;  // Resume from the seek's destination.
      } else if (play->visible.pixels) {
        reprime_from_visible(play);
      } else {
        play->audio_resume_pts = audio_only ? pts : INT64_MIN;
        replace_audio_at(play, play->audio_resume_pts, play->audio_resume_pts != INT64_MIN);
        if (play->audio) {
          play->audio_resume_pts = INT64_MIN;
          if (audio_only) {
            audio_output_video_done(play->audio);
            play->audio_origin = play->audio_done = true;
          }
        }
        play->audio_only = audio_only;
      }
    }
#ifdef WUFFS_VIEWER_SUBTITLES
    if (play->sub_choice == SUB_CHOICE_AUTO && play->sub_renderer)
      sub_renderer_reset(play->sub_renderer);
#endif
    title_update(play);
  }
  const wchar_t* language = L"";
#ifdef WUFFS_VIEWER_SUBTITLES
  wchar_t code[40];
  language = language_label(choice.language, code, sizeof code / sizeof *code);
#endif
  swprintf(play->audio_notice, sizeof play->audio_notice / sizeof *play->audio_notice,
           L"Audio: %u/%u%ls%ls (%ls)", next + 1, count, language[0] ? L" " : L"", language,
           choice.codec);
  notice(play, play->audio_notice);
  if (play->diagnose)
    fprintf(stderr, "vp9viewer: selected audio track %llu (%u/%u).\n",
            (unsigned long long)choice.id, next + 1, count);
}

// The audio clock offset for a session started in loop cycle `cycle`: the
// loop period the pictures were placed with. Before any audio session has
// reported its period, that is the silent period span_ns (see advance), and
// the new session uses it in frames until it reports its own.
static bool cycle_offset(struct playback* play, uint64_t cycle, uint64_t span_ns, int64_t* offset) {
  int64_t presentation;
  if (!cycle) {
    *offset = 0;
    return true;
  }
  if (!vp9_loop_presentation(0, cycle, play->audio_loop_frames, span_ns, &presentation)) return false;
  *offset = presentation;
  return true;
}

// Move the wall clock's anchor to `at` at the current rate, so a new rate
// continues it from there instead of rescaling the time already played.
static void anchor_wall_clock(struct playback* play, double at) {
  if (!play->clock_started) return;
  play->start_pts = (int64_t)((double)play->start_pts +
      (at - play->start_time) * 1e9 * play->stream_rate / SOURCE_AUDIO_RATE);
  play->start_time = at;
}

// A long edition can exceed UINT64_MAX / 48000 nanoseconds. Split the
// product before scaling. Ordinary audio has a nearest-sample extent.
// Ordered audio always owns every sample instant preceding its end.
static uint64_t estimated_loop_frames(uint64_t ns, bool ordered) {
  uint64_t bias = ordered ? 999999999 : 500000000;
  return (ns / 1000000000) * SOURCE_AUDIO_RATE +
      ((ns % 1000000000) * SOURCE_AUDIO_RATE + bias) / 1000000000;
}

// replace_audio_at for a route handoff: the new session's stream rate must
// not move the wall clock video plays on, and the loop period is the file's.
static void handoff_audio_at(struct playback* play, int64_t pts, double now, uint64_t span_ns) {
  anchor_wall_clock(play, play->paused ? play->pause_time : now);
  uint64_t frames = play->audio_loop_frames;
  if (!frames) {
    bool ordered = false;
#ifdef WUFFS_VIEWER_AV1
    EnterCriticalSection(&play->mutex);
    ordered = video_index_program(play->index) != NULL;
    LeaveCriticalSection(&play->mutex);
#endif
    frames = estimated_loop_frames(span_ns, ordered);
  }
  replace_audio_session(play, pts, true, play->route_handoff);
  play->audio_loop_frames = frames;
}

// Bring in audio for a route that opened after the first picture, without
// touching the decoder or the paint schedule.
static void route_handoff_step(struct playback* play, double now, const struct vp9_video_timing* timing,
                               uint64_t span_ns) {
  int64_t offset;
  if (play->route_handoff_wanted) {
    play->route_handoff_wanted = false;
    if (play->audio || play->routed_audio != AUDIO_ROUTE_OPEN || play->wait_for_rate || play->ended ||
        !play->visible.pixels)
      return;
    if (play->resume_wait || !cycle_offset(play, play->visible.cycle, span_ns, &offset)) {
      reprime_from_visible(play);
      return;
    }
    if (play->paused || !play->clock_started) {
      // Prepared at the picture on screen: paused, resuming starts both;
      // otherwise video waits for this clock as it does after a seek.
      handoff_audio_at(play, play->visible.timestamp_ns, now, span_ns);
      play->audio_offset_ns = offset;
      play->audio_offset_cycles = play->visible.cycle;
      return;
    }
    play->route_handoff = true;
    play->route_handoff_started = false;
    play->route_handoff_ns = INT64_MIN;
    play->route_handoff_lead = 0.5;
  }
  if (!play->route_handoff) return;
  double media = (double)play->start_pts +
      (now - play->start_time) * 1e9 * play->stream_rate / SOURCE_AUDIO_RATE;
  if (play->route_handoff_started) {
    struct audio_clock clock = audio_output_clock(play->audio);
    if (clock.state != AUDIO_WAITING) {
      play->route_handoff = false;
      play->resync_after_clock_change = true;
    }
    return;
  }
  if (play->audio) {
    // A video-only source cannot prime an endpoint. Keep the existing
    // wall clock and avoid reopening it at every later handoff deadline.
    if (audio_output_no_track(play->audio)) {
      audio_output_release(play->audio);
      play->audio = NULL;
      play->route_handoff = false;
      return;
    }
    // Start early by the endpoint's latency and a little more: its clock
    // counts what has been played, and a clock ahead of video costs at most
    // one picture, while one behind would hold the picture.
    struct audio_metrics metrics;
    double latency = audio_output_metrics(play->audio, &metrics) ? metrics.stream_latency_100ns * 1e-7 : 0;
    if (media + (latency + 0.015) * 1e9 < (double)play->route_handoff_ns) return;
  }
  if (play->audio && audio_output_primed(play->audio)) {
    audio_output_pause(play->audio, false);
    play->route_handoff_started = true;
    return;
  }
  if (play->audio) {
    // Not ready in time, as a waking Bluetooth device can be: aim further ahead.
    report_audio(play);
    audio_output_release(play->audio);
    play->audio = NULL;
    play->route_handoff_lead = min(play->route_handoff_lead * 2, 4.0);
  }
  double future = media + play->route_handoff_lead * 1e9;
  uint64_t cycle = play->visible.cycle;
  if (!(future >= (double)INT64_MIN && future < -(double)INT64_MIN) ||
      !cycle_offset(play, cycle, span_ns, &offset) || (int64_t)future < INT64_MIN + offset) {
    play->route_handoff = false;
    reprime_from_visible(play);
    return;
  }
  int64_t target = (int64_t)future;
  int64_t pts = target - offset;
  if (timing->end_pts_ns > timing->first_pts_ns && pts >= timing->end_pts_ns) {
    // A 500 ms lead spans more than two passes of a 200 ms clip. A
    // waking endpoint can raise that lead to four seconds. Locate the
    // target directly instead of retrying the next pass on every tick.
    if (!play->looping) {
      // There is no future pass. Start at the current picture as on
      // resume, keeping the decoder and the user's final cycle intact.
      play->route_handoff = false;
      handoff_audio_at(play, play->visible.timestamp_ns, now, span_ns);
      play->audio_offset_ns = offset;
      play->audio_offset_cycles = cycle;
      return;
    }
    if (!vp9_loop_locate(timing->first_pts_ns, target, play->audio_loop_frames,
                         span_ns, &cycle, &offset)) {
      play->route_handoff = false;
      reprime_from_visible(play);
      return;
    }
    pts = target - offset;
    if (pts >= timing->end_pts_ns) return;  // Between video passes.
  }
  double lead = play->route_handoff_lead;
  handoff_audio_at(play, pts, now, span_ns);
  if (!play->audio) return;
  play->route_handoff = true;
  play->route_handoff_started = false;
  play->route_handoff_ns = target;
  play->route_handoff_lead = lead;
  play->audio_offset_ns = offset;
  play->audio_offset_cycles = cycle;
}
#endif

#include "avsync.inc"
#include "video-catchup.inc"

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
// The endpoint primes with silence after display preroll. If the composed
// queue drains here, the first moving flip can switch to independent mode
// one refresh ahead of our estimate. Keep sampling the actual pipeline
// with the still picture until the first media deadline. A due picture
// always gets first refusal, and each repeat consumes a real display slot.
static bool bridge_audio_preroll(struct playback* play, double now,
                                 struct refresh_deadline deadline) {
  if (!deadline.valid || !play->display_queue_delay || !play->audio_origin ||
      play->heard_audio || !play->visible.pixels || play->visible.index ||
      play->visible.cycle || play->first_picture_pending || play->paused ||
      play->ended || play->uncapped || play->resume_wait || play->route_handoff ||
      !vp9_renderer_is_d3d12(play->renderer) ||
      !display_slot_available(play, now, 0, deadline)) return false;
  used_display_slot(play, now, deadline);
  return true;
}
#endif

static void advance(struct playback* play) {
  double now = now_seconds(play);
  bool redraw = false;
  bool retry_picture = play->uncapped && play->paint_waiting;
  if (!play->display_power_off) poll_display_feedback(play);
  bool needs_display = !play->display_power_off && (play->show_on_first_media ||
                       (IsWindowVisible(play->window) && !IsIconic(play->window)));
  bool can_present = !needs_display || vp9_renderer_ready(play->renderer);
  bool renderer_ready = can_present;
  uint32_t display_queue = 0;
  if (needs_display && can_present) {
    double wait_until;
    display_queue = queued_presents(play, now, &wait_until);
    if (wait_until) can_present = false;
  }
  // Bind the new chain at the next normal picture, not with a duplicate
  // of the current GDI frame that would occupy the next refresh.
  if (needs_display && play->visible.pixels && vp9_renderer_retry_due(play->renderer) &&
      (vp9_renderer_is_d3d12(play->renderer) || play->paused || play->ended)) redraw = true;
  if (play->paint_waiting && can_present && needs_display) {
    play->paint_waiting = false;
    redraw = true;
  }
  if (play->notice && now >= play->notice_until) {
    play->notice = NULL;
    redraw = true;
  }
  if (!play->path[0]) {
    if (redraw) InvalidateRect(play->window, NULL, FALSE);
    return;
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  redraw |= update_routed_audio(play, now);
#endif
  EnterCriticalSection(&play->mutex);
  bool reseek = play->reseek_index;
  uint64_t reseek_frame = 0;
  bool audition = false;
  if (reseek) {
    play->reseek_index = false;
    if (play->pending_step) {
      // The provisional decoder may still be planning the seek. Do not
      // wait for it or use the previous picture's timestamp.
      reseek_frame = play->step_index;
      reseek = reseek_frame >= PROVISIONAL_BASE && absolute_frame(play, &reseek_frame);
      audition = play->audition_step;
    } else {
      // Playback may have advanced since the request. Follow the picture
      // on screen unless it is the anchor itself (use the requested time).
      reseek = play->visible.pixels && play->visible.index >= PROVISIONAL_BASE &&
          video_index_frame_at_time(play->index, play->visible.index == PROVISIONAL_BASE ?
              play->anchor_ns : play->visible.timestamp_ns, &reseek_frame);
    }
  }
  LeaveCriticalSection(&play->mutex);
  if (reseek) {
    go_to_frame(play, reseek_frame, wants_forward_playback(play), audition);
    fprintf(stderr, "vp9viewer: requested indexed replacement.\n");
    fflush(stderr);
  }
  if (play->display_recheck && !play->sizing && !play->held_playback &&
      !play->pending_step && !play->resume_wait) {
    play->display_recheck = false;
    unsigned rate = preferred_stream_rate(play);
    if (play->visible.pixels && rate != play->target_stream_rate) {
      // The hidden window can learn its display after indexing has
      // already selected source speed. During initial pre-roll there is
      // no running timeline to seek. Reuse the normal startup rate path.
      if (play->first_picture_pending && !play->paused && !play->stepped) {
        play->wait_for_rate = true;
      } else {
#ifndef WUFFS_VP9_VIEWER_NATIVE_AUDIO
        play->stream_rate = rate;
        play->target_stream_rate = rate;
#endif
        go_to_frame(play, play->visible.index, wants_forward_playback(play), false);
      }
    }
  }
  if (play->step_repeating && !play->held_playback)
    begin_held_playback(play);
  if (play->held_playback) {
    advance_held_playback(play, now, can_present, display_queue);
    if (redraw) InvalidateRect(play->window, NULL, FALSE);
    return;
  }

  bool resume = false;
  bool selected = false;
  EnterCriticalSection(&play->mutex);
  bool primed = play->uncapped || play->paused ||
      play->ready >= play->prime_count || play->producer_waiting || play->finished || play->completed_cycles;
  if (!play->visible.pixels && !play->pending_step && play->ready && primed) {
    play->queue[play->first].presentation_ns = play->queue[play->first].timestamp_ns;
    show_queued(play);
    selected = true;
    redraw = true;
  }
  if (play->pending_step && play->ready && !play->queue[play->first].cycle &&
      play->queue[play->first].index == play->step_index) {
    play->queue[play->first].presentation_ns = play->queue[play->first].timestamp_ns;
    show_queued(play);
    selected = true;
    play->pending_step = false;
    redraw = true;
  }
  if (play->pending_step && (play->completed_cycles || (play->finished && !play->ready))) {
    play->pending_step = false;
    play->audition_step = false;
    redraw = true;
  }
  if (play->resume_wait && !play->paused && !play->pending_step && (play->ready || play->finished)) {
    play->resume_wait = false;
    play->stepped = false;
    resume = play->visible.pixels != NULL;
    play->clock_started = resume;
    play->start_pts = play->visible.timestamp_ns;
    play->start_time = now;
  }
  if (play->count_known != play->painted_count || play->error != play->painted_error) {
    redraw = true;
  }
  bool decoder_finished = play->finished;
  bool no_video = play->no_video;
  const char* warning = play->video_warning;
  bool scan_done = play->scan_done;
  const char* chapter_warning = play->chapter_warning;
  play->chapter_warning = NULL;
  struct vp9_video_timing timing = play->video_timing;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  bool chapter_ready = !play->chapter_pending && !play->chapter_error;
  bool audio_extent_done = play->audio_extent_done;
  bool have_audio_extent = play->have_audio_extent;
  int64_t first_audio_pts = play->audio_first_ns, last_audio_pts = play->audio_last_ns;
  bool audio_drained = false;
#endif
  LeaveCriticalSection(&play->mutex);
  if (chapter_warning) {
    notice(play, L"Ordered chapters unavailable. Playing the original file.");
    if (play->diagnose) fprintf(stderr, "vp9viewer: ordered edition skipped: %s\n", chapter_warning);
  }
#if defined(WUFFS_VIEWER_SUBTITLES) && defined(WUFFS_VIEWER_AV1)
  if (play->ordered_chapters && scan_done && !play->sub_prefetched) {
    int64_t first_pts = 0;
    play->sub_prefetched = true;
    select_subtitle_source(play, &first_pts);
  }
#endif
  if (play->visible_warning != warning) {
    play->visible_warning = warning;
    if (warning && play->diagnose) fprintf(stderr, "vp9viewer: %s\n", warning);
    redraw = true;
  }
  if (play->show_on_first_media && (play->visible.pixels || decoder_finished)) {
    fit_to_video(play);
    play->show_on_first_media = false;
    show_viewer(play->window);
  }
  if (play->wait_for_rate) {
    if (!scan_done) return;
    play->wait_for_rate = false;
    play->stream_rate = preferred_stream_rate(play);
    play->target_stream_rate = play->stream_rate;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    replace_audio(play, false);
#endif
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play->initial_audio_pending && chapter_ready) replace_audio(play, false);
#endif
  finish_frame_selection(play);
  if (!needs_display) {
    finish_first_picture(play, now);
  } else if (play->first_picture_pending && play->first_picture_submitted_at > 0) {
    // Keep the first picture on screen while the driver establishes regular
    // presentation. An unavailable or stalled display must not hold audio forever.
    if (vp9_preroll_complete(vp9_renderer_prerolled(play->renderer), can_present,
                             now - play->first_picture_submitted_at)) {
      finish_first_picture(play, now);
    } else if (can_present) {
      redraw = true;
    }
  }
  bool waiting_for_picture = play->first_picture_pending && play->visible.pixels;

  bool waiting_for_audio = false;
  bool audio_clock = false;
  double scheduled_origin = 0;
  int64_t audio_pts = 0;
  uint64_t audio_frames_per_cycle = 0;
  uint64_t stop_cycle = play->stop_cycle;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  {
    // The loop period the silent clock places pictures with (as below).
    uint64_t span_ns = pts_interval(timing.first_pts_ns, timing.end_pts_ns);
    if (have_audio_extent && span_ns)
      span_ns = pts_interval(min(first_audio_pts, timing.first_pts_ns), max(last_audio_pts, timing.end_pts_ns));
    route_handoff_step(play, now, &timing, span_ns);
  }
  if (resume && play->audio_seek) {
    replace_audio(play, true);
  }
  if (play->audio) {
    unsigned actual_rate = audio_output_stream_rate(play->audio);
    if (actual_rate && actual_rate != play->stream_rate) {
      if (play->route_handoff) anchor_wall_clock(play, now);
      play->stream_rate = actual_rate;
      if (play->match_refresh && actual_rate != play->target_stream_rate) {
        notice(play, L"Audio endpoint selected source speed");
      }
    }
    if (!play->audio_origin) {
      if (play->visible.pixels) {
        // Prepare the endpoint concurrently with the first fitted picture.
        // Keep the stream paused until the window accepts that submission.
        if (waiting_for_picture) audio_output_pause(play->audio, true);
        audio_output_video_start(play->audio, play->visible.timestamp_ns);
        play->audio_origin = true;
      } else if (decoder_finished && !play->visible.pixels) {
        audio_output_video_done(play->audio);
        play->audio_origin = true;
        play->audio_done = true;
      }
    }
    if (play->audio_origin && !play->audio_done) {
      if (timing.end_pts_ns > timing.first_pts_ns) {
        audio_output_video_timing(play->audio, timing.first_pts_ns, timing.end_pts_ns);
        play->audio_done = true;
      } else if (scan_done || decoder_finished) {
        audio_output_video_done(play->audio);
        play->audio_done = true;
      }
    }
    struct audio_clock clock = audio_output_clock(play->audio);
    uint64_t frames = audio_output_loop_frames(play->audio);
    if (frames) play->audio_loop_frames = frames;
    audio_frames_per_cycle = play->audio_loop_frames;
    if (stop_cycle) {
      uint64_t audio_stop = audio_output_stop_cycle(play->audio);
      if (audio_stop) audio_stop += play->audio_offset_cycles;
      if (audio_stop > stop_cycle) stop_cycle = audio_stop;
    }
    waiting_for_audio = clock.state == AUDIO_WAITING;
    audio_clock = clock.state == AUDIO_CLOCK;
    audio_pts = clock.timestamp_ns + play->audio_offset_ns;
    if (waiting_for_audio && clock.sample_qpc_100ns && !play->route_handoff) {
      scheduled_origin = clock.sample_qpc_100ns / 1e7;
      audio_pts = clock.sample_media_ns + play->audio_offset_ns;
    }
    if (play->route_handoff) {
      // Video keeps the wall clock until the new audio clock runs.
      waiting_for_audio = audio_clock = false;
      clock.have_timestamp = false;
    }
    audio_drained = clock.state == AUDIO_DRAINED;
    if (!play->visible.pixels && no_video && clock.have_timestamp &&
        (!play->paused || !play->audio_osd_have_position)) {
      play->audio_osd_have_position = true;
      play->audio_osd_pts = audio_pts;
    }
    play->resync_after_clock_change |= waiting_for_audio && play->heard_audio;
    play->heard_audio |= clock.have_timestamp;
    if (no_video && play->heard_audio && !play->audio_only) {
      play->audio_only = true;
      redraw = true;
    }
    if (!play->paused && !audio_clock && clock.have_timestamp && !play->audio_handoff) {
      play->audio_handoff = true;
      play->clock_started = true;
      play->start_pts = audio_pts;
      play->start_time = now;
    }
    if (clock.message && clock.message != play->audio_note) {
      play->audio_note = clock.message;
      fprintf(stderr, "vp9viewer: %s\n", clock.message);
      redraw = true;
    }
  }
#else
  (void)decoder_finished;
  (void)no_video;
#endif

  uint64_t video_ns_per_cycle = pts_interval(timing.first_pts_ns, timing.end_pts_ns);
  bool silent_audio_tail = false;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (!play->uncapped && !play->audio && play->routed_audio != AUDIO_ROUTE_OPEN) {
    if (have_audio_extent) {
      if (video_ns_per_cycle) {
        audio_frames_per_cycle = play->audio_loop_frames;
        video_ns_per_cycle = pts_interval(min(first_audio_pts, timing.first_pts_ns),
                                         max(last_audio_pts, timing.end_pts_ns));
        int64_t end;
        if (stop_cycle && play->clock_started && last_audio_pts > timing.end_pts_ns &&
            vp9_loop_presentation(last_audio_pts, stop_cycle - 1, audio_frames_per_cycle,
                                  video_ns_per_cycle, &end)) {
          silent_audio_tail = (now - play->start_time) * play->stream_rate / SOURCE_AUDIO_RATE <
                              (double)pts_interval(play->start_pts, end) / 1e9;
        }
      } else if (no_video) {
        if (!play->audio_only) {
          play->audio_only = true;
          redraw = true;
        }
        waiting_for_audio = true;
      }
    }
    if (no_video && !audio_extent_done) waiting_for_audio = true;
  }
#endif
  struct refresh_deadline deadline = needs_display ? display_deadline(play, now, display_queue) :
                                    (struct refresh_deadline){.time = now};
  int64_t lead_ns = (int64_t)((deadline.time - now) * 1e9 * play->stream_rate / SOURCE_AUDIO_RATE);
  if (scheduled_origin && deadline.valid && deadline.time > scheduled_origin) {
    // A composed frame can be due for submission before the source's
    // first sample. Only the time beyond that origin counts as media.
    lead_ns = (int64_t)((deadline.time - scheduled_origin) * 1e9 *
                        play->stream_rate / SOURCE_AUDIO_RATE);
    waiting_for_audio = false;
    audio_clock = true;
  }
  bool resync = play->resync_after_clock_change && deadline.valid;
  // Assign each picture to its nearest refresh. A picture due in the
  // second half of a display interval belongs on the following refresh.
  // This rounds selection only. The audio clock, trace and catch-up
  // estimates continue to refer to the actual presentation instant.
  double half = deadline.valid && !play->uncapped ?
      vp9_half_refresh_ns(play->display_rate, play->stream_rate) : 0;
  // The media clock that selects pictures. Refresh matching shifts it once,
  // by at most half a refresh, to start at mid-refresh (refresh_lock_update).
  int64_t video_pts = audio_pts;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  video_pts += (int64_t)play->refresh_lock.offset_ns;
#endif
  bool presented = false;
  EnterCriticalSection(&play->mutex);
  if (play->visible.pixels && can_present && !play->paused && !play->resume_wait && !play->ended &&
      !waiting_for_picture && !waiting_for_audio && !retry_picture &&
      !(play->uncapped && selected)) {
    while (play->ready) {
      struct bitmap* next = &play->queue[play->first];
      if (stop_cycle && next->cycle >= stop_cycle) break;
      if (!play->uncapped && !presented && !display_slot_available(play, now, next->index, deadline)) break;
      if (next->cycle && audio_clock && !audio_frames_per_cycle) break;
      int64_t presentation;
      if (!vp9_loop_presentation(next->timestamp_ns, next->cycle,
              audio_frames_per_cycle, video_ns_per_cycle, &presentation)) {
        if (scan_done) {
          play->error = "Cannot determine a valid video loop duration.";
          play->ended = true;
          redraw = true;
        }
        break;
      }
      if (audio_clock) {
        if (pts_interval(video_pts, presentation) > (uint64_t)lead_ns + (uint64_t)half) break;
        // A picture that still covers the playhead can use this refresh.
        // Lookahead may fill an empty slot, and only HFR needs to discard a
        // still-current picture in favor of a future one in the same slot.
        // After a presentation or audio clock change, a picture can still
        // cover the clock now but expire before the next observed refresh.
        // Catch up to that refresh once.
        if (presented && presentation > video_pts && !resync &&
            !source_above_display_rate(play, next->index)) break;
      } else if (!play->uncapped) {
        if (!play->clock_started) {
          play->clock_started = true;
          play->start_pts = presentation;
          play->start_time = now;
        }
        double due = (double)pts_interval(play->start_pts, presentation) / 1e9;
        if (due > (deadline.time - play->start_time) * play->stream_rate / SOURCE_AUDIO_RATE +
                  half / 1e9) break;
        if (presented && due > (now - play->start_time) * play->stream_rate / SOURCE_AUDIO_RATE &&
            !source_above_display_rate(play, next->index)) break;
      }
      next->presentation_ns = presentation;
      if (play->avsync.file || !play->avsync.checked)
        avsync_note_present(play, now, presentation, audio_clock ? (double)audio_pts + lead_ns :
            (double)play->start_pts + (deadline.time - play->start_time) * 1e9 * play->stream_rate / SOURCE_AUDIO_RATE,
            presented, next->index, audio_clock, (double)lead_ns);
      if (presented && !play->uncapped) ++play->catchup.dropped;
      show_queued(play);
      presented = true;
      if (play->uncapped) break;
    }
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (presented && audio_clock && !resync && deadline.valid && play->match_refresh && play->audio &&
      play->stream_rate == MATCHED_AUDIO_RATE && audio_output_speed_stage(play->audio)) {
    refresh_lock_update(play, now, (double)video_pts + lead_ns + half, play->visible.presentation_ns);
  } else if (!play->audio || play->stream_rate != MATCHED_AUDIO_RATE) {
    play->refresh_lock.samples = 0;
    play->refresh_lock.integral = 0;
    play->refresh_lock.aligned = false;
    play->refresh_lock.offset_ns = 0;
  }
#endif
  if (presented && (!audio_clock || !vp9_renderer_is_d3d12(play->renderer) ||
      (resync && play->visible.presentation_ns >= video_pts))) {
    play->resync_after_clock_change = false;
  }
  present_note('D', presented, deadline.valid ? deadline.refresh : 0, display_queue,
               lead_ns, play->visible.index,
               can_present ? 1 : renderer_ready ? 0 : -vp9_renderer_wait_reason(play->renderer));
  bool queued = play->ready && (!stop_cycle || play->queue[play->first].cycle < stop_cycle);
  bool exhausted = play->finished || (stop_cycle && play->completed_cycles >= stop_cycle);
  bool finished = exhausted && !queued;
  LeaveCriticalSection(&play->mutex);
  if (audio_clock && !play->paused && !play->resume_wait && !play->pending_step && !play->uncapped &&
      !play->ended && play->visible.pixels && !waiting_for_picture) {
    catch_up_video(play, now, video_pts + lead_ns);
  } else if (play->skip_clock_valid) {
    EnterCriticalSection(&play->mutex);
    play->skip_clock_valid = false;
    LeaveCriticalSection(&play->mutex);
  }
  avsync_tick(play, now, audio_clock ? 1 : waiting_for_audio ? 0 : -1, audio_pts, audio_clock,
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
              play->audio ? audio_output_trim(play->audio) : 0);
#else
              0);
#endif

  if (presented && play->last_update && now > play->last_update) {
    double measured = 1 / (now - play->last_update);
    play->fps = play->fps ? (0.8 * play->fps + 0.2 * measured) : measured;
  }
  if (presented) {
    if (!play->uncapped) used_display_slot(play, now, deadline);
    play->last_update = now;
    redraw = true;
  }
  if (finished && !play->paused && !play->ended && !audio_clock && !silent_audio_tail &&
      !waiting_for_picture && !waiting_for_audio) {
    if (!play->end_wait) {
      double hold = play->visible.pixels ? play->frame_ms : 0;
      if (hold <= 0 || hold > 2000) hold = 30;
      double until = play->last_update + hold * SOURCE_AUDIO_RATE / play->stream_rate / 1000;
      play->end_wait = play->visible.pixels && until > now ? until : now;
    }
    if (now >= play->end_wait) {
      play->ended = true;
      redraw = true;
    }
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (!presented && can_present && (waiting_for_audio || scheduled_origin > 0) &&
      bridge_audio_preroll(play, now, deadline)) redraw = true;
  bool audio_osd_changed = update_audio_osd(play,
      !play->visible.pixels && (play->audio_only || (no_video && have_audio_extent)),
      have_audio_extent, first_audio_pts, last_audio_pts, audio_clock, audio_drained);
  if (audio_osd_changed && play->info && needs_display) redraw = true;
#endif
  if (redraw) {
    fit_to_video(play);
    title_update(play);
    InvalidateRect(play->window, NULL, FALSE);
  }
}

static void record_paint(struct playback* play, const struct bitmap* frame,
                         double start, double began, double drew, double overlay,
                         double blitted, double end, uint32_t present_id) {
  double duration = end - start;
  ++play->timing.paints;
  if (play->diagnose && frame->pixels && (!play->timing.distinct_paints ||
      frame->index != play->timing.last_painted_index ||
      frame->cycle != play->timing.last_painted_cycle)) {
    ++play->timing.distinct_paints;
    play->timing.last_painted_index = frame->index;
    play->timing.last_painted_cycle = frame->cycle;
  }
  if (duration > play->timing.longest_paint) play->timing.longest_paint = duration;
  if (!play->trace.frames || !frame->pixels || IsIconic(play->window)) return;
  LARGE_INTEGER paint_qpc;
  QueryPerformanceCounter(&paint_qpc);
  struct vp9_trace_frame row = {
      .media_generation = InterlockedCompareExchange(&play->media_generation, 0, 0),
      .decoder_generation = InterlockedCompareExchange(&play->decoder_generation, 0, 0),
      .cycle = frame->cycle,
      .index = frame->index,
      .source_pts_ns = frame->timestamp_ns,
      .presentation_pts_ns = frame->presentation_ns,
      .paint_qpc = paint_qpc.QuadPart,
      .paint_ns = (int64_t)(duration * 1e9),
      .begin_ns = (int64_t)((began - start) * 1e9),
      .draw_ns = (int64_t)((drew - began) * 1e9),
      .overlay_ns = (int64_t)((overlay - drew) * 1e9),
      .blit_ns = (int64_t)((blitted - overlay) * 1e9),
      .end_ns = (int64_t)((end - blitted) * 1e9),
      .present_id = present_id,
      .swap_chain_generation = vp9_renderer_swap_chain_generation(play->renderer),
      .paused = play->paused,
      .dropped_frames = play->catchup.dropped,
      .decoder_jumps = play->catchup.jumps,
  };
  if (!play->paused && !play->resume_wait && play->clock_started) {
    double media_ns = (double)play->start_pts +
        ((double)paint_qpc.QuadPart / play->counter_frequency - play->start_time) *
            1e9 * play->stream_rate / SOURCE_AUDIO_RATE;
    if (media_ns >= (double)INT64_MIN && media_ns < (double)INT64_MAX) {
      row.estimated_media_ns = (int64_t)media_ns;
      row.clock_available = true;
    }
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play->held_playback && play->held_clock_set) {
    double elapsed = ((double)paint_qpc.QuadPart / play->counter_frequency -
                      play->start_time) * 1e9 * play->held_rate / SOURCE_AUDIO_RATE;
    if (elapsed >= 0 && elapsed < (double)INT64_MAX) {
      row.estimated_media_ns = (int64_t)elapsed;
      row.clock_available = true;
    }
  } else if (!play->paused && !play->resume_wait && play->audio && !play->route_handoff) {
    struct audio_clock clock = audio_output_clock(play->audio);
    if ((clock.state == AUDIO_CLOCK && clock.have_timestamp) || clock.held_timestamp) {
      row.estimated_media_ns = clock.timestamp_ns + play->audio_offset_ns;
      row.clock_available = true;
    }
    if (clock.state == AUDIO_CLOCK || (clock.state == AUDIO_WAITING && clock.sample_qpc_100ns)) {
      row.wasapi_clock = true;
      row.wasapi_qpc_100ns = clock.sample_qpc_100ns;
      row.wasapi_media_ns = clock.sample_media_ns;
    }
  }
#endif
  vp9_trace_paint(&play->trace, &row);
}

#include "player-controls.inc"

static void paint(struct playback* play) {
  double start = now_seconds(play);
  bool tracing = play->trace.frames != NULL;
  PAINTSTRUCT ps;
  HDC window = BeginPaint(play->window, &ps);
  bool waiting = play->display_power_off || IsIconic(play->window) ||
      !vp9_renderer_ready(play->renderer);
  uint32_t queued = 0;
  if (!waiting) {
    // A repaint must not take the slot of the next selected picture before
    // the latest refresh is known.
    poll_display_feedback(play);
    double wait_until;
    queued = queued_presents(play, start, &wait_until);
    waiting = wait_until != 0;
  }
  if (waiting) {
    // Until the renderer can present (its device starts off this thread), the
    // window shows its GDI surface, which Windows starts white: paint it black
    // so the viewport never flashes white before the first picture.
    if (!vp9_renderer_ready(play->renderer)) {
      FillRect(window, &ps.rcPaint, (HBRUSH)GetStockObject(BLACK_BRUSH));
    }
    play->paint_waiting = true;
    EndPaint(play->window, &ps);
    return;
  }
  double began = tracing ? now_seconds(play) : start;
  RECT area = {0};
  GetClientRect(play->window, &area);
  int client_height = area.bottom;
  bool controls = !play->fullscreen || play->controls_hover || play->controls_seek ||
                  play->controls_volume;
  int view_height = play->fullscreen ? client_height : max(0, client_height - control_height(play));
  publish_client_size(play, area.right, view_height);
  HDC canvas = vp9_renderer_begin(play->renderer, window, area.right, area.bottom);
  if (!canvas) canvas = window;
  FillRect(canvas, &area, (HBRUSH)GetStockObject(BLACK_BRUSH));
  area.bottom = view_height;

  bool subtitles_drawn = false;
  const struct bitmap* frame = &play->visible;
  if (frame->pixels) {
    RECT box = aspect_fit(area.right, area.bottom, frame->render_width, frame->render_height);
    const struct bitmap* image = frame;
#ifdef VIEWER_HAS_AV1
    struct bitmap view = {0};
    bool hdr10 = frame->av1.i420 && hdr_frame_can_output_pq(&frame->av1) && canvas != window &&
        vp9_renderer_hdr10(play->renderer, play->window, &frame->av1, box);
    InterlockedExchange(&play->view_hdr10, hdr10);
    if (frame->av1.i420) {
      int tw = box.right - box.left, th = box.bottom - box.top;
      uint32_t vw = 0, vh = 0;
      av1_view_size(&frame->av1, tw, th, &vw, &vh);
      // Converted ahead on the decode thread: only draw. While playing, a
      // conversion for another size (a resize) is drawn scaled until the
      // next pictures, which are converted for the new size, arrive.
      // An HDR sparse view targets one exact viewport. Rebuild that view
      // from native planes on resize, avoiding an extra interpolation.
      if (frame->view_width && frame->view_hdr10 == hdr10 &&
          ((frame->view_width == vw && frame->view_height == vh) ||
           (frame->view_width == frame->width && frame->view_height == frame->height) ||
           (!play->paused && !play->ended && !hdr_frame_converts(&frame->av1)))) {
        view.pixels = frame->pixels + frame->view_offset;
        view.width = frame->view_width;
        view.height = frame->view_height;
      }
    }
    if (view.pixels) {
      image = &view;
    } else if (frame->av1.i420) {
      int tw = box.right - box.left, th = box.bottom - box.top;
      struct bitmap* bgra = &play->bgra;
      bool cached = bgra->width && bgra->view_hdr10 == hdr10 &&
          ((bgra->width == frame->width && bgra->height == frame->height) ||
           (bgra->width == (unsigned)tw && bgra->height == (unsigned)th));
      if (cached || av1_convert_output(bgra, &frame->av1, tw, th, hdr10)) {
        image = bgra;
      } else {
        image = NULL;
        EnterCriticalSection(&play->mutex);
        play->error = "AV1 conversion failed.";
        LeaveCriticalSection(&play->mutex);
      }
    }
#endif
    if (image) vp9_renderer_draw(play->renderer, canvas, (const BYTE*)image->pixels,
                                 image->width, image->height, box);
#ifdef WUFFS_VIEWER_SUBTITLES
    if (image) subtitles_drawn = draw_subtitles(play, canvas, box, frame);
#endif
  }
  double drew = tracing ? now_seconds(play) : start;

  unsigned dpi = window_dpi(play->window);
  int margin = MulDiv(14, (int)dpi, 96);
  if (dpi != play->font_dpi) {
    if (play->font) DeleteObject(play->font);
    if (play->status_font) DeleteObject(play->status_font);
    play->font = CreateFontW(-MulDiv(16, (int)dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    play->status_font = CreateFontW(-MulDiv(13, (int)dpi, 96), 0, 0, 0, FW_NORMAL,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_ROMAN, L"Georgia");
    play->font_dpi = dpi;
  }
  HGDIOBJ old_font = play->font ? SelectObject(canvas, play->font) : NULL;
  SetBkMode(canvas, OPAQUE);
  SetBkColor(canvas, RGB(20, 20, 20));
  SetTextColor(canvas, RGB(241, 241, 241));

  EnterCriticalSection(&play->mutex);
  const char* error = play->error;
  bool finished = play->finished;
  bool no_video = play->no_video;
  uint64_t total = play->total;
  bool complete = play->count_known;
  play->painted_count = complete;
  play->painted_error = error;
  LeaveCriticalSection(&play->mutex);

  bool missing = frame->pixels && frame->av1.i420 && frame->av1.missing;
  if (play->info && frame->pixels) {
    wchar_t count[48] = L"…";
    if (complete) {
      swprintf(count, sizeof(count) / sizeof(*count), L"%llu", (unsigned long long)total);
    }
    wchar_t info[240], number[32] = L"…";
    uint64_t shown = frame->index;
    EnterCriticalSection(&play->mutex);
    bool numbered = absolute_frame(play, &shown);
    LeaveCriticalSection(&play->mutex);
    if (numbered) swprintf(number, sizeof(number) / sizeof(*number), L"%llu", (unsigned long long)(shown + 1));
    swprintf(info, sizeof(info) / sizeof(*info),
        L"%ls  •  Frame %ls / %ls  •  PTS %.3f s\n"
        L"%u × %u coded  •  %u × %u render  •  %.2f ms  •  %.1f displayed fps",
        codec_label(frame), number, count, (double)frame->timestamp_ns / 1e9,
        frame->width, frame->height, frame->render_width, frame->render_height,
        play->frame_ms, play->fps);
    if (missing) {
      swprintf(info, sizeof info / sizeof *info, L"HEVC  |  Missing frame %ls / %ls  |  PTS %.3f s",
               number, count, (double)frame->timestamp_ns / 1e9);
    }
    RECT text = {margin, margin, area.right - margin, area.bottom - margin};
    DrawTextW(canvas, info, -1, &text, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play->info && !frame->pixels && play->audio_osd_state) {
    wchar_t elapsed[32], duration[32], info[128];
    audio_osd_time(elapsed, sizeof elapsed / sizeof *elapsed, play->audio_osd_elapsed);
    audio_osd_time(duration, sizeof duration / sizeof *duration, play->audio_osd_duration);
    swprintf(info, sizeof info / sizeof *info, L"%ls  •  %ls / %ls\n%ls",
             audio_codec_label(play), elapsed, duration, play->audio_osd_state);
    RECT text = {margin, margin, area.right - margin, area.bottom - margin};
    DrawTextW(canvas, info, -1, &text, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);
  }
#endif

  if (error || missing || !frame->pixels) {
    wchar_t diagnostic[256];
    const wchar_t* text;
    if (error) {
      text = MultiByteToWideChar(CP_UTF8, 0, error, -1, diagnostic,
          sizeof(diagnostic) / sizeof(*diagnostic)) ? diagnostic : L"Playback failed. Press D for diagnostics.";
    } else if (missing) {
      text = L"Missing video data. Press D for diagnostics.";
    } else if (!play->path[0]) {
      text = L"Press O to open a media file";
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    } else if (play->audio_only || (no_video && play->audio && !play->ended)) {
      text = play->visible_warning ? L"Unsupported video codec. Audio playback only." : L"Audio playback";
#endif
    } else if (play->visible_warning) {
      text = L"Unsupported video codec. Press D for diagnostics.";
    } else if (finished) {
      text = no_video ? L"No supported media track" : L"No displayable video frames";
    } else {
      text = L"Decoding video…";
    }
    RECT status = {margin, error ? area.bottom - margin * 3 : area.bottom / 2 - margin,
                   area.right - margin, area.bottom};
    DrawTextW(canvas, text, -1, &status, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
  }
  if (play->notice) {
    RECT box = {margin, area.bottom - margin * 3, area.right - margin, area.bottom - margin};
    DrawTextW(canvas, play->notice, -1, &box, DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play->audio_note) {
    TextOutA(canvas, margin, area.bottom - margin * 2, play->audio_note, lstrlenA(play->audio_note));
  }
#endif
  if (controls) {
    RECT client = area;
    client.bottom = client_height;
    draw_controls(play, canvas, client);
  }
  if (old_font) SelectObject(canvas, old_font);
  // A clean HDR frame can skip reading every pixel of the overlay DIB.
  if (!controls && !subtitles_drawn && !play->notice && !play->info && !error && !missing && frame->pixels
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
      && !play->audio_note
#endif
      ) vp9_renderer_no_overlays(play->renderer);
  double overlay = tracing ? now_seconds(play) : start;
  uint32_t present_id = 0;
  enum vp9_render_result result = VP9_RENDER_GDI;
  if (canvas != window) {
    // Log the predicted slot including queued flips. Store the physical
    // next vblank separately to measure total pipeline delay.
    struct refresh_deadline first_refresh = {0};
    if (frame->pixels && !play->uncapped) {
      first_refresh = next_native_refresh(play, tracing ? overlay : now_seconds(play));
      first_refresh.refresh += queued;
    }
    present_note('P', frame->index, first_refresh.refresh, queued, 0, 0, 0);
    result = vp9_renderer_present(play->renderer, play->window, window, ps.rcPaint,
                                  frame->pixels != NULL, &present_id);
    LARGE_INTEGER returned;
    QueryPerformanceCounter(&returned);
    present_note('Q', present_id, result, first_refresh.refresh, queued, play->display_queue_delay,
                 play->fresh_queue);
    if (result == VP9_RENDER_D3D12 && present_id) {
      play->submitted_present = present_id;
      play->submitted_chain = vp9_renderer_swap_chain_generation(play->renderer);
      play->submit_id[present_id % RECENT_PRESENTS] = present_id;
      play->submit_qpc[present_id % RECENT_PRESENTS] = returned.QuadPart;
    }
    if (result == VP9_RENDER_D3D12 && present_id && first_refresh.valid &&
        (play->submitted_chain == 1 || vp9_renderer_prerolled(play->renderer))) {
      unsigned slot = present_id % RECENT_PRESENTS;
      play->display_submissions[slot].present_id = present_id;
      play->display_submissions[slot].swap_chain = play->submitted_chain;
      play->display_submissions[slot].next_refresh = first_refresh.refresh - queued;
    }
  }
  double blitted = tracing ? now_seconds(play) : start;
  EndPaint(play->window, &ps);
  play->paint_waiting = result == VP9_RENDER_BUSY;
  if (result == VP9_RENDER_D3D12) ++play->dxgi_presents;
  if (result == VP9_RENDER_GDI) {
    // Keep the last monitor feedback and the slot we just used, but the
    // queue of the old chain no longer holds any of our future pictures.
    play->display_queue_delay = 0;
    play->fresh_queue = 0;
  }
  if (!play->paint_waiting) {
    double end = now_seconds(play);
    if (frame->pixels && play->first_picture_pending && !play->first_picture_submitted_at) {
      play->first_picture_submitted_at = end;
    }
    // A flip can fill the queue even when it finishes priming. Let the
    // next ready tick release audio. GDI has no pending flip to wait for.
    if (!vp9_renderer_is_d3d12(play->renderer)) finish_first_picture(play, end);
    record_paint(play, frame, start, began, drew, overlay, blitted, end, present_id);
  }
}

static void describe_status(wchar_t* dest, int capacity, const char* text) {
  if (!text) {
    wcscpy_s(dest, capacity, L"No error reported");
  } else if (!MultiByteToWideChar(CP_UTF8, 0, text, -1, dest, capacity)) {
    wcscpy_s(dest, capacity, L"The decoder reported an error.");
  }
}

static void diagnostics(struct playback* play, bool show) {
  wchar_t error[512], audio[512], device[240], monitor[120] = L"Display refresh unavailable";
  wchar_t track[160] = L"Not indexed yet";
  EnterCriticalSection(&play->mutex);
  const char* problem = play->error ? play->error : play->video_warning;
  if (!problem && play->missing_video) problem = "Missing HEVC samples. Video resumes at the next intact IDR.";
#ifdef WUFFS_VIEWER_AV1
  char described[160];
  if (play->index && video_index_describe(play->index, described, sizeof described)) {
    MultiByteToWideChar(CP_UTF8, 0, described, -1, track, sizeof(track) / sizeof(*track));
  }
#endif
  LeaveCriticalSection(&play->mutex);
  describe_status(error, sizeof(error) / sizeof(*error), problem);
  describe_status(audio, sizeof(audio) / sizeof(*audio), NULL);
  wcscpy_s(device, sizeof(device) / sizeof(*device), L"Audio timing unavailable");
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  const char* audio_status = play->routed_audio == AUDIO_ROUTE_MUTED ? "Windows muted the playback endpoint." :
                             play->routed_audio == AUDIO_ROUTE_ABSENT ? "The default playback endpoint is unavailable." :
                             play->audio_note;
#ifdef WUFFS_VIEWER_MP4_AUDIO
  if (!audio_status && mp4_audio_has_missing()) audio_status = "Missing AAC samples replaced with silence.";
#endif
  describe_status(audio, sizeof(audio) / sizeof(*audio), audio_status);
  struct audio_metrics metrics;
  if (play->audio && audio_output_metrics(play->audio, &metrics)) {
    wchar_t latency[64] = L"unavailable";
    if (metrics.stream_latency_100ns) {
      swprintf(latency, sizeof(latency) / sizeof(*latency), L"%.2f ms",
          (double)metrics.stream_latency_100ns / 10000);
    }
    swprintf(device, sizeof(device) / sizeof(*device),
        L"WASAPI period: %u frames    Buffer capacity: %u frames\r\n"
        L"Reported stream latency: %ls    Underruns: %u\r\n"
        L"Device starts: %u    Completed audio cycles: %llu",
        metrics.min_period_frames, metrics.buffer_frames, latency, metrics.underruns,
        metrics.device_starts, (unsigned long long)metrics.completed_cycles);
  }
#endif
  if (play->display_rate.denominator) {
    swprintf(monitor, sizeof monitor / sizeof *monitor, L"Display refresh: %.3f Hz%ls",
        (double)play->display_rate.numerator / play->display_rate.denominator,
        play->display_rate.rational ? L"" : L" (nominal)");
  }
  const size_t capacity = wcslen(play->path) + 2500;
  wchar_t* report = malloc(capacity * sizeof *report);
  if (!report) {
    notice(play, L"Could not open playback diagnostics");
    return;
  }
  swprintf(report, capacity, L"%ls\r\n\r\n"
      L"Video track: %ls\r\nVideo: %ls\r\nAudio: %ls\r\n%ls\r\n\r\n"
      L"%ls    Playback speed: %.3f×\r\n\r\n"
      L"Renderer: %ls    DXGI presents: %llu    Feedback samples: %llu\r\n"
      L"Playback ticks: %llu    Longest dispatch gap: %.2f ms\r\n"
      L"Paint calls: %llu    Longest paint: %.2f ms\r\n"
      L"Move/resize ticks: %llu    Longest dispatch gap: %.2f ms\r\n"
      L"Resize messages: %llu\r\n\r\n"
      L"Dispatch and paint measurements cover the app. Refresh updates this report.",
      play->path[0] ? play->path : L"No media open", track, error, audio, device,
      monitor, (double)play->stream_rate / SOURCE_AUDIO_RATE,
      vp9_renderer_is_d3d12(play->renderer) ? L"D3D12 flip model" : L"GDI compatibility",
      (unsigned long long)play->dxgi_presents, (unsigned long long)play->display_feedback,
      (unsigned long long)play->timing.ticks, play->timing.longest_tick_gap * 1000,
      (unsigned long long)play->timing.paints, play->timing.longest_paint * 1000,
      (unsigned long long)play->timing.sizing_ticks, play->timing.longest_sizing_gap * 1000,
      (unsigned long long)play->timing.resize_messages);
  if (show) {
    if (!vp9_diagnostics_show(play->window, &play->diagnostics, report)) {
      notice(play, L"Could not open playback diagnostics");
    }
  } else {
    vp9_diagnostics_update(play->diagnostics, report);
  }
  free(report);
}

static void open_dialog(struct playback* play) {
  wchar_t file[MAX_MEDIA_PATH] = {0};
  OPENFILENAMEW dialog = {0};
  dialog.lStructSize = sizeof dialog;
  dialog.hwndOwner = play->window;
  dialog.lpstrFilter =
#if defined(WUFFS_VIEWER_MP4_AUDIO) && defined(WUFFS_VIEWER_FLAC_AUDIO)
      L"Media (*.webm, *.mkv, *.mka, *.mp4, *.m4a, *.mov, *.flac, *.mp3, *.ogg, *.oga, *.aac, *.loas, *.latm)\0"
      L"*.webm;*.mkv;*.mka;*.mp4;*.m4a;*.mov;*.flac;*.mp3;*.ogg;*.oga;*.aac;*.loas;*.latm\0"
#elif defined(WUFFS_VIEWER_MP4_AUDIO)
      L"Media (*.webm, *.mkv, *.mka, *.mp4, *.m4a, *.mov)\0*.webm;*.mkv;*.mka;*.mp4;*.m4a;*.mov\0"
#else
      L"WebM and Matroska (*.webm, *.mkv, *.mka)\0*.webm;*.mkv;*.mka\0"
#endif
      L"All files (*.*)\0*.*\0";
  dialog.lpstrFile = file;
  dialog.nMaxFile = MAX_MEDIA_PATH;
  dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
  int picked = file_picker_show(&dialog, false);
  if (picked > 0) media_open(play, file);
  else if (picked < 0) notice(play, L"Could not open the file picker");
}

static void export_png(struct playback* play) {
  if (!play->visible.pixels || play->pending_step) return;
  if (play->visible.av1.i420 && play->visible.av1.missing) {
    notice(play, L"Cannot save a missing video frame");
    return;
  }
  bool resume = !play->paused;
  if (resume) pause_playback(play, true);
  wchar_t file[MAX_MEDIA_PATH];
  uint64_t shown = play->visible.index;
  EnterCriticalSection(&play->mutex);
  bool numbered = absolute_frame(play, &shown);
  LeaveCriticalSection(&play->mutex);
  if (numbered) swprintf(file, MAX_MEDIA_PATH, L"frame-%llu.png", (unsigned long long)(shown + 1));
  else swprintf(file, MAX_MEDIA_PATH, L"frame-at-%lldms.png", (long long)(play->visible.timestamp_ns / 1000000));
  OPENFILENAMEW dialog = {0};
  dialog.lStructSize = sizeof dialog;
  dialog.hwndOwner = play->window;
  dialog.lpstrFilter = L"Portable Network Graphics (*.png)\0*.png\0";
  dialog.lpstrDefExt = L"png";
  dialog.lpstrFile = file;
  dialog.nMaxFile = MAX_MEDIA_PATH;
  dialog.Flags = OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER | OFN_OVERWRITEPROMPT;
  int picked = file_picker_show(&dialog, true);
  if (picked > 0) {
    const struct bitmap* frame = &play->visible;
    const BYTE* bytes = (const BYTE*)frame->pixels;
#ifdef VIEWER_HAS_AV1
    if (frame->av1.i420) {
      bytes = av1_convert(&play->bgra, &frame->av1, 0, 0) ? (const BYTE*)play->bgra.pixels : NULL;
    }
#endif
    int status = bytes ? vp9_renderer_save_png(bytes, frame->width, frame->height, file) : 1;
    notice(play, status ? L"Could not save PNG" : L"PNG saved");
  } else if (picked < 0) {
    notice(play, L"Could not open the save dialog");
  }
  if (resume) pause_playback(play, false);
}

static void release_caption(struct playback* play) {
  play->caption_pressed = false;
  if (GetCapture() == play->window) ReleaseCapture();
}

static bool fit_fullscreen(HWND window) {
  MONITORINFO monitor = {.cbSize = sizeof monitor};
  HMONITOR display = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
  if (!GetMonitorInfoW(display, &monitor)) return false;
  RECT bounds = monitor.rcMonitor;
  return SetWindowPos(window, HWND_TOP, bounds.left, bounds.top,
      bounds.right - bounds.left, bounds.bottom - bounds.top,
      SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_FRAMECHANGED) != 0;
}

static bool set_window_style(HWND window, LONG_PTR style) {
  SetLastError(ERROR_SUCCESS);
  return SetWindowLongPtrW(window, GWL_STYLE, style) || GetLastError() == ERROR_SUCCESS;
}

static void show_fullscreen_cursor(struct playback* play, POINT position) {
  play->fullscreen_cursor_position = position;
  play->fullscreen_cursor_activity = GetTickCount64();
  if (!play->fullscreen_cursor_hidden) return;
  play->fullscreen_cursor_hidden = false;
  if (WindowFromPoint(position) == play->window)
    SetCursor((HCURSOR)GetClassLongPtrW(play->window, GCLP_HCURSOR));
}

static void reset_fullscreen_cursor(struct playback* play) {
  POINT position = play->fullscreen_cursor_position;
  GetCursorPos(&position);
  show_fullscreen_cursor(play, position);
}

static void update_fullscreen_cursor(struct playback* play) {
  if (!play->fullscreen || play->fullscreen_cursor_hidden || play->controls_hover ||
      GetTickCount64() - play->fullscreen_cursor_activity < FULLSCREEN_CURSOR_IDLE_MS ||
      GetForegroundWindow() != play->window || GetCapture()) return;
  POINT position;
  if (GetCursorPos(&position) && WindowFromPoint(position) == play->window) {
    play->fullscreen_cursor_hidden = true;
    SetCursor(NULL);
  }
}

static void toggle_fullscreen(struct playback* play) {
  HWND window = play->window;
  cancel_video_click(play);
  play->controls_hover = false;
  if (!play->fullscreen) {
    if (IsIconic(window)) return;
    WINDOWPLACEMENT placement = {.length = sizeof placement};
    if (!GetWindowPlacement(window, &placement)) return;
    LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
    if (!set_window_style(window, style & ~(LONG_PTR)WS_OVERLAPPEDWINDOW)) return;
    play->fullscreen = true;
    play->windowed_style = style;
    play->windowed_placement = placement;
    if (fit_fullscreen(window)) {
      reset_fullscreen_cursor(play);
      window_mode_changed(play);
      advance(play);
      InvalidateRect(window, NULL, FALSE);
      return;
    }
  }
  if (!set_window_style(window, play->windowed_style)) return;
  reset_fullscreen_cursor(play);
  play->fullscreen = false;
  SetWindowPlacement(window, &play->windowed_placement);
  SetWindowPos(window, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE |
      SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  window_mode_changed(play);
  advance(play);
  InvalidateRect(window, NULL, FALSE);
}

static POINT caption_drag_threshold(HWND window) {
  typedef int (WINAPI* get_metric)(int, UINT);
  get_metric dpi_metric = (get_metric)GetProcAddress(GetModuleHandleW(L"user32.dll"),
                                                      "GetSystemMetricsForDpi");
  UINT dpi = window_dpi(window);
  int width = dpi_metric ? dpi_metric(SM_CXDRAG, dpi) : GetSystemMetrics(SM_CXDRAG);
  int height = dpi_metric ? dpi_metric(SM_CYDRAG, dpi) : GetSystemMetrics(SM_CYDRAG);
  return (POINT){max(1, (width + 1) / 2), max(1, (height + 1) / 2)};
}

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM w, LPARAM l) {
  struct playback* play = (struct playback*)GetWindowLongPtrW(window, GWLP_USERDATA);
  if (message == WM_NCCREATE) {
    play = ((const CREATESTRUCTW*)l)->lpCreateParams;
    play->window = window;
    SetWindowLongPtrW(window, GWLP_USERDATA, (LONG_PTR)play);
  }
  if (!play) return DefWindowProcW(window, message, w, l);
  switch (message) {
    case WM_CREATE:
    case WM_SETTINGCHANGE:
    case WM_THEMECHANGED:
    case WM_SYSCOLORCHANGE:
      vp9_apply_caption_theme(window);
      break;
    case WM_SYSCOMMAND:
      if ((w & 0xFFF0) == OPEN_DIAGNOSTICS) {
        diagnostics(play, true);
        return 0;
      }
      if ((w & 0xFFF0) == GO_TO_POSITION) {
        go_to_position(play);
        return 0;
      }
      if ((w & 0xFFF0) == MATCH_REFRESH) {
        toggle_refresh_match(play);
        return 0;
      }
      break;
    case VP9_REFRESH_DIAGNOSTICS:
      diagnostics(play, false);
      return 0;
    case QUERY_STALL_COUNTERS:
      // One pointer-free reply to the external watchdog. Low 15 bits of each
      // counter suffice to establish progress between samples; bit 30 marks
      // a known viewer and bit 31 marks playback of advancing video.
      if (!play->diagnose) return 0;
      return (LRESULT)(UINT32_C(0x40000000) |
          ((!play->paused && !play->ended && !play->display_power_off &&
            !IsIconic(window) && play->clock_started && play->visible.pixels)
               ? UINT32_C(0x80000000) : 0) |
          ((play->timing.distinct_paints & 0x7fff) << 15) | (play->timing.ticks & 0x7fff));
    case ACTIVATE_FROM_CAPTION:
      if (GetForegroundWindow() != window) SetForegroundWindow(window);
      return 0;
    case WM_NCLBUTTONDOWN:
      if (w == HTCAPTION) {
        // Windows leaves activation on a caption press to DefWindowProc
        // (WM_MOUSEACTIVATE answers MA_NOACTIVATE there). This branch replaces
        // DefWindowProc, so it activates the window itself; this thread
        // received the press, so Windows allows it.
        // Windows 11 can enter the native move loop at the original press.
        // Replaying the press after movement starts makes the window trail
        // the cursor while Windows starts its move loop.
        typedef BOOL (WINAPI* enter_move_loop)(HWND, POINT, int);
        enter_move_loop enter_move = (enter_move_loop)GetProcAddress(
            GetModuleHandleW(L"user32.dll"), "EnterMoveSizeLoop");
        POINT down = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        if (enter_move) {
          // Activating before the loop delays its start, and the window then
          // trails the cursor. Let the loop's message pump activate instead,
          // and activate when it ends in case that did not happen.
          if (GetForegroundWindow() != window) PostMessageW(window, ACTIVATE_FROM_CAPTION, 0, 0);
          if (enter_move(window, down, 9 /* MSO_MOVE */)) {
            if (GetForegroundWindow() != window) SetForegroundWindow(window);
            return 0;
          }
        }
        if (GetForegroundWindow() != window) SetForegroundWindow(window);
        play->caption_origin = down;
        play->caption_down = l;
        SetCapture(window);
        play->caption_pressed = GetCapture() == window;
        if (play->caption_pressed) return 0;
      }
      break;
    case WM_SETCURSOR:
      if (play->fullscreen_cursor_hidden && LOWORD(l) == HTCLIENT && HIWORD(l) &&
          GetForegroundWindow() == window) {
        SetCursor(NULL);
        return TRUE;
      }
      break;
    case WM_MOUSEMOVE:
    case WM_NCMOUSEMOVE:
      if (play->fullscreen) {
        POINT position;
        if (GetCursorPos(&position) && (position.x != play->fullscreen_cursor_position.x ||
                                        position.y != play->fullscreen_cursor_position.y))
          show_fullscreen_cursor(play, position);
      }
      if (play->caption_pressed) {
        POINT current;
        if (!(GetKeyState(VK_LBUTTON) & 0x8000) || !GetCursorPos(&current)) {
          release_caption(play);
          return 0;
        }
        long long dx = (long long)current.x - play->caption_origin.x;
        long long dy = (long long)current.y - play->caption_origin.y;
        POINT threshold = caption_drag_threshold(window);
        if (llabs(dx) >= threshold.x || llabs(dy) >= threshold.y) {
          release_caption(play);
          return DefWindowProcW(window, WM_NCLBUTTONDOWN, HTCAPTION, play->caption_down);
        }
        return 0;
      }
      if (message == WM_MOUSEMOVE) {
        RECT area;
        GetClientRect(window, &area);
        struct control_layout lyt = control_layout(play, area);
        POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        bool hover = PtInRect(&lyt.panel, pt);
        if (hover || play->controls_hover || play->controls_seek || play->controls_volume) {
          play->controls_x = pt.x;
          play->controls_y = pt.y;
          play->controls_hover = hover;
          repaint_controls(play);
          TRACKMOUSEEVENT track = {sizeof track, TME_LEAVE, window, 0};
          TrackMouseEvent(&track);
          if (play->controls_volume) control_set_volume(play, lyt.volume, pt.x);
        }
      }
      break;
    case WM_MOUSELEAVE:
      play->controls_hover = false;
      play->video_click_pressed = false;
      repaint_controls(play);
      return 0;
    case WM_TIMER:
      if (w == VIDEO_CLICK_TIMER) {
        if (play->video_click_pending) {
          cancel_video_click(play);
          control_toggle_play(play);
        }
        return 0;
      }
      break;
    case WM_LBUTTONDOWN:
      {
        RECT area;
        GetClientRect(window, &area);
        struct control_layout lyt = control_layout(play, area);
        POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        cancel_video_click(play);
        if ((!play->fullscreen || play->controls_hover) && PtInRect(&lyt.panel, pt)) {
          if (PtInRect(&lyt.seek, pt)) {
            struct control_timeline t = control_timeline(play);
            if (t.end > t.first) {
              SetCapture(window);
              play->controls_seek = GetCapture() == window;
            }
          } else if (PtInRect(&lyt.toggle, pt)) {
            control_toggle_play(play);
          } else if (PtInRect(&lyt.previous, pt)) {
            control_seek_chapter(play, lyt.seek, false);
          } else if (PtInRect(&lyt.next, pt)) {
            control_seek_chapter(play, lyt.seek, true);
          } else if (PtInRect(&lyt.back, pt) || PtInRect(&lyt.ahead, pt)) {
            seek_seconds(play, PtInRect(&lyt.ahead, pt));
          } else if (PtInRect(&lyt.mute, pt)) {
            play->muted = !play->muted;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
            audio_output_set_volume(play->audio, play->preview, play->muted ? 0 : play->volume);
#endif
          } else if (PtInRect(&lyt.volume, pt)) {
            control_set_volume(play, lyt.volume, pt.x);
            SetCapture(window);
            play->controls_volume = GetCapture() == window;
          }
          play->controls_x = pt.x;
          play->controls_y = pt.y;
          repaint_controls(play);
          return 0;
        }
        if (PtInRect(&area, pt)) {
          play->video_click_pressed = true;
          play->video_click_origin = pt;
          TRACKMOUSEEVENT track = {sizeof track, TME_LEAVE, window, 0};
          TrackMouseEvent(&track);
        }
      }
      if (play->fullscreen) reset_fullscreen_cursor(play);
      break;
    case WM_LBUTTONDBLCLK:
      // Only a completed click on the video can become a fullscreen
      // gesture. Double-clicking a control keeps it in the controls.
      if (play->video_click_pending) {
        RECT area;
        GetClientRect(window, &area);
        struct control_layout lyt = control_layout(play, area);
        POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        if (PtInRect(&area, pt) && ((play->fullscreen && !play->controls_hover) ||
                                  !PtInRect(&lyt.panel, pt))) {
          toggle_fullscreen(play);
          return 0;
        }
      }
      break;
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MOUSEWHEEL:
      if (play->fullscreen) reset_fullscreen_cursor(play);
      break;
    case WM_LBUTTONUP:
      if (play->controls_seek || play->controls_volume) {
        RECT area;
        GetClientRect(window, &area);
        struct control_layout lyt = control_layout(play, area);
        int x = GET_X_LPARAM(l);
        if (play->controls_seek) {
          struct control_timeline t = control_timeline(play);
          POINT pt = {x, GET_Y_LPARAM(l)};
          struct control_marks marks = control_markers(play, t, lyt.seek, pt);
          if (t.end > t.first)
            control_seek(play, t, marks.hover_name[0] ? marks.hover_time : control_scrub_time(t, lyt.seek, x));
        } else {
          control_set_volume(play, lyt.volume, x);
        }
        play->controls_seek = play->controls_volume = false;
        ReleaseCapture();
        repaint_controls(play);
        return 0;
      }
      if (play->video_click_pressed) {
        play->video_click_pressed = false;
        POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        POINT threshold = caption_drag_threshold(window);
        RECT area;
        GetClientRect(window, &area);
        struct control_layout lyt = control_layout(play, area);
        if (PtInRect(&area, pt) && ((play->fullscreen && !play->controls_hover) ||
                                  !PtInRect(&lyt.panel, pt)) &&
            abs(pt.x - play->video_click_origin.x) < threshold.x &&
            abs(pt.y - play->video_click_origin.y) < threshold.y) {
          // Wait for Windows' second-button-down message before pausing.
          play->video_click_pending = SetTimer(window, VIDEO_CLICK_TIMER, GetDoubleClickTime(), NULL) != 0;
          if (!play->video_click_pending) control_toggle_play(play);
        }
        return 0;
      }
      if (play->caption_pressed) release_caption(play);
      break;
    case WM_NCLBUTTONUP:
    case WM_CANCELMODE:
    case WM_CAPTURECHANGED:
      cancel_video_click(play);
      play->controls_seek = play->controls_volume = false;
      // Fall through to the caption-click cleanup.
    case WM_NCLBUTTONDBLCLK:
      if (play->caption_pressed) release_caption(play);
      break;
    case WM_ENTERSIZEMOVE:
      play->sizing = true;
      play->timing.previous_sizing_tick = 0;
      return 0;
    case WM_MOVING:
      if (play->sizing) vp9_renderer_set_moving(play->renderer, true);
      break;
    case WM_SIZING:
      if (play->sizing) vp9_renderer_set_moving(play->renderer, false);
      break;
    case WM_EXITSIZEMOVE:
      vp9_renderer_set_moving(play->renderer, false);
      play->sizing = false;
      display_timing_changed(play);
      InvalidateRect(window, NULL, FALSE);
      return 0;
    case WM_DPICHANGED: {
      if (play->fullscreen) {
        fit_fullscreen(window);
        return 0;
      }
      const RECT* area = (const RECT*)l;
      SetWindowPos(window, NULL, area->left, area->top, area->right - area->left,
                   area->bottom - area->top, SWP_NOZORDER | SWP_NOACTIVATE);
      return 0;
    }
    case WM_WINDOWPOSCHANGED:
      refresh_monitor(play, false);
      break;
    case WM_DISPLAYCHANGE:
      refresh_monitor(play, true);
      if (play->fullscreen && !IsIconic(window)) fit_fullscreen(window);
      break;
    case WM_POWERBROADCAST:
      if (w == PBT_POWERSETTINGCHANGE && l) {
        const POWERBROADCAST_SETTING* setting = (const POWERBROADCAST_SETTING*)l;
        if (setting->DataLength == sizeof(DWORD) &&
            !memcmp(&setting->PowerSetting, &session_display_status, sizeof(GUID))) {
          DWORD status;
          memcpy(&status, setting->Data, sizeof status);
          bool off = status == PowerMonitorOff;
          if (status <= PowerMonitorDim && off != play->display_power_off) {
            play->display_power_off = off;
            play->display_slot_used = false;
            play->dxgi_refresh_used = false;
            play->display_sync_qpc = 0;
            if (!off) InvalidateRect(window, NULL, FALSE);
          }
        }
        return TRUE;
      }
      break;
    case PLAYBACK_TICK: {
      // Posted messages have priority over input. During an uncapped drag,
      // keep a second tick from queuing while a synchronous paint is in flight.
      bool yield_to_input = play->uncapped && play->sizing;
      bool input_pending = yield_to_input && (HIWORD(GetQueueStatus(QS_INPUT)) & QS_INPUT);
      if (!yield_to_input || input_pending) InterlockedExchange(&play->tick_queued, 0);
      if (input_pending) return 0;
      update_fullscreen_cursor(play);
      present_note('A', 0, 0, 0, 0, 0, 0);
      {
        double now = now_seconds(play);
        double gap = now - play->timing.previous_tick;
        if (play->timing.previous_tick && gap > play->timing.longest_tick_gap) {
          play->timing.longest_tick_gap = gap;
        }
        play->timing.previous_tick = now;
        ++play->timing.ticks;
        if (play->sizing) {
          gap = now - play->timing.previous_sizing_tick;
          if (play->timing.previous_sizing_tick && gap > play->timing.longest_sizing_gap) {
            play->timing.longest_sizing_gap = gap;
          }
          play->timing.previous_sizing_tick = now;
          ++play->timing.sizing_ticks;
        }
      }
      double previous_update = play->last_update;
      advance(play);
      // A posted tick can outrank the WM_PAINT for the picture just
      // selected. Use the same synchronous paint as the native size
      // loop, only when this tick actually advanced normal playback.
      bool advanced = play->last_update && play->last_update != previous_update;
      if (play->sizing || play->uncapped || advanced) {
        play->painting_tick = true;
        UpdateWindow(window);
        play->painting_tick = false;
      }
      if (yield_to_input) InterlockedExchange(&play->tick_queued, 0);
      return 0;
    }
    case WM_SIZE:
      ++play->timing.resize_messages;
      publish_client_size(play, LOWORD(l),
          (int)HIWORD(l) - (play->fullscreen ? 0 : control_height(play)));
      InvalidateRect(window, NULL, FALSE);
      return 0;
    case WM_PAINT:
      // WM_SIZE can trigger its own paint inside the modal loop. A synchronous
      // tick paint already selected its picture for this flip.
      if (play->sizing && !play->uncapped && !play->painting_tick) advance(play);
      present_note('B', play->visible.index, 0, 0, 0, 0, 0);
      paint(play);
      return 0;
    case WM_ERASEBKGND:
      return 1;
    case WM_DROPFILES: {
      HDROP drop = (HDROP)w;
      wchar_t file[MAX_MEDIA_PATH];
      if (file_picker_drop(drop, file, MAX_MEDIA_PATH)) media_open(play, file);
      DragFinish(drop);
      return 0;
    }
    case WM_SYSKEYDOWN:
      if (w == VK_RETURN && (l & (1L << 29))) {
        if (!(l & (1L << 30))) toggle_fullscreen(play);
        return 0;
      }
      break;
    case WM_SYSCHAR:
      if (w == VK_RETURN) return 0;
      break;
    case WM_KEYDOWN:
      cancel_video_click(play);
      if ((w == VK_OEM_COMMA || w == VK_OEM_PERIOD || w == VK_DECIMAL) &&
          (GetKeyState(VK_CONTROL) & 0x8000)) {
        if (!(HIWORD(l) & KF_REPEAT)) seek_keyframe(play, w != VK_OEM_COMMA);
        return 0;
      }
      if (HIWORD(l) & KF_REPEAT) {
        if (play->step_key && play->step_key == w && !play->step_repeating) {
          play->step_repeating = true;
          begin_held_playback(play);
        }
        return 0;
      }
      if (w >= '0' && w <= '9') {
        seek_tenth(play, (unsigned)(w - '0'));
        return 0;
      }
      if (w >= VK_NUMPAD0 && w <= VK_NUMPAD9) {
        seek_tenth(play, (unsigned)(w - VK_NUMPAD0));
        return 0;
      }
      switch (w) {
        case VK_ESCAPE:
        case 'Q': DestroyWindow(window); break;
        case 'O': open_dialog(play); break;
        case 'E': export_png(play); break;
        case 'D': diagnostics(play, true); break;
        case 'G': go_to_position(play); break;
        case 'R': toggle_refresh_match(play); break;
        case 'I':
          play->info = !play->info;
          // Coalesce the overlay with the next playback tick. Submitting
          // the current picture again here can take the next one's slot
          // and leave 60 Hz video one refresh late until playback pauses.
          play->paint_waiting = true;
          break;
        case VK_SPACE:
          if (play->path[0]) {
            bool held = play->held_playback;
            release_step_key(play, false);
            if (!held && play->pending_step) {
              play->resume_after_step = !play->resume_after_step;
            } else if (!held) {
              pause_playback(play, !play->paused);
            }
            notice(play, play->paused ? L"Paused" : L"Playing");
          }
          break;
        case 'L': toggle_loop(play); break;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
        case 'A': cycle_audio(play); break;
#endif
#ifdef WUFFS_VIEWER_SUBTITLES
        case 'S': cycle_subtitles(play); break;
#endif
        case VK_LEFT:
        case VK_RIGHT: seek_seconds(play, w == VK_RIGHT); break;
        case VK_HOME:
        case VK_END: {
          if (!play->path[0]) break;
          release_step_key(play, false);
          struct vp9_seek_position position = {.by_frame = true,
                                              .frame = w == VK_END ? UINT64_MAX : 0};
          seek_position(play, &position, wants_forward_playback(play));
          break;
        }
        case VK_OEM_COMMA:
        case VK_OEM_PERIOD:
        case VK_DECIMAL:
          if (play->paused || play->held_playback) {
            release_step_key(play, false);
            play->step_key = w;
            play->step_direction = w == VK_OEM_COMMA ? -1 : 1;
          }
          break;
      }
      return 0;
    case WM_KEYUP:
      if (play->step_key == w) {
        release_step_key(play, true);
        return 0;
      }
      break;
    case WM_KILLFOCUS:
      cancel_video_click(play);
      if (play->fullscreen) reset_fullscreen_cursor(play);
      release_step_key(play, false);
      break;
    case WM_DESTROY:
      cancel_video_click(play);
      if (play->fullscreen_cursor_hidden) reset_fullscreen_cursor(play);
      poll_display_feedback(play);
      if (play->display_power_notification) {
        UnregisterPowerSettingNotification(play->display_power_notification);
        play->display_power_notification = NULL;
      }
      if (play->diagnostics) DestroyWindow(play->diagnostics);
      SetEvent(play->stop);
      EnterCriticalSection(&play->mutex);
      WakeAllConditionVariable(&play->changed);
      LeaveCriticalSection(&play->mutex);
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
      if (play->audio) audio_output_stop(play->audio);
      if (play->preview) audio_preview_stop(play->preview);
#endif
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(window, message, w, l);
}

static bool start_window_threads(struct playback* play) {
  play->decoder = (HANDLE)_beginthreadex(NULL, 0, decode_thread, play, 0, NULL);
  play->counter = (HANDLE)_beginthreadex(NULL, 0, count_thread, play, 0, NULL);
  play->ticker = (HANDLE)_beginthreadex(NULL, 0, tick_thread, play, 0, NULL);
  // The ticker wakes the window thread for every paint: at normal priority
  // other processes' threads held it off for up to 23 ms under load, and
  // the paint missed its refresh. It runs at the window thread's priority.
  if (play->ticker) SetThreadPriority(play->ticker, THREAD_PRIORITY_HIGHEST);
  return play->decoder && play->counter && play->ticker;
}

static void close_thread(HANDLE thread) {
  if (thread) {
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
  }
}

static bool startup_has_error_stream(void) {
  HANDLE diagnostic = GetStdHandle(STD_ERROR_HANDLE);
  return diagnostic && diagnostic != INVALID_HANDLE_VALUE &&
      GetFileType(diagnostic) != FILE_TYPE_UNKNOWN;
}

void vp9_startup_error(const wchar_t* message) {
  if (startup_has_error_stream()) {
    fwprintf(stderr, L"vp9viewer: %ls\n", message);
  } else {
    MessageBoxW(NULL, message, L"Moonshot", MB_OK | MB_ICONERROR);
  }
}

int vp9_show_window(const wchar_t* path, unsigned threads, bool diagnose,
                    const wchar_t* trace_path, bool match_refresh, bool force_gdi, bool uncapped,
                    unsigned ahead, enum vp9_chapter_mode ordered_chapters) {
  struct playback play = {0};
  play.volume = 100;
  swprintf(play.control_status, sizeof play.control_status / sizeof *play.control_status, L"No media");
  LARGE_INTEGER frequency;
  if (!QueryPerformanceFrequency(&frequency) || !frequency.QuadPart ||
      !InitializeCriticalSectionEx(&play.mutex, 0, 0)) {
    vp9_startup_error(L"Could not initialize the playback clock or queue.");
    return 1;
  }
  if (trace_path && !vp9_trace_open(&play.trace, trace_path)) {
    DeleteCriticalSection(&play.mutex);
    vp9_startup_error(L"Could not create the playback trace. Choose a new writable file.");
    return 1;
  }
  play.threads = threads;
  play.ordered_chapters = ordered_chapters;
  vp9_bitmap_convert_threads(threads);
  {
    // Test hook: MOONSHOT_CONVERT_THREADS (1-8) sets the conversion threads
    // apart from decoding, so test_avsync.py can make conversion the
    // bottleneck on any machine.
    wchar_t* value = NULL;
    size_t length = 0;
    if (!_wdupenv_s(&value, &length, L"MOONSHOT_CONVERT_THREADS") && value) {
      unsigned convert = (unsigned)wcstoul(value, NULL, 10);
      if (convert >= 1 && convert <= 8) vp9_bitmap_convert_threads(convert);
    }
    free(value);
    value = NULL;
    if (!_wdupenv_s(&value, &length, L"MOONSHOT_PRESENT_LOG") && value) {
      present_log = calloc(PRESENT_LOG_EVENTS, sizeof *present_log);
      free(value);
      value = NULL;
    }
    if (!_wdupenv_s(&value, &length, L"MOONSHOT_TEST_SPARSE_FEEDBACK") && value) {
      unsigned refreshes = (unsigned)wcstoul(value, NULL, 10);
      if (refreshes <= 600) play.test_sparse_feedback = refreshes;
    }
    free(value);
  }
  // Starvation order: video gives way first, then audio; the controls never.
  // Audio threads use MMCSS (audio-output.c). This window thread handles input
  // and presents, so it runs above the decoder, tile and conversion threads,
  // which stay at normal priority. It never waits on decoding or audio work:
  // the playback mutex is held only for queue bookkeeping.
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  if (ahead && (ahead < 2 || ahead > QUEUE_SIZE)) {
    DeleteCriticalSection(&play.mutex);
    return 1;
  }
  play.ahead = ahead;
  play.uncapped = uncapped;
  play.counter_frequency = (double)frequency.QuadPart;
  play.looping = true;
  play.stream_rate = SOURCE_AUDIO_RATE;
  play.target_stream_rate = SOURCE_AUDIO_RATE;
  play.match_refresh = match_refresh;
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_MP4_AUDIO)
  // Refresh matching resamples 1001/1000 in Wuffs onto a 48 kHz endpoint.
  // The stage uses the Wuffs AAC resampler, built with MP4 audio.
  audio_output_set_speed_ops(&audio_speed_wuffs);
#endif
  play.diagnose = diagnose;
#ifdef WUFFS_VIEWER_AVC
  enable_nonref_skipping();
  avc_play_recover_zeros = true;
#endif
#ifdef WUFFS_VIEWER_MP4_AUDIO
  mp4_audio_recover_zeros = true;
#endif
  InitializeConditionVariable(&play.changed);
  play.stop = CreateEventW(NULL, TRUE, FALSE, NULL);
  play.renderer = vp9_renderer_create();
#ifdef WUFFS_VIEWER_SUBTITLES
  play.sub_choice = SUB_CHOICE_AUTO;
#endif
  if (play.renderer) {
    vp9_renderer_set_gdi(play.renderer, force_gdi);
    vp9_renderer_set_uncapped(play.renderer, uncapped);
    // The device takes a few hundred milliseconds to create. Create it while
    // the media opens, so that the first paint does not block the window.
    vp9_renderer_prepare(play.renderer);
  }

  HINSTANCE instance = GetModuleHandleW(NULL);
  WNDCLASSW cls = {0};
  cls.style = CS_DBLCLKS;
  cls.lpfnWndProc = window_proc;
  cls.hInstance = instance;
  cls.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(MOONSHOT_ICON_ID));
  cls.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512));
  // The surface Windows shows before the first paint, and in newly exposed
  // areas while sizing, is black instead of white.
  cls.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
#ifdef WUFFS_AV1_EXTRACT
  cls.lpszClassName = L"MoonshotAv1Experimental";
#else
  cls.lpszClassName = L"MoonshotVp9Viewer";
#endif
  RECT work = {0};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  int width = work.right - work.left;
  int height = work.bottom - work.top;
  HWND window = NULL;
  int result = 1;
  if (play.stop && play.renderer && RegisterClassW(&cls)) {
    window = CreateWindowExW(0, cls.lpszClassName, L"Moonshot", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, width > 0 && width < 1120 ? (width * 9) / 10 : 1040,
        height > 0 && height < 760 ? (height * 9) / 10 : 700, NULL, NULL, instance, &play);
  }
  if (window && start_window_threads(&play)) {
    // The initial rate decision can precede WM_MOVE on a hidden window.
    refresh_monitor(&play, false);
    play.display_power_notification = RegisterPowerSettingNotification(window, &session_display_status,
                                                                      DEVICE_NOTIFY_WINDOW_HANDLE);
    DragAcceptFiles(window, TRUE);
    HMENU menu = GetSystemMenu(window, FALSE);
    if (menu) {
      InsertMenuW(menu, SC_CLOSE, MF_BYCOMMAND | MF_STRING, OPEN_DIAGNOSTICS,
                  L"Playback &diagnostics…\tD");
      InsertMenuW(menu, SC_CLOSE, MF_BYCOMMAND | MF_STRING, GO_TO_POSITION,
                  L"&Go to position…\tG");
      InsertMenuW(menu, SC_CLOSE, MF_BYCOMMAND | MF_STRING |
                  (match_refresh ? MF_CHECKED : MF_UNCHECKED), MATCH_REFRESH,
                  L"Match fractional rates to display\tR");
    }
    title_update(&play);
    STARTUPINFOW startup = {.cb = sizeof startup};
    GetStartupInfoW(&startup);
    play.show_on_first_media = path &&
        (!(startup.dwFlags & STARTF_USESHOWWINDOW) || startup.wShowWindow != SW_HIDE);
    if (path && !media_open(&play, path)) {
      play.show_on_first_media = false;
      notice(&play, L"Could not open that path");
    }
    if (!play.show_on_first_media) show_viewer(window);
    if (diagnose && !startup_has_error_stream()) diagnostics(&play, true);
    MSG message;
    int retrieved;
    while ((retrieved = GetMessageW(&message, NULL, 0, 0)) > 0) {
      if (play.diagnostics &&
          (message.hwnd == play.diagnostics || IsChild(play.diagnostics, message.hwnd))) {
        if (message.message == WM_KEYDOWN && message.wParam == VK_ESCAPE) {
          DestroyWindow(play.diagnostics);
          continue;
        }
        if (IsDialogMessageW(play.diagnostics, &message)) continue;
      }
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
    if (retrieved < 0 && IsWindow(window)) DestroyWindow(window);
    result = retrieved == 0 ? 0 : 1;
  } else {
    vp9_startup_error(L"Could not initialize the playback window, renderer, or decoder workers.");
    if (window) DestroyWindow(window);
  }
  close_thread(play.ticker);
  close_thread(play.counter);
  close_thread(play.decoder);
#ifdef WUFFS_VIEWER_SUBTITLES
  subtitles_close(&play);
  sub_renderer_destroy(play.sub_renderer);
#endif
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play.preview) audio_preview_release(play.preview);
  if (play.audio) {
    report_audio(&play);
    audio_output_destroy(play.audio);
  }
  audio_route_destroy(play.route);
#endif
  video_index_release(play.index);
  if (play.stop) CloseHandle(play.stop);
  if (play.font) DeleteObject(play.font);
  if (play.status_font) DeleteObject(play.status_font);
  bool used_flip_model = vp9_renderer_is_d3d12(play.renderer);
  vp9_renderer_destroy(play.renderer);
  DeleteCriticalSection(&play.mutex);
  for (unsigned i = 0; i < QUEUE_SIZE; ++i) free(play.queue[i].pixels);
  while (play.cached) free(take_cached(&play, 0).pixels);
  free(play.visible.pixels);
  free(play.bgra.pixels);
  if (play.error) {
    fprintf(stderr, "vp9viewer: %s\n", play.error);
    result = 1;
  }
  if (play.diagnose) {
    fprintf(stderr, "vp9viewer: %s renderer, %llu DXGI presents, %llu display feedback samples.\n",
        used_flip_model ? "D3D12 flip model" : "GDI compatibility",
        (unsigned long long)play.dxgi_presents, (unsigned long long)play.display_feedback);
    fprintf(stderr, "vp9viewer: %llu playback ticks, max gap %.2f ms; "
        "%llu paints, max duration %.2f ms; %llu move/size ticks, max gap %.2f ms; "
        "%llu size messages.\n", (unsigned long long)play.timing.ticks,
        1000 * play.timing.longest_tick_gap, (unsigned long long)play.timing.paints,
        1000 * play.timing.longest_paint, (unsigned long long)play.timing.sizing_ticks,
        1000 * play.timing.longest_sizing_gap, (unsigned long long)play.timing.resize_messages);
    if (play.display_rate.denominator) {
      fprintf(stderr, "vp9viewer: display refresh %u/%u Hz%s; playback rate %u/%u.\n",
          play.display_rate.numerator, play.display_rate.denominator,
          play.display_rate.rational ? "" : " (nominal)",
          play.stream_rate, SOURCE_AUDIO_RATE);
    }
  }
  if (play.avsync.file && fclose(play.avsync.file)) result = 1;
  if (!vp9_trace_finish(&play.trace, frequency.QuadPart)) {
    vp9_startup_error(L"Could not finish saving the playback trace.");
    result = 1;
  }
  wchar_t* log_path = NULL;
  size_t log_length = 0;
  FILE* log_file = NULL;
  if (present_log && !_wdupenv_s(&log_path, &log_length, L"MOONSHOT_PRESENT_LOG") && log_path &&
      !_wfopen_s(&log_file, log_path, L"w")) {
    fprintf(log_file, "# qpc_frequency=%lld\n", (long long)frequency.QuadPart);
    LONG count = present_log_count < PRESENT_LOG_EVENTS ? present_log_count : PRESENT_LOG_EVENTS;
    for (LONG i = 0; i < count; ++i) {
      const struct present_event* e = &present_log[i];
      fprintf(log_file, "%c\t%lld\t%lld\t%lld\t%lld\t%lld\t%lld\t%lld\n", e->kind, (long long)e->qpc,
              (long long)e->v[0], (long long)e->v[1], (long long)e->v[2], (long long)e->v[3],
              (long long)e->v[4], (long long)e->v[5]);
    }
    fclose(log_file);
  }
  free(log_path);
  free(present_log);
  return result;
}
