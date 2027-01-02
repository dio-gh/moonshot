#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <dwmapi.h>
#ifdef small
#undef small  // rpcndr.h aliases this identifier to char.
#endif
#include <process.h>
#include <shellapi.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windowsx.h>

#define WUFFS_IMPLEMENTATION
#include "wuffs-delivery.c"
#undef WUFFS_IMPLEMENTATION

#include "vp9desktop.h"
#include "vp9diagnostics.h"
#include "file-picker.h"
#include "vp9display.h"
#include "vp9render.h"
#include "vp9seek.h"
#include "vp9timeline.h"
#include "vp9window.h"
#include "player-settings.h"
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
#ifdef WUFFS_VIEWER_CLASSIC
#include "avi-audio.h"
#include "../../classic/container.h"
#endif
#endif
#ifdef WUFFS_VIEWER_MP4_AUDIO
#include "mp4-audio.h"
#endif
#ifdef WUFFS_VIEWER_MKV_AUDIO
#include "mkv-audio.h"
#endif
#include "standalone-audio.h"
#if defined(VIEWER_VIDEO_TRACKS) && defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO)
#define VIEWER_SWITCH_VIDEO 1
#endif
#ifdef WUFFS_VIEWER_SUBTITLES
#include "subtitle-index.h"
#include "../../ebml/matroska_avc_aac.h"
#include "subtitle-render.h"
#include "../../subtitle/subtitle_track.h"
#include "wuffs-subtitle.c"
#endif

enum {
  DEFAULT_QUEUE_SIZE = 6,
  QUEUE_SIZE = AV1_PLAY_QUEUE_SLOTS,
  HISTORY_SIZE = 8,
  REPEAT_FRAMES = 48,
  REPEAT_BYTES = 3 * 1024 * 1024,
  REPEAT_SLOTS = VIDEO_MAX_QUEUE_SLOTS + 2,
  HISTORY_BYTES = 64 * 1024 * 1024,
  MAX_MEDIA_PATH = 32768,
  TICK_INTERVAL_MS = 4,
  IDLE_TIMER = 0x4D55,
  IDLE_INTERVAL_MS = 100,
  RECENT_PRESENTS = 8,
  MAX_QUEUED_PRESENTS = 3,
  FULLSCREEN_CURSOR_IDLE_MS = 2000,
  SOURCE_AUDIO_RATE = 48000,
  MATCHED_AUDIO_RATE = 48048,
  PLAYBACK_TICK = WM_APP + 1,
  QUERY_STALL_COUNTERS = WM_APP + 3,
  OPEN_DIAGNOSTICS = 0x1E00,
  GO_TO_POSITION = 0x1E10,
  MATCH_REFRESH = 0x1E20,
  MOONSHOT_ICON_ID = 101,
};

static const GUID session_display_status =
    {0x2b84c20e, 0xad23, 0x4ddf, {0x93, 0xdb, 0x05, 0xff, 0xbd, 0x7e, 0xfc, 0xa5}};

// MOONSHOT_PRESENT_LOG=path: QPC times of the presentation loop (tick wakes,
// advance, paint, Present call and return, frame statistics reports), kept
// in memory and written at exit. A diagnostic: it does no I/O while playing.
#include "player-stage.h"
#include "moon-trace.h"
struct present_event {
  int64_t qpc;
  int64_t v[6];
  char kind;
  DWORD stage_thread;
};
enum { PRESENT_LOG_EVENTS = 1 << 18 };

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
  if (!present_log || present_log_count > PRESENT_LOG_EVENTS) return;
  LONG index = InterlockedIncrement(&present_log_count) - 1;
  if (index >= PRESENT_LOG_EVENTS) return;
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  struct present_event* event = &present_log[index];
  event->qpc = now.QuadPart;
  event->kind = kind;
  if (kind == '@') event->stage_thread = GetCurrentThreadId();
  event->v[0] = a, event->v[1] = b, event->v[2] = c, event->v[3] = d, event->v[4] = e,
  event->v[5] = f;
}

#ifdef WUFFS_VP9_VIEWER
// Retired audio workers can survive the window. Close the recording before
// flushing, and wait only for stores already in progress. Never wait on a
// device, take a lock or write the log on the real-time thread.
static volatile LONG stage_writers;
static void record_stage(int64_t code, int64_t a, int64_t b, int64_t c, int64_t d, int64_t e) {
  if (InterlockedIncrement(&stage_writers) > 0) present_note('@', code, a, b, c, d, e);
  InterlockedDecrement(&stage_writers);
}
#endif

#define CONTROL_CHAPTER_LIMIT 256
struct control_chapter {
  uint64_t uid;
  uint64_t time_ns;
  wchar_t name[96];
  bool visible;
};

// Only the latest transport request survives an asynchronous open.
struct deferred_seek {
  enum { SEEK_IDLE, SEEK_POSITION, SEEK_TENTH, SEEK_KEY, SEEK_RELATIVE, SEEK_RAIL } kind;
  struct vp9_seek_position position;
  unsigned value;
  unsigned rail_last;
  bool from_start;
};

#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
#include "wave.h"
bool vp9_wave_requested;
#endif
struct playback {
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
  struct wave* wave;
  struct wave_scan* wave_worker;
  bool wave_tried, wave_subtitles;
  uint64_t wave_drawn, wave_due;
#endif
  struct thumbnail_worker* thumbnail;
  struct thumbnail_feed* thumbnail_feed;
  struct strip_cache* strip;
  HWND status_label, track_label;
  // Retain the compact transport mirror used by external automation.
  wchar_t transport_status[128];
  const wchar_t* control_state;
  wchar_t control_status[192], control_detail[704];
  bool controls_audio;
  int volume_wheel;  // Signed remainder, strictly less than WHEEL_DELTA in magnitude.
  unsigned volume;
  bool muted;
  bool remember_settings;
  bool controls_hover;
  bool controls_dirty;
  double controls_painted_at;
  double controls_composed_at;
  double seek_feedback_until;
  bool controls_seek;
  bool controls_volume;
  unsigned drag_volume;
  bool drag_muted;
  bool video_click_pressed;
  bool video_click_completed;
  bool video_click_was_playing;
  POINT video_click_origin;
  int controls_x;
  int controls_y;
  unsigned control_chapter_count;
  struct control_chapter control_chapters[CONTROL_CHAPTER_LIMIT];
  // Window thread only. A chapter can start partway through its picture.
  bool chapter_selected;
  int64_t chapter_position;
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
  uint64_t forward_target;  // Live forward decoder, discard output until here.
  unsigned seek_serial;     // Presentation log request ID, window thread writes.
  unsigned opening_seek_serial;  // Request ID at this open or restart after EOF.
  uint64_t total;
  uint64_t completed_cycles;
  bool count_known;
  bool decode_reverse;
  bool decode_reverse_loops;
  struct vp9_video_timing video_timing;
  struct video_index* index;
  struct video_seek_table* seek_table;  // Seeks by time before the index.
  int64_t seek_first_pts;
  int64_t seek_end_pts;  // INT64_MIN: unknown.
  int64_t anchor_ns;     // The time of picture PROVISIONAL_BASE.
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO)
  // Single-use prediction, protected by mutex. Never carries a file or
  // decoder reference from the worker into a later request.
  struct {
    bool pending;
    LONG generation;
    unsigned serial;
    int64_t pts;
  } audio_plan;
#endif
  // Snapshot each provisional plan with its first queued picture. Keep
  // the newest 64 for diagnostics, including the active pass. Rechecking
  // is by decoder generation, even for two seeks to the same timestamp.
  struct {
    LONG generation;
    int64_t anchor_ns, first_pts;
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
#ifdef VIEWER_SWITCH_VIDEO
  struct video_request video_request;
  // Retain the active view set until its replacement index publishes.
  struct video_views views;
  wchar_t video_notice[224];
#endif
  bool choices_known;
  uint64_t track_id;  // Window thread writes under the mutex. Zero means automatic.
  volatile LONG track_generation;
#ifdef WUFFS_VIEWER_MP4_AUDIO
  struct audio_history* extent_history;
#endif
  wchar_t audio_notice[144];
#endif
  const struct standalone_audio* solo;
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
  unsigned playing_seek;  // A playing, indexed restart, under the queue mutex.
  double seek_restart_seconds;
  bool producer_waiting;
  struct bitmap queue[QUEUE_SIZE];
  // Only for a repeated indexed seek. Copies waiting for window retirement,
  // never pointers into live decoder storage. Protected by the queue mutex.
  struct bitmap compact[REPEAT_SLOTS];
  bool repeat_seek, repeat_ready;

  // Window thread only.
  struct bitmap visible;
  struct bitmap bgra;  // Window thread only. AV1 queued frames remain packed.
  struct bitmap history[REPEAT_FRAMES];
  size_t cached_bytes;
  unsigned cached;
  unsigned replay;  // Ordered history pictures before the live FIFO.
  bool paused;
  bool looping;
  uint64_t stop_cycle;  // Exclusive cycle number when looping is disabled.
  bool info;
  bool ended;
  bool sizing;
  bool resize_settling;
  bool painting_tick;
  uint64_t painted_resize;  // WM_SIZE serial of the last successful paint.
  bool picture_unpainted;
  bool moving_selection;  // Ordinary playback selected this picture for display.
  bool display_power_off;
  bool fullscreen;
  bool changing_mode;
  bool destroying;
  unsigned paint_depth;
  bool mode_pending;
  double mode_deadline;
  uint64_t mode_after_present;
  bool fullscreen_cursor_hidden;
  ULONGLONG fullscreen_cursor_activity;
  POINT fullscreen_cursor_position;
  LONG_PTR windowed_style;
  WINDOWPLACEMENT windowed_placement;
  bool caption_pressed;
  POINT caption_origin;
  LPARAM caption_down;
  bool fit_next;
  bool fit_idle;
  struct deferred_seek deferred;
  bool recheck_rate_after_scan;
  bool pending_step;
  bool new_anchor;  // The old provisional number belongs to another seek.
  bool audition_step;
  bool resume_after_step;
  bool stepped;
  bool reposition;
  bool resume_wait;
  bool seek_picture_pending;  // A selected target has not yet been submitted.
  double seek_picture_wait_since;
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
  bool revealing_media;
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
    bool waited;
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
  uint32_t raw_present, raw_chain;  // Before the sparse feedback test hook.
  uint32_t submit_id[RECENT_PRESENTS];  // Present IDs and the QPC when Present
  int64_t submit_qpc[RECENT_PRESENTS];  // returned, to count the queue at a report.
  unsigned matching_delay_samples;
  uint32_t last_observed_present;
  uint32_t last_observed_refresh;
  uint32_t last_predicted_refresh;
  bool resync_after_clock_change;
  double seek_resume_at;  // Actual clock release, independent of audio alignment.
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
  // Window thread only. Maintain counts even while the overlay is hidden.
  wuffs_delivery__counter losses;
  uint64_t decoder_skips_seen;
  uint64_t painted_losses, painted_recent;
  bool painted_incomplete;
  bool timed_picture;  // A new paced selection has not yet been submitted.
  bool display_active;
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
    int64_t last_painted_pts;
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
  struct sub_survey* sub_survey;  // Retain under mutex before the count pass.
  const struct sub_track* sub_explicit;
  bool sub_prefetched;
  bool sub_landing_pending;
  int64_t sub_landing_pts;
  // Window thread only. No borrowed track, decoder or file survives a failed hint.
  struct {
    bool pending;
    bool language_known, japanese, ordered, awaiting_packet;
    unsigned attempts;
    unsigned serial;
    LONG generation, media;
    uint64_t frame;
    int64_t pts;
  } sub_retry;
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
  bool silent_clock;
  double resume_anchor_until;  // Bound lookahead on a stationary post-pause clock.
  bool audio_only;
  bool audio_origin;
  bool audio_done;
  bool audio_handoff;
  bool audio_seek;
  bool seek_audio_prepared;
  int64_t seek_audio_target;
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
  bool retain_motion;   // Conversion budget during sustained omissions.
  double skip_clock_at, skip_clock_speed;
  int64_t skip_clock_media_ns;
  uint64_t skipped_pictures;  // Decoded but neither converted nor shown.
  uint64_t decoder_position;  // Last forward picture handled in cycle 0.
  uint64_t last_skipped_index;  // Omitted under the previous clock in this generation.
  bool have_decoder_position;
  uint64_t decoded_frames;  // Pictures published by the decoder, under the mutex.
};

static void request_playback_tick(struct playback* play) {
  if (!InterlockedExchange(&play->tick_queued, 1) &&
      !PostMessageW(play->window, PLAYBACK_TICK, 0, 0)) InterlockedExchange(&play->tick_queued, 0);
}

#ifdef VIEWER_HAS_AV1
struct av1_recovery {
  unsigned serial, omitted;
  uint16_t recent_skips;  // Last 16 late decisions before motion retention.
  int64_t first_pts, best_pts;
  double speed, first_at, best_at, spent_ns;
  bool charge;
};
#endif

// One unpublished destination. The coordinator enters at most one
// callback before synchronizing with the preceding conversion. It alone
// obtains native pins, and the worker owns its pin through publication.
struct pending_view {
  struct vp9_play_frame frame;
  struct bitmap* bitmap;
  LARGE_INTEGER entered;
  int width, height;
  size_t cells, seek_budget;
  double sample_seconds;
  bool offer, trace, hdr, ok;
  PTP_WORK work;
};

struct decode_job {
  struct pending_view pending;
  PTP_WORK view_work;  // Created lazily, joined before every reuse.
  bool view_attempted;
  struct playback* play;
  LONG generation;
  uint64_t first_index;
  unsigned seek_serial;
  uint64_t count;
  uint64_t cycle;
  bool reverse;
  bool repeat_seek, repeat_checked;
  bool have_reverse_index;
  uint64_t last_reverse_index;
  int64_t last_exit;  // QPC when the previous published picture returned to the decoder.
  int64_t last_publish;  // Last conversion actually queued, unlike a skipped output.
  bool restart_pending;
  bool publish_plan;
  int64_t anchor_ns;
  size_t queue_budget;
  bool startup_checked;
  bool startup_full;
  size_t opening_reserve;
  struct viewer_seek_info plan;  // Private to this decoder until the first picture.
  double convert_recent[16];  // The latest conversion costs, for their minimum.
  unsigned convert_count;
  double decode_recent[VIDEO_SKIP_WINDOW];  // The latest decode costs, for their mean.
  unsigned decode_count;
#ifdef VIEWER_HAS_AV1
  struct av1_recovery recovery;
#endif
};

struct count_job {
  struct playback* play;
  LONG generation;
};

static bool running(struct playback* play) {
  return WaitForSingleObject(play->stop, 0) == WAIT_TIMEOUT;
}

static void catchup_ready_locked(struct video_catchup* c, double at) {
  // Charge the actual time from committing to the restart through the
  // first decoded conversion, including draining the previous generation.
  // A slow first picture must not immediately buy another expensive open.
  c->measuring = false;
  c->retry_after = at + fmax(0, at - c->jump_time);
}

static bool decode_current(void* context) {
  struct decode_job* job = context;
  return running(job->play) && InterlockedCompareExchange(
      &job->play->decoder_generation, 0, 0) == job->generation &&
      InterlockedCompareExchange(&job->play->canceled_decoder_generation, 0, 0) != job->generation;
}

#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO)
static void planned_audio_pts(void* context, int64_t pts) {
  struct decode_job* job = context;
  struct playback* play = job->play;
  if (pts == INT64_MIN) return;
  EnterCriticalSection(&play->mutex);
  bool send = decode_current(job) && job->seek_serial == play->seek_serial;
  if (send) {
    play->audio_plan.pending = true;
    play->audio_plan.generation = job->generation;
    play->audio_plan.serial = job->seek_serial;
    play->audio_plan.pts = pts;
  }
  LeaveCriticalSection(&play->mutex);
  if (send) request_playback_tick(play);
}
#endif

static bool count_current(void* context) {
  struct count_job* job = context;
  return running(job->play) && InterlockedCompareExchange(
      &job->play->media_generation, 0, 0) == job->generation;
}

#if defined(WUFFS_VIEWER_AV1) || defined(WUFFS_VIEWER_MP4_AUDIO)
static void control_chapter_name(struct control_chapter* chapter, const uint8_t* name, size_t length) {
  wchar_t text[384];
  if (!name || !length || length > sizeof text / sizeof *text) return;
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)name, (int)length,
                              text, sizeof text / sizeof *text);
  if (n <= 0) return;
  if ((size_t)n >= sizeof chapter->name / sizeof *chapter->name) {
    n = (int)(sizeof chapter->name / sizeof *chapter->name) - 1;
    if (text[n - 1] >= 0xD800 && text[n - 1] <= 0xDBFF) --n;
  }
  for (int j = 0; j < n; ++j) chapter->name[j] = text[j] < 32 ? L' ' : text[j];
  chapter->name[n] = 0;
}

static void publish_control_chapters(struct count_job* job, struct control_chapter* chapters,
                                     size_t count) {
  struct playback* play = job->play;
  // Simple chapter atoms need not be stored in chronological order.
  // Keep ties stable so nested entries retain their original ordering.
  for (size_t i = 1; i < count; ++i) {
    struct control_chapter c = chapters[i];
    size_t j = i;
    while (j && chapters[j - 1].time_ns > c.time_ns) {
      chapters[j] = chapters[j - 1];
      --j;
    }
    chapters[j] = c;
  }
  EnterCriticalSection(&play->mutex);
  if (count_current(job)) {
    memcpy(play->control_chapters, chapters, count * sizeof *chapters);
    play->control_chapter_count = (unsigned)count;
  }
  LeaveCriticalSection(&play->mutex);
}
#endif

#ifdef WUFFS_VIEWER_MP4_AUDIO
static void survey_mp4(struct count_job* job, FILE* file, struct audio_choices* choices) {
  struct mp4_chapter_mark* marks = calloc(CONTROL_CHAPTER_LIMIT, sizeof *marks);
#ifdef VIEWER_SWITCH_VIDEO
  size_t count = mp4_audio_survey(file, choices, marks, CONTROL_CHAPTER_LIMIT,
                                  count_current, job, video_iso_supported);
#else
  size_t count = mp4_audio_choices_with_chapters(file, choices, marks, CONTROL_CHAPTER_LIMIT,
                                                 count_current, job);
#endif
  if (count && count_current(job)) {
    struct control_chapter* chapters = calloc(count, sizeof *chapters);
    if (chapters) {
#ifdef WUFFS_VIEWER_SUBTITLES
      wuffs_subtitle__text_lexer* lexer = wuffs_subtitle__text_lexer__alloc();
#endif
      for (size_t i = 0; i < count; ++i) {
        chapters[i].visible = true;
        chapters[i].time_ns = marks[i].time_ns;
        const uint8_t* name = marks[i].name;
        size_t length = marks[i].name_length;
#ifdef WUFFS_VIEWER_SUBTITLES
        // A QuickTime text sample may start with a UTF-16 BOM (TN2174).
        // Reuse the text decoder only. No subtitle markup is interpreted.
        uint8_t utf8[2 * sizeof marks[i].name + 4];
        if (lexer) {
          wuffs_base__slice_u8 src = wuffs_base__make_slice_u8(marks[i].name, length);
          uint32_t bom = wuffs_subtitle__text_lexer__utf16_bom(lexer, src);
          if (bom) {
            length = (size_t)wuffs_subtitle__text_lexer__utf16_to_utf8(
                lexer, wuffs_base__make_slice_u8(utf8, sizeof utf8), src, bom == 2);
            name = utf8;
          }
        }
#endif
        control_chapter_name(&chapters[i], name, length);
      }
#ifdef WUFFS_VIEWER_SUBTITLES
      free(lexer);
#endif
      publish_control_chapters(job, chapters, count);
      free(chapters);
    }
  }
  free(marks);
}
#endif

#ifdef WUFFS_VIEWER_AV1
static void publish_matroska_chapters(struct count_job* job,
                                      const struct matroska_chapter_data* data,
                                      const struct matroska_program* program) {
  struct matroska_chapter_mark marks[CONTROL_CHAPTER_LIMIT];
  size_t count = program ? min(program->mark_count, CONTROL_CHAPTER_LIMIT)
                         : matroska_chapter_marks(data, 0, marks, CONTROL_CHAPTER_LIMIT);
  if (!count) return;
  struct control_chapter* chapters = calloc(count, sizeof *chapters);
  if (!chapters) return;
  for (size_t i = 0; i < count; ++i) {
    chapters[i].visible = true;
    if (program) {
      const struct matroska_program_mark* m = &program->marks[i];
      chapters[i].uid = m->uid;
      chapters[i].time_ns = m->time_ns;
      control_chapter_name(&chapters[i], m->name, m->name_length);
    } else {
      chapters[i].uid = marks[i].uid;
      chapters[i].time_ns = marks[i].time_ns;
      control_chapter_name(&chapters[i], marks[i].name, marks[i].name_length);
    }
  }
  publish_control_chapters(job, chapters, count);
  free(chapters);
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

#ifdef VIEWER_HAS_AV1
static bool store_video(struct bitmap* b, const struct vp9_play_frame* f, int w, int h,
                        bool hdr10, bool forward, bool pinned) {
#ifdef _WIN64
  // Only an eligible clean AV1 display callback can grant a loan. Pin
  // before conversion. View and native samples then travel as one owner.
  if (pinned || (forward && w > 0 && h > 0 && !hdr10 && f->depth == 8 && !f->missing &&
      video_av1_bursts(f, 0, false) &&
      av1_play_pin(f->i420, &b->native_owner, &b->release_native))) {
    if (b->capacity >= (f->bytes + 3) / 4) {
      uint32_t vw, vh;
      av1_view_size(f, w, h, &vw, &vh);
      if (b->capacity >= (size_t)vw * vh + (f->bytes + 3) / 4) {
        free(b->pixels);
        b->pixels = NULL;
        b->capacity = 0;
      }
    }
    if (!av1_convert(b, f, w, h)) {
      video_unpin(b);
      return false;
    }
    b->av1 = *f;
    b->view_offset = 0;
    b->view_width = b->width;
    b->view_height = b->height;
    b->width = f->width;
    b->height = f->height;
    b->render_width = f->render_width ? f->render_width : f->width;
    b->render_height = f->render_height ? f->render_height : f->height;
    b->timestamp_ns = f->timestamp_ns;
    return true;
  }
#else
  (void)forward;
  (void)pinned;
#endif
  return av1_store_output(b, f, w, h, hdr10);
}
#endif

#ifdef WUFFS_VIEWER_AV1
static void thumbnail_confirm_locked(struct playback* play, LONG generation, int64_t anchor,
    int64_t first_pts, const struct viewer_seek_info* info, uint64_t count);
#endif
static void thumbnail_defer_locked(struct playback* play, uint64_t frame, int64_t pts);
#ifdef VIEWER_HAS_AV1
static bool thumbnail_decoded_source(struct playback* play, LONG generation,
    const struct vp9_play_frame* f, const struct bitmap* view, bool late);
static void thumbnail_decoded(struct playback* play, LONG generation,
                              const struct vp9_play_frame* frame);
#endif
static bool thumbnail_decoded_view(struct playback* play, LONG generation,
                                   const struct vp9_play_frame* frame, const struct bitmap* view);

static bool publish_view(struct decode_job* job);

#if defined(VIEWER_HAS_AV1) && defined(_WIN64)
static void CALLBACK scheduled_view(PTP_CALLBACK_INSTANCE instance, void* context, PTP_WORK work) {
  (void)instance;
  (void)work;
  struct decode_job* job = context;
  job->pending.ok = publish_view(job);
}
#endif

// Do not hold the queue lock across this join. A cancelled worker
// must reacquire it to retire its unpublished destination and pin.
static bool finish_view(struct decode_job* job) {
  if (!job->pending.work) return true;
  WaitForThreadpoolWorkCallbacks(job->pending.work, FALSE);
  job->pending.work = NULL;
  return job->pending.ok;
}

static bool enqueue_frame(void* context, const struct vp9_play_frame* frame) {
  struct decode_job* job = context;
  MS_TRACE(OUTPUT_READY, job->generation, frame->index, frame->timestamp_ns, frame->skipped);
  if (!finish_view(job)) return false;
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
    if (!decode_current(job)) {
      LeaveCriticalSection(&play->mutex);
      return false;
    }
    ++play->skipped_pictures;
    ++play->decoded_frames;
    if (!job->reverse && !job->cycle) {
      play->last_skipped_index = max(play->last_skipped_index, index);
      play->decoder_position = index;
      play->have_decoder_position = true;
    }
    LeaveCriticalSection(&play->mutex);
    return true;
  }
  // Optional producer timeline for forward playback. d marks a decoded
  // output before the mutex, w/y bracket a full-ring wait, c is the
  // conversion decision, s an omission and m a publication. The last two
  // fields are ready and slots when holding the mutex. A cancelled wait
  // can end under an obsolete generation without a publication.
  bool trace_output = present_log && !job->reverse && !job->cycle;
  if (trace_output)
    present_note('d', job->seek_serial, job->generation, index, frame->timestamp_ns, 0, 0);
  EnterCriticalSection(&play->mutex);
  unsigned limit = play->ahead ? play->ahead : DEFAULT_QUEUE_SIZE;
  size_t budget = VIDEO_DEFAULT_QUEUE_BYTES;
#if defined(VIEWER_HAS_AV1) && defined(_WIN64)
  size_t seek_budget = 0;
#endif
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
  else {
    limit = av1_queue_limit(cells * 4, play->ahead);
    bool av2 = !play->uncapped && video_av2_bursts(frame, play->ahead, job->reverse);
    if (av2 || video_av1_bursts(frame, play->ahead, job->reverse)) {
      if (!play->slots && !job->queue_budget && decode_current(job)) {
        // The initial snapshot caps any later grant. Each extension also
        // needs fresh memory evidence and a safe physical ring layout.
        MEMORYSTATUSEX memory = {.dwLength = sizeof memory};
        job->queue_budget = GlobalMemoryStatusEx(&memory)
            ? video_av1_budget(memory.ullAvailPhys, memory.ullAvailPageFile, play->queue)
            : VIDEO_DEFAULT_QUEUE_BYTES;
#ifdef _WIN64
        if (!av2)
          job->opening_reserve = video_av1_reserve_budget(memory.ullAvailPhys, memory.ullAvailPageFile);
        if (!av2 && job->seek_serial && job->seek_serial == play->playing_seek && job->restart_pending &&
            job->last_exit && job->first_index == index && frame->depth == 8 &&
            frame->bytes > (32u << 20) && play->index) {
          int64_t pts, end;
          if (video_index_frame_interval(play->index, index, &pts, &end)) {
            double elapsed = (double)(entered.QuadPart - job->last_exit) / play->counter_frequency;
            seek_budget = video_av1_seek_budget(memory.ullAvailPhys, memory.ullAvailPageFile,
                                                elapsed, pts, end);
          }
        }
#endif
      }
      size_t fallback = av2 ? VIDEO_DEFAULT_QUEUE_BYTES : VIDEO_BURST_QUEUE_BYTES;
      if (job->queue_budget > fallback && !(index % 64)) {
        MEMORYSTATUSEX available = {.dwLength = sizeof available};
        uint64_t floor = UINT64_C(4) * job->queue_budget;
        if (!GlobalMemoryStatusEx(&available) || available.ullAvailPhys < floor ||
            available.ullAvailPageFile < floor) job->queue_budget = fallback;
      }
      if (job->queue_budget) budget = job->queue_budget;
      limit = video_av1_burst_limit(cells * 4, budget, limit);
    }
  }
#endif
  if (!play->slots && decode_current(job)) {
    // Configure the ring once per decoder generation. Only this producer
    // releases old unpublished slots, after the previous writer has stopped.
    play->slots = limit;
    play->prime_count = play->ahead ? limit : (frame->depth ? min(limit, 4u) : 1);
    for (unsigned i = 0; i < QUEUE_SIZE; ++i) {
      if (i >= limit) {
        video_dispose(play->queue[i]);
        play->queue[i] = (struct bitmap){0};
      } else {
        video_trim_slot_budget(&play->queue[i], cells, limit, budget);
      }
    }
  }
  if (limit > play->slots) limit = play->slots;
  while (play->ready >= limit && decode_current(job)) {
    play->producer_waiting = true;
    MS_TRACE(OUTPUT_BLOCKED, job->generation, index, play->ready, limit);
    if (trace_output)
      present_note('w', job->seek_serial, job->generation, index, frame->timestamp_ns,
                   play->ready, play->slots);
    SleepConditionVariableCS(&play->changed, &play->mutex, INFINITE);
    MS_TRACE(OUTPUT_WAKE, job->generation, index, play->ready, play->decoder_generation);
    if (trace_output)
      present_note('y', job->seek_serial, job->generation, index, frame->timestamp_ns,
                   play->ready, play->slots);
  }
  play->producer_waiting = false;
  // A media change can reset slots to zero during the wait.
  if (!decode_current(job)) {
    LeaveCriticalSection(&play->mutex);
    return false;
  }
  if (play->forward_target && !job->cycle) {
    // Decode dependencies on this pass without converting unwanted views.
    if (index < play->forward_target) {
      play->decoder_position = index;
      play->have_decoder_position = true;
      ++play->decoded_frames;
      LeaveCriticalSection(&play->mutex);
      return true;
    }
    play->forward_target = 0;
    job->seek_serial = play->seek_serial;
    job->restart_pending = true;
  }
  if (job->restart_pending && !job->reverse)
    present_note('T', job->seek_serial, job->generation, index, frame->timestamp_ns, 0, 0);
  // This picture's decode time joins the gate's samples after its own
  // decision, as in skip_model.py. The first after a restart includes opening.
  bool sample = job->last_exit && !job->restart_pending;
  double sample_seconds = (double)(entered.QuadPart - job->last_exit) / play->counter_frequency;
  if (trace_output)
    present_note('c', job->seek_serial, job->generation, index, frame->timestamp_ns,
                 play->ready, play->slots);
  bool skipped = !job->reverse && !job->cycle &&
                 skip_late_picture_locked(play, job, frame, entered.QuadPart);
  if (sample) job->decode_recent[job->decode_count++ % VIDEO_SKIP_WINDOW] = sample_seconds;
  if (!job->reverse && !job->cycle) {
    play->decoder_position = index;
    play->have_decoder_position = true;
    if (skipped) {
      if (trace_output)
        present_note('s', job->seek_serial, job->generation, index, frame->timestamp_ns,
                     play->ready, play->slots);
      play->last_skipped_index = max(play->last_skipped_index, index);
      LeaveCriticalSection(&play->mutex);
      LARGE_INTEGER left;
      QueryPerformanceCounter(&left);
      job->last_exit = left.QuadPart;
#ifdef VIEWER_HAS_AV1
      // The decoded picture is about to disappear. Account a bounded
      // sample in the next decode interval without publishing this slot.
      if (!play->uncapped && !job->restart_pending && frame->depth == 8 &&
          (uint64_t)frame->width * frame->height > 3840 * 2160)
        thumbnail_decoded_source(play, job->generation, frame, NULL, true);
#endif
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
  // Only an unpublished slot is safe to borrow. Never make a first
  // picture or an empty queue wait for a preview.
  bool offer_view = !play->uncapped && !job->reverse && !job->restart_pending &&
      !play->forward_target && play->ready &&
      play->ready >= min(play->prime_count, slots - 1);
#if defined(VIEWER_HAS_AV1) && defined(_WIN64)
  bool schedule = play->threads >= 8 && slots >= 24 && play->ready + 1 < slots &&
      !job->restart_pending && !job->publish_plan && !job->first_index && !job->cycle &&
      !play->uncapped && !play->forward_target && !play->replay && index >= 32 &&
      job->startup_checked && !job->reverse && job->seek_serial == play->opening_seek_serial &&
      video_av1_bursts(frame, play->ahead, job->reverse);
#endif
  LeaveCriticalSection(&play->mutex);
  if (!decode_current(job)) {
    return false;
  }
  // Only this producer writes an unpublished slot. A restart can clear the
  // queue while conversion runs, but cannot publish that slot.
  if (frame->depth || cells > VP9_PLAY_LEGACY_PIXEL_LIMIT)
    video_trim_slot_budget(bitmap, cells, slots, budget);
#if defined(VIEWER_HAS_AV1) && defined(_WIN64)
  // Under the deeper budget a pin occupies native bytes outside pixels.
  // Never carry an oversized old view alongside it.
  if ((seek_budget || budget > VIDEO_BURST_QUEUE_BYTES) && frame->depth &&
      bitmap->capacity > cells - (frame->bytes + 3) / 4) {
    video_dispose(*bitmap);
    *bitmap = (struct bitmap){0};
  }
#endif
  struct pending_view* task = &job->pending;
  *task = (struct pending_view){.frame = *frame, .bitmap = bitmap, .entered = entered,
      .width = view_w, .height = view_h, .cells = cells, .sample_seconds = sample_seconds,
      .trace = trace_output, .offer = offer_view,
      .hdr = InterlockedCompareExchange(&play->view_hdr10, 0, 0) != 0};
#if defined(VIEWER_HAS_AV1) && defined(_WIN64)
  task->seek_budget = seek_budget;
  if (schedule && (!job->view_attempted || job->view_work) &&
      view_w > 0 && view_h > 0 && !task->hdr && frame->depth == 8 &&
      !frame->missing && av1_play_pin(frame->i420, &bitmap->native_owner, &bitmap->release_native)) {
    if (!job->view_attempted) {
      job->view_attempted = true;
      job->view_work = CreateThreadpoolWork(scheduled_view, job, NULL);
    }
    task->work = job->view_work;
    if (task->work) {
      SubmitThreadpoolWork(task->work);
      return true;
    }
    video_unpin(bitmap);
  }
#endif
  return publish_view(job);
}

// The ordinary cache holds about five 1080p pictures with converted views.
// On a repeated restart, preserve a short native run instead. The producer
// copies outside the lock. Only the displayed picture joins history, where
// the normal checks must still prove a contiguous path to the live FIFO.
static struct bitmap repeat_copy(struct decode_job* job, const struct vp9_play_frame* f) {
  struct bitmap copy = {0};
#if defined(VIEWER_HAS_AV1) && defined(_WIN64)
  if (!job->repeat_seek || job->cycle || f->index - job->first_index >= REPEAT_FRAMES)
    return copy;
  if (!job->repeat_checked) {
    job->repeat_checked = true;
    MEMORYSTATUSEX m = {.dwLength = sizeof m};
    uint64_t reserve = UINT64_C(8) * (REPEAT_FRAMES + REPEAT_SLOTS) * REPEAT_BYTES;
    if (!GlobalMemoryStatusEx(&m) || m.ullAvailPhys < reserve || m.ullAvailPageFile < reserve)
      job->repeat_seek = false;
  }
  if (job->repeat_seek && !f->missing && !f->skipped && f->depth == 8 &&
      f->bytes <= REPEAT_BYTES && av1_store(&copy, f)) {
    copy.index = f->index;
  } else {
    job->repeat_seek = false;
  }
#else
  (void)job;
  (void)f;
#endif
  return copy;
}

static bool publish_view(struct decode_job* job) {
  struct pending_view* task = &job->pending;
  struct playback* play = job->play;
  const struct vp9_play_frame* frame = &task->frame;
  uint64_t index = frame->index;
  struct bitmap* bitmap = task->bitmap;
  bool offer_view = task->offer, trace_output = task->trace;
  LARGE_INTEGER entered = task->entered;
#if defined(VIEWER_HAS_AV1) && defined(_WIN64)
  size_t cells = task->cells, seek_budget = task->seek_budget;
  double sample_seconds = task->sample_seconds;
#endif
  bool converted;
  LARGE_INTEGER convert_begin, convert_end;
  QueryPerformanceCounter(&convert_begin);
#ifdef VIEWER_HAS_AV1
  if (frame->depth) converted = store_video(bitmap, frame, task->width, task->height,
      task->hdr, !job->reverse, task->work != NULL);
  else
#endif
    converted = vp9_bitmap_convert(bitmap, frame);
  struct bitmap compact = {0};
  if (converted && job->repeat_seek) compact = repeat_copy(job, frame);
  bool seeded = converted && offer_view && thumbnail_decoded_view(play, job->generation, frame, bitmap);
#ifdef VIEWER_HAS_AV1
  // A loan processed on another thread lasts only until publication.
  if (task->work && converted && offer_view && !seeded) thumbnail_decoded(play, job->generation, frame);
#endif
  QueryPerformanceCounter(&convert_end);
  double convert_seconds = (double)(convert_end.QuadPart - convert_begin.QuadPart) / play->counter_frequency;
  job->convert_recent[job->convert_count++ % 16] = convert_seconds;
  EnterCriticalSection(&play->mutex);
  bool publish = decode_current(job) && converted;
  if (!publish) video_unpin(bitmap);
  if (compact.pixels) {
    if (publish && play->repeat_seek && index >= play->forward_target) {
      if (!play->repeat_ready)
        MS_TRACE(REPEAT_RETAIN, job->generation, index, frame->bytes, REPEAT_FRAMES);
      play->repeat_ready = true;
      struct bitmap* slot = &play->compact[index % REPEAT_SLOTS];
      video_dispose(*slot);
      *slot = compact;
    } else {
      video_dispose(compact);
    }
  }
  // A forward seek can arrive while this slot is being converted. It
  // drained the ring up to (but not including) the writer's slot.
  if (publish && !job->cycle && index < play->forward_target) {
    video_unpin(bitmap);
    ++play->decoded_frames;
    LeaveCriticalSection(&play->mutex);
    return true;
  }
  bool first_output = publish && job->restart_pending && !job->reverse;
  if (publish && !offer_view && !play->uncapped)
    thumbnail_defer_locked(play, frame->index, frame->timestamp_ns);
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
#if defined(VIEWER_HAS_AV1) && defined(_WIN64)
    // Only the first slot can extend the physical ring. No other slot
    // has been published and the previous writer has already retired.
    if (seek_budget && first_output && !play->first && !play->ready &&
        bitmap->release_native && job->seek_serial == play->playing_seek) {
      unsigned depth = video_av1_burst_limit(cells * 4, seek_budget, play->slots);
      if (depth > VIDEO_MAX_QUEUE_SLOTS) {
        play->slots = depth;
        job->queue_budget = seek_budget;
        play->seek_restart_seconds = sample_seconds;
      }
    }
    // Admission never changes the priming threshold or presentation clocks.
    // Only a previously full, extended opening FIFO can get a second grant.
    // Wait until it has actually lost more than half of its queued pictures.
    bool opening = !job->startup_checked && play->slots <= VIDEO_MAX_QUEUE_SLOTS && index < 32;
    bool burst = job->startup_full && job->opening_reserve &&
        play->slots >= 24 && play->slots <= VIDEO_AV1_SEEK_SLOTS &&
        play->ready * 2 < play->slots && job->queue_budget == VIDEO_AV1_SEEK_BYTES;
    if ((opening || burst) && !job->cycle && !job->first_index &&
        job->seek_serial == play->opening_seek_serial &&
        play->seek_serial == play->opening_seek_serial && !play->uncapped &&
        !play->forward_target && !play->replay && index >= 2 &&
        frame->depth == 8 && frame->bytes > (32u << 20) &&
        video_av1_bursts(frame, play->ahead, job->reverse) &&
        play->ready >= 2 &&
        play->first + play->ready < play->slots && bitmap->release_native &&
        bitmap == &play->queue[play->first + play->ready]) {
      job->startup_checked = true;
      job->startup_full = false;
      MEMORYSTATUSEX available = {.dwLength = sizeof available};
      if (GlobalMemoryStatusEx(&available)) {
        size_t grant = burst
            ? video_av1_reserve_grant(available.ullAvailPhys, available.ullAvailPageFile,
                                      job->opening_reserve, play->queue, play->slots)
            : video_av1_startup_budget(available.ullAvailPhys, available.ullAvailPageFile);
        unsigned depth = video_av1_startup_limit(play->queue, play->slots, play->first, play->ready,
                                                 index, frame->timestamp_ns, cells * 4, grant);
        if (depth > play->slots) {
          play->slots = depth;
          job->queue_budget = grant;
        }
      }
    }
    if (job->queue_budget > VIDEO_BURST_QUEUE_BYTES && !bitmap->release_native)
      job->queue_budget = VIDEO_BURST_QUEUE_BYTES;
    if (job->startup_checked && play->ready + 1 == play->slots) job->startup_full = true;
#endif
    if (frame->missing) play->missing_video = true;
    if (job->publish_plan) {
      // The scan either sees this complete plan or sees that the active
      // request hasn't published yet. Never expose a mutable decoder slot.
      job->publish_plan = false;
      if (!play->index) {
        unsigned i = play->seek_log_next;
        play->seek_log[i].generation = job->generation;
        play->seek_log[i].anchor_ns = job->anchor_ns;
        play->seek_log[i].first_pts = index == PROVISIONAL_BASE && !frame->missing && !frame->skipped
            ? frame->timestamp_ns : INT64_MIN;
        play->seek_log[i].info = job->plan;
        play->seek_log_next = (i + 1) % (sizeof play->seek_log / sizeof play->seek_log[0]);
        if (play->seek_log_count == i) ++play->seek_log_count;
      }
    }
    bitmap->index = index;
    bitmap->cycle = job->cycle;
    bitmap->presentation_ns = frame->timestamp_ns;
    job->last_publish = convert_end.QuadPart;
    if (play->catchup.measuring)
      catchup_ready_locked(&play->catchup, (double)convert_end.QuadPart / play->counter_frequency);
    ++play->ready;
    ++play->decoded_frames;
    MS_TRACE(OUTPUT_QUEUED, job->generation, index, play->ready, play->slots);
    if (trace_output)
      present_note('m', job->seek_serial, job->generation, index, frame->timestamp_ns,
                   play->ready, play->slots);
    if (first_output) {
#ifdef WUFFS_VIEWER_SUBTITLES
      // Mark the accepted request before the UI can consume its picture.
      // Publication of the collected events still runs outside the mutex.
      if (!frame->missing && !frame->skipped) sub_local_accept();
#endif
      present_note('M', job->seek_serial, job->generation, index, frame->timestamp_ns, 0, 0);
      // The window can paint a selected seek immediately, without spending
      // up to another ticker period asleep or starting a polling loop.
      if (job->seek_serial) request_playback_tick(play);
    }
  } else if (decode_current(job)) {
    play->error = "Cannot allocate or convert a decoded picture.";
  }
  LeaveCriticalSection(&play->mutex);
#ifdef WUFFS_VIEWER_SUBTITLES
  if (first_output && !frame->missing && !frame->skipped) sub_local_publish();
#endif
  LARGE_INTEGER left;
  QueryPerformanceCounter(&left);
  job->last_exit = task->work ? task->entered.QuadPart : left.QuadPart;
#ifdef VIEWER_HAS_AV1
  // The input view lasts through the callback. Charge work here to the
  // next measured decode interval so the scheduler sees its cost.
  if (!task->work && publish && offer_view && !seeded && frame->depth)
    thumbnail_decoded(play, job->generation, frame);
#else
  (void)seeded;
#endif
  return publish;
}

static unsigned __stdcall decode_thread(void* context) {
#if defined(VIEWER_HAS_AV1) && defined(_WIN64)
  av1_play_enable_loans();
#endif
  struct playback* play = context;
  FILE* retained = NULL;
  video_reverse_cache reverse_cache = {0};
  LONG cache_generation = 0;
  LONG previous = 0;
  wchar_t path[MAX_MEDIA_PATH];
  for (;;) {
    EnterCriticalSection(&play->mutex);
    while ((play->decoder_generation == previous || play->chapter_pending || play->chapter_error ||
            (play->decode_from >= PROVISIONAL_BASE && !play->seek_table && !play->scan_done)) &&
           running(play)) {
      MS_TRACE(DECODE_IDLE, previous, play->decoder_generation, play->chapter_pending, play->chapter_error != NULL);
      SleepConditionVariableCS(&play->changed, &play->mutex, INFINITE);
    }
    if (!running(play)) {
      LeaveCriticalSection(&play->mutex);
      video_reverse_cache_clear(&reverse_cache);
      if (retained) fclose(retained);
      return 0;
    }
    previous = play->decoder_generation;
    LONG media = play->media_generation;
#ifdef VIEWER_SWITCH_VIDEO
    viewer_video_bind(play->video_request);
#endif
    LARGE_INTEGER started;
    QueryPerformanceCounter(&started);
    // The first picture's cost then includes opening and seeking: a restart.
    struct decode_job job = {.play = play, .generation = previous,
        .first_index = play->decode_from, .reverse = play->decode_reverse,
        .cycle = play->completed_cycles,
        .repeat_seek = play->repeat_seek,
        .last_exit = started.QuadPart, .restart_pending = true};
    job.seek_serial = play->seek_serial;
    MS_TRACE(DECODE_START, job.seek_serial, previous, job.first_index, job.reverse);
    present_note('J', job.seek_serial, previous, job.first_index, job.reverse, 0, 0);
    bool reverse_loops = play->decode_reverse_loops;
    struct video_index* index = play->index;
    struct vp9_video_timing indexed_timing = {0};
    if (index) {
      video_index_retain(index);
      video_index_timing(index, &indexed_timing);
    }
    bool provisional = job.first_index >= PROVISIONAL_BASE && !job.reverse;
#ifdef WUFFS_VIEWER_SUBTITLES
    struct sub_survey* local_subs = provisional ? sub_survey_retain(play->sub_survey) : NULL;
#endif
    struct video_seek_table* seek_table = provisional ? play->seek_table : NULL;
    int64_t anchor_ns = play->anchor_ns;
    video_seek_retain(seek_table);
    wmemcpy(path, play->path, wcslen(play->path) + 1);
    LeaveCriticalSection(&play->mutex);

#ifdef WUFFS_VIEWER_SUBTITLES
    sub_local_bind(local_subs);
#ifdef WUFFS_VIEWER_AVC
#ifdef WUFFS_VIEWER_AV1
    if (local_subs && video_seek_allows_local(seek_table))
      sub_local_target(anchor_ns, job.seek_serial);
#endif
    avc_bind_text_source(local_subs ? sub_local_observer : NULL);
#endif
#endif
    if (cache_generation != media) {
      video_reverse_cache_clear(&reverse_cache);
      if (retained) fclose(retained);
      retained = NULL;
      cache_generation = media;
    }
    while (decode_current(&job)) {
      // Rewind the decoder's own handle on a seek or loop. Ordered
      // chapters must still open through their validated roster.
      bool ordinary = true;
#ifdef WUFFS_VIEWER_AV1
      struct matroska_roster* roster = video_index_roster(index);
      ordinary = !roster;
#endif
      FILE* file = retained;
      MS_TRACE(DECODE_OPEN, job.generation, job.cycle, file != NULL, ordinary);
      retained = NULL;
      if (file && (!ordinary || _fseeki64(file, 0, SEEK_SET))) {
        fclose(file);
        file = NULL;
      }
      if (!file) {
#ifdef WUFFS_VIEWER_AV1
        if (roster) file = matroska_roster_open(roster, 0);
        else
#endif
          file = vp9_open_source(path);
      }
      const char* detail = "Opening the input failed.";
      MS_TRACE(DECODE_PATH, job.generation, file != NULL, index != NULL, provisional);
      enum vp9_video_result result = VP9_VIDEO_ERROR;
      if (file) {
        // An existing index or seek table already identifies a video track.
        bool probe = !index && !provisional;
        if (probe && standalone_audio_probe(file)) {
          result = VP9_VIDEO_NO_TRACK;
          detail = "Audio-only input.";
        } else if (provisional) {
          job.publish_plan = true;
          job.anchor_ns = anchor_ns;
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO)
          result = video_seek_time_notify(file, play->threads, seek_table, anchor_ns, PROVISIONAL_BASE,
              &job.plan, planned_audio_pts, enqueue_frame, decode_current, &job, &detail);
#else
          result = video_seek_time(file, play->threads, seek_table, anchor_ns, PROVISIONAL_BASE,
              &job.plan, enqueue_frame, decode_current, &job, &detail);
#endif
        } else if (job.reverse) {
          result = video_webm_reverse_cached(file, play->threads, index, job.first_index,
              reverse_loops, &reverse_cache, enqueue_frame, decode_current, &job, &detail);
        } else if (index) {
          // A paused seek has the same target as a playing one. Preserve
          // forward checkpoints and let an explicit reverse command pay
          // for capturing its predecessors, possibly including disk I/O.
          // A jump to frame zero and the next loop need the same index.
          // Reopening without it rebuilds MP4 sample tables and detection.
          result = job.first_index < indexed_timing.count ?
              video_webm_remember(file, play->threads, index, job.first_index, &reverse_cache,
                  enqueue_frame, decode_current, &job, &detail) : VP9_VIDEO_COMPLETE;
        } else {
          result = video_webm_remember(file, play->threads, NULL, 0, &reverse_cache, enqueue_frame,
              decode_current, &job, &detail);
        }
      }
      if (!finish_view(&job)) result = VP9_VIDEO_ERROR;
      MS_TRACE(DECODE_END, job.generation, job.cycle, job.count, result);
      if (file && ordinary && !ferror(file) &&
          media == InterlockedCompareExchange(&play->media_generation, 0, 0) &&
          (result == VP9_VIDEO_COMPLETE ||
           previous != InterlockedCompareExchange(&play->decoder_generation, 0, 0))) retained = file;
      else if (file) fclose(file);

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
      provisional = false;
    }
    // Every dispatch joins before examining the result, including
    // cancellation and failure. No worker can outlive the stack job.
    if (job.view_work) CloseThreadpoolWork(job.view_work);
#ifdef WUFFS_VIEWER_SUBTITLES
#ifdef WUFFS_VIEWER_AVC
    avc_bind_text_source(NULL);
#endif
    sub_local_bind(NULL);
#endif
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

#if defined(WUFFS_VIEWER_MP4_AUDIO) || (defined(WUFFS_VIEWER_MKV_AUDIO) && defined(WUFFS_VIEWER_SUBTITLES))
static bool survey_audio_track(const char* codec) {
  return !strcmp(codec, "A_AAC") || !strcmp(codec, "A_AC3") || !strcmp(codec, "A_EAC3") ||
         !strcmp(codec, "A_AC3/BSID9") || !strcmp(codec, "A_AC3/BSID10");
}
#endif

// A track change cancels only the audio scan. Keep the video index, cached
// seek plans and any in-flight validation tied to the media generation.
static void count_audio(FILE* file, struct count_job job, struct video_seek_table* early) {
  struct playback* play = job.play;
  EnterCriticalSection(&play->mutex);
  if (play->audio_extent_done) {
    LeaveCriticalSection(&play->mutex);
    return;
  }
#ifdef WUFFS_VIEWER_MP4_AUDIO
  bool ac3_survey = false;
  if (early) {
    unsigned n = play->choices.selected;
    if (!play->extent_history || n >= play->choices.count ||
        !survey_audio_track(play->choices.tracks[n].matroska_codec)) {
      LeaveCriticalSection(&play->mutex);
      return;
    }
    ac3_survey = strcmp(play->choices.tracks[n].matroska_codec, "A_AAC") != 0;
  }
#else
  (void)early;
#endif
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
  bool scan = !play->uncapped && extent_current(&extent);
#ifdef WUFFS_VIEWER_MP4_AUDIO
  struct audio_history* history = NULL;
  bool use_history = early || play->video_timing.count;
  use_history = use_history || (play->solo && play->solo->share_history);
#ifdef WUFFS_VIEWER_CLASSIC
  // An AVI may have only an audio track or no video timing yet. Share
  // validated MPEG frame boundaries with the decoder even in that case.
  if (!use_history && play->choices.selected < play->choices.count) {
    const wchar_t* name = play->choices.tracks[play->choices.selected].codec;
    use_history = name && (!wcscmp(name, L"MP3") || !wcscmp(name, L"MP2"));
  }
#endif
  if (scan && !ordered_end && use_history) {
    history = play->extent_history;
    play->extent_history = NULL;
  }
#endif
  LeaveCriticalSection(&play->mutex);
  int64_t first = 0, end = 0;
  // Ordered playback has one already validated extent for every mapped
  // track. Rescanning the root could miss an opening or ending in a link.
  bool have = scan && ordered_end && ordered_audio;
  if (scan && !ordered_end) {
#ifdef WUFFS_VIEWER_MP4_AUDIO
    if (ac3_survey) video_seek_ac3_survey(early, true);
    have = audio_output_scan_track(history, file, id, extent_current, &extent, &first, &end);
    if (ac3_survey) video_seek_ac3_survey(early, false);
#else
    have = file && !_fseeki64(file, 0, SEEK_SET) &&
        vp9_scan_native_track(file, id, extent_current, &extent, &first, &end);
#endif
  }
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
    MS_TRACE(SURVEY_BEGIN, previous, same_file, play->decoder_generation, play->audio_extent_done);
    struct count_job job = {play, previous};
    bool switching = false;
#if defined(WUFFS_VIEWER_AV1) || defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO)
    struct audio_choices choices = {0};
#endif
#ifdef VIEWER_SWITCH_VIDEO
    viewer_video_bind(play->video_request);
    switching = play->video_request.track || play->video_request.view;
    if (switching) choices = play->choices;
#endif
#ifdef WUFFS_VIEWER_SUBTITLES
    // Exactly one initial count pass can lend subtitle packets.
    struct sub_survey* survey = same_file || switching ? NULL : sub_survey_claim(play->sub_survey);
#endif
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
      count_audio(file, job, NULL);
      if (file) fclose(file);
      continue;
    }
#endif
    bool ordered = false;
    (void)switching;
#ifdef WUFFS_VIEWER_MKV_AUDIO
    bool surveyed = false;
#endif
#ifdef WUFFS_VIEWER_AV1
    struct matroska_program* program = NULL;
    struct matroska_roster* roster = NULL;
    const char* chapter_error = NULL;
    bool had_chapter_data = false;
    if (!switching && play->ordered_chapters == CHAPTERS_STRICT) {
      chapter_error = video_probe_program(file, path, NULL, count_current, &job, &program, &roster);
    }
#ifdef WUFFS_VIEWER_MKV_AUDIO
    if (!switching && file && play->ordered_chapters == CHAPTERS_AUTO) {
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
          had_chapter_data = true;
          chapter_error = video_probe_program(file, path, &data, count_current, &job, &program, &roster);
          if (!chapter_error && !program && count_current(&job))
            publish_matroska_chapters(&job, &data, NULL);
        }
        free(data.bytes);
      }
    }
#endif
    if ((chapter_error && play->ordered_chapters == CHAPTERS_STRICT) || !count_current(&job)) {
#ifdef WUFFS_VIEWER_SUBTITLES
      sub_survey_finish(survey, false);
#endif
      finish_chapter_probe(&job, chapter_error);
      matroska_roster_release(roster);
      free(program);
      if (file) fclose(file);
      continue;
    }
    ordered = program != NULL;
    if (!switching && play->ordered_chapters != CHAPTERS_OFF && !ordered)
      finish_chapter_probe(&job, chapter_error);
#endif
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
#ifdef WUFFS_VIEWER_MP4_AUDIO
    bool aac_container = file && mp4_audio_detect(file);
    if (aac_container && !switching) survey_mp4(&job, file, &choices);
#endif
#ifdef WUFFS_VIEWER_CLASSIC
    if (!switching && file && avi_source(file)) avi_audio_choices(file, &choices, count_current, &job);
    sound_select_fn* choose = file && !switching ? fragmented_audio_source(file) : NULL;
    if (choose) {
      const char* error = NULL;
      choose(file, 0, NULL, &choices, count_current, &job, &error);
    }
#endif
#ifdef WUFFS_VIEWER_MKV_AUDIO
    if (!switching && file && !choices.count && !choices.video_present && !surveyed) {
      // In strict mode a failed root survey is not evidence that the
      // episode has no audio. A linked program must prove every route.
      struct matroska_chapter_data* labels = NULL;
#ifdef WUFFS_VIEWER_AV1
      struct matroska_chapter_data data = {0};
      if (!ordered && play->ordered_chapters != CHAPTERS_AUTO) labels = &data;
#endif
      if (!mkv_audio_choices_with_chapters(file, &choices, labels, count_current, &job)) {
        if (ordered) choices.incomplete = true;
        // Optional markers must never suppress an otherwise playable
        // audio track. Retry a failed combined survey without Chapters.
        else if (labels && count_current(&job))
          mkv_audio_choices_with_chapters(file, &choices, NULL, count_current, &job);
      }
#ifdef WUFFS_VIEWER_AV1
      if (data.bytes && count_current(&job)) {
        had_chapter_data = true;
        publish_matroska_chapters(&job, &data, NULL);
      }
      free(data.bytes);
#endif
    }
#endif
    EnterCriticalSection(&play->mutex);
    if (!switching && count_current(&job)) {
      play->choices = choices;
      play->choices_known = true;
      InvalidateRect(play->window, NULL, FALSE);
    }
    LeaveCriticalSection(&play->mutex);
#else
    (void)same_file;
#endif
    const struct standalone_audio* solo = standalone_audio_probe(file);
    if (solo) {
      EnterCriticalSection(&play->mutex);
      if (count_current(&job)) play->solo = solo;
      LeaveCriticalSection(&play->mutex);
    }
    struct vp9_video_timing timing = {0};
    struct video_index* index = NULL;
    const char* detail = NULL;
    bool indexable = file != NULL;
    struct { int64_t anchor_ns; LONG generation; } strict[64];
    unsigned strict_count = 0;
    struct video_index* strict_index = NULL;
    indexable = indexable && !solo;
#if defined(WUFFS_VIEWER_SUBTITLES) && defined(WUFFS_VIEWER_MKV_AUDIO) && defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO)
    if (ordered || choices.selected >= choices.count ||
        !survey_audio_track(choices.tracks[choices.selected].matroska_codec)) {
      sub_survey_finish(survey, false);
      survey = NULL;
    }
#endif
    // Seeks by time work from here on, while the index builds.
    // Source Cues cannot provisionally address repeated chapter intervals.
    struct video_seek_table* seek_table = indexable && !ordered && count_current(&job) ?
        video_seek_begin(file, count_current, &job) : NULL;
    if (seek_table) {
      int64_t first_pts, end_pts;
      video_seek_span(seek_table, &first_pts, &end_pts);
      EnterCriticalSection(&play->mutex);
      // Expanded block timestamps can cross the next Cluster's sync point.
      // Let the display index settle their order. The count worker still
      // uses the directory for the extent scan and late chapter labels.
      if (count_current(&job) && !play->seek_table && !video_seek_needs_index(seek_table)) {
        video_seek_retain(seek_table);
        play->seek_table = seek_table;
        play->seek_first_pts = first_pts;
        play->seek_end_pts = end_pts;
        WakeAllConditionVariable(&play->changed);
        PostMessageW(play->window, PLAYBACK_TICK, 0, 0);
      }
      LeaveCriticalSection(&play->mutex);
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_MP4_AUDIO) && \
    defined(WUFFS_VIEWER_MKV_AUDIO) && defined(WUFFS_VIEWER_AV1)
      // Reuse the selected AAC or AC-3 duration walk. Each newly reached Cluster
      // lets the independent directory verifier advance on the count
      // handle, even while the rest of the track is still being scanned.
      if (!play->uncapped && choices.selected < choices.count &&
          survey_audio_track(choices.tracks[choices.selected].matroska_codec) &&
          count_current(&job)) {
        FILE* alternate = vp9_open_source(path);
        if (alternate) {
          if (video_seek_interleave(file, seek_table, count_current, &job)) {
            mkv_audio_scan_progress(video_seek_progress, seek_table);
            struct matroska_observer* video =
                video_seek_survey(alternate, seek_table, count_current, &job);
            mkv_audio_scan_video(video);
#ifdef WUFFS_VIEWER_SUBTITLES
            struct matroska_observer subtitles = {0};
            if (sub_survey_start(survey, alternate, &subtitles)) mkv_audio_scan_subtitles(&subtitles);
            else {
              sub_survey_finish(survey, false);
              survey = NULL;
            }
#endif
            count_audio(alternate, job, seek_table);
#ifdef WUFFS_VIEWER_SUBTITLES
            mkv_audio_scan_subtitles(NULL);
            sub_survey_finish(survey, subtitles.complete);
            survey = NULL;
#endif
            mkv_audio_scan_video(NULL);
            mkv_audio_scan_progress(NULL, NULL);
            index = video_seek_survey_finish(video);
          }
          fclose(alternate);
        }
      }
#endif
#if defined(WUFFS_VIEWER_CLASSIC) && defined(WUFFS_VIEWER_AVC) && defined(WUFFS_VIEWER_AV1)
      // On rotating storage, a standalone directory walk can seek once per
      // Cluster before the sequential video pass reads the same bytes. Follow
      // that pass on a separate handle while preserving foreground handoff.
      if (!play->uncapped && !index && !vp9_test_index_delay_ms && count_current(&job) &&
          video_seek_index_interleave(file, seek_table, count_current, &job)) {
        FILE* alternate = vp9_open_source(path);
        if (alternate) {
          index = video_seek_interleaved_index(alternate, seek_table, count_current, &job);
          fclose(alternate);
        }
      }
#endif
    }
#ifdef WUFFS_VIEWER_SUBTITLES
    // Signal a declined directory or observer before a standalone walk.
    sub_survey_finish(survey, false);
#endif
    if (seek_table) {
      if (!video_seek_finish(file, seek_table, count_current, &job) && index) {
        video_index_release(index);
        index = NULL;
      }
#ifdef WUFFS_VIEWER_AV1
      // The completed cluster directory can locate one unindexed Chapters
      // after the first Cluster. Use only simple labels here. Never apply
      // a newly discovered ordered timeline to a file already playing.
      if (!had_chapter_data && !chapter_error && !ordered && count_current(&job)) {
        struct matroska_chapter_data late = {0};
        if (video_seek_late_chapters(file, seek_table, &late, count_current, &job)) {
          publish_matroska_chapters(&job, &late, NULL);
          if (count_current(&job) && play->window) InvalidateRect(play->window, NULL, FALSE);
        }
        free(late.bytes);
      }
#endif
      video_seek_release(seek_table);
    }
    if (file) _fseeki64(file, 0, SEEK_SET);
    // --test-index-delay: the index arrives later.
    for (unsigned delay = vp9_test_index_delay_ms; delay && count_current(&job);
         delay -= min(delay, 50u)) {
      Sleep(50);
    }
    if (index) MOONSHOT_STAGE(132, 1, 0, 0, 0, 0);
    MS_TRACE(INDEX_BEGIN, job.generation, indexable, index != NULL, 0);
    enum vp9_video_result result = index ? VP9_VIDEO_COMPLETE : indexable ? video_build_index(file, &index,
        count_current, &job, &detail) : VP9_VIDEO_ERROR;
    MS_TRACE(INDEX_RESULT, job.generation, result, index != NULL, 0);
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
      } else {
        publish_matroska_chapters(&job, NULL, video_index_program(index));
      }
    }
#endif
    if (result == VP9_VIDEO_COMPLETE) {
      video_index_timing(index, &timing);
    } else if (file &&
#ifdef WUFFS_VIEWER_MP4_AUDIO
               !aac_container &&
#endif
               !solo &&
               count_current(&job) && !_fseeki64(file, 0, SEEK_SET)) {
      result = video_scan_video(file, &timing, count_current, &job, &detail);
    }
    // A cut may split a frame, and a short source may occur thousands
    // of times. Retain the source clock instead of enumerating all virtual
    // frames in the ordinary fractional-cadence detector.
    unsigned cadence = ordered ? 0 : vp9_fractional_cadence(index, &timing);
    MS_TRACE(INDEX_TIMING, job.generation, timing.count, timing.first_pts_ns, timing.end_pts_ns);
    EnterCriticalSection(&play->mutex);
    if (count_current(&job)) {
      play->scan_done = true;
      MS_TRACE(INDEX_PUBLISH, job.generation, play->decoder_generation, play->decode_from, result);
      WakeAllConditionVariable(&play->changed);
      if (result == VP9_VIDEO_COMPLETE) {
        if (index) {
          play->index = index;
#ifdef VIEWER_SWITCH_VIDEO
          play->views = video_index_views(index);
#endif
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
                restart == info->restart_offset) {
#ifdef WUFFS_VIEWER_AV1
              if (current && !ordered)
                thumbnail_confirm_locked(play, generation, anchor, play->seek_log[i].first_pts,
                                         info, timing.count);
#endif
              continue;
            }
            ++mismatches;
            if (current) play->reseek_index = true;
          }
          if (waiting) play->reseek_index = true;
          if (play->seek_log_count || waiting) {
            fprintf(stderr, "Moonshot: seeks by time: %u proven, %u unverified, %u restarted "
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
      if (!video_index_restart_held(strict_index, file, strict[i].anchor_ns, &held,
                                    count_current, &job)) held = true;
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
      fprintf(stderr, "Moonshot: strict seeks by time: %u of %u restart elsewhere in the index%s.\n",
              strict_differs, strict_count, strict_replacing ? "; replacing the pass on screen" : "");
      fflush(stderr);
    }
    video_index_release(strict_index);
    MS_TRACE(INDEX_RECONCILE, job.generation, strict_count, strict_differs, strict_replacing);
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    count_audio(file, job, NULL);
#else
    EnterCriticalSection(&play->mutex);
    if (count_current(&job)) play->audio_extent_done = true;
    LeaveCriticalSection(&play->mutex);
#endif
    if (file) fclose(file);
  }
}

static HANDLE playback_timer(LONG period) {
  // This flag is unavailable on older Windows builds. Use a short event
  // timeout there so the UI still receives ticks during the native move loop.
  const DWORD high_resolution = 2;
  HANDLE timer = CreateWaitableTimerExW(NULL, NULL, high_resolution, TIMER_ALL_ACCESS);
  LARGE_INTEGER first_tick;
  first_tick.QuadPart = -10000 * period;
  if (timer && !SetWaitableTimer(timer, &first_tick, period, NULL, NULL, FALSE)) {
    CloseHandle(timer);
    timer = NULL;
  }
  return timer;
}

static unsigned __stdcall tick_thread(void* context) {
  struct playback* play = context;
  HANDLE timer = playback_timer(play->uncapped ? 1 : TICK_INTERVAL_MS);
  const HANDLE events[] = {play->stop, timer};
  for (;;) {
    DWORD status = timer ? WaitForMultipleObjects(2, events, FALSE, INFINITE)
                         : WaitForSingleObject(play->stop, play->uncapped ? 1 : 10);
    if (status != WAIT_OBJECT_0 + 1 && status != WAIT_TIMEOUT) {
      break;
    }
    present_note('W', play->tick_queued, 0, 0, 0, 0, 0);
    request_playback_tick(play);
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

static void advance_loss_clock(struct playback* play, double now) {
  bool moving = play->visible.pixels && !play->paused && !play->ended &&
      !play->pending_step && !play->resume_wait && !play->uncapped;
  if (!moving || !play->display_active) play->timed_picture = false;
  wuffs_delivery__counter__advance(&play->losses, (uint64_t)(now * 1e6 + 0.5),
                                   moving, play->display_active);
}

// Decoder skips are committed in display order, never queued or submitted.
static void collect_skips_locked(struct playback* play) {
  if (play->skipped_pictures > play->decoder_skips_seen) {
    wuffs_delivery__counter__omit(&play->losses, play->skipped_pictures - play->decoder_skips_seen);
    play->decoder_skips_seen = play->skipped_pictures;
  }
}

static bool loss_text_changed(const struct playback* play) {
  return play->painted_losses != wuffs_delivery__counter__session_count(&play->losses) ||
      play->painted_recent != wuffs_delivery__counter__window_count(&play->losses) ||
      play->painted_incomplete != (wuffs_delivery__counter__incomplete(&play->losses) != 0);
}

static void format_losses(struct playback* play, wchar_t* text, size_t capacity) {
  play->painted_losses = wuffs_delivery__counter__session_count(&play->losses);
  play->painted_recent = wuffs_delivery__counter__window_count(&play->losses);
  play->painted_incomplete = wuffs_delivery__counter__incomplete(&play->losses) != 0;
  swprintf(text, capacity, L"Dropped frames: %llu (%llu in the past 2s)%ls",
           (unsigned long long)play->painted_losses, (unsigned long long)play->painted_recent,
           play->painted_incomplete ? L"  •  Incomplete display data" : L"");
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
    wuffs_delivery__counter__discontinuity(&play->losses);
    vp9_renderer_display_changed(play->renderer);
    if (play->visible.pixels) InvalidateRect(play->window, NULL, FALSE);
  }
  play->resize_settling = false;
  play->display = monitor;
  play->display_rate = vp9_monitor_rate(monitor);
  MS_TRACE(MONITOR_RATE, play->display_rate.numerator, play->display_rate.denominator,
           play->display_rate.rational, force);
  play->display_slot_used = false;
  play->dxgi_refresh_used = false;
  play->display_sync_qpc = 0;
  play->seek_resume_at = 0;
  play->display_queue_delay = 0;
  play->matching_delay_samples = 0;
  play->last_observed_present = 0;
  memset(play->display_submissions, 0, sizeof play->display_submissions);
  play->display_recheck = true;
}

// A target or control repaint can hold the first moving flip one refresh
// longer while the composed queue refills. For an empty or one-deep
// queue in the first two queue lengths at native cadence,
// require the normal second depth observation before advancing into future
// pictures. Expired pictures and actual clock resets still catch up.
static bool seek_refill_hold(const struct playback* play, uint32_t delay, int64_t sync_qpc) {
  if (!play->seek_resume_at || delay != 2 || play->display_queue_delay > 1 ||
      play->fresh_queue > 1 || play->stream_rate != SOURCE_AUDIO_RATE ||
      play->visible.cycle || play->held_playback || play->paused || play->sizing ||
      play->replacement_pending || !play->display_rate.rational || !play->display_rate.numerator ||
      !play->display_rate.denominator || !vp9_renderer_is_composed(play->renderer)) return false;
  double period = (double)play->display_rate.denominator / play->display_rate.numerator;
  double elapsed = sync_qpc / play->counter_frequency - play->seek_resume_at;
  // A millisecond time base rounds neighboring 60 Hz intervals to 16 or 17 ms.
  return elapsed >= 0 && elapsed <= 2 * MAX_QUEUED_PRESENTS * period &&
         fabs(play->frame_ms - 1000 * period) <= 1.1;
}

static void poll_display_feedback(struct playback* play) {
  struct vp9_present_statistics stats = {0};
  bool have = vp9_renderer_statistics(play->renderer, &stats);
  if (stats.disjoint) wuffs_delivery__counter__discontinuity(&play->losses);
  if (have)
    wuffs_delivery__counter__report(&play->losses, stats.swap_chain_generation,
                                    stats.present_id, stats.present_refresh);
  if (have && present_log && stats.sync_refresh != play->raw_sync_refresh) {
    play->raw_sync_refresh = stats.sync_refresh;
    play->raw_present = stats.present_id;
    play->raw_chain = stats.swap_chain_generation;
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
      MS_TRACE(DISPLAY_CHAIN, play->feedback_chain, stats.swap_chain_generation,
               stats.present_id, play->submitted_present);
      play->replacement_pending = play->feedback_chain != 0;
      play->feedback_chain = stats.swap_chain_generation;
      play->seek_resume_at = 0;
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
    // When composition gives way to independent flip, the final composed
    // picture can report a delay of one while the queue has already
    // drained. The very next independent flip uses the immediate vblank.
    // Reusing the old delay here skips a picture, then holds its successor.
    bool drained = !depth && play->fresh_queue == 1 && !play->first_picture_pending &&
        play->submitted_present == stats.present_id && play->submitted_chain == stats.swap_chain_generation &&
        stats.sync_refresh == stats.present_refresh && play->last_observed_present &&
        stats.present_id - play->last_observed_present == 1 &&
        stats.present_refresh - play->last_observed_refresh == 1;
    play->fresh_queue = !play->first_picture_pending && depth <= MAX_QUEUED_PRESENTS ? depth : 0;
    MS_TRACE(DISPLAY_FEEDBACK, stats.present_id, stats.present_refresh, stats.sync_refresh, stats.sync_qpc);
    present_note('R', stats.present_id, stats.present_refresh, stats.sync_refresh,
                 (int64_t)stats.sync_qpc, depth, play->submitted_present);
    unsigned slot = stats.present_id % RECENT_PRESENTS;
    if (stats.present_id && play->display_submissions[slot].present_id == stats.present_id &&
        play->display_submissions[slot].swap_chain == stats.swap_chain_generation) {
      uint32_t predicted = play->display_submissions[slot].next_refresh;
      uint32_t delay = stats.present_refresh - predicted;
      // Check the count against physical time. A late Present can
      // straddle vblank. During resize, DXGI can also advance its count
      // twice in one period and once in two. Neither changes queue depth.
      bool conflict = false;
      if (delay <= 2 && stats.sync_refresh == stats.present_refresh &&
          play->submit_id[slot] == stats.present_id && play->display_rate.rational &&
          play->display_rate.numerator && play->display_rate.denominator &&
          vp9_renderer_is_composed(play->renderer)) {
        double periods = ((double)stats.sync_qpc - play->submit_qpc[slot]) *
            play->display_rate.numerator / (play->counter_frequency * play->display_rate.denominator);
        conflict = periods < delay || periods >= delay + 1;
      }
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
        if (!conflict && play->last_observed_present && stats.present_id - play->last_observed_present == 1 &&
            predicted - play->last_predicted_refresh == 1 &&
            stats.present_refresh - play->last_observed_refresh == 2 &&
            !seek_refill_hold(play, delay, stats.sync_qpc))
          play->resync_after_clock_change = true;
        play->last_observed_present = stats.present_id;
        play->last_observed_refresh = stats.present_refresh;
        play->last_predicted_refresh = predicted;
      }
      // Adopt a small, repeated difference between predicted and observed
      // refreshes. An isolated late frame must not change the queue lead.
      // A scheduled hold (for instance 60000/1001 fps on a 60 Hz
      // desktop) can leave a composition chain empty for one refresh.
      // Its last report still measured a full refresh of composition.
      // Keep that lead until the usual samples measure a new one. The
      // HWND path can switch to independent flip as the queue drains.
      if (drained && delay == 1 && !vp9_renderer_is_composed(play->renderer)) {
        play->display_queue_delay = 0;
        play->matching_delay_samples = 0;
      } else if (delay > 2 || conflict) {
        play->matching_delay_samples = 0;
      } else if (delay != play->observed_queue_delay || !play->matching_delay_samples) {
        play->observed_queue_delay = delay;
        play->matching_delay_samples = 1;
      } else if (play->display_queue_delay != delay) {
        play->display_queue_delay = delay;
        play->resync_after_clock_change = true;
      }
    }
    play->resize_settling = false;
    play->display_sync_qpc = stats.sync_qpc;
    play->display_sync_refresh = stats.sync_refresh;
    ++play->display_feedback;
    if (play->trace.frames && stats.present_id) {
      vp9_trace_feedback(&play->trace, &stats);
    }
  }
}

static bool trace_present_pending(const struct playback* play) {
  return (play->submitted_chain != play->feedback_chain || play->submitted_present != play->displayed_present) &&
         (play->submitted_chain != play->raw_chain || play->submitted_present != play->raw_present);
}

// A composed flip can leave several accepted calls awaiting their actual
// refreshes. Keep the window alive, with no new submissions, until the
// final report or a bounded timeout. Missing observations stay missing.
static void finish_trace_feedback(struct playback* play) {
  if ((!play->trace.frames && !present_log) || !play->submitted_present || play->uncapped ||
      play->display_power_off || !vp9_renderer_is_d3d12(play->renderer) ||
      play->submitted_chain != vp9_renderer_swap_chain_generation(play->renderer) ||
      !trace_present_pending(play)) return;
  double until = now_seconds(play) + 0.080;
  HANDLE timer = playback_timer(2);
  const HANDLE events[] = {play->stop, timer};
  for (;;) {
    poll_display_feedback(play);
    if (!trace_present_pending(play) || now_seconds(play) >= until) break;
    DWORD status = timer ? WaitForMultipleObjects(2, events, FALSE, 10)
                         : WaitForSingleObject(play->stop, 1);
    if (status != WAIT_OBJECT_0 + 1 && status != WAIT_TIMEOUT) break;
  }
  if (timer) CloseHandle(timer);
}

// A window style or size change keeps the monitor and its refresh timing,
// so the vblank anchor, the refresh slot bookkeeping and the last observed
// present stay valid. The measured queue covers the pictures DWM composes
// for an extra refresh, and the observed hold re-anchors the media clock.
static void window_mode_changed(struct playback* play) {
  play->seek_resume_at = 0;
  play->matching_delay_samples = 0;
  if (play->visible.pixels && !play->first_picture_pending && vp9_renderer_is_d3d12(play->renderer))
    play->resync_after_clock_change = true;
}

// Ending a resize does not change the monitor's refresh grid. A late
// frame-statistics report may leave no usable slot for one tick. Keep
// bounded extrapolation until feedback resumes. Actual output changes
// still clear stale observations in refresh_monitor.
static void finish_resize(struct playback* play) {
  play->sizing = false;
  play->matching_delay_samples = 0;
  play->last_observed_present = 0;
  play->resize_settling = play->visible.pixels && !play->first_picture_pending &&
                          vp9_renderer_is_d3d12(play->renderer);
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
  } else if ((play->sizing || play->resize_settling) && play->display_rate.numerator &&
             play->display_rate.denominator) {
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

// Only timed selections participate. A seek or step can jump any distance
// without a loss. A busy Present is a loss only if a later selection wins.
struct paced_batch {
  int64_t first_pts;
  uint64_t count;
};

static void note_selection(struct playback* play, struct paced_batch* batch) {
  if (!batch->count) {
    if (play->timed_picture) wuffs_delivery__counter__omit(&play->losses, 1);
    batch->first_pts = play->visible.presentation_ns;
  }
  ++batch->count;
  play->timed_picture = play->display_active;
}

static void note_submission(struct playback* play, enum vp9_render_result result, uint32_t id) {
  if (result == VP9_RENDER_BUSY) return;
  wuffs_delivery__counter__submit(&play->losses, result == VP9_RENDER_D3D12 ?
      play->submitted_chain : 0, id, play->timed_picture);
  play->timed_picture = false;
}

static void finish_selections_locked(struct playback* play, struct paced_batch batch) {
  if (batch.count <= 1) return;
  uint64_t period = 0;
  if (source_above_display_rate(play, play->visible.index)) {
    unsigned rate = play->held_playback ? play->held_rate : play->stream_rate;
    period = (uint64_t)(1e9 * play->display_rate.denominator /
        play->display_rate.numerator * rate / SOURCE_AUDIO_RATE + 0.5);
  }
  wuffs_delivery__counter__coalesced(&play->losses, batch.count - 1,
      pts_interval(batch.first_pts, play->visible.presentation_ns), period);
}

static bool display_slot_available(struct playback* play, double now, uint64_t frame,
                                   struct refresh_deadline deadline) {
  if (deadline.valid) {
    uint32_t shown = play->feedback_chain == play->submitted_chain ? play->displayed_present : 0;
    // A one-deep pipeline must be observed at this vblank. fresh_queue
    // counts only submissions returned before its QPC timestamp.
    // The persistent composition chain retains its pipeline while sizing.
    bool composed = (!play->sizing || vp9_renderer_is_composed(play->renderer)) &&
        !play->replacement_pending &&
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

static void release_repeat(struct playback* play) {
  if (!play->repeat_seek) return;
  play->repeat_seek = play->repeat_ready = false;
  for (unsigned i = 0; i < REPEAT_SLOTS; ++i) {
    video_dispose(play->compact[i]);
    play->compact[i] = (struct bitmap){0};
  }
}

static void reset_recovery_locked(struct playback* play) {
  // A seek must not meet the previous position's clock or inherit an
  // automatic restart. This applies to queue and history hits too.
  play->catchup.jumping = false;
  play->catchup.measuring = false;
  play->catchup.retry_after = 0;
  play->catchup.lagging = false;
  play->catchup.have_anchor = false;
  play->catchup.wall_active = false;
  play->catchup.sample_count = 0;
  play->decode_costs.count = 0;
  play->skip_clock_valid = false;
}

static void reset_decoder_locked(struct playback* play, uint64_t index, bool reverse) {
  release_repeat(play);
  absolute_frame(play, &index);
  reset_recovery_locked(play);
  play->have_decoder_position = false;
  play->last_skipped_index = 0;
  play->reseek_index = false;
  play->decode_from = index;
  play->forward_target = 0;
  play->decode_reverse = reverse;
  play->decode_reverse_loops = reverse && play->looping;
  play->completed_cycles = 0;
  play->stop_cycle = play->looping ? 0 : 1;
  video_unpin_range(play->queue, play->slots, play->first, play->ready);
  play->first = 0;
  play->ready = play->slots = play->prime_count = 0;
  play->playing_seek = 0;
  play->seek_restart_seconds = 0;
  play->replay = 0;
  play->producer_waiting = false;
  play->error = play->chapter_error;
  play->video_warning = NULL;
  play->finished = play->chapter_error != NULL;
  play->no_video = false;
  InterlockedIncrement(&play->decoder_generation);
  video_seek_resume_index(play->seek_table);
  MS_TRACE(DECODE_RESET, play->seek_serial, play->decoder_generation, index, reverse);
  WakeAllConditionVariable(&play->changed);
}

// An earlier file may already have used seek IDs in this window. Mark
// the opening pass without resetting or reusing its request sequence.
static void reset_opening_decoder_locked(struct playback* play) {
  play->seek_resume_at = 0;
  wuffs_base__status status = wuffs_delivery__counter__initialize(
      &play->losses, sizeof play->losses, WUFFS_VERSION, 0);
  if (status.repr) fprintf(stderr, "Moonshot: %s\n", status.repr);
  play->decoder_skips_seen = play->skipped_pictures;
  play->timed_picture = false;
  play->chapter_selected = false;
  play->opening_seek_serial = play->seek_serial;
  reset_decoder_locked(play, 0, false);
}

static struct bitmap take_cached(struct playback* play, unsigned slot) {
  struct bitmap result = play->history[slot];
  play->cached_bytes -= video_bitmap_bytes(&result);
  --play->cached;
  memmove(play->history + slot, play->history + slot + 1,
          (play->cached - slot) * sizeof(play->history[0]));
  return result;
}

static struct bitmap keep_previous(struct playback* play, struct bitmap bitmap) {
  if (!bitmap.pixels) return bitmap;
  struct bitmap spare = {0};
  bool compact = false;
  if (play->repeat_ready && !bitmap.cycle && bitmap.index - play->decode_from < REPEAT_FRAMES) {
    struct bitmap* slot = &play->compact[bitmap.index % REPEAT_SLOTS];
    if (slot->pixels && slot->index == bitmap.index &&
        slot->timestamp_ns == bitmap.timestamp_ns) {
      spare = bitmap;
      bitmap = *slot;
      *slot = (struct bitmap){0};
    }
    compact = bitmap.av1.i420 && !bitmap.view_width && !bitmap.release_native &&
              video_bitmap_bytes(&bitmap) <= REPEAT_BYTES;
  } else if (play->repeat_ready && !play->replay &&
             (play->visible.cycle || play->visible.index >= play->decode_from + REPEAT_FRAMES)) {
    release_repeat(play);
  }
  size_t size = video_bitmap_bytes(&bitmap);
  if (size > HISTORY_BYTES) return bitmap;
  // Never evict a promised successor during replay. Return to the ordinary
  // slot count gradually so leaving this interval does not free it at once.
  unsigned limit = (compact || play->replay) ? REPEAT_FRAMES :
      (play->cached > HISTORY_SIZE + 1 ? play->cached - 1 : HISTORY_SIZE);
  size_t bytes = limit > HISTORY_SIZE ? REPEAT_FRAMES * REPEAT_BYTES : HISTORY_BYTES;
  for (unsigned i = 0; i < play->cached; ++i) {
    if (play->history[i].index == bitmap.index) {
      if (spare.pixels) video_dispose(take_cached(play, i));
      else spare = take_cached(play, i);
      break;
    }
  }
  while (play->cached >= limit || play->cached_bytes > bytes - size) {
    if (spare.pixels) video_dispose(take_cached(play, 0));
    else spare = take_cached(play, 0);
  }
  play->history[play->cached++] = bitmap;
  play->cached_bytes += size;
  return spare;
}

static void show_frame(struct playback* play, struct bitmap* next) {
  // Preserve the requested chapter through its landing only.
  if (!play->pending_step) play->chapter_selected = false;
  struct bitmap old = play->visible;
  play->visible = *next;
  MS_TRACE(VIEW_SELECT, play->seek_serial, next->index, next->timestamp_ns, next->cycle);
  play->picture_unpainted = true;
  play->moving_selection = false;
  play->bgra.width = 0;
  // A relative index is meaningful only within one anchor. After a
  // second time seek, keeping the visible picture would reinsert stale
  // pixels into the history we just cleared.
  *next = play->new_anchor && old.index >= PROVISIONAL_BASE ? old : keep_previous(play, old);
  video_unpin(next);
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

static void show_cached(struct playback* play, unsigned slot) {
  struct bitmap next = take_cached(play, slot);
  next.presentation_ns = next.timestamp_ns;
  show_frame(play, &next);
  video_dispose(next);
}

// A run ends at the decoder's known position. Inspect only published
// slots, never an in-flight writer. A direct handoff requires zero gap.
// Only ordinary playback can bridge a small gap with cached pictures.
static bool forward_queue_gap_locked(const struct playback* play, unsigned* gap) {
  if (!play->index || !play->ready || !play->have_decoder_position ||
      play->ready > play->slots || play->slots > QUEUE_SIZE || play->first >= play->slots ||
      play->decode_reverse || play->decode_from >= PROVISIONAL_BASE ||
      play->last_skipped_index > play->decoder_position ||
      play->canceled_decoder_generation == play->decoder_generation ||
      play->completed_cycles || play->forward_target || play->error ||
      play->visible.cycle || play->visible.index >= PROVISIONAL_BASE) return false;
  uint64_t first = play->queue[play->first].index;
  uint64_t next = play->visible.index + 1;
  if (first < next || first - next > play->cached || play->cached > REPEAT_FRAMES ||
      first + play->ready - 1 != play->decoder_position) return false;
  for (unsigned i = 0; i < play->ready; ++i) {
    const struct bitmap* b = &play->queue[(play->first + i) % play->slots];
    if (b->cycle || b->index != first + i) return false;
  }
  *gap = (unsigned)(first - next);
  return true;
}

// Put successors at the head of history in playback order. Each removal
// makes room for its same-sized predecessor, so keep_previous cannot
// evict an upcoming picture. Keep the FIFO and its writer untouched.
static bool resume_history_locked(struct playback* play) {
  unsigned gap;
  if (!forward_queue_gap_locked(play, &gap)) return false;
  uint64_t next = play->visible.index + 1;
  struct bitmap sorted[REPEAT_FRAMES];
  memcpy(sorted, play->history, play->cached * sizeof *sorted);
  for (unsigned i = 0; i < gap; ++i) {
    unsigned j = i;
    while (j < play->cached && sorted[j].index != next + i) ++j;
    if (j == play->cached || sorted[j].cycle ||
        video_bitmap_bytes(&sorted[j]) != video_bitmap_bytes(&play->visible))
      return false;
    struct bitmap tmp = sorted[i];
    sorted[i] = sorted[j];
    sorted[j] = tmp;
  }
  memcpy(play->history, sorted, play->cached * sizeof *sorted);
  play->replay = gap;
  MS_TRACE(SEEK_REPLAY, play->seek_serial, play->visible.index, gap, play->ready);
  return true;
}

static const wchar_t* codec_label(const struct bitmap* bitmap) {
#ifdef WUFFS_AV1_EXTRACT
  (void)bitmap;
  return L"AV1 (experimental)";
#else
  if (!bitmap->pixels) return L"WebM";
  if (bitmap->av1.i420 && bitmap->av1.codec == VP9_PLAY_CODEC_HEVC) return L"HEVC";
  if (bitmap->av1.i420 && bitmap->av1.codec == VP9_PLAY_CODEC_H264) return L"H.264";
  if (bitmap->av1.i420) {
    switch (bitmap->av1.codec) {
      case VP9_PLAY_CODEC_VP8: return L"VP8";
      case VP9_PLAY_CODEC_MPEG4: return L"MPEG-4 Visual";
      case VP9_PLAY_CODEC_H263: return L"H.263";
      case VP9_PLAY_CODEC_MJPEG: return L"MJPEG";
      case VP9_PLAY_CODEC_MPEG2: return L"MPEG-1/2";
      case VP9_PLAY_CODEC_UTVIDEO: return L"Ut Video";
      case VP9_PLAY_CODEC_VP6: return L"VP6";
      case VP9_PLAY_CODEC_RV20: return L"RealVideo 2";
      case VP9_PLAY_CODEC_VC1: return L"VC-1";
      case VP9_PLAY_CODEC_WMV1: return L"WMV 7";
      case VP9_PLAY_CODEC_WMV2: return L"WMV 8";
      case VP9_PLAY_CODEC_WMV3: return L"WMV 9";
      case VP9_PLAY_CODEC_AV2: return L"AV2";
      case VP9_PLAY_CODEC_I420: return L"Raw 4:2:0";
      case VP9_PLAY_CODEC_BINK: return L"Bink";
    }
  }
  return bitmap->av1.i420 ? L"AV1" : L"VP9";
#endif
}

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
static const wchar_t* audio_codec_label(struct playback* play) {
  EnterCriticalSection(&play->mutex);
  const wchar_t* label = play->choices.count ? play->choices.tracks[play->choices.selected].codec : NULL;
  if (!label && play->solo) label = play->solo->name;
  LeaveCriticalSection(&play->mutex);
  if (label) return label;
  return L"Opus";
}
#endif

// Do not consume a swap-chain slot just to repaint the old picture as
// paused or seeking. The first target carries the updated status. A slow
// decode or repeated requests still get feedback at the normal UI cadence.
static void request_status_paint(struct playback* play) {
  if (play->seek_feedback_until) play->controls_dirty = true;
  else InvalidateRect(play->window, NULL, FALSE);
}

static bool redraw_composed_controls(struct playback* play);

// The compositor can update a panel without occupying the next video flip.
// Coalesce successive input and decoder notifications within one timer tick.
// On a missed deadline leave the dirty bit set, even on a paused picture.
static bool update_control_layer(struct playback* play, double now,
                                 bool (*commit)(struct playback*)) {
  if (!play->controls_dirty || play->sizing || play->changing_mode ||
      play->picture_unpainted || play->uncapped || !play->visible.pixels ||
      play->painting_tick || (!play->controls_seek && !play->controls_volume &&
      play->seek_feedback_until && now < play->seek_feedback_until))
    return false;
  double last = play->controls_composed_at;
  if (last > 0 && now - last < 0.001 * (TICK_INTERVAL_MS - 1)) return true;
  if (!commit(play)) return false;
  play->controls_composed_at = now;
  play->controls_dirty = false;
  if (now >= play->seek_feedback_until) play->seek_feedback_until = 0;
  return true;
}

static bool control_paint_due(struct playback* play, double now) {
  if (play->seek_feedback_until && now < play->seek_feedback_until) return false;
  play->seek_feedback_until = 0;
  return play->controls_dirty && (play->paused || play->ended || !play->visible.pixels ||
                                  now - play->controls_painted_at >= 1.0 / 30);
}

static const wchar_t queued_scrub_status[] = L"Seek queued";

// Decode can select a frame long before a renderer or even a visible
// window exists. Prepare the real strip for the first paint, but keep the
// external transport mirror at Loading until show_viewer has returned.
static void publish_control_text(struct playback* play, HWND label, const wchar_t* text) {
  if (!label || !text[0] || play->revealing_media ||
      (play->show_on_first_media && play->visible.pixels))
    return;
  SetWindowTextW(label, text);
}

static void title_update(struct playback* play) {
  const wchar_t* state = L"Playing";
  if (!play->path[0]) {
    state = L"No media";
  } else if (play->visible_warning) {
    state = L"Unsupported video";
  } else if (play->deferred.kind == SEEK_RAIL) {
    state = queued_scrub_status;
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
  play->control_state = state;
  wchar_t status[128];
  swprintf(status, sizeof status / sizeof *status,
           L"%ls%ls%ls  |  Loop %ls", state, codec ? L"  |  " : L"", codec ? codec : L"", loop);
  if (wcscmp(play->transport_status, status)) {
    wmemcpy(play->transport_status, status, wcslen(status) + 1);
    publish_control_text(play, play->status_label, play->transport_status);
    if (play->paused || play->ended || !play->visible.pixels)
      request_status_paint(play);
  }
  if (play->filename) {
    // A Windows filename component is normally at most 255 UTF-16 units.
    // Bound the text even for an invalid path supplied on the command line.
    int length = 0;
    while (length < 255 && play->filename[length]) ++length;
    if (length && play->filename[length - 1] >= 0xD800 &&
        play->filename[length - 1] <= 0xDBFF) --length;
    const wchar_t* separator = play->filename[length] ? L"…" : L"";
    swprintf(title, sizeof title / sizeof *title, L"%.*ls%ls — Moonshot (0.3.3-alpha)",
             length, play->filename, separator);
  } else {
    swprintf(title, sizeof title / sizeof *title, L"Moonshot (0.3.3-alpha)");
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
  if (!play->ticker && play->window) {
    if (!SetTimer(play->window, IDLE_TIMER, IDLE_INTERVAL_MS, NULL)) play->notice = NULL;
    request_playback_tick(play);
  }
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
// fits the work area, except for the first expansion of an untouched
// empty window, which keeps its top left corner. A maximized or
// minimized window keeps its state, and a fullscreen one stays fullscreen:
// the fit becomes their restored (normal) placement instead. During a
// user's move or resize the user's size wins and the fit is dropped.
static int control_height(struct playback* play);
static SIZE control_video_client(SIZE picture, UINT dpi);
#ifdef WUFFS_VIEWER_SUBTITLES
static void prepare_opening_subtitles(struct playback* play);
#endif

static void fit_to_video(struct playback* play) {
  if (!play->fit_next || !play->visible.pixels) return;
  play->fit_next = false;
  bool idle = play->fit_idle;
  play->fit_idle = false;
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
  client = control_video_client(client, window_dpi(window));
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
    if (!GetWindowRect(window, &current)) return;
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
    // Growing and moving the first GDI surface together can expose
    // copies of the old control strip at both origins for one refresh.
    if (idle && IsWindowVisible(window) && current.left >= work.left && current.top >= work.top &&
        width >= current.right - current.left && height >= current.bottom - current.top &&
        current.left <= work.right - width && current.top <= work.bottom - height) {
      MS_TRACE(START_IDLE_ANCHOR, width, height, 0, 0);
      SetWindowPos(window, NULL, 0, 0, width, height,
                   SWP_NOMOVE | SWP_NOCOPYBITS | SWP_NOZORDER | SWP_NOACTIVATE);
    } else {
      SetWindowPos(window, NULL, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
    }
#ifdef WUFFS_VIEWER_SUBTITLES
    prepare_opening_subtitles(play);
#endif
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
#ifdef WUFFS_VIEWER_SUBTITLES
  prepare_opening_subtitles(play);
#endif
}

// Leave room for the first video before revealing a new empty window.
// Keep its default size and the OS cascade position wherever it fits.
static void reserve_fit_space(HWND window) {
  MONITORINFO m = {.cbSize = sizeof m};
  RECT before;
  if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &m) ||
      !GetWindowRect(window, &before)) return;
  SIZE limit = {(m.rcMonitor.right - m.rcMonitor.left) * 2 / 3,
                (m.rcMonitor.bottom - m.rcMonitor.top) * 2 / 3};
  unsigned dpi = window_dpi(window);
  RECT frame = window_for_client(control_video_client(limit, dpi), GetWindowLongPtrW(window, GWL_STYLE),
                                  GetWindowLongPtrW(window, GWL_EXSTYLE), dpi);
  int x = min(before.left, m.rcWork.right - (frame.right - frame.left));
  int y = min(before.top, m.rcWork.bottom - (frame.bottom - frame.top));
  x = max(m.rcWork.left, x);
  y = max(m.rcWork.top, y);
  if (x != before.left || y != before.top) {
    MS_TRACE(START_IDLE_CLAMP, before.left - x, before.top - y, 0, 0);
    SetWindowPos(window, NULL, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
  }
}

static void show_viewer(HWND window) {
  // Drawing into the hidden HWND does not prime its redirection surface.
  // Let ShowWindow choose the actual client (including launch maximized),
  // then build the entire first image before exposing it to composition.
  // Keep the black class brush and waiting fill for the fallback path.
  BOOL cloak = TRUE;
  HRESULT cover = DwmSetWindowAttribute(window, DWMWA_CLOAK, &cloak, sizeof cloak);
  MS_TRACE(START_SHOW, cover, 0, 0, 0);
  ShowWindow(window, SW_SHOWNORMAL);
  MS_TRACE(START_SHOWN, 0, 0, 0, 0);
  if (IsWindowVisible(window) && !IsIconic(window)) {
    // WM_ERASEBKGND deliberately suppresses clears during live sizing.
    // If DWM rejected the cloak, prime this surface explicitly before
    // potentially slow first-use font or presentation calls.
    if (FAILED(cover)) {
      HDC dc = GetDC(window);
      if (dc) {
        RECT area;
        if (GetClientRect(window, &area)) FillRect(dc, &area, (HBRUSH)GetStockObject(BLACK_BRUSH));
        GdiFlush();
        ReleaseDC(window, dc);
      }
    }
    InvalidateRect(window, NULL, FALSE);
    UpdateWindow(window);
    GdiFlush();
    // GdiFlush alone drains this thread's batch. For a large redirection
    // surface DWM can still be copying lower rows when the cloak lifts.
    // Fence that one initial image, never later paints or live resizes.
    if (SUCCEEDED(cover)) {
      MS_TRACE(START_FLUSH, 0, 0, 0, 0);
      HRESULT hr = DwmFlush();
      MS_TRACE(START_FLUSHED, hr, 0, 0, 0);
      (void)hr;
    }
  }
  if (SUCCEEDED(cover)) {
    cloak = FALSE;
    HRESULT reveal = DwmSetWindowAttribute(window, DWMWA_CLOAK, &cloak, sizeof cloak);
    MS_TRACE(START_REVEAL, reveal, 0, 0, 0);
    if (FAILED(reveal)) {
      // Never strand a player running invisibly if the compositor fails
      // between the two calls. A lost compositor can also lose the cloak.
      DWORD flags = 0;
      if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &flags, sizeof flags)) &&
          (flags & DWM_CLOAKED_APP) &&
          FAILED(DwmSetWindowAttribute(window, DWMWA_CLOAK, &cloak, sizeof cloak))) {
        vp9_startup_error(L"Could not show the playback window.");
        PostMessageW(window, WM_CLOSE, 0, 0);
      }
    }
  }
}

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
static void report_audio(struct playback* play) {
  struct audio_metrics metrics;
  if (play->diagnose && play->audio && audio_output_metrics(play->audio, &metrics)) {
    fprintf(stderr, "Moonshot: WASAPI buffer %u frames, period %u frames, ",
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
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_MP4_AUDIO) && defined(WUFFS_VIEWER_MKV_AUDIO)
  struct video_seek_table* table = ready ? play->seek_table : NULL;
#endif
  LeaveCriticalSection(&play->mutex);
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_MP4_AUDIO) && defined(WUFFS_VIEWER_MKV_AUDIO)
  if (table) audio_output_share_directory(play->path, play->track_id, table);
#endif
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
  play->seek_resume_at = 0;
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
  if (seek) present_note('E', play->seek_serial, play->decoder_generation, pts, play->paused, 0, 0);
  avsync_reset_rates(&play->avsync);
  play->audio = audio_output_start_program(play->path, vp9_play_native_audio, pts,
                                           play->stream_rate, play->track_id, index);
  audio_output_set_volume(play->audio, NULL, play->muted ? 0 : play->volume);
  play->audio_note = NULL;
  play->silent_clock = play->heard_audio = false;
  play->audio_only = false;
  play->audio_origin = false;
  play->audio_done = false;
  play->audio_handoff = false;
  play->resume_anchor_until = 0;
  play->audio_seek = false;
  play->seek_audio_prepared = false;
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

static bool seek_audio_matches(struct playback* play, int64_t pts) {
  return play->seek_audio_prepared && play->audio && play->seek_audio_target == pts &&
         play->target_stream_rate == preferred_stream_rate(play) &&
         audio_output_seek_current(play->audio);
}

// Inspect the same successor as advance, under the queue lock. If its
// PTS is beyond one native period plus the observed pipeline, it cannot
// need a slot occupied by the target. An immediate start leaves at most
// one refresh of lateness from that reservation. Keep the aligned start
// on a cycle boundary where the new audio duration is not known yet.
static bool seek_inside_lookahead_locked(const struct playback* play) {
  if (!play->ready) return false;
  const struct bitmap* next = play->replay ? &play->history[0] : &play->queue[play->first];
  if (play->stop_cycle && next->cycle >= play->stop_cycle) return false;
  // At picture zero bridge_audio_preroll can fill further slots with
  // the still while waiting for the first clock observation.
  if ((!play->visible.index && !play->visible.cycle) || next->cycle != play->visible.cycle) return true;
  uint32_t lead = max(play->display_queue_delay, play->fresh_queue);
  double period = 2 * vp9_half_refresh_ns(play->display_rate, play->stream_rate);
  return pts_interval(play->visible.timestamp_ns, next->timestamp_ns) <= ceil((lead + 1) * period);
}

// A composed seek target can still be a refresh away after the next
// vblank. Starting media as soon as Present returns can leave every
// successor one slot late. Use the same observed endpoint/display grid
// as startup, while the prepared session is still paused.
static void arm_seek_grid(struct playback* play, double now, bool align) {
  if (!align || play->muted || !play->volume || play->held_playback || play->first_picture_pending ||
      play->replacement_pending || play->sizing || !play->audio_origin ||
      (!play->display_queue_delay && !play->fresh_queue) || play->feedback_chain != play->submitted_chain ||
      !vp9_renderer_is_composed(play->renderer) ||
      play->feedback_chain != vp9_renderer_swap_chain_generation(play->renderer) ||
      !next_native_refresh(play, now).valid) return;
  audio_output_start_grid(play->audio, (double)play->display_sync_qpc * 1e7 / play->counter_frequency,
                          1e7 * play->display_rate.denominator / play->display_rate.numerator);
}

// The display restarts even when no audio grid was armed (muted gain,
// a long target, a replacement session or no depth history). Date the
// refill from release, never from the seek request or the paused paint.
static void begin_seek_feedback(struct playback* play, double now) {
  if (play->held_playback || play->sizing || play->replacement_pending ||
      !vp9_renderer_is_composed(play->renderer)) return;
  // A paused repaint and the release can both arrive late on an empty
  // chain. Require fresh confirmation even if the release repaint has
  // not been submitted yet. Retain the already learned pipeline depth.
  if (!play->fresh_queue && play->submitted_present - play->displayed_present <= 1 &&
      play->observed_queue_delay > play->display_queue_delay)
    play->matching_delay_samples = 0;
  if (play->visible.index && !play->visible.cycle && play->seek_serial != play->opening_seek_serial)
    play->seek_resume_at = now;
}

// Called only while paused. Both indexed and planned restarts can prime
// audio before decoding the target. Its actual PTS is checked on selection
// and again at the clock handoff. No unmatched prediction may play.
static void prepare_seek_audio(struct playback* play, int64_t pts) {
  // An early click can land during display preroll. Prime its paused
  // audio concurrently with decoding, even while the old flip drains.
  // Resume still checks the exact selected PTS, generation and rate.
  enum audio_route_state route = audio_route_state(play->route);
  MOONSHOT_STAGE(136, play->seek_serial, play->first_picture_pending, play->wait_for_rate,
                 route, play->paused);
  if (!play->audio_seek || !play->paused || play->wait_for_rate ||
      play->uncapped || route != AUDIO_ROUTE_OPEN || seek_audio_matches(play, pts)) return;
  replace_audio_at(play, pts, true);
  play->seek_audio_prepared = play->audio && !play->audio_seek;
  play->seek_audio_target = pts;
  play->audio_seek = true;
}
#endif

#ifdef WUFFS_VIEWER_SUBTITLES
enum { SUB_CHOICE_AUTO = -2, SUB_CHOICE_OFF = -1 };

// Start work on an unambiguous default track while the first flip surface
// is being prepared. Never wait for the subtitle index or audio selection.
// Fonts still arrive through the normal draw path. Source switches reset
// speculative work and a mismatched layout cannot supply a fallback.
static void prepare_opening_subtitles(struct playback* play) {
  if (!play->subs || play->uncapped || play->sub_choice != SUB_CHOICE_AUTO) return;
  RECT client;
  if (!GetClientRect(play->window, &client)) return;
  int height = client.bottom - (play->fullscreen ? 0 : control_height(play));
  if (client.right <= 0 || height <= 0 || !sub_index_try_lock(play->subs)) return;
  int choice = sub_index_tracks_known(play->subs) ? sub_index_default_track(play->subs, false) : -1;
  if (choice >= 0 && choice == sub_index_default_track(play->subs, true) &&
      !sub_index_font_count(play->subs)) {
    const struct sub_track* track = sub_index_track(play->subs, (uint32_t)choice);
    if (track) {
      if (!play->sub_renderer) play->sub_renderer = sub_renderer_create();
      const struct bitmap* frame = &play->visible;
      RECT box = aspect_fit(client.right, height, frame->render_width, frame->render_height);
      sub_renderer_prepare_opening(play->sub_renderer, track, frame->timestamp_ns,
                                   box.right - box.left, box.bottom - box.top);
    }
  }
  sub_index_unlock(play->subs);
}

static void subtitles_close(struct playback* play) {
  EnterCriticalSection(&play->mutex);
  struct sub_survey* survey = play->sub_survey;
  play->sub_survey = NULL;
  LeaveCriticalSection(&play->mutex);
  sub_survey_release(survey);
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
  play->sub_landing_pending = false;
  play->sub_landing_pts = INT64_MIN;
  play->sub_retry.pending = false;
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

// Caller holds the subtitle index lock. Both preparation and painting
// resolve an explicit selection by identity after a source change.
static int selected_subtitle(struct playback* play, const bool* japanese) {
  int choice = play->sub_choice;
  if (choice == SUB_CHOICE_AUTO && sub_index_tracks_known(play->subs))
    choice = japanese ? sub_index_default_track(play->subs, *japanese) : automatic_subtitle(play);
  else if (choice >= 0) choice = sub_index_match_track(play->subs, play->sub_explicit);
  return choice;
}

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
static bool seek_caption_pending(const struct sub_track* track, int64_t pts) {
  return track && !track->complete &&
         !sub_track_previous_active(track, pts, sub_track_after(track, pts));
}

// Never repeat an admitted hint: doing so could cancel the very raster
// that is being prepared for the landing. The audio choice was captured
// at dispatch. Never race the freshly awakened decoder for play->mutex.
static bool prepare_seek_subtitles(struct playback* play, int64_t pts) {
  if (!play->subs || play->sub_retry.ordered || play->sub_choice == SUB_CHOICE_OFF) return true;
  if (!play->sub_renderer) return true;  // First fitted picture has its own opening hint.
  if (!sub_index_try_lock(play->subs)) return false;
  if (!sub_index_tracks_known(play->subs) ||
      (play->sub_choice == SUB_CHOICE_AUTO && !play->sub_retry.language_known)) {
    sub_index_unlock(play->subs);
    return false;
  }
  int choice = selected_subtitle(play, &play->sub_retry.japanese);
  const struct sub_track* track = choice >= 0 ? sub_index_track(play->subs, (uint32_t)choice) : NULL;
  play->sub_retry.awaiting_packet = seek_caption_pending(track, pts);
  bool done = !play->sub_retry.awaiting_packet &&
              sub_renderer_prepare_seek(play->sub_renderer, track, pts, play->visible.timestamp_ns);
  sub_index_unlock(play->subs);
  return done;
}

// Caller holds the playback mutex. Never retain a track or decoder pointer.
static void subtitle_language_locked(struct playback* play) {
  play->sub_retry.language_known = play->choices_known;
  play->sub_retry.japanese = play->choices.selected < play->choices.count &&
                            play->choices.tracks[play->choices.selected].japanese;
#ifdef WUFFS_VIEWER_AV1
  // Linked chapter timestamps need source remapping at the landing.
  play->sub_retry.ordered = play->ordered_chapters && video_index_program(play->index);
#endif
}

static void remember_subtitle_seek_locked(struct playback* play, uint64_t frame, int64_t pts) {
  subtitle_language_locked(play);
  play->sub_retry.attempts = 0;
  play->sub_retry.awaiting_packet = false;
  play->sub_retry.serial = play->seek_serial;
  play->sub_retry.generation = play->decoder_generation;
  play->sub_retry.media = play->media_generation;
  play->sub_retry.frame = frame;
  play->sub_retry.pts = pts;
}

static bool take_subtitle_retry_locked(struct playback* play) {
  if (!play->sub_retry.pending) return false;
  play->sub_retry.pending = false;
  bool same = play->step_index == PROVISIONAL_BASE ? play->anchor_ns == play->sub_retry.pts :
              play->index && play->step_index < PROVISIONAL_BASE;
  if (!same || !play->pending_step || play->audition_step || play->reseek_index ||
      play->deferred.kind != SEEK_IDLE || play->error ||
      play->sub_retry.serial != play->seek_serial || play->sub_retry.frame != play->step_index ||
      play->sub_retry.media != play->media_generation ||
      play->sub_retry.generation != play->decoder_generation ||
      play->sub_retry.generation == play->canceled_decoder_generation) return false;
  subtitle_language_locked(play);
  return true;
}

// Check for a late packet only while the matching seek is still pending.
// Retry actual contention at most three times. No extra timer or wait.
static void offer_subtitle_hint(struct playback* play) {
  bool waiting = play->sub_retry.awaiting_packet;
  play->sub_retry.awaiting_packet = false;
  bool admitted = prepare_seek_subtitles(play, play->sub_retry.pts);
  if (play->sub_retry.awaiting_packet) {
    if (!waiting) MS_TRACE(SUB_HINT_WAIT, play->sub_retry.pts, play->seek_serial, 0, 0);
    play->sub_retry.pending = true;
    return;
  }
  ++play->sub_retry.attempts;
  play->sub_retry.pending = !admitted && play->sub_retry.attempts <= 3;
  MS_TRACE(SUB_HINT, play->sub_retry.pts, play->seek_serial, admitted, play->sub_retry.attempts);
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
  if (play->sub_landing_pending && !play->pending_step) {
    play->sub_landing_pending = false;
    play->sub_landing_pts = pts;
  }
  if (!play->subs) return false;
  MOONSHOT_STAGE(7, play->seek_serial, frame->index, pts, 0, 0);
  sub_index_lock(play->subs);
  MOONSHOT_STAGE(8, play->seek_serial, frame->index, pts, 0, 0);
  // The renderer (its worker starts GDI+) starts with the first file that
  // has subtitles, not at launch.
  if (!play->sub_renderer && sub_index_track_count(play->subs)) {
    play->sub_renderer = sub_renderer_create();
  }
  if (!play->sub_renderer) {
    sub_index_watch(play->subs, NULL, pts, !wants_forward_playback(play));
    sub_index_unlock(play->subs);
    MOONSHOT_STAGE(9, play->seek_serial, frame->index, pts, -1, 0);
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
  int choice = selected_subtitle(play, NULL);
  const struct sub_track* track = choice >= 0 ? sub_index_track(play->subs, (uint32_t)choice) : NULL;
  sub_index_watch(play->subs, track, pts, !wants_forward_playback(play));
  // Use the decoded picture, never a scaled preview or HDR overlay. Do
  // not infer non-square pixels from a rounded window size during resize.
  const bool anamorphic = !(frame->av1.i420 && frame->av1.missing) &&
      frame->render_width && frame->render_height &&
      (uint64_t)frame->width * frame->render_height != (uint64_t)frame->height * frame->render_width;
  const struct sub_event* draft = track ? sub_index_seek_draft(
      play->subs, track, play->seek_serial, play->pending_step, pts) : NULL;
  if (draft) sub_renderer_prepare_draft(play->sub_renderer, track, draft);
  bool drawn = track && !sub_index_pgs_pending(track, pts, play->sub_landing_pts) &&
      sub_renderer_draw_video(play->sub_renderer, canvas, box, track, pts,
      anamorphic ? frame->width : 0, anamorphic ? frame->height : 0,
      play->held_playback && play->step_direction < 0) > 0;
  sub_index_unlock(play->subs);
  MOONSHOT_STAGE(9, play->seek_serial, frame->index, pts, choice, drawn);
  return drawn;
}
#endif

#include "player-track-names.inc"

// Snapshot the same selections used by the renderers.
// No window calls while holding a media or subtitle lock.
static void refresh_track_status(struct playback* play) {
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
  play->wave_subtitles = false;
#endif
  struct selected_names names = {0};
  wchar_t video_prefix[80] = L"  |  V 1/1 ";
  wchar_t audio[48] = {0}, subtitles[72] = {0};
  const wchar_t* video = play->visible.pixels ? codec_label(&play->visible) : NULL;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  EnterCriticalSection(&play->mutex);
  viewer_selected_names(&play->choices, &names);
#ifdef VIEWER_SWITCH_VIDEO
  const struct video_choices* tracks = &play->choices.video;
  unsigned videos = tracks->count, selected = tracks->selected;
  if (selected < videos) viewer_track_text(names.video, tracks->tracks[selected].name, 128);
  if (play->chapter_pending || video_index_program(play->index)) videos = 0;
  if (videos > 1)
    swprintf(video_prefix, sizeof video_prefix / sizeof *video_prefix,
             L"  |  V %u/%u ", selected + 1, videos);
  if (play->views.count > 1) {
    size_t used = wcslen(video_prefix);
    swprintf(video_prefix + used, sizeof video_prefix / sizeof *video_prefix - used,
             L"View %u/%u %ls%ls", play->views.selected, play->views.count,
             play->views.name ? play->views.name : L"", play->views.name ? L" " : L"");
  }
#endif
  unsigned count = play->choices.count;
  unsigned index = play->choices.selected;
  const wchar_t* codec = index < count ? play->choices.tracks[index].codec : NULL;
  bool standalone = play->have_audio_extent || play->audio_only;
  LeaveCriticalSection(&play->mutex);
  if (!count && standalone) {
    count = 1;
    index = 0;
    codec = audio_codec_label(play);
  }
  play->controls_audio = count && play->path[0];
  if (!play->controls_audio) play->volume_wheel = 0;
  if (play->controls_audio)
    swprintf(audio, sizeof audio / sizeof *audio, L"  |  A %u/%u %ls",
             index + 1, count, codec ? codec : L"Audio");
#endif
#ifdef WUFFS_VIEWER_SUBTITLES
  if (play->subs) {
    sub_index_lock(play->subs);
    uint32_t n = sub_index_track_count(play->subs);
    int choice = play->sub_choice;
    if (choice == SUB_CHOICE_AUTO)
      choice = sub_index_tracks_known(play->subs) ? automatic_subtitle(play) : SUB_CHOICE_OFF;
    else if (choice >= 0)
      choice = sub_index_match_track(play->subs, play->sub_explicit);
    const struct sub_track* track = choice >= 0 ? sub_index_track(play->subs, (uint32_t)choice) : NULL;
    const wchar_t* label = track ? sub_codec_label(track->codec) : NULL;
    unsigned formats = 0;
    if (!track) {
      for (uint32_t i = 0; i < n; ++i) {
        const struct sub_track* t = sub_index_track(play->subs, i);
        if (t && t->codec >= SUB_CODEC_SRT && t->codec <= SUB_CODEC_PGS)
          formats |= 1u << t->codec;
      }
    }
    viewer_selected_subtitle(track, &names);
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
    play->wave_subtitles = track != NULL;
#endif
    sub_index_unlock(play->subs);
    if (label) {
      swprintf(subtitles, sizeof subtitles / sizeof *subtitles,
               L"  |  S %d/%u %ls", choice + 1, n, label);
    } else if (n) {
      swprintf(subtitles, sizeof subtitles / sizeof *subtitles, L"  |  S off/%u", n);
      for (unsigned i = SUB_CODEC_SRT; i <= SUB_CODEC_PGS; ++i) {
        if (!(formats & (1u << i))) continue;
        size_t used = wcslen(subtitles);
        swprintf(subtitles + used, sizeof subtitles / sizeof *subtitles - used,
                 L" %ls", sub_codec_label((enum sub_codec)i));
      }
    }
  }
#endif
  // Keep the compact label and its automation mirror stable. Prefer the
  // expanded label in the strip and offer it on hover at narrower widths.
  if (!video) names.video[0] = 0;
  if (!audio[0]) names.audio[0] = 0;
  if (!subtitles[0]) names.subtitle[0] = 0;
  play->control_detail[0] = 0;
  if (names.video[0] || names.audio[0] || names.subtitle[0]) {
    size_t cap = sizeof play->control_detail / sizeof *play->control_detail;
    int n = swprintf(play->control_detail, cap, L"%ls%ls%ls%ls%ls%ls%ls%ls%ls%ls%ls  |  Loop %ls",
                     play->control_state ? play->control_state : L"Loading",
                     video ? video_prefix : L"", video ? video : L"",
                     names.video[0] ? L" · " : L"", names.video,
                     audio, names.audio[0] ? L" · " : L"", names.audio,
                     subtitles, names.subtitle[0] ? L" · " : L"", names.subtitle,
                     play->looping ? L"on" : L"off");
    if (n < 0 || (size_t)n >= cap) play->control_detail[0] = 0;
  }
  wchar_t text[sizeof play->control_status / sizeof *play->control_status];
  int len = swprintf(text, sizeof text / sizeof *text, L"%ls%ls%ls%ls%ls  |  Loop %ls",
                     play->control_state ? play->control_state : L"Loading",
                     video ? video_prefix : L"", video ? video : L"", audio, subtitles,
                     play->looping ? L"on" : L"off");
  if (len >= 0 && (size_t)len < sizeof text / sizeof *text && wcscmp(text, play->control_status)) {
    wmemcpy(play->control_status, text, (size_t)len + 1);
    publish_control_text(play, play->track_label, play->control_status);
  }
}

static void cancel_video_click(struct playback* play) {
  play->video_click_completed = false;
  play->video_click_pressed = false;
}

static void thumbnail_reset(struct playback* play);
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
static void wave_reset(struct playback* play);
static void wave_scan_gate(struct wave_scan* scan, bool allow);
#endif
static void thumbnail_begin(struct playback* play);
static void thumbnail_interrupt(struct playback* play);
static void thumbnail_cancel(struct playback* play);
static bool start_window_threads(struct playback* play);
static void control_end_drag(struct playback* play);

static bool media_open(struct playback* play, const wchar_t* path) {
  MS_TRACE(MEDIA_OPEN, play->media_generation, play->seek_serial, play->pending_step, play->resume_wait);
  size_t path_length = path ? wcslen(path) : 0;
  if (!path_length || path_length >= MAX_MEDIA_PATH) return false;
  // An idle launch does not need codec workers or a playback timer.
  // Start them before publishing the first file. A cancelled file picker
  // leaves the idle window alone, including its graphics device.
  if (!play->ticker) {
    if (!start_window_threads(play)) {
      notice(play, L"Could not start playback workers");
      return false;
    }
    KillTimer(play->window, IDLE_TIMER);
    play->timing.previous_tick = 0;
  }
  vp9_renderer_prepare(play->renderer);
  cancel_video_click(play);
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
  wave_reset(play);
#endif
  thumbnail_reset(play);
  if (play->controls_seek || play->controls_volume) {
    control_end_drag(play);
    if (GetCapture() == play->window) ReleaseCapture();
  }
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
  play->silent_clock = play->heard_audio = false;
  play->audio_note = NULL;
  play->audio_resume_pts = INT64_MIN;
  play->seek_audio_prepared = false;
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
  audio_output_reset_history();
#endif
  EnterCriticalSection(&play->mutex);
  struct video_index* old_index = play->index;
  play->catchup = (struct video_catchup){.skipped_seen = play->skipped_pictures};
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
#ifdef VIEWER_SWITCH_VIDEO
  play->video_request = (struct video_request){0};
  play->views = (struct video_views){0};
#endif
  play->choices_known = false;
  play->controls_audio = false;
  play->volume_wheel = 0;
  play->track_id = 0;
#ifdef WUFFS_VIEWER_MP4_AUDIO
  audio_output_prepare_scan(&play->extent_history, play->uncapped ? NULL : play->path, 0);
#endif
#endif
  play->solo = NULL;
  play->fractional_cadence = 0;
  play->video_timing = (struct vp9_video_timing){0};
  play->missing_video = false;
#ifdef WUFFS_VIEWER_MP4_AUDIO
  mp4_audio_reset_missing();
#endif
#if defined(WUFFS_VIEWER_SUBTITLES) && defined(WUFFS_VIEWER_AV1) && \
    defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_MP4_AUDIO) && defined(WUFFS_VIEWER_MKV_AUDIO)
  if (!play->uncapped) play->sub_survey = sub_survey_create();
#endif
  InterlockedIncrement(&play->media_generation);
  MS_TRACE(MEDIA_CHANGED, play->media_generation, play->seek_serial, play->uncapped, 0);
  if (!play->uncapped) thumbnail_begin(play);
  reset_opening_decoder_locked(play);
  LeaveCriticalSection(&play->mutex);
  video_index_release(old_index);
  video_seek_resume_index(old_seek_table);
  video_seek_release(old_seek_table);
  while (play->cached) video_dispose(take_cached(play, 0));
  video_dispose(play->visible);
  video_dispose(play->bgra);
  play->bgra = (struct bitmap){0};
  play->visible_warning = NULL;
  memset(&play->visible, 0, sizeof play->visible);
  play->paused = false;
  play->stop_cycle = play->looping ? 0 : 1;
  play->ended = false;
  play->end_wait = 0;
  play->clock_started = false;
  play->deferred.kind = SEEK_IDLE;
  play->recheck_rate_after_scan = false;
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
  play->seek_picture_pending = false;
  play->seek_feedback_until = 0;
  // Every open fits the window to the new video (fit_to_video).
  play->fit_next = true;
  play->last_update = 0;
  play->frame_ms = 0;
  play->notice = NULL;
#ifdef WUFFS_VIEWER_SUBTITLES
  sub_sources_open_survey(&play->sub_sources, play->path, play->window, play->sub_survey);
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

// Do not restart a decoder whose queue contains the exact picture. The
// ring's unpublished write slot stays put when we consume its head. Skipped
// queue members remain reusable allocations rather than becoming history.
static bool select_queued_locked(struct playback* play, uint64_t target) {
  if (play->reposition || play->decode_reverse || play->new_anchor) return false;
  for (unsigned i = 0; i < play->ready; ++i) {
    unsigned at = (play->first + i) % play->slots;
    if (play->queue[at].index != target) continue;
    play->replay = 0;
    video_unpin_range(play->queue, play->slots, play->first, i);
    play->first = at;
    play->ready -= i;
    play->queue[at].presentation_ns = play->queue[at].timestamp_ns;
    show_queued(play);
    return true;
  }
  return false;
}

// Retarget within the same GOP, even during preroll before the decoder
// has called us back. Its first eligible output then bounds the walk.
// Once output begins the position includes any in-flight conversion.
static bool continue_seek_locked(struct playback* play, uint64_t target) {
  bool preroll = play->pending_step && play->step_index < PROVISIONAL_BASE &&
                 !play->slots && !play->ready && !play->have_decoder_position;
  uint64_t position = preroll ? play->decode_from : play->decoder_position;
  uint64_t next;
  if (play->reposition || play->decode_reverse ||
      !play->index || (!preroll && (!play->slots || !play->have_decoder_position)) ||
      play->canceled_decoder_generation == play->decoder_generation ||
      play->completed_cycles || play->finished || play->error || play->new_anchor ||
      target <= position || target >= play->video_timing.count ||
      play->decode_from >= PROVISIONAL_BASE) return false;
#ifdef WUFFS_VIEWER_AV1
  // Two neighboring chapter cuts may each start in the middle of a
  // different GOP and expose no navigable keys. Jump to the destination
  // occurrence before consulting its decoder, even during preroll.
  if (play->ordered_chapters && video_index_program(play->index)) return false;
#endif
  if (video_index_adjacent_keyframe(play->index, position, true, &next) && next <= target)
    return false;
#ifdef WUFFS_VIEWER_AVC
  // The optional non-reference policy can already have omitted this AU.
  if (avc_play_skip_display) return false;
#ifdef WUFFS_VIEWER_AV1
  // Keep active preroll and already retargeted decoders running. Otherwise
  // long HEVC walks can be faster via the indexed dependency planner.
  if (!play->pending_step && !play->forward_target && play->visible.av1.i420 &&
      play->visible.av1.codec == VP9_PLAY_CODEC_HEVC &&
      video_index_prefers_restart(play->index, position, target)) return false;
#endif
#endif
  play->forward_target = target;
  // Drain only published slots. The writer may own the next one.
  if (play->ready) {
    video_unpin_range(play->queue, play->slots, play->first, play->ready);
    play->first = (play->first + play->ready) % play->slots;
  }
  play->replay = 0;
  play->ready = 0;
  reset_recovery_locked(play);
  WakeAllConditionVariable(&play->changed);
  return true;
}

struct video_switch {
  struct video_request request;
  unsigned selected;
  int64_t pts;
};

static void select_frame(struct playback* play, uint64_t target, bool resume, bool audition,
                         const struct video_switch* change) {
  play->chapter_selected = false;
  MS_TRACE(SEEK_REQUEST, play->seek_serial + 1, target, resume, audition);
  MOONSHOT_STAGE(1, play->seek_serial + 1, target, resume, audition, play->paused);
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
  wave_scan_gate(play->wave_worker, false);
#endif
  thumbnail_interrupt(play);
  MS_TRACE(SEEK_QUIESCE, play->seek_serial + 1, play->paused, play->pending_step, play->resume_wait);
  MOONSHOT_STAGE(2, play->seek_serial + 1, target, 0, 0, 0);
  if (play->visible.pixels && !play->seek_feedback_until)
    play->seek_feedback_until = now_seconds(play) + 1.0 / 30;
  pause_playback(play, true);
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play->preview) audio_preview_stop(play->preview);
#endif
  play->deferred.kind = SEEK_IDLE;
  play->resume_after_step = resume;
  play->audition_step = audition;
  MOONSHOT_STAGE(3, play->seek_serial + 1, target, 0, 0, 0);
  MS_TRACE(SEEK_LOCK, play->seek_serial + 1, target, 0, 0);
  EnterCriticalSection(&play->mutex);
  MS_TRACE(SEEK_LOCKED, play->seek_serial + 1, play->decoder_generation, play->ready, play->slots);
#ifdef VIEWER_SWITCH_VIDEO
  struct video_index* old_index = NULL;
  struct video_seek_table* old_table = NULL;
  if (change) {
    // A track change is a seek on a different video timeline. Keep the
    // file's audio and subtitle choices, but no video index, Cue, picture
    // or preview may be reused across this generation boundary.
    old_index = play->index;
    old_table = play->seek_table;
    play->index = NULL;
    play->seek_table = NULL;
    play->choices.video.selected = change->selected;
    play->video_request = change->request;
    if (change->request.view) {
      play->views.selected = change->request.view;
      play->views.name = NULL;
    } else play->views = (struct video_views){0};
    play->anchor_ns = change->pts;
    play->new_anchor = true;
    play->total = 0;
    play->count_known = false;
    play->seek_log_count = play->seek_log_next = 0;
    play->scan_done = false;
    play->fractional_cadence = 0;
    play->recheck_rate_after_scan = play->match_refresh;
    play->video_timing = (struct vp9_video_timing){0};
    play->missing_video = false;
    play->catchup = (struct video_catchup){.skipped_seen = play->skipped_pictures};
    InterlockedIncrement(&play->media_generation);
    if (!play->uncapped) thumbnail_begin(play);
  }
#else
  (void)change;
#endif
  absolute_frame(play, &target);
  if (play->wait_for_rate && !play->scan_done) {
    // An explicit early seek may use Cues before the frame-rate survey
    // completes. Use source speed for now and reconsider at publication.
    play->wait_for_rate = false;
    play->recheck_rate_after_scan = true;
  }
  ++play->seek_serial;
#ifdef WUFFS_VIEWER_SUBTITLES
  play->sub_landing_pending = !audition;
  play->sub_retry.pending = false;
#endif
  present_note('K', play->seek_serial, play->decoder_generation, target,
               target >= PROVISIONAL_BASE ? play->anchor_ns : 0, resume, audition);
  reset_recovery_locked(play);
  bool current = !play->pending_step && !play->new_anchor && !play->reposition && !play->ended &&
                 play->visible.pixels && !play->visible.cycle && play->visible.index == target;
  if (current || select_queued_locked(play, target)) {
    MS_TRACE(SEEK_HIT, play->seek_serial, target, current, play->ready);
    play->pending_step = false;
  } else {
    unsigned slot = 0;
    while (slot < play->cached && play->history[slot].index != target) ++slot;
    if (slot < play->cached) {
      MS_TRACE(SEEK_HISTORY, play->seek_serial, target, slot, play->cached);
      play->pending_step = false;
      play->replay = 0;
      show_cached(play, slot);
      play->reposition = true;
    } else {
      bool same_request = play->pending_step && !play->new_anchor && play->step_index == target;
      if (!same_request && !continue_seek_locked(play, target)) {
        bool repeated = resume && !audition && !play->uncapped && play->index &&
                        target && target < PROVISIONAL_BASE && target == play->decode_from &&
                        !play->decode_reverse && !play->completed_cycles;
        reset_decoder_locked(play, target, false);
        play->repeat_seek = repeated;
      }
      MS_TRACE(SEEK_TARGET, play->seek_serial, play->decoder_generation, target, play->forward_target);
      play->step_index = target;
      play->pending_step = true;
      play->reposition = false;
    }
  }
  play->playing_seek = resume && play->pending_step && !play->forward_target ? play->seek_serial : 0;
  play->seek_restart_seconds = 0;
  // The target may be in the queue while a successor was already
  // discarded as late under the old clock. Check the bridge on resume.
  if (!play->pending_step && play->last_skipped_index > target) play->reposition = true;
  play->seek_picture_pending = !play->pending_step;
  play->seek_picture_wait_since = 0;
  if (!play->pending_step)
    present_note('F', play->seek_serial, play->decoder_generation, target,
                 play->visible.timestamp_ns, 1, 0);
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  int64_t seek_pts = 0, end;
  bool have_pts = !audition && play->pending_step && play->index && target < PROVISIONAL_BASE &&
                  video_index_frame_interval(play->index, target, &seek_pts, &end);
  bool prepare = resume && have_pts;
#ifdef WUFFS_VIEWER_SUBTITLES
  bool hint = have_pts || (!audition && play->pending_step && target == PROVISIONAL_BASE);
  if (hint) remember_subtitle_seek_locked(play, target, have_pts ? seek_pts : play->anchor_ns);
#endif
#endif
  LeaveCriticalSection(&play->mutex);

#ifdef VIEWER_SWITCH_VIDEO
  if (change) {
    video_seek_resume_index(old_table);
    video_seek_release(old_table);
    video_index_release(old_index);
  }
#endif
  play->ended = false;
  play->end_wait = 0;
  play->stepped = true;
  play->last_update = 0;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  // A new request can have the same timestamp and a different Cue plan.
  if (play->seek_audio_prepared && play->audio) audio_output_stop(play->audio);
  play->seek_audio_prepared = false;
  play->audio_seek = true;
#ifdef WUFFS_VIEWER_SUBTITLES
  if (hint) offer_subtitle_hint(play);
#endif
  MOONSHOT_STAGE(4, play->seek_serial, target, prepare, play->pending_step, 0);
  MS_TRACE(SEEK_AUDIO, play->seek_serial, prepare, seek_pts, play->pending_step);
  if (prepare) prepare_seek_audio(play, seek_pts);
  MOONSHOT_STAGE(5, play->seek_serial, target, 0, 0, 0);
#endif
  if (!play->pending_step) play->seek_feedback_until = 0;
  title_update(play);
  request_status_paint(play);
  finish_frame_selection(play);
  MS_TRACE(SEEK_DISPATCHED, play->seek_serial, target, play->pending_step, play->resume_wait);
  MOONSHOT_STAGE(6, play->seek_serial, target, 0, 0, 0);
}

static void go_to_frame(struct playback* play, uint64_t target, bool resume, bool audition) {
  select_frame(play, target, resume, audition, NULL);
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
      while (play->cached) video_dispose(take_cached(play, 0));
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
  MS_TRACE(TRANSPORT_PAUSE, play->seek_serial, paused, play->paused, play->pending_step);
  if (play->paused == paused || !play->path[0]) return;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (!paused && play->stepped && !play->pending_step && play->visible.pixels)
    prepare_seek_audio(play, play->visible.timestamp_ns);
#endif
  double now = now_seconds(play);
  // Settle work since the last tick under the old transport state.
  advance_loss_clock(play, now);
  EnterCriticalSection(&play->mutex);
  collect_skips_locked(play);
  LeaveCriticalSection(&play->mutex);
  play->paused = paused;
  play->seek_resume_at = 0;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  play->resume_anchor_until = 0;
#endif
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
    play->seek_picture_wait_since = 0;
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
      if (!resume_history_locked(play)) reset_decoder_locked(play, play->visible.index + 1, false);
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
      // A shared endpoint can report its paused position for a period
      // after Start. Use the same 20 ms horizon as audio_output_clock.
      if (play->heard_audio && play->visible.pixels && !play->first_picture_pending &&
          !play->route_handoff && !play->audio_seek)
        play->resume_anchor_until = now + .020;
      audio_output_pause(play->audio, waiting_for_picture);
    }
#endif
  }
  play->last_update = 0;
  advance_loss_clock(play, now);
  play->end_wait = 0;
  title_update(play);
}

// A forward hold changes clocks, but the next decoded pictures may
// already be waiting. Require a live, gap-free run on both transitions.
// In particular, never carry a late-picture decision across this change.
static bool retain_forward_queue_locked(struct playback* play) {
  unsigned gap;
  if (play->reposition || play->replay || play->new_anchor || play->finished ||
      play->last_skipped_index > play->visible.index ||
      !forward_queue_gap_locked(play, &gap) || gap) return false;
  reset_recovery_locked(play);
  return true;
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
  play->reposition = !retain_forward_queue_locked(play);
  if (play->reposition) {
    InterlockedExchange(&play->canceled_decoder_generation, play->decoder_generation);
    video_seek_resume_index(play->seek_table);
    WakeAllConditionVariable(&play->changed);
  } else {
    play->visible.presentation_ns = play->visible.timestamp_ns;
  }
  LeaveCriticalSection(&play->mutex);
  play->paused = true;
  play->pause_time = now_seconds(play);
  advance_loss_clock(play, play->pause_time);
  play->stepped = true;
  play->clock_started = false;
  play->last_update = 0;
  title_update(play);
  InvalidateRect(play->window, NULL, FALSE);
}

static void begin_held_playback(struct playback* play) {
  if (!play->paused || !play->visible.pixels || play->pending_step) return;
  EnterCriticalSection(&play->mutex);
  int64_t first, end;
  play->deferred.kind = SEEK_IDLE;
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
  if (reverse || !retain_forward_queue_locked(play))
    reset_decoder_locked(play, held_from, reverse);
  play->reposition = false;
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
  play->last_update = 0;
  title_update(play);
}

static void advance_held_playback(struct playback* play, double now, bool can_present,
                                  uint32_t queued) {
  bool clock_was_set = play->held_clock_set;
  if (!play->held_started) {
    EnterCriticalSection(&play->mutex);
    // A large BGRA picture can fill the queue by itself. A larger
    // successor can also block the producer before it shrinks the ring.
    bool ready = play->ready >= 2 || play->finished || (play->ready && play->producer_waiting);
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
    if (present_log)
      present_note('Y', play->step_direction, clock.state, clock.elapsed_ns,
                   clock.timestamp_ns, clock.stream_rate, clock.start_qpc_100ns);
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
  struct paced_batch batch = {0};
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
    if (due) note_selection(play, &batch);  // Initial hold repeats the selected picture.
    play->frame_ms = (double)pts_interval(first, end) / 1e6;
    presented = true;
  }
  finish_selections_locked(play, batch);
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

// Correcting a provisional picture or switching display clocks keeps
// the same user selection, even if it needs a different decoder pass.
static void reselect_frame(struct playback* play, uint64_t target, bool audition) {
  bool chapter = play->chapter_selected;
  go_to_frame(play, target, wants_forward_playback(play), audition);
  play->chapter_selected = chapter;
}

// Before the index exists: show the picture at time and play on from it, as
// an indexed seek to that time would (video_seek_time).
static void seek_time_provisional(struct playback* play, int64_t time, bool resume) {
  MS_TRACE(SEEK_PROVISIONAL, play->seek_serial + 1, time, resume, 0);
  EnterCriticalSection(&play->mutex);
  play->anchor_ns = time;
  LeaveCriticalSection(&play->mutex);
  // Pictures numbered from an earlier anchor must not stand in for these.
  play->new_anchor = true;
  while (play->cached) video_dispose(take_cached(play, 0));
  play->reposition = true;
  go_to_frame(play, PROVISIONAL_BASE, resume, false);
}

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
static void seek_audio_pts(struct playback* play, int64_t pts, int64_t audio_first, int64_t audio_end);
#endif

static void seek_position(struct playback* play, const struct vp9_seek_position* position,
                          bool resume) {
  MS_TRACE(SEEK_POSITION, play->seek_serial + 1, position->by_frame,
           position->by_frame ? position->frame : (uint64_t)position->time_ns, resume);
  play->deferred.kind = SEEK_IDLE;
  uint64_t index = 0;
  EnterCriticalSection(&play->mutex);
  bool ready = play->index && play->video_timing.count;
  bool by_time = !ready && !play->no_video && play->seek_table && !position->by_frame;
  MS_TRACE(SEEK_ROUTE, ready, by_time, play->scan_done, play->no_video);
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
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  bool audio = play->no_video && play->have_audio_extent;
  int64_t first_audio = play->audio_first_ns, end_audio = play->audio_last_ns;
  if (!play->video_timing.count && !play->audio_extent_done) scan_done = false;
#endif
  LeaveCriticalSection(&play->mutex);
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (audio && (!position->by_frame || !position->frame || position->frame == UINT64_MAX)) {
    // Home and End arrive as the same two frame sentinels as video.
    int64_t target = position->by_frame ? (position->frame ? end_audio : first_audio)
        : first_audio > INT64_MAX - position->time_ns ? INT64_MAX : first_audio + position->time_ns;
    seek_audio_pts(play, target, first_audio, end_audio);
    if (resume) pause_playback(play, false);
    return;
  }
#endif
  if (ready) {
    go_to_frame(play, index, resume, false);
  } else if (by_time) {
    seek_time_provisional(play, seek_first > INT64_MAX - position->time_ns ?
                          INT64_MAX : seek_first + position->time_ns, resume);
  } else {
    notice(play, scan_done ? L"Indexed seeking is unavailable for this file" : L"Indexing video…");
    if (!scan_done)
      play->deferred = (struct deferred_seek){.kind = SEEK_POSITION, .position = *position};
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
#ifdef WUFFS_VIEWER_WAVE
  wave_scan_gate(play->wave_worker, false);
#endif
  MS_TRACE(SEEK_AUDIO_ONLY, play->seek_serial + 1, pts, audio_first, audio_end);
  play->deferred.kind = SEEK_IDLE;
  // Seeking to the exclusive end (or one nanosecond before it) can
  // otherwise leave no PCM after rounding the target up to a sample.
  const int64_t sample = (1000000000 + SOURCE_AUDIO_RATE - 1) / SOURCE_AUDIO_RATE;
  int64_t last = pts_interval(audio_first, audio_end) > (uint64_t)sample ?
                 audio_end - sample : audio_first;
  pts = min(last, max(audio_first, pts));
  EnterCriticalSection(&play->mutex);
  present_note('K', ++play->seek_serial, play->decoder_generation, -1, pts, !play->paused, 0);
  LeaveCriticalSection(&play->mutex);
  if (play->ended) pause_playback(play, true);
  play->ended = false;
  play->end_wait = 0;
  play->clock_started = false;
  play->wait_for_rate = false;
  // Retire the old clock even if the device just went away. Otherwise
  // the next route change could overwrite the request with its stale PTS.
  if (play->audio) {
    report_audio(play);
    audio_output_release(play->audio);
    play->audio = NULL;
  }
  // Creating a paused session does not publish a clock. Keep this origin
  // until the new session actually reports a position, across mute/unmute.
  play->audio_resume_pts = pts;
  play->audio_note = NULL;
  replace_audio_at(play, pts, true);
  if (play->audio) {
    audio_output_video_done(play->audio);
    play->audio_done = true;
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
  play->deferred.kind = SEEK_IDLE;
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
  if (!play->video_timing.count && !play->audio_extent_done) scan_done = false;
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
  if (!scan_done)
    play->deferred = (struct deferred_seek){.kind = SEEK_TENTH, .value = tenth};
  notice(play, scan_done ? L"Indexed seeking is unavailable for this file" : L"Indexing video…");
}

static void seek_keyframe(struct playback* play, bool next) {
  if (!play->path[0]) return;
  play->deferred.kind = SEEK_IDLE;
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
  int64_t from = play->pending_step && current >= PROVISIONAL_BASE ? play->anchor_ns :
                 play->visible.pixels ? play->visible.timestamp_ns : play->seek_first_pts;
  bool by_cue = !ready && play->seek_table && !play->no_video &&
                video_seek_adjacent_cue(play->seek_table, from, next, &cue);
  if (by_cue && !next && wants_forward_playback(play) && from > INT64_MIN) {
    int64_t key, previous;
    bool on_key = video_seek_adjacent_cue(play->seek_table, from - 1, true, &key) && key == from;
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
    if (!scan_done)
      play->deferred = (struct deferred_seek){.kind = SEEK_KEY, .value = next};
    notice(play, scan_done ? L"Indexed seeking is unavailable for this file" : L"Indexing video…");
  }
}

// An arrow can arrive before the first timestamp is known. Capture the
// visible position on input, not the position several seconds later when
// indexing finishes. Additional arrows accumulate from that same origin.
static bool defer_relative_seek(struct playback* play, bool next) {
  if (!play->path[0]) return true;
  EnterCriticalSection(&play->mutex);
  bool wait = !play->seek_table && !play->index &&
              (!play->scan_done || !play->audio_extent_done);
  LeaveCriticalSection(&play->mutex);
  if (!wait) return false;
  if (play->deferred.kind != SEEK_RELATIVE) {
    play->deferred = (struct deferred_seek){.kind = SEEK_RELATIVE, .from_start = !play->visible.pixels};
    if (play->visible.pixels) play->deferred.position.time_ns = play->visible.timestamp_ns;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    else if (play->audio_osd_have_position) {
      play->deferred.position.time_ns = play->audio_osd_pts;
      play->deferred.from_start = false;
    }
#endif
  }
  const int64_t step = INT64_C(5000000000);
  int64_t* pts = &play->deferred.position.time_ns;
  *pts = next ? min(*pts, INT64_MAX - step) + step : max(*pts, INT64_MIN + step) - step;
  if (play->deferred.from_start && *pts < 0) *pts = 0;
  return true;
}

static void dispatch_rail_seek(struct playback* play);

static void dispatch_deferred_seek(struct playback* play) {
  struct deferred_seek q = play->deferred;
  // A different command can supersede an early click without starting a
  // decode (for example a digit pressed while the duration is unknown).
  if (q.kind != SEEK_RAIL && play->control_state == queued_scrub_status)
    title_update(play);
  if (q.kind == SEEK_IDLE) return;
  if (q.kind == SEEK_RAIL) {
    dispatch_rail_seek(play);
    return;
  }
  EnterCriticalSection(&play->mutex);
  bool indexed = play->index && play->video_timing.count;
  bool interim = !indexed && play->seek_table && !play->no_video;
  int64_t first = indexed ? play->video_timing.first_pts_ns : play->seek_first_pts;
  bool can_use_cues = interim && (q.kind == SEEK_RELATIVE ||
      (q.kind == SEEK_POSITION && !q.position.by_frame) ||
      (q.kind == SEEK_TENTH && (!q.value || play->seek_end_pts > first)));
  bool done = play->scan_done;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  bool audio = play->no_video && play->have_audio_extent;
  int64_t audio_first = play->audio_first_ns, audio_end = play->audio_last_ns;
  if (!play->video_timing.count && !play->audio_extent_done) done = false;
#endif
  LeaveCriticalSection(&play->mutex);
  if (!indexed && !can_use_cues && !done) return;
  play->deferred.kind = SEEK_IDLE;
  if (q.kind == SEEK_TENTH) seek_tenth(play, q.value);
  else if (q.kind == SEEK_KEY) seek_keyframe(play, q.value != 0);
  else {
    if (q.kind == SEEK_RELATIVE) {
      int64_t t = q.position.time_ns;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
      if (audio && audio_end > audio_first) {
        if (q.from_start) t = min(audio_first, INT64_MAX - t) + t;
        seek_audio_pts(play, min(audio_end - 1, max(audio_first, t)), audio_first, audio_end);
        return;
      }
#endif
      if (!q.from_start) q.position.time_ns = (int64_t)min(pts_interval(first, t), (uint64_t)INT64_MAX);
    }
    seek_position(play, &q.position, wants_forward_playback(play));
  }
}

static void go_to_position(struct playback* play) {
  if (!play->path[0]) return;
  release_step_key(play, false);
  bool resume = wants_forward_playback(play);
  play->resume_after_step = false;
  if (resume) pause_playback(play, true);
  struct vp9_seek_position position;
  uint64_t shown = play->pending_step ? play->step_index : play->visible.index;
  int64_t elapsed = -1;
  EnterCriticalSection(&play->mutex);
  if (!absolute_frame(play, &shown)) shown = UINT64_MAX;  // Unknown until indexed.
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play->no_video || play->audio_only) {
    uint64_t span = play->have_audio_extent ? pts_interval(play->audio_first_ns, play->audio_last_ns) : 0;
    uint64_t now = play->audio_osd_have_position ? pts_interval(play->audio_first_ns, play->audio_osd_pts) : 0;
    if (span) now = play->ended ? span : now % span;
    elapsed = (int64_t)min(now, (uint64_t)INT64_MAX);
  }
#endif
  LeaveCriticalSection(&play->mutex);
  if (vp9_choose_seek_position(play->window, shown, elapsed, &position)) {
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
    reselect_frame(play, play->visible.index, false);
  }
  notice(play, !play->match_refresh ? L"Source speed" :
      rate == MATCHED_AUDIO_RATE ? L"Refresh matching enabled · 1001/1000 speed" :
                                  L"Refresh matching enabled · source speed on this display");
}

static void replay_media(struct playback* play) {
  play->deferred.kind = SEEK_IDLE;
  EnterCriticalSection(&play->mutex);
  reset_opening_decoder_locked(play);
  LeaveCriticalSection(&play->mutex);
  video_dispose(play->visible);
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
  play->seek_picture_pending = false;
  play->seek_feedback_until = 0;
  play->end_wait = 0;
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
  if (player_setting_save(play->remember_settings, player_loop_key, play->looping))
    notice(play, play->looping ? L"Loop on" : L"Loop off");
  else
    notice(play, L"Could not save loop setting");
}

// Display the opening AV2 picture while the decoder builds its first
// reference pyramid. Keep the usual four pictures (including that first
// one) before starting playback. A user command takes precedence.
static bool opening_av2_locked(const struct playback* play, const struct bitmap* frame) {
  return play->first_picture_pending && !play->paused && !play->resume_wait &&
         !play->pending_step && play->seek_serial == play->opening_seek_serial &&
         !frame->cycle && !frame->index &&
         video_av2_bursts(&frame->av1, play->ahead, play->decode_reverse);
}

static void finish_first_picture(struct playback* play, double now) {
  if (!play->first_picture_pending || !play->visible.pixels) return;
  if (play->visible.av1.codec == VP9_PLAY_CODEC_AV2) {
    EnterCriticalSection(&play->mutex);
    bool filling = opening_av2_locked(play, &play->visible) &&
        play->ready + 1 < play->prime_count && !play->producer_waiting &&
        !play->finished && !play->completed_cycles;
    LeaveCriticalSection(&play->mutex);
    if (filling) return;
  }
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
  present_note('r', play->seek_serial, play->visible.index, play->submitted_present,
               play->resume_wait, play->seek_picture_pending, play->visible.timestamp_ns);
  if (!play->clock_started) {
    play->clock_started = true;
    play->start_pts = play->visible.timestamp_ns;
    play->start_time = now;
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  // A seek's prepared session belongs to its selected picture. Completing
  // display preroll may not release it before the ordinary seek handoff.
  if (play->audio && !play->paused && play->audio_origin && !play->audio_seek) {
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
// A route transition or late chapter publication may finish opening audio
// while an explicit jump is still selecting video. Never let a start from
// the old picture supersede the destination or clear its paused handoff.
static bool seek_owns_audio(const struct playback* play) {
  return play->audio_seek && !play->audio_only && !play->held_playback &&
         (play->pending_step || play->stepped || play->resume_wait ||
          play->seek_picture_pending);
}

static bool update_routed_audio(struct playback* play, double now) {
  if (play->uncapped) return false;
  enum audio_route_state route = audio_route_state(play->route);
  if (route == AUDIO_ROUTE_OPEN) audio_route_follow(play->route, play->audio, play->preview);
  // A mute can begin and end between ticks, covering the seek itself.
  // Retry a skipped start, but do not spin on an actual session error.
  bool retry = route == AUDIO_ROUTE_OPEN && play->audio_only && !play->audio &&
               play->audio_resume_pts != INT64_MIN && !play->audio_note &&
               !play->initial_audio_pending && !play->wait_for_rate && !play->ended;
  if (route == play->routed_audio && !retry) return false;
  play->routed_audio = route;
  if (play->diagnose)
    fprintf(stderr, "Moonshot: audio route %s.\n", route == AUDIO_ROUTE_OPEN ? "available" :
            route == AUDIO_ROUTE_MUTED ? "muted" : "unavailable");

  if (route != AUDIO_ROUTE_OPEN) {
    if (play->audio) {
      struct audio_clock clock = audio_output_clock(play->audio);
      // Endpoint invalidation can reset the reported clock before the
      // route probe catches up. Preserve the last clock shown on screen
      // in that case, without displacing an unheard explicit seek.
      bool last_seen = !play->visible.pixels && play->audio_only &&
                       play->audio_resume_pts == INT64_MIN && play->audio_osd_have_position;
      if (!play->held_playback && (clock.have_timestamp || last_seen)) {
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
          int64_t pts = clock.have_timestamp ? clock.timestamp_ns : play->audio_osd_pts;
          if (known && span && span <= INT64_MAX)
            play->audio_resume_pts = first + (int64_t)(pts_interval(first, pts) % span);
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

  if (play->wait_for_rate || play->ended || play->audio || seek_owns_audio(play)) return true;
  if (play->held_playback) {
    // Re-prime from the picture currently held on screen, preserving direction.
    play->paused = true;
    begin_held_playback(play);
  } else if (!play->visible.pixels || play->first_picture_pending) {
    bool audio_only = play->audio_only;
    replace_audio_at(play, play->audio_resume_pts, play->audio_resume_pts != INT64_MIN);
    if (audio_only) {
      play->audio_only = true;
      if (play->audio) {
        audio_output_video_done(play->audio);
        play->audio_origin = play->audio_done = true;
      }
    }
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

#ifdef VIEWER_SWITCH_VIDEO
// V cycles independent container tracks. B selects a coded view of the
// current track. On a single-track presentation V also cycles its views.
static void cycle_video(struct playback* play, bool coded, bool previous) {
  if (!play->path[0]) return;
  release_step_key(play, false);
  bool resume = wants_forward_playback(play);
  EnterCriticalSection(&play->mutex);
  const struct video_choices* tracks = &play->choices.video;
  bool ordered = video_index_program(play->index) != NULL;
  bool waiting = play->chapter_pending || !play->choices_known;
  if (tracks->count < 2 && play->views.count > 1) coded = true;
  unsigned count = coded ? play->views.count : tracks->count;
  if (ordered || waiting || count < 2) {
    bool scanning = waiting || (!play->scan_done && !ordered && count < 2);
    LeaveCriticalSection(&play->mutex);
    notice(play, ordered ? L"Video is fixed by the ordered edition" :
                 scanning ? L"Video: reading tracks and views…" :
                 coded ? L"No alternate video views" : L"No alternate video tracks");
    return;
  }
  unsigned selected = coded ? play->views.selected - 1 : tracks->selected;
  unsigned next = previous ? (selected ? selected - 1 : count - 1) : (selected + 1) % count;
  struct video_switch change = {.request = play->video_request, .selected = tracks->selected,
                                .pts = play->visible.pixels ? play->visible.timestamp_ns : 0};
  if (play->pending_step) {
    int64_t pts, end;
    if (play->step_index >= PROVISIONAL_BASE) change.pts = play->anchor_ns;
    else if (play->index && video_index_frame_interval(play->index, play->step_index, &pts, &end))
      change.pts = pts;
  }
  wchar_t name[160] = {0};
  if (coded) {
    change.request.view = next + 1;
  } else {
    change.selected = next;
    change.request = (struct video_request){.track = tracks->tracks[next].id};
    viewer_track_text(name, tracks->tracks[next].name, 128);
  }
  LeaveCriticalSection(&play->mutex);

  pause_playback(play, true);
  if (play->controls_seek || play->controls_volume) {
    control_end_drag(play);
    if (GetCapture() == play->window) ReleaseCapture();
  }
  thumbnail_reset(play);
  while (play->cached) video_dispose(take_cached(play, 0));
  video_dispose(play->visible);
  video_dispose(play->bgra);
  play->visible = play->bgra = (struct bitmap){0};
  play->picture_unpainted = play->moving_selection = false;
  play->clock_started = false;
  play->first_picture_pending = false;
  play->first_picture_submitted_at = 0;
  play->resume_wait = false;
  play->initial_audio_pending = false;
  play->audio_only = false;
#ifdef WUFFS_VIEWER_SUBTITLES
  if (play->sub_renderer) sub_renderer_reset(play->sub_renderer);
#endif
  select_frame(play, PROVISIONAL_BASE, resume, false, &change);
  swprintf(play->video_notice, sizeof play->video_notice / sizeof *play->video_notice,
           L"%ls: %u/%u%ls%ls", coded ? L"View" : L"Video", next + 1, count,
           name[0] ? L" · " : L"", name);
  notice(play, play->video_notice);
  if (play->diagnose)
    fprintf(stderr, "Moonshot: selected video track %llu view %u (%u/%u).\n",
            (unsigned long long)change.request.track, change.request.view, next + 1, count);
}
#endif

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
#ifdef WUFFS_VIEWER_MP4_AUDIO
    audio_output_prepare_scan(&play->extent_history, play->uncapped ? NULL : play->path, choice.id);
#endif
    play->audio_extent_done = play->have_audio_extent = false;
    InterlockedIncrement(&play->track_generation);
    // The superseded extent scan may be yielding to the old audio replay.
    video_seek_resume_index(play->seek_table);
    WakeAllConditionVariable(&play->changed);
  }
  LeaveCriticalSection(&play->mutex);

  if (count > 1) {
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
    wave_reset(play);
#endif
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
    play->silent_clock = play->heard_audio = false;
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
        if (play->audio && audio_only) {
          audio_output_video_done(play->audio);
          play->audio_origin = play->audio_done = true;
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
    fprintf(stderr, "Moonshot: selected audio track %llu (%u/%u).\n",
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
                               const struct vp9_video_timing* video) {
  uint64_t span_ns = pts_interval(timing->first_pts_ns, timing->end_pts_ns);
  int64_t offset;
  if (play->route_handoff_wanted) {
    play->route_handoff_wanted = false;
    // The picture on screen still belongs to the old request. Preparing
    // a route there would consume the pending seek's audio restart.
    if (play->pending_step && play->audio_seek) return;
    if (play->audio || play->routed_audio != AUDIO_ROUTE_OPEN || play->wait_for_rate || play->ended ||
        !play->visible.pixels)
      return;
    if (play->resume_wait || !cycle_offset(play, play->visible.cycle, span_ns, &offset)) {
      reprime_from_visible(play);
      return;
    }
    if (play->paused || !play->clock_started) {
      // Start at the paused picture, except when the clock stopped in
      // audio beyond the last picture or before the next pass's first.
      int64_t pts = play->visible.timestamp_ns;
      uint64_t cycle = play->visible.cycle;
      if (play->clock_started && !play->stepped && !play->pending_step &&
          (video->end_pts_ns < timing->end_pts_ns || timing->first_pts_ns < video->first_pts_ns)) {
        double held = (double)play->start_pts + (play->pause_time - play->start_time) *
            1e9 * play->stream_rate / SOURCE_AUDIO_RATE;
        if (held >= (double)INT64_MIN && held < -(double)INT64_MIN &&
            (int64_t)held >= INT64_MIN + offset) {
          int64_t local = (int64_t)held - offset;
          if (local >= video->end_pts_ns && local < timing->end_pts_ns) {
            pts = local;
          } else if (local >= timing->end_pts_ns && play->looping) {
            uint64_t pass;
            int64_t start;
            if (vp9_loop_locate(timing->first_pts_ns, (int64_t)held, play->audio_loop_frames,
                                span_ns, &pass, &start) && (int64_t)held - start < video->first_pts_ns) {
              pts = (int64_t)held - start;
              offset = start;
              cycle = pass;
            }
          }
        }
      }
      handoff_audio_at(play, pts, now, span_ns);
      play->audio_offset_ns = offset;
      play->audio_offset_cycles = cycle;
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
      // No time to schedule a future pass. The final picture can be
      // held throughout a long audio tail. Do not replay that tail from
      // the picture's PTS, or restart an already completed pass.
      play->route_handoff = false;
      int64_t current = play->visible.timestamp_ns;
      if (media >= (double)INT64_MIN && (int64_t)media >= INT64_MIN + offset)
        current = max(current, (int64_t)media - offset);
      if (current >= timing->end_pts_ns) return;
      handoff_audio_at(play, current, now, span_ns);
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
    if (pts >= timing->end_pts_ns) return;  // Fractional sample at the boundary.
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

static void route_handoff_media(struct playback* play, double now, struct vp9_video_timing video,
                                bool have_audio, int64_t first_audio_pts, int64_t last_audio_pts) {
  if (!play->route_handoff_wanted && !play->route_handoff) return;
  // Keep the pass origin and end consistent with its period. In particular,
  // audio can begin before the first picture or outlive the last one.
  struct vp9_video_timing timing = video;
  if (have_audio && timing.end_pts_ns > timing.first_pts_ns) {
    timing.first_pts_ns = min(timing.first_pts_ns, first_audio_pts);
    timing.end_pts_ns = max(timing.end_pts_ns, last_audio_pts);
  }
  route_handoff_step(play, now, &timing, &video);
}

static bool wall_audio_extent(const struct playback* play) {
  // An endpoint prepared for a future handoff does not yet drive the
  // clock. The wall clock must still hold the last picture until EOF.
  return !play->uncapped && (play->route_handoff ||
      (!play->audio && play->routed_audio != AUDIO_ROUTE_OPEN));
}
#endif

#include "avsync.inc"
#include "video-catchup.inc"

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
// During display preroll a composed flip is released for the next
// submission one refresh before the reserved display time. If Windows
// switches to independent flip, the latency handle can remain blocked
// through that slot instead. With sparse statistics there is no report
// to retire the extra lead before the first moving picture. Require an
// observed wait and the matching release, not just a late playback tick.
static void preroll_latency(struct playback* play, double now, bool ready, bool waiting) {
  if (play->display_queue_delay != 1 || play->fresh_queue || !play->audio_origin ||
      play->heard_audio || !play->visible.pixels || play->visible.index || play->visible.cycle ||
      play->first_picture_pending || play->paused || play->held_playback || play->route_handoff ||
      play->sizing || play->replacement_pending || !play->dxgi_refresh_used ||
      play->submitted_present - play->last_dxgi_slot.prior_present != 1 ||
      play->feedback_chain != play->submitted_chain || !vp9_renderer_is_d3d12(play->renderer) ||
      play->submitted_chain != vp9_renderer_swap_chain_generation(play->renderer)) return;
  unsigned i = play->submitted_present % RECENT_PRESENTS;
  if (!play->submitted_present ||
      play->display_submissions[i].present_id != play->submitted_present ||
      play->display_submissions[i].swap_chain != play->submitted_chain ||
      play->display_submissions[i].next_refresh + 1 != play->last_dxgi_slot.refresh) return;
  struct refresh_deadline next = next_native_refresh(play, now);
  if (!next.valid || (int32_t)(next.refresh - play->display_sync_refresh) <= 2) return;
  if (!ready) {
    if (waiting && next.refresh == play->last_dxgi_slot.refresh &&
        (next.time - now) * play->display_rate.numerator < 0.5 * play->display_rate.denominator)
      play->display_submissions[i].waited = true;
  } else if (play->display_submissions[i].waited) {
    play->display_submissions[i].waited = false;
    if (next.refresh - play->last_dxgi_slot.refresh == 1) {
      play->display_queue_delay = 0;
      play->matching_delay_samples = 0;
    }
  }
}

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

// Do not let display lookahead replace the selected target before it has
// had a paint. A posted playback tick can beat WM_PAINT, and a busy swap
// chain can defer even a synchronous paint. Hidden playback has no such
// obligation. Keep the primed audio paused until the same boundary.
static bool seek_display_expired(const struct playback* play, double now) {
  return play->seek_picture_wait_since > 0 &&
      vp9_preroll_complete(false, false, now - play->seek_picture_wait_since);
}

// The target paint alone does not mean playing: a late audio restart
// can hold it indefinitely. A paused or final picture needs no successor.
// The next cycle may itself need the very extent this survey produces.
static bool seek_survey_ready_locked(const struct playback* play, bool waiting_for_audio) {
  if (play->pending_step || play->visible.index < PROVISIONAL_BASE) return false;
  bool last = (play->finished || play->completed_cycles > play->visible.cycle) &&
              (!play->ready || (!play->replay && play->queue[play->first].cycle > play->visible.cycle));
  if (last || play->ended) return true;
  return !play->resume_wait && (play->paused ||
         (play->visible.index > PROVISIONAL_BASE && !waiting_for_audio));
}

static bool resume_after_selection_locked(struct playback* play, double now,
                                          bool needs_display, bool can_present, bool* redraw) {
  if (play->resume_wait)
    MS_TRACE(RESUME_GATE, play->seek_serial, play->seek_picture_pending, play->ready, can_present);
  if (!needs_display) play->seek_picture_pending = false;
  // A persistently busy or occluded display must not hold audio forever.
  // One deadline covers both the target submission and any startup copies.
  bool startup = play->first_picture_pending && play->visible.pixels;
  if (play->resume_wait && (play->seek_picture_pending || startup) &&
      !play->seek_picture_wait_since)
    play->seek_picture_wait_since = now;
  if (play->seek_picture_pending && play->resume_wait && seek_display_expired(play, now)) {
    MS_TRACE(RESUME_TIMEOUT, play->seek_serial, play->visible.index, play->ready, can_present);
    play->seek_picture_pending = false;
    if (play->diagnose) fputs("Moonshot: seek display wait expired.\n", stderr);
  }
  if (play->seek_picture_pending) {
    if (can_present) *redraw = true;
    return false;
  }
  if (startup || !play->resume_wait || play->paused || play->pending_step ||
      (!play->ready && !play->finished))
    return false;
  // The target has already been painted. Give large AV1 bursts the same
  // chance to get ahead as at startup before either clock begins moving.
  if (!play->uncapped && !play->finished && !play->completed_cycles && !play->producer_waiting &&
      video_av1_bursts(&play->visible.av1, play->ahead, play->decode_reverse)) {
    if (!play->seek_picture_wait_since) play->seek_picture_wait_since = now;
    double elapsed = now - play->seek_picture_wait_since;
    int64_t pts = play->visible.timestamp_ns, next = play->queue[play->first].timestamp_ns;
    if (play->slots > VIDEO_MAX_QUEUE_SLOTS && play->seek_restart_seconds > 0 &&
        play->playing_seek == play->seek_serial) {
      if (video_av1_seek_priming(pts, next, play->ready, play->slots, elapsed,
                                 play->seek_restart_seconds)) return false;
    } else if (video_av1_priming(pts, next, play->ready, play->slots, elapsed)) return false;
  }
  play->playing_seek = 0;
  play->resume_wait = false;
  play->stepped = false;
  play->clock_started = play->visible.pixels != NULL;
  play->start_pts = play->visible.timestamp_ns;
  play->start_time = now;
  present_note('V', play->seek_serial, play->decoder_generation, play->visible.index,
               play->visible.timestamp_ns, play->ready, play->slots);
  MS_TRACE(RESUME_CLOCK, play->seek_serial, play->decoder_generation, play->visible.index,
           play->visible.timestamp_ns);
  return play->clock_started;
}

static void advance(struct playback* play) {
  double now = now_seconds(play);
  bool redraw = false;
  bool retry_picture = play->uncapped && play->paint_waiting;
  bool needs_display = !play->display_power_off && (play->show_on_first_media ||
                       (IsWindowVisible(play->window) && !IsIconic(play->window)));
  play->display_active = needs_display;
  advance_loss_clock(play, now);
  if (!play->display_power_off) poll_display_feedback(play);
  bool can_present = !needs_display || vp9_renderer_ready(play->renderer);
  bool renderer_ready = can_present;
  uint32_t display_queue = 0;
  if (needs_display && can_present) {
    double wait_until;
    display_queue = queued_presents(play, now, &wait_until);
    if (wait_until) can_present = false;
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (needs_display && !display_queue && (can_present || !renderer_ready))
    preroll_latency(play, now, can_present,
                    !renderer_ready && vp9_renderer_wait_reason(play->renderer) == 2);
#endif
  // Bind the new chain at the next normal picture, not with a duplicate
  // of the current GDI frame that would occupy the next refresh.
  if (needs_display && play->visible.pixels && vp9_renderer_retry_due(play->renderer) &&
      (vp9_renderer_is_d3d12(play->renderer) || play->paused || play->ended)) redraw = true;
  // A full video queue must not hold up pointer motion or a finished preview.
  // Reserve a video flip for UI-only work only on the fallback paths.
  bool composed = needs_display && update_control_layer(play, now, redraw_composed_controls);
  // The GDI loading canvas remains interactive while the first device
  // is built. Keep this permission independent of video and clock gates.
  bool loading_canvas = !renderer_ready && !play->show_on_first_media &&
                        !vp9_renderer_is_d3d12(play->renderer);
  bool controls_due = !composed && (can_present || loading_canvas) && needs_display &&
                      control_paint_due(play, now);
  if (play->paint_waiting && can_present && needs_display) {
    play->paint_waiting = false;
    redraw = true;
  }
  if (play->notice && now >= play->notice_until) {
    play->notice = NULL;
    redraw = true;
  }
  if (!play->path[0]) {
    if (redraw || controls_due) InvalidateRect(play->window, NULL, FALSE);
    return;
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  redraw |= update_routed_audio(play, now);
#endif
  EnterCriticalSection(&play->mutex);
  collect_skips_locked(play);
  bool reseek = play->reseek_index;
#if defined(WUFFS_VIEWER_SUBTITLES) && defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO)
  bool retry_subtitles = take_subtitle_retry_locked(play);
#endif
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO)
  bool prime_plan = play->audio_plan.pending && !reseek && play->paused &&
      play->pending_step && play->resume_after_step && !play->ready &&
      play->step_index == PROVISIONAL_BASE && !play->held_playback &&
      play->audio_plan.generation == play->decoder_generation &&
      play->audio_plan.generation != play->canceled_decoder_generation &&
      play->audio_plan.serial == play->seek_serial;
  int64_t plan_pts = play->audio_plan.pts;
  play->audio_plan.pending = false;
#endif
  if (play->recheck_rate_after_scan && play->scan_done) {
    play->recheck_rate_after_scan = false;
    play->display_recheck = true;
  }
  uint64_t reseek_frame = 0;
  bool audition = false;
  if (reseek) {
    MS_TRACE(RESEEK_INDEX, play->seek_serial, play->decoder_generation, play->pending_step, play->visible.index);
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
#if defined(WUFFS_VIEWER_SUBTITLES) && defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO)
  if (retry_subtitles) offer_subtitle_hint(play);
#endif
  // A deferred command (e.g. G #frame) issued after a provisional seek
  // wins when the index also asks to correct the old anchor on this tick.
  unsigned prior_request = play->seek_serial;
  dispatch_deferred_seek(play);
  if (reseek && play->seek_serial == prior_request) {
    MS_TRACE(RESEEK_REPLACE, prior_request, reseek_frame, audition, 0);
    reselect_frame(play, reseek_frame, audition);
    fprintf(stderr, "Moonshot: requested indexed replacement.\n");
    fflush(stderr);
  }
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO)
  if (prime_plan && play->seek_serial == prior_request && play->paused &&
      play->pending_step && play->resume_after_step) {
    MOONSHOT_STAGE(58, prior_request, play->decoder_generation, plan_pts, 0, 0);
    prepare_seek_audio(play, plan_pts);
  }
#endif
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
        reselect_frame(play, play->visible.index, false);
      }
    }
  }
  if (play->step_repeating && !play->held_playback)
    begin_held_playback(play);
  // Let ordinary paints carry the readout. A stopped producer or a long
  // still needs one repaint when an event expires from the rolling window.
  if (play->info && needs_display && can_present && play->visible.pixels &&
      now - play->controls_painted_at >= 0.1 && loss_text_changed(play)) redraw = true;
  if (play->held_playback) {
    advance_loss_clock(play, now);
    advance_held_playback(play, now, can_present, display_queue);
    if (redraw || controls_due) InvalidateRect(play->window, NULL, FALSE);
    return;
  }

  bool resume = false;
  bool selected = false;
  EnterCriticalSection(&play->mutex);
  bool primed = play->uncapped || play->paused ||
      play->ready >= play->prime_count || play->producer_waiting || play->finished || play->completed_cycles;
  MS_TRACE(TICK_QUEUE, play->decoder_generation, play->ready, play->slots, play->prime_count);
  MS_TRACE(TICK_ADVANCE, play->seek_serial, play->pending_step, can_present, play->finished);
  if (!play->visible.pixels && !play->pending_step && play->ready &&
      (primed || opening_av2_locked(play, &play->queue[play->first]))) {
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
    play->seek_picture_pending = true;
    MS_TRACE(SEEK_SELECT, play->seek_serial, play->decoder_generation, play->visible.index,
             play->visible.timestamp_ns);
    present_note('F', play->seek_serial, play->decoder_generation, play->visible.index,
                 play->visible.timestamp_ns, 0, 0);
    redraw = true;
  }
  if (play->pending_step && (play->completed_cycles || (play->finished && !play->ready))) {
    play->chapter_selected = false;
    play->pending_step = false;
    play->audition_step = false;
    redraw = true;
  }
  if (!play->pending_step) play->seek_feedback_until = 0;
  resume = resume_after_selection_locked(play, now, needs_display, can_present, &redraw);
  if (resume || selected) advance_loss_clock(play, now);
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
  bool align_seek = resume && needs_display && seek_inside_lookahead_locked(play);
  bool chapter_ready = !play->chapter_pending && !play->chapter_error;
  bool audio_extent_done = play->audio_extent_done;
  bool have_audio_extent = play->have_audio_extent;
  int64_t first_audio_pts = play->audio_first_ns, last_audio_pts = play->audio_last_ns;
  bool audio_drained = false;
#endif
  LeaveCriticalSection(&play->mutex);
  if (chapter_warning) {
    notice(play, L"Ordered chapters unavailable. Playing the original file.");
    if (play->diagnose) fprintf(stderr, "Moonshot: ordered edition skipped: %s\n", chapter_warning);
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
    if (warning && play->diagnose) fprintf(stderr, "Moonshot: %s\n", warning);
    redraw = true;
  }
  if (play->show_on_first_media && (play->visible.pixels ? renderer_ready : decoder_finished)) {
    fit_to_video(play);
    title_update(play);
    // ShowWindow and UpdateWindow may synchronously enter the window
    // procedure. Commit both text mirrors only after the reveal.
    play->revealing_media = true;
    play->show_on_first_media = false;
    show_viewer(play->window);
    play->revealing_media = false;
    publish_control_text(play, play->status_label, play->transport_status);
    publish_control_text(play, play->track_label, play->control_status);
    now = now_seconds(play);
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
  if (play->initial_audio_pending && chapter_ready && !seek_owns_audio(play) && !resume)
    replace_audio(play, play->audio_seek && play->visible.pixels);
#endif
  finish_frame_selection(play);
  // A submitted target can still be held for display startup. Release
  // that hold before committing the seek clock, including on timeout.
  bool startup_resume = play->first_picture_pending && play->resume_wait &&
                        !play->seek_picture_pending && play->visible.pixels;
  if (!needs_display || (startup_resume && seek_display_expired(play, now))) {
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
  if (startup_resume && !waiting_for_picture) {
    // Recheck the live successor queue on this very tick. Display and
    // endpoint initialization above must stay outside the decoder lock.
    EnterCriticalSection(&play->mutex);
    resume = resume_after_selection_locked(play, now, needs_display, can_present, &redraw);
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
    align_seek = resume && needs_display && seek_inside_lookahead_locked(play);
#endif
    LeaveCriticalSection(&play->mutex);
  }

  bool waiting_for_audio = false;
  bool audio_clock = false;
  double scheduled_origin = 0;
  bool held_resume = false;
  int64_t audio_pts = 0;
  int64_t sample_ns = 0;
  uint64_t sample_qpc = 0;
  uint64_t audio_frames_per_cycle = 0;
  uint64_t stop_cycle = play->stop_cycle;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  route_handoff_media(play, now, timing, have_audio_extent, first_audio_pts, last_audio_pts);
  if (resume && play->audio_seek) {
    if (seek_audio_matches(play, play->visible.timestamp_ns)) {
      play->seek_audio_prepared = false;
      play->audio_seek = false;
      arm_seek_grid(play, now, align_seek);
      audio_output_pause(play->audio, false);
    } else {
      replace_audio(play, true);
    }
  }
  if (resume && !startup_resume && needs_display && play->audio) begin_seek_feedback(play, now);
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
    sample_qpc = clock.sample_qpc_100ns;
    sample_ns = clock.sample_media_ns;
    uint64_t frames = audio_output_loop_frames(play->audio);
    if (frames) play->audio_loop_frames = frames;
    audio_frames_per_cycle = play->audio_loop_frames;
    if (stop_cycle) {
      uint64_t audio_stop = audio_output_stop_cycle(play->audio);
      if (audio_stop) audio_stop += play->audio_offset_cycles;
      if (audio_stop > stop_cycle) stop_cycle = audio_stop;
    }
    play->silent_clock = clock.state == AUDIO_SILENT;
    waiting_for_audio = clock.state == AUDIO_WAITING;
    audio_clock = clock.state == AUDIO_CLOCK;
    if (play->resume_anchor_until) {
      if (!audio_clock || clock.sample_qpc_100ns || now >= play->resume_anchor_until ||
          play->route_handoff)
        play->resume_anchor_until = 0;
      else
        held_resume = true;
    }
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
      play->audio_resume_pts = INT64_MIN;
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
      fprintf(stderr, "Moonshot: %s\n", clock.message);
      redraw = true;
    }
  }
#else
  (void)decoder_finished;
#endif

  uint64_t video_ns_per_cycle = pts_interval(timing.first_pts_ns, timing.end_pts_ns);
  bool silent_audio_tail = false;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (wall_audio_extent(play)) {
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
  struct paced_batch batch = {0};
  EnterCriticalSection(&play->mutex);
  if (play->seek_table && seek_survey_ready_locked(play, waiting_for_audio))
    video_seek_motion(play->seek_table);
  if (play->visible.pixels && can_present && !play->paused && !play->resume_wait && !play->ended &&
      !waiting_for_picture && !waiting_for_audio && !retry_picture &&
      !(play->uncapped && selected)) {
    while (play->ready) {
      // Start promptly, but do not spend a second display slot on the
      // same held position. A moving sample admits normal lookahead.
      if (held_resume && (play->last_update || presented)) break;
      struct bitmap* next = play->replay ? &play->history[0] : &play->queue[play->first];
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
      // A nonblocking Present can still return busy after a ready tick.
      // Count its unsubmitted picture only if normal playback overtakes it.
      // A later successful retry, seek, step or hidden tick is not a drop.
      bool replaced = presented ||
          (needs_display && play->picture_unpainted && play->moving_selection);
      if (replaced && !presented)
        MS_TRACE(VIDEO_UNSUBMITTED, play->seek_serial, play->visible.index,
                 play->visible.cycle, next->index);
      if (play->avsync.file || !play->avsync.checked)
        avsync_note_present(play, now, presentation, audio_clock ? (double)audio_pts + lead_ns :
            (double)play->start_pts + (deadline.time - play->start_time) * 1e9 * play->stream_rate / SOURCE_AUDIO_RATE,
            replaced, next->index, audio_clock, (double)lead_ns);
      if (replaced && !play->uncapped) ++play->catchup.dropped;
      if (play->replay) {
        --play->replay;
        show_cached(play, 0);
      } else {
        show_queued(play);
      }
      play->moving_selection = needs_display;
      if (!play->uncapped) note_selection(play, &batch);
      presented = true;
      if (play->uncapped) break;
    }
    finish_selections_locked(play, batch);
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  // Clearing a hover card can push the first moving picture a refresh
  // late for the rest of a 60 Hz pass. If the scheduled audio origin
  // puts that picture on the next refresh, let it carry the clear.
  // Never defer live input or unrelated paints. Bound even a stalled
  // restart to one extra 60 Hz interval beyond the 30 Hz fallback.
  if (controls_due && !redraw && !presented && scheduled_origin && deadline.valid &&
      !play->controls_hover && !play->controls_seek && !play->controls_volume &&
      play->seek_serial && !play->last_update && play->visible.index && !play->visible.cycle &&
      !play->paused && !play->ended && !play->resume_wait && !play->sizing && !play->uncapped &&
      play->ready && play->display_queue_delay && now - play->controls_painted_at < 1.0 / 20 &&
      vp9_renderer_is_composed(play->renderer)) {
    const struct bitmap* next = play->replay ? &play->history[0] : &play->queue[play->first];
    double until = (deadline.time - scheduled_origin) * 1e9 * play->stream_rate / SOURCE_AUDIO_RATE;
    if (!next->cycle && pts_interval(audio_pts, next->timestamp_ns) <= until + 3 * half)
      controls_due = false;
  }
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
  // The decoder can publish no_video and finished together after the
  // audio decision above. Let the next tick consider the new track state
  // before declaring EOF, or a pending route can miss audio-only startup.
  bool finished = exhausted && !queued && no_video == play->no_video;
  LeaveCriticalSection(&play->mutex);
  redraw |= controls_due;
  int64_t catchup_clock;
  bool moving = !no_video && !play->paused && !play->resume_wait && !play->pending_step && !play->uncapped &&
                !play->ended && play->visible.pixels && !waiting_for_picture && !held_resume;
  if (moving && audio_clock && lead_ns >= 0 && catchup_delta(video_pts, -lead_ns, &catchup_clock)) {
    catch_up_video(play, now, catchup_clock);
  } else if (moving && !audio_clock && !waiting_for_audio &&
             wall_catchup_due(play, deadline.time, &catchup_clock)) {
    catch_up_clock(play, now, catchup_clock, true, audio_frames_per_cycle, video_ns_per_cycle);
  } else if (play->skip_clock_valid || play->catchup.wall_active) {
    EnterCriticalSection(&play->mutex);
    play->skip_clock_valid = false;
    play->catchup.wall_active = false;
    LeaveCriticalSection(&play->mutex);
  }
  avsync_tick(play, now, audio_clock ? 1 : waiting_for_audio ? 0 : -1, audio_pts, audio_clock,
              sample_qpc, sample_ns);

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
      advance_loss_clock(play, now);
      redraw = true;
    }
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (!presented && can_present && (waiting_for_audio || scheduled_origin > 0) &&
      bridge_audio_preroll(play, now, deadline)) redraw = true;
  bool audio_osd_changed = update_audio_osd(play,
      !play->visible.pixels && (play->audio_only || (no_video && have_audio_extent)),
      have_audio_extent, first_audio_pts, last_audio_pts, audio_clock, audio_drained);
  if (audio_osd_changed && needs_display && (play->info || !play->fullscreen ||
      play->controls_hover || play->controls_seek || play->controls_volume)) redraw = true;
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
  MS_TRACE(PAINT_FINISH, play->seek_serial, frame->index, frame->timestamp_ns, present_id);
  if (play->catchup.jumping && frame->pixels && frame->index < PROVISIONAL_BASE &&
      (frame->cycle > play->catchup.jump_cycle ||
       (frame->cycle == play->catchup.jump_cycle && frame->index >= play->catchup.jump_target))) {
    // Neither a decoder callback nor an elapsed timeout is proof of motion.
    // Require a successful submission before allowing another automatic jump.
    play->catchup.jumping = false;
    MS_TRACE(CATCHUP_LAND, play->decoder_generation, frame->index, frame->cycle, frame->timestamp_ns);
  }
  ++play->timing.paints;
  if (play->diagnose && frame->pixels && (!play->timing.distinct_paints ||
      frame->index != play->timing.last_painted_index ||
      frame->timestamp_ns != play->timing.last_painted_pts ||
      frame->cycle != play->timing.last_painted_cycle)) {
    ++play->timing.distinct_paints;
    play->timing.last_painted_index = frame->index;
    play->timing.last_painted_cycle = frame->cycle;
    play->timing.last_painted_pts = frame->timestamp_ns;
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

#include "player-thumbnail.inc"
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
#include "wave-scan.inc"
#endif
#include "player-controls.inc"
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
#include "wave-owner.inc"
#endif

// WM_PAINT can arrive between release of a flip slot and the next tick,
// even before WM_SIZE. Leave that slot for the next picture. Use the same
// 30 Hz fallback as pointer motion during slow or stalled playback.
static bool repeated_picture(const struct playback* play) {
  if (!play->visible.pixels || play->picture_unpainted || play->uncapped ||
      play->first_picture_pending || play->seek_picture_pending || play->replacement_pending ||
      play->ended || (play->paused && !play->held_playback)) return false;
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  // Deliberate preroll submissions keep the measured pipeline primed.
  // A silent track never supplies its first timestamp. Repainting the old
  // picture on WM_SIZE would take the next moving picture's flip slot.
  if (!play->held_playback && play->audio_origin && !play->heard_audio && !play->silent_clock)
    return false;
#endif
  return vp9_renderer_is_d3d12(play->renderer);
}

// Let the tick select any due picture before repeating an old one.
// Sizing paints already advance the clock. Never delay a new fit.
static bool tick_repaint(const struct playback* play) {
  return play->ticker && !play->sizing && !play->painting_tick && play->moving_selection &&
         !play->held_playback && !play->pending_step && !play->resume_wait && !play->destroying &&
         !play->changing_mode && !play->resize_settling &&
         play->painted_resize == play->timing.resize_messages;
}

static bool defer_repaint(const struct playback* play, double now) {
  return repeated_picture(play) &&
         (now - play->controls_painted_at < 1.0 / 30 || tick_repaint(play));
}

static void paint(struct playback* play) {
  uint64_t resize = play->timing.resize_messages;
  double start = now_seconds(play);
  bool tracing = play->trace.frames != NULL;
  PAINTSTRUCT ps;
  HDC window = BeginPaint(play->window, &ps);
  bool waiting = play->display_power_off || IsIconic(play->window) ||
      defer_repaint(play, start);
  // A file can be dropped on a visible empty window. Keep drawing its
  // controls, including at the new fitted size, while the device starts.
  // Never count that GDI paint as the selected picture or release audio.
  bool preparing = false;
  if (!waiting && !vp9_renderer_ready(play->renderer)) {
    if (vp9_renderer_is_d3d12(play->renderer)) waiting = true;
    else preparing = play->visible.pixels != NULL;
  }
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
    if (!vp9_renderer_is_d3d12(play->renderer) && !vp9_renderer_ready(play->renderer)) {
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
  RECT picture = area;
  if (view_height) picture.bottom = view_height;
  if (play->visible.pixels && view_height && area.right)
    picture = aspect_fit(area.right, view_height, play->visible.render_width, play->visible.render_height);
  RECT reserved = {0, view_height, area.right, client_height};
  if (!view_height || play->fullscreen) SetRectEmpty(&reserved);
  vp9_renderer_layout_controls(play->renderer, picture, reserved);
  HDC canvas = vp9_renderer_begin(play->renderer, window, area.right, area.bottom);
  if (!canvas) canvas = window;
  // A normal renderer draw clears its own matte around the replaced
  // pixels. Paint the whole client only for an empty or direct GDI draw.
  if (canvas == window || preparing || !play->visible.pixels || !view_height)
    FillRect(canvas, &area, (HBRUSH)GetStockObject(BLACK_BRUSH));
  area.bottom = view_height;

  bool subtitles_drawn = false;
  static const struct bitmap empty_frame = {0};
  const struct bitmap* frame = preparing ? &empty_frame : &play->visible;
  if (frame->pixels && area.right > 0 && area.bottom > 0) {
    RECT box = picture;
    const struct bitmap* image = frame;
#ifdef VIEWER_HAS_AV1
    struct bitmap view = {0};
    bool hdr10 = frame->av1.i420 && hdr_frame_can_output_pq(&frame->av1) && canvas != window &&
        vp9_renderer_hdr10(play->renderer, play->window, &frame->av1, box);
    InterlockedExchange(&play->view_hdr10, hdr10);
    if (frame->av1.i420) {
      int tw = box.right - box.left, th = box.bottom - box.top;
      if (vp9_native_view(&view, &play->bgra, frame, tw, th, hdr10)) {
        image = &view;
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
    else FillRect(canvas, &area, (HBRUSH)GetStockObject(BLACK_BRUSH));
#ifdef VIEWER_HAS_AV1
    if (image && !play->uncapped) thumbnail_first(play, image, hdr10);
#else
    if (image && !play->uncapped) thumbnail_first(play, image, false);
#endif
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
    play->status_font = control_font(dpi);
    if (play->strip) play->strip->valid = false;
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
    wchar_t info[320], number[32] = L"…", losses[128];
    uint64_t shown = frame->index;
    EnterCriticalSection(&play->mutex);
    bool numbered = absolute_frame(play, &shown);
    LeaveCriticalSection(&play->mutex);
    if (numbered) swprintf(number, sizeof(number) / sizeof(*number), L"%llu", (unsigned long long)(shown + 1));
    format_losses(play, losses, sizeof losses / sizeof *losses);
    swprintf(info, sizeof(info) / sizeof(*info),
        L"%ls  •  Frame %ls / %ls  •  PTS %.3f s\n"
        L"%u × %u coded  •  %u × %u render\n%ls",
        codec_label(frame), number, count, (double)frame->timestamp_ns / 1e9,
        frame->width, frame->height, frame->render_width, frame->render_height, losses);
    if (missing) {
      swprintf(info, sizeof info / sizeof *info, L"HEVC  |  Missing frame %ls / %ls  |  PTS %.3f s\n%ls",
               number, count, (double)frame->timestamp_ns / 1e9, losses);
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
      text = L"Video data is missing from this file. Press D for details.";
    } else if (preparing) {
      text = L"Preparing display…";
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
  refresh_track_status(play);
  int message_bottom = area.bottom;
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
  if (controls && (play->notice || play->audio_note)) {
    int top = play->fullscreen ? max(0, area.bottom - control_height(play)) : area.bottom;
    int waveform_height = control_wave_extent(play, top, (int)dpi);
    if (waveform_height) message_bottom = max(3 * margin, top - waveform_height);
  }
#endif
  if (play->notice) {
    RECT box = {margin, message_bottom - margin * 3, area.right - margin, message_bottom - margin};
    DrawTextW(canvas, play->notice, -1, &box, DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
  }
#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  if (play->audio_note) {
    TextOutA(canvas, margin, message_bottom - margin * 2, play->audio_note, lstrlenA(play->audio_note));
  }
#endif
  if (controls) {
    RECT client = area;
    client.bottom = client_height;
    draw_controls(play, canvas, client);
  } else {
    thumbnail_cancel(play);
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
    present_note('P', frame->index, first_refresh.refresh, queued, play->seek_serial,
                 play->decoder_generation, frame->timestamp_ns);
    MS_TRACE(PRESENT_ENTER, play->seek_serial, frame->index, frame->timestamp_ns, queued);
    result = vp9_renderer_present(play->renderer, play->window, window, ps.rcPaint,
                                  frame->pixels != NULL, &present_id);
    MS_TRACE(PRESENT_EXIT, play->seek_serial, frame->index, present_id, result);
    present_note('Q', present_id, result, first_refresh.refresh, queued, play->display_queue_delay,
                 play->fresh_queue);
    if (result == VP9_RENDER_D3D12 && present_id) {
      play->submitted_present = present_id;
      play->submitted_chain = vp9_renderer_swap_chain_generation(play->renderer);
      play->submit_id[present_id % RECENT_PRESENTS] = present_id;
      int64_t submit = vp9_renderer_present_qpc(play->renderer);
      play->submit_qpc[present_id % RECENT_PRESENTS] = submit;
      if (present_log && submit)
        present_note('L', play->seek_serial, play->media_generation, -1, -1, submit, 3);
    }
    if (result == VP9_RENDER_D3D12 && present_id && first_refresh.valid &&
        (play->submitted_chain == 1 || vp9_renderer_prerolled(play->renderer))) {
      unsigned slot = present_id % RECENT_PRESENTS;
      play->display_submissions[slot].present_id = present_id;
      play->display_submissions[slot].swap_chain = play->submitted_chain;
      play->display_submissions[slot].next_refresh = first_refresh.refresh - queued;
      play->display_submissions[slot].waited = false;
    }
  }
  double blitted = tracing ? now_seconds(play) : start;
  EndPaint(play->window, &ps);
  if (preparing) {
    MS_TRACE(START_WARMUP_PAINT, play->media_generation, area.right, client_height, controls);
    play->controls_dirty = false;
    play->controls_painted_at = now_seconds(play);
    play->paint_waiting = true;
    return;
  }
  play->paint_waiting = result == VP9_RENDER_BUSY;
  if (frame->pixels) note_submission(play, result, present_id);
  if (result == VP9_RENDER_D3D12) {
    ++play->dxgi_presents;
    play->resize_settling = false;
  }
  if (result == VP9_RENDER_GDI) {
    // Keep the last monitor feedback and the slot we just used, but the
    // queue of the old chain no longer holds any of our future pictures.
    play->display_queue_delay = 0;
    play->fresh_queue = 0;
  }
  if (!play->paint_waiting) {
    double end = now_seconds(play);
    if (frame->pixels && play->seek_picture_pending) {
      // The target has a presentation slot. Recheck the audio and successor
      // gates without waiting for the periodic tick or entering advance here.
      play->seek_picture_pending = false;
      if (play->resume_wait && !play->paused) request_playback_tick(play);
    }
    play->controls_dirty = false;
    play->controls_painted_at = end;
    play->painted_resize = resize;
    play->picture_unpainted = false;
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

static const char* video_gap_status(const struct playback* play) {
  const struct bitmap* frame = &play->visible;
  if (frame->pixels && frame->av1.i420 && frame->av1.missing) {
    switch (frame->av1.missing_reason) {
      case VP9_PLAY_GAP_ZERO:
        return "The file contains only zero bytes for this video sample.";
      case VP9_PLAY_GAP_EDGE:
        return "The file contains an incomplete video sample before a gap.";
      default:
        return "Missing HEVC reference data. Video can resume at an intact keyframe.";
    }
  }
  return play->missing_video ? "Missing HEVC data was detected elsewhere in this file." : NULL;
}

static void diagnostics(struct playback* play, bool show) {
  wchar_t error[512], audio[512], device[240], monitor[120] = L"Display refresh unavailable";
  wchar_t track[160] = L"Not indexed yet";
  EnterCriticalSection(&play->mutex);
  const char* problem = play->error ? play->error : play->video_warning;
  if (!problem) problem = video_gap_status(play);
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
#if defined(WUFFS_VIEWER_CLASSIC)
      L"Video and audio files\0"
      L"*.webm;*.mkv;*.mka;*.mp4;*.m4a;*.mov;*.3gp;*.3g2;*.ivf;*.avi;*.mpg;*.mpeg;*.vob;"
      L"*.ts;*.m2ts;*.mts;*.asf;*.wmv;*.wma;*.flv;*.bik;*.rm;*.rmvb;*.wav;*.wave;*.au;*.snd;*.ac3;*.eac3;*.ec3;"
      L"*.flac;*.ape;*.amr;*.awb;*.mp2;*.mp3;*.ogg;*.oga;*.aac;*.loas;*.latm\0"
#elif defined(WUFFS_VIEWER_MP4_AUDIO) && defined(WUFFS_VIEWER_FLAC_AUDIO)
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

static void layout_client(struct playback* play, HWND window, int width, int height) {
  int strip = play->fullscreen ? 0 : control_height(play);
  if (strip) SetPropW(window, L"Moonshot.ControlsHeight", (HANDLE)(INT_PTR)strip);
  else RemovePropW(window, L"Moonshot.ControlsHeight");
  publish_client_size(play, width, height - strip);
  // Move the previous picture and strip together even with a flip
  // in flight. The HWND still owns the matte and any GDI fallback.
  if (play->visible.pixels && width && height > strip) {
    RECT client = {0, 0, width, height};
    RECT box = aspect_fit(client.right, client.bottom - strip,
                          play->visible.render_width, play->visible.render_height);
    RECT reserved = {0, client.bottom - strip, client.right, client.bottom};
    if (!strip) SetRectEmpty(&reserved);
    // Commit controls at the new client size together with the picture.
    // Stretching the previous strip moves text anchored to the far edge.
    HWND restore = NULL;
    if (strip && vp9_renderer_is_composed(play->renderer) &&
        (!play->changing_mode || !vp9_renderer_controls_composed(play->renderer))) {
      HDC dc = GetDC(window);
      if (dc) {
        HDC canvas = vp9_renderer_begin(play->renderer, dc, width, height);
        if (canvas) {
          FillRect(canvas, &reserved, (HBRUSH)GetStockObject(BLACK_BRUSH));
          refresh_track_status(play);
          draw_controls(play, canvas, client);
          restore = window;
        }
        ReleaseDC(window, dc);
      }
    }
    if (vp9_renderer_restore_controls(play->renderer, restore, box, reserved)) {
      HDC dc = GetDC(window);
      if (dc) {
        // A style change can expose the old inset for one composition.
        if (!play->changing_mode) ExcludeClipRect(dc, box.left, box.top, box.right, box.bottom);
        FillRect(dc, &client, (HBRUSH)GetStockObject(BLACK_BRUSH));
        if (strip && !vp9_renderer_controls_composed(play->renderer)) {
          IntersectClipRect(dc, 0, client.bottom - strip, client.right, client.bottom);
          draw_controls(play, dc, client);
        }
        GdiFlush();
        ReleaseDC(window, dc);
      }
    }
  }
}

// GDI can briefly expose the old title bar and frame as white pixels when
// the window moves to the monitor bounds. Apply the borderless style first,
// then paint only the newly added client pixels. Leave the picture untouched.
static void clear_new_client(HWND window, RECT old, POINT origin, bool maximized) {
  UINT flags = SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_NOMOVE;
  LONG x = 0, y = 0;
  if (maximized) {
    // Maximized borders can extend beyond the monitor. GDI clips those
    // pixels, so expose the upper and left edges on the target monitor.
    RECT before;
    MONITORINFO info = {.cbSize = sizeof info};
    HMONITOR display = MonitorFromWindow(window, MONITOR_DEFAULTTONULL);
    if (!display || !GetWindowRect(window, &before) || !GetMonitorInfoW(display, &info)) return;
    x = max(before.left, info.rcMonitor.left);
    y = max(before.top, info.rcMonitor.top);
    LONG dx = x - before.left, dy = y - before.top;
    if (!OffsetRect(&before, dx, dy) || MonitorFromRect(&before, MONITOR_DEFAULTTONULL) != display)
      return;
    origin.x += dx;
    origin.y += dy;
    flags &= ~SWP_NOMOVE;
    MS_TRACE(START_CLIENT_OFFSET, dx, dy, x, y);
  }
  if (!SetWindowPos(window, NULL, x, y, 0, 0, flags)) return;
  RECT area;
  if (!GetClientRect(window, &area) || !ScreenToClient(window, &origin) ||
      !OffsetRect(&old, origin.x, origin.y) || old.left < 0 || old.top < 0 ||
      old.right > area.right || old.bottom > area.bottom || EqualRect(&old, &area)) return;
  HDC dc = GetDC(window);
  if (!dc) return;
  int saved = SaveDC(dc);
  if (saved) {
    if (ExcludeClipRect(dc, old.left, old.top, old.right, old.bottom) != ERROR) {
      FillRect(dc, &area, (HBRUSH)GetStockObject(BLACK_BRUSH));
      GdiFlush();
      MS_TRACE(START_CLIENT_RIM, area.right, area.bottom, old.left, old.top);
    }
    RestoreDC(dc, saved);
  }
  ReleaseDC(window, dc);
}

static bool change_window_mode(struct playback* play) {
  HWND window = play->window;
  if (!play->fullscreen) {
    if (IsIconic(window)) return false;
    WINDOWPLACEMENT placement = {.length = sizeof placement};
    if (!GetWindowPlacement(window, &placement)) return false;
    LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
    RECT old = {0};
    POINT origin = {0};
    bool clear_rim = !vp9_renderer_is_d3d12(play->renderer) && IsWindowVisible(window) &&
        GetClientRect(window, &old) && !IsRectEmpty(&old) && ClientToScreen(window, &origin);
    if (!set_window_style(window, style & ~(LONG_PTR)WS_OVERLAPPEDWINDOW)) return false;
    if (clear_rim) clear_new_client(window, old, origin, placement.showCmd == SW_SHOWMAXIMIZED);
    play->fullscreen = true;
    play->windowed_style = style;
    play->windowed_placement = placement;
    if (fit_fullscreen(window)) {
      reset_fullscreen_cursor(play);
      return true;
    }
  }
  if (!set_window_style(window, play->windowed_style)) return false;
  reset_fullscreen_cursor(play);
  play->fullscreen = false;
  SetWindowPlacement(window, &play->windowed_placement);
  SetWindowPos(window, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE |
      SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  return true;
}

static bool waiting_for_mode_flip(const struct playback* play, double now) {
  return play->dxgi_presents == play->mode_after_present && now < play->mode_deadline &&
         !play->paused && !play->ended && !play->resume_wait && !play->display_power_off &&
         vp9_renderer_is_composed(play->renderer);
}

// Restoring the frame and placement can consume most of a refresh.
// On active composed playback give the next flip first use of the UI
// thread. A stopped clock, busy renderer or low frame rate cannot hold
// the request beyond the first playback tick after one display interval.
static void service_fullscreen(struct playback* play) {
  if (!play->mode_pending || play->paint_depth || play->changing_mode) return;
  if (play->destroying || (play->window && !IsWindowVisible(play->window))) {
    play->mode_pending = false;
    return;
  }
  if (play->mode_deadline && waiting_for_mode_flip(play, now_seconds(play))) return;
  play->mode_pending = false;
  play->changing_mode = true;
  MS_TRACE(MODE_BEGIN, play->fullscreen, play->dxgi_presents, play->visible.index, 0);
  HWND window = play->window;
  cancel_video_click(play);
  if (play->controls_seek || play->controls_volume) {
    control_end_drag(play);
    if (GetCapture() == window) ReleaseCapture();
  }
  thumbnail_cancel(play);
  play->controls_hover = false;
  // Removing the frame can synchronously size a maximized client to its
  // old outer bounds before the fullscreen placement. Publish only the
  // final layout, even if the last placement sends no additional WM_SIZE.
  bool changed = change_window_mode(play);
  MS_TRACE(MODE_PLACED, play->fullscreen, play->dxgi_presents, play->visible.index, changed);
  if (play->destroying) return;
  RECT client;
  if (GetClientRect(window, &client))
    layout_client(play, window, client.right, client.bottom);
  play->changing_mode = false;
  if (changed) {
    window_mode_changed(play);
    if (!play->ticker && play->fullscreen)
      SetTimer(window, IDLE_TIMER, IDLE_INTERVAL_MS, NULL);
    advance(play);
  }
  InvalidateRect(window, NULL, FALSE);
  MS_TRACE(MODE_END, play->fullscreen, play->dxgi_presents, play->visible.index, changed);
  if (play->mode_pending && !play->ticker) request_playback_tick(play);
}

static void toggle_fullscreen(struct playback* play) {
  if (play->destroying) return;
  // Two toggles before the first change cancel. A toggle received inside
  // paint or placement belongs to the next dispatch, never a nested layout.
  play->mode_pending = !play->mode_pending;
  MS_TRACE(MODE_REQUEST, play->fullscreen, play->dxgi_presents, play->visible.index,
           play->mode_pending);
  if (!play->mode_pending) return;
  play->mode_deadline = 0;
  if (play->fullscreen && play->ticker && play->visible.pixels &&
      !play->first_picture_pending && !play->seek_picture_pending &&
      !play->uncapped && !play->sizing && play->display_rate.numerator &&
      play->display_rate.denominator && !IsIconic(play->window)) {
    play->mode_after_present = play->dxgi_presents;
    play->mode_deadline = now_seconds(play) +
        (double)play->display_rate.denominator / play->display_rate.numerator;
  }
  service_fullscreen(play);
  if (play->mode_pending) request_playback_tick(play);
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

// WM_MOUSEWHEEL is in screen coordinates. Windows may route it to a
// background window or to a focused window under a different pointer.
// Child controls already bubble unhandled messages through DefWindowProc.
static void volume_wheel(struct playback* play, HWND window, WPARAM w, LPARAM l) {
  POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
  RECT area;
  int previous = play->volume_wheel;
  play->volume_wheel = 0;
  if (!play->controls_audio || play->controls_seek || play->controls_volume ||
      play->caption_pressed || GET_KEYSTATE_WPARAM(w) || (GetKeyState(VK_MENU) & 0x8000) ||
      GetCapture() || GetForegroundWindow() != window) return;
  HWND focus = GetFocus();
  if (focus != window && !IsChild(window, focus)) return;
  HWND hit = WindowFromPoint(pt);
  if ((hit != window && !IsChild(window, hit)) || !ScreenToClient(window, &pt) ||
      !GetClientRect(window, &area) || !PtInRect(&area, pt)) return;
  int total = previous + GET_WHEEL_DELTA_WPARAM(w);
  int steps = total / WHEEL_DELTA;
  play->volume_wheel = total % WHEEL_DELTA;
  if (steps) control_adjust_volume(play, steps);
}

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM w, LPARAM l) {
  struct playback* play = (struct playback*)GetWindowLongPtrW(window, GWLP_USERDATA);
  if (message == WM_NCCREATE) {
    play = ((const CREATESTRUCTW*)l)->lpCreateParams;
    play->window = window;
    SetWindowLongPtrW(window, GWLP_USERDATA, (LONG_PTR)play);
  }
  if (!play) return DefWindowProcW(window, message, w, l);
  // Message ID only. Raw parameters may contain addresses, names or input text.
  MS_TRACE(WINDOW_MESSAGE, message, play->seek_serial, play->pending_step, play->resume_wait);
  if (message == WM_ACTIVATE && LOWORD(w) <= WA_CLICKACTIVE)
    MS_TRACE(WINDOW_ACTIVATE, LOWORD(w), HIWORD(w) != 0, play->fullscreen, play->dxgi_presents);
  switch (message) {
    case WM_CREATE:
    case WM_SETTINGCHANGE:
    case WM_THEMECHANGED:
    case WM_SYSCOLORCHANGE:
      play->font_dpi = 0;
      vp9_apply_caption_theme(window);
      if (message == WM_CREATE) MS_TRACE(START_THEME, 0, 0, 0, 0);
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
    case WM_NCLBUTTONDOWN:
      if (w == HTCAPTION) {
        // Windows leaves activation on a caption press to DefWindowProc
        // (WM_MOUSEACTIVATE answers MA_NOACTIVATE there). This branch replaces
        // DefWindowProc, so it activates the window itself; this thread
        // received the press, so Windows allows it.
        // A stationary caption press must not enter the move loop.
        // Capture the press and let actual pointer motion cross the
        // DPI-aware drag threshold before beginning a native drag.
        POINT down = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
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
          // Anchor the native drag at the original press, not the
          // later move which crossed the drag threshold.
          typedef BOOL (WINAPI* enter_move_loop)(HWND, POINT, int);
          enter_move_loop enter_move = (enter_move_loop)GetProcAddress(
              GetModuleHandleW(L"user32.dll"), "EnterMoveSizeLoop");
          if (enter_move && enter_move(window, play->caption_origin, 9 /* MSO_MOVE */)) return 0;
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
      play->volume_wheel = 0;
      if (!play->controls_seek) thumbnail_cancel(play);
      if (play->controls_hover) {
        play->controls_hover = false;
        repaint_controls(play);
      }
      play->video_click_pressed = false;
      return 0;
    case THUMBNAIL_READY:
      if (play->controls_hover || play->controls_seek) repaint_controls(play);
      return 0;
    case WM_LBUTTONDOWN:
      play->volume_wheel = 0;
      {
        RECT area;
        GetClientRect(window, &area);
        struct control_layout lyt = control_layout(play, area);
        POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        cancel_video_click(play);
        if ((!play->fullscreen || play->controls_hover) && PtInRect(&lyt.panel, pt)) {
          if (PtInRect(&lyt.seek, pt)) {
            if (play->path[0]) {
              SetCapture(window);
              play->controls_seek = GetCapture() == window;
            }
          } else if (PtInRect(&lyt.toggle, pt)) {
            control_toggle_play(play);
          } else if (PtInRect(&lyt.previous, pt)) {
            control_chapter_key(play, false);
          } else if (PtInRect(&lyt.next, pt)) {
            control_chapter_key(play, true);
          } else if (PtInRect(&lyt.back, pt) || PtInRect(&lyt.ahead, pt)) {
            seek_seconds(play, PtInRect(&lyt.ahead, pt));
          } else if (play->controls_audio && PtInRect(&lyt.mute, pt)) {
            control_toggle_mute(play);
          } else if (play->controls_audio && PtInRect(&lyt.volume, pt)) {
            SetCapture(window);
            play->drag_volume = play->volume;
            play->drag_muted = play->muted;
            play->controls_volume = GetCapture() == window;
            control_set_volume(play, lyt.volume, pt.x);
          }
          play->controls_x = pt.x;
          play->controls_y = pt.y;
          play->controls_hover = true;
          TRACKMOUSEEVENT track = {sizeof track, TME_LEAVE, window, 0};
          TrackMouseEvent(&track);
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
      // Windows replaces the second down with this message. Only a
      // completed video click can turn it into a fullscreen gesture.
      if (play->video_click_completed) {
        RECT area;
        GetClientRect(window, &area);
        struct control_layout lyt = control_layout(play, area);
        POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        if (PtInRect(&area, pt) && ((play->fullscreen && !play->controls_hover) ||
                                  !PtInRect(&lyt.panel, pt))) {
          // Stop a brief resume before changing displays. In the other
          // direction wait until the new surface is ready to restart audio.
          bool playing = play->video_click_was_playing;
          if (!playing && wants_forward_playback(play) && !play->ended) control_toggle_play(play);
          toggle_fullscreen(play);
          if (playing && !wants_forward_playback(play) && !play->ended) control_toggle_play(play);
          return 0;
        }
      }
      // An intervening command starts a new gesture. Two quick clicks
      // on a transport button also remain two ordinary button presses.
      return window_proc(window, WM_LBUTTONDOWN, w, l);
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN:
      play->volume_wheel = 0;
      cancel_video_click(play);
      if (play->fullscreen) reset_fullscreen_cursor(play);
      break;
    case WM_MOUSEWHEEL:
      volume_wheel(play, window, w, l);
      cancel_video_click(play);
      if (play->fullscreen) reset_fullscreen_cursor(play);
      return 0;
    case WM_LBUTTONUP:
      if (play->controls_seek || play->controls_volume) {
        RECT area;
        GetClientRect(window, &area);
        struct control_layout lyt = control_layout(play, area);
        // A release can arrive without a final move. Keep the hover card
        // and the committed operation at the same pointer position.
        POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        play->controls_x = pt.x;
        play->controls_y = pt.y;
        play->controls_hover = PtInRect(&lyt.panel, pt);
        int x = pt.x;
        if (play->controls_seek) {
          if (!IsRectEmpty(&lyt.seek) && play->path[0]) control_scrub(play, lyt.seek, x);
        } else {
          control_set_volume(play, lyt.volume, x);
        }
        control_end_drag(play);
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
          // Both directions act on release. The next ordinary down or
          // intervening command discards the saved double-click state.
          play->video_click_completed = true;
          play->video_click_was_playing = wants_forward_playback(play) && !play->held_playback;
          control_toggle_play(play);
        }
        return 0;
      }
      if (play->caption_pressed) release_caption(play);
      break;
    case WM_NCLBUTTONUP:
    case WM_CANCELMODE:
    case WM_CAPTURECHANGED:
      play->volume_wheel = 0;
      cancel_video_click(play);
      if (play->controls_seek || play->controls_volume) {
        control_end_drag(play);
        thumbnail_cancel(play);
        repaint_controls(play);
      }
      // Fall through to the caption-click cleanup.
    case WM_NCLBUTTONDBLCLK:
      if (play->caption_pressed) release_caption(play);
      break;
    case WM_ENTERSIZEMOVE:
      play->fit_idle = false;
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
      wave_scan_gate(play->wave_worker, false);
#endif
      thumbnail_interrupt(play);
      play->sizing = true;
      play->timing.previous_sizing_tick = 0;
      return 0;
    case WM_GETMINMAXINFO: {
      struct control_bounds b;
      if (l && control_window_bounds(play, window, NULL, window_dpi(window), &b)) {
        MINMAXINFO* limits = (MINMAXINFO*)l;
        limits->ptMinTrackSize.x = min(b.work.right - b.work.left,
            max(limits->ptMinTrackSize.x, b.minimum.cx));
        limits->ptMinTrackSize.y = min(b.work.bottom - b.work.top,
            max(limits->ptMinTrackSize.y, b.minimum.cy));
        return 0;
      }
      break;
    }
    case WM_MOVING: {
      if (play->sizing) {
        play->fit_next = false;
        vp9_renderer_set_moving(play->renderer, true);
      }
      if (l && !play->fullscreen && !play->changing_mode) {
        RECT* box = (RECT*)l;
        UINT dpi = window_dpi(window);
        RECT caption = *box;
        caption.bottom = min(box->bottom, box->top + MulDiv(32, dpi, 96));
        MONITORINFO info = {.cbSize = sizeof info};
        if (GetMonitorInfoW(MonitorFromRect(&caption, MONITOR_DEFAULTTONEAREST), &info)) {
          *box = control_move(info.rcWork, *box, dpi);
          return TRUE;
        }
      }
      break;
    }
    case WM_SIZING: {
      if (play->sizing) {
        // The user can finish resizing before the first picture arrives.
        play->fit_next = false;
        vp9_renderer_set_moving(play->renderer, false);
        vp9_renderer_set_resizing(play->renderer, window);
      }
      struct control_bounds b;
      RECT* box = (RECT*)l;
      if (box && control_window_bounds(play, window, box, window_dpi(window), &b)) {
        *box = control_resize(b, *box, (UINT)w);
        return TRUE;
      }
      break;
    }
    case WM_EXITSIZEMOVE:
      vp9_renderer_set_resizing(play->renderer, NULL);
      vp9_renderer_set_moving(play->renderer, false);
      finish_resize(play);
      // WM_SIZE already requested the final layout. A second invalidation
      // here can submit the same picture again and consume its successor's
      // display slot, even when only the window position changed.
      if (play->paused || play->ended || !play->visible.pixels)
        InvalidateRect(window, NULL, FALSE);
      return 0;
    case WM_DPICHANGED: {
      if (play->fullscreen) {
        fit_fullscreen(window);
        return 0;
      }
      RECT area = *(const RECT*)l;
      struct control_bounds b;
      if (!play->sizing && !IsZoomed(window) && !IsIconic(window) &&
          control_window_bounds(play, window, &area, LOWORD(w), &b))
        area = control_resize(b, area, 0);
      SetWindowPos(window, NULL, area.left, area.top, area.right - area.left,
                   area.bottom - area.top, SWP_NOZORDER | SWP_NOACTIVATE);
      return 0;
    }
    case WM_WINDOWPOSCHANGING:
      if (vp9_renderer_is_composed(play->renderer) && !(((WINDOWPOS*)l)->flags & SWP_NOSIZE))
        ((WINDOWPOS*)l)->flags |= SWP_NOCOPYBITS;
      break;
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
    case WM_TIMER:
      if (w != IDLE_TIMER) break;
      // Hover and clicks invalidate directly. Only the fullscreen cursor
      // and temporary notices have deadlines before the first file.
      if (!play->ticker && (play->fullscreen || play->notice)) request_playback_tick(play);
      else KillTimer(window, IDLE_TIMER);
      return 0;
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
      // A stalled producer still gets the 30 Hz fallback.
      bool retry = !play->paint_depth && play->paint_waiting && tick_repaint(play) &&
          repeated_picture(play) &&
          play->timing.previous_tick - play->controls_painted_at >= 1.0 / 30;
      double previous_update = play->last_update;
      advance(play);
      MS_TRACE(TICK_DONE, play->seek_serial, play->visible.index, play->paused, play->resume_wait);
      // A posted tick can outrank the WM_PAINT for the picture just
      // selected. Use the same synchronous paint as the native size
      // loop for advancing playback and for an exact seek destination.
      bool advanced = play->last_update && play->last_update != previous_update;
      // Posted messages can also starve a fallback control repaint. Never
      // force an extra invalidation or a video flip for a composed update.
      // Held stepping advances without changing last_update. A continuously
      // busy message queue must still show those selected pictures.
      if (play->sizing || play->uncapped || advanced || play->seek_picture_pending ||
          (retry && !play->paint_waiting) ||
          (play->picture_unpainted && !play->paint_waiting) ||
          (play->controls_dirty && (!play->paint_waiting || !vp9_renderer_is_d3d12(play->renderer)) &&
           !play->display_power_off &&
           !play->changing_mode && GetUpdateRect(window, NULL, FALSE))) {
        play->painting_tick = true;
        UpdateWindow(window);
        play->painting_tick = false;
      }
      service_fullscreen(play);
      if (yield_to_input) InterlockedExchange(&play->tick_queued, 0);
      if (!play->sizing && !play->uncapped) {
        thumbnail_maintain(play);
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
        wave_maintain(play);
#endif
        // Running video carries progress with its next picture. Paused
        // playback needs an explicit paint, only when the displayed label changes.
        if (play->thumbnail) {
          struct thumbnail_grid* grid = &play->thumbnail->grid;
          int progress = control_preview_progress(play, grid);
          if (grid->reported != progress) {
            grid->reported = progress;
            if ((play->paused || play->ended) && (!play->fullscreen || play->controls_hover))
              repaint_controls(play);
          }
        }
      }
      return 0;
    }
    case WM_SIZE: {
      MS_TRACE(WINDOW_SIZE, LOWORD(l), HIWORD(l), play->fullscreen, play->sizing);
      if (play->controls_hover && !play->controls_seek && !play->controls_volume) {
        play->controls_hover = false;
        thumbnail_cancel(play);
      }
      ++play->timing.resize_messages;
      if (play->changing_mode) return 0;
      layout_client(play, window, LOWORD(l), HIWORD(l));
      InvalidateRect(window, NULL, FALSE);
      return 0;
    }
    case WM_PAINT:
      if (play->changing_mode) {
        ValidateRect(window, NULL);  // Repaint the final client after placement.
        return 0;
      }
      // WM_SIZE can trigger its own paint inside the modal loop. A synchronous
      // tick paint already selected its picture for this flip.
      ++play->paint_depth;
      if (play->sizing && !play->uncapped && !play->painting_tick) advance(play);
      present_note('B', play->visible.index, 0, 0, 0, 0, 0);
      paint(play);
      --play->paint_depth;
      if (play->mode_pending && !play->ticker) request_playback_tick(play);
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
        if (play->caption_pressed) release_caption(play);
        if (!(l & (1L << 30))) toggle_fullscreen(play);
        return 0;
      }
      break;
    case WM_SYSCHAR:
      if (w == VK_RETURN) return 0;
      break;
    case WM_KEYDOWN:
      play->volume_wheel = 0;
      cancel_video_click(play);
      if ((w == VK_OEM_COMMA || w == VK_OEM_PERIOD || w == VK_DECIMAL) &&
          (GetKeyState(VK_CONTROL) & 0x8000)) {
        if (!(HIWORD(l) & KF_REPEAT)) seek_keyframe(play, w != VK_OEM_COMMA);
        return 0;
      }
      if (w == VK_UP || w == VK_DOWN) {
        control_change_volume(play, w == VK_UP);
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
          if (play->caption_pressed) {
            release_caption(play);
            return 0;
          }
          // Fall through.
        case 'Q':
          finish_trace_feedback(play);
          DestroyWindow(window);
          break;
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
            control_toggle_play(play);
            notice(play, wants_forward_playback(play) ? L"Playing" : L"Paused");
          }
          break;
        case 'M': control_toggle_mute(play); break;
        case VK_PRIOR:
        case VK_NEXT: control_chapter_key(play, w == VK_NEXT); break;
        case 'L': toggle_loop(play); break;
#ifdef VIEWER_SWITCH_VIDEO
        case 'V':
        case 'B': cycle_video(play, w == 'B', (GetKeyState(VK_SHIFT) & 0x8000) != 0); break;
#endif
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
      play->volume_wheel = 0;
      cancel_video_click(play);
      if (play->fullscreen) reset_fullscreen_cursor(play);
      release_step_key(play, false);
      break;
    case WM_CLOSE:
      MS_TRACE(WINDOW_CLOSE, play->seek_serial, play->pending_step, play->resume_wait, 0);
      finish_trace_feedback(play);
      break;
    case WM_DESTROY:
      play->destroying = true;
      play->mode_pending = false;
      KillTimer(window, IDLE_TIMER);
      control_end_drag(play);
      RemovePropW(window, L"Moonshot.ControlsHeight");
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
      video_seek_resume_index(play->seek_table);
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
  // Keep the handles of any waiting workers when allocation fails.
  // A later Open retries only the missing workers. The ticker starts last.
  if (!play->decoder) play->decoder = (HANDLE)_beginthreadex(NULL, 0, decode_thread, play, 0, NULL);
  if (!play->decoder) return false;
  if (!play->counter) play->counter = (HANDLE)_beginthreadex(NULL, 0, count_thread, play, 0, NULL);
  if (!play->counter) return false;
  play->ticker = (HANDLE)_beginthreadex(NULL, 0, tick_thread, play, 0, NULL);
  // The ticker wakes the window thread for every paint: at normal priority
  // other processes' threads held it off for up to 23 ms under load, and
  // the paint missed its refresh. It runs at the window thread's priority.
  if (play->ticker) SetThreadPriority(play->ticker, THREAD_PRIORITY_HIGHEST);
  MS_TRACE(START_WORKERS, play->ticker != NULL, 0, 0, 0);
  return play->ticker != NULL;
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
    fwprintf(stderr, L"Moonshot: %ls\n", message);
  } else {
    MessageBoxW(NULL, message, L"Moonshot", MB_OK | MB_ICONERROR);
  }
}

int vp9_show_window(const wchar_t* path, unsigned threads, bool diagnose,
                    const wchar_t* trace_path, bool match_refresh, bool force_gdi, bool uncapped,
                    unsigned ahead, enum vp9_chapter_mode ordered_chapters, bool no_settings) {
  struct playback play = {0};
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
#ifdef WUFFS_VP9_VIEWER
      if (present_log) moonshot_stage_sink = record_stage;
#endif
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
  if (ahead && (ahead < 2 || ahead > VIDEO_MAX_QUEUE_SLOTS)) {
    DeleteCriticalSection(&play.mutex);
    return 1;
  }
  play.ahead = ahead;
  play.uncapped = uncapped;
  play.counter_frequency = (double)frequency.QuadPart;
  play.remember_settings = player_settings_load(no_settings || uncapped, &play.muted,
                                                &play.looping, &play.volume);
  play.stream_rate = SOURCE_AUDIO_RATE;
  play.target_stream_rate = SOURCE_AUDIO_RATE;
  play.match_refresh = match_refresh;
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_MP4_AUDIO)
  // Refresh matching resamples 1001/1000 in Wuffs onto a 48 kHz endpoint.
  // The stage uses the Wuffs AAC resampler, built with MP4 audio.
  audio_output_set_speed_ops(&audio_speed_wuffs);
#endif
  play.diagnose = diagnose;
#ifdef VIEWER_HAS_AV1
  wchar_t retain[2];
  play.retain_motion = !(GetEnvironmentVariableW(L"MOONSHOT_RETAIN_MOTION", retain, 2) == 1 &&
                         retain[0] == L'0');
#endif
#ifdef WUFFS_VIEWER_AVC
  enable_nonref_skipping();
  avc_play_recover_zeros = true;
#endif
#ifdef WUFFS_VIEWER_MP4_AUDIO
  mp4_audio_recover_zeros = true;
#endif
  InitializeConditionVariable(&play.changed);
  play.stop = CreateEventW(NULL, TRUE, FALSE, NULL);
  MS_TRACE(START_RENDERER, path != NULL, force_gdi, uncapped, 0);
  play.renderer = vp9_renderer_create();
#ifdef WUFFS_VIEWER_SUBTITLES
  play.sub_choice = SUB_CHOICE_AUTO;
#endif
  if (play.renderer) {
    vp9_renderer_set_gdi(play.renderer, force_gdi);
    vp9_renderer_set_uncapped(play.renderer, uncapped);
    // Overlap device preparation with opening media. An empty launch has
    // no flip surface and should pay no GPU startup or polling cost.
    if (path) vp9_renderer_prepare(play.renderer);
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
    MS_TRACE(START_CREATE, width, height, 0, 0);
    window = CreateWindowExW(0, cls.lpszClassName, L"Moonshot", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, width > 0 && width < 1120 ? (width * 9) / 10 : 1040,
        height > 0 && height < 760 ? (height * 9) / 10 : 700, NULL, NULL, instance, &play);
  }
  MS_TRACE(START_CREATED, window != NULL, 0, 0, 0);
  if (window && (!path || start_window_threads(&play))) {
    wchar_t preference[2];
    if (GetEnvironmentVariableW(L"MOONSHOT_NO_TRANSITIONS", preference, 2) == 1 &&
        preference[0] == L'1') {
      BOOL disable = TRUE;
      HRESULT hr = DwmSetWindowAttribute(window, DWMWA_TRANSITIONS_FORCEDISABLED,
                                         &disable, sizeof disable);
      MS_TRACE(START_TRANSITIONS, hr, 0, 0, 0);
      (void)hr;
    }
    // Keep a text mirror of the drawn status for tools that read standard
    // window controls. No custom cross-process pointers or caption parsing.
    play.status_label = CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 0, 0, 0, 0,
                                         window, (HMENU)(INT_PTR)0x4D53, instance, NULL);
    play.track_label = CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 0, 0, 0, 0,
                                        window, (HMENU)(INT_PTR)0x4D54, instance, NULL);
    // The initial rate decision can precede WM_MOVE on a hidden window.
    refresh_monitor(&play, false);
    MS_TRACE(START_MONITOR, play.display_rate.numerator, play.display_rate.denominator,
             play.display_rate.rational, 0);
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
    play.fit_idle = !path && !(startup.dwFlags & (STARTF_USEPOSITION | STARTF_USESIZE));
    if (play.fit_idle) reserve_fit_space(window);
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
      MS_TRACE(DISPATCH_BEGIN, message.message, play.seek_serial, 0, 0);
      DispatchMessageW(&message);
      MS_TRACE(DISPATCH_END, message.message, play.seek_serial, 0, 0);
    }
    if (retrieved < 0 && IsWindow(window)) DestroyWindow(window);
    result = retrieved == 0 ? 0 : 1;
  } else {
    vp9_startup_error(L"Could not initialize the playback window, renderer, or decoder workers.");
    if (window) DestroyWindow(window);
  }
  MS_TRACE(SHUTDOWN, 1, 0, 0, 0);
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
  wave_reset(&play);
#endif
  thumbnail_close(&play);
  strip_close(play.strip);
  MS_TRACE(SHUTDOWN, 2, 0, 0, 0);
  close_thread(play.ticker);
  MS_TRACE(SHUTDOWN, 3, 0, 0, 0);
  close_thread(play.counter);
  MS_TRACE(SHUTDOWN, 4, 0, 0, 0);
  close_thread(play.decoder);
  MS_TRACE(SHUTDOWN, 5, 0, 0, 0);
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
#ifdef WUFFS_VIEWER_MP4_AUDIO
  audio_output_prepare_scan(&play.extent_history, NULL, 0);
#endif
  audio_output_reset_history();
  audio_route_destroy(play.route);
#endif
  video_index_release(play.index);
  video_seek_release(play.seek_table);
  if (play.stop) CloseHandle(play.stop);
  if (play.font) DeleteObject(play.font);
  if (play.status_font) DeleteObject(play.status_font);
  bool used_flip_model = vp9_renderer_is_d3d12(play.renderer);
  vp9_renderer_destroy(play.renderer);
  DeleteCriticalSection(&play.mutex);
  for (unsigned i = 0; i < QUEUE_SIZE; ++i) video_dispose(play.queue[i]);
  release_repeat(&play);
  while (play.cached) video_dispose(take_cached(&play, 0));
  video_dispose(play.visible);
  video_dispose(play.bgra);
  if (play.error) {
    fprintf(stderr, "Moonshot: %s\n", play.error);
    result = 1;
  }
  if (play.diagnose) {
    fprintf(stderr, "Moonshot: %s renderer, %llu DXGI presents, %llu display feedback samples.\n",
        used_flip_model ? "D3D12 flip model" : "GDI compatibility",
        (unsigned long long)play.dxgi_presents, (unsigned long long)play.display_feedback);
    fprintf(stderr, "Moonshot: %llu playback ticks, max gap %.2f ms; "
        "%llu paints, max duration %.2f ms; %llu move/size ticks, max gap %.2f ms; "
        "%llu size messages.\n", (unsigned long long)play.timing.ticks,
        1000 * play.timing.longest_tick_gap, (unsigned long long)play.timing.paints,
        1000 * play.timing.longest_paint, (unsigned long long)play.timing.sizing_ticks,
        1000 * play.timing.longest_sizing_gap, (unsigned long long)play.timing.resize_messages);
    if (play.display_rate.denominator) {
      fprintf(stderr, "Moonshot: display refresh %u/%u Hz%s; playback rate %u/%u.\n",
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
#ifdef WUFFS_VP9_VIEWER
  if (present_log) {
    InterlockedOr(&stage_writers, LONG_MIN);
    while (InterlockedCompareExchange(&stage_writers, 0, 0) != LONG_MIN) Sleep(1);
  }
#endif
  wchar_t* log_path = NULL;
  size_t log_length = 0;
  FILE* log_file = NULL;
  if (present_log && !_wdupenv_s(&log_path, &log_length, L"MOONSHOT_PRESENT_LOG") && log_path &&
      !_wfopen_s(&log_file, log_path, L"w")) {
    fprintf(log_file, "# qpc_frequency=%lld\n", (long long)frequency.QuadPart);
    LONG count = present_log_count < PRESENT_LOG_EVENTS ? present_log_count : PRESENT_LOG_EVENTS;
    DWORD stage_thread = 0;
    for (LONG i = 0; i < count; ++i) {
      const struct present_event* e = &present_log[i];
      if (e->kind == '@' && e->stage_thread != stage_thread) {
        stage_thread = e->stage_thread;
        // The thread marker applies to following stage records in file order.
        fprintf(log_file, "&\t%lld\t%lu\t0\t0\t0\t0\t0\n", (long long)e->qpc,
                (unsigned long)stage_thread);
      }
      fprintf(log_file, "%c\t%lld\t%lld\t%lld\t%lld\t%lld\t%lld\t%lld\n", e->kind, (long long)e->qpc,
              (long long)e->v[0], (long long)e->v[1], (long long)e->v[2], (long long)e->v[3],
              (long long)e->v[4], (long long)e->v[5]);
    }
    if (present_log_count > PRESENT_LOG_EVENTS) {
      // Numeric sentinel. A partial interval is never a successful measurement.
      fprintf(log_file, "!\t%lld\t%d\t0\t0\t0\t0\t0\n",
              (long long)present_log[count - 1].qpc, PRESENT_LOG_EVENTS);
    }
    fclose(log_file);
  }
  free(log_path);
  free(present_log);
  return result;
}
